#ifdef NDEBUG
#error "test_resolver.cpp must be compiled with assertions enabled"
#endif

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>

#include <cassert>
#include <cstring>
#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "knet/resolver.h"

namespace {

using resolve_result =
    std::expected<std::vector<knet::endpoint>, std::error_code>;

void assert_all_endpoints(const resolve_result& result, sa_family_t family,
                          socklen_t expected_socklen,
                          std::string_view expected_text) {
  assert(result.has_value());
  assert(!result->empty());
  for (const auto& ep : *result) {
    assert(ep.family() == family);
    assert(ep.socklen() == expected_socklen);
    assert(std::string_view(ep.to_string()) == expected_text);
  }
}

void test_resolve_for_connect_ipv4() {
  const auto result =
      knet::resolver::resolve_for_connect("127.0.0.1", "8080", AF_INET);

  assert_all_endpoints(result, AF_INET, sizeof(sockaddr_in), "127.0.0.1:8080");
  const auto* address =
      reinterpret_cast<const sockaddr_in*>(result->front().addr());
  assert(address != nullptr);
  assert(address->sin_port == ::htons(8080));
  assert(address->sin_addr.s_addr == ::htonl(INADDR_LOOPBACK));
}

void test_resolve_for_connect_ipv6() {
  const auto result =
      knet::resolver::resolve_for_connect("::1", "8443", AF_INET6);

  assert_all_endpoints(result, AF_INET6, sizeof(sockaddr_in6), "[::1]:8443");
  const auto* address =
      reinterpret_cast<const sockaddr_in6*>(result->front().addr());
  assert(address != nullptr);
  assert(address->sin6_port == ::htons(8443));
  assert(std::memcmp(&address->sin6_addr, &in6addr_loopback,
                     sizeof(in6_addr)) == 0);
}

void test_empty_host_connect_returns_loopback() {
  const auto ipv4 =
      knet::resolver::resolve_for_connect(std::string_view{}, "8080", AF_INET);
  assert_all_endpoints(ipv4, AF_INET, sizeof(sockaddr_in), "127.0.0.1:8080");
  const auto* ipv4_address =
      reinterpret_cast<const sockaddr_in*>(ipv4->front().addr());
  assert(ipv4_address != nullptr);
  assert(ipv4_address->sin_addr.s_addr == ::htonl(INADDR_LOOPBACK));

  const auto ipv6 =
      knet::resolver::resolve_for_connect(std::string_view{}, "8080", AF_INET6);
  assert_all_endpoints(ipv6, AF_INET6, sizeof(sockaddr_in6), "[::1]:8080");
  const auto* ipv6_address =
      reinterpret_cast<const sockaddr_in6*>(ipv6->front().addr());
  assert(ipv6_address != nullptr);
  assert(std::memcmp(&ipv6_address->sin6_addr, &in6addr_loopback,
                     sizeof(in6_addr)) == 0);
}

void test_empty_host_bind_returns_wildcard() {
  const auto ipv4 =
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_INET);
  assert_all_endpoints(ipv4, AF_INET, sizeof(sockaddr_in), "0.0.0.0:8080");
  const auto* ipv4_address =
      reinterpret_cast<const sockaddr_in*>(ipv4->front().addr());
  assert(ipv4_address != nullptr);
  assert(ipv4_address->sin_addr.s_addr == ::htonl(INADDR_ANY));

  const auto ipv6 =
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_INET6);
  assert_all_endpoints(ipv6, AF_INET6, sizeof(sockaddr_in6), "[::]:8080");
  const auto* ipv6_address =
      reinterpret_cast<const sockaddr_in6*>(ipv6->front().addr());
  assert(ipv6_address != nullptr);
  assert(std::memcmp(&ipv6_address->sin6_addr, &in6addr_any,
                     sizeof(in6_addr)) == 0);
}

