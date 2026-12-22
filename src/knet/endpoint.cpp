#include "knet/endpoint.h"

#include <arpa/inet.h>
#include <netdb.h>
#include <netinet/in.h>
#include <sys/un.h>

#include <algorithm>
#include <cerrno>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <expected>
#include <format>
#include <ostream>
#include <string>
#include <system_error>

#include "knet/details/gai_error.h"

namespace knet {

endpoint::endpoint(const struct sockaddr_storage& ss, const socklen_t ss_len)
    : ss_(ss), ss_len_(ss_len) {
  if (ss_len_ > sizeof(ss_)) {
    auto ec = std::make_error_code(std::errc::invalid_argument);
    throw std::system_error(ec, "socklen too large");
  }
}

std::string endpoint::to_string() const {
  // AF_INET or AF_INET6
  if (family() == AF_INET || family() == AF_INET6) {
    char host[NI_MAXHOST]{}, service[NI_MAXSERV]{};

    int rc = getnameinfo(addr(), socklen(), host, sizeof(host), service,
                         sizeof(service), NI_NUMERICHOST | NI_NUMERICSERV);
    if (rc != 0) {
      return std::format("<{}>", knet::gai::error_code(rc).message());
    }

    return (family() == AF_INET6) ? std::format("[{}]:{}", host, service)
                                  : std::format("{}:{}", host, service);
  }

  // AF_UNIX
  if (family() == AF_UNIX) {
    if (ss_len_ <= offsetof(struct sockaddr_un, sun_path)) {
      return "<unnamed>";
    }

    auto sun = reinterpret_cast<const struct sockaddr_un*>(&ss_);
    constexpr auto sun_path_size = sizeof(sun->sun_path);
    constexpr auto sun_path_offset = offsetof(struct sockaddr_un, sun_path);
    const auto path_len = std::min(sun_path_size, ss_len_ - sun_path_offset);
    const auto* path_begin = sun->sun_path;

    // Linux abstract namespace
    if (path_begin[0] == '\0') {
      const auto* begin = path_begin + 1;
      const auto* end = std::find(begin, path_begin + path_len, '\0');
      return std::format("@{}", std::string(begin, end - begin));
    }

    // sun_path may not end with '\0' when the pathname fills the array.
    const auto* path_end = std::find(path_begin, path_begin + path_len, '\0');
    return std::string(path_begin, path_end - path_begin);
  }

  // Fallback
  return std::format("<unknown family={}>", family());
}

std::expected<endpoint, std::error_code> endpoint::in4(
    const std::string& address, std::uint16_t port) {
  struct sockaddr_in sin{};
  sin.sin_family = AF_INET;
  sin.sin_port = ::htons(port);
  const int rc = ::inet_pton(AF_INET, address.c_str(), &sin.sin_addr);
  if (rc == 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  } else if (rc == -1) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return endpoint(&sin, sizeof(sin));
}

std::expected<endpoint, std::error_code> endpoint::in6(
    const std::string& address, std::uint16_t port) {
  struct sockaddr_in6 sin6{};
  sin6.sin6_family = AF_INET6;
  sin6.sin6_port = ::htons(port);
  const int rc = ::inet_pton(AF_INET6, address.c_str(), &sin6.sin6_addr);
  if (rc == 0) {
    return std::unexpected(std::make_error_code(std::errc::invalid_argument));
  } else if (rc == -1) {
    return std::unexpected(std::error_code(errno, std::generic_category()));
  }
  return endpoint(&sin6, sizeof(sin6));
}

std::expected<endpoint, std::error_code> endpoint::un(const std::string& path,
                                                      bool is_abstract) {
  struct sockaddr_un sun{};
  sun.sun_family = AF_UNIX;
  constexpr std::size_t sun_path_offset =
      offsetof(struct sockaddr_un, sun_path);
  if (path.empty()) {
    return endpoint(&sun, sun_path_offset);
  }

  constexpr std::size_t sun_path_size = sizeof(sun.sun_path);
  const std::size_t max_path_len = sun_path_size - (is_abstract ? 1 : 0);
  char* path_begin = is_abstract ? sun.sun_path + 1 : sun.sun_path;
  const std::size_t path_len = std::min(max_path_len, path.size());
  std::memcpy(path_begin, path.c_str(), path_len);
  return endpoint(&sun, static_cast<socklen_t>(sun_path_offset + path_len +
                                               (is_abstract ? 1 : 0)));
}

}  // namespace knet

std::ostream& operator<<(std::ostream& os, const knet::endpoint& ep) {
  return os << ep.to_string();
}
