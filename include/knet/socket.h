#ifndef KNET_SOCKET_H_
#define KNET_SOCKET_H_

#include <netinet/in.h>
#include <sys/socket.h>

#include <cstddef>
#include <cstdint>
#include <expected>
#include <system_error>

#include "knet/endpoint.h"
#include "knet/socket_message.h"

namespace knet {

/**
 * @brief RAII wrapper around a POSIX socket file descriptor.
 *
 * Creates a new socket with `::socket()` or adopts an existing descriptor on
 * construction, and closes the owned descriptor on destruction. Ownership can
 * be transferred with move construction or move assignment; copying is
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
  socket(sa_family_t family, int socktype, int protocol = IPPROTO_IP);

  /**
   * @brief Adopt an existing socket file descriptor.
   *
   * Validates that `sockfd` refers to an open socket and takes ownership of
   * it. On success, the caller must not close the descriptor afterwards; on
   * failure, ownership remains with the caller.
   *
   * @param sockfd Existing socket file descriptor to adopt.
   * @throws std::system_error if `::fstat()` fails (carrying the current
   *         `errno`) or if `sockfd` is not a socket (`EBADF`).
   */
  socket(int sockfd);

  /**
   * @brief Destroy the socket, closing its file descriptor if still open.
   */
  ~socket() noexcept;

  /**
   * @brief Move-construct a socket, taking ownership of `other`'s descriptor.
   *
   * @param other Socket to move from; its file descriptor becomes `-1`.
   */
  socket(socket&& other) noexcept;

  /**
   * @brief Move-assign a socket, closing the current descriptor first.
   *
   * Self-assignment is a no-op.
   *
   * @param other Socket to move from; its file descriptor becomes `-1`.
   * @return Reference to this socket.
   */
  socket& operator=(socket&& other) noexcept;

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
  int fd() const noexcept { return sock_fd_; }

  /**
   * @brief Bind the socket to a local endpoint.
   *
   * Wraps `::bind()`.
   *
   * @param endpoint Local endpoint to bind to.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code bind(const endpoint& endpoint);

  /**
   * @brief Mark the socket as passive and start listening for connections.
   *
   * Wraps `::listen()` with a backlog of `SOMAXCONN`.
   *
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code listen();

  /**
   * @brief Accept an incoming connection on a listening socket.
   *
   * Wraps `::accept4()`.
   *
   * @param accept_flags Additional flags passed to `::accept4()` (e.g.,
   *        `SOCK_NONBLOCK` or `SOCK_CLOEXEC`).
   * @param peer_endpoint Optional output receiving the peer endpoint; not
   *        written when `nullptr`.
   * @return The accepted connection file descriptor on success, or the
   *         current `errno` as a `std::error_code` on failure. The caller
   *         owns the returned descriptor.
   */
  std::expected<int, std::error_code> accept(int accept_flags = 0,
                                             endpoint* peer_endpoint = nullptr);

  /**
   * @brief Initiate a connection to a remote endpoint.
   *
   * Wraps `::connect()`. On a non-blocking socket, `EINPROGRESS` is reported
   * through the returned error code; call `error()` once the socket becomes
   * writable to retrieve the final connection status.
   *
   * @param endpoint Remote endpoint to connect to.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code connect(const endpoint& endpoint);

  /**
   * @brief Receive data from the socket.
   *
   * Wraps `::recv()`.
   *
   * @param buf Buffer to write received data into.
   * @param len Maximum number of bytes to receive.
   * @param msg_flags Flags passed to `::recv()`; set `MSG_DONTWAIT` for a
   *        non-blocking receive, and see `peek()` for the socket-type
   *        behavior of `MSG_TRUNC`.
   * @return Number of bytes received on success, or the current `errno` as a
   *         `std::error_code` on failure. On stream sockets, `0` means the
   *         peer closed the connection; on datagram sockets, `0` indicates a
   *         zero-length datagram. With `MSG_TRUNC` on a datagram socket, the
   *         return value is the real datagram length even when it exceeds
   *         `len`.
   */
  std::expected<ssize_t, std::error_code> recv(void* buf, std::size_t len,
                                               int msg_flags = 0);

