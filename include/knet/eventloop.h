#ifndef KNET_EVENTLOOP_H_
#define KNET_EVENTLOOP_H_

#include <liburing.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <functional>
#include <map>
#include <memory>
#include <mutex>
#include <unordered_map>
#include <vector>

namespace knet {

/**
 * @brief Single-threaded io_uring event loop with cross-thread task queueing.
 *
 * An `eventloop` creates and owns an io_uring instance configured with
 * `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN`, plus internal
 * eventfd and timerfd descriptors for wakeup and timer scheduling. The loop is
 * bound to the thread that constructs it, and only one `eventloop` may be
 * active on a thread at a time.
 *
 * Owner-thread operations (`run()`, `submit()`, `cancel()`, `run_at()`,
 * `run_after()`, `run_every()`, and `cancel_timer()`) must be called from the
 * constructing thread. Cross-thread operations (`dispatch()`, `post()`, and
 * `stop()`) may be called from any thread and take effect on the owner
 * thread's next loop iteration.
 *
 * All callbacks execute on the owner thread. Pending callbacks and io_uring
 * completion callbacks are dispatched from `run()`. If such a callback throws,
 * the loop stops accepting new work and rethrows the first captured exception
 * from `run()`. A loop may be run again after `run()` returns.
 */
class eventloop {
 public:
  using request_id = std::uint64_t;
  using prepare_fn = std::function<void(io_uring_sqe*)>;
  using complete_fn = std::function<void(int res, unsigned flags)>;

  using timer_clock = std::chrono::steady_clock;
  struct timer_entry {
    std::chrono::nanoseconds interval{0};  // 0 for One-Shot
    std::function<void()> callback;
  };
  using timer_id = std::weak_ptr<timer_entry>;
  using timer_key = std::pair<timer_clock::time_point, timer_id>;
  struct timer_key_less {
    bool operator()(const timer_key& lhs, const timer_key& rhs) const noexcept {
      if (lhs.first != rhs.first) return lhs.first < rhs.first;
      return std::owner_less<timer_id>{}(lhs.second, rhs.second);
    }
  };

 public:
  /**
   * @brief Construct an event loop bound to the current thread.
   *
   * Creates the internal wake eventfd and timerfd and initializes an io_uring
   * instance with `uring_qd` entries and the requested setup flags combined
   * with `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN`.
   *
   * @param uring_qd Submission queue depth for the io_uring instance.
   * @param flags Additional `io_uring_queue_init()` setup flags.
   * @throws std::system_error if this thread already has an event loop
   *         (`EALREADY`), if creating the eventfd or timerfd fails, or if
   *         `io_uring_queue_init()` fails.
   * @note The event loop is bound to the constructing thread.
   */
  eventloop(unsigned int uring_qd = 256, unsigned int flags = 0);

  /**
   * @brief Destroy the event loop and release its io_uring, eventfd, and
   *        timerfd resources.
   *
   * Any queued callbacks that have not run are discarded.
   *
   * @pre `run()` is not currently executing.
   * @pre Called on the thread that constructed the loop.
   */
  ~eventloop();

  /**
   * @brief Copy construction is disabled; event loops are not copyable.
   */
  eventloop(const eventloop&) = delete;

  /**
   * @brief Copy assignment is disabled; event loops are not copyable.
   */
  eventloop& operator=(const eventloop&) = delete;

  /**
   * @brief Move construction is disabled; event loops are not movable.
   */
  eventloop(eventloop&&) = delete;

  /**
   * @brief Move assignment is disabled; event loops are not movable.
   */
  eventloop& operator=(eventloop&&) = delete;

  /**
   * @brief Run the event loop on the owner thread until stopped.
   *
   * Submits prepared SQEs, waits for io_uring completions, dispatches
   * completion callbacks, and executes callbacks queued through
   * `post()` or `dispatch()`.
   *
   * `run()` returns after `stop()` is requested. If `stop()` was called before
   * entering `run()`, that pending stop request is consumed and this call
   * returns immediately. Before returning, the loop resets its state so it can
   * be run again. Pending timers are discarded when this function returns,
   * including when it returns because a callback threw an exception. Callbacks
   * queued through `post()` remain queued for the next `run()` call.
   *
   * @throws std::system_error if called from a non-owner thread
   *         (`operation_not_permitted`) or if the loop is already running
   *         (`EALREADY`), or if an internal io_uring operation fails.
   * @note Any exception thrown by a pending, completion, or timer callback is
   *       rethrown from `run()`. Reentrant calls to `run()` from a callback are
   *       rejected with `EALREADY`.
   */
  void run();

