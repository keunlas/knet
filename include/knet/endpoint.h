#ifndef KNET_ENDPOINT_H_
#define KNET_ENDPOINT_H_

#include <arpa/inet.h>
#include <netinet/in.h>
#include <sys/socket.h>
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

/**
 * @brief Represents a network endpoint.
 *
 * Stores a socket address in a `sockaddr_storage` structure, which is large
 * enough to hold addresses of any supported address family.
 */
class endpoint {
 public:
  /**
   * @brief Construct a zero-initialized endpoint.
   *
   * The address storage is zero-initialized, so `family()` reports
   * `AF_UNSPEC`, and `socklen()` reports `sizeof(sockaddr_storage)`.
   */
  endpoint() = default;

  /**
   * @brief Construct an endpoint by copying a `sockaddr_storage`.
   *
   * Copies the supplied storage as-is and sets the stored address length to
   * `ss_len`, so `socklen()` reports `ss_len`.
   *
   * @param ss Socket address storage to copy.
   * @param ss_len Length of the socket address stored in `ss`, in bytes.
   *        Defaults to `sizeof(sockaddr_storage)`; pass a smaller value when
   *        the address occupies only part of the storage (e.g., a shorter
   *        `sockaddr_un`).
   */
  endpoint(const struct sockaddr_storage& ss,
           const socklen_t ss_len = sizeof(struct sockaddr_storage))
      : ss_(ss), ss_len_(ss_len) {
    if (ss_len_ > sizeof(ss_)) {
      auto ec = std::make_error_code(std::errc::invalid_argument);
      throw std::system_error(ec, "socklen too large");
    }
  }

  /**
   * @brief Construct an endpoint by copying a raw socket address.
   *
   * @tparam T Type of the source socket address (e.g., `sockaddr`,
   *         `sockaddr_in`, `sockaddr_in6`, `sockaddr_un`).
   * @param sa Pointer to the source socket address.
   * @param sa_len Size of the source socket address in bytes.
   * @throws std::system_error if `sa_len` is larger than
   *         `sizeof(sockaddr_storage)` or `sa` is null,
   *         with `std::errc::invalid_argument`.
   */
  template <typename T>
  endpoint(T* sa, const socklen_t sa_len) {
    if (!sa) {
      auto ec = std::make_error_code(std::errc::invalid_argument);
      throw std::system_error(ec, "sockaddr is null");
    }

    if (sa_len > sizeof(ss_)) {
      auto ec = std::make_error_code(std::errc::invalid_argument);
      throw std::system_error(ec, "socklen too large");
    }

    std::memcpy(&ss_, sa, sa_len);
    ss_len_ = sa_len;
  }

  /**
   * @brief Get the address as a generic read-only `sockaddr` pointer.
   *
   * @return Pointer to the stored socket address.
   */
  inline const struct sockaddr* addr() const noexcept {
    return reinterpret_cast<const struct sockaddr*>(&ss_);
  }

  /**
   * @brief Get the address as a mutable generic `sockaddr` pointer.
   *
   * @return Pointer to the stored socket address.
   */
  inline struct sockaddr* addr() noexcept {
    return reinterpret_cast<struct sockaddr*>(&ss_);
  }

  /**
   * @brief Get the address family.
   *
   * @return Address family (e.g., `AF_INET` or `AF_INET6`).
   */
  inline sa_family_t family() const noexcept { return ss_.ss_family; }

  /**
   * @brief Get the socket address length in bytes.
   *
   * @return The stored address length: `ss_len` for the `sockaddr_storage`
   *         constructor (defaulting to `sizeof(sockaddr_storage)`), `sa_len`
   *         for the pointer-and-length constructor, or
   *         `sizeof(sockaddr_storage)` for a default-constructed endpoint.
   */
  inline socklen_t socklen() const noexcept { return ss_len_; }

