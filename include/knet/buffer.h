#ifndef KNET_BUFFER_H_
#define KNET_BUFFER_H_

#include <sys/uio.h>

#include <cstddef>

namespace knet {

/**
 * @brief Non-owning, `iovec`-compatible view over a contiguous byte buffer.
 *
 * Publicly derives from `struct iovec`, so a `buffer` object can be referenced
 * directly by `msghdr::msg_iov` (with `msg_iovlen == 1`). `iov_base` points to
 * the first unconsumed byte and `iov_len` is the number of bytes remaining.
 *
 * The buffer does not own or free the underlying memory, so the caller must
 * keep the referenced storage alive and valid while the buffer, or any copy
 * of it, is in use.
 *
 * Advancing a buffer with `operator+=` or `operator+` saturates at the end of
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
class buffer : public iovec {
 public:
  /**
   * @brief Construct an empty buffer.
   *
   * An empty buffer has `iov_base == nullptr` and `iov_len == 0`.
   */
  buffer() noexcept : buffer(nullptr, 0) {}

  /**
   * @brief Construct a buffer over an existing memory range.
   *
   * @param buf Pointer to the first byte in the range. Must be non-null when
   *        `len` is non-zero and must remain valid while this buffer is used.
   * @param len Number of bytes in the range. Must be zero when `buf` is null.
   */
  buffer(void* buf, size_t len) noexcept : iovec{buf, len} {}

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
   * @return Number of bytes remaining in the buffer (`iov_len`).
   */
  std::size_t size() const noexcept { return iov_len; }

  /**
   * @brief Consume up to `n` bytes from the front of the buffer.
   *
   * Advances the data pointer and reduces the size by `min(n, size())`. If
   * `n` is greater than or equal to `size()`, the buffer becomes empty without
   * moving the pointer beyond the end of the range. The underlying memory is
   * not modified.
   *
   * @param n Number of bytes to consume.
   * @return Reference to this buffer.
   */
  buffer& operator+=(size_t n) noexcept {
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
   * The original buffer is unchanged.
   *
   * @param n Number of bytes to consume in the returned copy.
   * @return A new buffer representing the remaining range. If `n` is at least
   *         `size()`, the returned buffer is empty.
   */
  buffer operator+(std::size_t n) const noexcept {
    buffer buf_new(*this);
    buf_new += n;
    return buf_new;
  }
};

}  // namespace knet

#endif  // !KNET_BUFFER_H_
