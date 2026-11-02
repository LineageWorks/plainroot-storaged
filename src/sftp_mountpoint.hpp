#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace plainroot::storaged::detail {

enum class SftpMountpointError {
  none,
  invalid_argument,
  invalid_runtime_directory,
  insecure_directory,
  already_exists,
  busy,
  not_empty,
  io_error,
};

/* The caller owns both descriptors after successful creation. Keep them open
 * until the mount is gone. Closing the handle does not remove the directory.
 */
struct SftpMountpoint {
  SftpMountpoint() = default;
  ~SftpMountpoint();
  SftpMountpoint(const SftpMountpoint &) = delete;
  SftpMountpoint &operator=(const SftpMountpoint &) = delete;
  SftpMountpoint(SftpMountpoint &&other) noexcept;
  SftpMountpoint &operator=(SftpMountpoint &&other) noexcept;

  std::string path;
  std::string id;
  int directory_fd = -1;
  int parent_fd = -1;
};

/* Opens the caller-owned 0700 XDG_RUNTIME_DIR without following symlinks,
 * then creates or verifies private Plainroot/network directories and a new
 * 0700 mountpoint. The output must be empty on entry. */
SftpMountpointError create_sftp_mountpoint(
    uint32_t caller_uid, std::string_view runtime_directory,
    std::string_view mount_id, SftpMountpoint *output,
    int *native_error = nullptr);

/* Reopens existing Plainroot network mount-point directories without creating
 * anything. This supports reconciling user-systemd SSHFS units after the
 * network service restarts. Unrecognized entries are ignored; an unsafe
 * Plainroot directory fails closed. */
SftpMountpointError list_sftp_mountpoints(
    uint32_t caller_uid, std::string_view runtime_directory,
    std::vector<SftpMountpoint> *output, int *native_error = nullptr);

/* Removes only this mountpoint directory via its retained parent descriptor.
 * The caller must unmount first. On failure the descriptors remain available
 * for retry or inspection. On success both descriptors are closed. */
SftpMountpointError remove_sftp_mountpoint(SftpMountpoint *mountpoint,
                                           int *native_error = nullptr);

/* Closes descriptors without removing the directory. */
void close_sftp_mountpoint(SftpMountpoint *mountpoint);

} // namespace plainroot::storaged::detail