void test_empty_host_unspecified_family_connect_returns_loopback_per_family() {
  const auto result = knet::resolver::resolve_for_connect(std::string_view{},
                                                          "8080", AF_UNSPEC);

  assert(result.has_value());
  assert(!result->empty());
  bool found_ipv4 = false;
  bool found_ipv6 = false;
  for (const auto& ep : *result) {
    if (ep.family() == AF_INET) {
      found_ipv4 = true;
      assert(ep.socklen() == sizeof(sockaddr_in));
      assert(ep.to_string() == "127.0.0.1:8080");
    } else if (ep.family() == AF_INET6) {
      found_ipv6 = true;
      assert(ep.socklen() == sizeof(sockaddr_in6));
      assert(ep.to_string() == "[::1]:8080");
    } else {
      assert(false && "unexpected address family");
    }
  }
  assert(found_ipv4);
  assert(found_ipv6);
}

void test_non_null_empty_host_is_rejected() {
  constexpr std::string_view empty_host = "";

  const auto connect =
      knet::resolver::resolve_for_connect(empty_host, "8080", AF_INET);
  assert(!connect.has_value());
  assert(connect.error() ==
         knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown));

  const auto bind =
      knet::resolver::resolve_for_bind(empty_host, "8080", AF_INET);
  assert(!bind.has_value());
  assert(bind.error() ==
         knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown));
}

void test_bind_preserves_explicit_host() {
  const auto ipv4 =
      knet::resolver::resolve_for_bind("127.0.0.1", "9090", AF_INET);
  assert_all_endpoints(ipv4, AF_INET, sizeof(sockaddr_in), "127.0.0.1:9090");

  const auto ipv6 = knet::resolver::resolve_for_bind("::1", "9090", AF_INET6);
  assert_all_endpoints(ipv6, AF_INET6, sizeof(sockaddr_in6), "[::1]:9090");
}

void test_unspecified_family_accepts_both_address_families() {
  const auto ipv4 =
      knet::resolver::resolve_for_connect("127.0.0.1", "80", AF_UNSPEC);
  assert_all_endpoints(ipv4, AF_INET, sizeof(sockaddr_in), "127.0.0.1:80");

  const auto ipv6 = knet::resolver::resolve_for_connect("::1", "80", AF_UNSPEC);
  assert_all_endpoints(ipv6, AF_INET6, sizeof(sockaddr_in6), "[::1]:80");
}

void test_unspecified_family_bind_returns_wildcard_per_family() {
  const auto result =
      knet::resolver::resolve_for_bind(std::string_view{}, "8080", AF_UNSPEC);

  assert(result.has_value());
  assert(!result->empty());
  bool found_ipv4 = false;
  bool found_ipv6 = false;
  for (const auto& ep : *result) {
    if (ep.family() == AF_INET) {
      found_ipv4 = true;
      assert(ep.socklen() == sizeof(sockaddr_in));
      assert(ep.to_string() == "0.0.0.0:8080");
    } else if (ep.family() == AF_INET6) {
      found_ipv6 = true;
      assert(ep.socklen() == sizeof(sockaddr_in6));
      assert(ep.to_string() == "[::]:8080");
    } else {
      assert(false && "unexpected address family");
    }
  }
  assert(found_ipv4);
  assert(found_ipv6);
}

void test_datagram_socket_type() {
  const auto result = knet::resolver::resolve_for_connect("127.0.0.1", "5353",
                                                          AF_INET, SOCK_DGRAM);

  assert_all_endpoints(result, AF_INET, sizeof(sockaddr_in), "127.0.0.1:5353");
}

void test_datagram_bind() {
  const auto result = knet::resolver::resolve_for_bind(
      std::string_view{}, "5353", AF_INET, SOCK_DGRAM);

  assert_all_endpoints(result, AF_INET, sizeof(sockaddr_in), "0.0.0.0:5353");
}

