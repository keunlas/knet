#ifdef NDEBUG
#error "test_eventloop.cpp must be compiled with assertions enabled"
#endif

#include <liburing.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cmath>
#include <cstdint>
#include <future>
#include <limits>
#include <optional>
#include <stdexcept>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "knet/eventloop.h"

namespace {

using namespace std::chrono_literals;

static_assert(!std::is_copy_constructible_v<knet::eventloop>);
static_assert(!std::is_copy_assignable_v<knet::eventloop>);
static_assert(!std::is_move_constructible_v<knet::eventloop>);
static_assert(!std::is_move_assignable_v<knet::eventloop>);

template <typename T>
concept has_public_wakeup = requires(T& loop) { loop.wakeup(); };

static_assert(!has_public_wakeup<knet::eventloop>);

constexpr auto kCrossThreadWakeDelay = 20ms;
constexpr auto kWakeupBudget = 3s;

void test_single_eventloop_per_thread() {
  const std::error_code already_exists(EALREADY, std::system_category());

  {
    knet::eventloop loop;
    assert(loop.thread_check());

    bool rejected = false;
    try {
      knet::eventloop second;
      (void)second;
    } catch (const std::system_error& error) {
      rejected = error.code() == already_exists;
    }
    assert(rejected);

    bool ran = false;
    loop.queue_in_loop([&] {
      ran = true;
      loop.stop();
    });
    loop.run();
    assert(ran);
  }

  knet::eventloop recreated;
  assert(recreated.thread_check());
}

void test_thread_ownership_is_enforced() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);

  assert(loop.thread_check());
  loop.thread_assert();
  assert(loop.get_sqe() == nullptr);

  bool non_owner_thread_check = true;
  bool run_rejected = false;
  bool get_sqe_rejected = false;
  bool attach_rejected = false;

  std::thread worker([&] {
    non_owner_thread_check = loop.thread_check();

    try {
      loop.run();
    } catch (const std::system_error& error) {
      run_rejected = error.code() == not_permitted;
    }

    try {
      (void)loop.get_sqe();
    } catch (const std::system_error& error) {
      get_sqe_rejected = error.code() == not_permitted;
    }

    try {
      loop.attach(nullptr, [](int, unsigned) {});
    } catch (const std::system_error& error) {
      attach_rejected = error.code() == not_permitted;
    }
  });
  worker.join();

  assert(!non_owner_thread_check);
  assert(run_rejected);
  assert(get_sqe_rejected);
  assert(attach_rejected);

  bool loop_still_works = false;
  loop.queue_in_loop([&] {
    loop_still_works = true;
    loop.stop();
  });
  loop.run();
  assert(loop_still_works);
}

void test_duplicate_run_is_rejected() {
  knet::eventloop loop;
  bool rejected = false;

  loop.queue_in_loop([&] {
    try {
      loop.run();
    } catch (const std::system_error& error) {
      rejected =
          error.code() == std::error_code(EALREADY, std::generic_category());
    }
    loop.stop();
  });

  loop.run();
  assert(rejected);
}

void test_stop_before_run_consumes_stop_request() {
  knet::eventloop loop;
  bool ran_on_skipped_run = false;
  bool ran_on_next_run = false;

  loop.stop();
  loop.queue_in_loop([&] {
    ran_on_skipped_run = true;
    ran_on_next_run = true;
    loop.stop();
  });

  loop.run();
  assert(!ran_on_skipped_run);
  assert(!ran_on_next_run);

  loop.run();
  assert(ran_on_skipped_run);
  assert(ran_on_next_run);
}

void test_running_and_stop_requested_queries() {
  knet::eventloop loop;
  assert(!loop.is_running());
  assert(!loop.is_stop_requested());

  bool active_before_stop = false;
  loop.queue_in_loop([&] {
    active_before_stop = loop.is_running() && !loop.is_stop_requested();
    loop.stop();
  });

  loop.run();
  assert(active_before_stop);
  assert(!loop.is_running());
  assert(!loop.is_stop_requested());

  loop.stop();
  assert(!loop.is_running());
  assert(loop.is_stop_requested());

  loop.run();
  assert(!loop.is_running());
  assert(!loop.is_stop_requested());
}

