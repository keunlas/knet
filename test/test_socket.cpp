#ifdef NDEBUG
#error "test_socket.cpp must be compiled with assertions enabled"
#endif

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <signal.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <array>
#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include "knet/socket.h"
#include "knet/socket_message.h"

namespace {

static_assert(!std::is_copy_constructible_v<knet::socket>);
static_assert(!std::is_copy_assignable_v<knet::socket>);
static_assert(std::is_nothrow_move_constructible_v<knet::socket>);
static_assert(std::is_nothrow_move_assignable_v<knet::socket>);
static_assert(noexcept(std::declval<const knet::socket&>().fd()));
static_assert(std::is_convertible_v<iovec, knet::sockmsg_iobuf>);
static_assert(std::is_convertible_v<knet::sockmsg_iobuf, iovec>);
static_assert(
    std::is_nothrow_constructible_v<knet::sockmsg_iobuf, const iovec&>);

sockaddr_in make_ipv4(std::string_view address, std::uint16_t port) {
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = ::htons(port);
  const std::string text(address);
  const int rc = ::inet_pton(AF_INET, text.c_str(), &sa.sin_addr);
  assert(rc == 1);
  (void)rc;
  return sa;
}

knet::endpoint make_ipv4_endpoint(std::string_view address,
                                  std::uint16_t port) {
  auto sa = make_ipv4(address, port);
  return knet::endpoint(&sa, sizeof(sa));
}

template <typename T>
T expect_value(const std::expected<T, std::error_code>& result) {
  assert(result.has_value());
  return *result;
}

void assert_success(const std::error_code& error) { assert(!error); }

template <typename T>
T get_option(int fd, int level, int option) {
  T value{};
  socklen_t len = sizeof(value);
  assert(::getsockopt(fd, level, option, &value, &len) == 0);
  assert(len == sizeof(value));
  return value;
}

void assert_descriptor_open(int fd) { assert(::fcntl(fd, F_GETFD) != -1); }

void assert_descriptor_closed(int fd) {
  errno = 0;
  const int flags = ::fcntl(fd, F_GETFD);
  const int saved_errno = errno;
  assert(flags == -1);
  assert(saved_errno == EBADF);
}

std::uint16_t reserve_unused_tcp_port() {
  knet::socket probe(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(probe.bind(make_ipv4_endpoint("127.0.0.1", 0)));

  const auto local = expect_value(probe.local_endpoint());
  const auto* address = reinterpret_cast<const sockaddr_in*>(local.addr());
  assert(address != nullptr);
  const auto port = ::ntohs(address->sin_port);
  assert(port != 0);
  return port;
}

std::pair<knet::socket, knet::socket> make_connected_tcp_pair() {
  knet::socket listener(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(listener.reuseaddr(true));
  assert_success(listener.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  assert_success(listener.listen());
  const auto server_address = expect_value(listener.local_endpoint());

  knet::socket client(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(client.connect(server_address));
  auto accepted = listener.accept();
  assert(accepted.has_value());
  assert(*accepted >= 0);

  return {std::move(client), knet::socket(*accepted)};
}

void test_creates_stream_and_datagram_sockets() {
  knet::socket stream(AF_INET, SOCK_STREAM);
  assert(stream.fd() >= 0);
  const auto stream_type = stream.type();
  assert(stream_type.has_value());
  assert(*stream_type == SOCK_STREAM);

  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert(datagram.fd() >= 0);
  const auto datagram_type = datagram.type();
  assert(datagram_type.has_value());
  assert(*datagram_type == SOCK_DGRAM);
}

void test_creation_failure_throws() {
  const auto assert_creation_fails = [](sa_family_t family, int type,
                                        int protocol) {
    bool threw = false;
    try {
      knet::socket invalid(family, type, protocol);
      (void)invalid;
    } catch (const std::system_error& error) {
      threw = true;
      assert(error.code());
      assert(error.code().category() == std::generic_category());
    }
    assert(threw);
  };

  assert_creation_fails(static_cast<sa_family_t>(0x7fff), SOCK_STREAM,
                        IPPROTO_IP);
  assert_creation_fails(AF_INET, SOCK_STREAM, 0x7fff);
}

void test_adopts_existing_socket() {
  const int raw_fd = ::socket(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert(raw_fd >= 0);

  {
    knet::socket adopted(raw_fd);
    assert(adopted.fd() == raw_fd);
    const auto type = adopted.type();
    assert(type.has_value());
    assert(*type == SOCK_STREAM);
    assert_descriptor_open(raw_fd);
  }

  assert_descriptor_closed(raw_fd);
}

void test_adopts_duplicate_descriptor() {
  knet::socket original(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const int duplicate_fd = ::dup(original.fd());
  assert(duplicate_fd >= 0);

  {
    knet::socket adopted(duplicate_fd);
    assert(adopted.fd() == duplicate_fd);
  }

  assert_descriptor_closed(duplicate_fd);
  assert_descriptor_open(original.fd());
  const auto type = original.type();
  assert(type.has_value());
  assert(*type == SOCK_STREAM);
}

void test_adopt_rejects_invalid_descriptors() {
  bool threw = false;
  try {
    knet::socket invalid(-1);
    (void)invalid;
  } catch (const std::system_error& error) {
    threw = true;
    assert(error.code() ==
           std::make_error_code(std::errc::bad_file_descriptor));
  }
  assert(threw);

  int pipe_fds[2];
  assert(::pipe(pipe_fds) == 0);

  threw = false;
  try {
    knet::socket invalid(pipe_fds[0]);
    (void)invalid;
  } catch (const std::system_error& error) {
    threw = true;
    assert(error.code() ==
           std::make_error_code(std::errc::bad_file_descriptor));
  }
  assert(threw);

  assert_descriptor_open(pipe_fds[0]);
  assert(::close(pipe_fds[0]) == 0);
  assert(::close(pipe_fds[1]) == 0);
}

void test_move_constructor() {
  int raw_fd = -1;
  {
    knet::socket source(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    raw_fd = source.fd();
    assert_descriptor_open(raw_fd);

    knet::socket destination(std::move(source));
    assert(source.fd() == -1);
    assert(destination.fd() == raw_fd);
    assert_descriptor_open(raw_fd);
  }

  assert_descriptor_closed(raw_fd);
}

void test_move_assignment() {
  int first_fd = -1;
  int second_fd = -1;

  {
    knet::socket first(AF_INET, SOCK_STREAM, IPPROTO_TCP);
    knet::socket second(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
    first_fd = first.fd();
    second_fd = second.fd();
    assert_descriptor_open(first_fd);
    assert_descriptor_open(second_fd);

    first = std::move(second);
    assert(first.fd() == second_fd);
    assert(second.fd() == -1);
    assert_descriptor_closed(first_fd);
    assert_descriptor_open(second_fd);

    knet::socket* alias = &first;
    first = std::move(*alias);
    assert(first.fd() == second_fd);
    assert_descriptor_open(second_fd);
  }

  assert_descriptor_closed(second_fd);
}

void test_initial_state_queries() {
  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(stream.error());

  const auto accepting = expect_value(stream.acceptconn());
  assert(!accepting);

  const auto local = expect_value(stream.local_endpoint());
  assert(local.family() == AF_INET);
  assert(local.socklen() == sizeof(sockaddr_in));
  assert(local.to_string() == "0.0.0.0:0");
  const auto* address = reinterpret_cast<const sockaddr_in*>(local.addr());
  assert(address != nullptr);
  assert(address->sin_addr.s_addr == ::htonl(INADDR_ANY));
  assert(address->sin_port == 0);

  const auto peer = stream.peer_endpoint();
  assert(!peer.has_value());
  assert(peer.error() == std::make_error_code(std::errc::not_connected));
}

void test_ipv6_local_endpoint() {
  knet::socket datagram(AF_INET6, SOCK_DGRAM, IPPROTO_UDP);
  const auto local = expect_value(datagram.local_endpoint());

  assert(local.family() == AF_INET6);
  assert(local.socklen() == sizeof(sockaddr_in6));
  assert(local.to_string() == "[::]:0");
}

void test_listener_and_connection_endpoints() {
  knet::socket listener(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(listener.reuseaddr(true));
  assert_success(listener.bind(make_ipv4_endpoint("127.0.0.1", 0)));

  const auto bound = expect_value(listener.local_endpoint());
  assert(bound.family() == AF_INET);
  assert(bound.socklen() == sizeof(sockaddr_in));
  const auto* bound_address =
      reinterpret_cast<const sockaddr_in*>(bound.addr());
  assert(bound_address != nullptr);
  assert(bound_address->sin_addr.s_addr == ::htonl(INADDR_LOOPBACK));
  const auto port = ::ntohs(bound_address->sin_port);
  assert(port != 0);

  const auto accepting_before_listen = expect_value(listener.acceptconn());
  assert(!accepting_before_listen);
  assert_success(listener.listen());
  const auto accepting_after_listen = expect_value(listener.acceptconn());
  assert(accepting_after_listen);

  knet::socket client(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(client.connect(bound));

  knet::endpoint accepted_peer = make_ipv4_endpoint("192.0.2.1", 1);
  const auto accepted =
      listener.accept(SOCK_NONBLOCK | SOCK_CLOEXEC, &accepted_peer);
  assert(accepted.has_value());
  const int accepted_fd = *accepted;
  assert(accepted_fd >= 0);
  const int status_flags = ::fcntl(accepted_fd, F_GETFL);
  assert(status_flags >= 0);
  assert((status_flags & O_NONBLOCK) != 0);
  const int fd_flags = ::fcntl(accepted_fd, F_GETFD);
  assert(fd_flags >= 0);
  assert((fd_flags & FD_CLOEXEC) != 0);
  knet::socket server(accepted_fd);

  const auto client_peer = expect_value(client.peer_endpoint());
  assert(client_peer.family() == AF_INET);
  assert(client_peer.socklen() == sizeof(sockaddr_in));
  const auto* client_peer_address =
      reinterpret_cast<const sockaddr_in*>(client_peer.addr());
  assert(client_peer_address != nullptr);
  assert(client_peer_address->sin_addr.s_addr == ::htonl(INADDR_LOOPBACK));
  assert(::ntohs(client_peer_address->sin_port) == port);
  assert(client_peer.to_string() == bound.to_string());

  const auto server_peer = expect_value(server.peer_endpoint());
  const auto client_local = expect_value(client.local_endpoint());
  assert(accepted_peer.family() == client_local.family());
  assert(accepted_peer.socklen() == client_local.socklen());
  assert(accepted_peer.to_string() == client_local.to_string());
  assert(server_peer.family() == client_local.family());
  assert(server_peer.socklen() == client_local.socklen());
  assert(server_peer.to_string() == client_local.to_string());

  const auto server_accepting = expect_value(server.acceptconn());
  assert(!server_accepting);
  assert_success(listener.error());
  assert_success(client.error());
  assert_success(server.error());
}

void test_connection_api_error_paths() {
  knet::socket first(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(first.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto bound = expect_value(first.local_endpoint());

  knet::socket second(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto bind_error = second.bind(bound);
  assert(bind_error);
  assert(bind_error == std::make_error_code(std::errc::address_in_use));
  assert(bind_error.category() == std::generic_category());

  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  const auto listen_error = datagram.listen();
  assert(listen_error);
  assert(listen_error.value() == EOPNOTSUPP);
  assert(listen_error.category() == std::generic_category());

  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto accept_error = stream.accept();
  assert(!accept_error.has_value());
  assert(accept_error.error() ==
         std::make_error_code(std::errc::invalid_argument));

  knet::socket reserved(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  assert_success(reserved.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto refused_endpoint = expect_value(reserved.local_endpoint());
  knet::socket client(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto connect_error = client.connect(refused_endpoint);
  assert(connect_error == std::make_error_code(std::errc::connection_refused));
  assert(connect_error.category() == std::generic_category());
}

void test_stream_send_recv_peek_and_eof() {
  auto [client, server] = make_connected_tcp_pair();
  constexpr std::string_view message = "hello";

  const auto sent = client.send(message.data(), message.size());
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(message.size()));

  char peek_buffer[8]{};
  const auto peeked =
      server.peek(peek_buffer, sizeof(peek_buffer), MSG_DONTWAIT);
  assert(peeked.has_value());
  assert(*peeked == static_cast<ssize_t>(message.size()));
  assert(std::string_view(peek_buffer, message.size()) == message);

  char recv_buffer[8]{};
  const auto received =
      server.recv(recv_buffer, sizeof(recv_buffer), MSG_DONTWAIT);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(message.size()));
  assert(std::string_view(recv_buffer, message.size()) == message);

  const auto drained =
      server.recv(recv_buffer, sizeof(recv_buffer), MSG_DONTWAIT);
  assert(!drained.has_value());
  assert(drained.error() ==
         std::make_error_code(std::errc::resource_unavailable_try_again));

  constexpr std::string_view split_message = "abcdefgh";
  constexpr std::size_t split_message_size = split_message.size();
  constexpr std::size_t first_chunk = 3;
  const auto first_sent = client.send(split_message.data(), first_chunk);
  assert(first_sent.has_value());
  assert(*first_sent == static_cast<ssize_t>(first_chunk));
  const auto second_sent = client.send(split_message.data() + first_chunk,
                                       split_message.size() - first_chunk);
  assert(second_sent.has_value());
  assert(*second_sent ==
         static_cast<ssize_t>(split_message.size() - first_chunk));

  char all_buffer[split_message_size]{};
  const auto all_received = server.recv_all(all_buffer, split_message_size);
  assert(all_received.has_value());
  assert(*all_received == static_cast<ssize_t>(split_message.size()));
  assert(std::string_view(all_buffer, split_message.size()) == split_message);

  assert_success(server.shutdown_write());
  char eof_buffer[1]{};
  const auto eof = client.recv(eof_buffer, sizeof(eof_buffer));
  assert(eof.has_value());
  assert(*eof == 0);
}

void test_send_all() {
  auto [client, server] = make_connected_tcp_pair();
  const std::string payload(8192, 'x');
  std::size_t sent_before_failure = 123;

  const auto empty_send =
      client.send_all(payload.data(), 0, 0, &sent_before_failure);
  assert(empty_send.has_value());
  assert(*empty_send == 0);
  assert(sent_before_failure == 123);

  const auto sent =
      client.send_all(payload.data(), payload.size(), 0, &sent_before_failure);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));
  assert(sent_before_failure == 123);

  std::string received(payload.size(), '\0');
  const auto recv_result = server.recv_all(received.data(), received.size());
  assert(recv_result.has_value());
  assert(*recv_result == static_cast<ssize_t>(payload.size()));
  assert(received == payload);

  knet::socket moved_from(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  knet::socket owner(std::move(moved_from));
  const auto failed = moved_from.send_all(payload.data(), payload.size(), 0,
                                          &sent_before_failure);
  assert(!failed.has_value());
  assert(failed.error() ==
         std::make_error_code(std::errc::bad_file_descriptor));
  assert(sent_before_failure == 0);
}

void test_send_all_retries_transient_errors() {
  int fds[2];
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, fds) == 0);
  knet::socket sender(fds[0]);
  knet::socket receiver(fds[1]);

  const int buffer_size = 4096;
  assert(::setsockopt(sender.fd(), SOL_SOCKET, SO_SNDBUF, &buffer_size,
                      sizeof(buffer_size)) == 0);
  assert(::setsockopt(receiver.fd(), SOL_SOCKET, SO_RCVBUF, &buffer_size,
                      sizeof(buffer_size)) == 0);

  for (const int fd : {sender.fd(), receiver.fd()}) {
    const int flags = ::fcntl(fd, F_GETFL);
    assert(flags >= 0);
    assert(::fcntl(fd, F_SETFL, flags | O_NONBLOCK) == 0);
  }

  char fill_buffer[4096]{};
  std::size_t filled = 0;
  while (true) {
    const auto sent =
        sender.send(fill_buffer, sizeof(fill_buffer), MSG_DONTWAIT);
    if (!sent.has_value()) {
      assert(sent.error() ==
             std::make_error_code(std::errc::resource_unavailable_try_again));
      break;
    }
    assert(*sent > 0);
    filled += static_cast<std::size_t>(*sent);
    assert(filled < 16U * 1024U * 1024U);
  }
  assert(filled > 0);

  const std::string payload(4096, 'p');
  const std::size_t expected_total = filled + payload.size();

  std::atomic<bool> ready{false};
  std::atomic<bool> stop{false};
  std::atomic<std::size_t> received{0};

  std::thread reader([&] {
    while (!ready.load(std::memory_order_acquire)) {
      std::this_thread::yield();
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(50));

    char buffer[4096];
    while (received.load(std::memory_order_relaxed) < expected_total) {
      const auto got = receiver.recv(buffer, sizeof(buffer), MSG_DONTWAIT);
      if (got.has_value()) {
        assert(*got > 0);
        received.fetch_add(static_cast<std::size_t>(*got),
                           std::memory_order_relaxed);
      } else {
        assert(got.error() ==
               std::make_error_code(std::errc::resource_unavailable_try_again));
        if (stop.load(std::memory_order_acquire)) {
          break;
        }
        std::this_thread::yield();
      }
    }
  });

  ready.store(true, std::memory_order_release);
  const auto result = sender.send_all(payload.data(), payload.size());
  if (!result.has_value()) {
    stop.store(true, std::memory_order_release);
  }
  reader.join();

  assert(result.has_value());
  assert(*result == static_cast<ssize_t>(payload.size()));
  assert(received.load(std::memory_order_relaxed) == expected_total);
}

void test_datagram_sendto_peekfrom_and_recvfrom() {
  knet::socket server(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(server.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto server_endpoint = expect_value(server.local_endpoint());

  knet::socket client(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(client.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto client_endpoint = expect_value(client.local_endpoint());

  constexpr std::string_view payload = "datagram";
  const auto sent =
      client.sendto(payload.data(), payload.size(), server_endpoint);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));

  char truncated[4]{};
  knet::endpoint sender = make_ipv4_endpoint("192.0.2.1", 1);
  const auto peeked = server.peekfrom(truncated, sizeof(truncated), &sender,
                                      MSG_DONTWAIT | MSG_TRUNC);
  assert(peeked.has_value());
  assert(*peeked == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(truncated, sizeof(truncated)) ==
         payload.substr(0, sizeof(truncated)));
  assert(sender.family() == AF_INET);
  assert(sender.socklen() == sizeof(sockaddr_in));
  assert(sender.to_string() == client_endpoint.to_string());

  char received[32]{};
  const auto got = server.recvfrom(received, sizeof(received), &sender);
  assert(got.has_value());
  assert(*got == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(received, payload.size()) == payload);
  assert(sender.to_string() == client_endpoint.to_string());

  const auto drained =
      server.recvfrom(received, sizeof(received), nullptr, MSG_DONTWAIT);
  assert(!drained.has_value());
  assert(drained.error() ==
         std::make_error_code(std::errc::resource_unavailable_try_again));

  const auto zero_sent = client.sendto(payload.data(), 0, server_endpoint);
  assert(zero_sent.has_value());
  assert(*zero_sent == 0);
  char zero_buffer[1]{};
  const auto zero_received =
      server.recvfrom(zero_buffer, sizeof(zero_buffer), nullptr);
  assert(zero_received.has_value());
  assert(*zero_received == 0);
}

void test_stream_sendmsg_and_recvmsg() {
  auto [client, server] = make_connected_tcp_pair();
  constexpr std::string_view payload = "sendmsg-payload";
  std::string send_storage(payload);
  knet::sockmsg_iobuf send_buffer(send_storage.data(), send_storage.size());
  knet::sockmsg_header send_header(send_buffer);

  const auto sent = client.sendmsg(send_header);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));

  char recv_storage[32]{};
  knet::sockmsg_iobuf recv_buffer(recv_storage, sizeof(recv_storage));
  knet::sockmsg_header recv_header(recv_buffer);

  const auto received = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(recv_storage, payload.size()) == payload);

  const auto drained = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(!drained.has_value());
  assert(drained.error() ==
         std::make_error_code(std::errc::resource_unavailable_try_again));

  assert_success(server.shutdown_write());
  const auto eof = client.recvmsg(recv_header);
  assert(eof.has_value());
  assert(*eof == 0);
}

void test_sockmsg_iobuf_iovec_conversions() {
  char storage[4]{};
  const iovec raw{storage, sizeof(storage)};

  knet::sockmsg_iobuf implicit = raw;
  assert(implicit.iov_base == raw.iov_base);
  assert(implicit.iov_len == raw.iov_len);

  const knet::sockmsg_iobuf direct(raw);
  assert(direct.iov_base == raw.iov_base);
  assert(direct.iov_len == raw.iov_len);

  const knet::sockmsg_iobuf cast = static_cast<knet::sockmsg_iobuf>(raw);
  assert(cast.iov_base == raw.iov_base);
  assert(cast.iov_len == raw.iov_len);

  const iovec& implicit_base = implicit;
  assert(implicit_base.iov_base == raw.iov_base);
  assert(implicit_base.iov_len == raw.iov_len);

  const iovec explicit_base = static_cast<iovec>(implicit);
  assert(explicit_base.iov_base == raw.iov_base);
  assert(explicit_base.iov_len == raw.iov_len);
}

void test_stream_sendmsg_and_recvmsg_with_multiple_iovs() {
  auto [client, server] = make_connected_tcp_pair();
  constexpr std::string_view payload = "scatter-gather";
  constexpr std::size_t split = 8;

  std::string first_storage(payload.substr(0, split));
  std::string second_storage(payload.substr(split));
  std::array<knet::sockmsg_iobuf, 2> send_iovs{
      knet::sockmsg_iobuf(first_storage.data(), first_storage.size()),
      knet::sockmsg_iobuf(second_storage.data(), second_storage.size()),
  };
  knet::sockmsg_header send_header(send_iovs);
  assert(send_header.msghdr()->msg_iovlen == send_iovs.size());
  assert(send_header.msghdr()->msg_iov ==
         static_cast<iovec*>(send_iovs.data()));

  const auto sent = client.sendmsg(send_header);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));

  std::array<char, 32> recv_storage{};
  constexpr std::size_t recv_split = 5;
  std::array<knet::sockmsg_iobuf, 2> recv_iovs{
      knet::sockmsg_iobuf(recv_storage.data(), recv_split),
      knet::sockmsg_iobuf(recv_storage.data() + recv_split,
                          recv_storage.size() - recv_split),
  };
  knet::sockmsg_header recv_header(recv_iovs);
  assert(recv_header.msghdr()->msg_iovlen == recv_iovs.size());

  const auto received = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(recv_storage.data(), payload.size()) == payload);

  std::array<knet::sockmsg_iobuf, 0> empty_iovs{};
  knet::sockmsg_header empty_header(empty_iovs);
  assert(empty_header.msghdr()->msg_iov == nullptr);
  assert(empty_header.msghdr()->msg_iovlen == 0);
}

void test_stream_shutdown_and_half_close() {
  {
    auto [client, server] = make_connected_tcp_pair();
    constexpr std::string_view payload = "before-shutdown";

    const auto sent = server.send(payload.data(), payload.size());
    assert(sent.has_value());
    assert(*sent == static_cast<ssize_t>(payload.size()));

    assert_success(server.shutdown(SHUT_WR));
    assert_descriptor_open(server.fd());

    char recv_storage[32]{};
    const auto received = client.recv_all(recv_storage, payload.size());
    assert(received.has_value());
    assert(*received == static_cast<ssize_t>(payload.size()));
    assert(std::string_view(recv_storage, payload.size()) == payload);

    const auto eof = client.recv(recv_storage, sizeof(recv_storage));
    assert(eof.has_value());
    assert(*eof == 0);

    const auto sent_after_shutdown =
        server.send(payload.data(), payload.size());
    assert(!sent_after_shutdown.has_value());
    assert(sent_after_shutdown.error() ==
           std::make_error_code(std::errc::broken_pipe));

    const char byte = 'k';
    const auto client_sent = client.send(&byte, sizeof(byte));
    assert(client_sent.has_value());
    assert(*client_sent == 1);

    char server_storage{};
    const auto server_received = server.recv(&server_storage, 1);
    assert(server_received.has_value());
    assert(*server_received == 1);
    assert(server_storage == byte);
  }

  {
    auto [client, server] = make_connected_tcp_pair();
    assert_success(server.shutdown_read());
    assert_descriptor_open(server.fd());
    assert_descriptor_open(client.fd());

    char byte{};
    const auto eof = server.recv(&byte, sizeof(byte), MSG_DONTWAIT);
    assert(eof.has_value());
    assert(*eof == 0);
  }

  {
    auto [client, server] = make_connected_tcp_pair();
    assert_success(server.shutdown_both());
    assert_descriptor_open(server.fd());

    char byte{};
    const auto client_eof = client.recv(&byte, sizeof(byte));
    assert(client_eof.has_value());
    assert(*client_eof == 0);

    const auto server_eof = server.recv(&byte, sizeof(byte), MSG_DONTWAIT);
    assert(server_eof.has_value());
    assert(*server_eof == 0);

    const auto sent_after_shutdown = server.send(&byte, sizeof(byte));
    assert(!sent_after_shutdown.has_value());
    assert(sent_after_shutdown.error() ==
           std::make_error_code(std::errc::broken_pipe));
  }
}

void test_shutdown_error_paths() {
  auto [client, server] = make_connected_tcp_pair();

  const auto invalid = client.shutdown(0x7fff);
  assert(invalid);
  assert(invalid == std::make_error_code(std::errc::invalid_argument));
  assert(invalid.category() == std::generic_category());
  assert_descriptor_open(client.fd());
  assert_descriptor_open(server.fd());

  knet::socket unconnected(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto not_connected = unconnected.shutdown_both();
  assert(not_connected);
  assert(not_connected == std::make_error_code(std::errc::not_connected));
  assert(not_connected.category() == std::generic_category());
}

void test_sendmsg_suppresses_sigpipe() {
  int socket_fds[2];
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds) == 0);
  knet::socket sender(socket_fds[0]);
  {
    knet::socket receiver(socket_fds[1]);
  }

  // Block SIGPIPE so a regression is reported via sigpending() instead of
  // terminating the test process.
  sigset_t sigpipe_set{};
  ::sigemptyset(&sigpipe_set);
  ::sigaddset(&sigpipe_set, SIGPIPE);
  sigset_t previous_mask{};
  assert(::pthread_sigmask(SIG_BLOCK, &sigpipe_set, &previous_mask) == 0);

  sigset_t pending{};
  assert(::sigpending(&pending) == 0);
  assert(!::sigismember(&pending, SIGPIPE));

  char payload = 'x';
  knet::sockmsg_iobuf send_buffer(&payload, sizeof(payload));
  knet::sockmsg_header send_header(send_buffer);

  const auto sent = sender.sendmsg(send_header);
  assert(!sent.has_value());
  assert(sent.error() == std::make_error_code(std::errc::broken_pipe));

  assert(::sigpending(&pending) == 0);
  assert(!::sigismember(&pending, SIGPIPE));
  assert(::pthread_sigmask(SIG_SETMASK, &previous_mask, nullptr) == 0);
}

void test_datagram_sendmsg_and_recvmsg() {
  knet::socket server(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(server.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto server_endpoint = expect_value(server.local_endpoint());

  knet::socket client(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(client.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto client_endpoint = expect_value(client.local_endpoint());

  constexpr std::string_view payload = "sendmsg-datagram";
  std::string send_storage(payload);
  knet::sockmsg_iobuf send_buffer(send_storage.data(), send_storage.size());
  knet::endpoint destination = server_endpoint;
  knet::sockmsg_header send_header(destination, send_buffer);

  const auto sent = client.sendmsg(send_header);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));

  char peek_storage[32]{};
  knet::sockmsg_iobuf peek_buffer(peek_storage, sizeof(peek_storage));
  knet::endpoint peek_sender = make_ipv4_endpoint("192.0.2.1", 1);
  knet::sockmsg_header peek_header(peek_sender, peek_buffer);

  const auto peeked = server.recvmsg(peek_header, MSG_PEEK | MSG_DONTWAIT);
  assert(peeked.has_value());
  assert(*peeked == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(peek_storage, payload.size()) == payload);
  assert(peek_sender.family() == AF_INET);
  assert(peek_sender.socklen() == sizeof(sockaddr_in));
  assert(peek_sender.to_string() == client_endpoint.to_string());
  assert(peek_header.msghdr()->msg_namelen == sizeof(sockaddr_in));

  char recv_storage[32]{};
  knet::sockmsg_iobuf recv_buffer(recv_storage, sizeof(recv_storage));
  knet::endpoint sender = make_ipv4_endpoint("192.0.2.1", 1);
  knet::sockmsg_header recv_header(sender, recv_buffer);

  const auto received = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(recv_storage, payload.size()) == payload);
  assert(sender.family() == AF_INET);
  assert(sender.socklen() == sizeof(sockaddr_in));
  assert(sender.to_string() == client_endpoint.to_string());

  const auto drained = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(!drained.has_value());
  assert(drained.error() ==
         std::make_error_code(std::errc::resource_unavailable_try_again));

  knet::sockmsg_iobuf zero_send_buffer(nullptr, 0);
  knet::sockmsg_header zero_send_header(destination, zero_send_buffer);
  const auto zero_sent = client.sendmsg(zero_send_header);
  assert(zero_sent.has_value());
  assert(*zero_sent == 0);

  char zero_recv_storage[1]{};
  knet::sockmsg_iobuf zero_recv_buffer(zero_recv_storage,
                                       sizeof(zero_recv_storage));
  knet::sockmsg_header zero_recv_header(sender, zero_recv_buffer);
  const auto zero_received = server.recvmsg(zero_recv_header);
  assert(zero_received.has_value());
  assert(*zero_received == 0);
}

void test_datagram_sendmsg_and_recvmsg_with_multiple_iovs() {
  knet::socket server(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(server.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto server_endpoint = expect_value(server.local_endpoint());

  knet::socket client(AF_INET, SOCK_DGRAM, IPPROTO_UDP);
  assert_success(client.bind(make_ipv4_endpoint("127.0.0.1", 0)));
  const auto client_endpoint = expect_value(client.local_endpoint());

  constexpr std::string_view payload = "datagram-multi-iov";
  constexpr std::size_t split = 8;
  std::string first_storage(payload.substr(0, split));
  std::string second_storage(payload.substr(split));
  std::array<knet::sockmsg_iobuf, 2> send_iovs{
      knet::sockmsg_iobuf(first_storage.data(), first_storage.size()),
      knet::sockmsg_iobuf(second_storage.data(), second_storage.size()),
  };
  knet::endpoint destination = server_endpoint;
  knet::sockmsg_header send_header(destination, send_iovs);
  assert(send_header.msghdr()->msg_iovlen == send_iovs.size());

  const auto sent = client.sendmsg(send_header);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));

  std::array<char, 32> recv_storage{};
  constexpr std::size_t recv_split = 5;
  std::array<knet::sockmsg_iobuf, 2> recv_iovs{
      knet::sockmsg_iobuf(recv_storage.data(), recv_split),
      knet::sockmsg_iobuf(recv_storage.data() + recv_split,
                          recv_storage.size() - recv_split),
  };
  knet::endpoint sender = make_ipv4_endpoint("192.0.2.1", 1);
  knet::sockmsg_header recv_header(sender, recv_iovs);
  assert(recv_header.msghdr()->msg_iovlen == recv_iovs.size());

  const auto received = server.recvmsg(recv_header, MSG_DONTWAIT);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(recv_storage.data(), payload.size()) == payload);
  assert(sender.family() == AF_INET);
  assert(sender.to_string() == client_endpoint.to_string());
}

void test_sendmsg_recvmsg_with_control_message() {
  int socket_fds[2];
  assert(::socketpair(AF_UNIX, SOCK_STREAM, 0, socket_fds) == 0);
  knet::socket sender(socket_fds[0]);
  knet::socket receiver(socket_fds[1]);

  int pipe_fds[2];
  assert(::pipe(pipe_fds) == 0);

  std::string payload = "descriptor";
  knet::sockmsg_iobuf send_buffer(payload.data(), payload.size());
  knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, int> sent_control(pipe_fds[0]);
  knet::sockmsg_header send_header(send_buffer, sent_control);

  const auto sent = sender.sendmsg(send_header);
  assert(sent.has_value());
  assert(*sent == static_cast<ssize_t>(payload.size()));
  assert(::close(pipe_fds[0]) == 0);

  char recv_storage[32]{};
  knet::sockmsg_iobuf recv_buffer(recv_storage, sizeof(recv_storage));
  knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, int> received_control(-1);
  knet::sockmsg_header recv_header(recv_buffer, received_control);

  const auto received =
      receiver.recvmsg(recv_header, MSG_DONTWAIT | MSG_CMSG_CLOEXEC);
  assert(received.has_value());
  assert(*received == static_cast<ssize_t>(payload.size()));
  assert(std::string_view(recv_storage, payload.size()) == payload);

  const msghdr* raw_header = recv_header.msghdr();
  assert(raw_header->msg_control != nullptr);
  assert(raw_header->msg_controllen >= CMSG_LEN(sizeof(int)));
  const cmsghdr* cmsg = CMSG_FIRSTHDR(raw_header);
  assert(cmsg != nullptr);
  assert(cmsg->cmsg_level == SOL_SOCKET);
  assert(cmsg->cmsg_type == SCM_RIGHTS);
  assert(cmsg->cmsg_len >= CMSG_LEN(sizeof(int)));

  int received_fd = -1;
  std::memcpy(&received_fd, CMSG_DATA(cmsg), sizeof(received_fd));
  assert(received_fd >= 0);
  const int descriptor_flags = ::fcntl(received_fd, F_GETFD);
  assert(descriptor_flags >= 0);
  assert((descriptor_flags & FD_CLOEXEC) != 0);

  const char byte = 'k';
  assert(::write(pipe_fds[1], &byte, sizeof(byte)) == 1);
  char read_byte = '\0';
  assert(::read(received_fd, &read_byte, sizeof(read_byte)) == 1);
  assert(read_byte == byte);

  assert(::close(received_fd) == 0);
  assert(::close(pipe_fds[1]) == 0);
}

void test_socket_options() {
  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);

  assert_success(stream.reuseaddr(true));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEADDR) == 1);
  assert_success(stream.reuseaddr(false));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEADDR) == 0);

  assert_success(stream.reuseport(true));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEPORT) == 1);
  assert_success(stream.reuseport(false));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_REUSEPORT) == 0);

  assert_success(stream.recvtimeout(2, 500000));
  const auto recv_timeout =
      get_option<timeval>(stream.fd(), SOL_SOCKET, SO_RCVTIMEO);
  assert(recv_timeout.tv_sec == 2);
  assert(recv_timeout.tv_usec == 500000);
  assert_success(stream.recvtimeout(0, 0));
  const auto no_recv_timeout =
      get_option<timeval>(stream.fd(), SOL_SOCKET, SO_RCVTIMEO);
  assert(no_recv_timeout.tv_sec == 0);
  assert(no_recv_timeout.tv_usec == 0);

  assert_success(stream.sendtimeout(3, 500000));
  const auto send_timeout =
      get_option<timeval>(stream.fd(), SOL_SOCKET, SO_SNDTIMEO);
  assert(send_timeout.tv_sec == 3);
  assert(send_timeout.tv_usec == 500000);

  assert_success(stream.tcp_user_timeout(1500));
  assert(get_option<unsigned int>(stream.fd(), SOL_TCP, TCP_USER_TIMEOUT) ==
         1500);

  assert_success(stream.tcp_nodelay(true));
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_NODELAY) == 1);
  assert_success(stream.tcp_nodelay(false));
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_NODELAY) == 0);

  assert_success(stream.tcp_keepalive(true, 30, 10, 5));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_KEEPALIVE) == 1);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPIDLE) == 30);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPINTVL) == 10);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPCNT) == 5);

  assert_success(stream.tcp_keepalive(false, -1, -1, -1));
  assert(get_option<int>(stream.fd(), SOL_SOCKET, SO_KEEPALIVE) == 0);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPIDLE) == 30);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPINTVL) == 10);
  assert(get_option<int>(stream.fd(), SOL_TCP, TCP_KEEPCNT) == 5);
}

