#include "storage_service.hpp"

#include <cerrno>
#include <cstdio>
#include <cstring>
#include <string_view>

int main(int argc, char **argv) {
  bool session_bus = false;
  if (argc == 2 && std::string_view(argv[1]) == "--session") {
    session_bus = true;
  } else if (argc != 1) {
    std::fprintf(stderr, "usage: %s [--session]\n", argv[0]);
    return 2;
  }

  plainroot_storaged_service service{};
  int result = plainroot_storaged_service_start(&service, session_bus);
  if (result < 0) {
    std::fprintf(stderr, "plainroot-storaged: startup failed: %s\n",
                 std::strerror(-result));
    plainroot_storaged_service_stop(&service);
    return 1;
  }

  result = plainroot_storaged_service_run(&service);
  plainroot_storaged_service_stop(&service);
  if (result < 0) {
    std::fprintf(stderr, "plainroot-storaged: service failed: %s\n",
                 std::strerror(-result));
    return 1;
  }
  return 0;
}
