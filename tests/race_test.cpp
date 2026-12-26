#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstring>
#include <iostream>
#include <limits>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <nlohmann/json.hpp>

namespace {

using json = nlohmann::json;
using namespace std::chrono_literals;

class Socket {
public:
  explicit Socket(int fd = -1) noexcept : fd_(fd) {}
  ~Socket() {
    reset();
  }

  Socket(const Socket&) = delete;
  Socket& operator=(const Socket&) = delete;

  Socket(Socket&& other) noexcept : fd_(other.fd_) {
    other.fd_ = -1;
  }
  Socket& operator=(Socket&& other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.fd_;
      other.fd_ = -1;
    }
    return *this;
  }

  int get() const noexcept {
    return fd_;
  }

  void reset() noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
      fd_ = -1;
    }
  }

private:
  int fd_;
};

std::string error_with_errno(std::string_view what) {
  return std::string(what) + ": " + std::strerror(errno);
}

Socket connect_to(std::uint16_t port, int attempts = 1) {
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_port = htons(port);
  if (::inet_pton(AF_INET, "127.0.0.1", &address.sin_addr) != 1) {
    throw std::runtime_error("inet_pton failed");
  }

  for (int attempt = 0; attempt < attempts; ++attempt) {
    Socket socket(::socket(AF_INET, SOCK_STREAM, 0));
    if (socket.get() < 0) {
      throw std::runtime_error(error_with_errno("socket"));
    }
    if (::connect(socket.get(), reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) == 0) {
      const int one = 1;
      (void)::setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &one,
                         sizeof(one));
      timeval timeout{};
      timeout.tv_sec = 120;
      (void)::setsockopt(socket.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout));
      (void)::setsockopt(socket.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout,
                         sizeof(timeout));
      return socket;
    }
    const int saved = errno;
    if (attempt + 1 < attempts &&
        (saved == ECONNREFUSED || saved == EAGAIN || saved == EINTR)) {
      std::this_thread::sleep_for(50ms);
      continue;
    }
    errno = saved;
    throw std::runtime_error(error_with_errno("connect"));
  }
  throw std::runtime_error("connect: no attempts left");
}

void send_all(int fd, std::string_view data) {
  while (!data.empty()) {
    const ssize_t n = ::send(fd, data.data(), data.size(), MSG_NOSIGNAL);
    if (n > 0) {
      data.remove_prefix(static_cast<std::size_t>(n));
      continue;
    }
    if (n < 0 && errno == EINTR) {
      continue;
    }
    throw std::runtime_error(error_with_errno("send"));
  }
}

void receive_more(int fd, std::string& buffer) {
  char chunk[16384];
  for (;;) {
    const ssize_t n = ::recv(fd, chunk, sizeof(chunk), 0);
    if (n > 0) {
      buffer.append(chunk, static_cast<std::size_t>(n));
      return;
    }
    if (n == 0) {
      throw std::runtime_error("recv: connection closed by server");
    }
    if (errno == EINTR) {
      continue;
    }
    throw std::runtime_error(error_with_errno("recv"));
  }
}

std::string_view trim_ows(std::string_view value) {
  while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) {
    value.remove_prefix(1);
  }
  while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) {
    value.remove_suffix(1);
  }
  return value;
}

struct ClientResponse {
  int status = 0;
  std::string body;
};

