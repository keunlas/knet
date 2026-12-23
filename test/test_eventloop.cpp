#ifdef NDEBUG
#error "test_eventloop.cpp must be compiled with assertions enabled"
#endif

#include <liburing.h>

#include <atomic>
#include <cassert>
#include <cerrno>
#include <chrono>
#include <cstdint>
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

template <typename T>
concept has_public_wakeup = requires(T& loop) { loop.wakeup(); };

static_assert(!has_public_wakeup<knet::eventloop>);

constexpr auto kCrossThreadWakeDelay = 20ms;
constexpr auto kWakeupBudget = 3s;

void test_single_eventloop_per_thread() {
  const std::error_code already_exists(EALREADY, std::system_category());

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
    loop.queue_in_loop([&] {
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
  assert(loop.get_sqe() == nullptr);

  bool non_owner_thread_check = true;
  bool owner_thread_require_rejected = false;
  bool run_rejected = false;
  bool get_sqe_rejected = false;
  bool attach_rejected = false;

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
  assert(owner_thread_require_rejected);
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
      assert(loop.owner_thread_check());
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
    assert(loop.owner_thread_check());
    immediate = true;
  });
  assert(immediate);

  const auto owner_thread = std::this_thread::get_id();
  std::thread::id callback_thread{};
  bool queued = false;

  std::thread producer([&] {
    loop.run_in_loop([&] {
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
      callback_thread_ok = callback_thread_ok && loop.owner_thread_check();
      ++completed;
    });

    auto* second_sqe = loop.get_sqe();
    assert(second_sqe != nullptr);
    io_uring_prep_nop(second_sqe);
    second_id = loop.attach(second_sqe, [&](int res, unsigned flags) {
      assert(res == 0);
      assert((flags & IORING_CQE_F_MORE) == 0);
      callback_thread_ok = callback_thread_ok && loop.owner_thread_check();
      ++completed;
      if (completed == 2) loop.stop();
    });
  });

  loop.run();

  assert(first_id != second_id);
  assert(completed == 2);
  assert(callback_thread_ok);
}

void test_cancel_operation_ignores_unknown_id() {
  knet::eventloop loop;
  bool completed = false;

  loop.queue_in_loop([&] {
    loop.cancel_operation(1);
    loop.queue_in_loop([&] {
      completed = true;
      loop.stop();
    });
  });

  loop.run();
  assert(completed);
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
    const bool owner_thread = loop.owner_thread_check();

    started.fetch_add(1, std::memory_order_acq_rel);
    while (started.load(std::memory_order_acquire) < 2) {
      std::this_thread::yield();
    }

    bool queued = false;
    loop.queue_in_loop([&] {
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
  test_stop_from_other_thread_wakes_loop();
  test_queue_in_loop_preserves_fifo_order();
  test_queue_in_loop_from_callback_requeues();
  test_queue_in_loop_from_other_thread_wakes_loop();
  test_run_in_loop_dispatches_to_owner_thread();
  test_pending_callback_exception_propagates_and_recovers();
  test_attach_invokes_completion_callbacks();
  test_cancel_operation_ignores_unknown_id();
  test_queued_callbacks_are_discarded_on_destruction();
  test_multiple_eventloops_on_distinct_threads();
  return 0;
}
