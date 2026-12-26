#include "handlers/handler.h"
#include "server/pipeline.h"
#include "src/pool/thread_pool.hpp"
#include "storage/storage.h"

#include <gtest/gtest.h>

#include <chrono>
#include <future>
#include <string>
#include <vector>

namespace {

class PipelineTest : public ::testing::Test {
protected:
  MutexStorage storage;
  ApiHandler handler{storage};
  pipeline::RequestPipeline pipeline{handler};
};

TEST_F(PipelineTest, ProducesSerializedHealthResponseAndKeepsAlive) {
  const pipeline::Outbound outbound =
      pipeline.run("GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
  EXPECT_FALSE(outbound.close);
  EXPECT_EQ(outbound.bytes.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
  EXPECT_NE(outbound.bytes.find("Content-Type: application/json\r\n"),
            std::string::npos);
  EXPECT_NE(outbound.bytes.find("Connection: keep-alive\r\n"),
            std::string::npos);
  EXPECT_NE(outbound.bytes.find("\r\n\r\n{\"status\":\"ok\"}"),
            std::string::npos);
}

TEST_F(PipelineTest, ConnectionCloseAndHttp10MarkOutboundClose) {
  const pipeline::Outbound http11_close = pipeline.run(
      "GET /health HTTP/1.1\r\nHost: localhost\r\nConnection: close\r\n\r\n");
  EXPECT_TRUE(http11_close.close);
  EXPECT_NE(http11_close.bytes.find("Connection: close\r\n"),
            std::string::npos);

  const pipeline::Outbound http10_default =
      pipeline.run("GET /health HTTP/1.0\r\n\r\n");
  EXPECT_TRUE(http10_default.close);

  const pipeline::Outbound http10_keep_alive =
      pipeline.run("GET /health HTTP/1.0\r\nConnection: keep-alive\r\n\r\n");
  EXPECT_FALSE(http10_keep_alive.close);
  EXPECT_NE(http10_keep_alive.bytes.find("Connection: keep-alive\r\n"),
            std::string::npos);
}

TEST_F(PipelineTest, MalformedRequestBecomes400AndCloses) {
  for (const std::string& raw :
       {std::string("BROKEN\r\n\r\n"),
        std::string("POST /items HTTP/1.1\r\nContent-Length: nope\r\n\r\n"),
        std::string(
            "POST /items HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n")}) {
    const pipeline::Outbound outbound = pipeline.run(raw);
    EXPECT_TRUE(outbound.close);
    EXPECT_EQ(outbound.bytes.rfind("HTTP/1.1 400 Bad Request\r\n", 0), 0u)
        << raw;
    EXPECT_NE(outbound.bytes.find("Connection: close\r\n"), std::string::npos);
    EXPECT_NE(outbound.bytes.find("\"error\""), std::string::npos);
  }
}

TEST_F(PipelineTest, CreateAndIncrementTravelThroughAllStages) {
  const std::string create_body = R"({"name":"pipeline","value":5})";
  const pipeline::Outbound created = pipeline.run(
      "POST /items HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Type: application/json\r\nContent-Length: " +
      std::to_string(create_body.size()) + "\r\n\r\n" + create_body);
  EXPECT_FALSE(created.close);
  EXPECT_EQ(created.bytes.rfind("HTTP/1.1 201 Created\r\n", 0), 0u);
  EXPECT_NE(created.bytes.find("\"id\":1"), std::string::npos);
  EXPECT_NE(created.bytes.find("\"version\":1"), std::string::npos);

  const std::string increment_body = R"({"delta":3})";
  const pipeline::Outbound incremented = pipeline.run(
      "POST /items/1/increment HTTP/1.1\r\nHost: localhost\r\n"
      "Content-Length: " +
      std::to_string(increment_body.size()) + "\r\n\r\n" + increment_body);
  EXPECT_FALSE(incremented.close);
  EXPECT_EQ(incremented.bytes.rfind("HTTP/1.1 200 OK\r\n", 0), 0u);
  EXPECT_NE(incremented.bytes.find("\"value\":8"), std::string::npos);
  EXPECT_NE(incremented.bytes.find("\"version\":2"), std::string::npos);
}

TEST_F(PipelineTest, CanRunManyPipelinesInPoolWithoutWaitingOnOtherFutures) {
  ThreadPool pool(4);
  std::vector<std::future<bool>> futures;
  constexpr int kRequests = 64;
  futures.reserve(kRequests);
  for (int i = 0; i < kRequests; ++i) {
    futures.push_back(pool.submit([this] {
      const pipeline::Outbound outbound =
          pipeline.run("GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n");
      return !outbound.close &&
             outbound.bytes.rfind("HTTP/1.1 200 OK\r\n", 0) == 0u;
    }));
  }
  for (std::future<bool>& future : futures) {
    ASSERT_TRUE(future.wait_for(std::chrono::seconds(5)) ==
                std::future_status::ready);
    EXPECT_TRUE(future.get());
  }
  pool.shutdown();
}

} // namespace