ClientResponse read_response(int fd, std::string& buffer) {
  std::size_t header_end = std::string::npos;
  while ((header_end = buffer.find("\r\n\r\n")) == std::string::npos) {
    receive_more(fd, buffer);
  }

  const std::size_t status_line_end = buffer.find("\r\n");
  if (status_line_end == std::string::npos || status_line_end > header_end ||
      buffer.rfind("HTTP/1.", 0) != 0) {
    throw std::runtime_error("malformed HTTP status line");
  }
  const std::string_view status_line(buffer.data(), status_line_end);
  const std::size_t first_space = status_line.find(' ');
  const std::size_t second_space = first_space == std::string_view::npos
                                       ? std::string_view::npos
                                       : status_line.find(' ', first_space + 1);
  if (first_space == std::string_view::npos ||
      second_space == std::string_view::npos) {
    throw std::runtime_error("malformed HTTP status line");
  }

  ClientResponse response;
  const std::string_view code_view =
      status_line.substr(first_space + 1, second_space - first_space - 1);
  const auto [code_ptr, code_ec] = std::from_chars(
      code_view.data(), code_view.data() + code_view.size(), response.status);
  if (code_ec != std::errc{} ||
      code_ptr != code_view.data() + code_view.size()) {
    throw std::runtime_error("malformed HTTP status code");
  }

  std::size_t content_length = 0;
  bool has_content_length = false;
  std::size_t position = status_line_end + 2;
  while (position < header_end) {
    std::size_t line_end = buffer.find("\r\n", position);
    if (line_end == std::string::npos || line_end > header_end) {
      line_end = header_end;
    }
    const std::string_view line(buffer.data() + position, line_end - position);
    const std::size_t colon = line.find(':');
    if (colon == std::string_view::npos) {
      throw std::runtime_error("malformed HTTP response header");
    }
    std::string name(line.substr(0, colon));
    for (char& c : name) {
      if (c >= 'A' && c <= 'Z') {
        c = static_cast<char>(c - 'A' + 'a');
      }
    }
    if (name == "content-length") {
      const std::string_view value = trim_ows(line.substr(colon + 1));
      const auto [ptr, ec] = std::from_chars(
          value.data(), value.data() + value.size(), content_length);
      if (value.empty() || ec != std::errc{} ||
          ptr != value.data() + value.size()) {
        throw std::runtime_error("malformed Content-Length in response");
      }
      has_content_length = true;
    }
    if (line_end == header_end) {
      break;
    }
    position = line_end + 2;
  }
  if (!has_content_length && response.status != 204) {
    throw std::runtime_error("response has no Content-Length");
  }

  const std::size_t body_start = header_end + 4;
  while (buffer.size() < body_start + content_length) {
    receive_more(fd, buffer);
  }
  response.body = buffer.substr(body_start, content_length);
  buffer.erase(0, body_start + content_length);
  return response;
}

std::string make_request(std::string_view method, const std::string& target,
                         const std::string& body = "") {
  std::string request;
  request += method;
  request += " ";
  request += target;
  request += " HTTP/1.1\r\nHost: 127.0.0.1\r\n";
  if (!body.empty()) {
    request += "Content-Type: application/json\r\n";
    request += "Content-Length: " + std::to_string(body.size()) + "\r\n";
  }
  request += "Connection: keep-alive\r\n\r\n";
  request += body;
  return request;
}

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

struct Options {
  std::uint16_t port = 8080;
  std::uint64_t clients = 1000;
  std::uint64_t increments = 100;
};

std::optional<Options> parse_options(int argc, char* argv[],
                                     std::string& error) {
  if (argc > 4) {
    error = "too many arguments";
    return std::nullopt;
  }
  Options options;
  if (argc >= 2) {
    const auto port = parse_unsigned(argv[1]);
    if (!port.has_value() || *port == 0 || *port > 65535) {
      error = "port must be an integer in range 1..65535";
      return std::nullopt;
    }
    options.port = static_cast<std::uint16_t>(*port);
  }
  if (argc >= 3) {
    const auto clients = parse_unsigned(argv[2]);
    if (!clients.has_value() || *clients == 0) {
      error = "clients must be a positive integer";
      return std::nullopt;
    }
    options.clients = *clients;
  }
  if (argc >= 4) {
    const auto increments = parse_unsigned(argv[3]);
    if (!increments.has_value() || *increments == 0) {
      error = "increments must be a positive integer";
      return std::nullopt;
    }
    options.increments = *increments;
  }
  if (options.clients >
      static_cast<std::uint64_t>(std::numeric_limits<std::int64_t>::max()) /
          options.increments) {
    error = "clients * increments must fit into int64";
    return std::nullopt;
  }
  return options;
}

class StartGate {
public:
  explicit StartGate(int expected) : expected_(expected) {}

  void arrive_and_wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++ready_;
    condition_.notify_all();
    condition_.wait(lock, [this] { return open_; });
  }

  void wait_all_ready() {
    std::unique_lock<std::mutex> lock(mutex_);
    condition_.wait(lock, [this] { return ready_ >= expected_ || open_; });
  }

  void open() {
    std::lock_guard<std::mutex> lock(mutex_);
    open_ = true;
    condition_.notify_all();
  }

private:
  int expected_;
  int ready_ = 0;
  bool open_ = false;
  std::mutex mutex_;
  std::condition_variable condition_;
};

struct FailureState {
  std::mutex mutex;
  std::string first_error;
  std::atomic<int> count{0};

  void record(const std::string& error) {
    count.fetch_add(1);
    std::lock_guard<std::mutex> lock(mutex);
    if (first_error.empty()) {
      first_error = error;
    }
  }
};

} // namespace

