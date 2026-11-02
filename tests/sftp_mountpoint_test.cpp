#include "sftp_mountpoint.hpp"

#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <filesystem>
#include <fcntl.h>
#include <string>
#include <sys/stat.h>
#include <unistd.h>

namespace {

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                               \
      return 1;                                                                \
    }                                                                          \
  } while (false)

using plainroot::storaged::detail::close_sftp_mountpoint;
using plainroot::storaged::detail::create_sftp_mountpoint;
using plainroot::storaged::detail::remove_sftp_mountpoint;
using plainroot::storaged::detail::SftpMountpoint;
using plainroot::storaged::detail::SftpMountpointError;

constexpr char kMountId[] = "0123456789abcdef0123456789abcdef";

bool make_temp_directory(std::string *output) {
  if (output == nullptr)
    return false;
  std::string pattern = "/tmp/plainroot-sftp-mountpoint-XXXXXX";
  char *created = mkdtemp(pattern.data());
  if (created == nullptr)
    return false;
  *output = created;
  return true;
}

} // namespace

int main() {
  if (getuid() == 0U) {
    std::puts("plainroot-storaged SFTP mountpoint: skipped for root");
    return 0;
  }

  std::string runtime_directory;
  CHECK(make_temp_directory(&runtime_directory));
  SftpMountpoint mountpoint;
  int native_error = 0;
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()),
                               runtime_directory, kMountId, &mountpoint,
                               &native_error) == SftpMountpointError::none);
  CHECK(native_error == 0);
  CHECK(mountpoint.path == runtime_directory +
                               "/plainroot/network/0123456789abcdef0123456789abcdef");
  CHECK(mountpoint.directory_fd >= 0);
  CHECK(mountpoint.parent_fd >= 0);

  struct stat directory_status {};
  CHECK(fstat(mountpoint.directory_fd, &directory_status) == 0);
  CHECK(directory_status.st_uid == getuid());
  CHECK((directory_status.st_mode & 0777) == 0700);
  CHECK(fstat(mountpoint.parent_fd, &directory_status) == 0);
  CHECK(directory_status.st_uid == getuid());
  CHECK((directory_status.st_mode & 0777) == 0700);

  SftpMountpoint duplicate;
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()),
                               runtime_directory, kMountId, &duplicate,
                               &native_error) ==
        SftpMountpointError::already_exists);
  CHECK(native_error == EEXIST);
  CHECK(duplicate.directory_fd == -1);

  SftpMountpoint invalid_id;
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()),
                               runtime_directory, "../outside", &invalid_id,
                               &native_error) ==
        SftpMountpointError::invalid_argument);
  CHECK(invalid_id.directory_fd == -1);

  const int child_fd = openat(mountpoint.directory_fd, "sentinel",
                              O_CREAT | O_WRONLY | O_CLOEXEC, 0600);
  CHECK(child_fd >= 0);
  CHECK(close(child_fd) == 0);
  CHECK(remove_sftp_mountpoint(&mountpoint, &native_error) ==
        SftpMountpointError::not_empty);
  CHECK(native_error == ENOTEMPTY);
  CHECK(mountpoint.directory_fd >= 0);
  CHECK(unlinkat(mountpoint.directory_fd, "sentinel", 0) == 0);
  CHECK(remove_sftp_mountpoint(&mountpoint, &native_error) ==
        SftpMountpointError::none);
  CHECK(mountpoint.directory_fd == -1);
  CHECK(mountpoint.parent_fd == -1);
  CHECK(!std::filesystem::exists(runtime_directory + "/plainroot/network/" +
                                  kMountId));
  close_sftp_mountpoint(&mountpoint);
  std::filesystem::remove_all(runtime_directory);

  std::string insecure_runtime;
  CHECK(make_temp_directory(&insecure_runtime));
  CHECK(chmod(insecure_runtime.c_str(), 0755) == 0);
  SftpMountpoint rejected;
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()),
                               insecure_runtime, kMountId, &rejected,
                               &native_error) ==
        SftpMountpointError::insecure_directory);
  CHECK(rejected.directory_fd == -1);
  std::filesystem::remove_all(insecure_runtime);

  std::string unsafe_child_runtime;
  CHECK(make_temp_directory(&unsafe_child_runtime));
  CHECK(mkdir((unsafe_child_runtime + "/plainroot").c_str(), 0755) == 0);
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()),
                               unsafe_child_runtime, kMountId, &rejected,
                               &native_error) ==
        SftpMountpointError::insecure_directory);
  std::filesystem::remove_all(unsafe_child_runtime);

  std::string symlink_parent;
  CHECK(make_temp_directory(&symlink_parent));
  std::string symlink_path = symlink_parent + "/runtime";
  CHECK(symlink("/run/user", symlink_path.c_str()) == 0);
  CHECK(create_sftp_mountpoint(static_cast<uint32_t>(getuid()), symlink_path,
                               kMountId, &rejected, &native_error) ==
        SftpMountpointError::invalid_runtime_directory);
  CHECK(rejected.directory_fd == -1);
  std::filesystem::remove_all(symlink_parent);

  std::puts("plainroot-storaged SFTP mountpoint policy: passed");
  return 0;
}
