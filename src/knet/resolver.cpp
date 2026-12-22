#include "knet/resolver.h"

#include <netdb.h>
#include <sys/socket.h>

#include <expected>
#include <string>
#include <string_view>
#include <system_error>
#include <vector>

#include "knet/details/gai_error.h"

namespace knet {

std::expected<std::vector<endpoint>, std::error_code>
resolver::resolve_for_connect(std::string_view host, std::string_view port,
                              sa_family_t family, int socktype) {
  struct addrinfo hints{};
  hints.ai_family = family;  // AF_INET / AF_INET6 / AF_UNSPEC
  hints.ai_socktype = socktype;
  hints.ai_flags = AI_NUMERICSERV;
  return resolver::resolve_base(host, port, hints);
}

std::expected<std::vector<endpoint>, std::error_code>
resolver::resolve_for_bind(std::string_view local_host, std::string_view port,
                           sa_family_t family, int socktype) {
  struct addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = socktype;
  hints.ai_flags = AI_PASSIVE | AI_NUMERICSERV;
  return resolver::resolve_base(local_host, port, hints);
}

std::expected<std::vector<endpoint>, std::error_code> resolver::resolve(
    std::string_view name, std::string_view service, sa_family_t family,
    int socktype, int flags) {
  struct addrinfo hints{};
  hints.ai_family = family;
  hints.ai_socktype = socktype;
  hints.ai_flags = flags;
  return resolver::resolve_base(name, service, hints);
}

std::expected<std::vector<endpoint>, std::error_code> resolver::resolve_base(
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

}  // namespace knet