void test_ip_and_timestamp_options() {
  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

  assert_success(datagram.ip_pktinfo(true));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_PKTINFO) == 1);
  assert_success(datagram.ip_pktinfo(false));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_PKTINFO) == 0);

  assert_success(datagram.ip_recvttl(true));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTTL) == 1);
  assert_success(datagram.ip_recvttl(false));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTTL) == 0);

  assert_success(datagram.ip_recvtos(true));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTOS) == 1);
  assert_success(datagram.ip_recvtos(false));
  assert(get_option<int>(datagram.fd(), IPPROTO_IP, IP_RECVTOS) == 0);

  assert_success(datagram.timestampns(true));
  assert(get_option<int>(datagram.fd(), SOL_SOCKET, SO_TIMESTAMPNS) == 1);
  assert_success(datagram.timestampns(false));
  assert(get_option<int>(datagram.fd(), SOL_SOCKET, SO_TIMESTAMPNS) == 0);
}

void test_tcp_options_reject_non_tcp_socket() {
  knet::socket datagram(AF_INET, SOCK_DGRAM, IPPROTO_UDP);

  const auto nodelay_error = datagram.tcp_nodelay(true);
  assert(nodelay_error);
  assert(nodelay_error.category() == std::generic_category());

  const auto timeout_error = datagram.tcp_user_timeout(1000);
  assert(timeout_error);
  assert(timeout_error.category() == std::generic_category());

  const auto keepalive_error = datagram.tcp_keepalive(true, 30, 10, 5);
  assert(keepalive_error);
  assert(keepalive_error.category() == std::generic_category());
}

