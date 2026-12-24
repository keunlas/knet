#ifdef NDEBUG
#error "test_endpoint.cpp must be compiled with assertions enabled"
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <cassert>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <sstream>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>
#include <utility>

#include "knet/endpoint.h"

namespace {

static_assert(
    std::is_same_v<decltype(std::declval<const knet::endpoint&>().addr()),
                   const sockaddr*>);
static_assert(std::is_same_v<decltype(std::declval<knet::endpoint&>().addr()),
                             sockaddr*>);
static_assert(noexcept(std::declval<const knet::endpoint&>().family()));
static_assert(noexcept(std::declval<const knet::endpoint&>().socklen()));
static_assert(std::is_default_constructible_v<knet::endpoint>);
static_assert(std::is_copy_constructible_v<knet::endpoint>);
static_assert(std::is_copy_assignable_v<knet::endpoint>);

sockaddr_in make_ipv4(std::string_view address, std::uint16_t port) {
  sockaddr_in sa{};
  sa.sin_family = AF_INET;
  sa.sin_port = ::htons(port);
  const std::string text(address);
  const int rc = ::inet_pton(AF_INET, text.c_str(), &sa.sin_addr);
  assert(rc == 1);
  (void)rc;
  return sa;
}

sockaddr_in6 make_ipv6(std::string_view address, std::uint16_t port) {
  sockaddr_in6 sa{};
  sa.sin6_family = AF_INET6;
  sa.sin6_port = ::htons(port);
  const std::string text(address);
  const int rc = ::inet_pton(AF_INET6, text.c_str(), &sa.sin6_addr);
  assert(rc == 1);
  (void)rc;
  return sa;
}

void test_default_constructed_endpoint() {
  knet::endpoint ep;
  const sockaddr_storage zero{};

  assert(ep.family() == AF_UNSPEC);
  assert(ep.socklen() == sizeof(sockaddr_storage));
  assert(ep.addr() != nullptr);
  assert(std::memcmp(ep.addr(), &zero, sizeof(zero)) == 0);
  assert(ep.to_string() == std::format("<unknown family={}>", AF_UNSPEC));
}

void test_ipv4_endpoint() {
  auto sa = make_ipv4("127.0.0.1", 8080);
  knet::endpoint ep(&sa, sizeof(sa));

  assert(ep.family() == AF_INET);
  assert(ep.socklen() == sizeof(sa));
  assert(ep.to_string() == "127.0.0.1:8080");

  sa.sin_port = ::htons(9090);
  assert(ep.to_string() == "127.0.0.1:8080");
}

void test_ipv6_endpoint() {
  auto sa = make_ipv6("2001:db8::1", 443);
  knet::endpoint ep(&sa, sizeof(sa));

  assert(ep.family() == AF_INET6);
  assert(ep.socklen() == sizeof(sa));
  assert(ep.to_string() == "[2001:db8::1]:443");
}

void test_in4_factory() {
  const auto result = knet::endpoint::in4("192.0.2.42", 8080);

  assert(result.has_value());
  assert(result->family() == AF_INET);
  assert(result->socklen() == sizeof(sockaddr_in));
  assert(result->to_string() == "192.0.2.42:8080");

  const auto expected = make_ipv4("192.0.2.42", 8080);
  const auto* address = reinterpret_cast<const sockaddr_in*>(result->addr());
  assert(address != nullptr);
  assert(address->sin_family == AF_INET);
  assert(address->sin_port == ::htons(8080));
  assert(address->sin_addr.s_addr == expected.sin_addr.s_addr);
}

void test_in4_factory_port_boundaries() {
  const auto zero = knet::endpoint::in4("0.0.0.0", 0);
  assert(zero.has_value());
  assert(zero->family() == AF_INET);
  assert(zero->to_string() == "0.0.0.0:0");

  const auto maximum = knet::endpoint::in4("255.255.255.255", 65535);
  assert(maximum.has_value());
  assert(maximum->family() == AF_INET);
  assert(maximum->to_string() == "255.255.255.255:65535");
}

void test_in4_factory_rejects_invalid_address() {
  const std::string invalid_addresses[] = {"", "256.0.0.1", "::1", "localhost"};

  for (const auto& address : invalid_addresses) {
    const auto result = knet::endpoint::in4(address, 80);
    assert(!result.has_value());
    assert(result.error() == std::make_error_code(std::errc::invalid_argument));
    assert(result.error().category() == std::generic_category());
  }
}

void test_in6_factory() {
  const auto result = knet::endpoint::in6("2001:db8::1", 443);

  assert(result.has_value());
  assert(result->family() == AF_INET6);
  assert(result->socklen() == sizeof(sockaddr_in6));
  assert(result->to_string() == "[2001:db8::1]:443");

  const auto expected = make_ipv6("2001:db8::1", 443);
  const auto* address = reinterpret_cast<const sockaddr_in6*>(result->addr());
  assert(address != nullptr);
  assert(address->sin6_family == AF_INET6);
  assert(address->sin6_port == ::htons(443));
  assert(std::memcmp(&address->sin6_addr, &expected.sin6_addr,
                     sizeof(expected.sin6_addr)) == 0);
}

void test_in6_factory_rejects_invalid_address() {
  const std::string invalid_addresses[] = {"", "127.0.0.1", "2001:db8::g",
                                           "localhost"};

  for (const auto& address : invalid_addresses) {
    const auto result = knet::endpoint::in6(address, 443);
    assert(!result.has_value());
    assert(result.error() == std::make_error_code(std::errc::invalid_argument));
    assert(result.error().category() == std::generic_category());
  }
}

void test_mutable_and_const_addr() {
  auto sa = make_ipv4("127.0.0.1", 8080);
  knet::endpoint ep(&sa, sizeof(sa));

  auto* raw = reinterpret_cast<sockaddr_in*>(ep.addr());
  assert(raw != nullptr);
  raw->sin_port = ::htons(9090);
  assert(ep.to_string() == "127.0.0.1:9090");

  const knet::endpoint& const_ep = ep;
  assert(const_ep.addr() != nullptr);
  assert(const_ep.addr()->sa_family == AF_INET);
}

void test_unix_abstract_endpoint() {
  constexpr std::string_view name = "knet-endpoint-test";
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  sa.sun_path[0] = '\0';
  std::memcpy(sa.sun_path + 1, name.data(), name.size());

  const auto len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.to_string() == "@knet-endpoint-test");
}