  /**
   * @brief Request that `run()` exit and wake the event loop.
   *
   * This method is thread-safe and does not block waiting for `run()` to
   * return. It may be called from a callback or from another thread. The stop
   * request is observed on the owner thread's next loop iteration.
   *
   * @throws std::system_error if writing the internal wake eventfd fails with
   *         an error other than `EINTR` or `EAGAIN`.
   * @note Calling `stop()` when the loop is not running records a request that
   *       the next `run()` consumes by returning immediately. Repeated calls
   *       are safe.
   */
  void stop();

  /**
   * @brief Execute a callback on the loop's owner thread.
   *
   * When called from the owner thread, `cb` is invoked immediately and
   * synchronously, even if `run()` is not active. When called from another
   * thread, `cb` is queued and executed on the owner thread during a future
   * `run()` iteration.
   *
   * @param cb Callback to execute on the owner thread.
   * @note Exceptions thrown by `cb` propagate directly to the caller when
   *       invoked on the owner thread; when queued from another thread, they
   *       are rethrown by `run()`.
   */
  void dispatch(std::function<void()> cb);

  /**
   * @brief Queue a callback to execute on the owner thread.
   *
   * This method is thread-safe and never executes `cb` synchronously. Queued
   * callbacks are invoked in FIFO order on the owner thread during `run()`.
   * Queued callbacks are picked up on the owner thread's next loop iteration
   * and those queued while the loop is stopped are retained for the next
   * `run()` call. The loop is woken when a callback is queued.
   *
   * @param cb Callback to execute on the owner thread.
   * @throws std::system_error if writing the internal wake eventfd fails with
   *         an error other than `EINTR` or `EAGAIN`.
   * @note Callbacks queued while a pending-callback batch is running are
   *       deferred to a subsequent loop iteration.
   */
  void post(std::function<void()> cb);

  /**
   * @brief Submit an io_uring operation from the owner thread.
   *
   * @param prep Callback that prepares the SQE.
   * @param complete Completion callback invoked with the CQE result and flags.
   *        May be empty. For multishot requests (`IORING_CQE_F_MORE`), the
   *        callback is retained and invoked for every completion.
   * @return Unique request ID that can be passed to `cancel()`.
   * @throws std::system_error if called from a non-owner thread, during
   *         pending I/O cleanup, or if flushing the submission queue fails.
   * @throws std::runtime_error if the SQ or request ID space is exhausted.
   */
  request_id submit(prepare_fn prep, complete_fn complete);

  /**
   * @brief Asynchronously request cancellation of an in-flight operation.
   *
   * @param id Request ID returned by `submit()`.
   * @note Canceling an unknown or already completed ID is ignored.
   */
  void cancel(request_id id);

  /**
   * @brief Schedule a one-shot callback at an absolute monotonic time point.
   *
   * Must be called from the owner thread. A deadline in the past fires as soon
   * as the loop processes timers.
   *
   * @param deadline Absolute `timer_clock` deadline.
   * @param cb Callback invoked on the owner thread.
   * @return Handle that expires when the timer fires or is canceled.
   * @throws std::invalid_argument if `deadline` exceeds the timerfd range.
   * @throws std::system_error if called from a non-owner thread, during
   *         pending I/O cleanup, or if timerfd synchronization fails.
   * @throws std::runtime_error if the timer cannot be inserted.
   */
  timer_id run_at(timer_clock::time_point deadline, std::function<void()> cb);

  /**
   * @brief Schedule a one-shot callback after a relative delay.
   *
   * Must be called from the owner thread.
   *
   * @param delay Non-negative delay.
   * @param cb Callback invoked on the owner thread.
   * @return Handle that expires when the timer fires or is canceled.
   * @throws std::invalid_argument if `delay` is negative or overflows the
   *         monotonic clock.
   * @throws std::system_error if called from a non-owner thread, during
   *         pending I/O cleanup, or if timerfd synchronization fails.
   * @throws std::runtime_error if the timer cannot be inserted.
   */
  timer_id run_after(std::chrono::nanoseconds delay, std::function<void()> cb);

