#include "config/config.h"

#include <gtest/gtest.h>

#include <cstddef>
#include <string>
#include <vector>

namespace {

ServerConfig parse(std::initializer_list<std::string> arguments) {
  return parse_args(std::vector<std::string>(arguments));
}

TEST(ConfigTest, DefaultsAreUsable) {
  const ServerConfig config = parse_args({});
  EXPECT_EQ(config.port, 8080);
  EXPECT_GE(config.threads, 1u);
  EXPECT_EQ(config.storage, StorageKind::Mutex);
  EXPECT_FALSE(config.show_help);
}

TEST(ConfigTest, ParsesSeparateAndEqualsValues) {
  ServerConfig config =
      parse({"--port", "9090", "--threads", "8", "--storage", "sharded"});
  EXPECT_EQ(config.port, 9090);
  EXPECT_EQ(config.threads, 8u);
  EXPECT_EQ(config.storage, StorageKind::Sharded);

  config = parse({"--port=1", "--threads=256", "--storage=mutex"});
  EXPECT_EQ(config.port, 1);
  EXPECT_EQ(config.threads, 256u);
  EXPECT_EQ(config.storage, StorageKind::Mutex);

  config = parse({"--port=65535", "--threads=1"});
  EXPECT_EQ(config.port, 65535);
  EXPECT_EQ(config.threads, 1u);
}

TEST(ConfigTest, LaterOptionWinsAndHelpIsRecognized) {
  ServerConfig config = parse({"--port", "8081", "--port=8082"});
  EXPECT_EQ(config.port, 8082);

  config = parse({"--help"});
  EXPECT_TRUE(config.show_help);
  config = parse({"-h"});
  EXPECT_TRUE(config.show_help);
}

TEST(ConfigTest, ParseConfigSkipsProgramName) {
  char program[] = "server";
  char port_flag[] = "--port";
  char port_value[] = "7777";
  char threads_flag[] = "--threads=3";
  char* argv[] = {program, port_flag, port_value, threads_flag};
  const ServerConfig config = parse_config(4, argv);
  EXPECT_EQ(config.port, 7777);
  EXPECT_EQ(config.threads, 3u);

  char only_program[] = "server";
  char* one_argument[] = {only_program};
  const ServerConfig defaults = parse_config(1, one_argument);
  EXPECT_EQ(defaults.port, 8080);

  const ServerConfig no_arguments = parse_config(0, nullptr);
  EXPECT_EQ(no_arguments.port, 8080);
}

TEST(ConfigTest, RejectsUnknownOptionsAndMissingValues) {
  EXPECT_THROW(parse({"--unknown"}), ConfigError);
  EXPECT_THROW(parse({"positional"}), ConfigError);
  EXPECT_THROW(parse({"--port"}), ConfigError);
  EXPECT_THROW(parse({"--threads"}), ConfigError);
  EXPECT_THROW(parse({"--storage"}), ConfigError);
  EXPECT_THROW(parse({"--port="}), ConfigError);
  EXPECT_THROW(parse({"--threads="}), ConfigError);
  EXPECT_THROW(parse({"--storage="}), ConfigError);
  EXPECT_THROW(parse({"--port", "--threads", "2"}), ConfigError);
}

TEST(ConfigTest, RejectsInvalidPorts) {
  for (const char* value : {"0", "65536", "-1", "+80", "abc",
                            "184467440737095516160", "80x", " 80"}) {
    EXPECT_THROW(parse({"--port", value}), ConfigError) << value;
    EXPECT_THROW(parse({std::string("--port=") + value}), ConfigError) << value;
  }
}

TEST(ConfigTest, RejectsInvalidThreadCounts) {
  for (const char* value : {"0", "257", "-1", "+8", "abc", "8.5", ""}) {
    EXPECT_THROW(parse({"--threads", value}), ConfigError) << value;
    EXPECT_THROW(parse({std::string("--threads=") + value}), ConfigError)
        << value;
  }
}

TEST(ConfigTest, RejectsInvalidStorageAndPrintsUsage) {
  EXPECT_THROW(parse({"--storage", "sqlite"}), ConfigError);
  EXPECT_THROW(parse({"--storage=Mutex"}), ConfigError);

  const std::string text = usage("/tmp/server");
  EXPECT_NE(text.find("/tmp/server"), std::string::npos);
  EXPECT_NE(text.find("--port"), std::string::npos);
  EXPECT_NE(text.find("--threads"), std::string::npos);
  EXPECT_NE(text.find("--storage"), std::string::npos);
}

} // namespace
