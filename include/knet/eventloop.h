#ifndef KNET_EVENTLOOP_H_
#define KNET_EVENTLOOP_H_

#include <liburing.h>
#include <sys/eventfd.h>

#include <atomic>
#include <chrono>
#include <cstdint>
#include <exception>
#include <expected>
#include <functional>
#include <mutex>
#include <system_error>
#include <unordered_map>
#include <vector>

namespace knet {

/**
 * @brief Stores the completion callback for an in-flight io_uring operation.
 */
struct operate_context {
  /// Callback invoked with the CQE result and flags on the owner thread.
  std::function<void(int res, unsigned flags)> done;

  /**
   * @brief Construct a context with the given completion callback.
   *
   * @param cb Callback to invoke when the associated request completes.
   */
  operate_context(std::function<void(int res, unsigned flags)> cb);

  /**
   * @brief Construct an empty context with no completion callback.
   */
  operate_context();
};

/**
 * @brief Single-threaded io_uring event loop with cross-thread task queueing.
 *
 * An `eventloop` creates and owns an io_uring instance configured with
 * `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN`, plus an internal
 * eventfd used to wake the owner thread. The loop is bound to the thread that
 * constructs it, and only one `eventloop` may be active on a thread at a time.
 *
 * Owner-thread operations (`run()`, `run_after()`, `run_at()`, `run_every()`,
 * `get_sqe()`, and `attach()`) must be called from the constructing thread.
 * Cross-thread operations (`run_in_loop()`, `queue_in_loop()`, `stop()`, and
 * `cancel_operation()`) may be called from any thread.
 *
 * All callbacks execute on the owner thread. Pending, timer, and attached
 * completion callbacks are dispatched from `run()`. If such a callback throws,
 * the loop stops accepting new work, cancels and drains in-flight requests,
 * and rethrows the first captured exception from `run()`. A loop may be run
 * again after `run()` returns.
 */
class eventloop {
 public:
  /**
   * @brief Construct an event loop bound to the current thread.
   *
   * Opens the internal wake eventfd and initializes an io_uring instance with
   * `uring_qd` entries and the requested setup flags combined with
   * `IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN`.
   *
   * @param uring_qd Submission queue depth for the io_uring instance.
   * @param flags Additional `io_uring_queue_init()` setup flags.
   * @throws std::system_error if this thread already has an event loop
   *         (`EALREADY`), if creating the eventfd fails, or if
   *         `io_uring_queue_init()` fails.
   * @note The event loop is bound to the constructing thread.
   */
  eventloop(unsigned int uring_qd = 256, unsigned int flags = 0);

  /**
   * @brief Destroy the event loop and release its io_uring and eventfd
   *        resources.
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
   * Submits queued SQEs, waits for completions, dispatches completion
   * callbacks, and executes callbacks queued through `queue_in_loop()` or
   * `run_in_loop()`. Waiting uses an internal 8-second timeout as a liveness
   * bound; it does not delay shorter operations or timers.
   *
   * `run()` returns after `stop()` is requested. If `stop()` was called before
   * entering `run()`, that pending stop request is consumed and this call
   * returns immediately. Before returning, the loop cancels and drains all
   * in-flight requests and resets its state so it can be run again.
   *
   * @throws std::system_error if called from a non-owner thread
   *         (`operation_not_permitted`), if the loop is already running
   *         (`EALREADY`), or if an internal io_uring operation fails.
   * @note Any exception thrown by a pending, attached-completion, or timer
   *       callback is rethrown from `run()` after cleanup. Reentrant calls to
   *       `run()` from a callback are rejected with `EALREADY`.
   */
  void run();

  /**
   * @brief Request that `run()` exit and wake the event loop.
   *
   * This method is thread-safe and does not block waiting for `run()` to
   * return. It may be called from a callback or from another thread while the
   * owner thread is blocked waiting for completions.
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
   *       are rethrown by `run()` after cleanup.
   */
  void run_in_loop(std::function<void()> cb);

  /**
   * @brief Queue a callback to execute on the owner thread.
   *
   * This method is thread-safe and never executes `cb` synchronously. Queued
   * callbacks are invoked in FIFO order on the owner thread during `run()`.
   * The loop is woken when necessary, and callbacks queued while the loop is
   * stopped are retained for the next `run()` call.
   *
   * @param cb Callback to execute on the owner thread.
   * @throws std::system_error if waking the internal eventfd fails with an
   *         error other than `EINTR` or `EAGAIN`.
   * @note Callbacks queued while a pending-callback batch is running are
   *       deferred to a subsequent loop iteration.
   */
  void queue_in_loop(std::function<void()> cb);

