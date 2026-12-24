#ifndef KNET_TCP_ACCEPTOR_H_
#define KNET_TCP_ACCEPTOR_H_

#include <liburing.h>

#include <atomic>
#include <cstdint>
#include <functional>
#include <memory>

#include "knet/endpoint.h"
#include "knet/eventloop.h"
#include "knet/socket.h"

namespace knet::tcp {

/**
 * @brief Asynchronous TCP connection acceptor backed by `io_uring`.
 *
 * Owns a listening socket bound to a local endpoint and accepts connections
 * with a multishot accept request on an `eventloop`. The acceptor should be
 * managed by `std::shared_ptr` so asynchronous completions can retain it.
 */
class acceptor : public std::enable_shared_from_this<acceptor> {
 public:
  /**
   * @brief Construct an acceptor and prepare the listening socket.
   *
   * Enables `SO_REUSEADDR`, binds the socket to `ep`, and starts listening.
   *
   * @param loop Event loop used for accept operations.
   * @param ep Local endpoint to bind and listen on.
   * @param new_connection Callback invoked with each accepted connection.
   *        May be empty, in which case accepted sockets are closed.
   * @throws std::system_error if creating, configuring, binding, or listening
   *         on the socket fails.
   */
  acceptor(eventloop& loop, const endpoint& ep,
           std::function<void(socket&&)> new_connection);

  /**
   * @brief Destroy the acceptor and cancel any in-flight accept operation.
   *
   * If an accept request is pending, cancellation is issued on the event loop
   * owner thread. Cleanup errors are ignored during destruction.
   */
  ~acceptor();

  acceptor(const acceptor&) = delete;
  acceptor& operator=(const acceptor&) = delete;
  acceptor(acceptor&&) = delete;
  acceptor& operator=(acceptor&&) = delete;

  /**
   * @brief Start accepting incoming connections.
   *
   * Must be called on the event loop owner thread. If an accept request is
   * already active, this call has no additional effect.
   *
   * @throws std::system_error if submitting the accept request fails.
   */
  void start_accept();

  /**
   * @brief Stop accepting incoming connections.
   *
   * Clears the accepting state immediately and dispatches cancellation of any
   * in-flight accept operation to the event loop owner thread. This method is
   * safe to call from any thread.
   */
  void stop_accept();

 private:
  void arm_accept();
  static void prepare_accept(io_uring_sqe* sqe, int fd);
  void handle_accept(std::uint64_t generation, int res, unsigned flags);
  void handle_error(const int errnum, const bool more);

  eventloop& loop_;
  endpoint endpoint_;
  socket socket_;
  std::atomic_bool accepting_{false};
  std::uint64_t accept_generation_{0};
  eventloop::request_id accept_request_id_{0};
  std::function<void(socket&&)> new_connection_;
};

}  // namespace knet::tcp

#endif  // !KNET_TCP_ACCEPTOR_H_
