#include "config/config.h"
#include "server/server.h"

#include <exception>
#include <iostream>

int main(int argc, char* argv[]) {
  const char* program = (argc > 0 && argv[0] != nullptr) ? argv[0] : "server";
  try {
    const ServerConfig config = parse_config(argc, argv);
    if (config.show_help) {
      std::cout << usage(program);
      return 0;
    }
    HttpServer server(config);
    server.run();
    return 0;
  } catch (const ConfigError& error) {
    std::cerr << "config error: " << error.what() << '\n' << usage(program);
    return 2;
  } catch (const std::exception& error) {
    std::cerr << "fatal: " << error.what() << '\n';
    return 1;
  }
}