  /**
   * @brief Receive up to `len` bytes, waiting for the full amount.
   *
   * Calls `recv()` with `MSG_WAITALL` combined with `msg_flags`. On stream
   * sockets (e.g., TCP), blocks until `len` bytes have been received, though
   * the call may still return fewer bytes if a signal is caught, an error
   * occurs, or the peer closes the connection. On datagram sockets,
   * `MSG_WAITALL` is not supported and the call returns after a single
   * datagram.
   *
   * @param buf Buffer to write received data into.
   * @param len Number of bytes to receive.
   * @param msg_flags Additional flags passed to `::recv()`.
   * @return Number of bytes received on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::expected<ssize_t, std::error_code> recv_all(void* buf, std::size_t len,
                                                   int msg_flags = 0);

  /**
   * @brief Receive data without removing it from the receive queue.
   *
   * Calls `recv()` with `MSG_PEEK` combined with `msg_flags`.
   *
   * The behavior of `MSG_TRUNC` in `msg_flags` depends on the socket type:
   * - On stream sockets (e.g., TCP), `MSG_TRUNC` causes the bytes to be
   *   discarded rather than copied into `buf`; the return value is the
   *   number of bytes that would have been read (at most `len`). Because
   *   `MSG_PEEK` is set, the data stays in the receive queue.
   * - On datagram sockets (e.g., UDP), the call returns the real datagram
   *   length even when it exceeds `len`; up to `len` bytes of the datagram
   *   are still copied into `buf`, and the datagram stays in the receive
   *   queue.
   *
   * @param buf Buffer to write received data into.
   * @param len Maximum number of bytes to receive.
   * @param msg_flags Additional flags passed to `::recv()` (e.g.,
   *        `MSG_DONTWAIT`, `MSG_TRUNC`).
   * @return Number of bytes received on success, or the current `errno` as a
   *         `std::error_code` on failure. With `MSG_TRUNC` on a datagram
   *         socket, this is the real datagram length rather than the number
   *         of bytes copied.
   */
  std::expected<ssize_t, std::error_code> peek(void* buf, std::size_t len,
                                               int msg_flags = 0);

  /**
   * @brief Send data on the socket.
   *
   * Wraps `::send()` with `MSG_NOSIGNAL` always set, so writing to a closed
   * peer does not raise `SIGPIPE`.
   *
   * @param buf Data to send.
   * @param len Number of bytes to send.
   * @param msg_flags Flags passed to `::send()`; set `MSG_DONTWAIT` for a
   *        non-blocking send.
   * @return Number of bytes sent on success, or the current `errno` as a
   *         `std::error_code` on failure. On stream sockets (e.g., TCP), the
   *         return value may be fewer than `len`; on datagram sockets (e.g.,
   *         UDP), the send is atomic and the return value is `len`.
   */
  std::expected<ssize_t, std::error_code> send(const void* buf, std::size_t len,
                                               int msg_flags = 0);

  /**
   * @brief Send all `len` bytes from `buf`.
   *
   * Repeatedly calls `send()` until all bytes have been sent. Transient
   * `EAGAIN` and `EINTR` errors are retried; any other error is returned.
   *
   * @param buf Data to send.
   * @param len Number of bytes to send.
   * @param msg_flags Reserved; ignored by the current implementation.
   * @param sended_len Optional output receiving the number of bytes sent
   *        before the failed `send()` call; ignored when `nullptr`. It is
   *        written only on failure and left unchanged on success.
   * @return Total number of bytes sent on success, or the non-transient error
   *         reported by the failed `send()` call.
   */
  std::expected<ssize_t, std::error_code> send_all(
      const void* buf, std::size_t len, int msg_flags = 0,
      std::size_t* sended_len = nullptr);

  /**
   * @brief Receive data and the sender's endpoint.
   *
   * Wraps `::recvfrom()`.
   *
   * @param buf Buffer to write received data into.
   * @param len Maximum number of bytes to receive.
   * @param peer_endpoint Optional output receiving the sender endpoint; not
   *        written when `nullptr`.
   * @param msg_flags Flags passed to `::recvfrom()`; set `MSG_DONTWAIT` for a
   *        non-blocking receive, and see `peek()` for the socket-type
   *        behavior of `MSG_TRUNC`.
   * @return Number of bytes received on success, or the current `errno` as a
   *         `std::error_code` on failure. With `MSG_TRUNC` on a datagram
   *         socket, the return value is the real datagram length even when it
   *         exceeds `len`.
   */
  std::expected<ssize_t, std::error_code> recvfrom(void* buf, std::size_t len,
                                                   endpoint* peer_endpoint,
                                                   int msg_flags = 0);

