#ifndef KNET_BUFFER_H_
#define KNET_BUFFER_H_

#include <sys/uio.h>

#include <array>
#include <cassert>
#include <cstdint>
#include <memory>
#include <string>
#include <vector>

namespace knet {

///
/// @code
/// +-------------------+------------------+------------------+
/// | prependable bytes |  readable bytes  |  writable bytes  |
/// |                   |     (CONTENT)    |                  |
/// +-------------------+------------------+------------------+
/// |                   |                  |                  |
/// 0      <=     reader_index_  <=  writer_index_  <=  data_.size()
/// @endcode
///

class buffer {
 public:
  static constexpr std::size_t kCheapPrepend = 8;
  static constexpr std::size_t kInitialSize = 1024;
  static constexpr std::size_t kExtraBufSize = 65536;

 public:
  explicit buffer(std::size_t init_size = kInitialSize)
      : data_(kCheapPrepend + init_size),
        reader_index_(kCheapPrepend),
        writer_index_(kCheapPrepend) {}

  inline size_t readable() const { return writer_index_ - reader_index_; }
  inline size_t writable() const { return data_.size() - writer_index_; }
  inline size_t prependable() const { return reader_index_; }

  void retrieve(std::size_t len) {
    assert(readable() >= len);
    reader_index_ += len;
  }

  void retrieve_all() {
    reader_index_ = kCheapPrepend;
    writer_index_ = kCheapPrepend;
  }

  std::string retrieve_as_string(std::size_t len) {
    assert(readable() >= len);
    std::string result(begin_read(), len);
    retrieve(len);
    return result;
  }

  std::string retrieve_all_as_string() {
    return retrieve_as_string(readable());
  }

  void append(const void* data, std::size_t len) {
    ensure_writeable(len);
    std::copy(data, data + len, begin_write());
    writer_index_ += len;
  }

  void prepend(const char* data, size_t len) {
    assert(len <= prependable());
    std::copy_backward(data, data + len, begin_read());
    reader_index_ -= len;
  }

  void ensure_writeable(std::size_t len) {
    if (len <= writable()) return;
    if (writable() + prependable() < len + kCheapPrepend) {
      /* make space outside */
      data_.resize(writer_index_ + len);
    } else {
      /* make space inside */
      size_t content_size = readable();
      std::copy(begin_read(), begin_write(), begin() + kCheapPrepend);
      reader_index_ = kCheapPrepend;
      writer_index_ = reader_index_ + content_size;
    }
  }

  iovec get_writable_data() {
    iovec iov{};
    iov.iov_base = begin_write();
    iov.iov_len = writable();
    return iov;
  }

  void advance_writable_data(std::size_t len) { writer_index_ += len; }

  bool make_extra_data() {
    if (writable() >= kExtraBufSize) return false;
    if (extra_data_) return true;
    extra_data_ = std::make_unique<std::array<char, kExtraBufSize>>();
    return true;
  }

  iovec get_extra_data() {
    iovec iov{};
    if (extra_data_) {
      iov.iov_base = extra_data_->data();
      iov.iov_len = extra_data_->size();
    }
    return iov;
  }

  void append_extra_data(int len) {
    if (!extra_data_) return;
    append(extra_data_->data(), len);
  }

  void free_extra_data() {
    if (extra_data_) {
      extra_data_.reset();
    }
  }

 private:
  char* begin() { return data_.data(); }
  const char* begin() const { return data_.data(); }
  char* begin_write() { return begin() + writer_index_; }
  const char* begin_write() const { return begin() + writer_index_; }
  char* begin_read() { return begin() + reader_index_; }
  const char* begin_read() const { return begin() + reader_index_; }

 private:
  std::vector<char> data_;
  std::size_t reader_index_;
  std::size_t writer_index_;
  std::unique_ptr<std::array<char, kExtraBufSize>> extra_data_{nullptr};
};

}  // namespace knet

#endif  // !KNET_BUFFER_H_
