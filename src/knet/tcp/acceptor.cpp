#include "knet/tcp/acceptor.h"

#include <liburing.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <cstdint>
#include <functional>
#include <iostream>
#include <memory>
#include <print>
#include <system_error>
#include <utility>

namespace knet {

namespace {

constexpr int kListenSockType = SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK;
constexpr int kConnSockType = SOCK_CLOEXEC | SOCK_NONBLOCK;

}  // namespace

acceptor::acceptor(eventloop& loop, const endpoint& ep,
                   std::function<void(socket&&)> new_connection)
    : loop_(loop),
      endpoint_(ep),
      socket_(ep.family(), kListenSockType, IPPROTO_TCP),
      new_connection_(std::move(new_connection)) {
  if (const auto ec = socket_.reuseaddr(true)) {
    throw std::system_error(ec, "acceptor::reuseaddr");
  }
  if (const auto ec = socket_.bind(endpoint_)) {
    throw std::system_error(ec, "acceptor::bind");
  }
  if (const auto ec = socket_.listen()) {
    throw std::system_error(ec, "acceptor::listen");
  }
}

acceptor::~acceptor() {
  const auto id = accept_request_id_;
  if (id == 0) return;
  loop_.dispatch([loop = &loop_, id]() { loop->cancel(id); });
}

void acceptor::start_accept() {
  loop_.owner_thread_assert();
  accepting_.store(true, std::memory_order_release);
  if (accept_request_id_ != 0) return;
  arm_accept();
}

void acceptor::stop_accept() {
  accepting_.store(false, std::memory_order_release);
  auto weak_self = weak_from_this();
  loop_.dispatch([this, weak_self = std::move(weak_self)]() {
    if (auto self = weak_self.lock()) {
      accept_generation_ += 1;
      const auto id = std::exchange(accept_request_id_, 0);
      if (id != 0) loop_.cancel(id);
      if (accepting_.load(std::memory_order_acquire)) arm_accept();
    }
  });
}

void acceptor::arm_accept() {
  if (!accepting_.load(std::memory_order_acquire) || accept_request_id_ != 0 ||
      loop_.is_stop_requested()) {
    return;
  }

  try {
    const auto generation = ++accept_generation_;
    const int fd = socket_.fd();
    auto weak_self = weak_from_this();
    accept_request_id_ =
        loop_.submit([fd](io_uring_sqe* sqe) { prepare_accept(sqe, fd); },
                     [weak_self = std::move(weak_self), generation](
                         int res, unsigned flags) {
                       if (auto self = weak_self.lock()) {
                         self->handle_accept(generation, res, flags);
                       } else if (res >= 0) {
                         ::close(res);
                       }
                     });
  } catch (const std::system_error& error) {
    if (error.code() == std::errc::operation_canceled) {
      accepting_.store(false, std::memory_order_release);
      return;
    }
    throw;
  }
}

void acceptor::prepare_accept(io_uring_sqe* sqe, int fd) {
  ::io_uring_prep_multishot_accept(sqe, fd, nullptr, nullptr, kConnSockType);
}

void acceptor::handle_accept(std::uint64_t generation, int res,
                             unsigned flags) {
  if (generation != accept_generation_) {
    if (res >= 0) {
      ::close(res);
    }
    return;
  }

  const bool more = (flags & IORING_CQE_F_MORE) != 0;
  if (!more) {
    accept_request_id_ = 0;
  }

  if (res < 0) {
    const int error_number = -res;
    if (error_number == ECANCELED) {
      return;
    }

    if (error_number == EINTR || error_number == EAGAIN ||
        error_number == ECONNABORTED) {
      if (!more) arm_accept();
      return;
    }

    accepting_.store(false, std::memory_order_release);
    const std::error_code ec(error_number, std::generic_category());
    std::println(std::cerr, "knet error - accept failed: {}", ec.message());
    return;
  }

  socket conn_socket(res);
  if (new_connection_) {
    new_connection_(std::move(conn_socket));
  }

  if (!more) {
    arm_accept();
  }
}

}  // namespace knet
