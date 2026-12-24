#include <fcntl.h>
#include <liburing.h>
#include <poll.h>
#include <sys/eventfd.h>
#include <unistd.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <exception>
#include <latch>
#include <stdexcept>
#include <string>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "knet/eventloop.h"
#include "test_support.h"

namespace {

using namespace std::chrono_literals;

static_assert(!std::is_copy_constructible_v<knet::eventloop>);
static_assert(!std::is_copy_assignable_v<knet::eventloop>);
static_assert(!std::is_move_constructible_v<knet::eventloop>);
static_assert(!std::is_move_assignable_v<knet::eventloop>);

const std::error_code kAlreadyExists =
    std::error_code(EALREADY, std::generic_category());
const std::error_code kOperationNotPermitted =
    std::make_error_code(std::errc::operation_not_permitted);
const std::error_code kOperationCanceled =
    std::make_error_code(std::errc::operation_canceled);

class unique_fd {
 public:
  explicit unique_fd(int descriptor) noexcept : descriptor_(descriptor) {}

  ~unique_fd() {
    if (descriptor_ >= 0) {
      ::close(descriptor_);
    }
  }

  unique_fd(const unique_fd&) = delete;
  unique_fd& operator=(const unique_fd&) = delete;

  int get() const noexcept { return descriptor_; }

