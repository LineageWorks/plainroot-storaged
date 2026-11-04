#include "fuse_capability.hpp"

#include <cstdio>

using plainroot::storaged::detail::FuseMountCapabilityFailure;
using plainroot::storaged::detail::FuseMountCapabilityFacts;
using plainroot::storaged::detail::evaluate_fuse_mount_capability;

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                              \
      return 1;                                                                \
    }                                                                          \
  } while (false)

int main() {
  CHECK(evaluate_fuse_mount_capability({}) ==
        FuseMountCapabilityFailure::device_unavailable);

  CHECK(evaluate_fuse_mount_capability(FuseMountCapabilityFacts{
            .fuse_device_is_character_device = true,
            .process_has_sys_admin = true,
            .process_can_open_fuse_device = true,
        }) == FuseMountCapabilityFailure::none);

  CHECK(evaluate_fuse_mount_capability(FuseMountCapabilityFacts{
            .fuse_device_is_character_device = true,
            .process_has_sys_admin = true,
            .process_can_open_fuse_device = false,
        }) == FuseMountCapabilityFailure::mount_permission_unavailable);

  CHECK(evaluate_fuse_mount_capability(FuseMountCapabilityFacts{
            .fuse_device_is_character_device = true,
            .helper_can_gain_privilege = true,
            .process_has_no_new_privileges = false,
        }) == FuseMountCapabilityFailure::none);

  CHECK(evaluate_fuse_mount_capability(FuseMountCapabilityFacts{
            .fuse_device_is_character_device = true,
            .helper_can_gain_privilege = true,
            .process_has_no_new_privileges = true,
        }) == FuseMountCapabilityFailure::mount_permission_unavailable);

  CHECK(evaluate_fuse_mount_capability(FuseMountCapabilityFacts{
            .fuse_device_is_character_device = true,
            .process_has_sys_admin = true,
            .process_has_no_new_privileges = true,
            .process_can_open_fuse_device = true,
        }) == FuseMountCapabilityFailure::none);

  std::puts("Storaged FUSE mount capability policy: passed");
  return 0;
}
