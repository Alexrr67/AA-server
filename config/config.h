#pragma once

#include <cstddef>
#include <cstdint>
#include <stdexcept>
#include <string>
#include <string_view>
#include <vector>

enum class StorageKind {
  Mutex,
  Sharded,
};

struct ServerConfig {
  std::uint16_t port = 8080;
  std::size_t threads = 4;
  StorageKind storage = StorageKind::Mutex;
  bool show_help = false;
};

class ConfigError : public std::invalid_argument {
public:
  using std::invalid_argument::invalid_argument;
};

// Разбирает аргументы командной строки без argv[0].
ServerConfig parse_args(const std::vector<std::string>& args);

// Разбирает argc/argv процесса; argv[0] — имя программы.
ServerConfig parse_config(int argc, char* const argv[]);

std::string usage(std::string_view program);
