#ifndef KNET_MESSAGE_H_
#define KNET_MESSAGE_H_

#include <sys/socket.h>
#include <sys/uio.h>

#include <cstddef>
#include <cstring>
#include <span>
#include <type_traits>
#include <utility>
#include <vector>

#include "knet/endpoint.h"

namespace knet {

/**
 * @brief Non-owning, `iovec`-compatible view over a contiguous byte buffer.
 *
 * Publicly derives from POSIX `struct iovec`, so a `knet::message_iov` object
 * (or a contiguous array of objects) can be referenced directly by
 * `msghdr::msg_iov`. `iov_base` points to the first unconsumed byte and
 * `iov_len` is the number of bytes remaining.
 *
 * The view does not own or free the underlying memory, so the caller must
 * keep the referenced storage alive and valid while the `knet::message_iov`,
 * or any copy of it, is in use.
 *
 * Advancing the view with `operator+=` or `operator+` saturates at the end of
 * the range instead of moving past it.
 *
 * @note
 * // Structure for scatter/gather I/O.
 * struct iovec
 *   {
 *     void *iov_base; // Pointer to data.
 *     size_t iov_len; // Length of data.
 *   };
 */
class message_iov : public iovec {
 public:
  /**
   * @brief Construct an empty view.
   *
   * An empty view has `iov_base == nullptr` and `iov_len == 0`.
   */
  message_iov() noexcept : iovec{nullptr, 0} {}

  /**
   * @brief Construct a view over an existing memory range.
   *
   * @param buf Pointer to the first byte in the range. Must be non-null when
   *        `len` is non-zero and must remain valid while this view is used.
   * @param len Number of bytes in the range. Must be zero when `buf` is null.
   */
  message_iov(void* buf, size_t len) noexcept : iovec{buf, len} {}

  /**
   * @brief Construct a view by copying a POSIX `iovec`.
   *
   * This non-explicit converting constructor enables both implicit and
   * explicit conversions from `iovec` to `knet::message_iov`.
   *
   * @param iov Scatter/gather entry whose base and length are copied.
   */
  message_iov(const iovec& iov) noexcept : iovec{iov} {}

  /**
   * @brief Get a mutable pointer to the first unconsumed byte.
   *
   * @return Pointer to the unconsumed range, or `nullptr` if no storage is
   *         bound. Consuming all bytes leaves the pointer one past the
   *         original range. This is the inherited `iov_base` field.
   */
  void* data() noexcept { return iov_base; }

  /**
   * @brief Get a read-only pointer to the first unconsumed byte.
   *
   * @return Pointer to the unconsumed range, or `nullptr` if no storage is
   *         bound. Consuming all bytes leaves the pointer one past the
   *         original range. This is the inherited `iov_base` field.
   */
  const void* data() const noexcept { return iov_base; }

  /**
   * @brief Get the number of unconsumed bytes.
   *
   * @return Number of bytes remaining in the view (`iov_len`).
   */
  std::size_t size() const noexcept { return iov_len; }

  /**
   * @brief Consume up to `n` bytes from the front of the view.
   *
   * Advances the data pointer and reduces the size by `min(n, size())`. If
   * `n` is greater than or equal to `size()`, the view becomes empty without
   * moving the pointer beyond the end of the range. The underlying memory is
   * not modified.
   *
   * @param n Number of bytes to consume.
   * @return Reference to this view.
   */
  message_iov& operator+=(size_t n) noexcept {
    size_t consumed = n < iov_len ? n : iov_len;
    if (consumed != 0) {
      iov_base = static_cast<char*>(iov_base) + consumed;
      iov_len -= consumed;
    }
    return *this;
  }

