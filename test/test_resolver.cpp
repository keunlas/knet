#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cstdint>
#include <cstring>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "knet/resolver.h"
#include "test_support.h"

namespace {

using resolve_result =
    std::expected<std::vector<knet::endpoint>, std::error_code>;

void require_single(resolve_result result, sa_family_t family,
                    std::string_view expected_text) {
  const auto endpoints = REQUIRE_VALUE(result);
  REQUIRE_EQ(endpoints.size(), 1U);
  REQUIRE_EQ(endpoints.front().family(), family);
  REQUIRE_EQ(endpoints.front().to_string(), expected_text);
}

void require_both_loopbacks(const resolve_result& result) {
  const auto endpoints = REQUIRE_VALUE(result);
  REQUIRE_FALSE(endpoints.empty());

  bool saw_ipv4 = false;
  bool saw_ipv6 = false;
  for (const auto& endpoint : endpoints) {
    if (endpoint.family() == AF_INET) {
      saw_ipv4 = true;
      REQUIRE_EQ(endpoint.socklen(), sizeof(sockaddr_in));
      REQUIRE_EQ(endpoint.to_string(), "127.0.0.1:8080");
    } else {
      REQUIRE_EQ(endpoint.family(), static_cast<sa_family_t>(AF_INET6));
      saw_ipv6 = true;
      REQUIRE_EQ(endpoint.socklen(), sizeof(sockaddr_in6));
      REQUIRE_EQ(endpoint.to_string(), "[::1]:8080");
    }
  }
  REQUIRE(saw_ipv4);
  REQUIRE(saw_ipv6);
}

void require_both_wildcards(const resolve_result& result) {
  const auto endpoints = REQUIRE_VALUE(result);
  REQUIRE_FALSE(endpoints.empty());

  bool saw_ipv4 = false;
  bool saw_ipv6 = false;
  for (const auto& endpoint : endpoints) {
    if (endpoint.family() == AF_INET) {
      saw_ipv4 = true;
      REQUIRE_EQ(endpoint.socklen(), sizeof(sockaddr_in));
      REQUIRE_EQ(endpoint.to_string(), "0.0.0.0:8080");
    } else {
      REQUIRE_EQ(endpoint.family(), static_cast<sa_family_t>(AF_INET6));
      saw_ipv6 = true;
      REQUIRE_EQ(endpoint.socklen(), sizeof(sockaddr_in6));
      REQUIRE_EQ(endpoint.to_string(), "[::]:8080");
    }
  }
  REQUIRE(saw_ipv4);
  REQUIRE(saw_ipv6);
}

void require_gai_failure(const resolve_result& result) {
  const auto error = REQUIRE_ERROR(result);
  REQUIRE_EQ(&error.category(), &knet::gai::error_category());
  REQUIRE_FALSE(error.message().empty());
}

void test_connect_helpers_resolve_numeric_addresses() {
  const auto ipv4 = REQUIRE_VALUE(
      knet::resolver::resolve_for_connect("127.0.0.1", "8080", AF_INET));
  REQUIRE_EQ(ipv4.size(), 1U);
  REQUIRE_EQ(ipv4.front().family(), static_cast<sa_family_t>(AF_INET));
  REQUIRE_EQ(ipv4.front().socklen(), sizeof(sockaddr_in));
  REQUIRE_EQ(ipv4.front().to_string(), "127.0.0.1:8080");
  const auto* ipv4_raw =
      reinterpret_cast<const sockaddr_in*>(ipv4.front().addr());
  REQUIRE(ipv4_raw != nullptr);
  REQUIRE_EQ(ipv4_raw->sin_port, ::htons(8080));
  REQUIRE_EQ(ipv4_raw->sin_addr.s_addr, ::htonl(INADDR_LOOPBACK));

  const auto ipv6 = REQUIRE_VALUE(
      knet::resolver::resolve_for_connect("::1", "8443", AF_INET6));
  REQUIRE_EQ(ipv6.size(), 1U);
  REQUIRE_EQ(ipv6.front().family(), static_cast<sa_family_t>(AF_INET6));
  REQUIRE_EQ(ipv6.front().socklen(), sizeof(sockaddr_in6));
  REQUIRE_EQ(ipv6.front().to_string(), "[::1]:8443");
  const auto* ipv6_raw =
      reinterpret_cast<const sockaddr_in6*>(ipv6.front().addr());
  REQUIRE(ipv6_raw != nullptr);
  REQUIRE_EQ(ipv6_raw->sin6_port, ::htons(8443));
  REQUIRE_EQ(
      std::memcmp(&ipv6_raw->sin6_addr, &in6addr_loopback, sizeof(in6_addr)),
      0);

  const auto datagram = REQUIRE_VALUE(knet::resolver::resolve_for_connect(
      "127.0.0.1", "5353", AF_INET, SOCK_DGRAM));
  REQUIRE_EQ(datagram.size(), 1U);
  REQUIRE_EQ(datagram.front().to_string(), "127.0.0.1:5353");
}

void test_connect_default_host_produces_loopback() {
  require_single(
      knet::resolver::resolve_for_connect(std::string_view{}, "8080", AF_INET),
      AF_INET, "127.0.0.1:8080");
  require_single(
      knet::resolver::resolve_for_connect(std::string_view{}, "8080", AF_INET6),
      AF_INET6, "[::1]:8080");

  require_both_loopbacks(knet::resolver::resolve_for_connect(
      std::string_view{}, "8080", AF_UNSPEC));

  const auto non_null_empty = knet::resolver::resolve_for_connect(
      std::string_view(""), "8080", AF_INET);
  require_gai_failure(non_null_empty);
}

void test_bind_helpers_produce_wildcards_or_explicit_bind() {
  require_single(
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_INET),
      AF_INET, "0.0.0.0:8080");
  require_single(
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_INET6),
      AF_INET6, "[::]:8080");

  require_both_wildcards(
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_UNSPEC));

  require_single(knet::resolver::resolve_for_bind("127.0.0.1", "9090", AF_INET),
                 AF_INET, "127.0.0.1:9090");
  require_single(knet::resolver::resolve_for_bind("127.0.0.1", "5353", AF_INET,
                                                  SOCK_DGRAM),
                 AF_INET, "127.0.0.1:5353");
}

