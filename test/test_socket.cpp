#ifdef NDEBUG
#error "test_socket.cpp must be compiled with assertions enabled"
#endif

#include <arpa/inet.h>
#include <fcntl.h>
#include <netinet/in.h>
#include <netinet/tcp.h>
#include <poll.h>
#include <sys/socket.h>
#include <sys/time.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstdint>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include "knet/socket.h"

namespace {

static_assert(!std::is_copy_constructible_v<knet::socket>);
static_assert(!std::is_copy_assignable_v<knet::socket>);
static_assert(std::is_nothrow_move_constructible_v<knet::socket>);
static_assert(std::is_nothrow_move_assignable_v<knet::socket>);
static_assert(noexcept(std::declval<const knet::socket&>().fd()));

sockaddr_in make_ipv4(std::string_view address, std::uint16_t port) {
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = htons(port);
  const std::string text(address);
  const int rc = inet_pton(AF_INET, text.c_str(), &sa.sin_addr);
  assert(rc == 1);
  (void)rc;
  return sa;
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

void bind_socket_to_loopback(int fd, std::uint16_t port) {
  auto sa = make_ipv4("127.0.0.1", port);
  assert(::bind(fd, reinterpret_cast<const sockaddr*>(&sa), sizeof(sa)) == 0);
}

std::uint16_t reserve_unused_tcp_port() {
  knet::socket probe(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  bind_socket_to_loopback(probe.fd(), 0);

  const auto local = expect_value(probe.local_endpoint());
  const auto* address = reinterpret_cast<const sockaddr_in*>(local.addr());
  assert(address != nullptr);
  const auto port = ntohs(address->sin_port);
  assert(port != 0);
  return port;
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
  assert(address->sin_addr.s_addr == htonl(INADDR_ANY));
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
  bind_socket_to_loopback(listener.fd(), 0);

  const auto bound = expect_value(listener.local_endpoint());
  assert(bound.family() == AF_INET);
  assert(bound.socklen() == sizeof(sockaddr_in));
  const auto* bound_address =
      reinterpret_cast<const sockaddr_in*>(bound.addr());
  assert(bound_address != nullptr);
  assert(bound_address->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
  const auto port = ntohs(bound_address->sin_port);
  assert(port != 0);

  const auto accepting_before_listen = expect_value(listener.acceptconn());
  assert(!accepting_before_listen);
  assert(::listen(listener.fd(), 1) == 0);
  const auto accepting_after_listen = expect_value(listener.acceptconn());
  assert(accepting_after_listen);

  knet::socket client(AF_INET, SOCK_STREAM, IPPROTO_TCP);
  const auto server_address = make_ipv4("127.0.0.1", port);
  assert(::connect(client.fd(),
                   reinterpret_cast<const sockaddr*>(&server_address),
                   sizeof(server_address)) == 0);

  const int accepted_fd = ::accept(listener.fd(), nullptr, nullptr);
  assert(accepted_fd >= 0);
  knet::socket server(accepted_fd);

  const auto client_peer = expect_value(client.peer_endpoint());
  assert(client_peer.family() == AF_INET);
  assert(client_peer.socklen() == sizeof(sockaddr_in));
  const auto* client_peer_address =
      reinterpret_cast<const sockaddr_in*>(client_peer.addr());
  assert(client_peer_address != nullptr);
  assert(client_peer_address->sin_addr.s_addr == htonl(INADDR_LOOPBACK));
  assert(ntohs(client_peer_address->sin_port) == port);

  const auto server_peer = expect_value(server.peer_endpoint());
  const auto client_local = expect_value(client.local_endpoint());
  assert(server_peer.family() == client_local.family());
  assert(server_peer.socklen() == client_local.socklen());
  assert(server_peer.to_string() == client_local.to_string());

  const auto server_accepting = expect_value(server.acceptconn());
  assert(!server_accepting);
  assert_success(listener.error());
  assert_success(client.error());
  assert_success(server.error());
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

void test_nonblocking_connect_error_is_reported_and_cleared() {
  const auto port = reserve_unused_tcp_port();
  knet::socket client(AF_INET, SOCK_STREAM | SOCK_NONBLOCK, IPPROTO_TCP);
  const auto server_address = make_ipv4("127.0.0.1", port);

  const int rc =
      ::connect(client.fd(), reinterpret_cast<const sockaddr*>(&server_address),
                sizeof(server_address));
  assert(rc == -1);
  assert(errno == EINPROGRESS);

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

  assert(source.reuseaddr(true) == expected);
  assert(source.reuseport(true) == expected);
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
  test_socket_options();
  test_tcp_options_reject_non_tcp_socket();
  test_nonblocking_connect_error_is_reported_and_cleared();
  test_moved_from_socket_reports_errors();
  return 0;
}