void test_unix_abstract_endpoint_respects_declared_length() {
  constexpr std::string_view name = "abc";
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  sa.sun_path[0] = '\0';
  std::memcpy(sa.sun_path + 1, name.data(), name.size());
  std::memcpy(sa.sun_path + 1 + name.size(), "ignored", 7);

  const auto len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.to_string() == "@abc");
}

void test_unix_unnamed_endpoint() {
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;

  const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path));
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.to_string() == "<unnamed>");

  const auto short_len = static_cast<socklen_t>(len - 1);
  assert(short_len < len);
  knet::endpoint truncated(&sa, short_len);

  assert(truncated.family() == AF_UNIX);
  assert(truncated.to_string() == "<unnamed>");
}

void test_unix_pathname_endpoint() {
  constexpr std::string_view path = "/tmp/knet-endpoint-test.sock";
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  std::memcpy(sa.sun_path, path.data(), path.size() + 1);

  const auto len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size() + 1);
  assert(len <= sizeof(sa));
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.socklen() == len);
  assert(ep.to_string() == path);
  const auto* stored = reinterpret_cast<const sockaddr_un*>(ep.addr());
  assert(stored != nullptr);
  assert(std::string_view(stored->sun_path) == path);
}

void test_unix_pathname_respects_declared_length() {
  constexpr std::string_view prefix = "/tmp/knet";
  constexpr std::string_view path = "/tmp/knet/ignored";
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  std::memcpy(sa.sun_path, path.data(), path.size());

  const auto len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + prefix.size());
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.socklen() == len);
  assert(ep.to_string() == prefix);
}

void test_unix_pathname_without_terminator() {
  constexpr char fill = 'x';
  sockaddr_un sa{};
  sa.sun_family = AF_UNIX;
  std::memset(sa.sun_path, fill, sizeof(sa.sun_path));

  const auto len = static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) +
                                          sizeof(sa.sun_path));
  knet::endpoint ep(&sa, len);

  assert(ep.family() == AF_UNIX);
  assert(ep.to_string() == std::string(sizeof(sa.sun_path), fill));
}

