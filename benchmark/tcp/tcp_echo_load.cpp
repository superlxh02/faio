/**
 * @file tcp_echo_load.cpp
 * @brief 独立 TCP 闭环负载发生器；同一个可执行文件用于测量 faio 与 Tokio。
 */
#include <cstddef>
#include <algorithm>
#include <barrier>
#include <chrono>
#include <cerrno>
#include <cstring>
#include <cstdlib>
#include <iostream>
#include <numeric>
#include <stdexcept>
#include <string>
#include <string_view>
#include <thread>
#include <utility>
#include <vector>
#ifdef _WIN32
#include <winsock2.h>
#include <ws2tcpip.h>
#else
#include <fcntl.h>
#include <netdb.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <unistd.h>
#endif
#ifdef __linux__
#include <sched.h>
#endif

namespace {
using ClockType = std::chrono::steady_clock;
constexpr std::size_t sample_limit_per_thread = 4'000'000;

#ifdef _WIN32
using SocketHandle = SOCKET;
using SocketLength = int;
using PollDescriptor = WSAPOLLFD;
constexpr SocketHandle invalid_socket = INVALID_SOCKET;

/**  @brief 所有客户端线程结束后才清理 Winsock，避免清理时使线程仍在使用的套接字失效。 */
class SocketSystem {
 public:
  /** @brief 初始化 Windows 套接字子系统。 */
  SocketSystem() {
    WSADATA data{};
    if (::WSAStartup(MAKEWORD(2, 2), &data))
      throw std::runtime_error("WSAStartup failed");
  }

  /** @brief 释放 Windows 套接字子系统使用计数。 */
  ~SocketSystem() { ::WSACleanup(); }
};

/** @brief 关闭一个平台原生套接字描述符。 */
void close_socket(SocketHandle fd) noexcept {
  ::closesocket(fd);
}

/** @brief 检查当前套接字错误是否允许重试。 */
bool retry_socket_error() noexcept {
  const auto code = ::WSAGetLastError();
  return code == WSAEINTR || code == WSAEWOULDBLOCK;
}

/** @brief 判断套接字调用是否被中断。 */
bool interrupted_socket_call() noexcept {
  return ::WSAGetLastError() == WSAEINTR;
}

/** @brief 等待负载连接的读写就绪事件。 */
int poll_sockets(PollDescriptor* events, std::size_t count, int timeout) {
  return ::WSAPoll(events, static_cast<ULONG>(count), timeout);
}
#else
using SocketHandle = int;
using SocketLength = socklen_t;
using PollDescriptor = pollfd;
constexpr SocketHandle invalid_socket = -1;

/** @brief 管理平台套接字子系统的进程级初始化。 */
struct socket_system_t {};

/** @brief 关闭一个平台原生套接字描述符。 */
void close_socket(SocketHandle fd) noexcept {
  ::close(fd);
}

/** @brief 检查当前套接字错误是否允许重试。 */
bool retry_socket_error() noexcept {
  return errno == EINTR || errno == EAGAIN || errno == EWOULDBLOCK;
}

/** @brief 判断套接字调用是否被中断。 */
bool interrupted_socket_call() noexcept {
  return errno == EINTR;
}

/** @brief 等待负载连接的读写就绪事件。 */
int poll_sockets(PollDescriptor* events, std::size_t count, int timeout) {
  return ::poll(events, count, timeout);
}
#endif

/**  @brief 各连接在部分发送或接收后的状态；描述符在退出时关闭。 */
class Connection {
 public:
  SocketHandle fd_{invalid_socket};
  std::size_t sent_{0}, received_{0};
  bool active_{false}; /**< 首次 send 尝试开始计时；EAGAIN 重试不得重置时钟。 */
  ClockType::time_point started_{};
  std::vector<char> input_;

  /** @brief 为连接的响应负载预分配接收缓冲。 */
  explicit Connection(std::size_t payload) : input_(payload) {}

  /** @brief 禁止复制套接字描述符的所有权。 */
  Connection(const Connection&) = delete;

  /** @brief 禁止复制套接字描述符的所有权。 */
  Connection& operator=(const Connection&) = delete;

  /** @brief 转交连接描述符与未完成传输状态。 */
  Connection(Connection&& other) noexcept
      : fd_(std::exchange(other.fd_, invalid_socket)),
        sent_(other.sent_),
        received_(other.received_),
        active_(other.active_),
        started_(other.started_),
        input_(std::move(other.input_)) {}

