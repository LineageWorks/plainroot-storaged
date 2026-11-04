#pragma once

namespace plainroot::storaged::detail {

enum class FuseMountCapabilityFailure {
  none,
  device_unavailable,
  mount_permission_unavailable,
};

struct FuseMountCapabilityFacts {
  bool fuse_device_is_character_device = false;
  bool helper_can_gain_privilege = false;
  bool process_has_sys_admin = false;
  bool process_has_no_new_privileges = true;
  bool process_can_open_fuse_device = false;
};

FuseMountCapabilityFailure evaluate_fuse_mount_capability(
    const FuseMountCapabilityFacts &facts) noexcept;

FuseMountCapabilityFailure probe_fuse_mount_capability(
    const char *fusermount_path) noexcept;

} // namespace plainroot::storaged::detail
