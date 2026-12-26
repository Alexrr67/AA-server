#include <arpa/inet.h>
#include <atomic>
#include <cerrno>
#include <charconv>
#include <chrono>
#include <condition_variable>
#include <csignal>
#include <cstdint>
#include <cstdio>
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
#include <sys/types.h>
#include <sys/wait.h>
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

std::string errno_text(std::string_view prefix) {
  return std::string(prefix) + ": " + std::strerror(errno);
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
      throw std::runtime_error(errno_text("socket"));
    }
    if (::connect(socket.get(), reinterpret_cast<sockaddr*>(&address),
                  sizeof(address)) == 0) {
      const int one = 1;
      (void)::setsockopt(socket.get(), IPPROTO_TCP, TCP_NODELAY, &one,
                         sizeof(one));
      timeval timeout{};
      timeout.tv_sec = 30;
      (void)::setsockopt(socket.get(), SOL_SOCKET, SO_RCVTIMEO, &timeout,
                         sizeof(timeout));
      (void)::setsockopt(socket.get(), SOL_SOCKET, SO_SNDTIMEO, &timeout,
                         sizeof(timeout));
      return socket;
    }
    const int saved = errno;
    if (attempt + 1 < attempts && (saved == ECONNREFUSED || saved == EINTR)) {
      std::this_thread::sleep_for(25ms);
      continue;
    }
    errno = saved;
    throw std::runtime_error(errno_text("connect"));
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
    throw std::runtime_error(errno_text("send"));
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

struct Response {
  int status = 0;
  std::string body;
};

// Разбирает один полный ответ из начала buffer. false — данных пока мало.
bool try_extract_response(std::string& buffer, Response& response) {
  const std::size_t header_end = buffer.find("\r\n\r\n");
  if (header_end == std::string::npos) {
    return false;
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
  if (!has_content_length) {
    throw std::runtime_error("response has no Content-Length");
  }

  const std::size_t body_start = header_end + 4;
  if (buffer.size() < body_start + content_length) {
    return false;
  }
  response.body = buffer.substr(body_start, content_length);
  buffer.erase(0, body_start + content_length);
  return true;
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
      throw std::runtime_error(
          "connection closed before all responses arrived");
    }
    if (errno == EINTR) {
      continue;
    }
    throw std::runtime_error(errno_text("recv"));
  }
}

Response read_response(int fd, std::string& buffer) {
  Response response;
  while (!try_extract_response(buffer, response)) {
    receive_more(fd, buffer);
  }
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

std::optional<std::uint16_t> free_port() {
  Socket socket(::socket(AF_INET, SOCK_STREAM, 0));
  if (socket.get() < 0) {
    return std::nullopt;
  }
  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_LOOPBACK);
  address.sin_port = 0;
  if (::bind(socket.get(), reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) != 0) {
    return std::nullopt;
  }
  socklen_t length = sizeof(address);
  if (::getsockname(socket.get(), reinterpret_cast<sockaddr*>(&address),
                    &length) != 0) {
    return std::nullopt;
  }
  return ntohs(address.sin_port);
}

class Barrier {
public:
  explicit Barrier(int parties) : parties_(parties) {}

  void arrive_and_wait() {
    std::unique_lock<std::mutex> lock(mutex_);
    ++waiting_;
    if (waiting_ == parties_) {
      released_ = true;
      condition_.notify_all();
      return;
    }
    condition_.wait(lock, [this] { return released_; });
  }

private:
  int parties_;
  int waiting_ = 0;
  bool released_ = false;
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

std::optional<std::uint64_t> parse_positive(std::string_view text) {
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
  if (ec != std::errc{} || ptr != text.data() + text.size() || value == 0) {
    return std::nullopt;
  }
  return value;
}

} // namespace

