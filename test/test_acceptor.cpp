#include <fcntl.h>
#include <netinet/in.h>
#include <poll.h>
#include <sys/socket.h>

#include <algorithm>
#include <atomic>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <exception>
#include <latch>
#include <memory>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <type_traits>
#include <utility>
#include <vector>

#include "knet/tcp/acceptor.h"
#include "test_support.h"

namespace {

using namespace std::chrono_literals;

static_assert(!std::is_copy_constructible_v<knet::acceptor>);
static_assert(!std::is_copy_assignable_v<knet::acceptor>);
static_assert(!std::is_move_constructible_v<knet::acceptor>);
static_assert(!std::is_move_assignable_v<knet::acceptor>);
static_assert(std::is_base_of_v<std::enable_shared_from_this<knet::acceptor>,
                                knet::acceptor>);

knet::endpoint loopback_endpoint(std::uint16_t port) {
  return REQUIRE_VALUE(knet::endpoint::in4("127.0.0.1", port));
}

std::uint16_t reserve_tcp_port() {
  knet::socket probe(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(probe.bind(loopback_endpoint(0)));
  const auto endpoint = REQUIRE_VALUE(probe.local_endpoint());
  const auto* address = reinterpret_cast<const sockaddr_in*>(endpoint.addr());
  REQUIRE(address != nullptr);
  const auto port = ::ntohs(address->sin_port);
  REQUIRE(port != 0);
  return port;
}

void test_constructor_binding_and_empty_callback() {
  knet::eventloop loop;

  knet::socket blocker(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(blocker.bind(loopback_endpoint(0)));
  REQUIRE_OK(blocker.listen());
  const auto occupied = REQUIRE_VALUE(blocker.local_endpoint());

  bool bind_failed = false;
  try {
    auto rejected = std::make_shared<knet::acceptor>(
        loop, occupied, std::function<void(knet::socket&&)>{});
    (void)rejected;
  } catch (const std::system_error& error) {
    bind_failed = true;
    REQUIRE_EQ(error.code(), std::make_error_code(std::errc::address_in_use));
    REQUIRE_EQ(&error.code().category(), &std::generic_category());
    REQUIRE(std::string_view(error.what()).find("acceptor::bind") !=
            std::string_view::npos);
  }
  REQUIRE(bind_failed);

  const auto port = reserve_tcp_port();
  auto empty_callback = std::make_shared<knet::acceptor>(
      loop, loopback_endpoint(port), std::function<void(knet::socket&&)>{});
  empty_callback->start_accept();

  knet::socket client(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(client.connect(loopback_endpoint(port)));

  bool ran = false;
  loop.run_after(30ms, [&] {
    ran = true;
    loop.stop();
  });
  loop.run();
  REQUIRE(ran);

  empty_callback.reset();
  REQUIRE_FALSE(loop.is_running());
}

void test_accepts_connections_and_rearms_after_multishot() {
  knet::eventloop loop;
  const auto port = reserve_tcp_port();
  const auto listen_endpoint = loopback_endpoint(port);

  std::vector<knet::socket> accepted;
  std::vector<std::string> accepted_peers;
  bool callbacks_on_owner_thread = true;

  auto server = std::make_shared<knet::acceptor>(
      loop, listen_endpoint, [&](knet::socket&& connection) {
        callbacks_on_owner_thread =
            callbacks_on_owner_thread && loop.owner_thread_check();

        const int status_flags = ::fcntl(connection.fd(), F_GETFL);
        REQUIRE(status_flags >= 0);
        REQUIRE((status_flags & O_NONBLOCK) != 0);
        const int descriptor_flags = ::fcntl(connection.fd(), F_GETFD);
        REQUIRE(descriptor_flags >= 0);
        REQUIRE((descriptor_flags & FD_CLOEXEC) != 0);

        const auto peer = REQUIRE_VALUE(connection.peer_endpoint());
        accepted_peers.push_back(peer.to_string());
        accepted.push_back(std::move(connection));
        if (accepted.size() == 3) {
          loop.stop();
        }
      });
  server->start_accept();

  std::vector<knet::socket> clients;
  clients.reserve(3);
  std::vector<std::string> client_endpoints;
  for (int i = 0; i < 3; ++i) {
    knet::socket client(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
    REQUIRE_OK(client.connect(listen_endpoint));
    client_endpoints.push_back(
        REQUIRE_VALUE(client.local_endpoint()).to_string());
    clients.push_back(std::move(client));
  }

  loop.run();

  REQUIRE_EQ(accepted.size(), 3U);
  REQUIRE(callbacks_on_owner_thread);
  std::sort(accepted_peers.begin(), accepted_peers.end());
  std::sort(client_endpoints.begin(), client_endpoints.end());
  REQUIRE_EQ(accepted_peers, client_endpoints);

  for (std::size_t i = 0; i < accepted.size(); ++i) {
    const char payload = static_cast<char>('a' + i);
    REQUIRE_EQ(REQUIRE_VALUE(clients[i].send(&payload, sizeof(payload))), 1);

    pollfd descriptor{};
    descriptor.fd = accepted[i].fd();
    descriptor.events = POLLIN;
    REQUIRE_EQ(::poll(&descriptor, 1, 1000), 1);

    char received = '\0';
    REQUIRE_EQ(REQUIRE_VALUE(accepted[i].recv(&received, sizeof(received))), 1);
    REQUIRE_EQ(received, payload);
  }
}

void test_stop_and_restart_accepting() {
  knet::eventloop loop;
  const auto listen_endpoint = loopback_endpoint(reserve_tcp_port());
  int accepted_count = 0;
  std::shared_ptr<knet::acceptor> server;

  server = std::make_shared<knet::acceptor>(loop, listen_endpoint,
                                            [&](knet::socket&& connection) {
                                              (void)connection;
                                              ++accepted_count;
                                              if (accepted_count == 1) {
                                                server->stop_accept();
                                              }
                                              loop.stop();
                                            });

  server->start_accept();
  knet::socket first(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(first.connect(listen_endpoint));
  loop.run();
  REQUIRE_EQ(accepted_count, 1);

  knet::socket second(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(second.connect(listen_endpoint));
  bool pause_elapsed = false;
  loop.run_after(40ms, [&] {
    pause_elapsed = true;
    loop.stop();
  });
  loop.run();
  REQUIRE(pause_elapsed);
  REQUIRE_EQ(accepted_count, 1);

  server->start_accept();
  loop.run();
  REQUIRE_EQ(accepted_count, 2);

  server->start_accept();
  server->start_accept();
  knet::socket third(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
  REQUIRE_OK(third.connect(listen_endpoint));
  loop.run();
  REQUIRE_EQ(accepted_count, 3);
}

void test_stop_accept_from_non_owner_thread() {
  knet::eventloop loop;
  const auto listen_endpoint = loopback_endpoint(reserve_tcp_port());
  std::atomic<int> accepted_count{0};

  auto server = std::make_shared<knet::acceptor>(
      loop, listen_endpoint, [&](knet::socket&& connection) {
        (void)connection;
        accepted_count.fetch_add(1, std::memory_order_acq_rel);
        loop.stop();
      });
  server->start_accept();

  std::atomic<bool> stop_applied{false};
  bool watchdog_fired = false;
  std::error_code connect_error;
  std::exception_ptr worker_error;
  std::vector<knet::socket> queued_clients;

  std::thread worker([&] {
    try {
      std::this_thread::sleep_for(20ms);
      server->stop_accept();
      loop.dispatch(
          [&] { stop_applied.store(true, std::memory_order_release); });
      while (!stop_applied.load(std::memory_order_acquire)) {
        std::this_thread::yield();
      }

      knet::socket client(AF_INET, SOCK_STREAM | SOCK_CLOEXEC, IPPROTO_TCP);
      connect_error = client.connect(listen_endpoint);
      queued_clients.push_back(std::move(client));
      std::this_thread::sleep_for(20ms);
      loop.stop();
    } catch (...) {
      worker_error = std::current_exception();
      loop.stop();
    }
  });

  loop.run_after(2s, [&] {
    watchdog_fired = true;
    loop.stop();
  });
  loop.run();
  worker.join();

  if (worker_error) {
    std::rethrow_exception(worker_error);
  }
  REQUIRE_FALSE(watchdog_fired);
  REQUIRE_FALSE(connect_error);
  REQUIRE_EQ(accepted_count.load(std::memory_order_acquire), 0);

  server->start_accept();
  loop.run();
  REQUIRE_EQ(accepted_count.load(std::memory_order_acquire), 1);
}

void test_destructor_cancels_pending_accept() {
  knet::eventloop loop;
  const auto listen_endpoint = loopback_endpoint(reserve_tcp_port());
  int callbacks = 0;

  {
    auto server = std::make_shared<knet::acceptor>(
        loop, listen_endpoint, [&](knet::socket&& connection) {
          (void)connection;
          ++callbacks;
        });
    server->start_accept();
  }

  bool timer_fired = false;
  loop.run_after(20ms, [&] {
    timer_fired = true;
    loop.stop();
  });
  loop.run();

  REQUIRE(timer_fired);
  REQUIRE_EQ(callbacks, 0);
  REQUIRE_FALSE(loop.is_running());
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"constructor binding and empty callback",
       test_constructor_binding_and_empty_callback},
      {"accept connections and rearm after multishot",
       test_accepts_connections_and_rearms_after_multishot},
      {"stop and restart accepting", test_stop_and_restart_accepting},
      {"stop_accept from non-owner thread",
       test_stop_accept_from_non_owner_thread},
      {"destructor cancels pending accept",
       test_destructor_cancels_pending_accept},
  });
}
