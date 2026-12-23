#ifdef NDEBUG
#error "test_eventloop.cpp must be compiled with assertions enabled"
#endif

#include <unistd.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <future>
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

constexpr auto kCrossThreadDelay = 20ms;
constexpr auto kRunBudget = 3s;
constexpr auto kTimerShortDelay = 5ms;
constexpr auto kTimerLongDelay = 40ms;
constexpr auto kTimerStopDelay = 10ms;

void test_single_eventloop_per_thread() {
  const std::error_code already_exists(EALREADY, std::generic_category());

  {
    knet::eventloop loop;
    assert(loop.owner_thread_check());

    bool rejected = false;
    try {
      knet::eventloop second;
      (void)second;
    } catch (const std::system_error& error) {
      rejected = error.code() == already_exists;
    }
    assert(rejected);

    bool ran = false;
    loop.post([&] {
      ran = true;
      loop.stop();
    });
    loop.run();
    assert(ran);
  }

  knet::eventloop recreated;
  assert(recreated.owner_thread_check());
}

void test_thread_ownership_is_enforced() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);

  assert(loop.owner_thread_check());
  loop.owner_thread_assert();
  loop.owner_thread_require();
  loop.owner_thread_require(nullptr);
  loop.owner_thread_require("");
  loop.owner_thread_require("test owner");

  bool non_owner_thread_check = true;
  bool owner_thread_require_rejected = false;
  bool run_rejected = false;

  std::thread worker([&] {
    non_owner_thread_check = loop.owner_thread_check();

    const auto rejected_with = [&](const char* operation) {
      try {
        loop.owner_thread_require(operation);
      } catch (const std::system_error& error) {
        return error.code() == not_permitted;
      }
      return false;
    };
    owner_thread_require_rejected = rejected_with("test owner") &&
                                    rejected_with(nullptr) && rejected_with("");

    try {
      loop.run();
    } catch (const std::system_error& error) {
      run_rejected = error.code() == not_permitted;
    }
  });
  worker.join();

  assert(!non_owner_thread_check);
  assert(owner_thread_require_rejected);
  assert(run_rejected);

  bool loop_still_works = false;
  loop.post([&] {
    loop_still_works = true;
    loop.stop();
  });
  loop.run();
  assert(loop_still_works);
}

