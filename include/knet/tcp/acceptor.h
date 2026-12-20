#ifndef KNET_ACCEPTOR_H_
#define KNET_ACCEPTOR_H_

#include <netinet/in.h>
#include <sys/socket.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <expected>
#include <functional>
#include <memory>
#include <new>
#include <stdexcept>
#include <system_error>
#include <utility>

#include "knet/endpoint.h"
#include "knet/eventloop.h"
#include "knet/socket.h"

namespace knet::tcp {

class acceptor : public std::enable_shared_from_this<acceptor> {
 public:
  using error_callback = std::function<void(std::error_code)>;

  acceptor(knet::eventloop& loop, const knet::endpoint& endpoint,
           int sock_type = 0, error_callback on_error = {})
      : loop_(loop),
        endpoint_(endpoint),
        socket_(endpoint_.family(),
                SOCK_STREAM | SOCK_NONBLOCK | SOCK_CLOEXEC | sock_type,
                IPPROTO_TCP),
        error_callback_(std::move(on_error)) {}

  ~acceptor() {
    if (!accept_armed_ || accept_ctx_idx_ == kInvalidContext) {
      return;
    }
    try {
      loop_.cancel_operation(accept_ctx_idx_);
    } catch (...) {
    }
  }

  acceptor(const acceptor&) = delete;
  acceptor& operator=(const acceptor&) = delete;
  acceptor(acceptor&&) = delete;
  acceptor& operator=(acceptor&&) = delete;

  std::error_code listen() {
    std::error_code ec{};
    ec = socket_.bind(endpoint_);
    if (ec) return ec;
    ec = socket_.listen();
    if (ec) return ec;
    return {};
  }

  std::expected<bool, std::error_code> listening() {
    return socket_.acceptconn();
  }

  std::expected<int, std::error_code> accept(
      int accept_flags = 0, knet::endpoint* peer_endpoint = nullptr) {
    return socket_.accept(accept_flags, peer_endpoint);
  }

  const knet::socket& socket() const noexcept { return socket_; }

  std::error_code start_accept() {
    if (!loop_.thread_check() || !loop_.is_running() ||
        loop_.is_stop_requested()) {
      return std::make_error_code(std::errc::operation_not_permitted);
    }
    if (accept_armed_) {
      return std::make_error_code(std::errc::operation_in_progress);
    }
    if (weak_from_this().expired()) {
      return std::make_error_code(std::errc::operation_not_permitted);
    }

    auto is_listening = socket_.acceptconn();
    if (!is_listening) {
      return is_listening.error();
    }
    if (!*is_listening) {
      if (const std::error_code error = listen(); error) {
        return error;
      }
    }

    accepting_ = true;
    const std::error_code error = arm_accept();
    if (error) {
      accepting_ = false;
      return error;
    }
    return {};
  }

  std::error_code stop_accept() {
    if (!loop_.thread_check()) {
      return std::make_error_code(std::errc::operation_not_permitted);
    }

    accepting_ = false;
    if (!accept_armed_ || accept_ctx_idx_ == kInvalidContext) {
      return {};
    }

    try {
      loop_.cancel_operation(accept_ctx_idx_);
    } catch (const std::system_error& error) {
      return error.code();
    } catch (const std::bad_alloc&) {
      return std::make_error_code(std::errc::not_enough_memory);
    }
    return {};
  }

 private:
  static constexpr std::uint64_t kInvalidContext = ~std::uint64_t{0};

  std::error_code arm_accept() {
    auto weak_self = weak_from_this();
    try {
      struct io_uring_sqe* sqe = loop_.get_sqe();
      if (!sqe) {
        return std::make_error_code(std::errc::operation_not_permitted);
      }

      io_uring_prep_multishot_accept(sqe, socket_.fd(), nullptr, nullptr,
                                     SOCK_CLOEXEC | SOCK_NONBLOCK);
      accept_ctx_idx_ = loop_.attach(
          sqe, [weak_self = std::move(weak_self)](int res, unsigned int flags) {
            if (auto self = weak_self.lock()) {
              self->handle_accept(res, flags);
            } else if (res >= 0) {
              ::close(res);
            }
          });
      accept_armed_ = true;
      return {};
    } catch (const std::system_error& error) {
      return error.code();
    } catch (const std::bad_alloc&) {
      return std::make_error_code(std::errc::not_enough_memory);
    } catch (const std::runtime_error&) {
      return std::make_error_code(std::errc::resource_unavailable_try_again);
    }
  }

  void rearm_accept() {
    const std::error_code error = arm_accept();
    if (!error) {
      return;
    }
    accepting_ = false;
    if (error != std::errc::operation_not_permitted && error_callback_) {
      error_callback_(error);
    }
  }

  void handle_accept(int res, unsigned int flags) {
    const bool more = (flags & IORING_CQE_F_MORE) != 0;
    if (!more) {
      accept_armed_ = false;
      accept_ctx_idx_ = kInvalidContext;
    }

    if (res < 0) {
      if (!accepting_) {
        return;
      }

      const int error_number = -res;
      if (error_number == ECANCELED) {
        if (more || loop_.is_stop_requested()) {
          accepting_ = false;
          return;
        }
        rearm_accept();
        return;
      }

      if (error_number == EINTR || error_number == EAGAIN ||
          error_number == ECONNABORTED) {
        if (!more) {
          if (loop_.is_stop_requested()) {
            accepting_ = false;
          } else {
            rearm_accept();
          }
        }
        return;
      }

      accepting_ = false;
      if (error_callback_) {
        error_callback_(std::error_code(error_number, std::generic_category()));
      }
      return;
    }

    if (accepting_ && !more) {
      if (loop_.is_stop_requested()) {
        accepting_ = false;
      } else {
        rearm_accept();
      }
    }

    handle_connection(res);
  }

  static void handle_connection(int conn_fd) {
    // [TODO] res is connfd
    knet::socket s(conn_fd);
    (void)s.send("hello", 5, MSG_NOSIGNAL | MSG_DONTWAIT);
    (void)s.shutdown_write();
    char buf[6]{};
    (void)s.recv(buf, 5, MSG_DONTWAIT);
    std::fprintf(stdout, "%s\n", buf);
    (void)s.shutdown_read();
  }

  knet::eventloop& loop_;
  knet::endpoint endpoint_;
  knet::socket socket_;
  error_callback error_callback_;
  std::uint64_t accept_ctx_idx_{kInvalidContext};
  bool accepting_{false};
  bool accept_armed_{false};
};

}  // namespace knet::tcp

#endif  // !KNET_ACCEPTOR_H_
