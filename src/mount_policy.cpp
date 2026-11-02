#include "mount_policy.hpp"

#include <plainroot/storage/storage.h>

#include <array>
#include <string_view>
#include <utility>

namespace plainroot::storaged::detail {
namespace {

constexpr std::array<std::string_view, 10> kLocalFilesystems{
    "btrfs", "exfat", "ext2", "ext3", "ext4", "iso9660", "msdos",
    "ntfs3", "vfat", "xfs"};

bool supported_filesystem(std::string_view filesystem_type) {
  for (const auto supported : kLocalFilesystems) {
    if (filesystem_type == supported)
      return true;
  }
  return false;
}

bool is_uid_gid_filesystem(std::string_view filesystem_type) {
  return filesystem_type == "exfat" || filesystem_type == "msdos" ||
         filesystem_type == "ntfs3" || filesystem_type == "vfat";
}

bool is_read_only_filesystem(std::string_view filesystem_type) {
  return filesystem_type == "iso9660";
}

bool valid_device_node(std::string_view path) {
  if (path.size() <= 5 || !path.starts_with("/dev/") ||
      path.find('\0') != std::string_view::npos || path.find("//") !=
                                                     std::string_view::npos)
    return false;

  size_t begin = 5;
  while (begin <= path.size()) {
    const size_t end = path.find('/', begin);
    const std::string_view component = path.substr(
        begin, end == std::string_view::npos ? path.size() - begin
                                             : end - begin);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (end == std::string_view::npos)
      break;
    begin = end + 1;
  }
  return true;
}

std::string hex_encode(std::string_view value) {
  constexpr char kHex[] = "0123456789abcdef";
  std::string encoded;
  encoded.reserve(value.size() * 2);
  for (const unsigned char byte : value) {
    encoded.push_back(kHex[byte >> 4]);
    encoded.push_back(kHex[byte & 0x0f]);
  }
  return encoded;
}

std::string mount_unit_name(std::string_view target) {
  // Planned targets use only '/' separators and alphanumeric path components,
  // so systemd's path escape does not need to encode literal hyphens or bytes.
  std::string name;
  name.reserve(target.size() + 6);
  for (const char value : target) {
    if (value == '/') {
      if (!name.empty())
        name.push_back('-');
      continue;
    }
    name.push_back(value);
  }
  name += ".mount";
  return name;
}

} // namespace

MountPlanError make_mount_plan(const MountPolicySnapshot &snapshot,
                               std::string_view volume_id,
                               uint32_t caller_uid, uint32_t caller_gid,
                               bool request_read_only, MountPlan *output) {
  if (output == nullptr || volume_id.empty() || volume_id.size() > 64 ||
      volume_id.find('\0') != std::string_view::npos)
    return MountPlanError::invalid_argument;
  if ((snapshot.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0)
    return MountPlanError::partial_snapshot;

  const MountPolicyVolume *volume = nullptr;
  for (const auto &candidate : snapshot.volumes) {
    if (candidate.id != volume_id)
      continue;
    if (volume != nullptr)
      return MountPlanError::invalid_argument;
    volume = &candidate;
  }
  if (volume == nullptr)
    return MountPlanError::volume_not_found;
  if (!supported_filesystem(volume->filesystem_type))
    return MountPlanError::unsupported_filesystem;

  const MountPolicyBlockDevice *block_device = nullptr;
  for (const auto &candidate : snapshot.block_devices) {
    if (candidate.id != volume->block_device_id)
      continue;
    if (block_device != nullptr)
      return MountPlanError::invalid_argument;
    block_device = &candidate;
  }
  if (block_device == nullptr)
    return MountPlanError::block_device_not_found;
  if (!valid_device_node(block_device->device_node))
    return MountPlanError::invalid_source;

  if ((volume->flags & PLAINROOT_STORAGE_VOLUME_MOUNTED) != 0 ||
      (block_device->flags & PLAINROOT_STORAGE_BLOCK_MOUNTED) != 0)
    return MountPlanError::already_mounted;
  for (const auto &mount : snapshot.mounts) {
    if ((mount.device_major == block_device->device_major &&
         mount.device_minor == block_device->device_minor) ||
        mount.target == "/run/media/plainroot/u" +
                            std::to_string(caller_uid) + "/v" +
                            hex_encode(volume_id))
      return MountPlanError::already_mounted;
  }

  MountPlan plan;
  plan.volume_id.assign(volume_id);
  plan.source = block_device->device_node;
  plan.filesystem_type = volume->filesystem_type;
  plan.target = "/run/media/plainroot/u" + std::to_string(caller_uid) +
                "/v" + hex_encode(volume_id);
  plan.unit_name = mount_unit_name(plan.target);
  plan.device_major = block_device->device_major;
  plan.device_minor = block_device->device_minor;
  plan.read_only = request_read_only ||
                   (block_device->flags & PLAINROOT_STORAGE_BLOCK_READ_ONLY) !=
                       0 ||
                   is_read_only_filesystem(plan.filesystem_type);
  plan.options = "nosuid,nodev";
  if (is_uid_gid_filesystem(plan.filesystem_type)) {
    plan.options += ",uid=" + std::to_string(caller_uid);
    plan.options += ",gid=" + std::to_string(caller_gid);
    plan.options += ",fmask=0177,dmask=0077";
  }
  if (plan.read_only)
    plan.options += ",ro";

  *output = std::move(plan);
  return MountPlanError::none;
}

} // namespace plainroot::storaged::detail
