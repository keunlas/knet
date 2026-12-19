#ifndef KNET_DETAILS_GAI_ERROR_H_
#define KNET_DETAILS_GAI_ERROR_H_

#include <netdb.h>

#include <cerrno>
#include <string>
#include <system_error>
#include <type_traits>

namespace knet::gai {

/**
 * @brief Custom `knet::gai::errc` for netdb's getaddrinfo
 *
 */
enum class errc {
  /* Invalid value for `ai_flags' field.  */
  invalid_addrinfo_flags = EAI_BADFLAGS,
  /* NAME or SERVICE is unknown.  */
  name_or_service_unknown = EAI_NONAME,
  /* Temporary failure in name resolution.  */
  temporary_failure_try_again = EAI_AGAIN,
  /* Non-recoverable failure in name res.  */
  non_recoverable_failure = EAI_FAIL,
  /* `ai_family' not supported.  */
  address_family_not_supported = EAI_FAMILY,
  /* `ai_socktype' not supported.  */
  socket_type_not_supported = EAI_SOCKTYPE,
  /* SERVICE not supported for `ai_socktype'.  */
  service_not_supported = EAI_SERVICE,
  /* Memory allocation failure.  */
  not_enough_memory = EAI_MEMORY,
  /* System error returned in `errno'.  */
  system_error = EAI_SYSTEM,
  /* Argument buffer overflow.  */
  argument_buffer_overflow = EAI_OVERFLOW,
#ifdef __USE_GNU
  /* No address associated with NAME.  */
  no_address = EAI_NODATA,
  /* Address family for NAME not supported.  */
  address_family_not_supported_for_name = EAI_ADDRFAMILY,
  /* Processing request in progress.  */
  operation_in_progress = EAI_INPROGRESS,
  /* Request canceled.  */
  operation_canceled = EAI_CANCELED,
  /* Request not canceled.  */
  operation_not_canceled = EAI_NOTCANCELED,
  /* All requests done.  */
  all_done = EAI_ALLDONE,
  /* Interrupted by a signal.  */
  interrupted = EAI_INTR,
  /* IDN encoding failed.  */
  idn_encoding_failed = EAI_IDN_ENCODE
#endif
};

/**
 * @brief Custom `knet::gai::error_category_t` for netdb's getaddrinfo
 *
 */
class error_category_t : public std::error_category {
 public:
  const char* name() const noexcept override { return "netdb.gai"; }
  std::string message(int ev) const override {
    const char* s = ::gai_strerror(ev);
    return s ? std::string(s) : "unknown getaddrinfo error";
  }
};

/**
 * @brief Ensure that the underlying addresses of
 * the `knet::gai::error_category_t` objects are identical.
 *
 */
inline const std::error_category& error_category() noexcept {
  static const knet::gai::error_category_t instance;
  return instance;
}

/**
 * @brief For `ec == knet::gai::errc::again` syntactic sugar
 *
 */
inline std::error_code make_error_code(knet::gai::errc e) noexcept {
  return {static_cast<int>(e), knet::gai::error_category()};
}

/**
 * @brief Get std::error_code from getaddrinfo's return code
 *
 * @param rc return code from getaddrinfo()
 * @return std::error_code
 */
inline std::error_code error_code(int rc) noexcept {
  if (rc == 0) return {};
  if (rc == EAI_SYSTEM) return {errno, std::generic_category()};
  return make_error_code(static_cast<knet::gai::errc>(rc));
}

}  // namespace knet::gai

/**
 * @brief Specified template for `ec == knet::gai::errc::again` syntactic sugar
 *
 */
template <>
struct std::is_error_code_enum<knet::gai::errc> : std::true_type {};

#endif  // !KNET_DETAILS_GAI_ERROR_H_