  /**
   * @brief Return a copy advanced by up to `n` bytes.
   *
   * The original view is unchanged.
   *
   * @param n Number of bytes to consume in the returned copy.
   * @return A new view representing the remaining range. If `n` is at least
   *         `size()`, the returned view is empty.
   */
  message_iov operator+(std::size_t n) const noexcept {
    message_iov view(*this);
    view += n;
    return view;
  }
};

static_assert(std::is_standard_layout_v<message_iov>,
              "message_iov must remain standard-layout for iovec arrays");
static_assert(sizeof(message_iov) == sizeof(iovec),
              "message_iov must match iovec size for scatter/gather arrays");
static_assert(alignof(message_iov) == alignof(iovec),
              "message_iov must match iovec alignment");

/**
 * @brief Describes a single POSIX ancillary control message.
 *
 * Combines a compile-time protocol level and control message type with a
 * payload value. `message_header` serializes a `message_control` into the
 * control-data area of a `struct msghdr` using `CMSG_LEN()` and `CMSG_SPACE()`.
 *
 * @tparam LEVEL Protocol level (e.g., `SOL_SOCKET`).
 * @tparam TYPE Control message type (e.g., `SO_REUSEADDR` or `SCM_RIGHTS`).
 * @tparam T Type of the payload. It must be trivially copyable because the
 *         payload is copied into the control buffer as raw bytes.
 */
template <int LEVEL, int TYPE, typename T>
class message_control {
 public:
  /**
   * @brief Construct a control message holding `value`.
   *
   * @param value Payload to store in the control message.
   */
  message_control(T value) : payload_(value) {}

  /**
   * @brief Get the protocol level for the control message.
   *
   * @return Compile-time protocol level `LEVEL`.
   */
  static constexpr int cmsg_level() noexcept { return LEVEL; }

  /**
   * @brief Get the control message type.
   *
   * @return Compile-time control message type `TYPE`.
   */
  static constexpr int cmsg_type() noexcept { return TYPE; }

  /**
   * @brief Get the value for `cmsghdr::cmsg_len`.
   *
   * @return `CMSG_LEN(sizeof(T))`, which is the control message header length
   *         plus the payload size, excluding trailing alignment padding.
   */
  static constexpr size_t cmsg_len() noexcept {
    return CMSG_LEN(payload_size());
  }

  /**
   * @brief Get the buffer space required to store the control message.
   *
   * @return `CMSG_SPACE(sizeof(T))`, including the alignment padding required
   *         between consecutive control messages.
   */
  static constexpr size_t cmsg_space() noexcept {
    return CMSG_SPACE(payload_size());
  };

  /**
   * @brief Get the payload size in bytes.
   *
   * @return `sizeof(T)`.
   */
  static constexpr size_t payload_size() noexcept { return sizeof(T); };

  /**
   * @brief Get the stored payload.
   *
   * @return Reference to the payload value owned by this object.
   */
  const T& payload() const noexcept { return payload_; }

