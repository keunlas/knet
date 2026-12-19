#ifndef KNET_EVENTLOOP_H_
#define KNET_EVENTLOOP_H_

#include <liburing.h>
#include <sys/eventfd.h>

#include <atomic>
#include <cassert>
#include <cstdint>
#include <exception>
#include <functional>
#include <mutex>
#include <system_error>
#include <unordered_map>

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
    assert(stop_.load(std::memory_order_release));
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

    if (stop_.exchange(false, std::memory_order_acq_rel) == false) {
      throw std::system_error(EALREADY, std::generic_category());
    }

    init_wakeup();

    const unsigned int wait_nr{1};
    struct io_uring_cqe* dummy_sqe{nullptr};
    struct __kernel_timespec timeout{.tv_sec = 8, .tv_nsec = 0};
    while (!stop_.load(std::memory_order_acquire)) {
      // to submit and wait
      int ret = io_uring_submit_and_wait_timeout(&ring_, &dummy_sqe, wait_nr,
                                                 &timeout, nullptr);
      if (ret < 0) {
        if (ret == -ETIME || ret == -EINTR || ret == -EAGAIN) continue;
        throw std::system_error(-ret, std::generic_category());
      } else {
        // `ret` is the number of submmited submission queue entires
      }

      // to conduct a batch of completion queue entires
      unsigned count = 0;
      struct io_uring_cqe* cqe;
      struct io_uring_cqe_iter it = io_uring_cqe_iter_init(&ring_);
      while (io_uring_cqe_iter_next(&it, &cqe)) {
        dispatch(cqe);
        count += 1;
      }
      if (count > 0) io_uring_cq_advance(&ring_, count);

      // to conduct pendings
      calling_pendings_.store(true, std::memory_order_acquire);
      {
        std::vector<std::function<void()>> tmp_pendings;
        {
          std::lock_guard<std::mutex> guard(pendings_mutex_);
          tmp_pendings.swap(pendings_);
        }
        for (auto&& pending : tmp_pendings) {
          pending();
        }
      }
      calling_pendings_.store(false, std::memory_order_release);
    }

    // Cancel and drain all in-flight requests before leaving the ring.
    int ret = submit_sqes();
    if (ret < 0) {
      throw std::system_error(-ret, std::system_category(), "io_uring_submit");
    }

    if (has_pending_ctxs()) {
      cancel_all_prep();
      while (has_pending_ctxs()) {
        struct io_uring_cqe* cqe{nullptr};
        ret = io_uring_wait_cqe(&ring_, &cqe);
        if (ret < 0) {
          if (ret == -EINTR) continue;
          throw std::system_error(-ret, std::system_category(),
                                  "io_uring_wait_cqe");
        }

        unsigned count = 0;
        struct io_uring_cqe_iter it = io_uring_cqe_iter_init(&ring_);
        while (io_uring_cqe_iter_next(&it, &cqe)) {
          dispatch(cqe);
          count += 1;
        }
        if (count > 0) io_uring_cq_advance(&ring_, count);
      }
    }
  }

  void stop() {
    stop_.exchange(true, std::memory_order_acq_rel);
    queue_in_loop([this]() { wakeup(); });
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
    if (!thread_check() || calling_pendings_) {
      wakeup();
    }
  }

  struct io_uring_sqe* get_sqe() {
    require_owner_thread("eventloop::get_sqe called from non-owner thread");
    if (stop_.load(std::memory_order_acquire)) return nullptr;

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

  uint64_t attach(struct io_uring_sqe* sqe,
                  std::function<void(int res, unsigned flags)> done) {
    uint64_t ctx_idx = snowflake();
    knet::operate_context ctx(std::move(done));
    {
      std::lock_guard guard(ctx_mtx_);
      ctxs_.emplace(ctx_idx, std::move(ctx));
    }
    io_uring_sqe_set_data64(sqe, ctx_idx);
    return ctx_idx;
  }

  bool thread_check() { return check_this_thread_loop(); }

  void thread_assert() { assert(check_this_thread_loop()); }

 private:
  void init_wakeup() {
    struct io_uring_sqe* sqe = get_sqe();
    if (!sqe) return;
    io_uring_prep_read(sqe, wakefd_, &wakebuf_, sizeof(wakebuf_), MSG_WAITALL);
    attach(sqe, [this](int res, unsigned flags) {
      if (res == -1) {
        ::perror("wakeup");
      } else if (res < 0) {
        errno = -res;
        ::perror("wakeup res");
      } else {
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

  void dispatch(struct io_uring_cqe* cqe) {
    uint64_t ctx_idx = io_uring_cqe_get_data64(cqe);
    knet::operate_context ctx{};
    {
      std::lock_guard guard(ctx_mtx_);
      auto it = ctxs_.find(ctx_idx);
      if (it != ctxs_.end()) {
        ctx = std::move(it->second);
        ctxs_.erase(ctx_idx);
      }
    }
    if (ctx.done) ctx.done(cqe->res, cqe->flags);
  }

  int submit_sqes() {
    int ret;
    do {
      ret = io_uring_submit(&ring_);
    } while (ret == -EINTR);
    return ret;
  }

  bool has_pending_ctxs() {
    std::lock_guard guard(ctx_mtx_);
    return !ctxs_.empty();
  }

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

  static uint64_t snowflake() {
    // I think a uint64 number is never exhausted here.
    static thread_local std::atomic_uint64_t n{0};
    return n.fetch_add(1);
  }

 private:
  unsigned int qd_;
  unsigned int flags_;
  struct io_uring ring_{};
  std::atomic_bool stop_{true};
  std::mutex ctx_mtx_{};
  std::unordered_map<uint64_t, knet::operate_context> ctxs_{};
  int wakefd_{-1};
  eventfd_t wakebuf_{};
  std::mutex pendings_mutex_{};
  std::atomic_bool calling_pendings_{false};
  std::vector<std::function<void()>> pendings_{};
};

}  // namespace knet

#endif  // !KNET_EVENTLOOP_H_