void test_un_factory_pathname() {
  constexpr std::string_view path = "/tmp/knet-factory.sock";
  const auto result = knet::endpoint::un(std::string(path));

  assert(result.has_value());
  assert(result->family() == AF_UNIX);
  assert(result->socklen() ==
         static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + path.size()));
  assert(result->to_string() == path);

  const auto* address = reinterpret_cast<const sockaddr_un*>(result->addr());
  assert(address != nullptr);
  assert(std::memcmp(address->sun_path, path.data(), path.size()) == 0);
  assert(address->sun_path[path.size()] == '\0');

  const auto explicit_pathname = knet::endpoint::un(std::string(path), false);
  assert(explicit_pathname.has_value());
  assert(explicit_pathname->socklen() == result->socklen());
  assert(explicit_pathname->to_string() == path);
}

void test_un_factory_abstract() {
  constexpr std::string_view name = "knet-factory-abstract";
  const auto result = knet::endpoint::un(std::string(name), true);

  assert(result.has_value());
  assert(result->family() == AF_UNIX);
  assert(result->socklen() ==
         static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 +
                                name.size()));
  assert(result->to_string() == std::format("@{}", name));

  const auto* address = reinterpret_cast<const sockaddr_un*>(result->addr());
  assert(address != nullptr);
  assert(address->sun_path[0] == '\0');
  assert(std::memcmp(address->sun_path + 1, name.data(), name.size()) == 0);
  assert(address->sun_path[1 + name.size()] == '\0');
}

void test_un_factory_empty_path() {
  const auto unnamed = knet::endpoint::un("");
  assert(unnamed.has_value());
  assert(unnamed->family() == AF_UNIX);
  assert(unnamed->socklen() ==
         static_cast<socklen_t>(offsetof(sockaddr_un, sun_path)));
  assert(unnamed->to_string() == "<unnamed>");

  const auto abstract_unnamed = knet::endpoint::un("", true);
  assert(abstract_unnamed.has_value());
  assert(abstract_unnamed->family() == AF_UNIX);
  assert(abstract_unnamed->socklen() == unnamed->socklen());
  assert(abstract_unnamed->to_string() == "<unnamed>");
}

void test_un_factory_truncates_oversized_paths() {
  constexpr std::size_t sun_path_size = sizeof(sockaddr_un::sun_path);
  const std::string oversized_pathname(sun_path_size + 16, 'p');
  const auto pathname = knet::endpoint::un(oversized_pathname);

  assert(pathname.has_value());
  assert(pathname->family() == AF_UNIX);
  assert(
      pathname->socklen() ==
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + sun_path_size));
  assert(pathname->to_string() == std::string(sun_path_size, 'p'));

  const std::string oversized_abstract(sun_path_size + 16, 'a');
  const auto abstract = knet::endpoint::un(oversized_abstract, true);

  assert(abstract.has_value());
  assert(abstract->family() == AF_UNIX);
  assert(abstract->socklen() ==
         static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 +
                                (sun_path_size - 1)));
  assert(abstract->to_string() == "@" + std::string(sun_path_size - 1, 'a'));
}

void test_unknown_address_family() {
  sockaddr sa{};
  sa.sa_family = static_cast<sa_family_t>(0x1234);
  knet::endpoint ep(&sa, sizeof(sa));

  assert(ep.family() == static_cast<sa_family_t>(0x1234));
  assert(ep.to_string() == "<unknown family=4660>");
}

void test_format_and_stream_output() {
  auto sa = make_ipv4("198.51.100.7", 1234);
  knet::endpoint ep(&sa, sizeof(sa));

  assert(std::format("{}", ep) == "198.51.100.7:1234");
  assert(std::format("remote={}", ep) == "remote=198.51.100.7:1234");
  assert(std::format("{:>20}", ep) ==
         std::format("{:>20}", "198.51.100.7:1234"));

  std::ostringstream os;
  os << ep;
  assert(os.str() == "198.51.100.7:1234");
}

void test_storage_copy_constructor() {
  const auto sa = make_ipv4("203.0.113.5", 4321);
  sockaddr_storage storage{};
  std::memcpy(&storage, &sa, sizeof(sa));

  knet::endpoint ep(storage);
  storage = {};

  assert(ep.family() == AF_INET);
  assert(ep.socklen() == sizeof(storage));
  const auto* stored = reinterpret_cast<const sockaddr_in*>(ep.addr());
  assert(stored != nullptr);
  assert(stored->sin_port == ::htons(4321));
  assert(stored->sin_addr.s_addr == sa.sin_addr.s_addr);
}

