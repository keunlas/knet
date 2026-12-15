#ifndef KNET_ENDPOINT_H_
#define KNET_ENDPOINT_H_

#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/un.h>

#include <algorithm>
#include <cstring>
#include <format>
#include <ostream>
#include <string>

#include "knet/details/gai_error.h"

/**
 * @brief endpoint
 *
 */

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
   * @brief Construct an endpoint by copying a raw socket address.
   *
   * @tparam T Type of the source socket address (e.g., `sockaddr`,
   *         `sockaddr_in`, `sockaddr_in6`, `sockaddr_un`).
   * @param sa Pointer to the source socket address.
   * @param sa_len Size of the source socket address in bytes.
   * @throws std::system_error if `sa_len` is larger than
   *         `sizeof(sockaddr_storage)`, with `std::errc::invalid_argument`.
   */
  template <typename T>
  endpoint(T* sa, const socklen_t sa_len) {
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
   * @return Length passed when the endpoint was constructed.
   */
  inline socklen_t socklen() const noexcept { return ss_len_; }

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
      constexpr auto max_path_len = sizeof(sun->sun_path);

      // Linux abstract namespace
      if (sun->sun_path[0] == '\0') {
        auto len = std::min(max_path_len - 1, std::strlen(sun->sun_path + 1));
        return std::format("@{}", std::string(sun->sun_path + 1, len));
      }

      // sun_path may not end with '\0' when unix sock file
      // pathname's length too long.
      auto len = std::min(max_path_len, std::strlen(sun->sun_path + 1));
      return std::string(sun->sun_path, len);
    }

    // Fallback
    return std::format("<unknown family={}>", family());
  }

 private:
  /// Underlying socket address storage.
  struct sockaddr_storage ss_{};

  /// Length of the socket address stored in `ss_`, in bytes.
  socklen_t ss_len_{};
};

}  // namespace knet

/**
 * @brief Specified template for `std::format("{}", endpoint_obj)`
 *
 */
template <>
struct std::formatter<knet::endpoint> : std::formatter<std::string> {
  template <class Ctx>
  auto format(const knet::endpoint& ep, Ctx& ctx) const {
    return std::formatter<std::string>::format(ep.to_string(), ctx);
  }
};

/**
 * @brief Overload the output stream operator
 *
 */
inline std::ostream& operator<<(std::ostream& os, const knet::endpoint& ep) {
  return os << ep.to_string();
}

#endif  // !KNET_ENDPOINT_H_
