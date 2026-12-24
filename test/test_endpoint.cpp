#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <format>
#include <sstream>
#include <string>
#include <system_error>
#include <type_traits>
#include <utility>

#include "knet/endpoint.h"
#include "test_support.h"

namespace {

constexpr std::size_t kSunPathOffset = offsetof(sockaddr_un, sun_path);
constexpr std::size_t kSunPathSize = sizeof(sockaddr_un{}.sun_path);

static_assert(
    std::is_same_v<decltype(std::declval<const knet::endpoint&>().addr()),
                   const sockaddr*>);
static_assert(std::is_same_v<decltype(std::declval<knet::endpoint&>().addr()),
                             sockaddr*>);
static_assert(noexcept(std::declval<const knet::endpoint&>().family()));
static_assert(noexcept(std::declval<const knet::endpoint&>().socklen()));

sockaddr_in make_ipv4(std::string_view address, std::uint16_t port) {
  sockaddr_in address_storage{};
  address_storage.sin_family = AF_INET;
  address_storage.sin_port = ::htons(port);
  const std::string text(address);
  REQUIRE_EQ(::inet_pton(AF_INET, text.c_str(), &address_storage.sin_addr), 1);
  return address_storage;
}

void require_invalid_argument_system_error(auto&& operation,
                                           std::string_view expression) {
  knet_test::require_system_error(
      std::forward<decltype(operation)>(operation),
      std::make_error_code(std::errc::invalid_argument), expression);
}

void test_default_and_storage_construction() {
  const knet::endpoint empty;
  REQUIRE_EQ(empty.family(), static_cast<sa_family_t>(AF_UNSPEC));
  REQUIRE_EQ(empty.socklen(), sizeof(sockaddr_storage));
  REQUIRE_EQ(empty.to_string(), "<unknown family=0>");

  const auto source = make_ipv4("203.0.113.17", 4444);
  sockaddr_storage storage{};
  std::memcpy(&storage, &source, sizeof(source));

  const knet::endpoint from_default_length(storage);
  REQUIRE_EQ(from_default_length.family(), static_cast<sa_family_t>(AF_INET));
  REQUIRE_EQ(from_default_length.socklen(), sizeof(sockaddr_storage));

  const knet::endpoint from_explicit_length(storage, sizeof(source));
  REQUIRE_EQ(from_explicit_length.socklen(), sizeof(sockaddr_in));
  REQUIRE_EQ(from_explicit_length.to_string(), "203.0.113.17:4444");

  storage = {};
  const auto* stored =
      reinterpret_cast<const sockaddr_in*>(from_explicit_length.addr());
  REQUIRE(stored != nullptr);
  REQUIRE_EQ(::ntohs(stored->sin_port), 4444);
}

void test_raw_pointer_construction_and_validation() {
  const auto source = make_ipv4("198.51.100.9", 8081);
  const knet::endpoint endpoint(&source, sizeof(source));
  REQUIRE_EQ(endpoint.family(), static_cast<sa_family_t>(AF_INET));
  REQUIRE_EQ(endpoint.socklen(), sizeof(sockaddr_in));
  REQUIRE_EQ(endpoint.to_string(), "198.51.100.9:8081");

  sockaddr_storage storage{};
  const knet::endpoint maximum(reinterpret_cast<sockaddr*>(&storage),
                               sizeof(storage));
  REQUIRE_EQ(maximum.socklen(), sizeof(sockaddr_storage));

  REQUIRE_THROWS_AS(([] {
                      const knet::endpoint invalid(
                          static_cast<const sockaddr*>(nullptr),
                          sizeof(sockaddr));
                      (void)invalid;
                    }()),
                    std::system_error);
  try {
    const knet::endpoint invalid(static_cast<const sockaddr*>(nullptr),
                                 sizeof(sockaddr));
    (void)invalid;
  } catch (const std::system_error& error) {
    REQUIRE_EQ(error.code(), std::make_error_code(std::errc::invalid_argument));
  }

  REQUIRE_THROWS_AS(([] {
                      const auto address = make_ipv4("127.0.0.1", 1);
                      const knet::endpoint invalid(
                          &address,
                          static_cast<socklen_t>(sizeof(sockaddr_storage) + 1));
                      (void)invalid;
                    }()),
                    std::system_error);
  try {
    const auto address = make_ipv4("127.0.0.1", 1);
    const knet::endpoint invalid(
        &address, static_cast<socklen_t>(sizeof(sockaddr_storage) + 1));
    (void)invalid;
  } catch (const std::system_error& error) {
    REQUIRE_EQ(error.code(), std::make_error_code(std::errc::invalid_argument));
  }

  sockaddr_storage oversized{};
  require_invalid_argument_system_error(
      [&] {
        const knet::endpoint invalid(
            oversized, static_cast<socklen_t>(sizeof(sockaddr_storage) + 1));
        (void)invalid;
      },
      "endpoint storage length > sockaddr_storage");
}

void test_ipv4_factory() {
  const auto result = knet::endpoint::in4("127.0.0.1", 8080);
  const auto address = REQUIRE_VALUE(result);

  REQUIRE_EQ(address.family(), static_cast<sa_family_t>(AF_INET));
  REQUIRE_EQ(address.socklen(), sizeof(sockaddr_in));
  REQUIRE_EQ(address.to_string(), "127.0.0.1:8080");

  const auto* raw = reinterpret_cast<const sockaddr_in*>(address.addr());
  REQUIRE(raw != nullptr);
  REQUIRE_EQ(::ntohs(raw->sin_port), 8080);
  REQUIRE_EQ(raw->sin_addr.s_addr, ::htonl(INADDR_LOOPBACK));

  const auto min_port = REQUIRE_VALUE(knet::endpoint::in4("0.0.0.0", 0));
  REQUIRE_EQ(min_port.to_string(), "0.0.0.0:0");

  const auto max_port =
      REQUIRE_VALUE(knet::endpoint::in4("255.255.255.255", 65535));
  REQUIRE_EQ(max_port.to_string(), "255.255.255.255:65535");

  for (const std::string& text :
       {"", "localhost", "::1", "127.0.0.1x", "999.0.0.1"}) {
    const auto invalid = knet::endpoint::in4(text, 80);
    const auto error = REQUIRE_ERROR(invalid);
    REQUIRE_EQ(error, std::make_error_code(std::errc::invalid_argument));
  }
}

void test_ipv6_factory() {
  const auto result = knet::endpoint::in6("2001:db8::1", 8443);
  const auto address = REQUIRE_VALUE(result);

  REQUIRE_EQ(address.family(), static_cast<sa_family_t>(AF_INET6));
  REQUIRE_EQ(address.socklen(), sizeof(sockaddr_in6));
  REQUIRE_EQ(address.to_string(), "[2001:db8::1]:8443");

  const auto* raw = reinterpret_cast<const sockaddr_in6*>(address.addr());
  REQUIRE(raw != nullptr);
  REQUIRE_EQ(::ntohs(raw->sin6_port), 8443);

  const auto loopback = REQUIRE_VALUE(knet::endpoint::in6("::1", 65535));
  REQUIRE_EQ(loopback.to_string(), "[::1]:65535");

  const auto any = REQUIRE_VALUE(knet::endpoint::in6("::", 0));
  REQUIRE_EQ(any.to_string(), "[::]:0");

  for (const std::string& text :
       {"", "localhost", "127.0.0.1", "2001:db8:::1", "gggg::1"}) {
    const auto invalid = knet::endpoint::in6(text, 80);
    const auto error = REQUIRE_ERROR(invalid);
    REQUIRE_EQ(error, std::make_error_code(std::errc::invalid_argument));
  }
}

void test_unix_pathname_and_abstract_factories() {
  const std::string path = "/tmp/knet-endpoint.sock";
  const auto filesystem_result = knet::endpoint::un(path);
  const auto filesystem = REQUIRE_VALUE(filesystem_result);

  REQUIRE_EQ(filesystem.family(), static_cast<sa_family_t>(AF_UNIX));
  REQUIRE_EQ(filesystem.socklen(),
             static_cast<socklen_t>(kSunPathOffset + path.size()));
  REQUIRE_EQ(filesystem.to_string(), path);
  const auto* raw_filesystem =
      reinterpret_cast<const sockaddr_un*>(filesystem.addr());
  REQUIRE(raw_filesystem != nullptr);
  REQUIRE_EQ(std::string_view(raw_filesystem->sun_path, path.size()), path);

  const std::string abstract_name = "knet-test-listener";
  const auto abstract_result = knet::endpoint::un(abstract_name, true);
  const auto abstract = REQUIRE_VALUE(abstract_result);

  REQUIRE_EQ(abstract.family(), static_cast<sa_family_t>(AF_UNIX));
  REQUIRE_EQ(abstract.socklen(),
             static_cast<socklen_t>(kSunPathOffset + 1 + abstract_name.size()));
  REQUIRE_EQ(abstract.to_string(), "@" + abstract_name);
  const auto* raw_abstract =
      reinterpret_cast<const sockaddr_un*>(abstract.addr());
  REQUIRE(raw_abstract != nullptr);
  REQUIRE_EQ(raw_abstract->sun_path[0], '\0');
  REQUIRE_EQ(std::string_view(raw_abstract->sun_path + 1, abstract_name.size()),
             abstract_name);
}

void test_unix_empty_and_truncated_endpoints() {
  for (const bool is_abstract : {false, true}) {
    const auto unnamed_result = knet::endpoint::un("", is_abstract);
    const auto unnamed = REQUIRE_VALUE(unnamed_result);
    REQUIRE_EQ(unnamed.family(), static_cast<sa_family_t>(AF_UNIX));
    REQUIRE_EQ(unnamed.socklen(), static_cast<socklen_t>(kSunPathOffset));
    REQUIRE_EQ(unnamed.to_string(), "<unnamed>");
  }

  const std::string oversized_path(kSunPathSize + 17, 'p');
  const auto path_result = knet::endpoint::un(oversized_path);
  const auto path = REQUIRE_VALUE(path_result);
  REQUIRE_EQ(path.socklen(),
             static_cast<socklen_t>(kSunPathOffset + kSunPathSize));
  REQUIRE_EQ(path.to_string(), std::string(kSunPathSize, 'p'));

  const std::string oversized_abstract(kSunPathSize + 17, 'a');
  const auto abstract_result = knet::endpoint::un(oversized_abstract, true);
  const auto abstract = REQUIRE_VALUE(abstract_result);
  REQUIRE_EQ(abstract.socklen(),
             static_cast<socklen_t>(kSunPathOffset + kSunPathSize));
  REQUIRE_EQ(abstract.to_string(), "@" + std::string(kSunPathSize - 1, 'a'));

  sockaddr_un filesystem{};
  filesystem.sun_family = AF_UNIX;
  std::memcpy(filesystem.sun_path, "abcdefgh", 8);
  const knet::endpoint short_path(&filesystem,
                                  static_cast<socklen_t>(kSunPathOffset + 4));
  REQUIRE_EQ(short_path.to_string(), "abcd");

  sockaddr_un abstract_address{};
  abstract_address.sun_family = AF_UNIX;
  std::memcpy(abstract_address.sun_path + 1, "abcdefgh", 8);
  const knet::endpoint short_abstract(
      &abstract_address, static_cast<socklen_t>(kSunPathOffset + 5));
  REQUIRE_EQ(short_abstract.to_string(), "@abcd");

  const knet::endpoint too_short(&filesystem,
                                 static_cast<socklen_t>(kSunPathOffset - 1));
  REQUIRE_EQ(too_short.to_string(), "<unnamed>");
}

void test_unknown_and_malformed_formatting() {
  sockaddr unknown{};
  unknown.sa_family = static_cast<sa_family_t>(0x1234);
  const knet::endpoint unknown_endpoint(&unknown, sizeof(unknown));
  REQUIRE_EQ(unknown_endpoint.to_string(), "<unknown family=4660>");

  const auto malformed = make_ipv4("127.0.0.1", 8080);
  const knet::endpoint malformed_endpoint(
      &malformed, static_cast<socklen_t>(sizeof(sa_family_t)));
  const std::string formatted = malformed_endpoint.to_string();
  REQUIRE(formatted.size() >= 2);
  REQUIRE_EQ(formatted.front(), '<');
  REQUIRE_EQ(formatted.back(), '>');
}

void test_accessors_formatting_and_output() {
  const auto source = make_ipv4("198.51.100.7", 1234);
  knet::endpoint endpoint(&source, sizeof(source));

  const knet::endpoint& const_endpoint = endpoint;
  REQUIRE_EQ(const_endpoint.addr(),
             static_cast<const sockaddr*>(endpoint.addr()));
  REQUIRE_EQ(std::format("{}", endpoint), "198.51.100.7:1234");
  REQUIRE_EQ(std::format("remote={}", endpoint), "remote=198.51.100.7:1234");
  REQUIRE_EQ(std::format("{:>24}", endpoint),
             std::format("{:>24}", "198.51.100.7:1234"));

  std::ostringstream stream;
  stream << endpoint;
  REQUIRE_EQ(stream.str(), "198.51.100.7:1234");

  endpoint.addr()->sa_family = static_cast<sa_family_t>(0x4321);
  REQUIRE_EQ(endpoint.family(), static_cast<sa_family_t>(0x4321));
  REQUIRE_EQ(endpoint.to_string(), "<unknown family=17185>");
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"default and storage construction",
       test_default_and_storage_construction},
      {"raw pointer construction and validation",
       test_raw_pointer_construction_and_validation},
      {"IPv4 factory", test_ipv4_factory},
      {"IPv6 factory", test_ipv6_factory},
      {"Unix pathname and abstract factories",
       test_unix_pathname_and_abstract_factories},
      {"Unix empty and truncated endpoints",
       test_unix_empty_and_truncated_endpoints},
      {"unknown and malformed formatting",
       test_unknown_and_malformed_formatting},
      {"accessors, formatting, and output",
       test_accessors_formatting_and_output},
  });
}
