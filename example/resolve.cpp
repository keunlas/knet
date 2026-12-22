/**
 * @file resolve.cpp
 * @brief Example program for resolving a host and optional port with
 *        `knet::resolver`.
 */

#include <netdb.h>

#include <iostream>
#include <print>

#include "knet/resolver.h"

int main(int argc, char* argv[]) {
  if (argc < 2) {
    std::println(std::cerr, "Usage: {} <addr> [<port>]", argv[0]);
    return -1;
  }

  const char* addr = argv[1];
  const char* port = argc > 2 ? argv[2] : "";

  auto result =
      knet::resolver::resolve(addr, port, AF_UNSPEC, SOCK_STREAM, AI_ALL);

  if (!result.has_value()) {
    std::println(std::cerr, "{}", result.error().message());
    return -1;
  }

  for (auto&& ep : result.value()) {
    std::println(std::cout, "{}", ep.to_string());
  }

  return 0;
}
