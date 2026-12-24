#include "knet/eventloop.h"

#include <liburing.h>
#include <sys/eventfd.h>
#include <sys/timerfd.h>
#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <exception>
#include <functional>
#include <limits>
#include <mutex>
#include <stdexcept>
#include <system_error>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

namespace knet {

namespace {

using timer_duration = eventloop::timer_clock::duration;

bool checked_add_duration(eventloop::timer_clock::time_point base,
                          std::chrono::nanoseconds delta,
                          eventloop::timer_clock::time_point& result) noexcept {
  if (delta < std::chrono::nanoseconds::zero()) return false;

  const auto step = std::chrono::ceil<timer_duration>(delta);
  const auto step_ticks = step.count();
  const auto base_ticks = base.time_since_epoch().count();
  const auto max_ticks = timer_duration::max().count();

  if (step_ticks > 0 && base_ticks > max_ticks - step_ticks) {
    return false;
  }

  result = base + step;
  return true;
}

bool checked_skip_missed(eventloop::timer_clock::time_point next,
                         eventloop::timer_clock::time_point now,
                         std::chrono::nanoseconds interval,
                         eventloop::timer_clock::time_point& result) noexcept {
  if (interval <= std::chrono::nanoseconds::zero()) return false;
  if (next > now) {
    result = next;
    return true;
  }

  const auto step = std::chrono::ceil<timer_duration>(interval);
  const auto step_ticks = step.count();
  if (step_ticks <= 0) return false;

  const auto now_ticks = now.time_since_epoch().count();
  const auto next_ticks = next.time_since_epoch().count();
  const auto max_ticks = timer_duration::max().count();

  if (next_ticks < 0 && now_ticks > max_ticks + next_ticks) {
    return false;
  }

  const auto behind_ticks = now_ticks - next_ticks;
  const auto quotient = behind_ticks / step_ticks;
  if (quotient >= max_ticks) return false;

  const auto missed = quotient + 1;
  if (missed > max_ticks / step_ticks) return false;

  const auto skip_ticks = missed * step_ticks;
  if (next_ticks > max_ticks - skip_ticks) return false;

  result = eventloop::timer_clock::time_point(
      timer_duration(next_ticks + skip_ticks));
  return true;
}

}  // namespace

eventloop::eventloop(unsigned int uring_qd, unsigned int flags)
    : qd_(uring_qd), flags_(flags) {
  require_this_thread_loop_is_null("eventloop already exists in this thread");

  wake_fd_ = ::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (wake_fd_ < 0) {
    throw std::system_error(errno, std::generic_category(), "eventfd");
  }

  timer_fd_ = ::timerfd_create(CLOCK_MONOTONIC, TFD_NONBLOCK | TFD_CLOEXEC);
  if (timer_fd_ < 0) {
    ::close(wake_fd_);
    throw std::system_error(errno, std::generic_category(), "timerfd_create");
  }

  int default_flags = IORING_SETUP_SINGLE_ISSUER | IORING_SETUP_DEFER_TASKRUN;
  int ret = ::io_uring_queue_init(qd_, &ring_, default_flags | flags_);
  if (ret < 0) {
    ::close(wake_fd_);
    ::close(timer_fd_);
    throw std::system_error(-ret, std::generic_category(),
                            "io_uring_queue_init");
  }

  require_this_thread_loop_is_null("eventLoop created reentrantly during ctor");
  this_thread_loop() = this;
}

eventloop::~eventloop() {
  assert(!running_.load(std::memory_order_acquire));
  assert(owner_thread_check());
  if (!owner_thread_check()) std::terminate();

  ::io_uring_queue_exit(&ring_);
  ::close(wake_fd_);
  ::close(timer_fd_);
  this_thread_loop() = nullptr;
}

void eventloop::run() {
  owner_thread_require("eventloop::run called from non-owner thread");

  if (running_.exchange(true, std::memory_order_acq_rel)) {
    throw std::system_error(EALREADY, std::generic_category());
  }

  if (stop_requested_.exchange(false, std::memory_order_acq_rel)) {
    auto exception = clean_uring_pending_io({});
    running_.store(false, std::memory_order_release);
    if (exception) std::rethrow_exception(exception);
    return;
  }

  std::exception_ptr exception;
  try {
    arm_wakeup();

    arm_timer();
    sync_timerfd();

    while (!stop_requested_.exchange(false, std::memory_order_acq_rel)) {
      // io uring submit and wait
      if (has_uring_pending_io()) {
        int ret = ::io_uring_submit_and_wait(&ring_, 1);
        if (ret < 0) {
          if (ret != -EINTR && ret != -EAGAIN) {
            throw std::system_error(-ret, std::generic_category());
          }
        } else {
          exception = conduct_uring_cqe(std::move(exception));
          if (exception) break;
        }
      }

      // to conduct pendings
      try {
        call_pendings();
      } catch (...) {
        calling_pendings = false;
        if (!exception) exception = std::current_exception();
        break;
      }

      // just want yield
      if (!has_uring_pending_io()) std::this_thread::yield();
    }
  } catch (...) {
    if (!exception) exception = std::current_exception();
  }

  exception = clean_uring_pending_io(std::move(exception));
  running_.store(false, std::memory_order_release);
  if (exception) std::rethrow_exception(exception);
}

void eventloop::stop() {
  stop_requested_.store(true, std::memory_order_release);
  wakeup();
}

void eventloop::dispatch(std::function<void()> cb) {
  if (owner_thread_check()) {
    cb();
  } else {
    post(std::move(cb));
  }
}

void eventloop::post(std::function<void()> cb) {
  {
    std::lock_guard<std::mutex> guard(pendings_mutex_);
    pendings_.push_back(std::move(cb));
  }
  wakeup();
}

eventloop::request_id eventloop::submit(prepare_fn prep, complete_fn complete) {
  owner_thread_require("eventloop::submit called from non-owner thread");
  if (cleaning_up_) {
    throw std::system_error(std::make_error_code(std::errc::operation_canceled),
                            "eventloop is cleaning up");
  }
  if (!prep) {
    throw std::invalid_argument(
        "eventloop::submit requires a prepare callback");
  }

  const request_id id = next_request_id();
  if (completions_.find(id) != completions_.end()) {
    throw std::runtime_error("eventloop request id exhausted");
  }

  io_uring_sqe* sqe = get_uring_sqe();
  prep(sqe);
  ::io_uring_sqe_set_data64(sqe, id);
  completions_.emplace(id, std::move(complete));
  return id;
}

void eventloop::cancel(request_id id) {
  owner_thread_require("eventloop::cancel called from non-owner thread");
  if (id < 1000 || cleaning_up_) return;

  io_uring_sqe* sqe = get_uring_sqe();
  ::io_uring_prep_cancel64(sqe, id, IORING_ASYNC_CANCEL_USERDATA);
  ::io_uring_sqe_set_data64(sqe, kCancelRequestId);
  ++pending_internal_cancels_;
}

eventloop::timer_id eventloop::run_at(
    eventloop::timer_clock::time_point deadline, std::function<void()> cb) {
  owner_thread_require("eventloop::run_at called from non-owner thread");
  if (cleaning_up_) {
    throw std::system_error(std::make_error_code(std::errc::operation_canceled),
                            "eventloop is cleaning up");
  }
  return schedule_timer(deadline, std::chrono::nanoseconds::zero(),
                        std::move(cb));
}

eventloop::timer_id eventloop::run_after(std::chrono::nanoseconds delay,
                                         std::function<void()> cb) {
  owner_thread_require("eventloop::run_after called from non-owner thread");
  if (cleaning_up_) {
    throw std::system_error(std::make_error_code(std::errc::operation_canceled),
                            "eventloop is cleaning up");
  }
  if (delay < std::chrono::nanoseconds::zero()) {
    throw std::invalid_argument(
        "eventloop::run_after delay must be non-negative");
  }

  timer_clock::time_point deadline;
  if (!checked_add_duration(timer_clock::now(), delay, deadline)) {
    throw std::invalid_argument("eventloop::run_after delay is too large");
  }

  return schedule_timer(deadline, std::chrono::nanoseconds::zero(),
                        std::move(cb));
}

eventloop::timer_id eventloop::run_every(std::chrono::nanoseconds interval,
                                         std::function<void()> cb) {
  owner_thread_require("eventloop::run_every called from non-owner thread");
  if (cleaning_up_) {
    throw std::system_error(std::make_error_code(std::errc::operation_canceled),
                            "eventloop is cleaning up");
  }
  if (interval <= std::chrono::nanoseconds::zero()) {
    throw std::invalid_argument(
        "eventloop::run_every interval must be positive");
  }

  timer_clock::time_point deadline;
  if (!checked_add_duration(timer_clock::now(), interval, deadline)) {
    throw std::invalid_argument("eventloop::run_every interval is too large");
  }

  return schedule_timer(deadline, interval, std::move(cb));
}

void eventloop::cancel_timer(timer_id id) {
  owner_thread_require("eventloop::cancel_timer called from non-owner thread");
  auto entry = id.lock();
  if (!entry) return;
  auto it = timers_.begin();
  while (it != timers_.end() && it->second != entry) ++it;
  if (it != timers_.end()) timers_.erase(it);
  sync_timerfd();
}

void eventloop::owner_thread_require(const char* operation) {
  if (owner_thread_check()) return;

  const auto error = std::make_error_code(std::errc::operation_not_permitted);
  if (operation == nullptr || operation[0] == '\0') {
    throw std::system_error(error);
  }
  throw std::system_error(error, operation);
}

bool eventloop::owner_thread_check() { return check_this_thread_loop_is_me(); }

void eventloop::owner_thread_assert() {
  assert(check_this_thread_loop_is_me());
}

eventloop*& eventloop::this_thread_loop() {
  static thread_local eventloop* t_loop{nullptr};
  return t_loop;
}

bool eventloop::check_this_thread_loop_is_me() {
  return this_thread_loop() == this;
}

bool eventloop::check_this_thread_loop_is_null() {
  return this_thread_loop() == nullptr;
}

void eventloop::require_this_thread_loop_is_null(const char* operation) {
  if (check_this_thread_loop_is_null()) return;

  if (operation == nullptr || operation[0] == '\0') {
    throw std::system_error(EALREADY, std::generic_category());
  }
  throw std::system_error(EALREADY, std::generic_category(), operation);
}

void eventloop::call_pendings() {
  owner_thread_assert();
  calling_pendings = true;
  std::vector<std::function<void()>> tmp_pendings;
  {
    std::lock_guard<std::mutex> guard(pendings_mutex_);
    tmp_pendings.swap(pendings_);
  }
  for (auto&& pending : tmp_pendings) {
    pending();
  }
  calling_pendings = false;
}

void eventloop::wakeup() {
  const std::uint64_t one = 1;
  int ret;
  do {
    ret = ::eventfd_write(wake_fd_, one);
  } while (ret < 0 && errno == EINTR);
  if (ret < 0 && errno != EAGAIN) {
    throw std::system_error(errno, std::generic_category(), "eventfd_write");
  }
}

void eventloop::arm_wakeup() {
  owner_thread_assert();
  if (cleaning_up_ || stop_requested_.load(std::memory_order_acquire) ||
      completions_.contains(kWakeupRequestId)) {
    return;
  }
  io_uring_sqe* sqe = get_uring_sqe();
  ::io_uring_prep_read(sqe, wake_fd_, &wakefd_value_, sizeof(std::uint64_t), 0);
  ::io_uring_sqe_set_data64(sqe, kWakeupRequestId);
  completions_.emplace(kWakeupRequestId, [this](int res, unsigned /*flags*/) {
    if (res < 0 && res != -ECANCELED && res != -EINTR && res != -EAGAIN) {
      throw std::system_error(-res, std::generic_category(),
                              "io_uring wakeupfd read");
    }
    if (!cleaning_up_ && !stop_requested_.load(std::memory_order_acquire)) {
      arm_wakeup();
    }
  });
}

eventloop::timer_id eventloop::schedule_timer(timer_clock::time_point deadline,
                                              std::chrono::nanoseconds interval,
                                              std::function<void()> cb) {
  owner_thread_assert();

  auto entry = std::make_shared<timer_entry>();
  entry->interval = interval;
  entry->callback = std::move(cb);

  timer_id id(entry);
  const auto [it, inserted] =
      timers_.emplace(timer_key{deadline, id}, std::move(entry));
  if (!inserted) {
    throw std::runtime_error("eventloop timer id exhausted");
  }

  try {
    sync_timerfd();
  } catch (...) {
    timers_.erase(it);
    throw;
  }

  return id;
}

void eventloop::arm_timer() {
  owner_thread_assert();
  if (cleaning_up_ || stop_requested_.load(std::memory_order_acquire) ||
      completions_.contains(kTimerRequestId)) {
    return;
  }
  io_uring_sqe* sqe = get_uring_sqe();
  ::io_uring_prep_read(sqe, timer_fd_, &timerfd_value_, sizeof(std::uint64_t),
                       0);
  ::io_uring_sqe_set_data64(sqe, kTimerRequestId);
  completions_.emplace(kTimerRequestId, [this](int res, unsigned /*flags*/) {
    if (res < 0 && res != -ECANCELED && res != -EINTR && res != -EAGAIN) {
      throw std::system_error(-res, std::generic_category(),
                              "io_uring timerfd read");
    }
    if (res >= 0) {
      process_expired_timer(timer_clock::now());
      sync_timerfd();
    }
    if (!cleaning_up_ && !stop_requested_.load(std::memory_order_acquire)) {
      arm_timer();
    }
  });
}

void eventloop::process_expired_timer(timer_clock::time_point now) {
  owner_thread_assert();

  // get expired timer key
  std::vector<timer_key> due;
  auto it = timers_.begin();
  while (it != timers_.end() && it->first.first <= now) {
    due.push_back(it->first);
    ++it;
  }

  // conduct expired timer
  for (const auto& key : due) {
    // extract expired timer node
    auto it = timers_.find(key);
    if (it == timers_.end()) continue;  // maybe cancelled
    auto node = timers_.extract(it);
    auto entry = node.mapped();

    // update expired timer node
    if (entry->interval > std::chrono::nanoseconds::zero()) {
      timer_clock::time_point next;
      if (!checked_add_duration(node.key().first, entry->interval, next)) {
        throw std::overflow_error("eventloop timer deadline overflow");
      }

      // If a callback is delayed, skip the cycles
      // that have already been missed.
      if (next <= now &&
          !checked_skip_missed(next, now, entry->interval, next)) {
        throw std::overflow_error("eventloop timer deadline overflow");
      }

      node.key().first = next;
      const bool inserted = timers_.insert(std::move(node)).inserted;
      if (!inserted) {
        throw std::runtime_error("eventloop timer insertion failed");
      }
    }

    // do callback
    if (entry->callback) {
      entry->callback();
    }
  }
}

void eventloop::sync_timerfd() {
  owner_thread_assert();
  itimerspec spec{};
  if (!timers_.empty()) {
    const auto earliest = timers_.begin()->first.first;
    const auto dura = earliest.time_since_epoch();
    auto ns = std::chrono::ceil<std::chrono::nanoseconds>(dura).count();
    if (ns < 1) ns = 1;
    constexpr auto kNanosecondsPerSecond = 1'000'000'000;
    const auto seconds = ns / kNanosecondsPerSecond;
    if (seconds > std::numeric_limits<time_t>::max()) {
      throw std::invalid_argument("timer deadline exceeds time_t range");
    }
    spec.it_value.tv_sec = static_cast<time_t>(seconds);
    spec.it_value.tv_nsec = static_cast<long>(ns % kNanosecondsPerSecond);
  }
  if (::timerfd_settime(timer_fd_, TFD_TIMER_ABSTIME, &spec, nullptr) < 0) {
    throw std::system_error(errno, std::generic_category(), "timerfd_settime");
  }
}

io_uring_sqe* eventloop::get_uring_sqe() {
  owner_thread_require("eventloop::get_uring_sqe called from non-owner thread");

  io_uring_sqe* sqe = ::io_uring_get_sqe(&ring_);
  if (sqe) return sqe;

  int ret = ::io_uring_submit(&ring_);
  if (ret < 0) {
    throw std::system_error(-ret, std::generic_category(), "io_uring_submit");
  }

  sqe = ::io_uring_get_sqe(&ring_);
  if (!sqe) throw std::runtime_error("io_uring SQ is full");
  return sqe;
}

std::exception_ptr eventloop::conduct_uring_cqe(std::exception_ptr exception) {
  io_uring_cqe_iter it = ::io_uring_cqe_iter_init(&ring_);
  const unsigned int start_head = it.head;
  io_uring_cqe* cqe;
  while (::io_uring_cqe_iter_next(&it, &cqe)) {
    if (cqe->flags & IORING_CQE_F_SKIP) continue;

    const request_id id = ::io_uring_cqe_get_data64(cqe);
    if (id == kInvalidRequestId) continue;
    if (id == kCancelRequestId) {
      if (pending_internal_cancels_ > 0) --pending_internal_cancels_;
      continue;
    }

    auto pos = completions_.find(id);
    if (pos == completions_.end()) continue;

    auto node = completions_.extract(pos);
    try {
      if (node.mapped()) node.mapped()(cqe->res, cqe->flags);
    } catch (...) {
      if (!exception) exception = std::current_exception();
    }

    if ((cqe->flags & IORING_CQE_F_MORE) && !cleaning_up_) {
      const bool inserted = completions_.insert(std::move(node)).inserted;
      if (!inserted && !exception) {
        exception = std::make_exception_ptr(
            std::runtime_error("eventloop request id exhausted"));
      }
    }
  }

  // Big CQEs (IORING_CQE_F_32) occupy two physical CQ slots.
  const unsigned int slots = it.head - start_head;
  if (slots > 0) ::io_uring_cq_advance(&ring_, slots);
  return exception;
}

std::exception_ptr eventloop::clean_uring_pending_io(
    std::exception_ptr exception) {
  owner_thread_assert();
  if (cleaning_up_) return exception;
  cleaning_up_ = true;

  timers_.clear();
  try {
    sync_timerfd();
  } catch (...) {
    if (!exception) exception = std::current_exception();
  }

  auto capture_error = [&](int error, const char* operation) {
    if (!exception) {
      exception = std::make_exception_ptr(
          std::system_error(error, std::generic_category(), operation));
    }
  };
  auto submit_sqes = [this]() {
    int ret;
    do {
      ret = ::io_uring_submit(&ring_);
    } while (ret == -EINTR);
    return ret;
  };

  try {
    int ret = submit_sqes();
    if (ret < 0) {
      capture_error(-ret, "io_uring_submit");
      cleaning_up_ = false;
      return exception;
    }

    if (!completions_.empty()) {
      io_uring_sqe* sqe = get_uring_sqe();
      ::io_uring_prep_cancel64(
          sqe, 0, IORING_ASYNC_CANCEL_ANY | IORING_ASYNC_CANCEL_ALL);
      ::io_uring_sqe_set_data64(sqe, kCancelRequestId);
      ++pending_internal_cancels_;

      ret = submit_sqes();
      if (ret < 0) {
        --pending_internal_cancels_;
        capture_error(-ret, "io_uring_submit");
        cleaning_up_ = false;
        return exception;
      }
    }

    while (!completions_.empty() || pending_internal_cancels_ > 0) {
      io_uring_cqe* cqe{nullptr};
      ret = ::io_uring_wait_cqe(&ring_, &cqe);
      if (ret < 0) {
        if (ret == -EINTR) continue;
        capture_error(-ret, "io_uring_wait_cqe");
        break;
      }
      exception = conduct_uring_cqe(std::move(exception));
    }
  } catch (...) {
    if (!exception) exception = std::current_exception();
  }

  cleaning_up_ = false;

  // Cleanup cancels the wakeup read and may consume the eventfd signal for
  // callbacks queued before run() exited. Re-signal them for the next run().
  bool has_pending_callbacks = false;
  {
    std::lock_guard<std::mutex> guard(pendings_mutex_);
    has_pending_callbacks = !pendings_.empty();
  }
  if (has_pending_callbacks) {
    try {
      wakeup();
    } catch (...) {
      if (!exception) exception = std::current_exception();
    }
  }

  return exception;
}

bool eventloop::has_uring_pending_io() const {
  return !completions_.empty() || pending_internal_cancels_ > 0 ||
         ::io_uring_sq_ready(&ring_) > 0;
}

eventloop::request_id eventloop::next_request_id() {
  if (next_request_id_ < 1000) {
    throw std::runtime_error("eventloop request id exhausted");
  }
  return next_request_id_++;
}

}  // namespace knet
