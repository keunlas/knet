#include <netdb.h>

#include <cerrno>
#include <initializer_list>
#include <string>
#include <system_error>
#include <type_traits>

#include "knet/details/gai_error.h"
#include "test_support.h"

namespace {

static_assert(std::is_error_code_enum_v<knet::gai::errc>);
static_assert(static_cast<int>(knet::gai::errc::invalid_addrinfo_flags) ==
              EAI_BADFLAGS);
static_assert(static_cast<int>(knet::gai::errc::name_or_service_unknown) ==
              EAI_NONAME);
static_assert(static_cast<int>(knet::gai::errc::temporary_failure_try_again) ==
              EAI_AGAIN);
static_assert(static_cast<int>(knet::gai::errc::non_recoverable_failure) ==
              EAI_FAIL);
static_assert(static_cast<int>(knet::gai::errc::address_family_not_supported) ==
              EAI_FAMILY);
static_assert(static_cast<int>(knet::gai::errc::socket_type_not_supported) ==
              EAI_SOCKTYPE);
static_assert(static_cast<int>(knet::gai::errc::service_not_supported) ==
              EAI_SERVICE);
static_assert(static_cast<int>(knet::gai::errc::not_enough_memory) ==
              EAI_MEMORY);
static_assert(static_cast<int>(knet::gai::errc::system_error) == EAI_SYSTEM);
static_assert(static_cast<int>(knet::gai::errc::argument_buffer_overflow) ==
              EAI_OVERFLOW);

#ifdef __USE_GNU
static_assert(static_cast<int>(knet::gai::errc::no_address) == EAI_NODATA);
static_assert(
    static_cast<int>(knet::gai::errc::address_family_not_supported_for_name) ==
    EAI_ADDRFAMILY);
static_assert(static_cast<int>(knet::gai::errc::operation_in_progress) ==
              EAI_INPROGRESS);
static_assert(static_cast<int>(knet::gai::errc::operation_canceled) ==
              EAI_CANCELED);
static_assert(static_cast<int>(knet::gai::errc::operation_not_canceled) ==
              EAI_NOTCANCELED);
static_assert(static_cast<int>(knet::gai::errc::all_done) == EAI_ALLDONE);
static_assert(static_cast<int>(knet::gai::errc::interrupted) == EAI_INTR);
static_assert(static_cast<int>(knet::gai::errc::idn_encoding_failed) ==
              EAI_IDN_ENCODE);
#endif

static_assert(noexcept(
    knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown)));
static_assert(noexcept(knet::gai::error_code(0)));

void test_category_identity_and_name() {
  const auto& first = knet::gai::error_category();
  const auto& second = knet::gai::error_category();

  REQUIRE_EQ(&first, &second);
  REQUIRE_EQ(std::string(first.name()), "netdb.gai");
}

void test_enum_conversion_and_category() {
  const std::initializer_list<knet::gai::errc> errors = {
      knet::gai::errc::invalid_addrinfo_flags,
      knet::gai::errc::name_or_service_unknown,
      knet::gai::errc::temporary_failure_try_again,
      knet::gai::errc::non_recoverable_failure,
      knet::gai::errc::address_family_not_supported,
      knet::gai::errc::socket_type_not_supported,
      knet::gai::errc::service_not_supported,
      knet::gai::errc::not_enough_memory,
      knet::gai::errc::system_error,
      knet::gai::errc::argument_buffer_overflow,
  };

  for (const auto error : errors) {
    const std::error_code implicit = error;
    const std::error_code explicit_code = knet::gai::make_error_code(error);

    REQUIRE_EQ(implicit, explicit_code);
    REQUIRE_EQ(&implicit.category(), &knet::gai::error_category());
    REQUIRE_EQ(implicit.value(), static_cast<int>(error));
    REQUIRE_FALSE(implicit.message().empty());
  }
}

void test_messages_match_gai_strerror() {
  for (const int value :
       {EAI_BADFLAGS, EAI_NONAME, EAI_AGAIN, EAI_FAMILY, EAI_SOCKTYPE,
        EAI_SERVICE, EAI_MEMORY, EAI_OVERFLOW}) {
    const auto message = knet::gai::error_category().message(value);
    const char* system_message = ::gai_strerror(value);
    REQUIRE(system_message != nullptr);
    REQUIRE_EQ(message, std::string(system_message));
  }

  const std::string unknown_message =
      knet::gai::error_category().message(12345);
  REQUIRE_FALSE(unknown_message.empty());
}

void test_zero_and_error_code_conversion() {
  const auto success = knet::gai::error_code(0);
  REQUIRE_FALSE(success);

  const auto failed = knet::gai::error_code(EAI_NONAME);
  REQUIRE_EQ(failed, knet::gai::make_error_code(
                         knet::gai::errc::name_or_service_unknown));
  REQUIRE_EQ(&failed.category(), &knet::gai::error_category());

  const auto unknown = knet::gai::error_code(12345);
  REQUIRE_EQ(&unknown.category(), &knet::gai::error_category());
  REQUIRE_EQ(unknown.value(), 12345);
  REQUIRE_FALSE(unknown.message().empty());
}

void test_system_error_uses_errno_and_generic_category() {
  errno = EACCES;
  const auto error = knet::gai::error_code(EAI_SYSTEM);

  REQUIRE_EQ(error.value(), EACCES);
  REQUIRE_EQ(&error.category(), &std::generic_category());
  REQUIRE_EQ(error.message(),
             std::error_code(EACCES, std::generic_category()).message());
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"category identity and name", test_category_identity_and_name},
      {"enum conversion and category", test_enum_conversion_and_category},
      {"messages match gai_strerror", test_messages_match_gai_strerror},
      {"zero and arbitrary code conversion",
       test_zero_and_error_code_conversion},
      {"EAI_SYSTEM uses errno and generic category",
       test_system_error_uses_errno_and_generic_category},
  });
}
