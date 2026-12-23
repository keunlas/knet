#ifdef NDEBUG
#error "test_channel.cpp must be compiled with assertions enabled"
#endif

#include <poll.h>
#include <unistd.h>

#include <cassert>
#include <cerrno>
#include <cstring>

#include "knet/channel.h"
#include "knet/eventloop.h"

namespace {

constexpr auto kPayload = "hello";
constexpr size_t kPayloadLen = 5;

void test_channel_read() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    knet::channel reader(loop, fds[0]);
    char buf[16]{};
    bool completed = false;

    assert(::write(fds[1], kPayload, kPayloadLen) == kPayloadLen);
    loop.post([&] {
      reader.read(buf, sizeof(buf), [&](int res, unsigned flags) {
        assert(res == static_cast<int>(kPayloadLen));
        assert((flags & IORING_CQE_F_MORE) == 0);
        assert(std::memcmp(buf, kPayload, kPayloadLen) == 0);
        completed = true;
        loop.stop();
      });
    });
    loop.run();

    assert(completed);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

void test_channel_write() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    knet::channel writer(loop, fds[1]);
    bool completed = false;

    loop.post([&] {
      writer.write(kPayload, kPayloadLen, [&](int res, unsigned flags) {
        assert(res == static_cast<int>(kPayloadLen));
        assert((flags & IORING_CQE_F_MORE) == 0);
        completed = true;
        loop.stop();
      });
    });
    loop.run();

    assert(completed);

    char buf[16]{};
    assert(::read(fds[0], buf, sizeof(buf)) == kPayloadLen);
    assert(std::memcmp(buf, kPayload, kPayloadLen) == 0);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

void test_channel_poll() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    knet::channel reader(loop, fds[0]);
    bool completed = false;

    assert(::write(fds[1], kPayload, kPayloadLen) == kPayloadLen);
    loop.post([&] {
      reader.poll(POLLIN, [&](int res, unsigned flags) {
        assert((res & POLLIN) != 0);
        assert((flags & IORING_CQE_F_MORE) == 0);
        completed = true;
        loop.stop();
      });
    });
    loop.run();

    assert(completed);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

void test_channel_cancel() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    knet::channel reader(loop, fds[0]);
    bool canceled = false;

    loop.post([&] {
      const knet::request_id id =
          reader.poll(POLLIN, [&](int res, unsigned flags) {
            assert(res == -ECANCELED);
            assert((flags & IORING_CQE_F_MORE) == 0);
            canceled = true;
            loop.stop();
          });
      reader.cancel(id);
    });
    loop.run();

    assert(canceled);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

void test_channel_cleans_pending_io_on_stop() {
  int fds[2];
  assert(::pipe(fds) == 0);

  {
    knet::eventloop loop;
    knet::channel reader(loop, fds[0]);
    char buf[16]{};
    bool canceled = false;

    loop.post([&] {
      reader.read(buf, sizeof(buf), [&](int res, unsigned flags) {
        assert(res == -ECANCELED);
        assert((flags & IORING_CQE_F_MORE) == 0);
        canceled = true;
      });
      loop.stop();
    });
    loop.run();

    assert(canceled);
  }

  ::close(fds[0]);
  ::close(fds[1]);
}

}  // namespace

int main() {
  test_channel_read();
  test_channel_write();
  test_channel_poll();
  test_channel_cancel();
  test_channel_cleans_pending_io_on_stop();
  return 0;
}