void test_duplicate_run_is_rejected() {
  knet::eventloop loop;
  bool rejected = false;

  loop.post([&] {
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
  loop.post([&] {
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
  loop.post([&] {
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

void test_stop_from_other_thread() {
  knet::eventloop loop;
  std::promise<void> entered_loop;
  auto entered = entered_loop.get_future();

  std::thread stopper([&, entered = std::move(entered)]() mutable {
    entered.wait();
    std::this_thread::sleep_for(kCrossThreadDelay);
    loop.stop();
  });

  loop.post([&] { entered_loop.set_value(); });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  stopper.join();

  assert(elapsed < kRunBudget);
}

void test_post_preserves_fifo_order() {
  knet::eventloop loop;
  std::vector<int> order;

  for (int i = 1; i <= 3; ++i) {
    loop.post([&, i] {
      order.push_back(i);
      if (i == 3) loop.stop();
    });
  }
  assert(order.empty());

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(elapsed < kRunBudget);
  assert((order == std::vector<int>{1, 2, 3}));
}

void test_post_from_callback_requeues() {
  knet::eventloop loop;
  std::vector<int> order;

  loop.post([&] {
    order.push_back(1);
    loop.post([&] {
      order.push_back(2);
      loop.post([&] {
        order.push_back(3);
        loop.stop();
      });
    });
  });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;

  assert(elapsed < kRunBudget);
  assert((order == std::vector<int>{1, 2, 3}));
}

void test_post_from_other_thread() {
  knet::eventloop loop;
  std::promise<void> loop_started;
  auto started = loop_started.get_future();
  std::atomic_bool worker_callback_ran{false};

  std::thread producer([&, started = std::move(started)]() mutable {
    started.wait();
    std::this_thread::sleep_for(kCrossThreadDelay);
    loop.post([&] {
      assert(loop.owner_thread_check());
      worker_callback_ran.store(true, std::memory_order_release);
      loop.stop();
    });
  });

  loop.post([&] { loop_started.set_value(); });

  const auto start = std::chrono::steady_clock::now();
  loop.run();
  const auto elapsed = std::chrono::steady_clock::now() - start;
  producer.join();

  assert(elapsed < kRunBudget);
  assert(worker_callback_ran.load(std::memory_order_acquire));
}

void test_dispatch_to_owner_thread() {
  knet::eventloop loop;
  bool immediate = false;

  loop.dispatch([&] {
    assert(loop.owner_thread_check());
    immediate = true;
  });
  assert(immediate);

  const auto owner_thread = std::this_thread::get_id();
  std::thread::id callback_thread{};
  bool queued = false;

  std::thread producer([&] {
    loop.dispatch([&] {
      assert(loop.owner_thread_check());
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

  loop.post([] { throw std::runtime_error("pending callback failure"); });
  loop.post([&] { second_pending_ran = true; });

  bool caught = false;
  try {
    loop.run();
  } catch (const std::runtime_error& error) {
    caught = true;
    assert(std::string_view(error.what()) == "pending callback failure");
  }

  assert(caught);
  assert(!second_pending_ran);

  loop.post([&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  assert(recovered);
}

void test_submit_invokes_completion() {
  knet::eventloop loop;
  bool callback_ran = false;
  knet::request_id id = 0;

  loop.post([&] {
    id = loop.submit([](struct io_uring_sqe* sqe) { io_uring_prep_nop(sqe); },
                     [&](int res, unsigned flags) {
                       assert(loop.owner_thread_check());
                       assert(res == 0);
                       assert((flags & IORING_CQE_F_MORE) == 0);
                       callback_ran = true;
                       loop.stop();
                     });
  });

  loop.run();

  assert(id >= 1000);
  assert(callback_ran);
}

void test_timer_owner_thread_is_enforced() {
  knet::eventloop loop;
  const auto not_permitted =
      std::make_error_code(std::errc::operation_not_permitted);
  std::atomic_bool rejected{false};

  std::thread worker([&] {
    const auto expect_rejected = [&](auto&& operation) {
      try {
        operation();
      } catch (const std::system_error& error) {
        return error.code() == not_permitted;
      }
      return false;
    };

    const bool all_rejected =
        expect_rejected(
            [&] { (void)loop.run_at(knet::timer_clock::now(), [] {}); }) &&
        expect_rejected([&] { (void)loop.run_after(0ns, [] {}); }) &&
        expect_rejected([&] { (void)loop.run_every(1ns, [] {}); }) &&
        expect_rejected([&] { loop.cancel_timer(knet::timer_id{}); });

    rejected.store(all_rejected, std::memory_order_release);
  });
  worker.join();

  assert(rejected.load(std::memory_order_acquire));
}

void test_timer_validation() {
  knet::eventloop loop;

  const auto expect_invalid_argument = [](auto&& operation) {
    bool rejected = false;
    try {
      operation();
    } catch (const std::invalid_argument&) {
      rejected = true;
    }
    assert(rejected);
  };

  expect_invalid_argument([&] { (void)loop.run_after(-1ns, [] {}); });
  expect_invalid_argument(
      [&] { (void)loop.run_after(std::chrono::nanoseconds::max(), [] {}); });
  expect_invalid_argument([&] { (void)loop.run_every(0ns, [] {}); });
  expect_invalid_argument([&] { (void)loop.run_every(-1ns, [] {}); });
  expect_invalid_argument(
      [&] { (void)loop.run_every(std::chrono::nanoseconds::max(), [] {}); });

  bool recovered = false;
  loop.run_after(1ms, [&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  assert(recovered);
}

void test_timer_after_and_at() {
  {
    knet::eventloop loop;
    std::vector<int> order;

    loop.run_after(kTimerLongDelay, [&] {
      assert(loop.owner_thread_check());
      order.push_back(1);
      loop.stop();
    });
    loop.run_after(kTimerShortDelay, [&] {
      assert(loop.owner_thread_check());
      order.push_back(0);
    });

    const auto start = std::chrono::steady_clock::now();
    loop.run();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    assert(elapsed < kRunBudget);
    assert((order == std::vector<int>{0, 1}));
  }

  {
    knet::eventloop loop;
    bool fired = false;

    loop.run_at(knet::timer_clock::now() - 1ms, [&] {
      assert(loop.owner_thread_check());
      fired = true;
      loop.stop();
    });

    const auto start = std::chrono::steady_clock::now();
    loop.run();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    assert(elapsed < kRunBudget);
    assert(fired);
  }
}

void test_timer_every_and_cancel() {
  {
    knet::eventloop loop;
    knet::timer_id repeating;
    int ticks = 0;

    repeating = loop.run_every(kTimerShortDelay, [&] {
      assert(loop.owner_thread_check());
      ++ticks;
      if (ticks == 2) {
        loop.cancel_timer(repeating);
        loop.run_after(kTimerStopDelay, [&] { loop.stop(); });
      }
    });

    const auto start = std::chrono::steady_clock::now();
    loop.run();
    const auto elapsed = std::chrono::steady_clock::now() - start;

    assert(elapsed < kRunBudget);
    assert(ticks == 2);
  }

  {
    knet::eventloop loop;
    bool fired = false;
    const auto id = loop.run_after(1s, [&] { fired = true; });

    loop.cancel_timer(id);
    assert(id.expired());

    loop.run_after(kTimerShortDelay, [&] { loop.stop(); });
    loop.run();
    assert(!fired);
  }
}

void test_timer_cleanup_on_stop_and_exception() {
  {
    knet::eventloop loop;
    bool fired = false;
    const auto id = loop.run_after(1s, [&] { fired = true; });

    loop.post([&] { loop.stop(); });
    loop.run();

    assert(!fired);
    assert(id.expired());
  }

  {
    knet::eventloop loop;
    bool fired = false;
    const auto id = loop.run_after(1s, [&] { fired = true; });

    loop.post([] { throw std::runtime_error("cleanup failure"); });

    bool caught = false;
    try {
      loop.run();
    } catch (const std::runtime_error& error) {
      caught = true;
      assert(std::string_view(error.what()) == "cleanup failure");
    }

    assert(caught);
    assert(!fired);
    assert(id.expired());

    bool recovered = false;
    loop.run_after(1ms, [&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    assert(recovered);
  }

  {
    knet::eventloop loop;
    bool later_fired = false;
    const auto later =
        loop.run_after(kTimerLongDelay, [&] { later_fired = true; });

    loop.run_after(1ms, [] { throw std::runtime_error("timer failure"); });

    bool caught = false;
    try {
      loop.run();
    } catch (const std::runtime_error& error) {
      caught = true;
      assert(std::string_view(error.what()) == "timer failure");
    }

    assert(caught);
    assert(!later_fired);
    assert(later.expired());
  }

  {
    knet::eventloop loop;
    loop.stop();

    bool fired = false;
    const auto id = loop.run_after(1s, [&] { fired = true; });
    loop.run();

    assert(!fired);
    assert(id.expired());
  }
}

void test_timer_scheduling_rejected_during_cleanup() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    char byte = 0;
    bool rejected = false;

    loop.post([&] {
      loop.submit(
          [&](struct io_uring_sqe* sqe) {
            io_uring_prep_read(sqe, fds[0], &byte, sizeof(byte), 0);
          },
          [&](int res, unsigned /*flags*/) {
            assert(res == -ECANCELED);

            const auto expect_rejected = [&](auto&& operation) {
              try {
                operation();
              } catch (const std::system_error& error) {
                return error.code() ==
                       std::make_error_code(std::errc::operation_canceled);
              }
              return false;
            };

            rejected =
                expect_rejected([&] {
                  (void)loop.run_at(knet::timer_clock::now(), [] {});
                }) &&
                expect_rejected([&] { (void)loop.run_after(0ns, [] {}); }) &&
                expect_rejected([&] { (void)loop.run_every(1ns, [] {}); });
          });
      loop.stop();
    });

    loop.run();
    assert(rejected);

    bool recovered = false;
    loop.run_after(1ms, [&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    assert(recovered);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

void test_queued_callbacks_are_discarded_on_destruction() {
  bool ran = false;
  {
    knet::eventloop loop;
    loop.post([&] { ran = true; });
    assert(!ran);
  }
  assert(!ran);
}

void test_multiple_eventloops_on_distinct_threads() {
  std::atomic<int> started{0};
  std::atomic<int> completed{0};

  const auto run_in_thread = [&] {
    knet::eventloop loop;
    const bool owner_thread = loop.owner_thread_check();

    started.fetch_add(1, std::memory_order_acq_rel);
    while (started.load(std::memory_order_acquire) < 2) {
      std::this_thread::yield();
    }

    bool queued = false;
    loop.post([&] {
      queued = loop.owner_thread_check();
      loop.stop();
    });
    loop.run();

    if (owner_thread && queued) {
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
  test_stop_from_other_thread();
  test_post_preserves_fifo_order();
  test_post_from_callback_requeues();
  test_post_from_other_thread();
  test_dispatch_to_owner_thread();
  test_pending_callback_exception_propagates_and_recovers();
  test_submit_invokes_completion();
  test_timer_owner_thread_is_enforced();
  test_timer_validation();
  test_timer_after_and_at();
  test_timer_every_and_cancel();
  test_timer_cleanup_on_stop_and_exception();
  test_timer_scheduling_rejected_during_cleanup();
  test_queued_callbacks_are_discarded_on_destruction();
  test_multiple_eventloops_on_distinct_threads();
  return 0;
}