  /**
   * @brief Receive data and the sender's endpoint without consuming it.
   *
   * Calls `recvfrom()` with `MSG_PEEK` combined with `msg_flags`. On datagram
   * sockets (e.g., UDP), setting `MSG_TRUNC` in `msg_flags` returns the real
   * datagram length even when it exceeds `len`; up to `len` bytes of the
   * datagram are still copied into `buf`, and the datagram stays in the
   * receive queue. See `peek()` for the stream-socket behavior of
   * `MSG_TRUNC`.
   *
   * @param buf Buffer to write received data into.
   * @param len Maximum number of bytes to receive.
   * @param peer_endpoint Optional output receiving the sender endpoint; not
   *        written when `nullptr`.
   * @param msg_flags Additional flags passed to `::recvfrom()`.
   * @return Number of bytes received on success, or the current `errno` as a
   *         `std::error_code` on failure. With `MSG_TRUNC` on a datagram
   *         socket, this is the real datagram length rather than the number
   *         of bytes copied.
   */
  std::expected<ssize_t, std::error_code> peekfrom(void* buf, std::size_t len,
                                                   endpoint* peer_endpoint,
                                                   int msg_flags = 0);

  /**
   * @brief Send data to a specific endpoint.
   *
   * Wraps `::sendto()` with `MSG_NOSIGNAL` always set, so writing to a closed
   * peer does not raise `SIGPIPE`.
   *
   * @param buf Data to send.
   * @param len Number of bytes to send.
   * @param endpoint Destination endpoint.
   * @param msg_flags Flags passed to `::sendto()`; set `MSG_DONTWAIT` for a
   *        non-blocking send.
   * @return Number of bytes sent on success, or the current `errno` as a
   *         `std::error_code` on failure. For datagram sockets (e.g., UDP),
   *         the send is atomic: the return value is `len` on success and
   *         partial writes do not occur (datagrams too large to transmit
   *         atomically fail with `EMSGSIZE`). On connected stream sockets
   *         (e.g., TCP), `endpoint` is ignored and fewer than `len` bytes may
   *         be sent, as with `send()`.
   */
  std::expected<ssize_t, std::error_code> sendto(const void* buf,
                                                 std::size_t len,
                                                 const endpoint& endpoint,
                                                 int msg_flags = 0);

  /**
   * @brief Receive a message with an optional peer address and control data.
   *
   * Wraps `::recvmsg()`. Payload data is written into the
   * `sockmsg_iobuf` referenced by `header`, the sender address is written
   * into the endpoint referenced by `header` when present, and received
   * ancillary data is written into the header's owned control-message storage.
   * The kernel updates the header's `msg_namelen`, `msg_controllen`, and
   * `msg_flags` fields; inspect `header.msghdr()` after the call to retrieve
   * the actual address length, control-data length, and received message
   * flags.
   *
   * The `sockmsg_iobuf` objects and `endpoint` object referenced by
   * `header`, along with their underlying storage, must remain alive and
   * unmoved during the call.
   *
   * @param header Message header describing the receive buffer and optional
   *        endpoint and control-message storage.
   * @param msg_flags Flags passed to `::recvmsg()` (e.g., `MSG_DONTWAIT`,
   *        `MSG_PEEK`, `MSG_TRUNC`, or `MSG_CMSG_CLOEXEC`).
   * @return Number of payload bytes received on success, or the current
   *         `errno` as a `std::error_code` on failure. On stream sockets, `0`
   *         means the peer closed the connection; on datagram sockets, `0`
   *         indicates a zero-length datagram. With `MSG_TRUNC` on a datagram
   *         socket, the return value is the real datagram length even when it
   *         exceeds the receive buffer size. If received control data is
   *         truncated, the call succeeds and sets `MSG_CTRUNC` in the header's
   *         `msg_flags`.
   */
  std::expected<ssize_t, std::error_code> recvmsg(sockmsg_header& header,
                                                  int msg_flags = 0);

