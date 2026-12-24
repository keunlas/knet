#include <netinet/in.h>
#include <sys/socket.h>
#include <sys/uio.h>

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <span>
#include <string>
#include <type_traits>
#include <utility>

#include "knet/endpoint.h"
#include "knet/socket_message.h"
#include "test_support.h"

namespace {

using int_control = knet::sockmsg_control<SOL_SOCKET, SO_REUSEADDR, int>;
using byte_control = knet::sockmsg_control<IPPROTO_IP, IP_TTL, unsigned char>;
using wide_control =
    knet::sockmsg_control<SOL_SOCKET, SCM_RIGHTS, std::uint64_t>;

static_assert(std::is_base_of_v<iovec, knet::sockmsg_iobuf>);
static_assert(std::is_standard_layout_v<knet::sockmsg_iobuf>);
static_assert(sizeof(knet::sockmsg_iobuf) == sizeof(iovec));
static_assert(alignof(knet::sockmsg_iobuf) == alignof(iovec));
static_assert(std::is_convertible_v<iovec, knet::sockmsg_iobuf>);
static_assert(std::is_convertible_v<knet::sockmsg_iobuf, iovec>);
static_assert(noexcept(std::declval<knet::sockmsg_iobuf&>() += 1));
static_assert(noexcept(std::declval<const knet::sockmsg_iobuf&>() + 1));

static_assert(knet::is_control_message<int_control>::value);
static_assert(!knet::is_control_message<const int_control>::value);
static_assert(!knet::is_control_message<int_control&>::value);
static_assert(!knet::is_control_message<int>::value);

static_assert(!std::is_copy_constructible_v<knet::sockmsg_header>);
static_assert(!std::is_copy_assignable_v<knet::sockmsg_header>);
static_assert(std::is_nothrow_move_constructible_v<knet::sockmsg_header>);
static_assert(std::is_nothrow_move_assignable_v<knet::sockmsg_header>);
static_assert(
    std::is_same_v<decltype(std::declval<knet::sockmsg_header&>().msghdr()),
                   msghdr*>);
static_assert(std::is_same_v<
              decltype(std::declval<const knet::sockmsg_header&>().msghdr()),
              const msghdr*>);

void test_iobuf_construction_and_conversion() {
  const knet::sockmsg_iobuf empty;
  REQUIRE(empty.data() == nullptr);
  REQUIRE_EQ(empty.size(), 0U);

  std::array<char, 8> storage{};
  knet::sockmsg_iobuf view(storage.data(), storage.size());
  REQUIRE_EQ(view.data(), static_cast<void*>(storage.data()));
  REQUIRE_EQ(view.size(), storage.size());

  const iovec raw{storage.data(), 5};
  const knet::sockmsg_iobuf implicit = raw;
  const auto explicit_conversion = static_cast<knet::sockmsg_iobuf>(raw);
  REQUIRE_EQ(implicit.iov_base, raw.iov_base);
  REQUIRE_EQ(implicit.iov_len, raw.iov_len);
  REQUIRE_EQ(explicit_conversion.iov_base, raw.iov_base);
  REQUIRE_EQ(explicit_conversion.iov_len, raw.iov_len);

  const iovec& as_base = implicit;
  REQUIRE_EQ(as_base.iov_base, raw.iov_base);
  REQUIRE_EQ(as_base.iov_len, raw.iov_len);
}

void test_iobuf_advancement_saturates() {
  std::array<char, 8> storage{};
  knet::sockmsg_iobuf view(storage.data(), storage.size());

  const auto shifted = view + 3;
  REQUIRE_EQ(view.data(), static_cast<void*>(storage.data()));
  REQUIRE_EQ(view.size(), 8U);
  REQUIRE_EQ(shifted.data(), static_cast<void*>(storage.data() + 3));
  REQUIRE_EQ(shifted.size(), 5U);

  view += 2;
  REQUIRE_EQ(view.data(), static_cast<void*>(storage.data() + 2));
  REQUIRE_EQ(view.size(), 6U);

  view += 6;
  const void* const end = storage.data() + storage.size();
  REQUIRE_EQ(view.data(), end);
  REQUIRE_EQ(view.size(), 0U);

  view += 100;
  REQUIRE_EQ(view.data(), end);
  REQUIRE_EQ(view.size(), 0U);

  const knet::sockmsg_iobuf empty;
  const auto empty_shifted = empty + 10;
  REQUIRE(empty_shifted.data() == nullptr);
  REQUIRE_EQ(empty_shifted.size(), 0U);
}

void test_control_message_properties() {
  const int_control control(37);

  REQUIRE_EQ(int_control::cmsg_level(), SOL_SOCKET);
  REQUIRE_EQ(int_control::cmsg_type(), static_cast<int>(SO_REUSEADDR));
  REQUIRE_EQ(int_control::payload_size(), sizeof(int));
  REQUIRE_EQ(int_control::cmsg_len(), CMSG_LEN(sizeof(int)));
  REQUIRE_EQ(int_control::cmsg_space(), CMSG_SPACE(sizeof(int)));
  REQUIRE_EQ(control.payload(), 37);
}

void test_payload_only_headers() {
  std::array<char, 12> storage{};
  knet::sockmsg_iobuf single(storage.data(), storage.size());
  knet::sockmsg_header single_header(single);

  msghdr* raw = single_header.msghdr();
  REQUIRE_EQ(raw->msg_name, nullptr);
  REQUIRE_EQ(raw->msg_namelen, 0U);
  REQUIRE_EQ(raw->msg_iov, static_cast<iovec*>(&single));
  REQUIRE_EQ(raw->msg_iovlen, 1U);
  REQUIRE_EQ(raw->msg_controllen, 0U);
  REQUIRE_EQ(raw->msg_flags, 0);

  const knet::sockmsg_header& const_header = single_header;
  REQUIRE_EQ(const_header.msghdr(), static_cast<const msghdr*>(raw));

  std::array<knet::sockmsg_iobuf, 3> views{
      knet::sockmsg_iobuf(storage.data(), 2),
      knet::sockmsg_iobuf(storage.data() + 2, 4),
      knet::sockmsg_iobuf(storage.data() + 6, 6),
  };
  std::span<knet::sockmsg_iobuf> span(views);
  knet::sockmsg_header scatter_gather_header(span);

  REQUIRE_EQ(scatter_gather_header.msghdr()->msg_iov,
             static_cast<iovec*>(views.data()));
  REQUIRE_EQ(scatter_gather_header.msghdr()->msg_iovlen, views.size());
  REQUIRE_EQ(scatter_gather_header.msghdr()->msg_name, nullptr);

  std::span<knet::sockmsg_iobuf> empty;
  knet::sockmsg_header empty_header(empty);
  REQUIRE_EQ(empty_header.msghdr()->msg_iov, nullptr);
  REQUIRE_EQ(empty_header.msghdr()->msg_iovlen, 0U);
}

void test_endpoint_headers() {
  auto destination = REQUIRE_VALUE(knet::endpoint::in4("127.0.0.1", 9000));
  std::array<char, 4> storage{};
  knet::sockmsg_iobuf view(storage.data(), storage.size());

  knet::sockmsg_header single_header(destination, view);
  REQUIRE_EQ(single_header.msghdr()->msg_name, destination.addr());
  REQUIRE_EQ(single_header.msghdr()->msg_namelen, destination.socklen());
  REQUIRE_EQ(single_header.msghdr()->msg_iov, static_cast<iovec*>(&view));
  REQUIRE_EQ(single_header.msghdr()->msg_iovlen, 1U);

  std::array<knet::sockmsg_iobuf, 2> views{
      knet::sockmsg_iobuf(storage.data(), 2),
      knet::sockmsg_iobuf(storage.data() + 2, 2),
  };
  std::span<knet::sockmsg_iobuf> span(views);
  knet::sockmsg_header span_header(destination, span);
  REQUIRE_EQ(span_header.msghdr()->msg_name, destination.addr());
  REQUIRE_EQ(span_header.msghdr()->msg_namelen, destination.socklen());
  REQUIRE_EQ(span_header.msghdr()->msg_iov, static_cast<iovec*>(views.data()));
  REQUIRE_EQ(span_header.msghdr()->msg_iovlen, views.size());
}

void test_control_serialization_order_and_payload() {
  std::array<char, 4> payload_storage{};
  knet::sockmsg_iobuf payload(payload_storage.data(), payload_storage.size());
  const std::size_t expected_control_length = int_control::cmsg_space() +
                                              byte_control::cmsg_space() +
                                              wide_control::cmsg_space();

  knet::sockmsg_header header(payload);
  {
    const int_control first(0x12345678);
    const byte_control second(64);
    const wide_control third(0x0102030405060708ULL);
    header = knet::sockmsg_header(payload, first, second, third);
  }

  msghdr* raw = header.msghdr();
  REQUIRE_EQ(raw->msg_controllen, expected_control_length);
  REQUIRE(raw->msg_control != nullptr);
  REQUIRE_EQ(raw->msg_iov, static_cast<iovec*>(&payload));
  REQUIRE_EQ(raw->msg_iovlen, 1U);

  cmsghdr* first = CMSG_FIRSTHDR(raw);
  REQUIRE(first != nullptr);
  REQUIRE_EQ(first->cmsg_level, SOL_SOCKET);
  REQUIRE_EQ(first->cmsg_type, static_cast<int>(SO_REUSEADDR));
  REQUIRE_EQ(first->cmsg_len, CMSG_LEN(sizeof(int)));
  int first_value = 0;
  std::memcpy(&first_value, CMSG_DATA(first), sizeof(first_value));
  REQUIRE_EQ(first_value, 0x12345678);

  cmsghdr* second = CMSG_NXTHDR(raw, first);
  REQUIRE(second != nullptr);
  REQUIRE_EQ(second->cmsg_level, IPPROTO_IP);
  REQUIRE_EQ(second->cmsg_type, static_cast<int>(IP_TTL));
  REQUIRE_EQ(second->cmsg_len, CMSG_LEN(sizeof(unsigned char)));
  REQUIRE_EQ(*reinterpret_cast<const unsigned char*>(CMSG_DATA(second)), 64);

  cmsghdr* third = CMSG_NXTHDR(raw, second);
  REQUIRE(third != nullptr);
  REQUIRE_EQ(third->cmsg_level, SOL_SOCKET);
  REQUIRE_EQ(third->cmsg_type, static_cast<int>(SCM_RIGHTS));
  REQUIRE_EQ(third->cmsg_len, CMSG_LEN(sizeof(std::uint64_t)));
  std::uint64_t third_value = 0;
  std::memcpy(&third_value, CMSG_DATA(third), sizeof(third_value));
  REQUIRE_EQ(third_value, 0x0102030405060708ULL);

  REQUIRE_EQ(CMSG_NXTHDR(raw, third), nullptr);
}

void test_control_padding_is_zeroed() {
  std::array<char, 2> payload_storage{};
  knet::sockmsg_iobuf payload(payload_storage.data(), payload_storage.size());
  const byte_control one_byte(0x7f);
  knet::sockmsg_header header(payload, one_byte);

  const msghdr* raw = header.msghdr();
  const cmsghdr* control = CMSG_FIRSTHDR(raw);
  REQUIRE(control != nullptr);
  REQUIRE(byte_control::cmsg_space() >= byte_control::cmsg_len());

  const auto* bytes = reinterpret_cast<const unsigned char*>(control);
  for (std::size_t index = byte_control::cmsg_len();
       index < byte_control::cmsg_space(); ++index) {
    REQUIRE_EQ(bytes[index], 0U);
  }
}

void test_control_only_and_payload_only_headers() {
  std::span<knet::sockmsg_iobuf> empty;
  const int_control first(11);
  const wide_control second(22);

  knet::sockmsg_header controls_only(empty, first, second);
  REQUIRE_EQ(controls_only.msghdr()->msg_iov, nullptr);
  REQUIRE_EQ(controls_only.msghdr()->msg_iovlen, 0U);
  REQUIRE_EQ(controls_only.msghdr()->msg_controllen,
             first.cmsg_space() + second.cmsg_space());
  REQUIRE(controls_only.msghdr()->msg_control != nullptr);

  knet::sockmsg_header payload_only(empty);
  REQUIRE_EQ(payload_only.msghdr()->msg_iov, nullptr);
  REQUIRE_EQ(payload_only.msghdr()->msg_iovlen, 0U);
  REQUIRE_EQ(payload_only.msghdr()->msg_controllen, 0U);
}

void test_move_construction_and_assignment() {
  auto peer = REQUIRE_VALUE(knet::endpoint::in4("192.0.2.10", 7000));
  std::array<char, 6> payload_storage{};
  knet::sockmsg_iobuf payload(payload_storage.data(), payload_storage.size());
  const int_control control(99);

  knet::sockmsg_header original(peer, payload, control);
  const auto original_control_length = original.msghdr()->msg_controllen;

  knet::sockmsg_header moved(std::move(original));
  REQUIRE_EQ(moved.msghdr()->msg_name, peer.addr());
  REQUIRE_EQ(moved.msghdr()->msg_namelen, peer.socklen());
  REQUIRE_EQ(moved.msghdr()->msg_iov, static_cast<iovec*>(&payload));
  REQUIRE_EQ(moved.msghdr()->msg_iovlen, 1U);
  REQUIRE_EQ(moved.msghdr()->msg_controllen, original_control_length);
  REQUIRE(moved.msghdr()->msg_control != nullptr);

  const cmsghdr* moved_control = CMSG_FIRSTHDR(moved.msghdr());
  REQUIRE(moved_control != nullptr);
  int moved_value = 0;
  std::memcpy(&moved_value, CMSG_DATA(moved_control), sizeof(moved_value));
  REQUIRE_EQ(moved_value, 99);

  REQUIRE_EQ(original.msghdr()->msg_name, nullptr);
  REQUIRE_EQ(original.msghdr()->msg_namelen, 0U);
  REQUIRE_EQ(original.msghdr()->msg_iov, nullptr);
  REQUIRE_EQ(original.msghdr()->msg_iovlen, 0U);
  REQUIRE_EQ(original.msghdr()->msg_control, nullptr);
  REQUIRE_EQ(original.msghdr()->msg_controllen, 0U);
  REQUIRE_EQ(original.msghdr()->msg_flags, 0);

  std::span<knet::sockmsg_iobuf> empty;
  knet::sockmsg_header target(empty);
  target = std::move(moved);
  REQUIRE_EQ(target.msghdr()->msg_control, CMSG_FIRSTHDR(target.msghdr()));
  REQUIRE_EQ(target.msghdr()->msg_controllen, original_control_length);
  REQUIRE_EQ(moved.msghdr()->msg_controllen, 0U);

  const int_control replacement(123);
  knet::sockmsg_header source(payload, replacement);
  knet::sockmsg_header* source_alias = &source;
  source = std::move(*source_alias);
  REQUIRE_EQ(source.msghdr()->msg_controllen, replacement.cmsg_space());
  const cmsghdr* self_control = CMSG_FIRSTHDR(source.msghdr());
  REQUIRE(self_control != nullptr);
  int self_value = 0;
  std::memcpy(&self_value, CMSG_DATA(self_control), sizeof(self_value));
  REQUIRE_EQ(self_value, 123);
}

}  // namespace

int main() {
  return knet_test::run_tests({
      {"iobuf construction and conversion",
       test_iobuf_construction_and_conversion},
      {"iobuf advancement saturates", test_iobuf_advancement_saturates},
      {"control message properties", test_control_message_properties},
      {"payload-only headers", test_payload_only_headers},
      {"endpoint headers", test_endpoint_headers},
      {"control serialization order and payload",
       test_control_serialization_order_and_payload},
      {"control padding is zeroed", test_control_padding_is_zeroed},
      {"control-only and payload-only headers",
       test_control_only_and_payload_only_headers},
      {"move construction and assignment",
       test_move_construction_and_assignment},
  });
}