int main(int argc, char* argv[]) {
  std::signal(SIGPIPE, SIG_IGN);

  std::string option_error;
  const std::optional<Options> options =
      parse_options(argc, argv, option_error);
  if (!options.has_value()) {
    std::cout << "FAIL: " << option_error
              << " (usage: race_test [port] [clients] [increments])\n";
    return 2;
  }
  const Options opts = *options;

  try {
    Socket admin = connect_to(opts.port, 40);
    std::string admin_buffer;
    const std::string create_body = R"({"name":"race-test","value":0})";
    send_all(admin.get(), make_request("POST", "/items", create_body));
    const ClientResponse created = read_response(admin.get(), admin_buffer);
    if (created.status != 201) {
      std::cout << "FAIL: POST /items returned HTTP " << created.status
                << " instead of 201\n";
      return 1;
    }
    const json created_json = json::parse(created.body);
    const std::uint64_t id = created_json.at("id").get<std::uint64_t>();
    if (created_json.at("value").get<std::int64_t>() != 0 ||
        created_json.at("version").get<std::uint64_t>() != 1) {
      std::cout << "FAIL: POST /items returned an unexpected initial object\n";
      return 1;
    }

    const std::string increment_path =
        "/items/" + std::to_string(id) + "/increment";
    const std::string increment_body = R"({"delta":1})";
    const std::string increment_request =
        make_request("POST", increment_path, increment_body);
    const std::string get_request =
        make_request("GET", "/items/" + std::to_string(id));

    if (opts.clients >
        static_cast<std::uint64_t>(std::numeric_limits<int>::max())) {
      std::cout << "FAIL: clients value is too large for this platform\n";
      return 2;
    }
    const int clients = static_cast<int>(opts.clients);

    StartGate gate(clients);
    FailureState failures;
    std::vector<std::thread> workers;
    workers.reserve(static_cast<std::size_t>(clients));
    bool thread_creation_failed = false;

    try {
      for (int client = 0; client < clients; ++client) {
        workers.emplace_back([&] {
          bool connected = false;
          try {
            Socket socket = connect_to(opts.port, 5);
            connected = true;
            gate.arrive_and_wait();
            std::string buffer;
            buffer.reserve(8192);
            for (std::uint64_t i = 0; i < opts.increments; ++i) {
              send_all(socket.get(), increment_request);
              const ClientResponse response =
                  read_response(socket.get(), buffer);
              if (response.status != 200) {
                throw std::runtime_error("increment returned HTTP " +
                                         std::to_string(response.status));
              }
            }
          } catch (const std::exception& error) {
            failures.record(error.what());
          }
          if (!connected) {
            gate.arrive_and_wait();
          }
        });
      }
    } catch (const std::exception& error) {
      thread_creation_failed = true;
      failures.record(std::string("thread creation failed: ") + error.what());
    }

    if (thread_creation_failed) {
      gate.open();
    } else {
      gate.wait_all_ready();
      gate.open();
    }
    for (std::thread& worker : workers) {
      worker.join();
    }

    if (failures.count.load() != 0) {
      std::cout << "FAIL: " << failures.count.load()
                << " client(s) failed; first error: " << failures.first_error
                << '\n';
      return 1;
    }

    send_all(admin.get(), get_request);
    const ClientResponse fetched = read_response(admin.get(), admin_buffer);
    if (fetched.status != 200) {
      std::cout << "FAIL: final GET returned HTTP " << fetched.status
                << " instead of 200\n";
      return 1;
    }
    const json item = json::parse(fetched.body);
    const std::uint64_t expected = opts.clients * opts.increments;
    const std::int64_t actual = item.at("value").get<std::int64_t>();
    const std::uint64_t version = item.at("version").get<std::uint64_t>();
    if (actual != static_cast<std::int64_t>(expected)) {
      std::cout << "FAIL: value=" << actual << ", expected=" << expected
                << " after " << opts.clients << " clients x " << opts.increments
                << " increments\n";
      return 1;
    }
    if (version != expected + 1) {
      std::cout << "FAIL: version=" << version << ", expected=" << expected + 1
                << '\n';
      return 1;
    }

    std::cout << "OK: value=" << actual << ", expected=" << expected
              << ", version=" << version << " (" << opts.clients
              << " clients x " << opts.increments << " increments)\n";
    return 0;
  } catch (const std::exception& error) {
    std::cout << "FAIL: " << error.what() << '\n';
    return 1;
  }
}