int main(int argc, char* argv[]) {
  const std::string server_bin = argc >= 2 ? argv[1] : "./build/server";
  constexpr int kDefaultClients = 32;
  constexpr int kDefaultRequests = 1000;
  int clients = kDefaultClients;
  int requests_per_client = kDefaultRequests;
  std::optional<std::uint16_t> requested_port;

  if (argc >= 3) {
    const std::optional<std::uint64_t> value = parse_positive(argv[2]);
    if (!value.has_value() || *value > 1000) {
      std::cout << "FAIL: clients must be in range 1..1000\n";
      return 2;
    }
    clients = static_cast<int>(*value);
  }
  if (argc >= 4) {
    const std::optional<std::uint64_t> value = parse_positive(argv[3]);
    if (!value.has_value() || *value > 100000) {
      std::cout << "FAIL: requests must be in range 1..100000\n";
      return 2;
    }
    requests_per_client = static_cast<int>(*value);
  }
  if (argc >= 5) {
    const std::optional<std::uint64_t> value = parse_positive(argv[4]);
    if (!value.has_value() || *value > 65535) {
      std::cout << "FAIL: port must be in range 1..65535\n";
      return 2;
    }
    requested_port = static_cast<std::uint16_t>(*value);
  }
  if (argc > 5) {
    std::cout << "FAIL: usage: graceful_test [server_bin] [clients] [requests] "
                 "[port]\n";
    return 2;
  }

  const std::uint16_t port = requested_port.value_or(free_port().value_or(0));
  if (port == 0) {
    std::cout << "FAIL: could not choose a free port\n";
    return 1;
  }

  const pid_t server_pid = ::fork();
  if (server_pid < 0) {
    std::cout << "FAIL: fork: " << std::strerror(errno) << '\n';
    return 1;
  }
  if (server_pid == 0) {
    const std::string port_text = std::to_string(port);
    ::execl(server_bin.c_str(), server_bin.c_str(), "--port", port_text.c_str(),
            "--threads", "8", static_cast<char*>(nullptr));
    std::fprintf(stderr, "exec %s: %s\n", server_bin.c_str(),
                 std::strerror(errno));
    ::_exit(127);
  }

  auto reap_server = [&]() -> int {
    int status = 0;
    for (int attempt = 0; attempt < 3000; ++attempt) {
      const pid_t result = ::waitpid(server_pid, &status, WNOHANG);
      if (result == server_pid) {
        return status;
      }
      if (result < 0 && errno != EINTR) {
        return -1;
      }
      std::this_thread::sleep_for(10ms);
    }
    ::kill(server_pid, SIGKILL);
    (void)::waitpid(server_pid, &status, 0);
    return -1;
  };

  FailureState failures;
  std::uint64_t item_id = 0;
  try {
    Socket admin = connect_to(port, 200);
    std::string admin_buffer;
    const std::string create_body = R"({"name":"graceful","value":0})";
    send_all(admin.get(), make_request("POST", "/items", create_body));
    const Response created = read_response(admin.get(), admin_buffer);
    if (created.status != 201) {
      throw std::runtime_error("POST /items returned HTTP " +
                               std::to_string(created.status));
    }
    const json created_json = json::parse(created.body);
    item_id = created_json.at("id").get<std::uint64_t>();
  } catch (const std::exception& error) {
    std::cout << "FAIL: could not prepare server/item: " << error.what()
              << '\n';
    (void)reap_server();
    return 1;
  }

  const std::string increment_path =
      "/items/" + std::to_string(item_id) + "/increment";
  const std::string one_request =
      make_request("POST", increment_path, R"({"delta":1})");
  std::string pipeline;
  pipeline.reserve(one_request.size() *
                   static_cast<std::size_t>(requests_per_client));
  for (int i = 0; i < requests_per_client; ++i) {
    pipeline += one_request;
  }

  Barrier ready(clients + 1);
  Barrier sent(clients + 1);
  Barrier read_ready(clients + 1);
  std::atomic<std::uint64_t> total_responses{0};
  std::atomic<std::int64_t> max_value{0};
  std::atomic<std::uint64_t> max_version{0};
  std::vector<std::thread> workers;
  workers.reserve(static_cast<std::size_t>(clients));

  for (int client = 0; client < clients; ++client) {
    workers.emplace_back([&, client] {
      std::optional<Socket> socket;
      try {
        socket.emplace(connect_to(port, 20));
      } catch (const std::exception& error) {
        failures.record("client " + std::to_string(client) +
                        " connect: " + error.what());
      }
      ready.arrive_and_wait();

      bool pipeline_sent = false;
      if (socket.has_value()) {
        try {
          send_all(socket->get(), pipeline);
          pipeline_sent = true;
        } catch (const std::exception& error) {
          failures.record("client " + std::to_string(client) +
                          " send: " + error.what());
        }
      }
      sent.arrive_and_wait();
      read_ready.arrive_and_wait();

      if (!pipeline_sent) {
        return;
      }
      try {
        std::string buffer;
        buffer.reserve(16384);
        int received = 0;
        while (received < requests_per_client) {
          Response response;
          if (!try_extract_response(buffer, response)) {
            receive_more(socket->get(), buffer);
            continue;
          }
          if (response.status != 200) {
            throw std::runtime_error("increment returned HTTP " +
                                     std::to_string(response.status));
          }
          const json item = json::parse(response.body);
          const std::int64_t value = item.at("value").get<std::int64_t>();
          const std::uint64_t version = item.at("version").get<std::uint64_t>();
          std::int64_t previous = max_value.load(std::memory_order_relaxed);
          while (previous < value &&
                 !max_value.compare_exchange_weak(previous, value,
                                                  std::memory_order_relaxed)) {
          }
          std::uint64_t previous_version =
              max_version.load(std::memory_order_relaxed);
          while (previous_version < version &&
                 !max_version.compare_exchange_weak(
                     previous_version, version, std::memory_order_relaxed)) {
          }
          ++received;
          total_responses.fetch_add(1, std::memory_order_relaxed);
        }
      } catch (const std::exception& error) {
        failures.record("client " + std::to_string(client) +
                        " receive: " + error.what());
      }
    });
  }

  ready.arrive_and_wait();
  sent.arrive_and_wait();
  // Даём уже записанным в loopback байтам дойти до ядра сервера, но не
  // дожидаемся обработки: под нагрузкой в буферах ещё остаются запросы.
  std::this_thread::sleep_for(50ms);
  ::kill(server_pid, SIGTERM);
  read_ready.arrive_and_wait();

  for (std::thread& worker : workers) {
    worker.join();
  }
  const int status = reap_server();

  const std::uint64_t expected =
      static_cast<std::uint64_t>(clients) *
      static_cast<std::uint64_t>(requests_per_client);
  if (failures.count.load() != 0) {
    std::cout << "FAIL: " << failures.count.load()
              << " client(s) failed; first error: " << failures.first_error
              << '\n';
    return 1;
  }
  if (total_responses.load() != expected) {
    std::cout << "FAIL: received " << total_responses.load() << " responses, "
              << "expected " << expected << '\n';
    return 1;
  }
  if (max_value.load() != static_cast<std::int64_t>(expected) ||
      max_version.load() != expected + 1) {
    std::cout << "FAIL: final value/version " << max_value.load() << "/"
              << max_version.load() << ", expected " << expected << "/"
              << expected + 1 << '\n';
    return 1;
  }
  if (status == -1 || !WIFEXITED(status) || WEXITSTATUS(status) != 0) {
    std::cout << "FAIL: server did not exit cleanly after SIGTERM\n";
    return 1;
  }

  std::cout << "OK: graceful shutdown delivered " << total_responses.load()
            << " responses; value=" << max_value.load()
            << ", version=" << max_version.load() << '\n';
  return 0;
}
