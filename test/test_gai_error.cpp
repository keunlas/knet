#ifdef NDEBUG
#error "test_gai_error.cpp must be compiled with assertions enabled"
#endif

#include <netdb.h>

#include <cassert>
#include <cerrno>
#include <string>
#include <string_view>
#include <system_error>
#include <type_traits>

#include "knet/details/gai_error.h"

namespace {

static_assert(std::is_error_code_enum_v<knet::gai::errc>);
static_assert(noexcept(knet::gai::error_code(0)));
static_assert(noexcept(
    knet::gai::make_error_code(knet::gai::errc::name_or_service_unknown)));

void test_error_category_identity_and_name() {
  const auto& first = knet::gai::error_category();
  const auto& second = knet::gai::error_category();

  assert(&first == &second);
  assert(std::string_view(first.name()) == "netdb.gai");
}

void test_category_message() {
  const auto& category = knet::gai::error_category();
  const int raw_error =
      static_cast<int>(knet::gai::errc::name_or_service_unknown);
  const char* expected = ::gai_strerror(raw_error);

  assert(expected != nullptr);
  assert(category.message(raw_error) == expected);
  assert(!category.message(raw_error).empty());
}

void test_make_error_code() {
  const std::error_code ec =
      knet::gai::make_error_code(knet::gai::errc::address_family_not_supported);

  assert(ec.value() == EAI_FAMILY);
  assert(ec.category() == knet::gai::error_category());
  assert(ec == knet::gai::errc::address_family_not_supported);
  assert(!ec.message().empty());
}

void test_error_code_conversion() {
  const std::error_code empty = knet::gai::error_code(0);
  assert(!empty);
  assert(empty.value() == 0);
  assert(empty.category() == std::system_category());

  const std::error_code family = knet::gai::error_code(EAI_FAMILY);
  assert(family == knet::gai::make_error_code(
                       knet::gai::errc::address_family_not_supported));
  assert(family.category() == knet::gai::error_category());
}

void test_system_error_uses_errno_and_generic_category() {
  errno = EPIPE;
  const std::error_code ec = knet::gai::error_code(EAI_SYSTEM);
  errno = 0;

  assert(ec == std::error_code(EPIPE, std::generic_category()));
  assert(ec.category() == std::generic_category());
}

}  // namespace

int main() {
  test_error_category_identity_and_name();
  test_category_message();
  test_make_error_code();
  test_error_code_conversion();
  test_system_error_uses_errno_and_generic_category();
  return 0;
}
