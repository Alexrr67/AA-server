#include "server/server.h"

#include "handlers/handler.h"
#include "http/http_request.h"
#include "server/pipeline.h"
#include "src/pool/thread_pool.hpp"
#include "storage/storage.h"

#include <algorithm>
#include <arpa/inet.h>
#include <cerrno>
#include <csignal>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <deque>
#include <fcntl.h>
#include <iostream>
#include <limits>
#include <memory>
#include <mutex>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <pthread.h>
#include <stdexcept>
#include <string>
#include <string_view>
#include <sys/epoll.h>
#include <sys/eventfd.h>
#include <sys/resource.h>
#include <sys/signalfd.h>
#include <sys/socket.h>
#include <thread>
#include <unistd.h>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr int kMaxEvents = 256;
constexpr int kEpollTimeoutMs = 200;
constexpr std::size_t kReadChunkBytes = 64 * 1024;
constexpr std::size_t kMaxOutputBytes = 4 * 1024 * 1024;
// Достаточно для максимального запроса (заголовки + тело) и ещё одного
// небольшого фрагмента следующего pipelined-запроса.
constexpr std::size_t kMaxInputBytes =
    kMaxHeaderBytes + 4 + kMaxBodyBytes + kReadChunkBytes;
constexpr std::size_t kMaxConnections = 20000;

std::string errno_message(std::string_view prefix) {
  return std::string(prefix) + ": " + std::strerror(errno);
}

class UniqueFd {
public:
  explicit UniqueFd(int fd = -1) noexcept : fd_(fd) {}
  ~UniqueFd() {
    reset();
  }

  UniqueFd(const UniqueFd&) = delete;
  UniqueFd& operator=(const UniqueFd&) = delete;

  int get() const noexcept {
    return fd_;
  }

  int release() noexcept {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }

  void reset(int fd = -1) noexcept {
    if (fd_ >= 0) {
      ::close(fd_);
    }
    fd_ = fd;
  }

private:
  int fd_;
};

void raise_nofile_limit() {
  rlimit limit{};
  if (::getrlimit(RLIMIT_NOFILE, &limit) != 0) {
    return;
  }
  constexpr rlim_t kDesired = 65536;
  if (limit.rlim_cur >= kDesired) {
    return;
  }
  const rlim_t target = std::min(limit.rlim_max, kDesired);
  if (target > limit.rlim_cur) {
    limit.rlim_cur = target;
    (void)::setrlimit(RLIMIT_NOFILE, &limit);
  }
}

struct Connection {
  explicit Connection(int socket_fd) noexcept : fd(socket_fd) {}
  ~Connection() {
    if (fd >= 0) {
      ::close(fd);
    }
  }

  Connection(const Connection&) = delete;
  Connection& operator=(const Connection&) = delete;

  std::size_t pending_output() const noexcept {
    return output.size() - output_offset;
  }

  bool has_output() const noexcept {
    return pending_output() != 0;
  }

  void append_output(std::string bytes) {
    if (bytes.empty()) {
      return;
    }
    if (output_offset == output.size()) {
      output.clear();
      output_offset = 0;
    } else if (output_offset >= 64 * 1024 &&
               output_offset * 2 >= output.size()) {
      output.erase(0, output_offset);
      output_offset = 0;
    }
    output.append(bytes);
  }

  void consume_output(std::size_t bytes) noexcept {
    output_offset += bytes;
    if (output_offset == output.size()) {
      output.clear();
      output_offset = 0;
    }
  }

  // Поля ниже изменяет только поток реактора. Воркер получает shared_ptr
  // только для владения объектом и кладёт готовый ответ в CompletionQueue.
  int fd;
  std::string input;
  std::string output;
  std::size_t output_offset = 0;
  bool processing = false;
  bool registered = false;
  bool read_eof = false;
  bool reading_stopped = false;
  bool close_after_write = false;
  bool fatal = false;
  bool closed = false;
};

class ConnectionRegistry {
public:
  void add(const std::shared_ptr<Connection>& connection) {
    std::lock_guard<std::mutex> lock(mutex_);
    connections_[connection->fd] = connection;
  }

