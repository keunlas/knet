#ifdef NDEBUG
#error "test_acceptor.cpp must be compiled with assertions enabled"
#endif

#include <sys/socket.h>

#include <atomic>
#include <cassert>
#include <functional>
#include <future>
#include <memory>
#include <string_view>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>

#include "knet/endpoint.h"
#include "knet/eventloop.h"
#include "knet/socket.h"
#include "knet/tcp/acceptor.h"

namespace {

static_assert(!std::is_copy_constructible_v<knet::tcp::acceptor>);
static_assert(!std::is_copy_assignable_v<knet::tcp::acceptor>);
static_assert(!std::is_move_constructible_v<knet::tcp::acceptor>);
static_assert(!std::is_move_assignable_v<knet::tcp::acceptor>);

knet::endpoint loopback_any_port() {
  auto endpoint = knet::endpoint::in4("127.0.0.1", 0);
  assert(endpoint.has_value());
  return *endpoint;
}

void test_start_accept_listens_and_rejects_duplicate_arm() {
  knet::eventloop loop;
  auto acceptor =
      std::make_shared<knet::tcp::acceptor>(loop, loopback_any_port());

  assert(acceptor->start_accept() ==
         std::make_error_code(std::errc::operation_not_permitted));

  std::promise<knet::endpoint> bound;
  auto bound_future = bound.get_future();
  std::atomic<bool> client_received{false};

  loop.queue_in_loop([&] {
    assert(!acceptor->start_accept());

    const auto is_listening = acceptor->listening();
    assert(is_listening.has_value());
    assert(*is_listening);
    assert(acceptor->start_accept() ==
           std::make_error_code(std::errc::operation_in_progress));

    const auto local = acceptor->socket().local_endpoint();
    assert(local.has_value());
    bound.set_value(*local);
    (void)loop.run_after(2.0, [&] { loop.stop(); });
  });

  std::thread client([&, future = std::move(bound_future)]() mutable {
    const knet::endpoint server = future.get();
    knet::socket socket(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    assert(!socket.connect(server));

    char buffer[8]{};
    const auto received = socket.recv(buffer, sizeof(buffer));
    assert(received.has_value());
    assert(*received == 5);
    assert(std::string_view(buffer, 5) == "hello");

    client_received.store(true, std::memory_order_release);
    loop.stop();
  });

  loop.run();
  client.join();
  assert(client_received.load(std::memory_order_acquire));
}

void test_stop_accept_allows_restart() {
  knet::eventloop loop;
  auto acceptor =
      std::make_shared<knet::tcp::acceptor>(loop, loopback_any_port());
  bool restarted = false;
  int remaining_attempts = 200;

  std::function<void()> restart = [&] {
    const auto error = acceptor->start_accept();
    if (error == std::make_error_code(std::errc::operation_in_progress) &&
        remaining_attempts-- > 0) {
      (void)loop.run_after(0.001, restart);
      return;
    }

    assert(!error);
    restarted = true;
    loop.stop();
  };

  loop.queue_in_loop([&] {
    assert(!acceptor->start_accept());
    assert(!acceptor->stop_accept());
    restart();
  });

  loop.run();
  assert(restarted);
}

void test_destruction_cancels_pending_accept() {
  knet::eventloop loop;
  auto acceptor =
      std::make_shared<knet::tcp::acceptor>(loop, loopback_any_port());
  std::promise<void> armed;
  auto armed_future = armed.get_future();
  std::atomic<bool> destroyed{false};

  std::thread destroyer([&, future = std::move(armed_future)]() mutable {
    future.wait();
    acceptor.reset();
    destroyed.store(true, std::memory_order_release);
    loop.queue_in_loop([&] { loop.stop(); });
  });

  loop.queue_in_loop([&] {
    assert(!acceptor->start_accept());
    armed.set_value();
  });

  loop.run();
  destroyer.join();
  assert(destroyed.load(std::memory_order_acquire));
}

}  // namespace

int main() {
  test_start_accept_listens_and_rejects_duplicate_arm();
  test_stop_accept_allows_restart();
  test_destruction_cancels_pending_accept();
  return 0;
}
