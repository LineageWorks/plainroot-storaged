#include "fuse_capability.hpp"

#include <linux/capability.h>
#include <sys/prctl.h>
#include <sys/stat.h>
#include <sys/statvfs.h>
#include <sys/syscall.h>

#include <fcntl.h>
#include <unistd.h>

namespace plainroot::storaged::detail {

FuseMountCapabilityFailure evaluate_fuse_mount_capability(
    const FuseMountCapabilityFacts &facts) noexcept {
  if (!facts.fuse_device_is_character_device)
    return FuseMountCapabilityFailure::device_unavailable;

  if (facts.process_has_sys_admin && facts.process_can_open_fuse_device)
    return FuseMountCapabilityFailure::none;

  if (facts.helper_can_gain_privilege &&
      !facts.process_has_no_new_privileges)
    return FuseMountCapabilityFailure::none;

  return FuseMountCapabilityFailure::mount_permission_unavailable;
}

namespace {

bool process_has_sys_admin() noexcept {
  __user_cap_header_struct header{};
  header.version = _LINUX_CAPABILITY_VERSION_3;
  header.pid = 0;
  __user_cap_data_struct capabilities[2]{};
  if (syscall(SYS_capget, &header, capabilities) < 0)
    return false;

  constexpr unsigned int capability = CAP_SYS_ADMIN;
  constexpr unsigned int word = capability / 32U;
  constexpr unsigned int bit = capability % 32U;
  return (capabilities[word].effective & (1U << bit)) != 0U;
}

bool process_has_no_new_privileges() noexcept {
  const int value = prctl(PR_GET_NO_NEW_PRIVS, 0, 0, 0, 0);
  return value != 0;
}

bool secure_setuid_helper(const char *path) noexcept {
  if (path == nullptr || path[0] == '\0')
    return false;
  struct stat info {};
  if (stat(path, &info) < 0 || !S_ISREG(info.st_mode) || info.st_uid != 0 ||
      (info.st_mode & S_ISUID) == 0 || (info.st_mode & S_IXUSR) == 0 ||
      (info.st_mode & (S_IWGRP | S_IWOTH)) != 0)
    return false;
  struct statvfs filesystem_info {};
  if (statvfs(path, &filesystem_info) < 0 ||
      (filesystem_info.f_flag & ST_NOSUID) != 0)
    return false;
  return true;
}

bool open_fuse_device() noexcept {
  const int descriptor = open("/dev/fuse", O_RDWR | O_CLOEXEC | O_NONBLOCK);
  if (descriptor < 0)
    return false;
  (void)close(descriptor);
  return true;
}

} // namespace

FuseMountCapabilityFailure probe_fuse_mount_capability(
    const char *fusermount_path) noexcept {
  struct stat device_info {};
  const bool device_is_character_device =
      lstat("/dev/fuse", &device_info) == 0 && S_ISCHR(device_info.st_mode);

  const bool has_sys_admin = process_has_sys_admin();
  const FuseMountCapabilityFacts facts{
      .fuse_device_is_character_device = device_is_character_device,
      .helper_can_gain_privilege = secure_setuid_helper(fusermount_path),
      .process_has_sys_admin = has_sys_admin,
      .process_has_no_new_privileges = process_has_no_new_privileges(),
      .process_can_open_fuse_device = has_sys_admin && open_fuse_device(),
  };
  return evaluate_fuse_mount_capability(facts);
}

} // namespace plainroot::storaged::detail
