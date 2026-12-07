#include <plainroot/storage/storage.h>

#include <sys/eventfd.h>
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

struct plainroot_storage_snapshot {
  plainroot_storage_snapshot_info_v1 info{};
  std::string volume_id = "volume-1";
  std::string block_id = "block-1";
  std::string device_node = "/dev/plainroot-test";
  std::string sysfs_path = "/sys/devices/virtual/block/plainroot-test";
  std::string filesystem_type = "vfat";
  std::string filesystem_uuid = "test-filesystem-uuid";
  std::string mount_id = "mount-1";
  std::string mount_target;
  bool has_volume = true;
  bool mounted = false;
};

struct plainroot_storage_catalog {
  int notification_fd = -1;
  unsigned refresh_count = 0;
  std::string scenario;
  plainroot_storage_snapshot *latest = nullptr;
  std::vector<std::unique_ptr<plainroot_storage_snapshot>> snapshots;
};

namespace {

plainroot_storage_bytes_v1 as_bytes(const std::string &value) {
  return {value.empty() ? nullptr : value.data(), value.size()};
}

bool scenario_starts_with(const std::string &scenario,
                           std::string_view prefix) {
  return std::string_view(scenario).starts_with(prefix);
}

bool should_start_mounted(const std::string &scenario) {
  return scenario_starts_with(scenario, "unmount-");
}

std::string target_for_current_user() {
  return "/run/media/plainroot/u" + std::to_string(static_cast<uint32_t>(getuid())) +
         "/v766f6c756d652d31";
}

bool mounted_after_refresh(const std::string &scenario, unsigned refresh) {
  if (scenario_starts_with(scenario, "unmount-")) {
    if (scenario == "unmount-busy")
      return true;
    return refresh < 2;
  }
  if (scenario == "mount-success" || scenario == "mount-read-only" ||
      scenario == "duplicate-active" || scenario == "cancel-after-dispatch")
    return refresh >= 2;
  return false;
}

plainroot_storage_snapshot *new_snapshot(plainroot_storage_catalog *catalog,
                                         uint64_t revision, bool mounted,
                                         bool partial = false) {
  auto snapshot = std::make_unique<plainroot_storage_snapshot>();
  snapshot->info.struct_size = sizeof(snapshot->info);
  snapshot->info.revision = revision;
  snapshot->info.flags = partial ? PLAINROOT_STORAGE_SNAPSHOT_PARTIAL : 0;
  snapshot->info.captured_unix_nanoseconds =
      static_cast<int64_t>(revision) * 1'000'000;
  snapshot->mounted = mounted;
  snapshot->mount_target = target_for_current_user();
  auto *raw = snapshot.get();
  catalog->snapshots.push_back(std::move(snapshot));
  catalog->latest = raw;
  return raw;
}

void set_error(plainroot_storage_error_v1 *error, int native_code) {
  if (error != nullptr && error->struct_size >= sizeof(*error))
    error->native_code = native_code;
}

template <typename Output>
bool prepare(Output *output) {
  return output != nullptr && output->struct_size >= sizeof(*output);
}

} // namespace