  std::shared_ptr<Connection> find(int fd) const {
    std::lock_guard<std::mutex> lock(mutex_);
    const auto it = connections_.find(fd);
    return it == connections_.end() ? nullptr : it->second;
  }

  void erase(int fd) {
    std::lock_guard<std::mutex> lock(mutex_);
    connections_.erase(fd);
  }

  std::vector<std::shared_ptr<Connection>> snapshot() const {
    std::lock_guard<std::mutex> lock(mutex_);
    std::vector<std::shared_ptr<Connection>> result;
    result.reserve(connections_.size());
    for (const auto& [fd, connection] : connections_) {
      (void)fd;
      result.push_back(connection);
    }
    return result;
  }

  std::size_t size() const {
    std::lock_guard<std::mutex> lock(mutex_);
    return connections_.size();
  }

  void clear() {
    std::lock_guard<std::mutex> lock(mutex_);
    connections_.clear();
  }

private:
  mutable std::mutex mutex_;
  std::unordered_map<int, std::shared_ptr<Connection>> connections_;
};

struct Completion {
  std::shared_ptr<Connection> connection;
  pipeline::Outbound outbound;
};

class CompletionQueue {
public:
  explicit CompletionQueue(int wake_fd) noexcept : wake_fd_(wake_fd) {}

  void push(Completion completion) {
    {
      std::lock_guard<std::mutex> lock(mutex_);
      queue_.push_back(std::move(completion));
    }
    const std::uint64_t one = 1;
    // eventfd — штатный способ разбудить epoll из другого потока. Если
    // счётчик переполнен, событие уже ожидает обработки, поэтому EAGAIN
    // безопасен.
    const ssize_t ignored = ::write(wake_fd_, &one, sizeof(one));
    (void)ignored;
  }

  std::deque<Completion> drain() {
    std::deque<Completion> result;
    std::lock_guard<std::mutex> lock(mutex_);
    result.swap(queue_);
    return result;
  }

private:
  int wake_fd_;
  std::mutex mutex_;
  std::deque<Completion> queue_;
};

// Реактор владеет listen-сокетом и всеми операциями ввода-вывода. Воркеры
// пула не вызывают read/send над клиентскими сокетами: они возвращают
// результат в CompletionQueue, а реактор вносит его в output-буфер.
class Reactor {
public:
  Reactor(int epoll_fd, int listen_fd, int wake_fd, int signal_fd,
          ThreadPool& pool, const pipeline::RequestPipeline& pipeline,
          CompletionQueue& completions, std::atomic<bool>& stop_requested)
      : epoll_fd_(epoll_fd), listen_fd_(listen_fd), wake_fd_(wake_fd),
        signal_fd_(signal_fd), pool_(pool), pipeline_(pipeline),
        completions_(completions), stop_requested_(stop_requested) {}

  ~Reactor() {
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
    }
  }

  Reactor(const Reactor&) = delete;
  Reactor& operator=(const Reactor&) = delete;

  void run() {
    std::vector<epoll_event> events(kMaxEvents);

    for (;;) {
      if (stop_requested_.load(std::memory_order_acquire) && !draining_) {
        begin_shutdown();
      }
      if (draining_ && registry_.size() == 0) {
        break;
      }

      const int ready =
          ::epoll_wait(epoll_fd_, events.data(), kMaxEvents, kEpollTimeoutMs);
      if (ready < 0) {
        if (errno == EINTR) {
          continue;
        }
        throw std::runtime_error(errno_message("epoll_wait"));
      }

      // Сначала выясняем, не пришёл ли сигнал остановки. Если stop() разбудил
      // eventfd, в том же батче может лежать завершение запроса; важно начать
      // shutdown до того, как будут обработаны новые EPOLLIN-события.
      bool stop_event = stop_requested_.load(std::memory_order_acquire);
      for (int i = 0; i < ready; ++i) {
        const int fd = events[static_cast<std::size_t>(i)].data.fd;
        if (fd == signal_fd_) {
          consume_signals();
          stop_event = true;
        } else if (fd == wake_fd_ &&
                   stop_requested_.load(std::memory_order_acquire)) {
          stop_event = true;
        }
      }
      if (stop_event && !draining_) {
        begin_shutdown();
      }

      for (int i = 0; i < ready; ++i) {
        const epoll_event& event = events[static_cast<std::size_t>(i)];
        const int fd = event.data.fd;
        if (fd == signal_fd_) {
          continue;
        }
        if (fd == wake_fd_) {
          consume_wakeup();
          handle_completions();
          continue;
        }
        if (fd == listen_fd_) {
          if (!draining_) {
            accept_connections();
          }
          continue;
        }
        handle_connection_event(fd, event.events);
      }

      if (draining_ && registry_.size() == 0) {
        break;
      }
    }
  }

