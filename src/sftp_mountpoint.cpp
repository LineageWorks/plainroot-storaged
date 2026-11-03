#include "sftp_mountpoint.hpp"

#include <cerrno>
#include <dirent.h>
#include <fcntl.h>
#include <string>
#include <string_view>
#include <sys/stat.h>
#include <unistd.h>
#include <vector>
#include <utility>

namespace plainroot::storaged::detail {
namespace {

constexpr mode_t kPrivateDirectoryMode = 0700;
constexpr size_t kMountIdLength = 32;

class UniqueFd {
public:
  explicit UniqueFd(int fd = -1) : fd_(fd) {}
  UniqueFd(const UniqueFd &) = delete;
  UniqueFd &operator=(const UniqueFd &) = delete;
  UniqueFd(UniqueFd &&other) noexcept : fd_(other.release()) {}
  UniqueFd &operator=(UniqueFd &&other) noexcept {
    if (this != &other) {
      reset();
      fd_ = other.release();
    }
    return *this;
  }
  ~UniqueFd() { reset(); }

  int get() const { return fd_; }
  int release() {
    const int fd = fd_;
    fd_ = -1;
    return fd;
  }
  void reset(int fd = -1) {
    if (fd_ >= 0)
      (void)close(fd_);
    fd_ = fd;
  }

private:
  int fd_;
};

bool valid_mount_id(std::string_view mount_id) {
  if (mount_id.size() != kMountIdLength)
    return false;
  for (const char value : mount_id) {
    if (!((value >= '0' && value <= '9') ||
          (value >= 'a' && value <= 'f')))
      return false;
  }
  return true;
}

bool valid_absolute_path(std::string_view path) {
  if (path.size() < 2U || path.size() > 4096U || path.front() != '/' ||
      path.back() == '/' || path.find('\0') != std::string_view::npos)
    return false;
  size_t start = 1U;
  while (start <= path.size()) {
    const size_t slash = path.find('/', start);
    const size_t end = slash == std::string_view::npos ? path.size() : slash;
    const auto component = path.substr(start, end - start);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (slash == std::string_view::npos)
      break;
    start = slash + 1U;
  }
  return true;
}

SftpMountpointError open_absolute_directory(std::string_view path,
                                            UniqueFd *output) {
  if (output == nullptr || !valid_absolute_path(path))
    return SftpMountpointError::invalid_runtime_directory;

  UniqueFd current(open("/", O_RDONLY | O_DIRECTORY | O_CLOEXEC));
  if (current.get() < 0)
    return SftpMountpointError::io_error;

  size_t start = 1U;
  while (start < path.size()) {
    const size_t slash = path.find('/', start);
    const size_t end = slash == std::string_view::npos ? path.size() : slash;
    const std::string component(path.substr(start, end - start));
    UniqueFd next(openat(current.get(), component.c_str(),
                         O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
    if (next.get() < 0) {
      if (errno == ELOOP || errno == ENOTDIR)
        return SftpMountpointError::invalid_runtime_directory;
      return SftpMountpointError::io_error;
    }
    current = std::move(next);
    if (slash == std::string_view::npos)
      break;
    start = slash + 1U;
  }

  *output = std::move(current);
  return SftpMountpointError::none;
}

SftpMountpointError verify_private_directory(int fd, uint32_t caller_uid) {
  struct stat status {};
  if (fstat(fd, &status) < 0)
    return SftpMountpointError::io_error;
  if (!S_ISDIR(status.st_mode) || status.st_uid != caller_uid ||
      (status.st_mode & 07777) != kPrivateDirectoryMode)
    return SftpMountpointError::insecure_directory;
  return SftpMountpointError::none;
}

SftpMountpointError ensure_private_directory(int parent_fd,
                                             const char *name,
                                             uint32_t caller_uid,
                                             UniqueFd *output,
                                             int *native_error) {
  bool created = false;
  if (mkdirat(parent_fd, name, kPrivateDirectoryMode) == 0) {
    created = true;
  } else if (errno != EEXIST) {
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }

  UniqueFd directory(openat(parent_fd, name,
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (directory.get() < 0) {
    if (native_error != nullptr)
      *native_error = errno;
    return errno == ELOOP || errno == ENOTDIR
               ? SftpMountpointError::insecure_directory
               : SftpMountpointError::io_error;
  }

  if (created && fchmod(directory.get(), kPrivateDirectoryMode) < 0) {
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }
  const auto verify_result =
      verify_private_directory(directory.get(), caller_uid);
  if (verify_result != SftpMountpointError::none)
    return verify_result;

  *output = std::move(directory);
  return SftpMountpointError::none;
}

} // namespace

SftpMountpoint::~SftpMountpoint() { close_sftp_mountpoint(this); }

SftpMountpoint::SftpMountpoint(SftpMountpoint &&other) noexcept
    : path(std::move(other.path)), id(std::move(other.id)),
      directory_fd(std::exchange(other.directory_fd, -1)),
      parent_fd(std::exchange(other.parent_fd, -1)) {}

SftpMountpoint &SftpMountpoint::operator=(SftpMountpoint &&other) noexcept {
  if (this != &other) {
    close_sftp_mountpoint(this);
    path = std::move(other.path);
    id = std::move(other.id);
    directory_fd = std::exchange(other.directory_fd, -1);
    parent_fd = std::exchange(other.parent_fd, -1);
  }
  return *this;
}

SftpMountpointError create_sftp_mountpoint(
    uint32_t caller_uid, std::string_view runtime_directory,
    std::string_view mount_id, SftpMountpoint *output, int *native_error,
    bool allow_root_for_test) {
  if (native_error != nullptr)
    *native_error = 0;
  if (output == nullptr || output->directory_fd >= 0 ||
      output->parent_fd >= 0 || !output->path.empty() || !output->id.empty() ||
      (caller_uid == 0U && !allow_root_for_test) ||
      !valid_mount_id(mount_id))
    return SftpMountpointError::invalid_argument;

  errno = 0;
  UniqueFd runtime_fd;
  auto result = open_absolute_directory(runtime_directory, &runtime_fd);
  if (result != SftpMountpointError::none) {
    if (native_error != nullptr && errno != 0)
      *native_error = errno;
    return result;
  }
  result = verify_private_directory(runtime_fd.get(), caller_uid);
  if (result != SftpMountpointError::none)
    return result;

  UniqueFd plainroot_fd;
  result = ensure_private_directory(runtime_fd.get(), "plainroot", caller_uid,
                                    &plainroot_fd, native_error);
  if (result != SftpMountpointError::none)
    return result;

  UniqueFd network_fd;
  result = ensure_private_directory(plainroot_fd.get(), "network", caller_uid,
                                    &network_fd, native_error);
  if (result != SftpMountpointError::none)
    return result;

  const std::string id(mount_id);
  if (mkdirat(network_fd.get(), id.c_str(), kPrivateDirectoryMode) < 0) {
    if (native_error != nullptr)
      *native_error = errno;
    return errno == EEXIST ? SftpMountpointError::already_exists
                           : SftpMountpointError::io_error;
  }

  UniqueFd target_fd(openat(network_fd.get(), id.c_str(),
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (target_fd.get() < 0) {
    const int error = errno;
    (void)unlinkat(network_fd.get(), id.c_str(), AT_REMOVEDIR);
    if (native_error != nullptr)
      *native_error = error;
    return SftpMountpointError::io_error;
  }
  if (fchmod(target_fd.get(), kPrivateDirectoryMode) < 0) {
    const int error = errno;
    (void)unlinkat(network_fd.get(), id.c_str(), AT_REMOVEDIR);
    if (native_error != nullptr)
      *native_error = error;
    return SftpMountpointError::io_error;
  }
  result = verify_private_directory(target_fd.get(), caller_uid);
  if (result != SftpMountpointError::none) {
    (void)unlinkat(network_fd.get(), id.c_str(), AT_REMOVEDIR);
    return result;
  }

  SftpMountpoint created;
  created.path = std::string(runtime_directory) + "/plainroot/network/" + id;
  created.id = id;
  created.directory_fd = target_fd.release();
  created.parent_fd = network_fd.release();
  *output = std::move(created);
  return SftpMountpointError::none;
}

SftpMountpointError list_sftp_mountpoints(
    uint32_t caller_uid, std::string_view runtime_directory,
    std::vector<SftpMountpoint> *output, int *native_error,
    bool allow_root_for_test,
    const std::unordered_set<std::string> *mounted_paths) {
  if (native_error != nullptr)
    *native_error = 0;
  if (output == nullptr || !output->empty() ||
      (caller_uid == 0U && !allow_root_for_test))
    return SftpMountpointError::invalid_argument;

  UniqueFd runtime_fd;
  auto result = open_absolute_directory(runtime_directory, &runtime_fd);
  if (result != SftpMountpointError::none)
    return result;
  result = verify_private_directory(runtime_fd.get(), caller_uid);
  if (result != SftpMountpointError::none)
    return result;

  UniqueFd plainroot_fd(openat(runtime_fd.get(), "plainroot",
                               O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (plainroot_fd.get() < 0) {
    if (errno == ENOENT)
      return SftpMountpointError::none;
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }
  result = verify_private_directory(plainroot_fd.get(), caller_uid);
  if (result != SftpMountpointError::none)
    return result;

  UniqueFd network_fd(openat(plainroot_fd.get(), "network",
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
  if (network_fd.get() < 0) {
    if (errno == ENOENT)
      return SftpMountpointError::none;
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }
  result = verify_private_directory(network_fd.get(), caller_uid);
  if (result != SftpMountpointError::none)
    return result;

  UniqueFd scan_fd(dup(network_fd.get()));
  if (scan_fd.get() < 0) {
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }
  DIR *directory = fdopendir(scan_fd.release());
  if (directory == nullptr) {
    if (native_error != nullptr)
      *native_error = errno;
    return SftpMountpointError::io_error;
  }

  int read_error = 0;
  for (;;) {
    errno = 0;
    dirent *entry = readdir(directory);
    if (entry == nullptr) {
      read_error = errno;
      break;
    }
    const std::string_view id(entry->d_name);
    if (!valid_mount_id(id))
      continue;
    const std::string mount_path = std::string(runtime_directory) +
                                   "/plainroot/network/" + std::string(id);
    const bool is_mounted = mounted_paths != nullptr &&
                            mounted_paths->contains(mount_path);
    UniqueFd target_fd;
    if (!is_mounted) {
      target_fd.reset(openat(network_fd.get(), entry->d_name,
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW));
      if (target_fd.get() < 0) {
        if (errno == ENOENT)
          continue;
        if (native_error != nullptr)
          *native_error = errno;
        (void)closedir(directory);
        return errno == ELOOP || errno == ENOTDIR
                   ? SftpMountpointError::insecure_directory
                   : SftpMountpointError::io_error;
      }
      result = verify_private_directory(target_fd.get(), caller_uid);
      if (result != SftpMountpointError::none) {
        (void)closedir(directory);
        return result;
      }
    }
    UniqueFd parent_fd(dup(network_fd.get()));
    if (parent_fd.get() < 0) {
      if (native_error != nullptr)
        *native_error = errno;
      (void)closedir(directory);
      return SftpMountpointError::io_error;
    }
    try {
      SftpMountpoint mountpoint;
      mountpoint.path = mount_path;
      mountpoint.id = id;
      mountpoint.directory_fd = target_fd.release();
      mountpoint.parent_fd = parent_fd.release();
      output->push_back(std::move(mountpoint));
    } catch (...) {
      (void)closedir(directory);
      output->clear();
      return SftpMountpointError::io_error;
    }
  }
  (void)closedir(directory);
  if (read_error != 0) {
    if (native_error != nullptr)
      *native_error = read_error;
    output->clear();
    return SftpMountpointError::io_error;
  }
  return SftpMountpointError::none;
}

SftpMountpointError remove_sftp_mountpoint(SftpMountpoint *mountpoint,
                                           int *native_error) {
  if (native_error != nullptr)
    *native_error = 0;
  if (mountpoint == nullptr || mountpoint->parent_fd < 0 ||
      !valid_mount_id(mountpoint->id))
    return SftpMountpointError::invalid_argument;

  if (unlinkat(mountpoint->parent_fd, mountpoint->id.c_str(), AT_REMOVEDIR) <
      0) {
    if (native_error != nullptr)
      *native_error = errno;
    if (errno == EBUSY)
      return SftpMountpointError::busy;
    if (errno == ENOTEMPTY)
      return SftpMountpointError::not_empty;
    return SftpMountpointError::io_error;
  }

  close_sftp_mountpoint(mountpoint);
  return SftpMountpointError::none;
}

void close_sftp_mountpoint(SftpMountpoint *mountpoint) {
  if (mountpoint == nullptr)
    return;
  if (mountpoint->directory_fd >= 0)
    (void)close(mountpoint->directory_fd);
  if (mountpoint->parent_fd >= 0)
    (void)close(mountpoint->parent_fd);
  mountpoint->directory_fd = -1;
  mountpoint->parent_fd = -1;
  mountpoint->path.clear();
  mountpoint->id.clear();
}

} // namespace plainroot::storaged::detail
