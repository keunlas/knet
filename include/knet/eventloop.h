#ifndef KNET_EVENTLOOP_H_
#define KNET_EVENTLOOP_H_

#include <liburing.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <cmath>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <unordered_map>
#include <utility>
#include <vector>

namespace knet {

struct operate_context {
  std::function<void(int res, unsigned flags)> done;

  operate_context(std::function<void(int res, unsigned flags)> cb)
      : done(std::move(cb)) {}

  operate_context() {}
};

class eventloop {
 public:
  eventloop(unsigned int uring_qd = 256, unsigned int flags = 0)
      : qd_(uring_qd), flags_(flags) {
    // check is double construct
    if (this_thread_loop() != nullptr) {
      throw std::system_error(EALREADY, std::system_category(),
                              "eventloop already exists in this thread");
    }

    wakefd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
    if (wakefd_ < 0) {
      throw std::system_error(errno, std::system_category(), "eventfd");
    }

    int ret = io_uring_queue_init(
        qd_, &ring_,
        IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN | flags_);
    if (ret < 0) {
      ::close(wakefd_);
      throw std::system_error(-ret, std::system_category(),
                              "io_uring_queue_init");
    }

    // check is construct reentrantly
    if (this_thread_loop() != nullptr) {
      throw std::system_error(
          EALREADY, std::system_category(),
          "eventLoop created reentrantly during constructor");
    }
    // bind this loop to thread loop
    this_thread_loop() = this;
  }

  ~eventloop() {
    assert(!running_.load(std::memory_order_acquire));
    const bool on_owner_thread = thread_check();
    assert(on_owner_thread);
    if (!on_owner_thread) std::terminate();

    io_uring_queue_exit(&ring_);
    ::close(wakefd_);
    this_thread_loop() = nullptr;
  }

  eventloop(const eventloop&) = delete;

  eventloop& operator=(const eventloop&) = delete;

  eventloop(eventloop&&) = delete;

  eventloop& operator=(eventloop&&) = delete;

  void run() {
    require_owner_thread("eventloop::run called from non-owner thread");

    if (running_.exchange(true, std::memory_order_acq_rel)) {
      throw std::system_error(EALREADY, std::generic_category());
    }

    if (stop_requested_.exchange(false, std::memory_order_acq_rel)) {
      running_.store(false, std::memory_order_release);
      return;
    }

    std::exception_ptr error;
    try {
      init_wakeup();

      const unsigned int wait_nr{1};
      struct io_uring_cqe* dummy_cqe{nullptr};
      struct __kernel_timespec timeout{.tv_sec = 8, .tv_nsec = 0};
      while (!stop_requested_.load(std::memory_order_acquire)) {
        // to submit and wait
        int ret = io_uring_submit_and_wait_timeout(&ring_, &dummy_cqe, wait_nr,
                                                   &timeout, nullptr);
        if (ret < 0) {
          if (ret != -ETIME && ret != -EINTR && ret != -EAGAIN) {
            throw std::system_error(-ret, std::generic_category());
          }
        } else {
          // `ret` is the number of submmited submission queue entires
          error = dispatch_cqes(std::move(error));
          if (error) {
            stop_requested_.store(true, std::memory_order_release);
            break;
          }
        }

        // to conduct pendings
        calling_pendings_ = true;
        try {
          std::vector<std::function<void()>> tmp_pendings;
          {
            std::lock_guard<std::mutex> guard(pendings_mutex_);
            tmp_pendings.swap(pendings_);
          }
          for (auto&& pending : tmp_pendings) {
            pending();
          }
        } catch (...) {
          if (!error) error = std::current_exception();
          stop_requested_.store(true, std::memory_order_release);
        }
        calling_pendings_ = false;
      }
    } catch (...) {
      if (!error) error = std::current_exception();
    }

    stop_requested_.store(true, std::memory_order_release);

    try {
      cleanup(error);
    } catch (...) {
      if (!error) error = std::current_exception();
    }

    stop_requested_.store(false, std::memory_order_release);
    running_.store(false, std::memory_order_release);

    if (error) std::rethrow_exception(error);
  }

  void stop() {
    stop_requested_.store(true, std::memory_order_release);
    wakeup();
  }

  void run_in_loop(std::function<void()> cb) {
    if (thread_check()) {
      cb();
    } else {
      queue_in_loop(std::move(cb));
    }
  }

  void queue_in_loop(std::function<void()> cb) {
    {
      std::lock_guard<std::mutex> guard(pendings_mutex_);
      pendings_.push_back(std::move(cb));
    }
    if (!thread_check() || calling_pendings_ ||
        !running_.load(std::memory_order_acquire)) {
      wakeup();
    }
  }

