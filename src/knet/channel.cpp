#include "knet/channel.h"

#include <liburing.h>

#include <cerrno>
#include <limits>
#include <stdexcept>
#include <system_error>
#include <utility>

namespace knet {

namespace {

constexpr size_t kMaxIoSize = std::numeric_limits<unsigned>::max();

}  // namespace

channel::channel(eventloop& loop, int fd) : loop_(loop), fd_(fd) {
  if (fd_ < 0) {
    throw std::system_error(EBADF, std::generic_category(), "channel");
  }
}

channel::~channel() = default;

request_id channel::read(void* buf, size_t len, knet::complete_fn cb) {
  if (len > kMaxIoSize) {
    throw std::invalid_argument("channel::read length exceeds io_uring limit");
  }
  const auto nbytes = static_cast<unsigned>(len);
  return loop_.submit(
      [this, buf, nbytes](struct io_uring_sqe* sqe) {
        io_uring_prep_read(sqe, fd_, buf, nbytes, 0);
      },
      std::move(cb));
}

request_id channel::write(const void* buf, size_t len, knet::complete_fn cb) {
  if (len > kMaxIoSize) {
    throw std::invalid_argument("channel::write length exceeds io_uring limit");
  }
  const auto nbytes = static_cast<unsigned>(len);
  return loop_.submit(
      [this, buf, nbytes](struct io_uring_sqe* sqe) {
        io_uring_prep_write(sqe, fd_, buf, nbytes, 0);
      },
      std::move(cb));
}

request_id channel::poll(unsigned events, knet::complete_fn cb) {
  return loop_.submit(
      [this, events](struct io_uring_sqe* sqe) {
        io_uring_prep_poll_add(sqe, fd_, events);
      },
      std::move(cb));
}

void channel::cancel(request_id id) { loop_.cancel(id); }

}  // namespace knet
