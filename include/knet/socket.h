#ifndef KNET_SOCKET_H_
#define KNET_SOCKET_H_

#include <netinet/in.h>
#include <netinet/tcp.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <unistd.h>

#include <expected>
#include <system_error>
#include <utility>

#include "knet/endpoint.h"

namespace knet {

/**
 * @brief RAII wrapper around a POSIX socket file descriptor.
 *
 * Creates the socket on construction and closes it on destruction. Ownership
 * can be transferred with move construction or move assignment; copying is
 * disabled. A moved-from socket holds a file descriptor of `-1`.
 */
class socket {
 public:
  /**
   * @brief Create a socket with the given family, type, and protocol.
   *
   * Wraps `::socket()`.
   *
   * @param family Address family (e.g., `AF_INET` or `AF_INET6`).
   * @param socktype Socket type (e.g., `SOCK_STREAM` or `SOCK_DGRAM`).
   * @param protocol Protocol number, defaults to `IPPROTO_IP`.
   * @throws std::system_error if the underlying `::socket()` call fails,
   *         carrying the current `errno`.
   */
  socket(sa_family_t family, int socktype, int protocol = IPPROTO_IP)
      : sock_fd_(::socket(family, socktype, protocol)) {
    if (sock_fd_ < 0) {
      throw std::system_error({errno, std::generic_category()}, "socket");
    }
  }

  /**
   * @brief Adopt an existing socket file descriptor.
   *
   * Validates that `sockfd` refers to an open socket and takes ownership of
   * it. The caller must not close the descriptor afterwards.
   *
   * @param sockfd Existing socket file descriptor to adopt.
   * @throws std::system_error if `::fstat()` fails (carrying the current
   *         `errno`) or if `sockfd` is not a socket (`EBADF`).
   */
  socket(int sockfd) {
    struct stat st;
    if (::fstat(sockfd, &st) < 0) {
      throw std::system_error({errno, std::generic_category()}, "fstat");
    }
    if (!S_ISSOCK(st.st_mode)) {
      throw std::system_error({EBADF, std::generic_category()}, "sockfd");
    }
    sock_fd_ = sockfd;
  }

  /**
   * @brief Destroy the socket, closing its file descriptor if still open.
   */
  ~socket() noexcept { reset(); }

  /**
   * @brief Move-construct a socket, taking ownership of `other`'s descriptor.
   *
   * @param other Socket to move from; its file descriptor becomes `-1`.
   */
  socket(socket&& other) noexcept
      : sock_fd_(std::exchange(other.sock_fd_, -1)) {}

  /**
   * @brief Move-assign a socket, closing the current descriptor first.
   *
   * Self-assignment is a no-op.
   *
   * @param other Socket to move from; its file descriptor becomes `-1`.
   * @return Reference to this socket.
   */
  socket& operator=(socket&& other) noexcept {
    if (this != &other) {
      reset(std::exchange(other.sock_fd_, -1));
    }
    return *this;
  }

  /**
   * @brief Copy construction is disabled; sockets are not copyable.
   */
  socket(const socket&) = delete;

  /**
   * @brief Copy assignment is disabled; sockets are not copyable.
   */
  socket& operator=(const socket&) = delete;

  /**
   * @brief Get the underlying file descriptor.
   *
   * @return The socket file descriptor, or `-1` if the socket was moved from
   *         or has no open descriptor.
   */
  inline int fd() const noexcept { return sock_fd_; }

