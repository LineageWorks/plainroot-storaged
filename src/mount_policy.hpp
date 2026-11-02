#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace plainroot::storaged::detail {

enum class MountPlanError {
  none,
  invalid_argument,
  partial_snapshot,
  volume_not_found,
  block_device_not_found,
  mount_not_found,
  mount_not_owned,
  already_mounted,
  unsupported_filesystem,
  invalid_source,
};

struct MountPolicyVolume {
  std::string id;
  std::string block_device_id;
  std::string filesystem_type;
  uint32_t flags = 0;
};

struct MountPolicyBlockDevice {
  std::string id;
  std::string device_node;
  uint32_t flags = 0;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
};

struct MountPolicyMount {
  std::string target;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
  std::string id;
  std::string filesystem_type;
  uint32_t flags = 0;
};

struct MountPolicySnapshot {
  uint32_t flags = 0;
  std::vector<MountPolicyVolume> volumes;
  std::vector<MountPolicyBlockDevice> block_devices;
  std::vector<MountPolicyMount> mounts;
};

struct MountPlan {
  std::string volume_id;
  std::string source;
  std::string filesystem_type;
  std::string target;
  std::string unit_name;
  std::string options;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
  bool read_only = false;
};

struct UnmountPlan {
  std::string mount_id;
  std::string volume_id;
  std::string target;
  std::string unit_name;
  uint32_t device_major = 0;
  uint32_t device_minor = 0;
};

MountPlanError make_mount_plan(const MountPolicySnapshot &snapshot,
                               std::string_view volume_id,
                               uint32_t caller_uid, uint32_t caller_gid,
                               bool request_read_only, MountPlan *output);

MountPlanError make_unmount_plan(const MountPolicySnapshot &snapshot,
                                 std::string_view mount_id,
                                 uint32_t caller_uid, UnmountPlan *output);

} // namespace plainroot::storaged::detail