private:
  void consume_wakeup() {
    std::uint64_t value = 0;
    for (;;) {
      const ssize_t n = ::read(wake_fd_, &value, sizeof(value));
      if (n > 0) {
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
  }

  void consume_signals() {
    signalfd_siginfo info{};
    for (;;) {
      const ssize_t n = ::read(signal_fd_, &info, sizeof(info));
      if (n == static_cast<ssize_t>(sizeof(info))) {
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      break;
    }
  }

  void close_connection(const std::shared_ptr<Connection>& connection) {
    if (connection->closed) {
      return;
    }
    connection->closed = true;
    registry_.erase(connection->fd);
    if (connection->registered) {
      (void)::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, connection->fd, nullptr);
      connection->registered = false;
    }
    if (connection->fd >= 0) {
      ::close(connection->fd);
      connection->fd = -1;
    }
  }

  void update_interest(const std::shared_ptr<Connection>& connection) {
    if (connection->closed) {
      return;
    }

    std::uint32_t events = 0;
    if (draining_) {
      if (connection->has_output()) {
        events = EPOLLOUT;
      }
    } else {
      if (!connection->read_eof && !connection->reading_stopped &&
          !connection->close_after_write && !connection->fatal &&
          connection->input.size() < kMaxInputBytes) {
        events |= EPOLLIN | EPOLLRDHUP;
      }
      if (connection->has_output()) {
        events |= EPOLLOUT;
      }
    }

    if (events == 0) {
      if (connection->registered) {
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_DEL, connection->fd, nullptr) <
                0 &&
            errno != ENOENT) {
          close_connection(connection);
          return;
        }
        connection->registered = false;
      }
      return;
    }

    epoll_event event{};
    event.events = events | EPOLLONESHOT;
    event.data.fd = connection->fd;
    const int operation =
        connection->registered ? EPOLL_CTL_MOD : EPOLL_CTL_ADD;
    if (::epoll_ctl(epoll_fd_, operation, connection->fd, &event) < 0) {
      if (operation == EPOLL_CTL_MOD && errno == ENOENT) {
        if (::epoll_ctl(epoll_fd_, EPOLL_CTL_ADD, connection->fd, &event) ==
            0) {
          connection->registered = true;
          return;
        }
      }
      close_connection(connection);
      return;
    }
    connection->registered = true;
  }

  void read_socket(const std::shared_ptr<Connection>& connection) {
    if (connection->fatal || connection->read_eof ||
        connection->reading_stopped) {
      return;
    }

    char buffer[kReadChunkBytes];
    for (;;) {
      if (connection->input.size() >= kMaxInputBytes) {
        break;
      }
      const std::size_t room = kMaxInputBytes - connection->input.size();
      const std::size_t wanted = std::min(room, kReadChunkBytes);
      const ssize_t n = ::recv(connection->fd, buffer, wanted, 0);
      if (n > 0) {
        connection->input.append(buffer, static_cast<std::size_t>(n));
        continue;
      }
      if (n == 0) {
        connection->read_eof = true;
        break;
      }
      if (errno == EINTR) {
        continue;
      }
      if (errno == EAGAIN || errno == EWOULDBLOCK) {
        break;
      }
      connection->fatal = true;
      break;
    }
  }

  void flush_output(const std::shared_ptr<Connection>& connection) {
    if (connection->fatal) {
      return;
    }
    while (connection->has_output()) {
      const ssize_t n = ::send(
          connection->fd, connection->output.data() + connection->output_offset,
          connection->pending_output(), MSG_NOSIGNAL);
      if (n > 0) {
        connection->consume_output(static_cast<std::size_t>(n));
        continue;
      }
      if (n < 0 && errno == EINTR) {
        continue;
      }
      if (n < 0 && (errno == EAGAIN || errno == EWOULDBLOCK)) {
        break;
      }
      connection->fatal = true;
      break;
    }
  }

  void submit_job(const std::shared_ptr<Connection>& connection,
                  std::string raw) {
    connection->processing = true;
    try {
      (void)pool_.submit([connection, raw = std::move(raw), this]() mutable {
        pipeline::Outbound outbound;
        try {
          outbound = pipeline_.run(std::move(raw));
        } catch (...) {
          // Ни исключение парсера, ни ошибка выделения памяти не должны
          // ронять воркер или сервер: клиент получает 500 и закрытие.
          outbound = pipeline::internal_error();
        }
        completions_.push(Completion{connection, std::move(outbound)});
      });
    } catch (...) {
      connection->processing = false;
      connection->fatal = true;
    }
  }

  void pump_connection(const std::shared_ptr<Connection>& connection) {
    if (connection->closed || connection->fatal || connection->processing ||
        connection->close_after_write ||
        connection->pending_output() >= kMaxOutputBytes) {
      return;
    }

    HttpRequest scratch;
    const ParseResult parsed = parse_request(connection->input, scratch);
    if (parsed.status == ParseStatus::Ok) {
      std::string raw = connection->input.substr(0, parsed.consumed);
      connection->input.erase(0, parsed.consumed);
      submit_job(connection, std::move(raw));
      return;
    }
    if (parsed.status == ParseStatus::NeedMoreData ||
        parsed.status == ParseStatus::Empty) {
      return;
    }

    // Синтаксически плохой запрос тоже обрабатывает конвейер: он вернёт
    // JSON-ответ 400 с Connection: close. Больше из этого соединения ничего
    // не читаем, чтобы не трактовать мусор как следующий запрос.
    connection->reading_stopped = true;
    std::string raw = std::move(connection->input);
    connection->input.clear();
    submit_job(connection, std::move(raw));
  }

  void maybe_close(const std::shared_ptr<Connection>& connection) {
    if (connection->closed) {
      return;
    }
    if (connection->fatal) {
      close_connection(connection);
      return;
    }
    if (connection->processing || connection->has_output()) {
      return;
    }
    if (!connection->close_after_write && !connection->read_eof && !draining_) {
      return;
    }
    // pump_connection() вызывается перед maybe_close(). Если здесь остался
    // полный запрос, значит он уже был поставлен в пул (processing == true)
    // либо ждёт освобождения output-буфера. Во втором случае не закрываем
    // соединение.
    if (!connection->close_after_write) {
      HttpRequest scratch;
      if (parse_request(connection->input, scratch).status == ParseStatus::Ok) {
        return;
      }
    }
    close_connection(connection);
  }

  void handle_completions() {
    std::deque<Completion> completions = completions_.drain();
    for (Completion& completion : completions) {
      const std::shared_ptr<Connection>& connection = completion.connection;
      if (!connection || connection->closed) {
        continue;
      }
      connection->processing = false;
      if (completion.outbound.close) {
        connection->close_after_write = true;
      }
      connection->append_output(std::move(completion.outbound.bytes));
      flush_output(connection);
      pump_connection(connection);
      maybe_close(connection);
      update_interest(connection);
    }
  }

  void handle_connection_event(int fd, std::uint32_t events) {
    const std::shared_ptr<Connection> connection = registry_.find(fd);
    if (!connection || connection->closed) {
      return;
    }

    if ((events & EPOLLERR) != 0) {
      connection->fatal = true;
    }

    if (draining_) {
      if ((events & (EPOLLOUT | EPOLLHUP)) != 0) {
        flush_output(connection);
      }
      // Новые байты во время shutdown не читаем; завершаем только то, что
      // уже лежит в input/output и в очереди пула.
      pump_connection(connection);
      maybe_close(connection);
      update_interest(connection);
      return;
    }

    if (!connection->fatal) {
      if ((events & EPOLLIN) != 0 || (events & EPOLLRDHUP) != 0 ||
          (events & EPOLLHUP) != 0) {
        read_socket(connection);
      }
      if ((events & EPOLLHUP) != 0) {
        connection->read_eof = true;
      }
      if ((events & EPOLLOUT) != 0) {
        flush_output(connection);
      }
    }

    if (connection->fatal) {
      close_connection(connection);
      return;
    }
    pump_connection(connection);
    maybe_close(connection);
    update_interest(connection);
  }

  void accept_connections() {
    for (;;) {
      sockaddr_storage address{};
      socklen_t address_length = sizeof(address);
      const int fd =
          ::accept4(listen_fd_, reinterpret_cast<sockaddr*>(&address),
                    &address_length, SOCK_NONBLOCK | SOCK_CLOEXEC);
      if (fd < 0) {
        if (errno == EINTR || errno == ECONNABORTED) {
          continue;
        }
        if (errno == EAGAIN || errno == EWOULDBLOCK) {
          break;
        }
        std::cerr << "accept4: " << std::strerror(errno) << '\n';
        break;
      }

      if (registry_.size() >= kMaxConnections) {
        ::close(fd);
        continue;
      }

      const int one = 1;
      (void)::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &one, sizeof(one));

      auto connection = std::make_shared<Connection>(fd);
      registry_.add(connection);
      update_interest(connection);
      if (connection->closed) {
        continue;
      }
    }
  }

  void
  drain_socket_for_shutdown(const std::shared_ptr<Connection>& connection) {
    if (!connection->read_eof && !connection->reading_stopped &&
        !connection->fatal) {
      // Один неблокирующий проход до EAGAIN: забираем из ядра уже
      // пришедшие запросы, чтобы обработать их до закрытия соединения.
      read_socket(connection);
    }
  }

  void begin_shutdown() {
    draining_ = true;
    if (listen_fd_ >= 0) {
      ::close(listen_fd_);
      listen_fd_ = -1;
    }

    const std::vector<std::shared_ptr<Connection>> connections =
        registry_.snapshot();
    for (const std::shared_ptr<Connection>& connection : connections) {
      if (connection->closed) {
        continue;
      }
      drain_socket_for_shutdown(connection);
      flush_output(connection);
      pump_connection(connection);
      maybe_close(connection);
      update_interest(connection);
    }
  }

  int epoll_fd_;
  int listen_fd_;
  int wake_fd_;
  int signal_fd_;
  ThreadPool& pool_;
  const pipeline::RequestPipeline& pipeline_;
  CompletionQueue& completions_;
  std::atomic<bool>& stop_requested_;
  ConnectionRegistry registry_;
  bool draining_ = false;
};

