#ifndef KNET_RESOLVER_H_
#define KNET_RESOLVER_H_

#include <netdb.h>
#include <sys/socket.h>

#include <expected>
#include <string_view>
#include <system_error>
#include <vector>

#include "knet/details/gai_error.h"
#include "knet/endpoint.h"

namespace knet {

/**
 * @brief Stateless host/service resolver built on `getaddrinfo()`.
 */
class resolver {
 public:
  /**
   * @brief Resolve a remote host and port into endpoints for `connect()`.
   *
   * Builds hints with `AI_NUMERICSERV` and without `AI_PASSIVE`. Passing a
   * default-constructed `std::string_view{}` as `host` makes `getaddrinfo()`
   * receive a null node and produce loopback addresses.
   *
   * @param host Host name or numeric address string, or a default-constructed
   *        `std::string_view{}` for loopback addresses.
   * @param port Numeric port string; service names are rejected because
   *        `AI_NUMERICSERV` is set.
   * @param family Address family: `AF_INET`, `AF_INET6`, or `AF_UNSPEC`.
   * @param socktype Socket type, defaults to `SOCK_STREAM`.
   * @return Resolved endpoints on success, or the `getaddrinfo()` error code.
   */
  static std::expected<std::vector<endpoint>, std::error_code>
  resolve_for_connect(std::string_view host, std::string_view port,
                      sa_family_t family, int socktype = SOCK_STREAM);

  /**
   * @brief Resolve a local address and port into endpoints for `bind()`.
   *
   * Builds hints with `AI_PASSIVE | AI_NUMERICSERV`. Passing a
   * default-constructed `std::string_view{}` as `local_host` makes
   * `getaddrinfo()` receive a null node, producing wildcard addresses
   * (`0.0.0.0` for IPv4, `::` for IPv6).
   *
   * @param local_host Local address string, or a default-constructed
   *        `std::string_view{}` for the wildcard address.
   * @param port Numeric port string; service names are rejected because
   *        `AI_NUMERICSERV` is set.
   * @param family Address family: `AF_INET`, `AF_INET6`, or `AF_UNSPEC`.
   * @param socktype Socket type, defaults to `SOCK_STREAM`.
   * @return Resolved endpoints on success, or the `getaddrinfo()` error code.
   */
  static std::expected<std::vector<endpoint>, std::error_code> resolve_for_bind(
      std::string_view local_host, std::string_view port, sa_family_t family,
      int socktype = SOCK_STREAM);

  /**
   * @brief Resolve a host and service into endpoints.
   *
   * Provides a general-purpose wrapper around `getaddrinfo()` with
   * caller-supplied hints. Unlike `resolve_for_connect()` and
   * `resolve_for_bind()`, this method does not force `AI_PASSIVE` or
   * `AI_NUMERICSERV`, so service names are accepted unless `flags` includes
   * `AI_NUMERICSERV`.
   *
   * Passing a default-constructed `std::string_view{}` as `name` or `service`
   * passes a null pointer to `getaddrinfo()`. The resulting address for a null
   * `name` depends on `flags`: loopback addresses when `AI_PASSIVE` is absent,
   * or wildcard addresses when `AI_PASSIVE` is set.
   *
   * @param name Host name or numeric address string, or a default-constructed
   *        `std::string_view{}` to pass a null node.
   * @param service Service name or numeric port string; a default-constructed
   *        `std::string_view{}` passes a null service.
   * @param family Address family: `AF_INET`, `AF_INET6`, or `AF_UNSPEC`.
   * @param socktype Socket type, such as `SOCK_STREAM` or `SOCK_DGRAM`; `0`
   *        leaves the socket type unspecified.
   * @param flags Bitmask of `getaddrinfo()` flags, such as `AI_PASSIVE`,
   *        `AI_NUMERICHOST`, `AI_NUMERICSERV`, or `AI_ALL`.
   * @return Resolved endpoints on success, or the `getaddrinfo()` error code.
   */
  static std::expected<std::vector<endpoint>, std::error_code> resolve(
      std::string_view name, std::string_view service = {},
      sa_family_t family = AF_UNSPEC, int socktype = 0, int flags = 0);

 private:
  /**
   * @brief Resolve a NAME and SERVICE into a list of endpoints.
   *
   * Uses `getaddrinfo()` with the supplied hints.
   *
   * @param name Host name or numeric address string; a default-constructed
   *        `std::string_view{}` is passed to `getaddrinfo()` as a null node.
   * @param service Service name or numeric port string; a default-constructed
   *        `std::string_view{}` is passed to `getaddrinfo()` as a null service.
   *        The public helpers set `AI_NUMERICSERV`, so service names are
   *        rejected there.
   * @param hints Address resolution hints passed to `getaddrinfo()`.
   * @return Resolved endpoints on success, or the `getaddrinfo()` error code
   *         on failure.
   */
  static std::expected<std::vector<endpoint>, std::error_code> resolve_base(
      std::string_view name, std::string_view service,
      const struct addrinfo& hints);
};

}  // namespace knet

#endif  // !KNET_RESOLVER_H_
