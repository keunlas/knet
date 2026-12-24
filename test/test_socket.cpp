#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <pthread.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <sys/uio.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <exception>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include "knet/endpoint.h"
#include "knet/socket.h"
#include "knet/socket_message.h"
#include "test_support.h"

namespace {

using namespace std::chrono_literals;

static_assert(!std::is_copy_constructible_v<knet::socket>);
static_assert(!std::is_copy_assignable_v<knet::socket>);
static_assert(std::is_nothrow_move_constructible_v<knet::socket>);
static_assert(std::is_nothrow_move_assignable_v<knet::socket>);
static_assert(noexcept(std::declval<const knet::socket&>().fd()));

const std::error_code kBadFileDescriptor =
    std::make_error_code(std::errc::bad_file_descriptor);
const std::error_code kTryAgain =
    std::make_error_code(std::errc::resource_unavailable_try_again);
const std::error_code kBrokenPipe =
    std::make_error_code(std::errc::broken_pipe);

class unique_fd {
 public:
  explicit unique_fd(int descriptor) noexcept : descriptor_(descriptor) {}

  ~unique_fd() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
  }

  unique_fd(const unique_fd&) = delete;
  unique_fd& operator=(const unique_fd&) = delete;

  int get() const noexcept { return descriptor_; }

  int release() noexcept { return std::exchange(descriptor_, -1); }

 private:
  int descriptor_;
};

class sigpipe_mask_guard {
 public:
  sigpipe_mask_guard() {
    sigset_t set{};
    ::sigemptyset(&set);
    ::sigaddset(&set, SIGPIPE);
    REQUIRE_EQ(::pthread_sigmask(SIG_BLOCK, &set, &previous_), 0);
  }

  ~sigpipe_mask_guard() { ::pthread_sigmask(SIG_SETMASK, &previous_, nullptr); }

  sigpipe_mask_guard(const sigpipe_mask_guard&) = delete;
  sigpipe_mask_guard& operator=(const sigpipe_mask_guard&) = delete;

 private:
  sigset_t previous_{};
};

knet::endpoint loopback_endpoint(std::uint16_t port) {
  return REQUIRE_VALUE(knet::endpoint::in4("127.0.0.1", port));
}

void require_descriptor_open(int descriptor) {
  REQUIRE(::fcntl(descriptor, F_GETFD) != -1);
}

void require_descriptor_closed(int descriptor) {
  errno = 0;
  REQUIRE_EQ(::fcntl(descriptor, F_GETFD), -1);
  REQUIRE_EQ(errno, EBADF);
}

template <typename T>
T get_option(int descriptor, int level, int option) {
  T value{};
  socklen_t length = sizeof(value);
  REQUIRE_EQ(::getsockopt(descriptor, level, option, &value, &length), 0);
  REQUIRE_EQ(length, sizeof(value));
  return value;
}

void set_nonblocking(int descriptor) {
  const int flags = ::fcntl(descriptor, F_GETFL);
  REQUIRE(flags >= 0);
  REQUIRE_EQ(::fcntl(descriptor, F_SETFL, flags | O_NONBLOCK), 0);
}

std::pair<knet::socket, knet::socket> make_unix_stream_pair() {
  int descriptors[2]{};
  REQUIRE_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors),
             0);
  knet::socket first(descriptors[0]);
  knet::socket second(descriptors[1]);
  return {std::move(first), std::move(second)};
}

struct tcp_pair {
  knet::socket client;
  knet::socket server;
  knet::endpoint listener_endpoint;
  knet::endpoint client_endpoint;
};