  std::expected<uint64_t, std::error_code> run_after(double delay_sec,
                                                     std::function<void()> cb) {
    return schedule_timeout(delay_sec, 1, std::move(cb));
  }

  std::expected<uint64_t, std::error_code> run_every(double intvl_sec,
                                                     std::function<void()> cb) {
    return schedule_timeout(intvl_sec, 0, std::move(cb));
  }

  void cancel_operation(uint64_t ctx_idx) {
    queue_in_loop([this, ctx_idx]() {
      struct io_uring_sqe* sqe = get_sqe();
      if (!sqe) return;
      io_uring_prep_cancel64(sqe, ctx_idx, IORING_ASYNC_CANCEL_USERDATA);
      attach(sqe, std::function<void(int, unsigned)>{});
    });
  }

  struct io_uring_sqe* get_sqe() {
    require_owner_thread("eventloop::get_sqe called from non-owner thread");
    if (!running_.load(std::memory_order_acquire) ||
        stop_requested_.load(std::memory_order_acquire)) {
      return nullptr;
    }

    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (sqe) return sqe;

    int ret = io_uring_submit(&ring_);
    if (ret < 0) {
      throw std::system_error(-ret, std::system_category(), "io_uring_submit");
    }

    sqe = io_uring_get_sqe(&ring_);
    if (!sqe) throw std::runtime_error("io_uring SQ is full");
    return sqe;
  }

  uint64_t attach(struct io_uring_sqe* sqe,
                  std::function<void(int res, unsigned flags)> done) {
    require_owner_thread("eventloop::attach called from non-owner thread");

    uint64_t ctx_idx = next_ctx_idx_++;
    knet::operate_context ctx(std::move(done));
    const bool inserted = ctxs_.emplace(ctx_idx, std::move(ctx)).second;
    if (!inserted) {
      throw std::runtime_error("eventloop context id exhausted");
    }
    io_uring_sqe_set_data64(sqe, ctx_idx);
    return ctx_idx;
  }

  bool thread_check() { return check_this_thread_loop(); }

  void thread_assert() { assert(check_this_thread_loop()); }

 private:
  // With IORING_TIMEOUT_MULTISHOT:
  //   repeats == 0 -> repeat indefinitely until canceled
  //   repeats > 0  -> finish after exactly `repeats` completions
  std::expected<uint64_t, std::error_code> schedule_timeout(
      double seconds, unsigned int repeats, std::function<void()> cb) {
    const bool periodic = repeats == 0;
    const auto not_permitted =
        std::make_error_code(std::errc::operation_not_permitted);
    if (!thread_check()) return std::unexpected(not_permitted);

    if (!std::isfinite(seconds) || seconds < 0.0 ||
        (periodic && seconds == 0.0)) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    const long double timeout_ns_fp =
        static_cast<long double>(seconds) * 1'000'000'000.0L;
    if (timeout_ns_fp >
        static_cast<long double>(std::numeric_limits<int64_t>::max())) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    const uint64_t timeout_ns = static_cast<uint64_t>(timeout_ns_fp);
    if (periodic && timeout_ns == 0) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    }

    struct io_uring_sqe* sqe = get_sqe();
    if (!sqe) return std::unexpected(not_permitted);

    io_uring_prep_timeout(
        sqe, nullptr, repeats,
        IORING_TIMEOUT_MULTISHOT | IORING_TIMEOUT_IMMEDIATE_ARG);
    // IORING_TIMEOUT_IMMEDIATE_ARG interprets sqe->addr as nanoseconds.
    sqe->addr = timeout_ns;

    auto ctx_idx =
        attach(sqe, [cb = std::move(cb)](int res, unsigned int /* flags */) {
          if (res >= 0 || res == -ETIME) {
            if (cb) cb();
            return;
          }
          if (res == -ECANCELED) return;
          throw std::system_error(-res, std::generic_category(),
                                  "io_uring timeout");
        });

    return ctx_idx;
  }

  void wakeup() {
    const eventfd_t one = 1;
    int ret;
    do {
      ret = ::eventfd_write(wakefd_, one);
    } while (ret < 0 && errno == EINTR);

    if (ret < 0 && errno != EAGAIN) {
      throw std::system_error(errno, std::system_category(), "eventfd_write");
    }
  }

  void init_wakeup() {
    struct io_uring_sqe* sqe = get_sqe();
    if (!sqe) return;
    io_uring_prep_read(sqe, wakefd_, &wakebuf_, sizeof(wakebuf_), 0);
    attach(sqe, [this](int res, unsigned /* flags */) {
      // CQE errors are encoded as -errno, not via the errno variable.
      if (res == -ECANCELED) {
        if (!stop_requested_.load(std::memory_order_acquire)) {
          init_wakeup();
        }
        return;
      }

      if (res < 0 && res != -EINTR && res != -EAGAIN) {
        throw std::system_error(-res, std::generic_category(),
                                "io_uring wakeup read");
      }

      if (!stop_requested_.load(std::memory_order_acquire)) {
        init_wakeup();
      }
    });
  }

