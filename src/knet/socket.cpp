#include "knet/socket.h"

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/time.h>
#include <unistd.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <expected>
#include <system_error>
#include <utility>

namespace knet {

using stat_type = struct stat;

socket::socket(sa_family_t family, int socktype, int protocol)
    : sock_fd_(::socket(family, socktype, protocol)) {
  if (sock_fd_ < 0) {
    throw std::system_error({errno, std::generic_category()}, "socket");
  }
}

socket::socket(int sockfd) {
  stat_type st;
  if (::fstat(sockfd, &st) < 0) {
    throw std::system_error({errno, std::generic_category()}, "fstat");
  }
  if (!S_ISSOCK(st.st_mode)) {
    throw std::system_error({EBADF, std::generic_category()}, "sockfd");
  }
  sock_fd_ = sockfd;
}

socket::~socket() noexcept { reset(); }

socket::socket(socket&& other) noexcept
    : sock_fd_(std::exchange(other.sock_fd_, -1)) {}

socket& socket::operator=(socket&& other) noexcept {
  if (this != &other) {
    reset(std::exchange(other.sock_fd_, -1));
  }
  return *this;
}

std::error_code socket::bind(const endpoint& endpoint) {
  int rc = ::bind(sock_fd_, endpoint.addr(), endpoint.socklen());
  if (rc < 0) {
    return std::make_error_code(static_cast<std::errc>(errno));
  }
  return {};
}

std::error_code socket::listen() {
  int rc = ::listen(sock_fd_, SOMAXCONN);
  if (rc < 0) {
    return std::make_error_code(static_cast<std::errc>(errno));
  }
  return {};
}

std::expected<int, std::error_code> socket::accept(int accept_flags,
                                                   endpoint* peer_endpoint) {
  sockaddr_storage ss{};
  socklen_t ss_len{sizeof(sockaddr_storage)};

  int connfd = ::accept4(sock_fd_, reinterpret_cast<sockaddr*>(&ss), &ss_len,
                         accept_flags);
  if (connfd < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }

  if (peer_endpoint) {
    *peer_endpoint = endpoint(&ss, ss_len);
  }
  return connfd;
}

std::error_code socket::connect(const endpoint& endpoint) {
  int rc = ::connect(sock_fd_, endpoint.addr(), endpoint.socklen());
  if (rc < 0) {
    return std::make_error_code(static_cast<std::errc>(errno));
  }
  return {};
}

std::expected<ssize_t, std::error_code> socket::recv(void* buf, std::size_t len,
                                                     int msg_flags) {
  ssize_t ret = ::recv(sock_fd_, buf, len, msg_flags);
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  return ret;
}

std::expected<ssize_t, std::error_code> socket::recv_all(void* buf,
                                                         std::size_t len,
                                                         int msg_flags) {
  return this->recv(buf, len, MSG_WAITALL | msg_flags);
}

std::expected<ssize_t, std::error_code> socket::peek(void* buf, std::size_t len,
                                                     int msg_flags) {
  return this->recv(buf, len, MSG_PEEK | msg_flags);
}

std::expected<ssize_t, std::error_code> socket::send(const void* buf,
                                                     std::size_t len,
                                                     int msg_flags) {
  ssize_t ret = ::send(sock_fd_, buf, len, MSG_NOSIGNAL | msg_flags);
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  return ret;
}

std::expected<ssize_t, std::error_code> socket::send_all(
    const void* buf, std::size_t len, int msg_flags, std::size_t* sended_len) {
  (void)msg_flags;
  const auto* data = static_cast<const char*>(buf);
  std::size_t sended_size = 0;
  while (sended_size < len) {
    auto res = this->send(data + sended_size, len - sended_size, 0);
    if (res.has_value()) {
      sended_size += res.value();
    } else if (res.error() != std::errc::resource_unavailable_try_again &&
               res.error() != std::errc::interrupted) {
      if (sended_len) *sended_len = sended_size;
      return std::unexpected(res.error());
    }
  }
  return static_cast<ssize_t>(sended_size);
}

std::expected<ssize_t, std::error_code> socket::recvfrom(
    void* buf, std::size_t len, endpoint* peer_endpoint, int msg_flags) {
  sockaddr_storage ss{};
  socklen_t ss_len{sizeof(sockaddr_storage)};
  ssize_t ret = ::recvfrom(sock_fd_, buf, len, msg_flags,
                           reinterpret_cast<sockaddr*>(&ss), &ss_len);
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  if (peer_endpoint) {
    *peer_endpoint = endpoint(&ss, ss_len);
  }
  return ret;
}

std::expected<ssize_t, std::error_code> socket::peekfrom(
    void* buf, std::size_t len, endpoint* peer_endpoint, int msg_flags) {
  return this->recvfrom(buf, len, peer_endpoint, MSG_PEEK | msg_flags);
}

std::expected<ssize_t, std::error_code> socket::sendto(const void* buf,
                                                       std::size_t len,
                                                       const endpoint& endpoint,
                                                       int msg_flags) {
  ssize_t ret = ::sendto(sock_fd_, buf, len, MSG_NOSIGNAL | msg_flags,
                         endpoint.addr(), endpoint.socklen());
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  return ret;
}

std::expected<ssize_t, std::error_code> socket::recvmsg(sockmsg_header& header,
                                                        int msg_flags) {
  ssize_t ret = ::recvmsg(sock_fd_, header.msghdr(), msg_flags);
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  return ret;
}

std::expected<ssize_t, std::error_code> socket::sendmsg(
    const sockmsg_header& header, int msg_flags) {
  ssize_t ret = ::sendmsg(sock_fd_, header.msghdr(), MSG_NOSIGNAL | msg_flags);
  if (ret < 0) {
    return std::unexpected(std::make_error_code(static_cast<std::errc>(errno)));
  }
  return ret;
}

std::error_code socket::shutdown(int how) {
  int rc = ::shutdown(sock_fd_, how);
  if (rc < 0) {
    return std::make_error_code(static_cast<std::errc>(errno));
  }
  return {};
}

std::error_code socket::shutdown_read() { return this->shutdown(SHUT_RD); }

std::error_code socket::shutdown_write() { return this->shutdown(SHUT_WR); }

std::error_code socket::shutdown_both() { return this->shutdown(SHUT_RDWR); }

std::expected<endpoint, std::error_code> socket::local_endpoint() const {
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (::getsockname(sock_fd_, (sockaddr*)&ss, &len) < 0) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return endpoint(&ss, len);
}

std::expected<endpoint, std::error_code> socket::peer_endpoint() const {
  sockaddr_storage ss{};
  socklen_t len = sizeof(ss);
  if (::getpeername(sock_fd_, (sockaddr*)&ss, &len) < 0) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return endpoint(&ss, len);
}

std::error_code socket::error() {
  int err;
  socklen_t err_len = sizeof(err);
  if (::getsockopt(sock_fd_, SOL_SOCKET, SO_ERROR, &err, &err_len) < 0) {
    return std::error_code(errno, std::generic_category());
  }
  return std::error_code(err, std::generic_category());
}

std::expected<int, std::error_code> socket::type() const {
  int type;
  socklen_t type_len = sizeof(type);
  if (::getsockopt(sock_fd_, SOL_SOCKET, SO_TYPE, &type, &type_len) < 0) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return type;
}

std::expected<bool, std::error_code> socket::acceptconn() const {
  int is_listening;
  socklen_t is_listening_len = sizeof(is_listening);
  if (::getsockopt(sock_fd_, SOL_SOCKET, SO_ACCEPTCONN, &is_listening,
                   &is_listening_len) < 0) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return is_listening != 0;
}

std::error_code socket::reuseaddr(bool enable) {
  return set_bool_option(SOL_SOCKET, SO_REUSEADDR, enable);
}

std::error_code socket::reuseport(bool enable) {
  return set_bool_option(SOL_SOCKET, SO_REUSEPORT, enable);
}

std::error_code socket::timestampns(bool enable) {
  return set_bool_option(SOL_SOCKET, SO_TIMESTAMPNS, enable);
}

std::error_code socket::recvtimeout(long tv_sec, long tv_usec) {
  return set_timeval_option(SOL_SOCKET, SO_RCVTIMEO, tv_sec, tv_usec);
}

std::error_code socket::sendtimeout(long tv_sec, long tv_usec) {
  return set_timeval_option(SOL_SOCKET, SO_SNDTIMEO, tv_sec, tv_usec);
}

std::error_code socket::ip_pktinfo(bool enable) {
  return set_bool_option(IPPROTO_IP, IP_PKTINFO, enable);
}

std::error_code socket::ip_recvttl(bool enable) {
  return set_bool_option(IPPROTO_IP, IP_RECVTTL, enable);
}

std::error_code socket::ip_recvtos(bool enable) {
  return set_bool_option(IPPROTO_IP, IP_RECVTOS, enable);
}

std::error_code socket::tcp_user_timeout(unsigned int time_ms) {
  return set_int32_option(SOL_TCP, TCP_USER_TIMEOUT,
                          static_cast<std::int32_t>(time_ms));
}

std::error_code socket::tcp_nodelay(bool enable) {
  return set_bool_option(SOL_TCP, TCP_NODELAY, enable);
}

std::error_code socket::tcp_keepalive(bool enable, int keepidle, int keepintvl,
                                      int keepcnt) {
  std::error_code ec{};
  ec = set_bool_option(SOL_SOCKET, SO_KEEPALIVE, enable);
  if (ec) return ec;
  if (!enable) return {};
  ec = set_int32_option(SOL_TCP, TCP_KEEPIDLE, keepidle);
  if (ec) return ec;
  ec = set_int32_option(SOL_TCP, TCP_KEEPINTVL, keepintvl);
  if (ec) return ec;
  return set_int32_option(SOL_TCP, TCP_KEEPCNT, keepcnt);
}

std::error_code socket::set_bool_option(int level, int option, bool enable) {
  const int on = enable ? 1 : 0;
  if (::setsockopt(sock_fd_, level, option, &on, sizeof(on)) < 0) {
    return std::error_code(errno, std::generic_category());
  }
  return {};
}

std::error_code socket::set_timeval_option(int level, int option, long tv_sec,
                                           long tv_usec) {
  timeval tv = {.tv_sec = tv_sec, .tv_usec = tv_usec};
  if (::setsockopt(sock_fd_, level, option, &tv, sizeof(tv)) < 0) {
    return std::error_code(errno, std::generic_category());
  }
  return {};
}

std::error_code socket::set_int32_option(int level, int option,
                                         std::int32_t value) {
  if (::setsockopt(sock_fd_, level, option, &value, sizeof(value)) < 0) {
    return std::error_code(errno, std::generic_category());
  }
  return {};
}

void socket::reset(int sock_fd) noexcept {
  if (sock_fd_ >= 0) {
    ::close(sock_fd_);
  }
  sock_fd_ = sock_fd;
}

}  // namespace knet