 private:
  /// Payload value to copy into `CMSG_DATA()`.
  T payload_;
};

/**
 * @brief Type trait identifying `knet::message_control` specializations.
 *
 * The primary template derives from `std::false_type`; a partial
 * specialization for `message_control<L, Ty, T>` derives from
 * `std::true_type`.
 *
 * @note This trait does not remove cv-qualifiers or references. Use
 *       `std::remove_cvref_t<X>` before testing an arbitrary argument type.
 *
 * @tparam X Type to inspect.
 */
template <typename X>
struct is_control_message : std::false_type {};

/// Specialization for `message_control`; inherits from `std::true_type`.
template <int L, int Ty, typename T>
struct is_control_message<message_control<L, Ty, T>> : std::true_type {};

/**
 * @brief Owns control-message storage and a POSIX `struct msghdr`.
 *
 * Serializes the supplied `message_control` objects into an internal,
 * contiguous control buffer and points the embedded `struct msghdr` at that
 * storage. The resulting header can be retrieved with `msghdr()` and passed
 * to socket operations such as `sendmsg()` and `recvmsg()`.
 *
 * The control-message buffer is owned by this object. The payload views and
 * endpoint objects referenced by the header are non-owning: the
 * `knet::message_iov` objects, their underlying storage, and the `endpoint`
 * object must remain alive and must not be moved while the header is used.
 *
 * `message_header` is move-only. Moving transfers ownership of the internal
 * control-message buffer and rebinds `msg_control` to the destination. The
 * moved-from object is left as an empty header.
 *
 * The pointer returned by `msghdr()` points to member storage owned by this
 * object and remains valid only while the `message_header` remains alive at
 * the same address.
 */
class message_header {
 public:
  /**
   * @brief Construct a message header containing only control messages.
   *
   * Serializes `args` in order into the internal control buffer, sets
   * `msg_control` and `msg_controllen` accordingly, and clears `msg_name` and
   * `msg_iov`.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(Args&&... args) : cmsgs_((args.cmsg_space() + ... + 0), 0) {
    (cmsg_add(args), ...);
    hdr_.msg_control = cmsgs_.data();
  }

  /**
   * @brief Construct a message header with payload views and control
   *        messages.
   *
   * Exposes `iovs` as the payload scatter/gather array (`msg_iov` points to
   * its first element and `msg_iovlen` is `iovs.size()`), serializes `args`
   * in order into the internal control buffer, and leaves `msg_name` cleared.
   * An empty span leaves `msg_iov` null and `msg_iovlen` zero.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param iovs Contiguous array of payload views. The array and payload
   *        storage must remain alive and must not be moved or reallocated
   *        while the header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(std::span<knet::message_iov> iovs, Args&&... args)
      : cmsgs_((args.cmsg_space() + ... + 0), 0) {
    (cmsg_add(args), ...);
    hdr_.msg_control = cmsgs_.data();
    hdr_.msg_iov = iovs.empty() ? nullptr : static_cast<::iovec*>(iovs.data());
    hdr_.msg_iovlen = iovs.size();
  }

  /**
   * @brief Construct a message header with one payload view and control
   *        messages.
   *
   * Exposes `buf` as a single payload `knet::message_iov` (`msg_iov` points to
   * `buf` and `msg_iovlen` is `1`), serializes `args` in order into the
   * internal control buffer, and leaves `msg_name` cleared.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param buf View used as the single payload `iovec`. The `knet::message_iov`
   *        object and its underlying storage must remain alive and unmoved
   *        while the header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(knet::message_iov& buf, Args&&... args)
      : message_header(std::span<knet::message_iov>(&buf, 1),
                       std::forward<Args>(args)...) {}

  /**
   * @brief Construct a message header with an endpoint, payload views, and
   *        control messages.
   *
   * Sets `msg_name` and `msg_namelen` from `target` and otherwise behaves like
   * the endpoint-less payload-view constructor.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param target Endpoint providing the address for an outgoing message or
   *        receiving the peer address for an incoming message. It must remain
   *        alive and unmoved while the header is used.
   * @param iovs Contiguous array of payload views. The array and payload
   *        storage must remain alive and must not be moved or reallocated
   *        while the header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(knet::endpoint& target, std::span<knet::message_iov> iovs,
                 Args&&... args)
      : message_header(iovs, std::forward<Args>(args)...) {
    hdr_.msg_name = target.addr();
    hdr_.msg_namelen = target.socklen();
  }

  /**
   * @brief Construct a message header with an endpoint, one payload view, and
   *        control messages.
   *
   * Sets `msg_name` and `msg_namelen` from `target`, exposes `buf` as a single
   * payload `knet::message_iov` (`msg_iov` points to `buf` and `msg_iovlen` is
   * `1`), and serializes `args` in order into the internal control buffer.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param target Endpoint providing the address for an outgoing message or
   *        receiving the peer address for an incoming message. It must remain
   *        alive and unmoved while the header is used.
   * @param buf View used as the single payload `iovec`. The `knet::message_iov`
   *        object and its underlying storage must remain alive and unmoved
   *        while the header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(knet::endpoint& target, knet::message_iov& buf, Args&&... args)
      : message_header(target, std::span<knet::message_iov>(&buf, 1),
                       std::forward<Args>(args)...) {}

  /**
   * @brief Move-construct a message header from `other`.
   *
   * Transfers ownership of the serialized control-message buffer and rebinds
   * `msg_control` to the destination. References to the external
   * `knet::message_iov` array and `endpoint` object are transferred with the
   * header. `other` is left as an empty header with a zero-initialized
   * `struct msghdr`.
   *
   * @param other Message header to move from.
   */
  message_header(message_header&& other) noexcept
      : hdr_(other.hdr_), cmsgs_(std::move(other.cmsgs_)) {
    hdr_.msg_control = cmsgs_.data();

    other.hdr_ = {};
    other.cmsgs_.clear();
  }

