#ifndef KNET_RESOLVER_H_
#define KNET_RESOLVER_H_

#include <netdb.h>
#include <sys/socket.h>

#include <expected>
#include <string>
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
                      sa_family_t family, int socktype = SOCK_STREAM) {
    struct addrinfo hints{};
    hints.ai_family = family;  // AF_INET / AF_INET6 / AF_UNSPEC
    hints.ai_socktype = socktype;
    hints.ai_flags = AI_NUMERICSERV;
    return resolver::resolve_base(host, port, hints);
  }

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
      int socktype = SOCK_STREAM) {
    struct addrinfo hints{};
    hints.ai_family = family;
    hints.ai_socktype = socktype;
    hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
    return resolver::resolve_base(local_host, port, hints);
  }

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
      const struct addrinfo& hints) {
    std::string name_buf;
    const char* name_ptr = nullptr;
    if (name.data() != nullptr) {
      name_buf.assign(name);
      name_ptr = name_buf.c_str();
    }

    std::string service_buf;
    const char* service_ptr = nullptr;
    if (service.data() != nullptr) {
      service_buf.assign(service);
      service_ptr = service_buf.c_str();
    }

    struct addrinfo* result{nullptr};
    int rc = getaddrinfo(name_ptr, service_ptr, &hints, &result);
    if (rc != 0) {
      return std::unexpected(knet::gai::error_code(rc));
    }
    std::vector<endpoint> endpoints;
    for (struct addrinfo* ai = result; ai; ai = ai->ai_next) {
      endpoints.emplace_back(ai->ai_addr, ai->ai_addrlen);
    }
    endpoints.shrink_to_fit();
    freeaddrinfo(result);  // Do not forget!!!
    return endpoints;
  }
};

}  // namespace knet

#endif  // !KNET_RESOLVER_H_