  /**
   * @brief Schedule a one-shot callback after a relative delay.
   *
   * Must be called from the owner thread while `run()` is active. The timeout
   * request is prepared immediately and submitted to the kernel at the next
   * submission point of the loop. The relative countdown starts when the
   * request is submitted, not when `run_after()` returns; a blocking callback
   * delays the next submission and therefore the countdown.
   *
   * @param delay_sec Delay in seconds. Must be finite and non-negative; zero
   *        is valid. Values whose nanosecond representation exceeds
   *        `int64_t` range are rejected.
   * @param cb Callback invoked once on the owner thread after expiry. An empty
   *        callback is allowed.
   * @return Timer context ID on success, or `std::errc::invalid_argument` for
   *         an invalid delay or `std::errc::operation_not_permitted` if called
   *         from a non-owner thread or while the loop is not running.
   * @throws std::system_error if preparing or submitting an io_uring request
   *         fails.
   * @throws std::runtime_error if the SQE ring or context ID space is
   *         exhausted.
   * @note If cancellation succeeds before the timer completion is posted,
   *       `cb` is not invoked. If the loop stops before the timer fires,
   *       cleanup cancels the pending request. Exceptions thrown by `cb` are
   *       rethrown by `run()` after cleanup.
   */
  std::expected<uint64_t, std::error_code> run_after(double delay_sec,
                                                     std::function<void()> cb);

  /**
   * @brief Schedule a one-shot callback at an absolute monotonic time point.
   *
   * Must be called from the owner thread while `run()` is active. The deadline
   * is submitted with `IORING_TIMEOUT_ABS` on `CLOCK_MONOTONIC`, the monotonic
   * uptime clock backing `std::chrono::steady_clock` on Linux. It is not based
   * on process runtime and is unaffected by wall-clock adjustments. Unlike
   * `run_after()`, the target time is not shifted if submission happens later:
   * the timeout is still tied to `deadline`, and a deadline already in the past
   * fires as soon as the request is submitted on the next loop turn.
   *
   * @param deadline Absolute monotonic time point at which to invoke `cb`.
   * @param cb Callback invoked once on the owner thread at or after `deadline`.
   *        An empty callback is allowed.
   * @return Timer context ID on success, `std::errc::invalid_argument` if
   *         `deadline` cannot be represented as a non-negative 64-bit
   *         nanosecond timestamp, or `std::errc::operation_not_permitted` if
   *         called from a non-owner thread or while the loop is not running.
   * @throws std::system_error if preparing or submitting an io_uring request
   *         fails.
   * @throws std::runtime_error if the SQE ring or context ID space is
   *         exhausted.
   * @note If cancellation succeeds before the timer completion is posted, `cb`
   *       is not invoked. If the loop stops before the timer fires, cleanup
   *       cancels the pending request. Exceptions thrown by `cb` are rethrown
   *       by `run()` after cleanup.
   */
  std::expected<uint64_t, std::error_code> run_at(
      std::chrono::steady_clock::time_point deadline, std::function<void()> cb);

  /**
   * @brief Schedule a one-shot callback at an absolute wall-clock time point.
   *
   * Must be called from the owner thread while `run()` is active. The deadline
   * is submitted with `IORING_TIMEOUT_ABS | IORING_TIMEOUT_REALTIME` on
   * `CLOCK_REALTIME`, the wall-clock source backing
   * `std::chrono::system_clock` on Linux. A deadline already in the past fires
   * as soon as the request is submitted on the next loop turn.
   *
   * @param deadline Absolute wall-clock time point at which to invoke `cb`.
   * @param cb Callback invoked once on the owner thread at or after `deadline`.
   *        An empty callback is allowed.
   * @return Timer context ID on success, `std::errc::invalid_argument` if
   *         `deadline` cannot be represented as a non-negative 64-bit
   *         nanosecond Unix timestamp, or `std::errc::operation_not_permitted`
   *         if called from a non-owner thread or while the loop is not running.
   * @throws std::system_error if preparing or submitting an io_uring request
   *         fails.
   * @throws std::runtime_error if the SQE ring or context ID space is
   *         exhausted.
   * @note The wall clock may be adjusted by NTP or system configuration, so
   *       expiration follows `CLOCK_REALTIME` changes. Use the `steady_clock`
   *       overload for timeouts that must be immune to clock adjustments.
   */
  std::expected<uint64_t, std::error_code> run_at(
      std::chrono::system_clock::time_point deadline, std::function<void()> cb);

  /**
   * @brief Schedule a recurring callback at a fixed relative interval.
   *
   * Must be called from the owner thread while `run()` is active. The timer
   * repeats until canceled with `cancel_operation()` or until the loop stops.
   * As with `run_after()`, the relative interval starts when the request is
   * first submitted to the kernel at the next submission point of the loop.
   *
   * @param intvl_sec Interval in seconds. Must be finite, positive, and at
   *        least one nanosecond after conversion to nanoseconds.
   * @param cb Callback invoked on the owner thread at each interval. An empty
   *        callback is allowed.
   * @return Timer context ID on success, or `std::errc::invalid_argument` for
   *         an invalid interval or `std::errc::operation_not_permitted` if
   *         called from a non-owner thread or while the loop is not running.
   * @throws std::system_error if preparing or submitting an io_uring request
   *         fails.
   * @throws std::runtime_error if the SQE ring or context ID space is
   *         exhausted.
   * @note Canceling the timer stops future expirations, although CQEs already
   *       posted before cancellation takes effect may still invoke `cb`.
   *       Exceptions thrown by `cb` are rethrown by `run()` after cleanup.
   */
  std::expected<uint64_t, std::error_code> run_every(double intvl_sec,
                                                     std::function<void()> cb);