extern "C" {

plainroot_storage_result_v1 plainroot_storage_catalog_create_v1(
    plainroot_storage_catalog **output, plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (output == nullptr) {
    set_error(error, EINVAL);
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  }
  *output = nullptr;
  auto catalog = std::make_unique<plainroot_storage_catalog>();
  const char *scenario = std::getenv("PLAINROOT_STORAGED_TEST_SCENARIO");
  catalog->scenario = scenario == nullptr ? "mount-success" : scenario;
  catalog->notification_fd = eventfd(0, EFD_CLOEXEC | EFD_NONBLOCK);
  if (catalog->notification_fd < 0) {
    set_error(error, errno);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  const bool has_volume = catalog->scenario != "unknown-volume";
  const bool initially_mounted = should_start_mounted(catalog->scenario);
  auto *initial = new_snapshot(catalog.get(), 1, initially_mounted);
  initial->has_volume = has_volume;
  *output = catalog.release();
  return PLAINROOT_STORAGE_OK;
}

int plainroot_storage_catalog_notification_fd_v1(
    const plainroot_storage_catalog *catalog) {
  return catalog == nullptr ? -1 : catalog->notification_fd;
}

plainroot_storage_result_v1 plainroot_storage_catalog_dispatch_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot_callback_v1 callback, void *user_data,
    size_t *dispatched, plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (dispatched != nullptr)
    *dispatched = 0;
  if (catalog == nullptr)
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;

  uint64_t events = 0;
  if (read(catalog->notification_fd, &events, sizeof(events)) < 0) {
    if (errno == EAGAIN)
      return PLAINROOT_STORAGE_OK;
    set_error(error, errno);
    return PLAINROOT_STORAGE_IO_ERROR;
  }
  if (callback != nullptr && catalog->latest != nullptr) {
    callback(catalog->latest,
             PLAINROOT_STORAGE_CHANGE_BLOCK_DEVICES |
                 PLAINROOT_STORAGE_CHANGE_MOUNTS,
             user_data);
    if (dispatched != nullptr)
      *dispatched = 1;
  }
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_request_refresh_v1(
    plainroot_storage_catalog *catalog) {
  if (catalog == nullptr)
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  ++catalog->refresh_count;
  if (catalog->scenario == "disconnect-while-refreshing")
    return PLAINROOT_STORAGE_OK;
  const bool partial = catalog->scenario == "partial-snapshot" &&
                       catalog->refresh_count == 1;
  const bool removed = catalog->scenario == "mount-unplug" &&
                       catalog->refresh_count >= 2;
  const bool mounted = mounted_after_refresh(catalog->scenario,
                                             catalog->refresh_count);
  auto *snapshot = new_snapshot(catalog, catalog->refresh_count + 1, mounted,
                                partial);
  snapshot->has_volume = !removed && catalog->scenario != "unknown-volume";
  if (!snapshot->has_volume)
    snapshot->mounted = false;

  const uint64_t event = 1;
  if (write(catalog->notification_fd, &event, sizeof(event)) !=
      static_cast<ssize_t>(sizeof(event)))
    return PLAINROOT_STORAGE_IO_ERROR;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_get_snapshot_v1(
    plainroot_storage_catalog *catalog,
    plainroot_storage_snapshot **output) {
  if (catalog == nullptr || output == nullptr)
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  *output = catalog->latest;
  return catalog->latest == nullptr ? PLAINROOT_STORAGE_NOT_READY
                                    : PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_catalog_release_v1(
    plainroot_storage_catalog *catalog) {
  if (catalog == nullptr)
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if (catalog->notification_fd >= 0)
    close(catalog->notification_fd);
  delete catalog;
  return PLAINROOT_STORAGE_OK;
}

void plainroot_storage_snapshot_retain_v1(plainroot_storage_snapshot *) {}
void plainroot_storage_snapshot_release_v1(plainroot_storage_snapshot *) {}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_info_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_snapshot_info_v1 *output) {
  if (snapshot == nullptr || !prepare(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  *output = snapshot->info;
  return PLAINROOT_STORAGE_OK;
}

size_t plainroot_storage_snapshot_drive_count_v1(
    const plainroot_storage_snapshot *) {
  return 0;
}

size_t plainroot_storage_snapshot_block_device_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot != nullptr && snapshot->has_volume ? 1 : 0;
}

size_t plainroot_storage_snapshot_volume_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot != nullptr && snapshot->has_volume ? 1 : 0;
}

size_t plainroot_storage_snapshot_mount_count_v1(
    const plainroot_storage_snapshot *snapshot) {
  return snapshot != nullptr && snapshot->mounted ? 1 : 0;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_drive_v1(
    const plainroot_storage_snapshot *, size_t,
    plainroot_storage_drive_v1 *output) {
  (void)output;
  return PLAINROOT_STORAGE_INVALID_ARGUMENT;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_block_device_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_block_device_v1 *output) {
  if (snapshot == nullptr || !snapshot->has_volume || index != 0 ||
      !prepare(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t size = output->struct_size;
  *output = {};
  output->struct_size = size;
  output->flags = PLAINROOT_STORAGE_BLOCK_PARTITION |
                  PLAINROOT_STORAGE_BLOCK_FILESYSTEM_RECOGNIZED;
  if (snapshot->mounted)
    output->flags |= PLAINROOT_STORAGE_BLOCK_MOUNTED;
  output->id = as_bytes(snapshot->block_id);
  output->device_node = as_bytes(snapshot->device_node);
  output->sysfs_path = as_bytes(snapshot->sysfs_path);
  output->device_major = 7;
  output->device_minor = 1;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_volume_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_volume_v1 *output) {
  if (snapshot == nullptr || !snapshot->has_volume || index != 0 ||
      !prepare(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t size = output->struct_size;
  *output = {};
  output->struct_size = size;
  if (snapshot->mounted)
    output->flags |= PLAINROOT_STORAGE_VOLUME_MOUNTED;
  output->id = as_bytes(snapshot->volume_id);
  output->block_device_id = as_bytes(snapshot->block_id);
  output->filesystem_type = as_bytes(snapshot->filesystem_type);
  output->filesystem_uuid = as_bytes(snapshot->filesystem_uuid);
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_revalidate_volume_v1(
    const plainroot_storage_snapshot *snapshot,
    plainroot_storage_bytes_v1 volume_id,
    plainroot_storage_error_v1 *error) {
  set_error(error, 0);
  if (snapshot == nullptr || volume_id.data == nullptr || volume_id.size == 0)
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  if ((snapshot->info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0)
    return PLAINROOT_STORAGE_INCOMPLETE;
  const std::string_view requested(volume_id.data, volume_id.size);
  if (requested != snapshot->volume_id || !snapshot->has_volume)
    return PLAINROOT_STORAGE_STALE;
  const char *scenario = std::getenv("PLAINROOT_STORAGED_TEST_SCENARIO");
  if (scenario != nullptr && std::strcmp(scenario, "stale-volume") == 0)
    return PLAINROOT_STORAGE_STALE;
  return PLAINROOT_STORAGE_OK;
}

plainroot_storage_result_v1 plainroot_storage_snapshot_get_mount_v1(
    const plainroot_storage_snapshot *snapshot, size_t index,
    plainroot_storage_mount_v1 *output) {
  if (snapshot == nullptr || !snapshot->mounted || index != 0 ||
      !prepare(output))
    return PLAINROOT_STORAGE_INVALID_ARGUMENT;
  const uint32_t size = output->struct_size;
  *output = {};
  output->struct_size = size;
  output->flags = PLAINROOT_STORAGE_MOUNT_BLOCK_BACKED;
  output->id = as_bytes(snapshot->mount_id);
  output->source = as_bytes(snapshot->device_node);
  output->target = as_bytes(snapshot->mount_target);
  output->filesystem_type = as_bytes(snapshot->filesystem_type);
  output->device_major = 7;
  output->device_minor = 1;
  output->mount_id = 42;
  output->parent_mount_id = 1;
  return PLAINROOT_STORAGE_OK;
}

} // extern "C"