void test_boundary_ports_are_preserved() {
  const auto port_zero =
      knet::resolver::resolve_for_bind(std::string_view{}, "0", AF_INET);
  assert_all_endpoints(port_zero, AF_INET, sizeof(sockaddr_in), "0.0.0.0:0");

  const auto max_port =
      knet::resolver::resolve_for_connect("::1", "65535", AF_INET6);
  assert_all_endpoints(max_port, AF_INET6, sizeof(sockaddr_in6), "[::1]:65535");
}

void test_non_numeric_port_is_rejected() {
  const auto result =
      knet::resolver::resolve_for_connect("127.0.0.1", "http", AF_INET);

  assert(!result.has_value());
  assert(result.error() ==
         knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown));
  assert(result.error().category() == knet::gai::error_category());

  const auto bind_result =
      knet::resolver::resolve_for_bind("127.0.0.1", "http", AF_INET);
  assert(!bind_result.has_value());
  assert(bind_result.error() ==
         knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown));
  assert(bind_result.error().category() == knet::gai::error_category());
}

void test_non_terminated_string_view_is_honored() {
  const std::string port_backing = "8080ignored";
  const std::string_view port(port_backing.data(), 4);

  const auto result =
      knet::resolver::resolve_for_connect("127.0.0.1", port, AF_INET);

  assert_all_endpoints(result, AF_INET, sizeof(sockaddr_in), "127.0.0.1:8080");
}

void test_non_terminated_host_string_view_is_honored() {
  const std::string host_backing = "127.0.0.1ignored";
  const std::string_view host(host_backing.data(), 9);

  const auto result =
      knet::resolver::resolve_for_connect(host, "8080", AF_INET);

  assert_all_endpoints(result, AF_INET, sizeof(sockaddr_in), "127.0.0.1:8080");
}

void test_mismatched_numeric_address_family_is_rejected() {
  const auto ipv4_as_ipv6 =
      knet::resolver::resolve_for_connect("127.0.0.1", "80", AF_INET6);
  assert(!ipv4_as_ipv6.has_value());
  assert(ipv4_as_ipv6.error().category() == knet::gai::error_category());

  const auto ipv6_as_ipv4 =
      knet::resolver::resolve_for_connect("::1", "80", AF_INET);
  assert(!ipv6_as_ipv4.has_value());
  assert(ipv6_as_ipv4.error().category() == knet::gai::error_category());
}

void test_unsupported_address_family_is_reported() {
  const auto result = knet::resolver::resolve_for_connect(
      "127.0.0.1", "80", static_cast<sa_family_t>(0x7fff));

  assert(!result.has_value());
  assert(result.error() == knet::gai::make_error_code(
                               knet::gai::errc::address_family_not_supported));
  assert(result.error().category() == knet::gai::error_category());
}

void test_unsupported_socket_type_is_reported() {
  const auto result =
      knet::resolver::resolve_for_connect("127.0.0.1", "80", AF_INET, 0x7fff);

  assert(!result.has_value());
  assert(result.error() == knet::gai::make_error_code(
                               knet::gai::errc::socket_type_not_supported));
  assert(result.error().category() == knet::gai::error_category());
}

}  // namespace

int main() {
  test_resolve_for_connect_ipv4();
  test_resolve_for_connect_ipv6();
  test_empty_host_connect_returns_loopback();
  test_empty_host_bind_returns_wildcard();
  test_empty_host_unspecified_family_connect_returns_loopback_per_family();
  test_non_null_empty_host_is_rejected();
  test_bind_preserves_explicit_host();
  test_unspecified_family_accepts_both_address_families();
  test_unspecified_family_bind_returns_wildcard_per_family();
  test_datagram_socket_type();
  test_datagram_bind();
  test_boundary_ports_are_preserved();
  test_non_numeric_port_is_rejected();
  test_non_terminated_string_view_is_honored();
  test_non_terminated_host_string_view_is_honored();
  test_mismatched_numeric_address_family_is_rejected();
  test_unsupported_address_family_is_reported();
  test_unsupported_socket_type_is_reported();
  return 0;
}