  /**
   * @brief Get the local address bound to the socket.
   *
   * Wraps `::getsockname()`.
   *
   * @return The local endpoint on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::expected<knet::endpoint, std::error_code> local_endpoint() {
    struct sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (::getsockname(sock_fd_, (struct sockaddr*)&ss, &len) < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return knet::endpoint(&ss, len);
  }

  /**
   * @brief Get the address of the peer connected to the socket.
   *
   * Wraps `::getpeername()`.
   *
   * @return The peer endpoint on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::expected<knet::endpoint, std::error_code> peer_endpoint() {
    struct sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (::getpeername(sock_fd_, (struct sockaddr*)&ss, &len) < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return knet::endpoint(&ss, len);
  }

  /**
   * @brief Retrieve and clear the pending socket error status.
   *
   * Wraps `::getsockopt()` with `SO_ERROR` on `SOL_SOCKET`. Reading
   * `SO_ERROR` clears the pending error. An error from the `::getsockopt()`
   * call itself is reported the same way as a pending socket error.
   *
   * @return Empty error code if there is no pending error, otherwise the
   *         current `errno` or the pending socket error as a
   *         `std::error_code`.
   */
  std::error_code error() {
    int err;
    socklen_t err_len = sizeof(err);
    if (::getsockopt(sock_fd_, SOL_SOCKET, SO_ERROR, &err, &err_len) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return std::error_code(err, std::generic_category());
  }

  /**
   * @brief Get the socket type.
   *
   * Wraps `::getsockopt()` with `SO_TYPE` on `SOL_SOCKET`.
   *
   * @return The socket type (e.g., `SOCK_STREAM` or `SOCK_DGRAM`) on success,
   *         or the current `errno` as a `std::error_code` on failure.
   */
  std::expected<int, std::error_code> type() {
    int type;
    socklen_t type_len = sizeof(type);
    if (::getsockopt(sock_fd_, SOL_SOCKET, SO_TYPE, &type, &type_len) < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return type;
  }

  /**
   * @brief Query whether the socket is listening for connections.
   *
   * Wraps `::getsockopt()` with `SO_ACCEPTCONN` on `SOL_SOCKET`.
   *
   * @return `true` if the socket is accepting connections, `false` otherwise,
   *         or the current `errno` as a `std::error_code` on failure.
   */
  std::expected<bool, std::error_code> acceptconn() {
    int is_listening;
    socklen_t is_listening_len = sizeof(is_listening);
    if (::getsockopt(sock_fd_, SOL_SOCKET, SO_ACCEPTCONN, &is_listening,
                     &is_listening_len) < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return is_listening != 0;
  }

  /**
   * @brief Enable or disable local address reuse.
   *
   * Wraps `::setsockopt()` with `SO_REUSEADDR` on `SOL_SOCKET`.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code reuseaddr(bool enable) {
    const int on = enable ? 1 : 0;
    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_REUSEADDR, &on, sizeof(on)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Enable or disable local port reuse.
   *
   * Wraps `::setsockopt()` with `SO_REUSEPORT` on `SOL_SOCKET`.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code reuseport(bool enable) {
    const int on = enable ? 1 : 0;
    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_REUSEPORT, &on, sizeof(on)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Set the receive timeout for the socket.
   *
   * Wraps `::setsockopt()` with `SO_RCVTIMEO` on `SOL_SOCKET`.
   *
   * @param tv_sec Seconds part of the timeout.
   * @param tv_usec Microseconds part of the timeout.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code recvtimeout(long tv_sec, long tv_usec) {
    struct timeval tv = {.tv_sec = tv_sec, .tv_usec = tv_usec};
    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_RCVTIMEO, &tv, sizeof(tv)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Set the send timeout for the socket.
   *
   * Wraps `::setsockopt()` with `SO_SNDTIMEO` on `SOL_SOCKET`.
   *
   * @param tv_sec Seconds part of the timeout.
   * @param tv_usec Microseconds part of the timeout.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code sendtimeout(long tv_sec, long tv_usec) {
    struct timeval tv = {.tv_sec = tv_sec, .tv_usec = tv_usec};
    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_SNDTIMEO, &tv, sizeof(tv)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Set the TCP user timeout.
   *
   * Wraps `::setsockopt()` with `TCP_USER_TIMEOUT` on `SOL_TCP`.
   *
   * @param time_ms Maximum time in milliseconds that transmitted data may
   *        remain unacknowledged before the connection is forcefully closed;
   *        `0` uses the system default.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code tcp_user_timeout(unsigned int time_ms) {
    if (::setsockopt(sock_fd_, SOL_TCP, TCP_USER_TIMEOUT, &time_ms,
                     sizeof(time_ms)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Enable or disable `TCP_NODELAY`.
   *
   * Wraps `::setsockopt()` with `TCP_NODELAY` on `SOL_TCP`.
   *
   * @param enable `true` to disable Nagle's algorithm, `false` to enable it.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code tcp_nodelay(bool enable) {
    const int on = enable ? 1 : 0;
    if (::setsockopt(sock_fd_, SOL_TCP, TCP_NODELAY, &on, sizeof(on)) < 0) {
      return std::error_code(errno, std::generic_category());
    }
    return {};
  }

  /**
   * @brief Enable TCP keepalive and configure its tuning parameters.
   *
   * Enables `SO_KEEPALIVE` and sets `TCP_KEEPIDLE`, `TCP_KEEPINTVL`, and
   * `TCP_KEEPCNT` using `::setsockopt()`.
   *
   * @param enable Whether to enable or disable TCP keepalive. If disabled,
   *        the other parameters have no effect.
   * @param keepidle Idle time in seconds before keepalive probes start.
   * @param keepintvl Interval in seconds between keepalive probes.
   * @param keepcnt Number of probes sent before the connection is dropped.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code tcp_keepalive(bool enable, int keepidle, int keepintvl,
                                int keepcnt) {
    const int on = enable ? 1 : 0;

    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) < 0) {
      goto return_errno;
    }
    if (on == 0) {
      goto return_success;
    }
    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPIDLE, &keepidle,
                     sizeof(keepidle)) < 0) {
      goto return_errno;
    }
    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPINTVL, &keepintvl,
                     sizeof(keepintvl)) < 0) {
      goto return_errno;
    }
    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPCNT, &keepcnt,
                     sizeof(keepcnt)) < 0) {
      goto return_errno;
    }

  return_success:
    return {};
  return_errno:
    return std::error_code(errno, std::generic_category());
  }

 private:
  /**
   * @brief Close the current descriptor (if any) and adopt a new one.
   *
   * @param sock_fd File descriptor to adopt, or `-1` to leave the socket
   *        without an open descriptor.
   */
  inline void reset(int sock_fd = -1) noexcept {
    if (sock_fd_ >= 0) {
      ::close(sock_fd_);
    }
    sock_fd_ = sock_fd;
  }

 private:
  /// Underlying socket file descriptor, or `-1` when no descriptor is owned.
  int sock_fd_{-1};
};

}  // namespace knet

#endif  // !KNET_SOCKET_H_