 private:
  int descriptor_;
};

struct pipe_pair {
  unique_fd read;
  unique_fd write;
};

pipe_pair make_pipe() {
  int descriptors[2]{};
  REQUIRE_EQ(::pipe2(descriptors, O_CLOEXEC), 0);
  return {unique_fd(descriptors[0]), unique_fd(descriptors[1])};
}

void test_construct_ownership_and_thread_isolation() {
  {
    knet::eventloop loop;
    REQUIRE(loop.owner_thread_check());
    REQUIRE_FALSE(loop.is_running());
    REQUIRE_FALSE(loop.is_stop_requested());

    loop.owner_thread_require();
    loop.owner_thread_require(nullptr);
    loop.owner_thread_require("");
    loop.owner_thread_require("allowed owner operation");

    REQUIRE_SYSTEM_ERROR(([] {
                           knet::eventloop duplicate;
                           (void)duplicate;
                         }()),
                         kAlreadyExists);

    std::exception_ptr worker_error;
    std::thread worker([&] {
      try {
        REQUIRE_FALSE(loop.owner_thread_check());

        bool message_included = false;
        try {
          loop.owner_thread_require("worker operation");
        } catch (const std::system_error& error) {
          REQUIRE_EQ(error.code(), kOperationNotPermitted);
          message_included =
              std::string_view(error.what()).find("worker operation") !=
              std::string_view::npos;
        }
        REQUIRE(message_included);

        REQUIRE_SYSTEM_ERROR(loop.owner_thread_require(nullptr),
                             kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR(loop.run(), kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR(
            (loop.submit([](io_uring_sqe* sqe) { ::io_uring_prep_nop(sqe); },
                         {})),
            kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR(loop.cancel(1000), kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR(
            (loop.run_at(knet::eventloop::timer_clock::now(), [] {})),
            kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR((loop.run_after(0ns, [] {})),
                             kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR((loop.run_every(1ns, [] {})),
                             kOperationNotPermitted);
        REQUIRE_SYSTEM_ERROR(loop.cancel_timer(knet::eventloop::timer_id{}),
                             kOperationNotPermitted);
      } catch (...) {
        worker_error = std::current_exception();
      }
    });
    worker.join();
    if (worker_error) {
      std::rethrow_exception(worker_error);
    }

    bool recovered = false;
    loop.post([&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    REQUIRE(recovered);
  }

  {
    knet::eventloop replacement;
    REQUIRE(replacement.owner_thread_check());
  }
}

void test_multiple_eventloops_on_distinct_threads() {
  constexpr int thread_count = 3;
  std::latch ready(thread_count);
  std::latch start(1);
  std::atomic<int> completed{0};

  auto thread_body = [&] {
    knet::eventloop loop;
    const bool owner = loop.owner_thread_check();
    ready.count_down();
    start.wait();

    bool callback_ok = false;
    loop.post([&] {
      callback_ok = owner && loop.owner_thread_check();
      loop.stop();
    });
    loop.run();
    if (callback_ok) {
      completed.fetch_add(1, std::memory_order_release);
    }
  };

  std::vector<std::thread> threads;
  for (int i = 0; i < thread_count; ++i) {
    threads.emplace_back(thread_body);
  }
  ready.wait();
  start.count_down();
  for (auto& thread : threads) {
    thread.join();
  }

  REQUIRE_EQ(completed.load(std::memory_order_acquire), thread_count);
}

void test_stop_and_run_lifecycle() {
  {
    knet::eventloop loop;
    bool ran = false;

    loop.stop();
    REQUIRE(loop.is_stop_requested());
    loop.post([&] {
      ran = true;
      loop.stop();
    });

    loop.run();
    REQUIRE_FALSE(ran);
    REQUIRE_FALSE(loop.is_running());
    REQUIRE_FALSE(loop.is_stop_requested());

    loop.run();
    REQUIRE(ran);
    REQUIRE_FALSE(loop.is_running());
    REQUIRE_FALSE(loop.is_stop_requested());
  }

  {
    knet::eventloop loop;
    bool running_in_callback = false;
    bool stop_not_yet_requested = false;

    loop.post([&] {
      running_in_callback = loop.is_running();
      stop_not_yet_requested = !loop.is_stop_requested();
      loop.stop();
    });
    loop.run();

    REQUIRE(running_in_callback);
    REQUIRE(stop_not_yet_requested);
    REQUIRE_FALSE(loop.is_running());
  }

  {
    knet::eventloop loop;
    std::latch callback_entered(1);
    std::atomic<bool> observed_running{false};

    loop.post([&] { callback_entered.count_down(); });
    std::thread stopper([&] {
      callback_entered.wait();
      observed_running.store(loop.is_running(), std::memory_order_release);
      loop.stop();
      loop.stop();
    });

    loop.run();
    stopper.join();

    REQUIRE(observed_running.load(std::memory_order_acquire));
    REQUIRE_FALSE(loop.is_running());

    loop.stop();
    loop.stop();
    loop.run();
    REQUIRE_FALSE(loop.is_running());
    REQUIRE_FALSE(loop.is_stop_requested());
  }
}

void test_post_queue_semantics() {
  {
    knet::eventloop loop;
    std::vector<int> order;

    loop.post([&] {
      order.push_back(0);
      loop.post([&] {
        order.push_back(3);
        loop.stop();
      });
    });
    loop.post([&] { order.push_back(1); });
    loop.post([&] { order.push_back(2); });

    loop.run();
    REQUIRE_EQ(order.size(), 4U);
    REQUIRE_EQ(order[0], 0);
    REQUIRE_EQ(order[1], 1);
    REQUIRE_EQ(order[2], 2);
    REQUIRE_EQ(order[3], 3);
  }

  {
    knet::eventloop loop;
    bool retained_ran = false;

    loop.post([&] {
      loop.post([&] {
        retained_ran = true;
        loop.stop();
      });
      loop.stop();
    });
    loop.run();
    REQUIRE_FALSE(retained_ran);

    loop.run();
    REQUIRE(retained_ran);
  }

  {
    knet::eventloop loop;
    constexpr int producer_count = 4;
    constexpr int callbacks_per_producer = 100;
    std::atomic<int> executed{0};
    std::atomic<bool> wrong_thread{false};

    std::vector<std::thread> producers;
    for (int producer = 0; producer < producer_count; ++producer) {
      producers.emplace_back([&] {
        for (int i = 0; i < callbacks_per_producer; ++i) {
          loop.post([&] {
            if (!loop.owner_thread_check()) {
              wrong_thread.store(true, std::memory_order_release);
            }
            executed.fetch_add(1, std::memory_order_relaxed);
          });
        }
      });
    }
    for (auto& producer : producers) {
      producer.join();
    }

    loop.post([&] { loop.stop(); });
    loop.run();

    REQUIRE_FALSE(wrong_thread.load(std::memory_order_acquire));
    REQUIRE_EQ(executed.load(std::memory_order_acquire),
               producer_count * callbacks_per_producer);
  }

  {
    knet::eventloop loop;
    std::latch entered_run(1);
    bool woke_from_post = false;

    loop.post([&] { entered_run.count_down(); });
    std::thread producer([&] {
      entered_run.wait();
      std::this_thread::sleep_for(20ms);
      loop.post([&] {
        woke_from_post = true;
        loop.stop();
      });
    });

    loop.run();
    producer.join();
    REQUIRE(woke_from_post);
  }
}

void test_dispatch_semantics() {
  knet::eventloop loop;
  bool immediate = false;

  loop.dispatch([&] {
    REQUIRE(loop.owner_thread_check());
    immediate = true;
  });
  REQUIRE(immediate);

  bool owner_exception_propagated = false;
  try {
    loop.dispatch([] { throw std::runtime_error("owner dispatch failure"); });
  } catch (const std::runtime_error& error) {
    owner_exception_propagated =
        std::string_view(error.what()) == "owner dispatch failure";
  }
  REQUIRE(owner_exception_propagated);

  const auto owner_id = std::this_thread::get_id();
  std::thread::id callback_thread{};
  bool queued_callback_ran = false;
  std::thread producer([&] {
    loop.dispatch([&] {
      callback_thread = std::this_thread::get_id();
      queued_callback_ran = true;
      loop.stop();
    });
  });
  producer.join();
  REQUIRE_FALSE(queued_callback_ran);

  loop.run();
  REQUIRE(queued_callback_ran);
  REQUIRE_EQ(callback_thread, owner_id);

  std::thread failing_producer([&] {
    loop.dispatch([] { throw std::logic_error("queued dispatch failure"); });
  });
  failing_producer.join();

  bool queued_exception_propagated = false;
  try {
    loop.run();
  } catch (const std::logic_error& error) {
    queued_exception_propagated =
        std::string_view(error.what()) == "queued dispatch failure";
  }
  REQUIRE(queued_exception_propagated);

  bool recovered = false;
  loop.post([&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  REQUIRE(recovered);
}

void test_reentrant_run_is_rejected() {
  knet::eventloop loop;
  bool reentrant_rejected = false;

  loop.post([&] {
    try {
      loop.run();
    } catch (const std::system_error& error) {
      reentrant_rejected = error.code() == kAlreadyExists;
    }
    loop.stop();
  });
  loop.run();
  REQUIRE(reentrant_rejected);
}

void test_posted_callback_exception_preserves_queued_work() {
  knet::eventloop loop;
  bool second_in_batch_ran = false;
  bool retained_ran = false;
  bool later_timer_ran = false;
  const auto later_timer = loop.run_after(1s, [&] { later_timer_ran = true; });

  loop.post([&] {
    loop.post([&] {
      retained_ran = true;
      loop.stop();
    });
    throw std::runtime_error("posted callback failure");
  });
  loop.post([&] { second_in_batch_ran = true; });

  bool caught = false;
  try {
    loop.run();
  } catch (const std::runtime_error& error) {
    caught = std::string_view(error.what()) == "posted callback failure";
  }
  REQUIRE(caught);
  REQUIRE_FALSE(second_in_batch_ran);
  REQUIRE_FALSE(retained_ran);
  REQUIRE_FALSE(later_timer_ran);
  REQUIRE(later_timer.expired());
  REQUIRE_FALSE(loop.is_running());

  loop.run();
  REQUIRE(retained_ran);
  REQUIRE_FALSE(second_in_batch_ran);
  REQUIRE_FALSE(later_timer_ran);
}

void test_completion_callback_exception_propagates() {
  knet::eventloop loop;
  loop.post([&] {
    loop.submit([](io_uring_sqe* sqe) { ::io_uring_prep_nop(sqe); },
                [](int result, unsigned /*flags*/) {
                  REQUIRE_EQ(result, 0);
                  throw std::invalid_argument("completion callback failure");
                });
  });

  bool caught = false;
  try {
    loop.run();
  } catch (const std::invalid_argument& error) {
    caught = std::string_view(error.what()) == "completion callback failure";
  }
  REQUIRE(caught);

  bool recovered = false;
  loop.post([&] {
    recovered = true;
    loop.stop();
  });
  loop.run();
  REQUIRE(recovered);
}

void test_submit_completion_and_cancel() {
  {
    knet::eventloop loop;
    bool prepare_called = false;
    bool completion_called = false;
    knet::eventloop::request_id request = 0;

    request = loop.submit(
        [&](io_uring_sqe* sqe) {
          prepare_called = true;
          ::io_uring_prep_nop(sqe);
        },
        [&](int result, unsigned flags) {
          completion_called = true;
          REQUIRE(loop.owner_thread_check());
          REQUIRE_EQ(result, 0);
          REQUIRE_EQ(flags & IORING_CQE_F_MORE, 0U);
          loop.stop();
        });
    REQUIRE(prepare_called);
    REQUIRE(request >= 1000);

    loop.run();
    REQUIRE(completion_called);
  }

  {
    knet::eventloop loop;
    auto first_pipe = make_pipe();
    auto second_pipe = make_pipe();
    char first_value = 'a';
    char second_value = 'b';
    std::atomic<int> completions{0};
    std::vector<knet::eventloop::request_id> requests;

    requests.push_back(loop.submit(
        [&](io_uring_sqe* sqe) {
          ::io_uring_prep_read(sqe, first_pipe.read.get(), &first_value,
                               sizeof(first_value), 0);
        },
        [&](int result, unsigned /*flags*/) {
          REQUIRE_EQ(result, 1);
          if (completions.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
            loop.stop();
          }
        }));
    requests.push_back(loop.submit(
        [&](io_uring_sqe* sqe) {
          ::io_uring_prep_read(sqe, second_pipe.read.get(), &second_value,
                               sizeof(second_value), 0);
        },
        [&](int result, unsigned /*flags*/) {
          REQUIRE_EQ(result, 1);
          if (completions.fetch_add(1, std::memory_order_acq_rel) + 1 == 2) {
            loop.stop();
          }
        }));
    REQUIRE_NE(requests[0], requests[1]);

    const char first_input = 'x';
    const char second_input = 'y';
    REQUIRE_EQ(
        ::write(first_pipe.write.get(), &first_input, sizeof(first_input)), 1);
    REQUIRE_EQ(
        ::write(second_pipe.write.get(), &second_input, sizeof(second_input)),
        1);

    loop.run();
    REQUIRE_EQ(completions.load(std::memory_order_acquire), 2);
    REQUIRE_EQ(first_value, first_input);
    REQUIRE_EQ(second_value, second_input);
  }

  {
    knet::eventloop loop;
    auto pipe = make_pipe();
    char byte = 0;
    bool canceled = false;

    const auto request = loop.submit(
        [&](io_uring_sqe* sqe) {
          ::io_uring_prep_read(sqe, pipe.read.get(), &byte, sizeof(byte), 0);
        },
        [&](int result, unsigned /*flags*/) {
          canceled = result == -ECANCELED;
          loop.stop();
        });
    loop.cancel(request);
    loop.cancel(0);
    loop.cancel(999);
    loop.cancel(987654321);

    loop.run();
    REQUIRE(canceled);
  }

  {
    knet::eventloop loop;
    REQUIRE_THROWS_AS((loop.submit(knet::eventloop::prepare_fn{},
                                   knet::eventloop::complete_fn{})),
                      std::invalid_argument);

    bool recovered = false;
    loop.post([&] {
      loop.submit([](io_uring_sqe* sqe) { ::io_uring_prep_nop(sqe); },
                  knet::eventloop::complete_fn{});
      recovered = true;
      loop.stop();
    });
    loop.run();
    REQUIRE(recovered);
  }
}

void test_cleanup_cancels_io_and_rejects_new_work() {
  {
    knet::eventloop loop;
    auto pipe = make_pipe();
    char byte = 0;
    bool completion_ran = false;
    bool all_rejected = false;
    bool submit_rejected = false;
    bool run_at_rejected = false;
    bool run_after_rejected = false;
    bool run_every_rejected = false;

    loop.post([&] {
      loop.submit(
          [&](io_uring_sqe* sqe) {
            ::io_uring_prep_read(sqe, pipe.read.get(), &byte, sizeof(byte), 0);
          },
          [&](int result, unsigned /*flags*/) {
            completion_ran = true;
            REQUIRE_EQ(result, -ECANCELED);

            const auto rejected = [](auto&& operation) {
              try {
                std::forward<decltype(operation)>(operation)();
              } catch (const std::system_error& error) {
                return error.code() == kOperationCanceled;
              }
              return false;
            };

            submit_rejected = rejected([&] {
              loop.submit([](io_uring_sqe* sqe) { ::io_uring_prep_nop(sqe); },
                          {});
            });
            run_at_rejected = rejected([&] {
              (void)loop.run_at(knet::eventloop::timer_clock::now(), [] {});
            });
            run_after_rejected =
                rejected([&] { (void)loop.run_after(0ns, [] {}); });
            run_every_rejected =
                rejected([&] { (void)loop.run_every(1ns, [] {}); });
            all_rejected = submit_rejected && run_at_rejected &&
                           run_after_rejected && run_every_rejected;
          });
      loop.stop();
    });

    loop.run();
    REQUIRE(completion_ran);
    REQUIRE(all_rejected);

    bool recovered = false;
    loop.post([&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    REQUIRE(recovered);
  }

  {
    knet::eventloop loop;
    auto pipe = make_pipe();
    char byte = 0;

    loop.post([&] {
      loop.submit(
          [&](io_uring_sqe* sqe) {
            ::io_uring_prep_read(sqe, pipe.read.get(), &byte, sizeof(byte), 0);
          },
          {});
      loop.stop();
    });
    loop.run();
    REQUIRE_FALSE(loop.is_running());
  }
}

void test_cross_thread_stop_cancels_pending_io() {
  knet::eventloop loop;
  auto pipe = make_pipe();
  char byte = 0;
  std::latch started(1);
  bool canceled = false;

  loop.submit(
      [&](io_uring_sqe* sqe) {
        ::io_uring_prep_read(sqe, pipe.read.get(), &byte, sizeof(byte), 0);
      },
      [&](int result, unsigned /*flags*/) { canceled = result == -ECANCELED; });
  loop.run_after(20ms, [&] { started.count_down(); });

  std::thread stopper([&] {
    started.wait();
    loop.stop();
  });
  loop.run();
  stopper.join();

  REQUIRE(canceled);
  REQUIRE_FALSE(loop.is_running());
}

void test_multishot_request_is_retained_until_canceled() {
  knet::eventloop loop;
  unique_fd event_descriptor(::eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK));
  REQUIRE(event_descriptor.get() >= 0);

  int completions = 0;
  bool saw_more = false;
  bool canceled = false;
  bool timed_out = false;
  knet::eventloop::request_id request = 0;

  request = loop.submit(
      [&](io_uring_sqe* sqe) {
        ::io_uring_prep_poll_multishot(sqe, event_descriptor.get(), POLLIN);
      },
      [&](int result, unsigned flags) {
        ++completions;
        if (result >= 0) {
          saw_more = saw_more || ((flags & IORING_CQE_F_MORE) != 0);
          std::uint64_t value = 0;
          REQUIRE_EQ(::eventfd_read(event_descriptor.get(), &value), 0);
          if (completions == 1) {
            REQUIRE_EQ(::eventfd_write(event_descriptor.get(), 1), 0);
          } else {
            loop.cancel(request);
          }
        } else if (result == -ECANCELED) {
          canceled = true;
          loop.stop();
        }
      });

  loop.run_after(2s, [&] {
    timed_out = true;
    loop.cancel(request);
    loop.stop();
  });
  REQUIRE_EQ(::eventfd_write(event_descriptor.get(), 1), 0);

  loop.run();
  REQUIRE_FALSE(timed_out);
  REQUIRE(saw_more);
  REQUIRE(canceled);
  REQUIRE(completions >= 3);
}

void test_timer_validation_ordering_and_cancel() {
  {
    knet::eventloop loop;
    const auto invalid = [&](auto&& operation) {
      REQUIRE_THROWS_AS(std::forward<decltype(operation)>(operation)(),
                        std::invalid_argument);
    };

    invalid([&] { return loop.run_after(-1ns, [] {}); });
    invalid(
        [&] { return loop.run_after(std::chrono::nanoseconds::max(), [] {}); });
    invalid([&] { return loop.run_every(0ns, [] {}); });
    invalid([&] { return loop.run_every(-1ns, [] {}); });
    invalid(
        [&] { return loop.run_every(std::chrono::nanoseconds::max(), [] {}); });

    bool recovered = false;
    loop.run_after(1ms, [&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    REQUIRE(recovered);
  }

  {
    knet::eventloop loop;
    std::vector<int> order;
    const auto start = std::chrono::steady_clock::now();

    loop.run_after(80ms, [&] {
      REQUIRE(loop.owner_thread_check());
      order.push_back(1);
      loop.stop();
    });
    loop.run_after(20ms, [&] {
      REQUIRE(loop.owner_thread_check());
      order.push_back(0);
    });

    loop.run();
    const auto elapsed = std::chrono::steady_clock::now() - start;
    REQUIRE_EQ(order.size(), 2U);
    REQUIRE_EQ(order[0], 0);
    REQUIRE_EQ(order[1], 1);
    REQUIRE(elapsed >= 10ms);
    REQUIRE(elapsed < 2s);
  }

  {
    knet::eventloop loop;
    bool fired = false;
    loop.run_at(knet::eventloop::timer_clock::now() - 1ms, [&] {
      fired = true;
      loop.stop();
    });
    const auto start = std::chrono::steady_clock::now();
    loop.run();
    REQUIRE(fired);
    REQUIRE(std::chrono::steady_clock::now() - start < 2s);
  }

  {
    knet::eventloop loop;
    bool canceled_timer_fired = false;
    bool later_timer_fired = false;

    const auto canceled_timer =
        loop.run_after(20ms, [&] { canceled_timer_fired = true; });
    const auto later_timer = loop.run_after(40ms, [&] {
      later_timer_fired = true;
      loop.stop();
    });
    loop.cancel_timer(canceled_timer);
    REQUIRE(canceled_timer.expired());

    loop.run();
    REQUIRE_FALSE(canceled_timer_fired);
    REQUIRE(later_timer_fired);
    REQUIRE(later_timer.expired());
  }

  {
    knet::eventloop loop;
    int ticks = 0;
    knet::eventloop::timer_id repeating;

    repeating = loop.run_every(15ms, [&] {
      ++ticks;
      if (ticks == 3) {
        loop.cancel_timer(repeating);
        loop.stop();
      }
    });

    loop.run();
    REQUIRE_EQ(ticks, 3);
    REQUIRE(repeating.expired());
  }
}

void test_timers_skip_missed_periods_and_cleanup() {
  {
    knet::eventloop loop;
    std::vector<std::chrono::steady_clock::time_point> fired_at;

    loop.run_every(200ms, [&] {
      fired_at.push_back(std::chrono::steady_clock::now());
      if (fired_at.size() == 2) {
        loop.stop();
      }
    });
    loop.post([] { std::this_thread::sleep_for(500ms); });

    loop.run();
    REQUIRE_EQ(fired_at.size(), 2U);
    REQUIRE(fired_at[1] - fired_at[0] >= 25ms);
  }

  {
    knet::eventloop loop;
    bool fired = false;
    const auto timer = loop.run_after(1s, [&] { fired = true; });

    loop.post([&] { loop.stop(); });
    loop.run();
    REQUIRE_FALSE(fired);
    REQUIRE(timer.expired());
  }

  {
    knet::eventloop loop;
    bool later_fired = false;
    const auto later = loop.run_after(1s, [&] { later_fired = true; });
    loop.run_after(10ms, [] { throw std::runtime_error("timer failure"); });

    bool caught = false;
    try {
      loop.run();
    } catch (const std::runtime_error& error) {
      caught = std::string_view(error.what()) == "timer failure";
    }
    REQUIRE(caught);
    REQUIRE_FALSE(later_fired);
    REQUIRE(later.expired());

    bool recovered = false;
    loop.run_after(1ms, [&] {
      recovered = true;
      loop.stop();
    });
    loop.run();
    REQUIRE(recovered);
  }
}

void test_destruction_discards_queued_callbacks() {
  bool ran = false;
  {
    knet::eventloop loop;
    loop.post([&] { ran = true; });
    REQUIRE_FALSE(ran);
  }
  REQUIRE_FALSE(ran);
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"construction, ownership, and thread isolation",
       test_construct_ownership_and_thread_isolation},
      {"multiple event loops on distinct threads",
       test_multiple_eventloops_on_distinct_threads},
      {"stop and run lifecycle", test_stop_and_run_lifecycle},
      {"post queue semantics", test_post_queue_semantics},
      {"dispatch semantics", test_dispatch_semantics},
      {"reentrant run is rejected", test_reentrant_run_is_rejected},
      {"posted callback exception preserves queued work",
       test_posted_callback_exception_preserves_queued_work},
      {"completion callback exception propagates",
       test_completion_callback_exception_propagates},
      {"submit completion and cancellation", test_submit_completion_and_cancel},
      {"cleanup cancels I/O and rejects new work",
       test_cleanup_cancels_io_and_rejects_new_work},
      {"cross-thread stop cancels pending I/O",
       test_cross_thread_stop_cancels_pending_io},
      {"multishot request retention and cancellation",
       test_multishot_request_is_retained_until_canceled},
      {"timer validation, ordering, and cancellation",
       test_timer_validation_ordering_and_cancel},
      {"timer missed periods and cleanup",
       test_timers_skip_missed_periods_and_cleanup},
      {"destruction discards queued callbacks",
       test_destruction_discards_queued_callbacks},
  });
}
