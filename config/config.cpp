#include "config/config.h"

#include <algorithm>
#include <charconv>
#include <limits>
#include <optional>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

namespace {

constexpr std::size_t kMaxThreads = 256;

std::optional<std::uint64_t> parse_unsigned(std::string_view text) {
  if (text.empty()) {
    return std::nullopt;
  }
  for (const char c : text) {
    if (c < '0' || c > '9') {
      return std::nullopt;
    }
  }
  std::uint64_t value = 0;
  const auto [ptr, ec] =
      std::from_chars(text.data(), text.data() + text.size(), value);
  if (ec != std::errc{} || ptr != text.data() + text.size()) {
    return std::nullopt;
  }
  return value;
}

std::size_t default_threads() {
  const unsigned int hardware = std::thread::hardware_concurrency();
  return std::max<std::size_t>(1, static_cast<std::size_t>(hardware));
}

// Возвращает значение опции --name=value или --name value, забирая его из
// потока аргументов. Индекс i указывает на текущий аргумент.
std::optional<std::string_view>
option_value(const std::string& argument, std::size_t& i,
             const std::vector<std::string>& args, std::string_view name) {
  if (argument == name) {
    if (i + 1 >= args.size()) {
      throw ConfigError("option " + std::string(name) + " requires a value");
    }
    ++i;
    return std::string_view(args[i]);
  }
  const std::string prefix = std::string(name) + "=";
  if (argument.rfind(prefix, 0) == 0) {
    return std::string_view(argument).substr(prefix.size());
  }
  return std::nullopt;
}

} // namespace

ServerConfig parse_args(const std::vector<std::string>& args) {
  ServerConfig config;
  config.threads = default_threads();

  for (std::size_t i = 0; i < args.size(); ++i) {
    const std::string& argument = args[i];
    if (argument == "--help" || argument == "-h") {
      config.show_help = true;
      continue;
    }

    if (const auto value = option_value(argument, i, args, "--port");
        value.has_value()) {
      const std::optional<std::uint64_t> parsed = parse_unsigned(*value);
      if (!parsed.has_value() || *parsed == 0 ||
          *parsed > std::numeric_limits<std::uint16_t>::max()) {
        throw ConfigError("--port must be an integer in range 1..65535");
      }
      config.port = static_cast<std::uint16_t>(*parsed);
      continue;
    }

    if (const auto value = option_value(argument, i, args, "--threads");
        value.has_value()) {
      const std::optional<std::uint64_t> parsed = parse_unsigned(*value);
      if (!parsed.has_value() || *parsed == 0 || *parsed > kMaxThreads) {
        throw ConfigError("--threads must be an integer in range 1..256");
      }
      config.threads = static_cast<std::size_t>(*parsed);
      continue;
    }

    if (const auto value = option_value(argument, i, args, "--storage");
        value.has_value()) {
      if (*value == "mutex") {
        config.storage = StorageKind::Mutex;
      } else if (*value == "sharded") {
        config.storage = StorageKind::Sharded;
      } else {
        throw ConfigError("--storage must be either 'mutex' or 'sharded'");
      }
      continue;
    }

    throw ConfigError("unknown option: " + argument);
  }

  return config;
}

ServerConfig parse_config(int argc, char* const argv[]) {
  std::vector<std::string> args;
  if (argc > 1) {
    args.reserve(static_cast<std::size_t>(argc - 1));
    for (int i = 1; i < argc; ++i) {
      args.emplace_back(argv[i] == nullptr ? "" : argv[i]);
    }
  }
  return parse_args(args);
}

std::string usage(std::string_view program) {
  return "Usage: " + std::string(program) +
         " [options]\n"
         "  --port <1..65535>         TCP port (default: 8080)\n"
         "  --threads <1..256>        worker threads (default: CPU count)\n"
         "  --storage mutex|sharded   storage implementation (default: mutex)\n"
         "  -h, --help                print this help\n";
}