  /** @brief 关闭当前连接拥有的套接字描述符。 */
  ~Connection() {
    if (fd_ != invalid_socket)
      close_socket(fd_);
  }
};

/**  @brief 每个负载线程只写自己的统计，join 后主线程合并。 */
struct thread_result_t {
  std::vector<std::int64_t> latency_ns_;
  std::size_t errors_{0};
  std::size_t completed_in_window_{0};
  std::string failure_;
};

/** @brief 建立 TCP 连接并配置无延迟与非阻塞模式。 */
SocketHandle connect_to(const sockaddr* address, SocketLength length) {
  const auto fd = ::socket(address->sa_family, SOCK_STREAM, 0);
  if (fd == invalid_socket)
    throw std::runtime_error("socket creation failed");
  if (::connect(fd, address, length) != 0) {
#ifdef _WIN32
    const auto error = std::to_string(::WSAGetLastError());
#else
    const auto error = std::string(std::strerror(errno));
#endif
    close_socket(fd);
    throw std::runtime_error("connect: " + error);
  }
  const int enabled = 1;
#ifdef _WIN32
  u_long nonblocking = 1;
  if (::setsockopt(
          fd, IPPROTO_TCP, TCP_NODELAY, reinterpret_cast<const char*>(&enabled), sizeof(enabled))
          != 0
      || ::ioctlsocket(fd, FIONBIO, &nonblocking) != 0) {
#else
  if (::setsockopt(fd, IPPROTO_TCP, TCP_NODELAY, &enabled, sizeof(enabled)) != 0
      || ::fcntl(fd, F_SETFL, ::fcntl(fd, F_GETFL, 0) | O_NONBLOCK) != 0) {
#endif
    close_socket(fd);
    throw std::runtime_error("socket configuration failed");
  }
#ifdef SO_NOSIGPIPE
  ::setsockopt(fd, SOL_SOCKET, SO_NOSIGPIPE, &enabled, sizeof(enabled));
#endif
  return fd;
}

/** @brief 发送请求的剩余字节，返回下一次需要等待的事件。 */
template <bool Immediate>
short send_request(Connection& item, const std::vector<char>& payload) {
#ifdef MSG_NOSIGNAL
  constexpr int flags = MSG_NOSIGNAL;
#else
  constexpr int flags = 0;
#endif
  do {
    const auto n = ::send(item.fd_,
                          payload.data() + item.sent_,
                          static_cast<int>(payload.size() - item.sent_),
                          flags);
    if (n > 0) {
      item.sent_ += static_cast<std::size_t>(n);
      if (item.sent_ == payload.size())
        return POLLIN;
      continue;
    }
    if (n == 0 || !retry_socket_error())
      throw std::runtime_error("send failed");
    if (!Immediate || !interrupted_socket_call())
      break;
  } while (Immediate);
  return POLLOUT;
}

/** @brief 驱动持久连接并记录请求时延，部分发送或接收后保留当前偏移。 */
template <bool Immediate, class Completion>
void measure(const sockaddr_storage& address,
             SocketLength length,
             std::size_t count,
             const std::vector<char>& payload,
             double duration,
             double warmup,
             [[maybe_unused]] int cpu,
             std::barrier<Completion>& start_gate,
             ClockType::time_point& epoch,
             thread_result_t& result) {
  bool joined_gate = false;
  try {
#ifdef __linux__
    if (cpu >= 0) {
      cpu_set_t affinity;
      CPU_ZERO(&affinity);
      CPU_SET(cpu, &affinity);
      if (::sched_setaffinity(0, sizeof(affinity), &affinity) < 0)
        throw std::runtime_error(std::string{"sched_setaffinity: "} + std::strerror(errno));
    }
#endif
    std::vector<Connection> sockets;
    std::vector<PollDescriptor> events;
    sockets.reserve(count);
    events.reserve(count);
    for (std::size_t i = 0; i < count; ++i) {
      sockets.emplace_back(payload.size());
      sockets.back().fd_ = connect_to(reinterpret_cast<const sockaddr*>(&address), length);
      events.push_back({sockets.back().fd_, POLLOUT, 0});
    }
    result.latency_ns_.reserve(250'000);
    joined_gate = true;
    start_gate.arrive_and_wait();
    const auto measured_begin = epoch + std::chrono::duration<double>(warmup);
    const auto end = measured_begin + std::chrono::duration<double>(duration);
    std::size_t outstanding{};
    const auto drain_deadline = end + std::chrono::seconds{3};
    const auto send = [&](std::size_t i) {
      auto& item = sockets[i];
      if (!item.active_) {
        item.started_ = ClockType::now();
        if (item.started_ >= end) {
          events[i].events = 0;
          return false;
        }
        item.active_ = true;
        ++outstanding;
      }
      events[i].events = send_request<Immediate>(item, payload);
      return true;
    };
    if constexpr (Immediate) {
      for (std::size_t i = 0; i < sockets.size(); ++i)
        send(i);
    }
    while (true) {
      const auto before_poll = ClockType::now();
      if (before_poll >= end && outstanding == 0)
        break;
      if (before_poll >= drain_deadline)
        throw std::runtime_error("unfinished request after measurement drain timeout");
      const int ready = poll_sockets(events.data(), events.size(), 20);
      if (ready < 0) {
        if (retry_socket_error())
          continue;
        throw std::runtime_error("poll failed");
      }
      for (std::size_t i = 0; i < sockets.size(); ++i) {
        if (!events[i].revents)
          continue;
        auto& item = sockets[i];
        if (events[i].revents & (POLLERR | POLLHUP | POLLNVAL))
          throw std::runtime_error("connection closed during measurement");
        if ((events[i].revents & POLLOUT) && item.sent_ < payload.size() && !send(i))
          continue;
        if ((events[i].revents & POLLIN) && item.received_ < payload.size()) {
          const auto n = ::recv(item.fd_,
                                item.input_.data() + item.received_,
                                static_cast<int>(payload.size() - item.received_),
                                0);
          if (n > 0)
            item.received_ += static_cast<std::size_t>(n);
          else if (n == 0 || !retry_socket_error())
            throw std::runtime_error("recv failed");
          if (item.received_ == payload.size()) {
            const auto now = ClockType::now();
            if (std::memcmp(item.input_.data(), payload.data(), payload.size()) != 0)
              throw std::runtime_error("echo payload mismatch");
            if (item.started_ >= measured_begin && item.started_ < end) {
              if (now <= end)
                ++result.completed_in_window_;
              if (result.latency_ns_.size() == sample_limit_per_thread)
                throw std::runtime_error("sample limit reached; reduce measurement duration");
              result.latency_ns_.push_back(
                  std::chrono::duration_cast<std::chrono::nanoseconds>(now - item.started_)
                      .count());
            }
            item.sent_ = item.received_ = 0;
            item.active_ = false;
            --outstanding;
            if constexpr (Immediate)
              send(i);
            else
              events[i].events = now < end ? POLLOUT : 0;
          }
        }
      }
    }
  } catch (const std::exception& error) {
    result.failure_ = error.what();
    ++result.errors_;
    if (!joined_gate)
      start_gate.arrive_and_drop();
  }
}
}  // namespace

/** @brief 生成持久 TCP 连接负载并汇总 QPS 及延迟分位数。 */
int main(int argc, char** argv) {
  try {
#ifdef _WIN32
    [[maybe_unused]] SocketSystem system;
#else
    [[maybe_unused]] socket_system_t system;
#endif
    if (argc < 8)
      throw std::invalid_argument(
          "usage: tcp_echo_load host port client_threads connections payload_bytes seconds warmup_seconds "
          "[--immediate] [--pin-clients] [--report-window]");
    bool immediate = false;
    bool pin_clients = false;
    bool report_window = false;
    for (int i = 8; i < argc; ++i) {
      const std::string_view option{argv[i]};
      if (option == "--immediate" && !immediate)
        immediate = true;
      else if (option == "--pin-clients" && !pin_clients)
        pin_clients = true;
      else if (option == "--report-window" && !report_window)
        report_window = true;
      else
        throw std::invalid_argument("unknown or duplicate option: " + std::string{option});
    }
    const auto threads = std::stoul(argv[3]);
    const auto connections = std::stoul(argv[4]);
    const auto bytes = std::stoul(argv[5]);
    const auto seconds = std::stod(argv[6]);
    const auto warmup = std::stod(argv[7]);
    if (!threads || threads > 256 || connections < threads || connections > 100'000 || !bytes
        || bytes > 1'048'576 || seconds <= 0 || seconds > 600 || warmup < 0)
      throw std::invalid_argument("invalid load configuration");
    std::vector<int> client_cpus;
    if (pin_clients) {
#ifdef __linux__
      cpu_set_t allowed;
      CPU_ZERO(&allowed);
      if (::sched_getaffinity(0, sizeof(allowed), &allowed) < 0)
        throw std::runtime_error(std::string{"sched_getaffinity: "} + std::strerror(errno));
      for (int cpu = 0; cpu < CPU_SETSIZE && client_cpus.size() < threads; ++cpu) {
        if (CPU_ISSET(cpu, &allowed))
          client_cpus.push_back(cpu);
      }
      if (client_cpus.size() < threads)
        throw std::invalid_argument("--pin-clients requires one allowed CPU per client thread");
#else
      throw std::invalid_argument("--pin-clients requires Linux");
#endif
    }
    addrinfo hints{};
    hints.ai_family = AF_UNSPEC;
    hints.ai_socktype = SOCK_STREAM;
    addrinfo* found = nullptr;
    if (::getaddrinfo(argv[1], argv[2], &hints, &found) != 0 || !found)
      throw std::runtime_error("address resolution failed");
    sockaddr_storage address{};
    const auto address_length = static_cast<SocketLength>(found->ai_addrlen);
    std::memcpy(&address, found->ai_addr, address_length);
    ::freeaddrinfo(found);
    std::vector<char> payload(bytes);
    for (std::size_t i = 0; i < bytes; ++i)
      payload[i] = static_cast<char>(i % 251);
    ClockType::time_point epoch;
    /** @brief 暖机前公开单调时钟窗口，让外部采样只统计正式测量阶段。 */
    auto set_epoch = [&]() noexcept {
      epoch = ClockType::now();
      if (report_window) {
        const auto begin = epoch + std::chrono::duration<double>{warmup};
        const auto end = begin + std::chrono::duration<double>{seconds};
        std::cout
            << "# measurement_window_ns,"
            << std::chrono::duration_cast<std::chrono::nanoseconds>(begin.time_since_epoch())
                   .count()
            << ','
            << std::chrono::duration_cast<std::chrono::nanoseconds>(end.time_since_epoch()).count()
            << '\n'
            << std::flush;
      }
    };
    std::barrier start_gate(static_cast<std::ptrdiff_t>(threads + 1), set_epoch);
    std::vector<thread_result_t> results(threads);
    std::vector<std::jthread> clients;
    const auto run_measure =
        immediate ? &measure<true, decltype(set_epoch)> : &measure<false, decltype(set_epoch)>;
    for (std::size_t i = 0; i < threads; ++i) {
      const auto count = connections / threads + (i < connections % threads ? 1 : 0);
      const auto cpu = client_cpus.empty() ? -1 : client_cpus[i];
      clients.emplace_back([&, i, count, cpu] {
        run_measure(address,
                    address_length,
                    count,
                    payload,
                    seconds,
                    warmup,
                    cpu,
                    start_gate,
                    epoch,
                    results[i]);
      });
    }
    start_gate.arrive_and_wait();
    clients.clear();
    std::vector<std::int64_t> samples;
    std::size_t errors = 0, completed_in_window = 0;
    for (auto& result : results) {
      errors += result.errors_;
      completed_in_window += result.completed_in_window_;
      if (!result.failure_.empty())
        std::cerr << result.failure_ << '\n';
      samples.insert(samples.end(), result.latency_ns_.begin(), result.latency_ns_.end());
    }
    if (errors || samples.empty())
      throw std::runtime_error("incomplete measurement");
    std::sort(samples.begin(), samples.end());
    const auto percentile = [&](double p) {
      return samples[static_cast<std::size_t>(p * (samples.size() - 1))];
    };
    std::cout
        << "requests,requests_per_sec,payload_bytes,connections,client_threads,p50_ns,p95_ns,p99_ns,p999_ns,max_ns,errors,avg_ns,latency_samples\n";
    std::cout << completed_in_window << ',' << completed_in_window / seconds << ',' << bytes << ','
              << connections << ',' << threads << ',' << percentile(.50) << ',' << percentile(.95)
              << ',' << percentile(.99) << ',' << percentile(.999) << ',' << samples.back() << ','
              << errors << ','
              << std::accumulate(samples.begin(), samples.end(), 0.0) / samples.size() << ','
              << samples.size() << '\n';
  } catch (const std::exception& error) {
    std::cerr << error.what() << '\n';
    return 1;
  }
}
