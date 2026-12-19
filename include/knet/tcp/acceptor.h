#ifndef KNET_ACCEPTOR_H_
#define KNET_ACCEPTOR_H_

#include <netinet/in.h>
#include <sys/socket.h>

#include <expected>
#include <system_error>

#include "knet/endpoint.h"
#include "knet/socket.h"

namespace knet::tcp {

class acceptor {
 public:
  acceptor(const knet::endpoint& endpoint, int sock_type = 0)
      : endpoint_(endpoint),
        socket_(endpoint_.family(), SOCK_STREAM | sock_type, IPPROTO_TCP) {}

  std::error_code listen() {
    std::error_code ec{};
    ec = socket_.bind(endpoint_);
    if (ec) return ec;
    ec = socket_.listen();
    if (ec) return ec;
    return {};
  }

  std::expected<bool, std::error_code> listening() {
    return socket_.acceptconn();
  }

  std::expected<int, std::error_code> accept(
      int accept_flags = 0, knet::endpoint* peer_endpoint = nullptr) {
    return socket_.accept(accept_flags, peer_endpoint);
  }

  const knet::socket& socket() const noexcept { return socket_; }

 private:
  knet::endpoint endpoint_;
  knet::socket socket_;
};

}  // namespace knet::tcp

#endif  // !KNET_ACCEPTOR_H_