void test_stop_from_other_thread_wakes_loop() {
  knet::eventloop loop;
  std::promise<void> entered_loop;
  auto entered = entered_loop.get_future();

  std::thread stopper([&, entered = std::move(entered)]() mutable {
    entered.wait();
    std::this_thread::sleep_for(kCrossThreadWakeDelay);
    loop.stop();
  });

  loop.queue_in_loop([&] { entered_loop.set_value(); });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  stopper.join();

  assert(elapsed < kWakeupBudget);
}

void test_queue_in_loop_preserves_fifo_order() {
  knet::eventloop loop;
  std::vector<int> order;

  for (int i = 1; i <= 3; ++i) {
    loop.queue_in_loop([&, i] {
      order.push_back(i);
      if (i == 3) loop.stop();
    });
  }
  assert(order.empty());

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(elapsed < kWakeupBudget);
  assert((order == std::vector<int>{1, 2, 3}));
}

void test_queue_in_loop_from_callback_requeues() {
  knet::eventloop loop;
  std::vector<int> order;

  loop.queue_in_loop([&] {
    order.push_back(1);
    loop.queue_in_loop([&] {
      order.push_back(2);
      loop.queue_in_loop([&] {
        order.push_back(3);
        loop.stop();
      });
    });
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(elapsed < kWakeupBudget);
  assert((order == std::vector<int>{1, 2, 3}));
}

void test_queue_in_loop_from_other_thread_wakes_loop() {
  knet::eventloop loop;
  std::promise<void> loop_started;
  auto started = loop_started.get_future();
  std::atomic_bool worker_callback_ran{false};

  std::thread producer([&, started = std::move(started)]() mutable {
    started.wait();
    std::this_thread::sleep_for(kCrossThreadWakeDelay);
    loop.queue_in_loop([&] {
      assert(loop.thread_check());
      worker_callback_ran.store(true, std::memory_order_release);
      loop.stop();
    });
  });

  loop.queue_in_loop([&] { loop_started.set_value(); });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  producer.join();

  assert(elapsed < kWakeupBudget);
  assert(worker_callback_ran.load(std::memory_order_acquire));
}

void test_run_in_loop_dispatches_to_owner_thread() {
  knet::eventloop loop;
  bool immediate = false;

  loop.run_in_loop([&] {
    assert(loop.thread_check());
    immediate = true;
  });
  assert(immediate);

  const auto owner_thread = std::this_thread::get_id();
  std::thread::id callback_thread{};
  bool queued = false;

  std::thread producer([&] {
    loop.run_in_loop([&] {
      assert(loop.thread_check());
      callback_thread = std::this_thread::get_id();
      queued = true;
      loop.stop();
    });
  });
  producer.join();

  assert(!queued);
  loop.run();
  assert(queued);
  assert(callback_thread == owner_thread);
}

void test_pending_callback_exception_propagates_and_recovers() {
  knet::eventloop loop;
  bool second_pending_ran = false;
  bool recovered = false;

  loop.queue_in_loop(
      [] { throw std::runtime_error("pending callback failure"); });
  loop.queue_in_loop([&] { second_pending_ran = true; });

  bool caught = false;
  try {
    loop.run();
  } catch (const std::runtime_error& error) {
    caught = true;
    assert(std::string_view(error.what()) == "pending callback failure");
  }

  assert(caught);
  assert(!second_pending_ran);

  loop.queue_in_loop([&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  assert(recovered);
}

void test_attach_invokes_completion_callbacks() {
  knet::eventloop loop;
  std::uint64_t first_id = 0;
  std::uint64_t second_id = 0;
  int completed = 0;
  bool callback_thread_ok = true;

  loop.queue_in_loop([&] {
    auto* first_sqe = loop.get_sqe();
    assert(first_sqe != nullptr);
    io_uring_prep_nop(first_sqe);
    first_id = loop.attach(first_sqe, [&](int res, unsigned flags) {
      assert(res == 0);
      assert((flags & IORING_CQE_F_MORE) == 0);
      callback_thread_ok = callback_thread_ok && loop.thread_check();
      ++completed;
    });

    auto* second_sqe = loop.get_sqe();
    assert(second_sqe != nullptr);
    io_uring_prep_nop(second_sqe);
    second_id = loop.attach(second_sqe, [&](int res, unsigned flags) {
      assert(res == 0);
      assert((flags & IORING_CQE_F_MORE) == 0);
      callback_thread_ok = callback_thread_ok && loop.thread_check();
      ++completed;
      if (completed == 2) loop.stop();
    });
  });

  loop.run();

  assert(first_id != second_id);
  assert(completed == 2);
  assert(callback_thread_ok);
}

void test_run_after_fires_once() {
  knet::eventloop loop;
  int fired = 0;
  bool callback_on_owner = false;
  bool scheduled = false;
  std::uint64_t first_id = 0;
  std::uint64_t stopper_id = 0;

  loop.queue_in_loop([&] {
    auto first = loop.run_after(0.01, [&] {
      ++fired;
      callback_on_owner = loop.thread_check();
    });
    auto stopper = loop.run_after(0.06, [&] { loop.stop(); });
    assert(first.has_value());
    assert(stopper.has_value());
    first_id = *first;
    stopper_id = *stopper;
    scheduled = true;
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(first_id != stopper_id);
  assert(callback_on_owner);
  assert(fired == 1);
  assert(elapsed < kWakeupBudget);
}

void test_run_after_from_pending_callback_fires_promptly() {
  knet::eventloop loop;
  constexpr auto kTimerDelay = 50ms;
  bool scheduled = false;
  bool fired = false;
  std::chrono::steady_clock::time_point scheduled_at{};
  std::chrono::steady_clock::time_point fired_at{};

  loop.queue_in_loop([&] {
    scheduled_at = std::chrono::steady_clock::now();
    auto result = loop.run_after(0.05, [&] {
      fired_at = std::chrono::steady_clock::now();
      fired = true;
      loop.stop();
    });
    scheduled = result.has_value();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(fired);
  assert(fired_at >= scheduled_at);
  assert(fired_at - scheduled_at >= kTimerDelay - 10ms);
  // Regression guard: the timer must not wait for the 8-second poll timeout.
  assert(elapsed < kWakeupBudget);
}

void test_timeout_countdown_starts_on_submission() {
  knet::eventloop loop;
  constexpr auto kTimerDelay = 40ms;
  constexpr auto kPendingWork = 60ms;
  bool scheduled = false;
  bool fired = false;
  std::chrono::steady_clock::time_point pending_finished_at{};
  std::chrono::steady_clock::time_point timer_fired_at{};

  loop.queue_in_loop([&] {
    auto result = loop.run_after(0.04, [&] {
      timer_fired_at = std::chrono::steady_clock::now();
      fired = true;
      loop.stop();
    });
    scheduled = result.has_value();

    // run_after() only prepares an SQE. The relative timeout starts when the
    // next io_uring_submit_and_wait_timeout() submits it, after this callback.
    std::this_thread::sleep_for(kPendingWork);
    assert(!fired);
    pending_finished_at = std::chrono::steady_clock::now();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(fired);
  assert(timer_fired_at >= pending_finished_at);
  assert(timer_fired_at - pending_finished_at >= kTimerDelay - 10ms);
  assert(elapsed < kWakeupBudget);
}

void test_run_after_supports_zero_delay() {
  knet::eventloop loop;
  bool fired = false;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto result = loop.run_after(0.0, [&] {
      fired = true;
      loop.stop();
    });
    scheduled = result.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired);
}

void test_run_at_fires_once() {
  knet::eventloop loop;
  int fired = 0;
  bool callback_on_owner = false;
  bool scheduled = false;
  std::uint64_t first_id = 0;
  std::uint64_t stopper_id = 0;
  std::chrono::steady_clock::time_point first_deadline{};
  std::chrono::steady_clock::time_point fired_at{};

  loop.queue_in_loop([&] {
    const auto now = std::chrono::steady_clock::now();
    first_deadline = now + 40ms;
    auto first = loop.run_at(first_deadline, [&] {
      fired_at = std::chrono::steady_clock::now();
      ++fired;
      callback_on_owner = loop.thread_check();
    });
    auto stopper = loop.run_at(now + 100ms, [&] { loop.stop(); });
    assert(first.has_value());
    assert(stopper.has_value());
    first_id = *first;
    stopper_id = *stopper;
    scheduled = true;
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(first_id != stopper_id);
  assert(callback_on_owner);
  assert(fired == 1);
  assert(fired_at >= first_deadline);
  assert(elapsed < kWakeupBudget);
}

void test_run_at_past_deadline_fires_immediately() {
  knet::eventloop loop;
  bool scheduled = false;
  bool fired = false;

  loop.queue_in_loop([&] {
    auto result = loop.run_at(std::chrono::steady_clock::time_point{}, [&] {
      fired = true;
      loop.stop();
    });
    scheduled = result.has_value();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(fired);
  assert(elapsed < 1s);
}

void test_run_at_deadline_is_absolute() {
  knet::eventloop loop;
  std::vector<int> order;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    const auto now = std::chrono::steady_clock::now();
    auto at = loop.run_at(now + 50ms, [&] { order.push_back(1); });
    auto after = loop.run_after(0.02, [&] {
      order.push_back(2);
      loop.stop();
    });
    assert(at.has_value());
    assert(after.has_value());
    scheduled = true;

    // Submission happens after this callback returns. By then the absolute
    // deadline is already overdue, so run_at must beat the 20ms relative
    // timer instead of firing 50ms after submission.
    std::this_thread::sleep_for(100ms);
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert((order == std::vector<int>{1, 2}));
  assert(elapsed < kWakeupBudget);
}

void test_run_at_rejects_negative_deadline() {
  knet::eventloop loop;
  const auto invalid = std::make_error_code(std::errc::invalid_argument);
  bool checked = false;

  loop.queue_in_loop([&] {
    auto result =
        loop.run_at(std::chrono::steady_clock::time_point::min(), [] {});
    checked = !result && result.error() == invalid;
    loop.stop();
  });

  loop.run();
  assert(checked);
}

void test_run_at_system_clock_fires_once() {
  knet::eventloop loop;
  int fired = 0;
  bool callback_on_owner = false;
  bool scheduled = false;
  std::chrono::system_clock::time_point deadline{};
  std::chrono::system_clock::time_point fired_at{};

  loop.queue_in_loop([&] {
    deadline = std::chrono::system_clock::now() + 40ms;
    auto timer = loop.run_at(deadline, [&] {
      fired_at = std::chrono::system_clock::now();
      ++fired;
      callback_on_owner = loop.thread_check();
    });
    auto stopper = loop.run_after(0.12, [&] { loop.stop(); });
    scheduled = timer.has_value() && stopper.has_value();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(callback_on_owner);
  assert(fired == 1);
  assert(fired_at + 10ms >= deadline);
  assert(elapsed < kWakeupBudget);
}

void test_run_at_system_clock_past_deadline_fires_immediately() {
  knet::eventloop loop;
  bool scheduled = false;
  bool fired = false;

  loop.queue_in_loop([&] {
    auto result = loop.run_at(std::chrono::system_clock::time_point{}, [&] {
      fired = true;
      loop.stop();
    });
    scheduled = result.has_value();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(fired);
  assert(elapsed < 1s);
}

void test_run_at_system_clock_rejects_negative_deadline() {
  knet::eventloop loop;
  const auto invalid = std::make_error_code(std::errc::invalid_argument);
  bool checked = false;

  loop.queue_in_loop([&] {
    auto result =
        loop.run_at(std::chrono::system_clock::time_point::min(), [] {});
    checked = !result && result.error() == invalid;
    loop.stop();
  });

  loop.run();
  assert(checked);
}

void test_stop_cancels_pending_timers_and_loop_can_restart() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);
  int delayed_fired = 0;
  bool scheduled = false;
  bool rejected_after_stop = false;

  loop.queue_in_loop([&] {
    auto delayed = loop.run_after(5.0, [&] { ++delayed_fired; });
    auto stopper = loop.run_after(0.02, [&] {
      loop.stop();

      auto after_stop = loop.run_after(0.01, [] {});
      auto at_after_stop =
          loop.run_at(std::chrono::steady_clock::now() + 1s, [] {});
      auto system_at_after_stop =
          loop.run_at(std::chrono::system_clock::now() + 1s, [] {});
      auto every_after_stop = loop.run_every(0.01, [] {});
      rejected_after_stop =
          !after_stop && after_stop.error() == not_permitted &&
          !at_after_stop && at_after_stop.error() == not_permitted &&
          !system_at_after_stop &&
          system_at_after_stop.error() == not_permitted && !every_after_stop &&
          every_after_stop.error() == not_permitted;
    });
    scheduled = delayed.has_value() && stopper.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(delayed_fired == 0);
  assert(rejected_after_stop);

  bool restarted = false;
  loop.queue_in_loop([&] {
    auto stopper = loop.run_after(0.01, [&] { loop.stop(); });
    restarted = stopper.has_value();
  });
  loop.run();

  assert(restarted);
  assert(delayed_fired == 0);
}

void test_cancel_run_after_keeps_loop_running() {
  knet::eventloop loop;
  int canceled_fired = 0;
  int followup_fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto canceled = loop.run_after(0.08, [&] { ++canceled_fired; });
    assert(canceled.has_value());
    loop.cancel_operation(*canceled);

    auto followup = loop.run_after(0.15, [&] {
      ++followup_fired;
      loop.stop();
    });
    scheduled = followup.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(canceled_fired == 0);
  assert(followup_fired == 1);
}

void test_cancel_run_at_keeps_loop_running() {
  knet::eventloop loop;
  int canceled_fired = 0;
  int followup_fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto canceled = loop.run_at(std::chrono::steady_clock::now() + 100ms,
                                [&] { ++canceled_fired; });
    assert(canceled.has_value());
    loop.cancel_operation(*canceled);

    auto followup = loop.run_after(0.2, [&] {
      ++followup_fired;
      loop.stop();
    });
    scheduled = followup.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(canceled_fired == 0);
  assert(followup_fired == 1);
}

void test_run_every_repeats_and_stops_cleanly() {
  knet::eventloop loop;
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto result = loop.run_every(0.02, [&] {
      assert(loop.thread_check());
      ++fired;
      if (fired >= 3) loop.stop();
    });
    scheduled = result.has_value();
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(scheduled);
  assert(fired >= 3);
  assert(elapsed < kWakeupBudget);
}

void test_cancel_run_every_before_first_tick() {
  knet::eventloop loop;
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto periodic = loop.run_every(0.05, [&] { ++fired; });
    assert(periodic.has_value());
    loop.cancel_operation(*periodic);

    auto stopper = loop.run_after(0.12, [&] { loop.stop(); });
    scheduled = stopper.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired == 0);
}

void test_cancel_run_every_after_first_tick() {
  knet::eventloop loop;
  std::uint64_t periodic_id = 0;
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto periodic = loop.run_every(0.05, [&] {
      ++fired;
      if (fired == 1) loop.cancel_operation(periodic_id);
    });
    assert(periodic.has_value());
    periodic_id = *periodic;

    auto stopper = loop.run_after(0.2, [&] { loop.stop(); });
    scheduled = stopper.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired == 1);
}

void test_cancel_run_after_from_other_thread() {
  knet::eventloop loop;
  std::promise<std::optional<std::uint64_t>> timer_id_promise;
  auto timer_id_future = timer_id_promise.get_future();
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto canceled = loop.run_after(0.25, [&] { ++fired; });
    auto stopper = loop.run_after(0.4, [&] { loop.stop(); });
    scheduled = canceled.has_value() && stopper.has_value();
    const std::optional<std::uint64_t> timer_id =
        canceled ? std::optional<std::uint64_t>(*canceled) : std::nullopt;
    timer_id_promise.set_value(timer_id);
  });

  std::thread canceller([&] {
    const auto timer_id = timer_id_future.get();
    if (!timer_id) return;
    std::this_thread::sleep_for(kCrossThreadWakeDelay);
    loop.cancel_operation(*timer_id);
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  canceller.join();

  assert(elapsed < kWakeupBudget);
  assert(scheduled);
  assert(fired == 0);
}

void test_cancel_operation_ignores_unknown_and_completed_ids() {
  knet::eventloop loop;
  std::uint64_t timer_id = 0;
  int fired = 0;
  int followups = 0;
  bool scheduled = false;
  bool followup_scheduled = false;

  loop.queue_in_loop([&] {
    loop.cancel_operation(std::numeric_limits<std::uint64_t>::max());

    auto timer = loop.run_after(0.01, [&] {
      ++fired;
      loop.cancel_operation(timer_id);
      auto followup = loop.run_after(0.02, [&] {
        ++followups;
        loop.stop();
      });
      followup_scheduled = followup.has_value();
    });
    assert(timer.has_value());
    timer_id = *timer;
    scheduled = true;
  });

  loop.run();

  assert(scheduled);
  assert(followup_scheduled);
  assert(fired == 1);
  assert(followups == 1);
}

void test_invalid_timer_arguments() {
  knet::eventloop loop;
  const auto invalid = std::make_error_code(std::errc::invalid_argument);
  const double near_limit =
      static_cast<double>(std::numeric_limits<std::int64_t>::max()) /
      1'000'000'000.0;
  const double largest_valid_delay = std::nextafter(near_limit, 0.0);
  bool checked = false;
  bool huge_timer_scheduled = false;

  loop.queue_in_loop([&] {
    const double bad_delays[] = {
        -1.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        near_limit,
        1e10,
    };
    for (const double delay : bad_delays) {
      auto result = loop.run_after(delay, [] {});
      assert(!result);
      assert(result.error() == invalid);
    }

    const double bad_intervals[] = {
        0.0,
        -0.0,
        std::numeric_limits<double>::denorm_min(),
        -1.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        near_limit,
        1e10,
    };
    for (const double interval : bad_intervals) {
      auto result = loop.run_every(interval, [] {});
      assert(!result);
      assert(result.error() == invalid);
    }

    auto huge = loop.run_after(largest_valid_delay, [] {});
    huge_timer_scheduled = huge.has_value();
    if (huge) loop.cancel_operation(*huge);

    checked = true;
    loop.stop();
  });

  loop.run();

  assert(checked);
  assert(huge_timer_scheduled);
}

void test_timer_scheduling_requires_running_loop() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);

  const auto delayed = loop.run_after(0.01, [] {});
  assert(!delayed);
  assert(delayed.error() == not_permitted);

  const auto at = loop.run_at(std::chrono::steady_clock::now() + 1s, [] {});
  assert(!at);
  assert(at.error() == not_permitted);

  const auto system_at =
      loop.run_at(std::chrono::system_clock::now() + 1s, [] {});
  assert(!system_at);
  assert(system_at.error() == not_permitted);

  const auto periodic = loop.run_every(0.01, [] {});
  assert(!periodic);
  assert(periodic.error() == not_permitted);
}

void test_timer_scheduling_requires_owner_thread() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);
  bool delayed_rejected = false;
  bool at_rejected = false;
  bool system_at_rejected = false;
  bool periodic_rejected = false;

  std::thread worker([&] {
    const auto delayed = loop.run_after(0.1, [] {});
    delayed_rejected = !delayed && delayed.error() == not_permitted;

    const auto at = loop.run_at(std::chrono::steady_clock::now() + 1s, [] {});
    at_rejected = !at && at.error() == not_permitted;

    const auto system_at =
        loop.run_at(std::chrono::system_clock::now() + 1s, [] {});
    system_at_rejected = !system_at && system_at.error() == not_permitted;

    const auto periodic = loop.run_every(0.1, [] {});
    periodic_rejected = !periodic && periodic.error() == not_permitted;
  });
  worker.join();

  assert(delayed_rejected);
  assert(at_rejected);
  assert(system_at_rejected);
  assert(periodic_rejected);
}

void test_timer_exception_propagates_and_cleans_up() {
  knet::eventloop loop;
  int delayed_fired = 0;
  int fallback_fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto repeated = loop.run_every(
        0.01, [] { throw std::runtime_error("timer callback failure"); });
    auto delayed = loop.run_after(5.0, [&] { ++delayed_fired; });
    auto fallback = loop.run_after(0.25, [&] {
      ++fallback_fired;
      loop.stop();
    });
    scheduled =
        repeated.has_value() && delayed.has_value() && fallback.has_value();
  });

  bool caught = false;
  const auto start = std::chrono::steady_clock::now();
  try {
    loop.run();
  } catch (const std::runtime_error& error) {
    caught = true;
    assert(std::string_view(error.what()) == "timer callback failure");
  }
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(caught);
  assert(scheduled);
  assert(delayed_fired == 0);
  assert(fallback_fired == 0);
  assert(elapsed < kWakeupBudget);

  bool recovered = false;
  loop.queue_in_loop([&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  assert(recovered);
}

void test_queued_callbacks_are_discarded_on_destruction() {
  bool ran = false;
  {
    knet::eventloop loop;
    loop.queue_in_loop([&] { ran = true; });
    assert(!ran);
  }
  assert(!ran);
}

void test_multiple_eventloops_on_distinct_threads() {
  std::atomic<int> started{0};
  std::atomic<int> completed{0};

  const auto run_in_thread = [&] {
    knet::eventloop loop;
    const bool owner_thread = loop.thread_check();

    started.fetch_add(1, std::memory_order_acq_rel);
    while (started.load(std::memory_order_acquire) < 2) {
      std::this_thread::yield();
    }

    bool scheduled = false;
    loop.queue_in_loop([&] {
      auto result = loop.run_after(0.01, [&] { loop.stop(); });
      scheduled = result.has_value() && loop.thread_check();
    });
    loop.run();

    if (owner_thread && scheduled) {
      completed.fetch_add(1, std::memory_order_release);
    }
  };

  std::thread first(run_in_thread);
  std::thread second(run_in_thread);
  first.join();
  second.join();

  assert(completed.load(std::memory_order_acquire) == 2);
}

}  // namespace

int main() {
  test_single_eventloop_per_thread();
  test_thread_ownership_is_enforced();
  test_duplicate_run_is_rejected();
  test_stop_before_run_consumes_stop_request();
  test_running_and_stop_requested_queries();
  test_stop_from_other_thread_wakes_loop();
  test_queue_in_loop_preserves_fifo_order();
  test_queue_in_loop_from_callback_requeues();
  test_queue_in_loop_from_other_thread_wakes_loop();
  test_run_in_loop_dispatches_to_owner_thread();
  test_pending_callback_exception_propagates_and_recovers();
  test_attach_invokes_completion_callbacks();
  test_run_after_fires_once();
  test_run_after_from_pending_callback_fires_promptly();
  test_timeout_countdown_starts_on_submission();
  test_run_after_supports_zero_delay();
  test_run_at_fires_once();
  test_run_at_past_deadline_fires_immediately();
  test_run_at_deadline_is_absolute();
  test_run_at_rejects_negative_deadline();
  test_run_at_system_clock_fires_once();
  test_run_at_system_clock_past_deadline_fires_immediately();
  test_run_at_system_clock_rejects_negative_deadline();
  test_stop_cancels_pending_timers_and_loop_can_restart();
  test_cancel_run_after_keeps_loop_running();
  test_cancel_run_at_keeps_loop_running();
  test_run_every_repeats_and_stops_cleanly();
  test_cancel_run_every_before_first_tick();
  test_cancel_run_every_after_first_tick();
  test_cancel_run_after_from_other_thread();
  test_cancel_operation_ignores_unknown_and_completed_ids();
  test_invalid_timer_arguments();
  test_timer_scheduling_requires_running_loop();
  test_timer_scheduling_requires_owner_thread();
  test_timer_exception_propagates_and_cleans_up();
  test_queued_callbacks_are_discarded_on_destruction();
  test_multiple_eventloops_on_distinct_threads();
  return 0;
}