tcp_pair make_connected_tcp_pair() {
  knet::socket listener(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(listener.reuseaddr(true));
  REQUIRE_OK(listener.bind(loopback_endpoint(0)));
  REQUIRE_OK(listener.listen());
  const auto listener_endpoint = REQUIRE_VALUE(listener.local_endpoint());

  knet::socket client(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(client.connect(listener_endpoint));
  const auto accepted = REQUIRE_VALUE(listener.accept());
  unique_fd accepted_guard(accepted);
  knet::socket server(accepted_guard.release());
  const auto client_endpoint = REQUIRE_VALUE(client.local_endpoint());

  return {std::move(client), std::move(server), listener_endpoint,
          client_endpoint};
}

struct udp_pair {
  knet::socket server;
  knet::socket client;
  knet::endpoint server_endpoint;
  knet::endpoint client_endpoint;
};

udp_pair make_bound_udp_pair() {
  knet::socket server(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
  REQUIRE_OK(server.bind(loopback_endpoint(0)));
  const auto server_endpoint = REQUIRE_VALUE(server.local_endpoint());

  knet::socket client(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
  REQUIRE_OK(client.bind(loopback_endpoint(0)));
  const auto client_endpoint = REQUIRE_VALUE(client.local_endpoint());

  return {std::move(server), std::move(client), server_endpoint,
          client_endpoint};
}

void test_construction_adoption_and_creation_errors() {
  knet::socket stream(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE(stream.fd() >= 0);
  REQUIRE_EQ(REQUIRE_VALUE(stream.type()), SOCK_STREAM);

  knet::socket datagram(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, IPPROTO_UDP);
  REQUIRE(datagram.fd() >= 0);
  REQUIRE_EQ(REQUIRE_VALUE(datagram.type()), SOCK_DGRAM);

  REQUIRE_THROWS_AS(([&] {
                      knet::socket invalid(static_cast<sa_family_t>(0x7fff),
                                           SOCK_STREAM, 0);
                      (void)invalid;
                    }()),
                    std::system_error);

  int descriptors[2]{};
  REQUIRE_EQ(::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors),
             0);
  {
    knet::socket adopted(descriptors[0]);
    REQUIRE_EQ(adopted.fd(), descriptors[0]);
    require_descriptor_open(descriptors[0]);
    REQUIRE_EQ(REQUIRE_VALUE(adopted.type()), SOCK_STREAM);
  }
  require_descriptor_closed(descriptors[0]);
  require_descriptor_open(descriptors[1]);
  REQUIRE_EQ(::close(descriptors[1]), 0);

  REQUIRE_SYSTEM_ERROR(knet::socket(-1), kBadFileDescriptor);

  int pipe_descriptors[2]{};
  REQUIRE_EQ(::pipe(pipe_descriptors), 0);
  unique_fd read_end(pipe_descriptors[0]);
  unique_fd write_end(pipe_descriptors[1]);
  REQUIRE_SYSTEM_ERROR(knet::socket(read_end.get()), kBadFileDescriptor);
  require_descriptor_open(read_end.get());
}

void test_move_semantics_and_destruction() {
  int descriptor = -1;
  {
    knet::socket source(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    descriptor = source.fd();
    knet::socket destination(std::move(source));

    REQUIRE_EQ(source.fd(), -1);
    REQUIRE_EQ(destination.fd(), descriptor);
    require_descriptor_open(descriptor);
  }
  require_descriptor_closed(descriptor);

  int first_descriptor = -1;
  int second_descriptor = -1;
  {
    knet::socket first(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    knet::socket second(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    first_descriptor = first.fd();
    second_descriptor = second.fd();

    first = std::move(second);
    REQUIRE_EQ(first.fd(), second_descriptor);
    REQUIRE_EQ(second.fd(), -1);
    require_descriptor_closed(first_descriptor);
    require_descriptor_open(second_descriptor);

    knet::socket* alias = &first;
    first = std::move(*alias);
    REQUIRE_EQ(first.fd(), second_descriptor);
    require_descriptor_open(second_descriptor);
  }
  require_descriptor_closed(second_descriptor);
}

void test_initial_queries_and_listener_lifecycle() {
  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE_FALSE(stream.error());
  REQUIRE_FALSE(REQUIRE_VALUE(stream.acceptconn()));

  const auto initial_local = REQUIRE_VALUE(stream.local_endpoint());
  REQUIRE_EQ(initial_local.family(), static_cast<sa_family_t>(AF_INET));
  REQUIRE_EQ(initial_local.to_string(), "0.0.0.0:0");

  const auto unconnected_peer = REQUIRE_ERROR(stream.peer_endpoint());
  REQUIRE_EQ(unconnected_peer, std::make_error_code(std::errc::not_connected));

  knet::socket ipv6(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  const auto ipv6_local = REQUIRE_VALUE(ipv6.local_endpoint());
  REQUIRE_EQ(ipv6_local.family(), static_cast<sa_family_t>(AF_INET6));
  REQUIRE_EQ(ipv6_local.to_string(), "[::]:0");

  knet::socket listener(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE_OK(listener.reuseaddr(true));
  REQUIRE_OK(listener.bind(loopback_endpoint(0)));
  const auto bound = REQUIRE_VALUE(listener.local_endpoint());
  const auto* bound_address =
      reinterpret_cast<const sockaddr_in*>(bound.addr());
  REQUIRE(bound_address != nullptr);
  REQUIRE(::ntohs(bound_address->sin_port) != 0);

  knet::socket duplicate(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto duplicate_error = duplicate.bind(bound);
  REQUIRE_EQ(duplicate_error, std::make_error_code(std::errc::address_in_use));
  REQUIRE_EQ(&duplicate_error.category(), &std::generic_category());

  REQUIRE_FALSE(REQUIRE_VALUE(listener.acceptconn()));
  REQUIRE_OK(listener.listen());
  REQUIRE(REQUIRE_VALUE(listener.acceptconn()));

  knet::socket client(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE_OK(client.connect(bound));

  knet::endpoint accepted_peer;
  const auto accepted = REQUIRE_VALUE(
      listener.accept(SOCK_CLOEXEC | SOCK_NONBLOCK, &accepted_peer));
  unique_fd accepted_guard(accepted);

  const int status_flags = ::fcntl(accepted, F_GETFL);
  REQUIRE(status_flags >= 0);
  REQUIRE((status_flags & O_NONBLOCK) != 0);
  const int descriptor_flags = ::fcntl(accepted, F_GETFD);
  REQUIRE(descriptor_flags >= 0);
  REQUIRE((descriptor_flags & FD_CLOEXEC) != 0);

  knet::socket server(accepted_guard.release());
  const auto server_peer = REQUIRE_VALUE(server.peer_endpoint());
  const auto client_peer = REQUIRE_VALUE(client.peer_endpoint());
  const auto client_local = REQUIRE_VALUE(client.local_endpoint());

  REQUIRE_EQ(client_peer.to_string(), bound.to_string());
  REQUIRE_EQ(accepted_peer.to_string(), client_local.to_string());
  REQUIRE_EQ(server_peer.to_string(), client_local.to_string());
  REQUIRE_FALSE(REQUIRE_VALUE(server.acceptconn()));
  REQUIRE_FALSE(client.error());
  REQUIRE_FALSE(server.error());
}

void test_connection_errors_and_so_error_clearing() {
  knet::socket reserved(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  REQUIRE_OK(reserved.bind(loopback_endpoint(0)));
  const auto reserved_endpoint = REQUIRE_VALUE(reserved.local_endpoint());

  knet::socket refusing(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto refused = refusing.connect(reserved_endpoint);
  REQUIRE_EQ(refused, std::make_error_code(std::errc::connection_refused));
  REQUIRE_EQ(&refused.category(), &std::generic_category());

  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  REQUIRE_GENERIC_ERROR(datagram.listen());

  knet::socket non_listener(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
  const auto accept_error = REQUIRE_ERROR(non_listener.accept());
  REQUIRE_EQ(accept_error, std::make_error_code(std::errc::invalid_argument));

  knet::socket pending_client(AF_INET, SOCK_STREAM | SOCK_NONBLOCK,
                              IPPROTO_TCP);
  const auto connect_error = pending_client.connect(reserved_endpoint);
  REQUIRE_EQ(connect_error,
             std::make_error_code(std::errc::operation_in_progress));

  pollfd poll_descriptor{};
  poll_descriptor.fd = pending_client.fd();
  poll_descriptor.events = POLLOUT;
  REQUIRE_EQ(::poll(&poll_descriptor, 1, 2000), 1);
  REQUIRE((poll_descriptor.revents & (POLLERR | POLLHUP)) != 0);

  const auto pending_error = pending_client.error();
  REQUIRE_EQ(pending_error,
             std::make_error_code(std::errc::connection_refused));
  REQUIRE_FALSE(pending_client.error());
}

void test_stream_datagram_io_and_flags() {
  auto pair = make_connected_tcp_pair();

  constexpr std::string_view message = "hello";
  const auto sent = pair.client.send(message.data(), message.size());
  REQUIRE_EQ(REQUIRE_VALUE(sent), static_cast<ssize_t>(message.size()));

  char peek_storage[8]{};
  const auto peeked =
      pair.server.peek(peek_storage, sizeof(peek_storage), MSG_DONTWAIT);
  REQUIRE_EQ(REQUIRE_VALUE(peeked), static_cast<ssize_t>(message.size()));
  REQUIRE_EQ(std::string_view(peek_storage, message.size()), message);

  char receive_storage[8]{};
  const auto received =
      pair.server.recv(receive_storage, sizeof(receive_storage), MSG_DONTWAIT);
  REQUIRE_EQ(REQUIRE_VALUE(received), static_cast<ssize_t>(message.size()));
  REQUIRE_EQ(std::string_view(receive_storage, message.size()), message);

  const auto drained =
      pair.server.recv(receive_storage, sizeof(receive_storage), MSG_DONTWAIT);
  REQUIRE_ERROR(drained);
  REQUIRE_EQ(drained.error(), kTryAgain);

  REQUIRE_OK(pair.client.send_all("abc", 3));
  REQUIRE_OK(pair.client.send_all("defgh", 5));
  std::array<char, 8> all_storage{};
  const auto all = pair.server.recv_all(all_storage.data(), all_storage.size());
  REQUIRE_EQ(REQUIRE_VALUE(all), 8);
  REQUIRE_EQ(std::string_view(all_storage.data(), all_storage.size()),
             "abcdefgh");

  REQUIRE_OK(pair.server.shutdown_write());
  char eof_storage{};
  const auto eof = pair.client.recv(&eof_storage, sizeof(eof_storage));
  REQUIRE_EQ(REQUIRE_VALUE(eof), 0);

  auto udp = make_bound_udp_pair();
  constexpr std::string_view datagram = "datagram";
  const auto datagram_sent =
      udp.client.sendto(datagram.data(), datagram.size(), udp.server_endpoint);
  REQUIRE_EQ(REQUIRE_VALUE(datagram_sent),
             static_cast<ssize_t>(datagram.size()));

  char truncated[4]{};
  knet::endpoint sender;
  const auto peeked_datagram = udp.server.peekfrom(
      truncated, sizeof(truncated), &sender, MSG_DONTWAIT | MSG_TRUNC);
  REQUIRE_EQ(REQUIRE_VALUE(peeked_datagram),
             static_cast<ssize_t>(datagram.size()));
  REQUIRE_EQ(std::string_view(truncated, sizeof(truncated)),
             datagram.substr(0, sizeof(truncated)));
  REQUIRE_EQ(sender.to_string(), udp.client_endpoint.to_string());

  char full_datagram[32]{};
  const auto got_datagram = udp.server.recvfrom(
      full_datagram, sizeof(full_datagram), &sender, MSG_DONTWAIT);
  REQUIRE_EQ(REQUIRE_VALUE(got_datagram),
             static_cast<ssize_t>(datagram.size()));
  REQUIRE_EQ(std::string_view(full_datagram, datagram.size()), datagram);
  REQUIRE_EQ(sender.to_string(), udp.client_endpoint.to_string());

  const auto no_datagram = udp.server.recvfrom(
      full_datagram, sizeof(full_datagram), nullptr, MSG_DONTWAIT);
  REQUIRE_ERROR(no_datagram);
  REQUIRE_EQ(no_datagram.error(), kTryAgain);

  const auto zero_sent =
      udp.client.sendto(datagram.data(), 0, udp.server_endpoint);
  REQUIRE_EQ(REQUIRE_VALUE(zero_sent), 0);
  knet::endpoint zero_sender;
  const auto zero_received =
      udp.server.recvfrom(full_datagram, 1, &zero_sender, MSG_DONTWAIT);
  REQUIRE_EQ(REQUIRE_VALUE(zero_received), 0);
  REQUIRE_EQ(zero_sender.to_string(), udp.client_endpoint.to_string());

  constexpr std::string_view oversized = "0123456789";
  REQUIRE_OK(udp.client.sendto(oversized.data(), oversized.size(),
                               udp.server_endpoint));
  char prefix[3]{};
  const auto truncated_recv =
      udp.server.recv(prefix, sizeof(prefix), MSG_DONTWAIT | MSG_TRUNC);
  REQUIRE_EQ(REQUIRE_VALUE(truncated_recv),
             static_cast<ssize_t>(oversized.size()));
  REQUIRE_EQ(std::string_view(prefix, sizeof(prefix)),
             oversized.substr(0, sizeof(prefix)));

  constexpr std::string_view one_datagram = "one-shot";
  REQUIRE_OK(udp.client.sendto(one_datagram.data(), one_datagram.size(),
                               udp.server_endpoint));
  std::array<char, 16> wait_all_storage{};
  const auto one = udp.server.recv_all(wait_all_storage.data(),
                                       wait_all_storage.size(), MSG_DONTWAIT);
  REQUIRE_EQ(REQUIRE_VALUE(one), static_cast<ssize_t>(one_datagram.size()));
  REQUIRE_EQ(std::string_view(wait_all_storage.data(), one_datagram.size()),
             one_datagram);
}

void test_send_all_semantics_and_transient_retry() {
  auto [sender, receiver] = make_unix_stream_pair();

  std::size_t sent_before_failure = 77;
  const char* no_data = nullptr;
  const auto empty = sender.send_all(no_data, 0, 0, &sent_before_failure);
  REQUIRE_EQ(REQUIRE_VALUE(empty), 0);
  REQUIRE_EQ(sent_before_failure, 77U);

  const std::string payload(8192, 'x');
  const auto sent =
      sender.send_all(payload.data(), payload.size(), 0, &sent_before_failure);
  REQUIRE_EQ(REQUIRE_VALUE(sent), static_cast<ssize_t>(payload.size()));
  REQUIRE_EQ(sent_before_failure, 77U);

  std::string received(payload.size(), '\0');
  const auto all = receiver.recv_all(received.data(), received.size());
  REQUIRE_EQ(REQUIRE_VALUE(all), static_cast<ssize_t>(payload.size()));
  REQUIRE_EQ(received, payload);

  constexpr int ignored_flag = 1 << 29;
  const auto flagged_send = sender.send_all("z", 1, ignored_flag);
  REQUIRE_EQ(REQUIRE_VALUE(flagged_send), 1);
  char flagged_byte{};
  REQUIRE_EQ(REQUIRE_VALUE(receiver.recv(&flagged_byte, 1)), 1);
  REQUIRE_EQ(flagged_byte, 'z');

  knet::socket moved_from(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  knet::socket owner(std::move(moved_from));
  std::size_t failed_after = 99;
  const auto failed = moved_from.send_all("a", 1, 0, &failed_after);
  const auto failed_error = REQUIRE_ERROR(failed);
  REQUIRE_EQ(failed_error, kBadFileDescriptor);
  REQUIRE_EQ(failed_after, 0U);

  auto [backpressure_sender, backpressure_receiver] = make_unix_stream_pair();
  set_nonblocking(backpressure_sender.fd());
  set_nonblocking(backpressure_receiver.fd());

  const int buffer_size = 4096;
  REQUIRE_EQ(::setsockopt(backpressure_sender.fd(), SOL_SOCKET, SO_SNDBUF,
                          &buffer_size, sizeof(buffer_size)),
             0);
  REQUIRE_EQ(::setsockopt(backpressure_receiver.fd(), SOL_SOCKET, SO_RCVBUF,
                          &buffer_size, sizeof(buffer_size)),
             0);

  std::array<char, 4096> filler{};
  std::size_t filled = 0;
  while (filled < 16U * 1024U * 1024U) {
    const auto result =
        backpressure_sender.send(filler.data(), filler.size(), MSG_DONTWAIT);
    if (!result.has_value()) {
      REQUIRE_EQ(result.error(), kTryAgain);
      break;
    }
    REQUIRE(*result > 0);
    filled += static_cast<std::size_t>(*result);
  }
  REQUIRE(filled > 0);

  const std::string final_payload(4096, 'p');
  const std::size_t expected_total = filled + final_payload.size();
  std::atomic<bool> start_reader{false};
  std::atomic<bool> stop_reader{false};
  std::atomic<std::size_t> received_count{0};
  std::exception_ptr reader_error;

  std::thread reader([&] {
    try {
      while (!start_reader.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }
      std::this_thread::sleep_for(25ms);

      const auto deadline = std::chrono::steady_clock::now() + 3s;
      std::array<char, 4096> drain{};
      while (received_count.load(std::memory_order_relaxed) < expected_total &&
             !stop_reader.load(std::memory_order_acquire) &&
             std::chrono::steady_clock::now() < deadline) {
        const auto got = backpressure_receiver.recv(drain.data(), drain.size(),
                                                    MSG_DONTWAIT);
        if (got.has_value()) {
          REQUIRE(*got > 0);
          received_count.fetch_add(static_cast<std::size_t>(*got),
                                   std::memory_order_relaxed);
        } else {
          REQUIRE_EQ(got.error(), kTryAgain);
          std::this_thread::yield();
        }
      }
    } catch (...) {
      reader_error = std::current_exception();
      stop_reader.store(true, std::memory_order_release);
      ::shutdown(backpressure_sender.fd(), SHUT_RDWR);
      ::shutdown(backpressure_receiver.fd(), SHUT_RDWR);
    }
  });

  start_reader.store(true, std::memory_order_release);
  const auto send_result =
      backpressure_sender.send_all(final_payload.data(), final_payload.size());
  if (!send_result.has_value()) {
    stop_reader.store(true, std::memory_order_release);
  }
  reader.join();
  if (reader_error) {
    std::rethrow_exception(reader_error);
  }

  REQUIRE_EQ(REQUIRE_VALUE(send_result),
             static_cast<ssize_t>(final_payload.size()));
  REQUIRE_EQ(received_count.load(std::memory_order_acquire), expected_total);
}

void test_sigpipe_suppression_for_send_variants() {
  sigpipe_mask_guard mask_guard;
  sigset_t pending{};
  REQUIRE_EQ(::sigpending(&pending), 0);
  REQUIRE_FALSE(::sigismember(&pending, SIGPIPE));

  auto require_no_pending_sigpipe = [&] {
    sigset_t current{};
    REQUIRE_EQ(::sigpending(&current), 0);
    REQUIRE_FALSE(::sigismember(&current, SIGPIPE));
  };

  {
    int descriptors[2]{};
    REQUIRE_EQ(
        ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors), 0);
    knet::socket sender(descriptors[0]);
    REQUIRE_EQ(::close(descriptors[1]), 0);
    char payload = 's';
    const auto result = sender.send(&payload, sizeof(payload));
    REQUIRE_ERROR(result);
    REQUIRE_EQ(result.error(), kBrokenPipe);
    require_no_pending_sigpipe();
  }

  {
    int descriptors[2]{};
    REQUIRE_EQ(
        ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors), 0);
    knet::socket sender(descriptors[0]);
    REQUIRE_EQ(::close(descriptors[1]), 0);
    char payload = 't';
    sockaddr_storage no_destination_storage{};
    const knet::endpoint no_destination(no_destination_storage, 0);
    const auto result =
        sender.sendto(&payload, sizeof(payload), no_destination);
    REQUIRE_ERROR(result);
    REQUIRE_EQ(result.error(), kBrokenPipe);
    require_no_pending_sigpipe();
  }

  {
    int descriptors[2]{};
    REQUIRE_EQ(
        ::socketpair(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0, descriptors), 0);
    knet::socket sender(descriptors[0]);
    REQUIRE_EQ(::close(descriptors[1]), 0);
    char payload = 'm';
    knet::sockmsg_iobuf view(&payload, sizeof(payload));
    knet::sockmsg_header header(view);
    const auto result = sender.sendmsg(header);
    REQUIRE_ERROR(result);
    REQUIRE_EQ(result.error(), kBrokenPipe);
    require_no_pending_sigpipe();
  }
}

void test_shutdown_helpers_and_errors() {
  {
    auto pair = make_connected_tcp_pair();
    REQUIRE_OK(pair.server.send_all("tail", 4));
    REQUIRE_OK(pair.server.shutdown_write());
    require_descriptor_open(pair.server.fd());

    char tail[4]{};
    REQUIRE_EQ(REQUIRE_VALUE(pair.client.recv_all(tail, sizeof(tail))), 4);
    REQUIRE_EQ(std::string_view(tail, sizeof(tail)), "tail");

    char eof{};
    REQUIRE_EQ(REQUIRE_VALUE(pair.client.recv(&eof, sizeof(eof))), 0);

    const auto send_after = pair.server.send("x", 1);
    REQUIRE_ERROR(send_after);
    REQUIRE_EQ(send_after.error(), kBrokenPipe);

    REQUIRE_OK(pair.client.send_all("ack", 3));
    std::array<char, 3> ack{};
    REQUIRE_EQ(REQUIRE_VALUE(pair.server.recv(ack.data(), ack.size())), 3);
    REQUIRE_EQ(std::string_view(ack.data(), ack.size()), "ack");
  }

  {
    auto pair = make_connected_tcp_pair();
    REQUIRE_OK(pair.server.shutdown_read());
    char byte{};
    REQUIRE_EQ(
        REQUIRE_VALUE(pair.server.recv(&byte, sizeof(byte), MSG_DONTWAIT)), 0);
    REQUIRE_OK(pair.server.send_all("ok", 2));
    char received[2]{};
    REQUIRE_EQ(REQUIRE_VALUE(pair.client.recv(received, sizeof(received))), 2);
    REQUIRE_EQ(std::string_view(received, sizeof(received)), "ok");
  }

  {
    auto pair = make_connected_tcp_pair();
    REQUIRE_OK(pair.server.shutdown_both());
    char byte{};
    REQUIRE_EQ(REQUIRE_VALUE(pair.client.recv(&byte, sizeof(byte))), 0);
    REQUIRE_EQ(
        REQUIRE_VALUE(pair.server.recv(&byte, sizeof(byte), MSG_DONTWAIT)), 0);
    const auto send_after = pair.server.send(&byte, sizeof(byte));
    REQUIRE_ERROR(send_after);
    REQUIRE_EQ(send_after.error(), kBrokenPipe);
  }

  {
    auto pair = make_connected_tcp_pair();
    const auto invalid = pair.client.shutdown(0x7fff);
    REQUIRE_EQ(invalid, std::make_error_code(std::errc::invalid_argument));
    REQUIRE_EQ(&invalid.category(), &std::generic_category());
  }

  {
    knet::socket unconnected(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    const auto error = unconnected.shutdown_both();
    REQUIRE_EQ(error, std::make_error_code(std::errc::not_connected));
  }
}

void test_sendmsg_recvmsg_stream_and_datagram() {
  {
    auto pair = make_connected_tcp_pair();
    std::string first_send = "hello";
    std::string second_send = "world";
    std::array<knet::sockmsg_iobuf, 2> send_views{
        knet::sockmsg_iobuf(first_send.data(), first_send.size()),
        knet::sockmsg_iobuf(second_send.data(), second_send.size()),
    };
    knet::sockmsg_header send_header(send_views);
    REQUIRE_EQ(send_header.msghdr()->msg_iovlen, send_views.size());

    REQUIRE_EQ(REQUIRE_VALUE(pair.client.sendmsg(send_header)), 10);

    std::array<char, 4> first_recv{};
    std::array<char, 6> second_recv{};
    std::array<knet::sockmsg_iobuf, 2> recv_views{
        knet::sockmsg_iobuf(first_recv.data(), first_recv.size()),
        knet::sockmsg_iobuf(second_recv.data(), second_recv.size()),
    };
    knet::sockmsg_header recv_header(recv_views);
    REQUIRE_EQ(REQUIRE_VALUE(pair.server.recvmsg(recv_header, MSG_DONTWAIT)),
               10);
    REQUIRE_EQ(std::string_view(first_recv.data(), first_recv.size()), "hell");
    REQUIRE_EQ(std::string_view(second_recv.data(), second_recv.size()),
               "oworld");

    const auto drained = pair.server.recvmsg(recv_header, MSG_DONTWAIT);
    REQUIRE_ERROR(drained);
    REQUIRE_EQ(drained.error(), kTryAgain);

    REQUIRE_OK(pair.server.shutdown_write());
    REQUIRE_EQ(REQUIRE_VALUE(pair.client.recvmsg(recv_header)), 0);
  }

  {
    auto udp = make_bound_udp_pair();
    std::string first = "hello";
    std::string second = "world";
    std::array<knet::sockmsg_iobuf, 2> send_views{
        knet::sockmsg_iobuf(first.data(), first.size()),
        knet::sockmsg_iobuf(second.data(), second.size()),
    };
    knet::endpoint destination = udp.server_endpoint;
    knet::sockmsg_header send_header(destination, send_views);
    REQUIRE_EQ(REQUIRE_VALUE(udp.client.sendmsg(send_header)), 10);

    std::array<char, 10> peek_storage{};
    knet::sockmsg_iobuf peek_view(peek_storage.data(), peek_storage.size());
    knet::endpoint sender;
    knet::sockmsg_header peek_header(sender, peek_view);
    REQUIRE_EQ(
        REQUIRE_VALUE(udp.server.recvmsg(peek_header, MSG_PEEK | MSG_DONTWAIT)),
        10);
    REQUIRE_EQ(std::string_view(peek_storage.data(), peek_storage.size()),
               "helloworld");
    REQUIRE_EQ(sender.to_string(), udp.client_endpoint.to_string());

    std::array<char, 10> receive_storage{};
    knet::sockmsg_iobuf receive_view(receive_storage.data(),
                                     receive_storage.size());
    knet::sockmsg_header receive_header(sender, receive_view);
    REQUIRE_EQ(REQUIRE_VALUE(udp.server.recvmsg(receive_header, MSG_DONTWAIT)),
               10);
    REQUIRE_EQ(std::string_view(receive_storage.data(), receive_storage.size()),
               "helloworld");

    knet::sockmsg_iobuf empty_view(nullptr, 0);
    knet::sockmsg_header empty_send_header(destination, empty_view);
    REQUIRE_EQ(REQUIRE_VALUE(udp.client.sendmsg(empty_send_header)), 0);

    std::array<char, 1> empty_storage{};
    knet::sockmsg_iobuf empty_receive_view(empty_storage.data(),
                                           empty_storage.size());
    knet::sockmsg_header empty_receive_header(sender, empty_receive_view);
    REQUIRE_EQ(REQUIRE_VALUE(udp.server.recvmsg(empty_receive_header)), 0);
    REQUIRE_EQ(sender.to_string(), udp.client_endpoint.to_string());

    constexpr std::string_view oversized = "0123456789ab";
    REQUIRE_OK(udp.client.sendto(oversized.data(), oversized.size(),
                                 udp.server_endpoint));
    std::array<char, 3> short_storage{};
    knet::sockmsg_iobuf short_view(short_storage.data(), short_storage.size());
    knet::sockmsg_header short_header(sender, short_view);
    REQUIRE_EQ(REQUIRE_VALUE(
                   udp.server.recvmsg(short_header, MSG_DONTWAIT | MSG_TRUNC)),
               static_cast<ssize_t>(oversized.size()));
    REQUIRE_EQ(std::string_view(short_storage.data(), short_storage.size()),
               oversized.substr(0, short_storage.size()));

    std::string no_destination_payload = "x";
    knet::sockmsg_iobuf no_destination_view(no_destination_payload.data(),
                                            no_destination_payload.size());
    knet::sockmsg_header no_destination_header(no_destination_view);
    const auto missing_destination = udp.client.sendmsg(no_destination_header);
    REQUIRE_ERROR(missing_destination);
    REQUIRE_EQ(missing_destination.error(),
               std::make_error_code(std::errc::destination_address_required));
  }
}

void test_recvmsg_control_messages() {
  {
    auto [sender, receiver] = make_unix_stream_pair();
    int pipe_descriptors[2]{};
    REQUIRE_EQ(::pipe2(pipe_descriptors, O_CLOEXEC), 0);
    unique_fd pipe_read(pipe_descriptors[0]);
    unique_fd pipe_write(pipe_descriptors[1]);

    std::string payload = "descriptor";
    knet::sockmsg_iobuf send_view(payload.data(), payload.size());
    knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, int> send_control(
        pipe_read.get());
    knet::sockmsg_header send_header(send_view, send_control);
    REQUIRE_EQ(REQUIRE_VALUE(sender.sendmsg(send_header)),
               static_cast<ssize_t>(payload.size()));

    std::array<char, 16> receive_storage{};
    knet::sockmsg_iobuf receive_view(receive_storage.data(),
                                     receive_storage.size());
    knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, int> receive_control(-1);
    knet::sockmsg_header receive_header(receive_view, receive_control);
    REQUIRE_EQ(REQUIRE_VALUE(receiver.recvmsg(receive_header,
                                              MSG_DONTWAIT | MSG_CMSG_CLOEXEC)),
               static_cast<ssize_t>(payload.size()));
    REQUIRE_EQ(std::string_view(receive_storage.data(), payload.size()),
               payload);

    msghdr* raw = receive_header.msghdr();
    const cmsghdr* control = CMSG_FIRSTHDR(raw);
    REQUIRE(control != nullptr);
    REQUIRE_EQ(control->cmsg_level, SOL_SOCKET);
    REQUIRE_EQ(control->cmsg_type, static_cast<int>(SCM_RIGHTS));
    REQUIRE(control->cmsg_len >= CMSG_LEN(sizeof(int)));

    int received_descriptor = -1;
    std::memcpy(&received_descriptor, CMSG_DATA(control),
                sizeof(received_descriptor));
    unique_fd received_guard(received_descriptor);
    REQUIRE(received_descriptor >= 0);
    const int descriptor_flags = ::fcntl(received_descriptor, F_GETFD);
    REQUIRE(descriptor_flags >= 0);
    REQUIRE((descriptor_flags & FD_CLOEXEC) != 0);

    const char byte = 'k';
    REQUIRE_EQ(::write(pipe_write.get(), &byte, sizeof(byte)), 1);
    char read_byte{};
    REQUIRE_EQ(::read(received_descriptor, &read_byte, sizeof(read_byte)), 1);
    REQUIRE_EQ(read_byte, byte);
  }

  {
    auto [sender, receiver] = make_unix_stream_pair();
    int pipe_descriptors[2]{};
    REQUIRE_EQ(::pipe2(pipe_descriptors, O_CLOEXEC), 0);
    unique_fd pipe_read(pipe_descriptors[0]);
    unique_fd pipe_write(pipe_descriptors[1]);

    char payload = 'c';
    knet::sockmsg_iobuf send_view(&payload, sizeof(payload));
    knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, int> send_control(
        pipe_read.get());
    knet::sockmsg_header send_header(send_view, send_control);
    REQUIRE_EQ(REQUIRE_VALUE(sender.sendmsg(send_header)), 1);

    char receive_storage{};
    knet::sockmsg_iobuf receive_view(&receive_storage, sizeof(receive_storage));
    knet::sockmsg_header receive_header(receive_view);
    REQUIRE_EQ(REQUIRE_VALUE(receiver.recvmsg(receive_header,
                                              MSG_DONTWAIT | MSG_CMSG_CLOEXEC)),
               1);
    REQUIRE_EQ(receive_storage, payload);
    REQUIRE((receive_header.msghdr()->msg_flags & MSG_CTRUNC) != 0);
  }

  {
    auto udp = make_bound_udp_pair();
    REQUIRE_OK(udp.server.timestampns(true));

    const char payload = 't';
    REQUIRE_EQ(REQUIRE_VALUE(udp.client.sendto(&payload, sizeof(payload),
                                               udp.server_endpoint)),
               1);

    char receive_storage{};
    knet::sockmsg_iobuf receive_view(&receive_storage, sizeof(receive_storage));
    timespec timestamp{};
    knet::sockmsg_control<SOL_SOCKET, SCM_TIMESTAMPNS, timespec>
        timestamp_control(timestamp);
    knet::sockmsg_header receive_header(receive_view, timestamp_control);
    REQUIRE_EQ(REQUIRE_VALUE(udp.server.recvmsg(receive_header, MSG_DONTWAIT)),
               1);
    REQUIRE_EQ(receive_storage, payload);

    const cmsghdr* control = CMSG_FIRSTHDR(receive_header.msghdr());
    REQUIRE(control != nullptr);
    REQUIRE_EQ(control->cmsg_level, SOL_SOCKET);
    REQUIRE_EQ(control->cmsg_type, static_cast<int>(SCM_TIMESTAMPNS));
  }
}

void test_socket_options_and_error_propagation() {
  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);

  REQUIRE_OK(stream.reuseaddr(true));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEADDR), 1);
  REQUIRE_OK(stream.reuseaddr(false));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEADDR), 0);

  REQUIRE_OK(stream.reuseport(true));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEPORT), 1);
  REQUIRE_OK(stream.reuseport(false));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEPORT), 0);

  REQUIRE_OK(stream.recvtimeout(2, 500000));
  auto receive_timeout =
      get_option<timeval>(stream.fd(), SOL_SOCKET, SO_RCVTIMEO);
  REQUIRE_EQ(receive_timeout.tv_sec, 2);
  REQUIRE_EQ(receive_timeout.tv_usec, 500000);
  REQUIRE_OK(stream.recvtimeout(0, 0));
  receive_timeout = get_option<timeval>(stream.fd(), SOL_SOCKET, SO_RCVTIMEO);
  REQUIRE_EQ(receive_timeout.tv_sec, 0);
  REQUIRE_EQ(receive_timeout.tv_usec, 0);

  REQUIRE_OK(stream.sendtimeout(3, 250000));
  const auto send_timeout =
      get_option<timeval>(stream.fd(), SOL_SOCKET, SO_SNDTIMEO);
  REQUIRE_EQ(send_timeout.tv_sec, 3);
  REQUIRE_EQ(send_timeout.tv_usec, 250000);

  REQUIRE_OK(stream.tcp_user_timeout(1500));
  REQUIRE_EQ(get_option<unsigned int>(stream.fd(), SOL_TCP, TCP_USER_TIMEOUT),
             1500U);

  REQUIRE_OK(stream.tcp_nodelay(true));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_NODELAY), 1);
  REQUIRE_OK(stream.tcp_nodelay(false));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_NODELAY), 0);

  REQUIRE_OK(stream.tcp_keepalive(true, 30, 10, 5));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_KEEPALIVE), 1);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPIDLE), 30);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPINTVL), 10);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPCNT), 5);

  REQUIRE_OK(stream.tcp_keepalive(false, -1, -1, -1));
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_SOCKET, SO_KEEPALIVE), 0);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPIDLE), 30);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPINTVL), 10);
  REQUIRE_EQ(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPCNT), 5);

  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

  REQUIRE_OK(datagram.timestampns(true));
  REQUIRE_EQ(get_option<int>(datagram.fd(), SOL_SOCKET, SO_TIMESTAMPNS), 1);
  REQUIRE_OK(datagram.timestampns(false));
  REQUIRE_EQ(get_option<int>(datagram.fd(), SOL_SOCKET, SO_TIMESTAMPNS), 0);

  REQUIRE_OK(datagram.ip_pktinfo(true));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_PKTINFO), 1);
  REQUIRE_OK(datagram.ip_pktinfo(false));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_PKTINFO), 0);

  REQUIRE_OK(datagram.ip_recvttl(true));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTTL), 1);
  REQUIRE_OK(datagram.ip_recvttl(false));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTTL), 0);

  REQUIRE_OK(datagram.ip_recvtos(true));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTOS), 1);
  REQUIRE_OK(datagram.ip_recvtos(false));
  REQUIRE_EQ(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTOS), 0);

  REQUIRE_GENERIC_ERROR(datagram.tcp_user_timeout(1000));
  REQUIRE_GENERIC_ERROR(datagram.tcp_nodelay(true));
  REQUIRE_GENERIC_ERROR(datagram.tcp_keepalive(true, 30, 10, 5));

  REQUIRE_GENERIC_ERROR(stream.tcp_keepalive(true, -1, 10, 5));
  REQUIRE_GENERIC_ERROR(stream.tcp_keepalive(true, 30, -1, 5));
  REQUIRE_GENERIC_ERROR(stream.tcp_keepalive(true, 30, 10, -1));
  REQUIRE_GENERIC_ERROR(stream.recvtimeout(1, 1000000));
}