void test_tcp_keepalive_rejects_invalid_tuning() {
  knet::socket stream(AF_INET, SOCK_STREAM, IPPROTO_TCP);

  const auto invalid_idle = stream.tcp_keepalive(true, -1, 10, 5);
  assert(invalid_idle);
  assert(invalid_idle.category() == std::generic_category());

  const auto invalid_interval = stream.tcp_keepalive(true, 30, -1, 5);
  assert(invalid_interval);
  assert(invalid_interval.category() == std::generic_category());

  const auto invalid_count = stream.tcp_keepalive(true, 30, 10, -1);
  assert(invalid_count);
  assert(invalid_count.category() == std::generic_category());
}

void test_nonblocking_connect_error_is_reported_and_cleared() {
  const auto port = reserve_unused_tcp_port();
  knet::socket client(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
  const auto server_address = make_ipv4_endpoint("127.0.0.1", port);

  const auto connect_error = client.connect(server_address);
  assert(connect_error ==
         std::make_error_code(std::errc::operation_in_progress));

  pollfd descriptor{};
  descriptor.fd = client.fd();
  descriptor.events = POLLOUT;
  const int ready = ::poll(&descriptor, 1, 2000);
  assert(ready == 1);
  assert((descriptor.revents & (POLLERR | POLLHUP)) != 0);

  const auto pending_error = client.error();
  assert(pending_error == std::make_error_code(std::errc::connection_refused));
  assert_success(client.error());
}

void test_moved_from_socket_reports_errors() {
  const auto expected = std::make_error_code(std::errc::bad_file_descriptor);

  knet::socket source(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  knet::socket owner(std::move(source));
  assert(owner.fd() >= 0);
  assert(source.fd() == -1);

  assert(source.error() == expected);

  const auto type = source.type();
  assert(!type.has_value());
  assert(type.error() == expected);

  const auto accepting = source.acceptconn();
  assert(!accepting.has_value());
  assert(accepting.error() == expected);

  const auto local = source.local_endpoint();
  assert(!local.has_value());
  assert(local.error() == expected);

  const auto peer = source.peer_endpoint();
  assert(!peer.has_value());
  assert(peer.error() == expected);

  const auto remote = make_ipv4_endpoint("127.0.0.1", 80);
  char byte = 0;
  knet::endpoint peer_output = make_ipv4_endpoint("192.0.2.1", 1);

  assert(source.bind(remote) == expected);
  assert(source.listen() == expected);

  const auto accepted = source.accept();
  assert(!accepted.has_value());
  assert(accepted.error() == expected);

  assert(source.connect(remote) == expected);

  const auto received = source.recv(&byte, sizeof(byte));
  assert(!received.has_value());
  assert(received.error() == expected);

  const auto received_all = source.recv_all(&byte, sizeof(byte));
  assert(!received_all.has_value());
  assert(received_all.error() == expected);

  const auto peeked = source.peek(&byte, sizeof(byte));
  assert(!peeked.has_value());
  assert(peeked.error() == expected);

  const auto sent = source.send(&byte, sizeof(byte));
  assert(!sent.has_value());
  assert(sent.error() == expected);

  std::size_t failed_sent = 42;
  const auto sent_all = source.send_all(&byte, sizeof(byte), 0, &failed_sent);
  assert(!sent_all.has_value());
  assert(sent_all.error() == expected);
  assert(failed_sent == 0);

  const auto received_from = source.recvfrom(&byte, sizeof(byte), &peer_output);
  assert(!received_from.has_value());
  assert(received_from.error() == expected);

  const auto peeked_from = source.peekfrom(&byte, sizeof(byte), &peer_output);
  assert(!peeked_from.has_value());
  assert(peeked_from.error() == expected);

  const auto sent_to = source.sendto(&byte, sizeof(byte), remote);
  assert(!sent_to.has_value());
  assert(sent_to.error() == expected);

  knet::sockmsg_iobuf message_buffer(&byte, sizeof(byte));
  knet::sockmsg_header message(message_buffer);

  const auto received_msg = source.recvmsg(message);
  assert(!received_msg.has_value());
  assert(received_msg.error() == expected);

  const auto sent_msg = source.sendmsg(message);
  assert(!sent_msg.has_value());
  assert(sent_msg.error() == expected);

  assert(source.shutdown(SHUT_RDWR) == expected);
  assert(source.shutdown_read() == expected);
  assert(source.shutdown_write() == expected);
  assert(source.shutdown_both() == expected);

  assert(source.reuseaddr(true) == expected);
  assert(source.reuseport(true) == expected);
  assert(source.ip_pktinfo(true) == expected);
  assert(source.ip_recvttl(true) == expected);
  assert(source.ip_recvtos(true) == expected);
  assert(source.timestampns(true) == expected);
  assert(source.recvtimeout(1, 0) == expected);
  assert(source.sendtimeout(1, 0) == expected);
  assert(source.tcp_user_timeout(1000) == expected);
  assert(source.tcp_nodelay(true) == expected);
  assert(source.tcp_keepalive(true, 30, 10, 5) == expected);
}

}  // namespace

int main() {
  test_creates_stream_and_datagram_sockets();
  test_creation_failure_throws();
  test_adopts_existing_socket();
  test_adopts_duplicate_descriptor();
  test_adopt_rejects_invalid_descriptors();
  test_move_constructor();
  test_move_assignment();
  test_initial_state_queries();
  test_ipv6_local_endpoint();
  test_listener_and_connection_endpoints();
  test_connection_api_error_paths();
  test_stream_send_recv_peek_and_eof();
  test_send_all();
  test_send_all_retries_transient_errors();
  test_datagram_sendto_peekfrom_and_recvfrom();
  test_stream_sendmsg_and_recvmsg();
  test_sockmsg_iobuf_iovec_conversions();
  test_stream_sendmsg_and_recvmsg_with_multiple_iovs();
  test_stream_shutdown_and_half_close();
  test_shutdown_error_paths();
  test_sendmsg_suppresses_sigpipe();
  test_datagram_sendmsg_and_recvmsg();
  test_datagram_sendmsg_and_recvmsg_with_multiple_iovs();
  test_sendmsg_recvmsg_with_control_message();
  test_socket_options();
  test_ip_and_timestamp_options();
  test_tcp_options_reject_non_tcp_socket();
  test_tcp_keepalive_rejects_invalid_tuning();
  test_nonblocking_connect_error_is_reported_and_cleared();
  test_moved_from_socket_reports_errors();
  return 0;
}
