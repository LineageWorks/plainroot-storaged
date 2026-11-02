#include "network_service.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>

int main() {
  plainroot_network_service service{};
  int result = plainroot_network_service_start(&service);
  if (result < 0) {
    std::fprintf(stderr, "plainroot-networkd: startup failed: %s\n",
                 std::strerror(-result));
    plainroot_network_service_stop(&service);
    return 1;
  }

  result = plainroot_network_service_run(&service);
  plainroot_network_service_stop(&service);
  if (result < 0) {
    std::fprintf(stderr, "plainroot-networkd: service failed: %s\n",
                 std::strerror(-result));
    return 1;
  }
  return 0;
}