void test_moved_from_socket_reports_ebadf_everywhere() {
  knet::socket source(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  knet::socket owner(std::move(source));
  REQUIRE(owner.fd() >= 0);
  REQUIRE_EQ(source.fd(), -1);

  auto require_ebadf = [&](std::error_code error) {
    REQUIRE_EQ(error, kBadFileDescriptor);
    REQUIRE_EQ(&error.category(), &std::generic_category());
  };
  auto require_unexpected_ebadf = [&](auto&& result) {
    require_ebadf(REQUIRE_ERROR(result));
  };

  const auto remote = loopback_endpoint(80);
  require_ebadf(source.bind(remote));
  require_ebadf(source.listen());
  require_ebadf(source.connect(remote));
  require_unexpected_ebadf(source.accept());

  char byte = 0;
  require_unexpected_ebadf(source.recv(&byte, sizeof(byte)));
  require_unexpected_ebadf(source.recv_all(&byte, sizeof(byte)));
  require_unexpected_ebadf(source.peek(&byte, sizeof(byte)));
  require_unexpected_ebadf(source.send(&byte, sizeof(byte)));
  require_unexpected_ebadf(source.recvfrom(&byte, sizeof(byte), nullptr));
  require_unexpected_ebadf(source.peekfrom(&byte, sizeof(byte), nullptr));
  require_unexpected_ebadf(source.sendto(&byte, sizeof(byte), remote));

  knet::sockmsg_iobuf view(&byte, sizeof(byte));
  knet::sockmsg_header message(view);
  require_unexpected_ebadf(source.recvmsg(message));
  require_unexpected_ebadf(source.sendmsg(message));

  std::size_t sent_before_failure = 42;
  const auto send_all_result =
      source.send_all(&byte, sizeof(byte), 0, &sent_before_failure);
  require_ebadf(REQUIRE_ERROR(send_all_result));
  REQUIRE_EQ(sent_before_failure, 0U);

  require_ebadf(source.shutdown(SHUT_RDWR));
  require_ebadf(source.shutdown_read());
  require_ebadf(source.shutdown_write());
  require_ebadf(source.shutdown_both());

  require_unexpected_ebadf(source.local_endpoint());
  require_unexpected_ebadf(source.peer_endpoint());
  require_ebadf(source.error());
  require_unexpected_ebadf(source.type());
  require_unexpected_ebadf(source.acceptconn());

  require_ebadf(source.reuseaddr(true));
  require_ebadf(source.reuseport(true));
  require_ebadf(source.timestampns(true));
  require_ebadf(source.recvtimeout(1, 0));
  require_ebadf(source.sendtimeout(1, 0));
  require_ebadf(source.ip_pktinfo(true));
  require_ebadf(source.ip_recvttl(true));
  require_ebadf(source.ip_recvtos(true));
  require_ebadf(source.tcp_user_timeout(1000));
  require_ebadf(source.tcp_nodelay(true));
  require_ebadf(source.tcp_keepalive(true, 30, 10, 5));
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"construction, adoption, and creation errors",
       test_construction_adoption_and_creation_errors},
      {"move semantics and destruction", test_move_semantics_and_destruction},
      {"initial queries and listener lifecycle",
       test_initial_queries_and_listener_lifecycle},
      {"connection errors and SO_ERROR clearing",
       test_connection_errors_and_so_error_clearing},
      {"stream and datagram I/O and flags", test_stream_datagram_io_and_flags},
      {"send_all semantics and transient retry",
       test_send_all_semantics_and_transient_retry},
      {"SIGPIPE suppression for send variants",
       test_sigpipe_suppression_for_send_variants},
      {"shutdown helpers and errors", test_shutdown_helpers_and_errors},
      {"sendmsg and recvmsg for streams and datagrams",
       test_sendmsg_recvmsg_stream_and_datagram},
      {"recvmsg control messages", test_recvmsg_control_messages},
      {"socket options and error propagation",
       test_socket_options_and_error_propagation},
      {"moved-from socket reports EBADF everywhere",
       test_moved_from_socket_reports_ebadf_everywhere},
  });
}