  /**
   * @brief Asynchronously request cancellation of an in-flight operation.
   *
   * Queues an `IORING_OP_ASYNC_CANCEL` request matched by the context ID
   * returned from `run_after()`, `run_at()`, `run_every()`, or `attach()`.
   * This method is thread-safe and wakes the loop when necessary, but it does
   * not wait for the cancellation to complete.
   *
   * @param ctx_idx Context ID of the operation to cancel.
   * @note Canceling an unknown or already completed context ID is ignored. A
   *       timer whose cancellation succeeds before completion is posted does
   *       not invoke its callback.
   * @throws std::system_error if waking the internal eventfd fails with an
   *         error other than `EINTR` or `EAGAIN`.
   */
  void cancel_operation(uint64_t ctx_idx);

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
   * @brief Acquire a submission queue entry from the underlying io_uring.
   *
   * Must be called from the owner thread while the loop is running. The
   * returned SQE must be prepared and registered with `attach()` before it is
   * submitted; `attach()` assigns the `user_data` value used to dispatch the
   * completion. If the submission queue is full, this method attempts one
   * internal `io_uring_submit()` to make room.
   *
   * @return A pointer to an available SQE, or `nullptr` if the loop is not
   *         running or `stop()` has been requested.
   * @throws std::system_error if called from a non-owner thread
   *         (`operation_not_permitted`) or if flushing the submission queue
   *         fails.
   * @throws std::runtime_error if no SQE can be obtained after flushing.
   * @warning The caller must not overwrite `sqe->user_data` after calling
   *          `attach()`, and any buffer referenced by the SQE must remain
   *          valid until the request completes.
   */
  struct io_uring_sqe* get_sqe();

  /**
   * @brief Register a completion callback for a prepared SQE.
   *
   * Allocates a unique context ID, stores `done`, and writes the ID into
   * `sqe->user_data` so the completion can be routed back on the owner thread.
   * Must be called from the owner thread with a non-null SQE obtained from
   * `get_sqe()` before that SQE is submitted.
   *
   * @param sqe Prepared SQE that has not yet been submitted.
   * @param done Completion callback receiving the CQE `res` and `flags`. May
   *        be empty to discard the completion.
   * @return Unique context ID that can be passed to `cancel_operation()`.
   * @throws std::system_error if called from a non-owner thread
   *         (`operation_not_permitted`).
   * @throws std::runtime_error if the context ID space is exhausted.
   * @note `done` runs on the owner thread. For multishot requests
   *       (`IORING_CQE_F_MORE`), the context is retained and `done` is invoked
   *       for every completion. Exceptions thrown by `done` are rethrown by
   *       `run()` after cleanup.
   */
  uint64_t attach(struct io_uring_sqe* sqe,
                  std::function<void(int res, unsigned flags)> done);

  /**
   * @brief Check whether the current thread owns this event loop.
   *
   * May be called from any thread.
   *
   * @return `true` if the caller is the thread that constructed the loop,
   *         `false` otherwise.
   */
  bool thread_check();

  /**
   * @brief Assert that the current thread owns this event loop.
   *
   * @warning Aborts via `assert()` in builds with assertions enabled when
   *          called from a non-owner thread. The check is compiled out when
   *          `NDEBUG` is defined.
   */
  void thread_assert();

 private:
  std::exception_ptr dispatch_cqes(std::exception_ptr error);

  std::exception_ptr dispatch(struct io_uring_cqe* cqe);

  // With IORING_TIMEOUT_MULTISHOT:
  //   repeats == 0 -> repeat indefinitely until canceled
  //   repeats > 0  -> finish after exactly `repeats` completions
  uint64_t attach_timeout(struct io_uring_sqe* sqe, std::function<void()> cb);

  std::expected<uint64_t, std::error_code> schedule_timeout(
      double seconds, unsigned int repeats, std::function<void()> cb);

  std::expected<uint64_t, std::error_code> schedule_timeout_at(
      std::chrono::steady_clock::time_point deadline, std::function<void()> cb);

  std::expected<uint64_t, std::error_code> schedule_timeout_at(
      std::chrono::system_clock::time_point deadline, std::function<void()> cb);

  void wakeup();
  void init_wakeup();
  void cancel_all_prep();
  void cleanup(std::exception_ptr& error);
  int submit_sqes();
  bool has_pending_ctxs();

  static eventloop*& this_thread_loop();
  bool check_this_thread_loop();
  void require_owner_thread(const char* operation);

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
