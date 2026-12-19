#ifndef KNET_MESSAGE_H_
#define KNET_MESSAGE_H_

#include <sys/socket.h>
#include <sys/uio.h>

#include <cstddef>
#include <cstring>
#include <type_traits>
#include <utility>
#include <vector>

#include "knet/buffer.h"
#include "knet/endpoint.h"

namespace knet {

/**
 * @brief Describes a single POSIX ancillary control message.
 *
 * Combines a compile-time protocol level and control message type with a
 * payload value. `message_header` serializes a `control_message` into the
 * control-data area of a `struct msghdr` using `CMSG_LEN()` and `CMSG_SPACE()`.
 *
 * @tparam T Type of the payload. It must be trivially copyable because the
 *         payload is copied into the control buffer as raw bytes.
 * @tparam LEVEL Protocol level (e.g., `SOL_SOCKET`).
 * @tparam TYPE Control message type (e.g., `SO_REUSEADDR` or `SCM_RIGHTS`).
 */
template <typename T, int LEVEL, int TYPE>
class control_message {
 public:
  /**
   * @brief Construct a control message holding `value`.
   *
   * @param value Payload to store in the control message.
   */
  control_message(T value) : data_(value) {}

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
  static constexpr size_t cmsg_len() noexcept { return CMSG_LEN(data_len()); }

  /**
   * @brief Get the buffer space required to store the control message.
   *
   * @return `CMSG_SPACE(sizeof(T))`, including the alignment padding required
   *         between consecutive control messages.
   */
  static constexpr size_t cmsg_space() noexcept {
    return CMSG_SPACE(data_len());
  };

  /**
   * @brief Get the payload size in bytes.
   *
   * @return `sizeof(T)`.
   */
  static constexpr size_t data_len() noexcept { return sizeof(T); };

  /**
   * @brief Get a pointer to the stored payload.
   *
   * @return Pointer to the payload value owned by this object.
   */
  const T* data() const noexcept { return &data_; }

 private:
  /// Payload value to copy into `CMSG_DATA()`.
  T data_;
};

/**
 * @brief Type trait identifying `knet::control_message` specializations.
 *
 * The primary template derives from `std::false_type`; a partial
 * specialization for `control_message<T, L, Ty>` derives from
 * `std::true_type`.
 *
 * @note This trait does not remove cv-qualifiers or references. Use
 *       `std::remove_cvref_t<X>` before testing an arbitrary argument type.
 *
 * @tparam X Type to inspect.
 */
template <typename X>
struct is_control_message : std::false_type {};

/// Specialization for `control_message`; inherits from `std::true_type`.
template <typename T, int L, int Ty>
struct is_control_message<control_message<T, L, Ty>> : std::true_type {};

/**
 * @brief Owns control-message storage and a POSIX `struct msghdr`.
 *
 * Serializes the supplied `control_message` objects into an internal,
 * contiguous control buffer and points the embedded `struct msghdr` at that
 * storage. The resulting header can be retrieved with `msghdr()` and passed
 * to socket operations such as `sendmsg()` and `recvmsg()`.
 *
 * The control-message buffer is owned by this object. The payload buffer and
 * endpoint objects referenced by the header are non-owning: the `buffer`
 * object, its underlying storage, and the `endpoint` object must remain alive
 * and must not be moved while the header is used.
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
    hdr_.msg_controllen = cmsgs_.size();

    hdr_.msg_name = nullptr;
    hdr_.msg_namelen = 0;

    hdr_.msg_iov = nullptr;
    hdr_.msg_iovlen = 0;
  }

  /**
   * @brief Construct a message header with a payload buffer and control
   *        messages.
   *
   * Exposes `buf` as a single payload `iovec` (`msg_iov` points to `buf` and
   * `msg_iovlen` is `1`), serializes `args` in order into the internal control
   * buffer, and leaves `msg_name` cleared.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param buf Buffer used as the single payload `iovec`. The `buffer` object
   *        and its underlying storage must remain alive and unmoved while the
   *        header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(knet::buffer& buf, Args&&... args)
      : cmsgs_((args.cmsg_space() + ... + 0), 0) {
    (cmsg_add(args), ...);
    hdr_.msg_control = cmsgs_.data();
    hdr_.msg_controllen = cmsgs_.size();

    hdr_.msg_name = nullptr;
    hdr_.msg_namelen = 0;

    hdr_.msg_iov = static_cast<struct iovec*>(&buf);
    hdr_.msg_iovlen = 1;
  }

  /**
   * @brief Construct a message header with an endpoint, payload buffer, and
   *        control messages.
   *
   * Sets `msg_name` and `msg_namelen` from `target`, exposes `buf` as a single
   * payload `iovec` (`msg_iov` points to `buf` and `msg_iovlen` is `1`), and
   * serializes `args` in order into the internal control buffer.
   *
   * @tparam Args Control message argument types. Each type, after removing
   *         cv-qualifiers and references, must satisfy `is_control_message`.
   * @param target Endpoint providing the address for an outgoing message or
   *        receiving the peer address for an incoming message. It must remain
   *        alive and unmoved while the header is used.
   * @param buf Buffer used as the single payload `iovec`. The `buffer` object
   *        and its underlying storage must remain alive and unmoved while the
   *        header is used.
   * @param args Control messages to serialize in order.
   */
  template <typename... Args>
    requires(knet::is_control_message<std::remove_cvref_t<Args>>::value && ...)
  message_header(knet::endpoint& target, knet::buffer& buf, Args&&... args)
      : cmsgs_((args.cmsg_space() + ... + 0), 0) {
    (cmsg_add(args), ...);
    hdr_.msg_control = cmsgs_.data();
    hdr_.msg_controllen = cmsgs_.size();

    hdr_.msg_name = target.addr();
    hdr_.msg_namelen = target.socklen();

    hdr_.msg_iov = static_cast<struct iovec*>(&buf);
    hdr_.msg_iovlen = 1;
  }