void test_port_boundaries_and_numeric_service_requirement() {
  require_single(
      knet::resolver::resolve_for_bind(std::string_view{}, "0", AF_INET),
      AF_INET, "0.0.0.0:0");
  require_single(knet::resolver::resolve_for_connect("::1", "65535", AF_INET6),
                 AF_INET6, "[::1]:65535");

  const auto named_service =
      knet::resolver::resolve_for_connect("127.0.0.1", "http", AF_INET);
  REQUIRE_ERROR(named_service);
  REQUIRE_EQ(
      named_service.error(),
      knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown));

  const auto named_bind =
      knet::resolver::resolve_for_bind("127.0.0.1", "http", AF_INET);
  REQUIRE_ERROR(named_bind);
  REQUIRE_EQ(named_bind.error(), knet::gai::make_error_code(
                                     knet::gai::errc::name_or_service_unknown));

  for (const std::string& invalid_port : {"-1", "not-a-port"}) {
    require_gai_failure(knet::resolver::resolve_for_connect(
        "127.0.0.1", invalid_port, AF_INET));
  }
}

void test_string_views_respect_their_declared_length() {
  const std::string host_backing = "127.0.0.1ignored";
  const std::string port_backing = "8080ignored";

  const auto result = REQUIRE_VALUE(knet::resolver::resolve_for_connect(
      std::string_view(host_backing.data(), 9),
      std::string_view(port_backing.data(), 4), AF_INET));

  REQUIRE_EQ(result.size(), 1U);
  REQUIRE_EQ(result.front().to_string(), "127.0.0.1:8080");
}