int create_listening_socket(std::uint16_t port, std::uint16_t& bound_port) {
  UniqueFd socket_fd(
      ::socket(AF_INET, SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC, 0));
  if (socket_fd.get() < 0) {
    throw std::runtime_error(errno_message("socket"));
  }

  const int one = 1;
  if (::setsockopt(socket_fd.get(), SOL_SOCKET, SO_REUSEADDR, &one,
                   sizeof(one)) < 0) {
    throw std::runtime_error(errno_message("setsockopt(SO_REUSEADDR)"));
  }

  sockaddr_in address{};
  address.sin_family = AF_INET;
  address.sin_addr.s_addr = htonl(INADDR_ANY);
  address.sin_port = htons(port);
  if (::bind(socket_fd.get(), reinterpret_cast<sockaddr*>(&address),
             sizeof(address)) < 0) {
    throw std::runtime_error(errno_message("bind"));
  }
  if (::listen(socket_fd.get(), SOMAXCONN) < 0) {
    throw std::runtime_error(errno_message("listen"));
  }

  sockaddr_in actual{};
  socklen_t actual_length = sizeof(actual);
  if (::getsockname(socket_fd.get(), reinterpret_cast<sockaddr*>(&actual),
                    &actual_length) < 0) {
    throw std::runtime_error(errno_message("getsockname"));
  }
  bound_port = ntohs(actual.sin_port);
  return socket_fd.release();
}