  /**
   * @brief Send a message with an optional destination address and control
   *        data.
   *
   * Wraps `::sendmsg()` with `MSG_NOSIGNAL` always set, so writing to a closed
   * peer does not raise `SIGPIPE`. Payload data is sent from the
   * `sockmsg_iobuf` referenced by `header`; for unconnected sockets, the
   * destination address is taken from the endpoint referenced by `header`. Any
   * control messages are sent from the header's owned control-message storage.
   *
   * The `sockmsg_iobuf` objects and `endpoint` object referenced by
   * `header`, along with their underlying storage, must remain alive and
   * unmoved during the call. For an unconnected datagram socket, `header` must
   * contain a destination endpoint; otherwise the call fails with
   * `EDESTADDRREQ`.
   *
   * @param header Message header describing the payload, optional destination
   *        endpoint, and optional control messages.
   * @param msg_flags Additional flags passed to `::sendmsg()` and combined
   *        with `MSG_NOSIGNAL` (e.g., `MSG_DONTWAIT`).
   * @return Number of payload bytes sent on success, or the current `errno` as
   *         a `std::error_code` on failure. On stream sockets, the return value
   *         may be fewer than the payload size. On datagram sockets, sends are
   *         atomic and the return value equals the payload size. When the peer
   *         of a stream connection has closed, `EPIPE` is returned without
   *         raising `SIGPIPE`.
   */
  std::expected<ssize_t, std::error_code> sendmsg(const sockmsg_header& header,
                                                  int msg_flags = 0);

  /**
   * @brief Shut down part or all of a full-duplex connection.
   *
   * Wraps `::shutdown()`. Shutting down disables the selected direction(s) of
   * data transfer without closing the socket descriptor or releasing its
   * resources; the socket remains owned by this object and is closed by its
   * destructor or move assignment.
   *
   * - `SHUT_RD` disables further receive operations.
   * - `SHUT_WR` disables further send operations and causes the peer of a
   *   connected stream socket to observe end-of-file after queued data has
   *   been delivered.
   * - `SHUT_RDWR` disables both send and receive operations.
   *
   * @param how Direction to shut down: `SHUT_RD`, `SHUT_WR`, or `SHUT_RDWR`.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure (e.g., `EBADF` for a moved-from
   *         socket, `ENOTCONN` if the socket is not connected, or `EINVAL` for
   *         an invalid `how`).
   */
  std::error_code shutdown(int how);

  /**
   * @brief Shut down the receive side of the connection.
   *
   * Equivalent to `shutdown(SHUT_RD)`. No further data can be received; on a
   * connected stream socket, subsequent receives report end-of-file.
   *
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code shutdown_read();

  /**
   * @brief Shut down the send side of the connection.
   *
   * Equivalent to `shutdown(SHUT_WR)`. No further data can be sent; on a
   * connected stream socket, the peer observes end-of-file after any queued
   * data has been delivered, while this side remains able to receive.
   *
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code shutdown_write();

  /**
   * @brief Shut down both send and receive sides of the connection.
   *
   * Equivalent to `shutdown(SHUT_RDWR)`.
   *
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code shutdown_both();

  /**
   * @brief Get the local endpoint associated with the socket.
   *
   * Wraps `::getsockname()`.
   *
   * @return The local endpoint on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::expected<endpoint, std::error_code> local_endpoint() const;

  /**
   * @brief Get the address of the peer connected to the socket.
   *
   * Wraps `::getpeername()`.
   *
   * @return The peer endpoint on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::expected<endpoint, std::error_code> peer_endpoint() const;

  /**
   * @brief Retrieve and clear the pending socket error status.
   *
   * Wraps `::getsockopt()` with `SO_ERROR` on `SOL_SOCKET`. Reading
   * `SO_ERROR` clears the pending error. An error from the `::getsockopt()`
   * call itself is reported the same way as a pending socket error.
   *
   * @return An error code with value `0` (evaluates to `false`) if there is
   *         no pending error; otherwise the current `errno` (if
   *         `::getsockopt()` failed) or the pending socket error as a
   *         `std::error_code`.
   */
  std::error_code error();

  /**
   * @brief Get the socket type.
   *
   * Wraps `::getsockopt()` with `SO_TYPE` on `SOL_SOCKET`.
   *
   * @return The socket type (e.g., `SOCK_STREAM` or `SOCK_DGRAM`) on success,
   *         or the current `errno` as a `std::error_code` on failure.
   */
  std::expected<int, std::error_code> type() const;

  /**
   * @brief Query whether the socket is listening for connections.
   *
   * Wraps `::getsockopt()` with `SO_ACCEPTCONN` on `SOL_SOCKET`.
   *
   * @return `true` if the socket is accepting connections, `false` otherwise,
   *         or the current `errno` as a `std::error_code` on failure.
   */
  std::expected<bool, std::error_code> acceptconn() const;

