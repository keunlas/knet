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
  std::expected<knet::endpoint, std::error_code> getsockname() {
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
  std::expected<knet::endpoint, std::error_code> getpeername() {
    struct sockaddr_storage ss{};
    socklen_t len = sizeof(ss);
    if (::getpeername(sock_fd_, (struct sockaddr*)&ss, &len) < 0) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return knet::endpoint(&ss, len);
  }

  /**
   * @brief Enable TCP keepalive and configure its tuning parameters.
   *
   * Enables `SO_KEEPALIVE` and sets `TCP_KEEPIDLE`, `TCP_KEEPINTVL`, and
   * `TCP_KEEPCNT` using `::setsockopt()`.
   *
   * @param keepidle Idle time in seconds before keepalive probes start.
   * @param keepintvl Interval in seconds between keepalive probes.
   * @param keepcnt Number of probes sent before the connection is dropped.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code tcp_keepalive(int keepidle, int keepintvl, int keepcnt) {
    int on{1};
    if (::setsockopt(sock_fd_, SOL_SOCKET, SO_KEEPALIVE, &on, sizeof(on)) < 0) {
      return std::error_code(errno, std::generic_category());
    }

    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPIDLE, &keepidle,
                     sizeof(keepidle)) < 0) {
      return std::error_code(errno, std::generic_category());
    }

    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPINTVL, &keepintvl,
                     sizeof(keepintvl)) < 0) {
      return std::error_code(errno, std::generic_category());
    }

    if (::setsockopt(sock_fd_, SOL_TCP, TCP_KEEPCNT, &keepcnt,
                     sizeof(keepcnt)) < 0) {
      return std::error_code(errno, std::generic_category());
    }

    return {};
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