  /**
   * @brief Move-assign a message header, replacing the current state.
   *
   * Releases this header's control-message buffer, transfers ownership from
   * `other`, and rebinds `msg_control` to this object's storage. `other` is
   * left as an empty header with a zero-initialized `struct msghdr`.
   * Self-assignment is a no-op.
   *
   * @param other Message header to move from.
   * @return Reference to this message header.
   */
  message_header& operator=(message_header&& other) noexcept {
    if (this != &other) {
      cmsgs_ = std::move(other.cmsgs_);
      hdr_ = other.hdr_;

      hdr_.msg_control = cmsgs_.data();

      other.hdr_ = {};
      other.cmsgs_.clear();
    }
    return *this;
  }

  /**
   * @brief Copy construction is disabled; message headers are move-only.
   */
  message_header(const message_header&) = delete;

  /**
   * @brief Copy assignment is disabled; message headers are move-only.
   */
  message_header& operator=(const message_header&) = delete;

  /**
   * @brief Get the underlying POSIX message header.
   *
   * @return Pointer to the embedded `struct msghdr`. The pointer remains valid
   *         until this object is destroyed or moved.
   */
  struct msghdr* msghdr() noexcept { return &hdr_; }

  /**
   * @brief Get the underlying POSIX message header as read-only.
   *
   * @return Read-only pointer to the embedded `struct msghdr`. The pointer
   *         remains valid until this object is destroyed or moved.
   */
  const struct msghdr* msghdr() const noexcept { return &hdr_; }

 private:
  /**
   * @brief Append one control message to the internal control buffer.
   *
   * Zeroes the slot (including alignment padding) at the current
   * `msg_controllen` offset, writes the control message header fields, copies
   * the payload into `CMSG_DATA()`, and advances `msg_controllen` by
   * `cmsg_space()`.
   *
   * @tparam LEVEL Protocol level of the control message.
   * @tparam TYPE Control message type.
   * @tparam T Payload type of the control message.
   * @param cmsg Control message to append.
   */
  template <int LEVEL, int TYPE, typename T>
  void cmsg_add(const knet::message_control<LEVEL, TYPE, T>& cmsg) noexcept {
    auto c =
        reinterpret_cast<struct cmsghdr*>(cmsgs_.data() + hdr_.msg_controllen);
    std::memset(c, 0, cmsg.cmsg_space());
    c->cmsg_level = cmsg.cmsg_level();
    c->cmsg_type = cmsg.cmsg_type();
    c->cmsg_len = cmsg.cmsg_len();
    std::memcpy(CMSG_DATA(c), &cmsg.payload(), cmsg.payload_size());
    hdr_.msg_controllen += cmsg.cmsg_space();
  }

 private:
  /// Embedded POSIX message header pointing into `cmsgs_` and caller storage.
  struct msghdr hdr_{};

  /// Owned, contiguous storage holding serialized control messages.
  std::vector<char> cmsgs_;
};

}  // namespace knet

#endif  // !KNET_MESSAGE_H_