  /**
   * @brief Enable or disable local address reuse.
   *
   * Wraps `::setsockopt()` with `SO_REUSEADDR` on `SOL_SOCKET`.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code reuseaddr(bool enable);

  /**
   * @brief Enable or disable local port reuse.
   *
   * Wraps `::setsockopt()` with `SO_REUSEPORT` on `SOL_SOCKET`.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code reuseport(bool enable);

  /**
   * @brief Enable or disable nanosecond receive timestamps.
   *
   * Wraps `::setsockopt()` with `SO_TIMESTAMPNS` on `SOL_SOCKET`. When
   * enabled, received data provides an `SCM_TIMESTAMPNS` ancillary message
   * containing a `struct timespec` receive timestamp.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code timestampns(bool enable);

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
  std::error_code recvtimeout(long tv_sec, long tv_usec);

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
  std::error_code sendtimeout(long tv_sec, long tv_usec);

  /**
   * @brief Enable or disable delivery of IPv4 packet information.
   *
   * Wraps `::setsockopt()` with `IP_PKTINFO` on `IPPROTO_IP`. When enabled,
   * received datagrams provide an `IP_PKTINFO` ancillary message describing
   * the destination address and incoming interface.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code ip_pktinfo(bool enable);

  /**
   * @brief Enable or disable delivery of the received IPv4 TTL.
   *
   * Wraps `::setsockopt()` with `IP_RECVTTL` on `IPPROTO_IP`. When enabled,
   * received datagrams provide an `IP_TTL` ancillary message containing the
   * packet's Time-To-Live value.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code ip_recvttl(bool enable);

  /**
   * @brief Enable or disable delivery of the received IPv4 TOS.
   *
   * Wraps `::setsockopt()` with `IP_RECVTOS` on `IPPROTO_IP`. When enabled,
   * received datagrams provide an `IP_TOS` ancillary message containing the
   * packet's Type-Of-Service byte.
   *
   * @param enable `true` to enable, `false` to disable.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code ip_recvtos(bool enable);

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
  std::error_code tcp_user_timeout(unsigned int time_ms);

  /**
   * @brief Enable or disable `TCP_NODELAY`.
   *
   * Wraps `::setsockopt()` with `TCP_NODELAY` on `SOL_TCP`.
   *
   * @param enable `true` to disable Nagle's algorithm, `false` to enable it.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code tcp_nodelay(bool enable);

  /**
   * @brief Enable TCP keepalive and configure its tuning parameters.
   *
   * Sets `SO_KEEPALIVE` according to `enable`; when enabling keepalive, it
   * also sets `TCP_KEEPIDLE`, `TCP_KEEPINTVL`, and `TCP_KEEPCNT` using
   * `::setsockopt()`.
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
                                int keepcnt);

 private:
  /**
   * @brief Enable or disable a boolean socket option.
   *
   * @param level Protocol level passed to `::setsockopt()`.
   * @param option Option name passed to `::setsockopt()`.
   * @param enable `true` to set the option to `1`, `false` to set it to `0`.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code set_bool_option(int level, int option, bool enable);

  /**
   * @brief Set a `struct timeval` socket option.
   *
   * @param level Protocol level passed to `::setsockopt()`.
   * @param option Option name passed to `::setsockopt()`.
   * @param tv_sec Seconds part of the timeout.
   * @param tv_usec Microseconds part of the timeout.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code set_timeval_option(int level, int option, long tv_sec,
                                     long tv_usec);

  /**
   * @brief Set a 32-bit integer socket option.
   *
   * @param level Protocol level passed to `::setsockopt()`.
   * @param option Option name passed to `::setsockopt()`.
   * @param value 32-bit option value.
   * @return Empty error code on success, or the current `errno` as a
   *         `std::error_code` on failure.
   */
  std::error_code set_int32_option(int level, int option, std::int32_t value);

  /**
   * @brief Close the current descriptor (if any) and adopt a new one.
   *
   * @param sock_fd File descriptor to adopt, or `-1` to leave the socket
   *        without an open descriptor.
   */
  void reset(int sock_fd = -1) noexcept;

 private:
  /// Underlying socket file descriptor, or `-1` when no descriptor is owned.
  int sock_fd_{-1};
};

}  // namespace knet

#endif  // !KNET_SOCKET_H_
