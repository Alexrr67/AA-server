#include "http/http_request.h"

#include <gtest/gtest.h>

#include <string>

namespace {

ParseStatus status_of(const std::string& raw) {
  HttpRequest request;
  return parse_request(raw, request).status;
}

TEST(ParserTest, EmptyInputIsNotARequest) {
  HttpRequest request;
  const ParseResult result = parse_request("", request);
  EXPECT_EQ(result.status, ParseStatus::Empty);
  EXPECT_EQ(result.consumed, 0u);
}

TEST(ParserTest, IncompleteRequestAsksForMoreData) {
  EXPECT_EQ(status_of("GET /health HTTP/1.1\r\nHost: localhost"),
            ParseStatus::NeedMoreData);
  EXPECT_EQ(status_of("POST /items HTTP/1.1\r\nContent-Length: 5\r\n\r\nhel"),
            ParseStatus::NeedMoreData);
  EXPECT_EQ(status_of("GET /health HTTP/1.1\r\nHost: localhost\r\n"),
            ParseStatus::NeedMoreData);
}

TEST(ParserTest, RejectsMalformedRequestLines) {
  EXPECT_EQ(status_of("\r\n\r\n"), ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health\r\n\r\n"), ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health FOO\r\n\r\n"), ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health HTTP/2.0\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health HTTP/1.1 extra\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health HTTP/1.1\n\n"), ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET relative HTTP/1.1\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("G@T /health HTTP/1.1\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET\t/health\tHTTP/1.1\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /he alth HTTP/1.1\r\n\r\n"),
            ParseStatus::BadRequestLine);
  EXPECT_EQ(status_of("GET /health#fragment HTTP/1.1\r\n\r\n"),
            ParseStatus::BadRequestLine);
}

TEST(ParserTest, ParsesValidGetAndSplitsTarget) {
  HttpRequest request;
  const std::string raw = "GET /health HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "X-Custom:  value with spaces  \r\n"
                          "\r\n";
  const ParseResult result = parse_request(raw, request);

  ASSERT_EQ(result.status, ParseStatus::Ok);
  EXPECT_EQ(result.consumed, raw.size());
  EXPECT_EQ(request.method, "GET");
  EXPECT_EQ(request.target, "/health");
  EXPECT_EQ(request.path, "/health");
  EXPECT_TRUE(request.query.empty());
  EXPECT_EQ(request.version, "HTTP/1.1");
  EXPECT_EQ(request.header("host"), "localhost");
  EXPECT_EQ(request.header("HOST"), "localhost");
  EXPECT_EQ(request.header("X-Custom"), "value with spaces");
  EXPECT_TRUE(request.body.empty());
  EXPECT_TRUE(request.keep_alive);
}

TEST(ParserTest, SplitsPathAndQuery) {
  HttpRequest request;
  const ParseResult result = parse_request(
      "GET /items?offset=5&limit=7 HTTP/1.1\r\nHost: x\r\n\r\n", request);

  ASSERT_EQ(result.status, ParseStatus::Ok);
  EXPECT_EQ(request.target, "/items?offset=5&limit=7");
  EXPECT_EQ(request.path, "/items");
  EXPECT_EQ(request.query, "offset=5&limit=7");
}

TEST(ParserTest, ParsesPostBodyWithContentLength) {
  HttpRequest request;
  const std::string raw = "POST /items HTTP/1.1\r\n"
                          "Host: localhost\r\n"
                          "Content-Type: application/json\r\n"
                          "Content-Length: 27\r\n"
                          "\r\n"
                          R"({"name":"widget","value":7})";
  const ParseResult result = parse_request(raw, request);

  ASSERT_EQ(result.status, ParseStatus::Ok);
  EXPECT_EQ(result.consumed, raw.size());
  EXPECT_EQ(request.method, "POST");
  EXPECT_EQ(request.body, R"({"name":"widget","value":7})");
  EXPECT_EQ(request.header("content-length"), "27");
  EXPECT_TRUE(request.keep_alive);
}

TEST(ParserTest, PipelinedRequestsHaveDistinctConsumedLengths) {
  const std::string first = "GET /health HTTP/1.1\r\nHost: localhost\r\n\r\n";
  const std::string second =
      "POST /items HTTP/1.1\r\nHost: localhost\r\nContent-Length: 2\r\n\r\n{}";
  const std::string combined = first + second;

  HttpRequest first_request;
  const ParseResult first_result = parse_request(combined, first_request);
  ASSERT_EQ(first_result.status, ParseStatus::Ok);
  ASSERT_EQ(first_result.consumed, first.size());
  EXPECT_EQ(first_request.path, "/health");

  HttpRequest second_request;
  const ParseResult second_result =
      parse_request(combined.substr(first_result.consumed), second_request);
  ASSERT_EQ(second_result.status, ParseStatus::Ok);
  EXPECT_EQ(second_result.consumed, second.size());
  EXPECT_EQ(second_request.path, "/items");
  EXPECT_EQ(second_request.body, "{}");
}