  /**
   * @brief Schedule a recurring callback at a fixed interval.
   *
   * Must be called from the owner thread. The first callback fires after
   * `interval`. Missed periods are skipped rather than burst-dispatched.
   *
   * @param interval Strictly positive repeating interval.
   * @param cb Callback invoked on the owner thread until canceled or the loop
   *        exits.
   * @return Handle that expires when the timer is canceled or discarded.
   * @throws std::invalid_argument if `interval` is not positive or overflows
   *         the monotonic clock.
   * @throws std::system_error if called from a non-owner thread, during
   *         pending I/O cleanup, or if timerfd synchronization fails.
   * @throws std::runtime_error if the timer cannot be inserted.
   */
  timer_id run_every(std::chrono::nanoseconds interval,
                     std::function<void()> cb);

  /**
   * @brief Cancel a scheduled timer.
   *
   * Must be called from the owner thread. Canceling an unknown or already
   * expired timer is ignored.
   *
   * @param id Timer handle returned by `run_at()`, `run_after()`, or
   *        `run_every()`.
   */
  void cancel_timer(timer_id id);

  /**
   * @brief Check whether the event loop is currently running.
   *
   * This method is thread-safe. The returned value is a point-in-time
   * snapshot and may become stale if `run()` starts or stops concurrently.
   *
   * @return `true` while `run()` is active, `false` otherwise.
   */
  bool is_running() const noexcept {
    return running_.load(std::memory_order_acquire);
  }

  /**
   * @brief Check whether a stop has been requested.
   *
   * This method is thread-safe. A request made while the loop is stopped
   * remains pending until the next `run()` consumes it.
   *
   * @return `true` if `stop()` has requested shutdown and `run()` has not yet
   *         cleared the request, `false` otherwise.
   * @note The returned value is a point-in-time snapshot.
   */
  bool is_stop_requested() const noexcept {
    return stop_requested_.load(std::memory_order_acquire);
  }

  /**
   * @brief Check whether the current thread owns this event loop.
   *
   * May be called from any thread.
   *
   * @return `true` if the caller is the thread that constructed the loop,
   *         `false` otherwise.
   */
  bool owner_thread_check();

  /**
   * @brief Require the caller to be the event loop's owner thread.
   *
   * @param operation Optional operation name included in the exception
   *        message. May be `nullptr` or empty.
   * @throws std::system_error with `std::errc::operation_not_permitted` if
   *         called from a thread other than the loop's owner thread.
   */
  void owner_thread_require(const char* operation = nullptr);

  /**
   * @brief Assert that the current thread owns this event loop.
   *
   * @warning Aborts via `assert()` in builds with assertions enabled when
   *          called from a non-owner thread. The check is compiled out when
   *          `NDEBUG` is defined.
   */
  void owner_thread_assert();

 private:
  static eventloop*& this_thread_loop();
  bool check_this_thread_loop_is_me();
  bool check_this_thread_loop_is_null();
  void require_this_thread_loop_is_null(const char* operation = nullptr);

  void call_pendings();

  void wakeup();
  void arm_wakeup();

  void arm_timer();
  void sync_timerfd();
  void process_expired_timer(timer_clock::time_point now);
  timer_id schedule_timer(timer_clock::time_point deadline,
                          std::chrono::nanoseconds interval,
                          std::function<void()> cb);

  io_uring_sqe* get_uring_sqe();
  std::exception_ptr conduct_uring_cqe(std::exception_ptr exception);
  std::exception_ptr clean_uring_pending_io(std::exception_ptr exception);
  bool has_uring_pending_io() const;
  request_id next_request_id();

 private:
  unsigned int qd_;
  unsigned int flags_;
  io_uring ring_{};

  std::atomic_bool running_{false};
  std::atomic_bool stop_requested_{false};

  bool calling_pendings{false};
  std::mutex pendings_mutex_{};
  std::vector<std::function<void()>> pendings_{};

  // IDs [0, 999] are reserved for internal operations.
  request_id next_request_id_{1000};
  static constexpr request_id kInvalidRequestId{999};
  std::unordered_map<request_id, complete_fn> completions_{};

  // cancel and clean
  static constexpr request_id kCancelRequestId{0};
  std::uint32_t pending_internal_cancels_{0};
  bool cleaning_up_{false};

  // wakeup
  static constexpr request_id kWakeupRequestId{1};
  int wake_fd_{-1};
  std::uint64_t wakefd_value_{0};

  // timer
  static constexpr request_id kTimerRequestId{2};
  int timer_fd_{-1};
  std::uint64_t timerfd_value_{0};
  std::map<timer_key, std::shared_ptr<timer_entry>, timer_key_less> timers_;
};

}  // namespace knet

#endif  // !KNET_EVENTLOOP_H_
