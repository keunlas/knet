#ifndef KNET_CHANNEL_H_
#define KNET_CHANNEL_H_

#include <cstddef>

#include "knet/eventloop.h"

namespace knet {

/**
 * @brief Associates an fd with an eventloop for io_uring operations.
 *
 * The channel borrows `fd` and does not close it. The fd must remain open until
 * all submitted operations complete. All methods must be called on the
 * eventloop's owner thread.
 */
class channel {
 public:
  /**
   * @brief Create a channel for `fd` on `loop`.
   *
   * @param loop Event loop used to submit and cancel operations.
   * @param fd File descriptor to operate on.
   * @throws std::system_error with `EBADF` if `fd` is negative.
   */
  channel(eventloop& loop, int fd);
  ~channel();

  /**
   * @brief Submit an asynchronous read from the channel's fd.
   *
   * @param buf Destination buffer; must remain valid until completion.
   * @param len Number of bytes to read.
   * @param cb Completion callback invoked on the eventloop owner thread.
   * @return Request ID for cancellation.
   */
  request_id read(void* buf, size_t len, knet::complete_fn cb);

  /**
   * @brief Submit an asynchronous write to the channel's fd.
   *
   * @param buf Source buffer; must remain valid until completion.
   * @param len Number of bytes to write.
   * @param cb Completion callback invoked on the eventloop owner thread.
   * @return Request ID for cancellation.
   */
  request_id write(const void* buf, size_t len, knet::complete_fn cb);

  /**
   * @brief Submit an asynchronous poll request for the channel's fd.
   *
   * @param events Poll events, such as `POLLIN` or `POLLOUT`.
   * @param cb Completion callback receiving the poll result and CQE flags.
   * @return Request ID for cancellation.
   */
  request_id poll(unsigned events, knet::complete_fn cb);

  /**
   * @brief Request cancellation of an operation submitted through this channel.
   *
   * @param id Request ID returned by `read()`, `write()`, or `poll()`.
   */
  void cancel(request_id id);

 private:
  eventloop& loop_;
  int fd_;
};

}  // namespace knet

#endif  // !KNET_CHANNEL_H_