  void cancel_all_prep() {
    struct io_uring_sqe* sqe = io_uring_get_sqe(&ring_);
    if (!sqe) {
      int ret = submit_sqes();
      if (ret < 0) {
        throw std::system_error(-ret, std::system_category(),
                                "io_uring_submit");
      }
      sqe = io_uring_get_sqe(&ring_);
      if (!sqe) throw std::runtime_error("io_uring SQ is full");
    }

    io_uring_prep_cancel64(sqe, 0,
                           IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL);
    attach(sqe, std::function<void(int, unsigned)>{});

    int ret = submit_sqes();
    if (ret < 0) {
      throw std::system_error(-ret, std::system_category(), "io_uring_submit");
    }
  }

  void cleanup(std::exception_ptr& error) {
    // Cancel and drain all in-flight requests before leaving the ring.
    int ret = submit_sqes();
    if (ret < 0) {
      throw std::system_error(-ret, std::system_category(), "io_uring_submit");
    }

    if (!has_pending_ctxs()) return;

    cancel_all_prep();

    while (has_pending_ctxs()) {
      struct io_uring_cqe* cqe{nullptr};
      ret = io_uring_wait_cqe(&ring_, &cqe);
      if (ret < 0) {
        if (ret == -EINTR) continue;
        throw std::system_error(-ret, std::system_category(),
                                "io_uring_wait_cqe");
      }

      error = dispatch_cqes(std::move(error));
    }
  }

  std::exception_ptr dispatch_cqes(std::exception_ptr error) {
    struct io_uring_cqe_iter it = io_uring_cqe_iter_init(&ring_);
    const unsigned int start_head = it.head;
    struct io_uring_cqe* cqe;
    while (io_uring_cqe_iter_next(&it, &cqe)) {
      if (cqe->flags & IORING_CQE_F_SKIP) continue;

      try {
        if (auto dispatch_error = dispatch(cqe)) {
          if (!error) error = std::move(dispatch_error);
        }
      } catch (...) {
        if (!error) error = std::current_exception();
      }
    }

    // Big CQEs (IORING_CQE_F_32) occupy two physical CQ slots.
    const unsigned int slots = it.head - start_head;
    if (slots > 0) io_uring_cq_advance(&ring_, slots);
    return error;
  }

  std::exception_ptr dispatch(struct io_uring_cqe* cqe) {
    uint64_t ctx_idx = io_uring_cqe_get_data64(cqe);
    auto it = ctxs_.find(ctx_idx);
    if (it == ctxs_.end()) return {};

    auto node = ctxs_.extract(it);
    auto& ctx = node.mapped();
    std::exception_ptr error;

    if (ctx.done) {
      try {
        ctx.done(cqe->res, cqe->flags);
      } catch (...) {
        error = std::current_exception();
      }
    }

    // Multishot requests reuse the same user_data for subsequent completions.
    if (cqe->flags & IORING_CQE_F_MORE) {
      const bool inserted = ctxs_.insert(std::move(node)).inserted;
      if (!inserted && !error) {
        error = std::make_exception_ptr(
            std::runtime_error("eventloop context id exhausted"));
      }
    }
    return error;
  }

  int submit_sqes() {
    int ret;
    do {
      ret = io_uring_submit(&ring_);
    } while (ret == -EINTR);
    return ret;
  }

  bool has_pending_ctxs() { return !ctxs_.empty(); }

  static eventloop*& this_thread_loop() {
    static thread_local eventloop* t_loop{nullptr};
    return t_loop;
  }

  bool check_this_thread_loop() {
    bool is_in_loop_thread{this_thread_loop() == this};
    return is_in_loop_thread;
  }

  void require_owner_thread(const char* operation) {
    if (!thread_check()) {
      throw std::system_error(
          std::make_error_code(std::errc::operation_not_permitted), operation);
    }
  }

 private:
  unsigned int qd_;
  unsigned int flags_;
  struct io_uring ring_{};
  std::atomic_bool running_{false};
  std::atomic_bool stop_requested_{false};

  // Contexts are created and consumed only on the owner thread.
  uint64_t next_ctx_idx_{0};
  std::unordered_map<uint64_t, knet::operate_context> ctxs_{};

  int wakefd_{-1};
  eventfd_t wakebuf_{};

  std::mutex pendings_mutex_{};
  // Accessed only on the owner thread.
  bool calling_pendings_{false};
  std::vector<std::function<void()>> pendings_{};
};

}  // namespace knet

#endif  // !KNET_EVENTLOOP_H_