  /**
   * @brief Move-construct a message header from `other`.
   *
   * Transfers ownership of the serialized control-message buffer and rebinds
   * `msg_control` to the destination. References to the external `buffer` and
   * `endpoint` objects are transferred with the header. `other` is left as an
   * empty header with a zero-initialized `struct msghdr`.
   *
   * @param other Message header to move from.
   */
  message_header(message_header&& other) noexcept
      : hdr_(other.hdr_),
        cmsgs_offset_(other.cmsgs_offset_),
        cmsgs_(std::move(other.cmsgs_)) {
    hdr_.msg_control = cmsgs_.data();

    other.hdr_ = {};
    other.cmsgs_offset_ = 0;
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
      cmsgs_offset_ = other.cmsgs_offset_;

      hdr_.msg_control = cmsgs_.data();

      other.hdr_ = {};
      other.cmsgs_offset_ = 0;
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
   * Zeroes the slot (including alignment padding), writes the control message
   * header fields, copies the payload into `CMSG_DATA()`, and advances the
   * write offset by `cmsg_space()`.
   *
   * @tparam T Payload type of the control message.
   * @tparam LEVEL Protocol level of the control message.
   * @tparam TYPE Control message type.
   * @param cmsg Control message to append.
   */
  template <typename T, int LEVEL, int TYPE>
  void cmsg_add(const knet::control_message<T, LEVEL, TYPE>& cmsg) noexcept {
    auto c = reinterpret_cast<struct cmsghdr*>(cmsgs_.data() + cmsgs_offset_);
    std::memset(c, 0, cmsg.cmsg_space());
    c->cmsg_level = cmsg.cmsg_level();
    c->cmsg_type = cmsg.cmsg_type();
    c->cmsg_len = cmsg.cmsg_len();
    std::memcpy(CMSG_DATA(c), cmsg.data(), cmsg.data_len());
    cmsgs_offset_ += cmsg.cmsg_space();
  }

 private:
  /// Embedded POSIX message header pointing into `cmsgs_` and caller storage.
  struct msghdr hdr_{};

  /// Next write offset into `cmsgs_`, in bytes.
  size_t cmsgs_offset_{0};

  /// Owned, contiguous storage holding serialized control messages.
  std::vector<char> cmsgs_;
};

}  // namespace knet

#endif  // !KNET_MESSAGE_H_