void test_address_family_and_socket_type_errors() {
  require_gai_failure(
      knet::resolver::resolve_for_connect("127.0.0.1", "80", AF_INET6));
  require_gai_failure(
      knet::resolver::resolve_for_connect("::1", "80", AF_INET));

  const auto unsupported_family = knet::resolver::resolve_for_connect(
      "127.0.0.1", "80", static_cast<sa_family_t>(0x7fff));
  REQUIRE_ERROR(unsupported_family);
  REQUIRE_EQ(unsupported_family.error(),
             knet::gai::make_error_code(
                 knet::gai::errc::address_family_not_supported));

  const auto unsupported_socket_type =
      knet::resolver::resolve_for_connect("127.0.0.1", "80", AF_INET, 0x7fff);
  REQUIRE_ERROR(unsupported_socket_type);
  REQUIRE_EQ(
      unsupported_socket_type.error(),
      knet::gai::make_error_code(knet::gai::errc::socket_type_not_supported));
}

void test_general_resolve_with_custom_hints() {
  require_single(
      knet::resolver::resolve("127.0.0.1", "4321", AF_INET, SOCK_DGRAM,
                              AI_NUMERICHOST | AI_NUMERICSERV),
      AF_INET, "127.0.0.1:4321");

  require_single(
      knet::resolver::resolve(std::string_view{}, "0", AF_INET, SOCK_STREAM,
                              AI_PASSIVE | AI_NUMERICSERV),
      AF_INET, "0.0.0.0:0");

  require_single(knet::resolver::resolve("127.0.0.1", std::string_view{},
                                         AF_INET, SOCK_STREAM, AI_NUMERICHOST),
                 AF_INET, "127.0.0.1:0");

  require_single(knet::resolver::resolve(std::string_view{}, "8080", AF_INET6,
                                         SOCK_STREAM, 0),
                 AF_INET6, "[::1]:8080");

  const auto service_entry = ::getservbyname("http", "tcp");
  if (service_entry != nullptr) {
    const auto service = knet::resolver::resolve("127.0.0.1", "http", AF_INET,
                                                 SOCK_STREAM, AI_NUMERICHOST);
    const auto endpoints = REQUIRE_VALUE(service);
    REQUIRE_EQ(endpoints.size(), 1U);
    REQUIRE_EQ(endpoints.front().to_string(),
               "127.0.0.1:" + std::to_string(::ntohs(static_cast<std::uint16_t>(
                                  service_entry->s_port))));
  }

  const auto invalid_flags =
      knet::resolver::resolve("127.0.0.1", "80", AF_INET, SOCK_STREAM, 1 << 29);
  REQUIRE_ERROR(invalid_flags);
  REQUIRE_EQ(
      invalid_flags.error(),
      knet::gai::make_error_code(knet::gai::errc::invalid_addrinfo_flags));
}

void test_unspecified_family_returns_only_compatible_results() {
  require_single(
      knet::resolver::resolve_for_connect("127.0.0.1", "8080", AF_UNSPEC),
      AF_INET, "127.0.0.1:8080");
  require_single(knet::resolver::resolve_for_connect("::1", "8443", AF_UNSPEC),
                 AF_INET6, "[::1]:8443");
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"connect helpers resolve numeric addresses",
       test_connect_helpers_resolve_numeric_addresses},
      {"connect default host is loopback",
       test_connect_default_host_produces_loopback},
      {"bind helpers return wildcard or explicit bind",
       test_bind_helpers_produce_wildcards_or_explicit_bind},
      {"port boundaries and numeric service requirement",
       test_port_boundaries_and_numeric_service_requirement},
      {"string views use declared length",
       test_string_views_respect_their_declared_length},
      {"family and socket type errors",
       test_address_family_and_socket_type_errors},
      {"general resolve with custom hints",
       test_general_resolve_with_custom_hints},
      {"unspecified family filters incompatible addresses",
       test_unspecified_family_returns_only_compatible_results},
  });
}