  /**
   * @brief Format the endpoint as a human-readable string.
   *
   * Formats IPv4 endpoints as numeric `host:port` and IPv6 endpoints as
   * `[host]:port` (using `NI_NUMERICHOST | NI_NUMERICSERV`). Unix domain
   * endpoints are formatted as `@name` for the Linux abstract namespace or as
   * the filesystem path. A Unix endpoint whose address length does not extend
   * into `sun_path` becomes `<unnamed>`. Unsupported address families become
   * `<unknown family=...>`, and failures from `getnameinfo()` become
   * `<error message>`.
   *
   * @return String representation of the endpoint.
   */
  inline std::string to_string() const {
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
    else if (family() == AF_UNIX) {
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

 public:
  /**
   * @brief Construct an IPv4 endpoint from a numeric address and port.
   *
   * Parses `address` with `inet_pton(AF_INET, ...)`; hostnames and IPv6
   * literals are rejected. The port is converted to network byte order and
   * stored in a `sockaddr_in`.
   *
   * @param address IPv4 address in dotted-decimal notation (e.g.,
   *        `"192.0.2.1"`).
   * @param port Port number in host byte order.
   * @return An `AF_INET` endpoint with `socklen() == sizeof(sockaddr_in)` on
   *         success; `std::errc::invalid_argument` if `address` is not a valid
   *         IPv4 address; or the current `errno` in the generic category if
   *         `inet_pton()` fails.
   */
  static inline std::expected<knet::endpoint, std::error_code> in4(
      const std::string& address, std::uint16_t port) {
    struct sockaddr_in sin{.sin_family = AF_INET, .sin_port = ::htons(port)};
    const int rc = ::inet_pton(AF_INET, address.c_str(), &sin.sin_addr);
    if (rc == 0) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    } else if (rc == -1) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return knet::endpoint(&sin, sizeof(sin));
  }

  /**
   * @brief Construct an IPv6 endpoint from a numeric address and port.
   *
   * Parses `address` with `inet_pton(AF_INET6, ...)`; hostnames and IPv4
   * literals are rejected. The port is converted to network byte order and
   * stored in a `sockaddr_in6`.
   *
   * @param address IPv6 address in standard text notation (e.g.,
   *        `"2001:db8::1"`).
   * @param port Port number in host byte order.
   * @return An `AF_INET6` endpoint with `socklen() == sizeof(sockaddr_in6)` on
   *         success; `std::errc::invalid_argument` if `address` is not a valid
   *         IPv6 address; or the current `errno` in the generic category if
   *         `inet_pton()` fails.
   */
  static inline std::expected<knet::endpoint, std::error_code> in6(
      const std::string& address, std::uint16_t port) {
    struct sockaddr_in6 sin6{.sin6_family = AF_INET6,
                             .sin6_port = ::htons(port)};
    const int rc = ::inet_pton(AF_INET6, address.c_str(), &sin6.sin6_addr);
    if (rc == 0) {
      return std::unexpected(std::make_error_code(std::errc::invalid_argument));
    } else if (rc == -1) {
      return std::unexpected(std::error_code(errno, std::generic_category()));
    }
    return knet::endpoint(&sin6, sizeof(sin6));
  }

  /**
   * @brief Construct a Unix domain endpoint from a socket path.
   *
   * Initializes a `sockaddr_un` with `AF_UNIX`. When `is_abstract` is
   * `false`, `path` is copied to `sun_path` as a filesystem pathname. When
   * `is_abstract` is `true`, `path` is encoded in the Linux abstract
   * namespace by setting `sun_path[0]` to `'\0'` and copying `path` starting
   * at `sun_path[1]`; `path` must not include that leading null byte itself.
   *
   * If `path` is empty, an unnamed endpoint with
   * `socklen() == offsetof(sockaddr_un, sun_path)` is returned and
   * `is_abstract` has no effect. Otherwise, the path is truncated to fit
   * `sun_path`, leaving one byte for the leading null byte in the abstract
   * namespace.
   *
   * @param path Filesystem pathname or abstract socket name.
   * @param is_abstract `true` to encode `path` in the Linux abstract
   *        namespace, or `false` (the default) for a filesystem pathname.
   * @return An `AF_UNIX` endpoint whose `socklen()` is
   *         `offsetof(sockaddr_un, sun_path) + copied_length`, plus one for
   *         the leading null byte when `is_abstract` is `true`.
   */
  static inline std::expected<knet::endpoint, std::error_code> un(
      const std::string& path, bool is_abstract = false) {
    struct sockaddr_un sun{.sun_family = AF_UNIX};
    constexpr std::size_t sun_path_offset =
        offsetof(struct sockaddr_un, sun_path);
    if (path.empty()) {
      return knet::endpoint(&sun, sun_path_offset);
    }

    constexpr std::size_t sun_path_size = sizeof(sun.sun_path);
    const std::size_t max_path_len = sun_path_size - (is_abstract ? 1 : 0);
    char* path_begin = is_abstract ? sun.sun_path + 1 : sun.sun_path;
    const std::size_t path_len = std::min(max_path_len, path.size());
    std::memcpy(path_begin, path.c_str(), path_len);
    return knet::endpoint(&sun,
                          static_cast<socklen_t>(sun_path_offset + path_len +
                                                 (is_abstract ? 1 : 0)));
  }

 private:
  /// Underlying socket address storage.
  struct sockaddr_storage ss_{};

  /// Length of the socket address stored in `ss_`, in bytes. Defaults to
  /// `sizeof(sockaddr_storage)`.
  socklen_t ss_len_{sizeof(struct sockaddr_storage)};
};

}  // namespace knet

/**
 * @brief `std::formatter` specialization for `knet::endpoint`.
 *
 * Enables formatting endpoints with `std::format()`, delegating to
 * `endpoint::to_string()`.
 */
template <>
struct std::formatter<knet::endpoint> : std::formatter<std::string> {
  /**
   * @brief Format an endpoint into the given format context.
   *
   * @tparam C Format context type.
   * @param ep Endpoint to format.
   * @param ctx Format context to write the formatted endpoint into.
   * @return Iterator past the end of the output written to `ctx`.
   */
  template <typename C>
  auto format(const knet::endpoint& ep, C& ctx) const {
    return std::formatter<std::string>::format(ep.to_string(), ctx);
  }
};

/**
 * @brief Output stream insertion operator for `knet::endpoint`.
 *
 * Writes `endpoint::to_string()` to the stream.
 *
 * @param os Output stream to write to.
 * @param ep Endpoint to write.
 * @return Reference to `os`.
 */
inline std::ostream& operator<<(std::ostream& os, const knet::endpoint& ep) {
  return os << ep.to_string();
}

#endif  // !KNET_ENDPOINT_H_