TEST(ParserTest, HeaderNamesAreCaseInsensitiveAndDuplicatesAreCombined) {
  HttpRequest request;
  const ParseResult result = parse_request("GET /health HTTP/1.1\r\n"
                                           "X-One: a\r\n"
                                           "x-one: b\r\n"
                                           "Connection: keep-alive\r\n"
                                           "connection: Upgrade\r\n"
                                           "\r\n",
                                           request);

  ASSERT_EQ(result.status, ParseStatus::Ok);
  EXPECT_EQ(request.header("X-ONE"), "a, b");
  EXPECT_EQ(request.header("Connection"), "keep-alive, Upgrade");
  EXPECT_TRUE(request.keep_alive);
}

TEST(ParserTest, RejectsBadHeaders) {
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\nNoColonHere\r\n\r\n"),
            ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\n: empty-name\r\n\r\n"),
            ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\nBad Name: value\r\n\r\n"),
            ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\nName : value\r\n\r\n"),
            ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\nName:\r\n value\r\n\r\n"),
            ParseStatus::BadHeader);
  EXPECT_EQ(status_of("GET / HTTP/1.1\r\nName: bad\x01value\r\n\r\n"),
            ParseStatus::BadHeader);
}

TEST(ParserTest, RejectsBadContentLength) {
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: abc\r\n\r\n"),
            ParseStatus::InvalidContentLength);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: -1\r\n\r\n"),
            ParseStatus::InvalidContentLength);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: +5\r\n\r\nhello"),
            ParseStatus::InvalidContentLength);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nContent-Length:\r\n\r\n"),
            ParseStatus::InvalidContentLength);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\n"
                      "Content-Length: 1\r\n"
                      "Content-Length: 1\r\n\r\nx"),
            ParseStatus::InvalidContentLength);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nContent-Length: 1, 1\r\n\r\nx"),
            ParseStatus::InvalidContentLength);
}

TEST(ParserTest, RejectsOversizedOrUnsupportedFraming) {
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\n"
                      "Content-Length: 18446744073709551615\r\n\r\nhello"),
            ParseStatus::PayloadTooLarge);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\n"
                      "Content-Length: " +
                      std::to_string(kMaxBodyBytes + 1) + "\r\n\r\n"),
            ParseStatus::PayloadTooLarge);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nTransfer-Encoding: chunked\r\n\r\n"),
            ParseStatus::UnsupportedTransferEncoding);
  EXPECT_EQ(status_of("POST / HTTP/1.1\r\nTransfer-Encoding: identity\r\n\r\n"),
            ParseStatus::UnsupportedTransferEncoding);
}

TEST(ParserTest, EnforcesHeaderAndHeaderCountLimits) {
  std::string huge_header = "GET / HTTP/1.1\r\nX-Big: ";
  huge_header.append(kMaxHeaderBytes + 1, 'a');
  EXPECT_EQ(status_of(huge_header), ParseStatus::PayloadTooLarge);
  EXPECT_EQ(status_of(huge_header + "\r\n\r\n"), ParseStatus::PayloadTooLarge);

  std::string many_headers = "GET / HTTP/1.1\r\n";
  for (std::size_t i = 0; i <= kMaxHeaderCount; ++i) {
    many_headers += "X-H" + std::to_string(i) + ": v\r\n";
  }
  many_headers += "\r\n";
  EXPECT_EQ(status_of(many_headers), ParseStatus::BadHeader);
}

TEST(ParserTest, KeepAliveFollowsHttpVersionAndConnectionTokens) {
  {
    HttpRequest request;
    ASSERT_EQ(
        parse_request("GET / HTTP/1.1\r\nConnection: close\r\n\r\n", request)
            .status,
        ParseStatus::Ok);
    EXPECT_FALSE(request.keep_alive);
  }
  {
    HttpRequest request;
    ASSERT_EQ(parse_request("GET / HTTP/1.1\r\nConnection: keep-alive\r\n\r\n",
                            request)
                  .status,
              ParseStatus::Ok);
    EXPECT_TRUE(request.keep_alive);
  }
  {
    HttpRequest request;
    ASSERT_EQ(parse_request("GET / HTTP/1.1\r\n"
                            "Connection: keep-alive, close\r\n\r\n",
                            request)
                  .status,
              ParseStatus::Ok);
    EXPECT_FALSE(request.keep_alive);
  }
  {
    HttpRequest request;
    ASSERT_EQ(parse_request("GET / HTTP/1.0\r\n\r\n", request).status,
              ParseStatus::Ok);
    EXPECT_FALSE(request.keep_alive);
  }
  {
    HttpRequest request;
    ASSERT_EQ(parse_request("GET / HTTP/1.0\r\nConnection: Keep-Alive\r\n\r\n",
                            request)
                  .status,
              ParseStatus::Ok);
    EXPECT_TRUE(request.keep_alive);
  }
  {
    HttpRequest request;
    ASSERT_EQ(
        parse_request("GET / HTTP/1.0\r\nConnection: upgrade\r\n\r\n", request)
            .status,
        ParseStatus::Ok);
    EXPECT_FALSE(request.keep_alive);
  }
}

TEST(ParserTest, StatusMessagesAreDescriptive) {
  EXPECT_NE(parse_status_message(ParseStatus::Ok), nullptr);
  EXPECT_NE(std::string(parse_status_message(ParseStatus::PayloadTooLarge))
                .find("large"),
            std::string::npos);
  EXPECT_NE(std::string(
                parse_status_message(ParseStatus::UnsupportedTransferEncoding))
                .find("Transfer-Encoding"),
            std::string::npos);
}

} // namespace
