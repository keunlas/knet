#ifndef KNET_TCP_CONNECTION_H_
#define KNET_TCP_CONNECTION_H_

#include <iostream>
#include <memory>

#include "knet/buffer.h"
#include "knet/endpoint.h"
#include "knet/eventloop.h"
#include "knet/socket.h"

namespace knet::tcp {

class connection : public std::enable_shared_from_this<connection> {
 public:
  connection(eventloop& loop, socket&& sock)
      : loop_(loop),
        socket_(std::move(sock)),
        local_endpoint_(socket_.local_endpoint().value()),
        peer_endpoint_(socket_.peer_endpoint().value()) {}

  connection(const connection&) = delete;
  connection& operator=(const connection&) = delete;
  connection(connection&&) = delete;
  connection& operator=(connection&&) = delete;

  void bind_on_connection(std::function<void(std::shared_ptr<connection>)> cb) {
    on_connection_ = std::move(cb);
  }

  void bind_on_message(
      std::function<void(std::shared_ptr<connection>, buffer&)> cb) {
    on_message_ = std::move(cb);
  }

  void bind_on_close(std::function<void(std::shared_ptr<connection>)> cb) {
    on_close_ = std::move(cb);
  }

  void start_read() {}

  void stop_read() {}

 private:
  void arm_read() {
    if (!reading_.load(std::memory_order_acquire) || read_request_id_ != 0 ||
        loop_.is_stop_requested()) {
      return;
    }

    try {
      auto self = shared_from_this();
      auto writable = input_buffer_.writable();
      read_request_id_ =
          loop_.submit([self](io_uring_sqe* sqe) { self->prepare_read(sqe); },
                       [self, writable](int res, unsigned flags) {
                         self->handle_read(writable, res, flags);
                       });
    } catch (const std::system_error& error) {
      if (error.code() == std::errc::operation_canceled) {
        reading_.store(false, std::memory_order_release);
        return;
      }
      throw;
    }
  }

  void prepare_read(io_uring_sqe* sqe) {
    unsigned int nr_vecs = 1;
    std::array<iovec, 2> iovecs{};
    iovecs[0] = input_buffer_.get_writable_data();
    if (input_buffer_.make_extra_data()) {
      nr_vecs = 2;
      iovecs[1] = input_buffer_.get_extra_data();
    }
    ::io_uring_prep_readv(sqe, socket_.fd(), iovecs.data(), nr_vecs, 0);
  }

  void handle_read(std::size_t writable, int res, unsigned flags) {
    if (res < 0) {
      handle_error(-res);
      return;
    }

    if (res == 0) {
      handle_close();
      return;
    }

    if (res <= static_cast<int>(writable)) {
      input_buffer_.advance_writable_data(static_cast<std::size_t>(res));
    } else if (res > static_cast<int>(writable)) {
      input_buffer_.advance_writable_data(static_cast<std::size_t>(writable));
      input_buffer_.append_extra_data(res - static_cast<int>(writable));
    }
    input_buffer_.free_extra_data();

    if (on_message_) {
      on_message_(shared_from_this(), input_buffer_);
    }
  }

  void handle_close() {
    loop_.owner_thread_assert();
    reading_.store(false, std::memory_order_release);
    auto guard(shared_from_this());
    if (on_connection_) on_connection_(guard);
    if (on_close_) on_close_(guard);  // This must is last line.
  }

  void handle_error(const int errnum) {
    switch (errnum) {
      case ECANCELED:
        // do nothing
        break;
      case EINTR:
      case EAGAIN:
        arm_read();
        break;

      default:
        reading_.store(false, std::memory_order_release);
        const std::error_code ec(errnum, std::generic_category());
        std::println(std::cerr,
                     "knet error - read connection {} failed: {} or {}",
                     socket_.peer_endpoint().value_or({}), ec.message(),
                     socket_.error().message());
        break;
    }
  }

 private:
  eventloop& loop_;
  socket socket_;
  endpoint local_endpoint_;
  endpoint peer_endpoint_;

  std::atomic_bool reading_{false};
  eventloop::request_id read_request_id_{0};
  buffer input_buffer_{};

  eventloop::request_id write_request_id_{0};
  buffer output_buffer_{};

  std::function<void(std::shared_ptr<connection>)> on_connection_{};
  std::function<void(std::shared_ptr<connection>, buffer&)> on_message_{};
  std::function<void(std::shared_ptr<connection>)> on_close_{};
};

using connection_ptr = std::shared_ptr<connection>;

}  // namespace knet::tcp

#endif  // !KNET_TCP_CONNECTION_H_