void test_storage_copy_constructor_with_length() {
  const auto sa = make_ipv4("198.51.100.9", 4321);
  sockaddr_storage storage{};
  std::memcpy(&storage, &sa, sizeof(sa));

  knet::endpoint ipv4(storage, sizeof(sa));

  assert(ipv4.family() == AF_INET);
  assert(ipv4.socklen() == sizeof(sa));
  assert(ipv4.to_string() == "198.51.100.9:4321");

  constexpr std::string_view name = "storage-abstract";
  sockaddr_un un{};
  un.sun_family = AF_UNIX;
  un.sun_path[0] = '\0';
  std::memcpy(un.sun_path + 1, name.data(), name.size());
  un.sun_path[1 + name.size()] = 'x';

  sockaddr_storage un_storage{};
  std::memcpy(&un_storage, &un, sizeof(un));
  const auto un_len =
      static_cast<socklen_t>(offsetof(sockaddr_un, sun_path) + 1 + name.size());
  knet::endpoint abstract(un_storage, un_len);

  assert(abstract.family() == AF_UNIX);
  assert(abstract.socklen() == un_len);
  assert(abstract.to_string() == "@storage-abstract");
}

void test_oversized_storage_length() {
  sockaddr_storage storage{};
  storage.ss_family = AF_INET;
  const auto oversized_len =
      static_cast<socklen_t>(sizeof(sockaddr_storage) + 1);

  bool threw = false;
  try {
    knet::endpoint ep(storage, oversized_len);
    (void)ep;
  } catch (const std::system_error& error) {
    threw = true;
    assert(error.code() == std::make_error_code(std::errc::invalid_argument));
  }
  assert(threw);
}

void test_maximum_storage_length() {
  sockaddr_storage storage{};
  storage.ss_family = AF_INET;

  knet::endpoint ep(reinterpret_cast<sockaddr*>(&storage), sizeof(storage));

  assert(ep.family() == AF_INET);
  assert(ep.socklen() == sizeof(storage));
}

void test_null_address_pointer() {
  bool threw = false;
  try {
    knet::endpoint ep(static_cast<const sockaddr*>(nullptr), sizeof(sockaddr));
    (void)ep;
  } catch (const std::system_error& error) {
    threw = true;
    assert(error.code() == std::make_error_code(std::errc::invalid_argument));
  }
  assert(threw);
}

void test_oversized_address_length() {
  auto sa = make_ipv4("127.0.0.1", 8080);
  const auto oversized_len =
      static_cast<socklen_t>(sizeof(sockaddr_storage) + 1);

  bool threw = false;
  try {
    knet::endpoint ep(&sa, oversized_len);
    (void)ep;
  } catch (const std::system_error& error) {
    threw = true;
    assert(error.code() == std::make_error_code(std::errc::invalid_argument));
  }
  assert(threw);
}

void test_invalid_ipv4_length_formats_getnameinfo_error() {
  auto sa = make_ipv4("127.0.0.1", 8080);
  knet::endpoint ep(&sa, sizeof(sa_family_t));

  const auto text = ep.to_string();
  assert(text.size() >= 2);
  assert(text.front() == '<');
  assert(text.back() == '>');
}

}  // namespace

int main() {
  test_default_constructed_endpoint();
  test_ipv4_endpoint();
  test_ipv6_endpoint();
  test_in4_factory();
  test_in4_factory_port_boundaries();
  test_in4_factory_rejects_invalid_address();
  test_in6_factory();
  test_in6_factory_rejects_invalid_address();
  test_mutable_and_const_addr();
  test_unix_abstract_endpoint();
  test_unix_abstract_endpoint_respects_declared_length();
  test_unix_unnamed_endpoint();
  test_unix_pathname_endpoint();
  test_unix_pathname_respects_declared_length();
  test_unix_pathname_without_terminator();
  test_un_factory_pathname();
  test_un_factory_abstract();
  test_un_factory_empty_path();
  test_un_factory_truncates_oversized_paths();
  test_unknown_address_family();
  test_format_and_stream_output();
  test_storage_copy_constructor();
  test_storage_copy_constructor_with_length();
  test_oversized_storage_length();
  test_maximum_storage_length();
  test_null_address_pointer();
  test_oversized_address_length();
  test_invalid_ipv4_length_formats_getnameinfo_error();
  return 0;
}
