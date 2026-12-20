#ifdef NDEBUG
#error "test_eventloop.cpp must be compiled with assertions enabled"
#endif

#include <cassert>
#include <chrono>
#include <cstdint>
#include <future>
#include <limits>
#include <system_error>
#include <thread>

#include "knet/eventloop.h"

namespace {

void test_run_after_fires_once() {
  knet::eventloop loop;
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto result = loop.run_after(0.01, [&] {
      ++fired;
      loop.stop();
    });
    scheduled = result.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired == 1);
}

void test_stop_cancels_pending_timer_cleanly() {
  knet::eventloop loop;
  int delayed_fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto delayed = loop.run_after(5.0, [&] { ++delayed_fired; });
    auto stopper = loop.run_after(0.02, [&] { loop.stop(); });
    scheduled = delayed.has_value() && stopper.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(delayed_fired == 0);
}

void test_cancel_run_after_keeps_loop_running() {
  knet::eventloop loop;
  int canceled_fired = 0;
  int followup_fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto canceled = loop.run_after(0.1, [&] { ++canceled_fired; });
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
      ++fired;
      if (fired >= 3) loop.stop();
    });
    scheduled = result.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired >= 3);
}

void test_cancel_run_every_stops_callbacks() {
  knet::eventloop loop;
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto periodic = loop.run_every(0.1, [&] { ++fired; });
    assert(periodic.has_value());
    loop.cancel_operation(*periodic);
    auto stopper = loop.run_after(0.2, [&] { loop.stop(); });
    scheduled = stopper.has_value();
  });

  loop.run();

  assert(scheduled);
  assert(fired == 0);
}

void test_cancel_run_after_from_other_thread() {
  knet::eventloop loop;
  std::promise<std::uint64_t> timer_id_promise;
  auto timer_id_future = timer_id_promise.get_future();
  int fired = 0;
  bool scheduled = false;

  loop.queue_in_loop([&] {
    auto canceled = loop.run_after(0.2, [&] { ++fired; });
    auto stopper = loop.run_after(0.5, [&] { loop.stop(); });
    scheduled = canceled.has_value() && stopper.has_value();
    timer_id_promise.set_value(canceled ? *canceled : 0);
  });

  std::thread canceller([&] {
    const std::uint64_t timer_id = timer_id_future.get();
    if (timer_id == 0) return;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
    loop.cancel_operation(timer_id);
  });

  loop.run();
  canceller.join();

  assert(scheduled);
  assert(fired == 0);
}

void test_invalid_timer_arguments() {
  knet::eventloop loop;
  const auto invalid = std::make_error_code(std::errc::invalid_argument);
  bool checked = false;

  loop.queue_in_loop([&] {
    const double bad_delays[] = {
        -1.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        -std::numeric_limits<double>::infinity(),
        1e10,
    };
    for (const double delay : bad_delays) {
      auto result = loop.run_after(delay, [] {});
      assert(!result);
      assert(result.error() == invalid);
    }

    const double bad_intervals[] = {
        0.0,
        1e-12,
        -1.0,
        std::numeric_limits<double>::quiet_NaN(),
        std::numeric_limits<double>::infinity(),
        1e10,
    };
    for (const double interval : bad_intervals) {
      auto result = loop.run_every(interval, [] {});
      assert(!result);
      assert(result.error() == invalid);
    }

    checked = true;
    loop.stop();
  });

  loop.run();

  assert(checked);
}

void test_timer_scheduling_requires_owner_thread() {
  knet::eventloop loop;
  std::error_code error;

  std::thread worker([&] {
    auto result = loop.run_after(0.1, [] {});
    if (!result) error = result.error();
  });
  worker.join();

  assert(error == std::make_error_code(std::errc::operation_not_permitted));
}

}  // namespace

int main() {
  test_run_after_fires_once();
  test_stop_cancels_pending_timer_cleanly();
  test_cancel_run_after_keeps_loop_running();
  test_run_every_repeats_and_stops_cleanly();
  test_cancel_run_every_stops_callbacks();
  test_cancel_run_after_from_other_thread();
  test_invalid_timer_arguments();
  test_timer_scheduling_requires_owner_thread();
  return 0;
}