void add_control_fd(int epoll_fd, int fd) {
  epoll_event event{};
  event.events = EPOLLIN;
  event.data.fd = fd;
  if (::epoll_ctl(epoll_fd, EPOLL_CTL_ADD, fd, &event) < 0) {
    throw std::runtime_error(errno_message("epoll_ctl(ADD control fd)"));
  }
}

} // namespace

HttpServer::HttpServer(ServerConfig config) : config_(config) {}

HttpServer::~HttpServer() = default;

void HttpServer::stop() {
  stop_requested_.store(true, std::memory_order_release);
  std::lock_guard<std::mutex> lock(control_mutex_);
  if (wake_fd_ < 0) {
    return;
  }
  const std::uint64_t one = 1;
  while (::write(wake_fd_, &one, sizeof(one)) < 0 && errno == EINTR) {
  }
}

void HttpServer::run() {
  if (running_.exchange(true, std::memory_order_acq_rel)) {
    throw std::logic_error("HttpServer::run() may only be called once");
  }
  struct RunningGuard {
    std::atomic<bool>& flag;
    ~RunningGuard() {
      flag.store(false, std::memory_order_release);
    }
  } running_guard{running_};

  raise_nofile_limit();

  sigset_t signal_mask;
  sigemptyset(&signal_mask);
  sigaddset(&signal_mask, SIGINT);
  sigaddset(&signal_mask, SIGTERM);
  const int mask_result = ::pthread_sigmask(SIG_BLOCK, &signal_mask, nullptr);
  if (mask_result != 0) {
    throw std::runtime_error("pthread_sigmask: " +
                             std::string(std::strerror(mask_result)));
  }

  UniqueFd signal_fd(::signalfd(-1, &signal_mask, SFD_NONBLOCK | SFD_CLOEXEC));
  if (signal_fd.get() < 0) {
    throw std::runtime_error(errno_message("signalfd"));
  }

  UniqueFd epoll_fd(::epoll_create1(EPOLL_CLOEXEC));
  if (epoll_fd.get() < 0) {
    throw std::runtime_error(errno_message("epoll_create1"));
  }
  UniqueFd wake_fd(::eventfd(0, EFD_NONBLOCK | EFD_CLOEXEC));
  if (wake_fd.get() < 0) {
    throw std::runtime_error(errno_message("eventfd"));
  }

  {
    std::lock_guard<std::mutex> lock(control_mutex_);
    wake_fd_ = wake_fd.get();
  }

  add_control_fd(epoll_fd.get(), signal_fd.get());
  add_control_fd(epoll_fd.get(), wake_fd.get());

  std::uint16_t actual_port = 0;
  UniqueFd listen_fd(create_listening_socket(config_.port, actual_port));
  add_control_fd(epoll_fd.get(), listen_fd.get());
  if (config_.port != 0 && actual_port != config_.port) {
    throw std::runtime_error("bound port does not match requested port");
  }
  bound_port_.store(actual_port, std::memory_order_release);

  std::unique_ptr<Storage> storage;
  if (config_.storage == StorageKind::Sharded) {
    storage = std::make_unique<ShardedStorage>();
  } else {
    storage = std::make_unique<MutexStorage>();
  }
  ApiHandler handler(*storage);
  pipeline::RequestPipeline pipeline(handler);

  std::cerr << "server: listening on 0.0.0.0:" << actual_port
            << " (workers=" << config_.threads << ", storage="
            << (config_.storage == StorageKind::Sharded ? "sharded-16"
                                                        : "mutex")
            << ")" << std::endl;

  CompletionQueue completions(wake_fd.get());
  {
    ThreadPool pool(config_.threads);
    Reactor reactor(epoll_fd.get(), listen_fd.release(), wake_fd.get(),
                    signal_fd.get(), pool, pipeline, completions,
                    stop_requested_);
    reactor.run();
    // Если реактор закрыл соединение с ещё выполняющейся задачей (ошибка
    // сокета), дожидаемся всех воркеров до разрушения локальных объектов,
    // на которые ссылаются задачи.
    pool.shutdown();
  }

  {
    std::lock_guard<std::mutex> lock(control_mutex_);
    wake_fd_ = -1;
  }
}
