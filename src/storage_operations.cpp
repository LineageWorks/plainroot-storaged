#include "storage_operations.hpp"

#include "mount_policy.hpp"
#include "operation_state.hpp"

#include <systemd/sd-id128.h>

#include <fcntl.h>
#include <sys/stat.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <utility>
#include <vector>

namespace {

constexpr char kBusName[] = "org.plainroot.Storaged";
constexpr char kObjectPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";
constexpr char kPolkitName[] = "org.freedesktop.PolicyKit1";
constexpr char kPolkitPath[] = "/org/freedesktop/PolicyKit1/Authority";
constexpr char kPolkitInterface[] = "org.freedesktop.PolicyKit1.Authority";
constexpr char kSystemdName[] = "org.freedesktop.systemd1";
constexpr char kSystemdPath[] = "/org/freedesktop/systemd1";
constexpr char kSystemdInterface[] = "org.freedesktop.systemd1.Manager";
constexpr char kMountAction[] = "org.plainroot.storaged.mount-local";
constexpr char kUnmountAction[] = "org.plainroot.storaged.unmount-local";
constexpr size_t kMaximumOperations = 256;
constexpr uint64_t kBusOwnerTimeoutUsec = 1'000'000;
constexpr auto kTerminalOperationLifetime = std::chrono::minutes(10);

struct Operation;

} // namespace

struct plainroot_storaged_operation_manager {
  sd_bus *bus = nullptr;
  plainroot_storage_catalog *catalog = nullptr;
  sd_bus_slot *job_removed_slot = nullptr;
  std::unordered_map<std::string, std::unique_ptr<Operation>> operations;
  std::vector<std::string> insertion_order;
};

namespace {

using plainroot::storaged::detail::MountPlan;
using plainroot::storaged::detail::MountPlanError;
using plainroot::storaged::detail::MountPolicySnapshot;
using plainroot::storaged::detail::OperationError;
using plainroot::storaged::detail::OperationKind;
using plainroot::storaged::detail::OperationState;
using plainroot::storaged::detail::OperationStatus;
using plainroot::storaged::detail::UnmountPlan;
using plainroot::storaged::detail::operation_state_can_transition;
using plainroot::storaged::detail::transition_operation;

struct Operation {
  plainroot_storaged_operation_manager *manager = nullptr;
  std::string id;
  std::string object_id;
  std::string sender;
  std::string job_path;
  std::string job_result;
  std::string early_job_path;
  std::string early_job_result;
  OperationStatus status{};
  uint32_t caller_uid = 0;
  uint32_t caller_gid = 0;
  uint64_t refresh_baseline = 0;
  std::chrono::steady_clock::time_point completed_at{};
  bool request_read_only = false;
  bool uncertain_systemd_reply = false;
  bool mountpoint_managed = false;
  plainroot_storage_snapshot *validation_snapshot = nullptr;
  sd_bus_slot *authorization_slot = nullptr;
  sd_bus_slot *systemd_slot = nullptr;
  sd_bus_track *sender_track = nullptr;
  MountPlan mount_plan;
  UnmountPlan unmount_plan;

  ~Operation() {
    sd_bus_slot_unref(authorization_slot);
    sd_bus_slot_unref(systemd_slot);
    sd_bus_track_unref(sender_track);
    plainroot_storage_snapshot_release_v1(validation_snapshot);
  }
};

bool copy_bytes(plainroot_storage_bytes_v1 source, std::string &output) {
  if (source.size != 0 && source.data == nullptr)
    return false;
  if (source.size == 0)
    output.clear();
  else
    output.assign(source.data, source.size);
  return true;
}

bool build_policy_snapshot(const plainroot_storage_snapshot *snapshot,
                           MountPolicySnapshot &output) {
  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_storage_snapshot_get_info_v1(snapshot, &info) !=
      PLAINROOT_STORAGE_OK)
    return false;
  output.flags = info.flags;

  const size_t volume_count =
      plainroot_storage_snapshot_volume_count_v1(snapshot);
  output.volumes.reserve(volume_count);
  for (size_t index = 0; index < volume_count; ++index) {
    plainroot_storage_volume_v1 item{};
    item.struct_size = sizeof(item);
    if (plainroot_storage_snapshot_get_volume_v1(snapshot, index, &item) !=
        PLAINROOT_STORAGE_OK)
      return false;
    plainroot::storaged::detail::MountPolicyVolume volume{};
    if (!copy_bytes(item.id, volume.id) ||
        !copy_bytes(item.block_device_id, volume.block_device_id) ||
        !copy_bytes(item.filesystem_type, volume.filesystem_type))
      return false;
    volume.flags = item.flags;
    output.volumes.push_back(std::move(volume));
  }

  const size_t block_count =
      plainroot_storage_snapshot_block_device_count_v1(snapshot);
  output.block_devices.reserve(block_count);
  for (size_t index = 0; index < block_count; ++index) {
    plainroot_storage_block_device_v1 item{};
    item.struct_size = sizeof(item);
    if (plainroot_storage_snapshot_get_block_device_v1(snapshot, index,
                                                       &item) !=
        PLAINROOT_STORAGE_OK)
      return false;
    plainroot::storaged::detail::MountPolicyBlockDevice block{};
    if (!copy_bytes(item.id, block.id) ||
        !copy_bytes(item.device_node, block.device_node))
      return false;
    block.flags = item.flags;
    block.device_major = item.device_major;
    block.device_minor = item.device_minor;
    output.block_devices.push_back(std::move(block));
  }

  const size_t mount_count =
      plainroot_storage_snapshot_mount_count_v1(snapshot);
  output.mounts.reserve(mount_count);
  for (size_t index = 0; index < mount_count; ++index) {
    plainroot_storage_mount_v1 item{};
    item.struct_size = sizeof(item);
    if (plainroot_storage_snapshot_get_mount_v1(snapshot, index, &item) !=
        PLAINROOT_STORAGE_OK)
      return false;
    plainroot::storaged::detail::MountPolicyMount mount{};
    if (!copy_bytes(item.id, mount.id) ||
        !copy_bytes(item.target, mount.target) ||
        !copy_bytes(item.filesystem_type, mount.filesystem_type))
      return false;
    mount.flags = item.flags;
    mount.device_major = item.device_major;
    mount.device_minor = item.device_minor;
    output.mounts.push_back(std::move(mount));
  }
  return true;
}

int reply_error(sd_bus_message *call, const char *name, const char *message) {
  return sd_bus_reply_method_errorf(call, name, "%s", message);
}

int reply_invalid(sd_bus_message *call) {
  return reply_error(call, "org.freedesktop.DBus.Error.InvalidArgs",
                     "invalid storage operation request");
}

void emit_operation(Operation &operation) {
  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_signal(operation.manager->bus, &message,
                                         kObjectPath, kInterface,
                                         "OperationChanged");
  if (result >= 0)
    result = sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE,
                                        operation.id.data(),
                                        operation.id.size());
  if (result >= 0)
    result = sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE,
                                        operation.object_id.data(),
                                        operation.object_id.size());
  if (result >= 0)
    result = sd_bus_message_append(
        message, "uuut", static_cast<uint32_t>(operation.status.kind),
        static_cast<uint32_t>(operation.status.state),
        static_cast<uint32_t>(operation.status.error),
        operation.status.object_revision);
  if (result >= 0)
    result = sd_bus_message_set_destination(message, operation.sender.c_str());
  if (result >= 0)
    result = sd_bus_send(operation.manager->bus, message, nullptr);
  sd_bus_message_unref(message);
  if (result < 0)
    std::fprintf(stderr, "plainroot-storaged: operation signal failed: %s\n",
                 std::strerror(-result));
}

bool transition(Operation &operation, OperationState next,
                OperationError error = OperationError::none) {
  if (!transition_operation(&operation.status, next, error))
    return false;
  const bool terminal = plainroot::storaged::detail::operation_state_is_terminal(next);
  if (terminal)
    operation.completed_at = std::chrono::steady_clock::now();
  if (terminal || next == OperationState::starting_unit)
    operation.sender_track = sd_bus_track_unref(operation.sender_track);
  emit_operation(operation);
  return true;
}

void fail(Operation &operation, OperationError error) {
  (void)transition(operation, OperationState::failed, error);
}

std::string random_id() {
  sd_id128_t value{};
  if (sd_id128_randomize(&value) < 0)
    return {};
  char text[SD_ID128_STRING_MAX]{};
  if (sd_id128_to_string(value, text) == nullptr)
    return {};
  return text;
}

bool is_active(const Operation &operation) {
  return !plainroot::storaged::detail::operation_state_is_terminal(
      operation.status.state);
}

void prune_operations(plainroot_storaged_operation_manager *manager) {
  const auto now = std::chrono::steady_clock::now();
  for (auto it = manager->insertion_order.begin();
       it != manager->insertion_order.end();) {
    const auto found = manager->operations.find(*it);
    if (found == manager->operations.end()) {
      it = manager->insertion_order.erase(it);
      continue;
    }
    const auto &operation = *found->second;
    if (is_active(operation) || operation.completed_at.time_since_epoch().count() == 0 ||
        now - operation.completed_at < kTerminalOperationLifetime) {
      ++it;
      continue;
    }
    manager->operations.erase(found);
    it = manager->insertion_order.erase(it);
  }

  for (auto it = manager->insertion_order.begin();
       it != manager->insertion_order.end() &&
       manager->operations.size() >= kMaximumOperations;) {
    const auto found = manager->operations.find(*it);
    if (found == manager->operations.end()) {
      it = manager->insertion_order.erase(it);
      continue;
    }
    if (is_active(*found->second)) {
      ++it;
      continue;
    }
    manager->operations.erase(found);
    it = manager->insertion_order.erase(it);
  }
}

bool duplicate_active_request(
    const plainroot_storaged_operation_manager *manager,
    OperationKind kind, std::string_view object_id) {
  for (const auto &[id, operation] : manager->operations) {
    (void)id;
    if (is_active(*operation) && operation->status.kind == kind &&
        operation->object_id == object_id)
      return true;
  }
  return false;
}

int ignore_async_reply(sd_bus_message *, void *, sd_bus_error *) { return 1; }

void cancel_authorization(Operation &operation) {
  if (operation.authorization_slot == nullptr)
    return;
  sd_bus_slot_unref(operation.authorization_slot);
  operation.authorization_slot = nullptr;
  (void)sd_bus_call_method_async(
      operation.manager->bus, nullptr, kPolkitName, kPolkitPath,
      kPolkitInterface, "CancelCheckAuthorization", ignore_async_reply,
      nullptr, "s", operation.id.c_str());
}

bool cancel_pending_operation(Operation &operation) {
  if (!operation_state_can_transition(operation.status.state, OperationState::cancelled))
    return false;
  cancel_authorization(operation);
  return transition(operation, OperationState::cancelled, OperationError::cancelled);
}

int sender_disconnected(sd_bus_track *, void *userdata) {
  auto &operation = *static_cast<Operation *>(userdata);
  (void)cancel_pending_operation(operation);
  return 1;
}

int sender_has_owner(const Operation &operation) {
  if (sd_bus_track_count(operation.sender_track) == 0)
    return 0;
  // The broker may know that the sender left before our watch is dispatched.
  sd_bus_message *request = nullptr;
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_call(
      operation.manager->bus, &request, "org.freedesktop.DBus",
      "/org/freedesktop/DBus", "org.freedesktop.DBus", "NameHasOwner");
  if (result >= 0)
    result = sd_bus_message_append(request, "s", operation.sender.c_str());
  if (result >= 0)
    result = sd_bus_call(operation.manager->bus, request, kBusOwnerTimeoutUsec,
                         nullptr, &reply);
  int present = 0;
  if (result >= 0)
    result = sd_bus_message_read(reply, "b", &present);
  sd_bus_message_unref(reply);
  sd_bus_message_unref(request);
  return result < 0 ? result : present;
}

void begin_refresh(Operation &operation) {
  plainroot_storage_snapshot *latest = nullptr;
  const auto snapshot_result =
      plainroot_storage_catalog_get_snapshot_v1(operation.manager->catalog,
                                                &latest);
  if (snapshot_result == PLAINROOT_STORAGE_OK) {
    plainroot_storage_snapshot_info_v1 info{};
    info.struct_size = sizeof(info);
    if (plainroot_storage_snapshot_get_info_v1(latest, &info) ==
        PLAINROOT_STORAGE_OK) {
      operation.refresh_baseline = info.revision;
      operation.status.object_revision = info.revision;
    }
    plainroot_storage_snapshot_release_v1(latest);
  } else if (snapshot_result != PLAINROOT_STORAGE_NOT_READY) {
    fail(operation, OperationError::catalog_failed);
    return;
  }

  if (!transition(operation, OperationState::refreshing_snapshot))
    return;

  const auto result = plainroot_storage_catalog_request_refresh_v1(
      operation.manager->catalog);
  if (result != PLAINROOT_STORAGE_OK)
    fail(operation, OperationError::catalog_failed);
}

int authorization_reply(sd_bus_message *reply, void *userdata,
                        sd_bus_error *callback_error) {
  auto &operation = *static_cast<Operation *>(userdata);
  sd_bus_slot_unref(operation.authorization_slot);
  operation.authorization_slot = nullptr;

  int authorized = 0;
  int challenge = 0;
  int parse_result = reply == nullptr ? -ENXIO : 0;
  if (reply != nullptr && sd_bus_message_is_method_error(reply, nullptr) == 0) {
    parse_result = sd_bus_message_enter_container(
        reply, SD_BUS_TYPE_STRUCT, "bba{ss}");
    if (parse_result >= 0)
      parse_result = sd_bus_message_read(reply, "bb", &authorized, &challenge);
    if (parse_result >= 0)
      parse_result = sd_bus_message_skip(reply, "a{ss}");
    if (parse_result >= 0)
      parse_result = sd_bus_message_exit_container(reply);
  }
  if (parse_result < 0 || reply == nullptr ||
      sd_bus_message_is_method_error(reply, nullptr) > 0) {
    const sd_bus_error *message_error =
        reply == nullptr ? nullptr : sd_bus_message_get_error(reply);
    const char *error_name = message_error != nullptr &&
                                     sd_bus_error_is_set(message_error)
                                 ? message_error->name
                                 : nullptr;
    const char *error_message = message_error != nullptr &&
                                        sd_bus_error_is_set(message_error)
                                    ? message_error->message
                                    : nullptr;
    if (error_name == nullptr && callback_error != nullptr &&
        sd_bus_error_is_set(callback_error)) {
      error_name = callback_error->name;
      error_message = callback_error->message;
    }
    const char *reply_signature =
        reply == nullptr ? nullptr : sd_bus_message_get_signature(reply, true);
    std::fprintf(stderr,
                 "plainroot-storaged: Polkit CheckAuthorization failed: "
                 "%s%s%s%s%s (parse=%d)\n",
                 error_name == nullptr ? "invalid reply" : error_name,
                 error_message == nullptr ? "" : ": ",
                 error_message == nullptr ? "" : error_message,
                 error_name == nullptr && reply != nullptr
                     ? "; reply signature: "
                     : "",
                 error_name == nullptr && reply_signature != nullptr
                     ? reply_signature
                     : "",
                 parse_result);
    (void)challenge;
    fail(operation, OperationError::authorization_unavailable);
    return 1;
  }
  (void)challenge;
  if (authorized == 0) {
    fail(operation, OperationError::authorization_denied);
    return 1;
  }
  begin_refresh(operation);
  return 1;
}

int request_authorization(Operation &operation) {
  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_method_call(
      operation.manager->bus, &message, kPolkitName, kPolkitPath,
      kPolkitInterface, "CheckAuthorization");
  if (result < 0)
    return result;

  const char *action = operation.status.kind == OperationKind::mount
                           ? kMountAction
                           : kUnmountAction;
  result = sd_bus_message_append(message, "(sa{sv})s", "system-bus-name", 1,
                                 "name", "s", operation.sender.c_str(),
                                 action);
  if (result >= 0)
    result = sd_bus_message_append(message, "a{ss}us", 0, 1U,
                                   operation.id.c_str());
  if (result >= 0)
    result = sd_bus_call_async(operation.manager->bus,
                               &operation.authorization_slot, message,
                               authorization_reply, &operation, 0);
  sd_bus_message_unref(message);
  return result;
}

bool make_directory(int parent_fd, const char *name, uid_t uid, gid_t gid,
                    mode_t mode, bool user_owned, bool *created) {
  if (mkdirat(parent_fd, name, mode) == 0) {
    *created = true;
    int fd = openat(parent_fd, name,
                    O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
    if (fd < 0)
      return false;
    const bool changed = fchown(fd, user_owned ? uid : 0,
                                user_owned ? gid : 0) == 0 &&
                         fchmod(fd, mode) == 0;
    close(fd);
    if (!changed)
      (void)unlinkat(parent_fd, name, AT_REMOVEDIR);
    return changed;
  }
  if (errno != EEXIST)
    return false;

  int fd = openat(parent_fd, name,
                  O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (fd < 0)
    return false;
  struct stat status{};
  const bool stat_ok = fstat(fd, &status) == 0;
  const bool owner_ok = stat_ok &&
      (user_owned ? status.st_uid == uid && status.st_gid == gid
                  : status.st_uid == 0);
  const bool mode_ok = stat_ok &&
      (user_owned ? (status.st_mode & 0077) == 0
                  : (status.st_mode & 0022) == 0);
  const bool permissions_ok = owner_ok && mode_ok &&
      (user_owned || fchmod(fd, mode) == 0);
  close(fd);
  *created = false;
  return permissions_ok;
}

bool ensure_mountpoint(const MountPlan &plan, uid_t uid,
                       bool *mountpoint_created) {
  if (mkdir("/run/media", 0755) != 0 && errno != EEXIST)
    return false;
  int media_fd = open("/run/media",
                      O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (media_fd < 0)
    return false;
  struct stat media_status{};
  if (fstat(media_fd, &media_status) != 0 || media_status.st_uid != 0 ||
      (media_status.st_mode & 0022) != 0) {
    close(media_fd);
    errno = EPERM;
    return false;
  }

  bool plainroot_created = false;
  if (!make_directory(media_fd, "plainroot", 0, 0, 0755, false,
                      &plainroot_created)) {
    close(media_fd);
    return false;
  }
  const int plainroot_fd = openat(media_fd, "plainroot",
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                      O_NOFOLLOW);
  close(media_fd);
  if (plainroot_fd < 0)
    return false;

  char user_name[32]{};
  const int user_length =
      std::snprintf(user_name, sizeof(user_name), "u%u", uid);
  bool user_created = false;
  // The caller must be able to traverse to the mounted root, but cannot list
  // or create entries in this root-owned per-user directory.
  if (user_length <= 0 || static_cast<size_t>(user_length) >= sizeof(user_name) ||
      !make_directory(plainroot_fd, user_name, 0, 0, 0711, false,
                      &user_created)) {
    close(plainroot_fd);
    return false;
  }
  const int user_fd = openat(plainroot_fd, user_name,
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  close(plainroot_fd);
  if (user_fd < 0)
    return false;

  const auto slash = plan.target.find_last_of('/');
  if (slash == std::string::npos || slash + 1 >= plan.target.size()) {
    close(user_fd);
    errno = EINVAL;
    return false;
  }
  const std::string mount_name = plan.target.substr(slash + 1);
  bool created = false;
  const bool result =
      make_directory(user_fd, mount_name.c_str(), 0, 0, 0700, false,
                     &created);
  close(user_fd);
  if (result)
    *mountpoint_created = created;
  return result;
}

void remove_mountpoint(const Operation &operation) {
  if (!operation.mountpoint_managed)
    return;
  const std::string &target =
      operation.status.kind == OperationKind::mount
          ? operation.mount_plan.target
          : operation.unmount_plan.target;
  const auto slash = target.find_last_of('/');
  if (slash == std::string::npos)
    return;
  const std::string mount_name = target.substr(slash + 1);
  char user_name[32]{};
  const int user_length = std::snprintf(user_name, sizeof(user_name), "u%u",
                                       operation.caller_uid);
  if (user_length <= 0 || static_cast<size_t>(user_length) >= sizeof(user_name))
    return;
  const int media_fd = open("/run/media",
                            O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  if (media_fd < 0)
    return;
  struct stat media_status{};
  if (fstat(media_fd, &media_status) != 0 || media_status.st_uid != 0 ||
      (media_status.st_mode & 0022) != 0) {
    close(media_fd);
    return;
  }
  const int plainroot_fd = openat(media_fd, "plainroot",
                                  O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                      O_NOFOLLOW);
  close(media_fd);
  if (plainroot_fd < 0)
    return;
  struct stat plainroot_status{};
  if (fstat(plainroot_fd, &plainroot_status) != 0 ||
      plainroot_status.st_uid != 0 ||
      (plainroot_status.st_mode & 0022) != 0) {
    close(plainroot_fd);
    return;
  }
  const int user_fd = openat(plainroot_fd, user_name,
                             O_RDONLY | O_DIRECTORY | O_CLOEXEC | O_NOFOLLOW);
  close(plainroot_fd);
  if (user_fd < 0)
    return;
  struct stat user_status{};
  if (fstat(user_fd, &user_status) != 0 || user_status.st_uid != 0 ||
      (user_status.st_mode & 0022) != 0) {
    close(user_fd);
    return;
  }
  struct stat mountpoint_status{};
  const int mountpoint_fd = openat(user_fd, mount_name.c_str(),
                                   O_RDONLY | O_DIRECTORY | O_CLOEXEC |
                                       O_NOFOLLOW);
  if (mountpoint_fd < 0 || fstat(mountpoint_fd, &mountpoint_status) != 0 ||
      mountpoint_status.st_uid != 0 ||
      (mountpoint_status.st_mode & 0022) != 0) {
    if (mountpoint_fd >= 0)
      close(mountpoint_fd);
    close(user_fd);
    return;
  }
  close(mountpoint_fd);
  (void)unlinkat(user_fd, mount_name.c_str(), AT_REMOVEDIR);
  close(user_fd);
}

OperationError map_mount_policy_error(MountPlanError error) {
  switch (error) {
  case MountPlanError::partial_snapshot:
    return OperationError::incomplete_snapshot;
  case MountPlanError::unsupported_filesystem:
    return OperationError::unsupported_filesystem;
  case MountPlanError::already_mounted:
    return OperationError::already_mounted;
  case MountPlanError::mount_not_owned:
    return OperationError::mount_not_owned;
  case MountPlanError::none:
    break;
  case MountPlanError::invalid_argument:
  case MountPlanError::volume_not_found:
  case MountPlanError::block_device_not_found:
  case MountPlanError::mount_not_found:
  case MountPlanError::invalid_source:
    return OperationError::stale_entity;
  }
  return OperationError::invalid_request;
}

bool revalidate_volume(Operation &operation, std::string_view volume_id) {
  const plainroot_storage_bytes_v1 requested{volume_id.data(),
                                             volume_id.size()};
  plainroot_storage_error_v1 error{};
  error.struct_size = sizeof(error);
  const auto result = plainroot_storage_snapshot_revalidate_volume_v1(
      operation.validation_snapshot, requested, &error);
  if (result == PLAINROOT_STORAGE_OK)
    return true;
  if (result == PLAINROOT_STORAGE_INCOMPLETE)
    fail(operation, OperationError::incomplete_snapshot);
  else if (result == PLAINROOT_STORAGE_STALE)
    fail(operation, OperationError::stale_entity);
  else
    fail(operation, OperationError::catalog_failed);
  return false;
}

int append_mount_properties(sd_bus_message *message, const Operation &operation) {
  const auto &plan = operation.mount_plan;
  int result = sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY,
                                             "(sv)");
  if (result < 0)
    return result;
  const std::string description =
      "Plainroot storage volume " + operation.object_id + " for uid " +
      std::to_string(operation.caller_uid);
  for (const auto &[property, value] :
       std::array<std::pair<const char *, const std::string *>, 5>{{
           {"Description", &description},
           {"What", &plan.source},
           {"Where", &plan.target},
           {"Type", &plan.filesystem_type},
           {"Options", &plan.options},
       }}) {
    result = sd_bus_message_append(message, "(sv)", property, "s",
                                   value->c_str());
    if (result < 0)
      return result;
  }
  result = sd_bus_message_append(message, "(sv)", "DirectoryMode", "u",
                                 0700U);
  if (result >= 0)
    result = sd_bus_message_append(message, "(sv)", "CollectMode", "s",
                                   "inactive-or-failed");
  if (result < 0)
    return result;
  result = sd_bus_message_close_container(message);
  if (result < 0)
    return result;
  return sd_bus_message_append(message, "a(sa(sv))", 0);
}

int systemd_reply(sd_bus_message *reply, void *userdata, sd_bus_error *error);

void request_reconciliation(Operation &operation) {
  if (plainroot_storage_catalog_request_refresh_v1(
          operation.manager->catalog) != PLAINROOT_STORAGE_OK) {
    if (operation.uncertain_systemd_reply)
      (void)transition(operation, OperationState::indeterminate,
                       OperationError::outcome_unknown);
    else
      fail(operation, OperationError::catalog_failed);
  }
}

void begin_systemd(Operation &operation) {
  if (sd_bus_track_count(operation.sender_track) == 0) {
    (void)cancel_pending_operation(operation);
    return;
  }

  const bool mounting = operation.status.kind == OperationKind::mount;
  if (mounting) {
    if (!ensure_mountpoint(operation.mount_plan, operation.caller_uid,
                           &operation.mountpoint_managed)) {
      fail(operation, OperationError::mountpoint_unavailable);
      return;
    }
  }

  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_method_call(
      operation.manager->bus, &message, kSystemdName, kSystemdPath,
      kSystemdInterface,
      mounting ? "StartTransientUnit" : "StopUnit");
  if (result < 0) {
    if (mounting)
      remove_mountpoint(operation);
    fail(operation, OperationError::systemd_failed);
    return;
  }

  if (mounting) {
    result = sd_bus_message_append(message, "ss",
                                   operation.mount_plan.unit_name.c_str(),
                                   "fail");
    if (result >= 0)
      result = append_mount_properties(message, operation);
  } else {
    result = sd_bus_message_append(message, "ss",
                                   operation.unmount_plan.unit_name.c_str(),
                                   "fail");
  }
  if (result >= 0) {
    const int owner = sender_has_owner(operation);
    if (owner <= 0) {
      sd_bus_message_unref(message);
      if (mounting)
        remove_mountpoint(operation);
      if (owner == 0)
        (void)cancel_pending_operation(operation);
      else
        fail(operation, OperationError::authorization_unavailable);
      return;
    }
    if (!transition(operation, OperationState::starting_unit)) {
      sd_bus_message_unref(message);
      if (mounting)
        remove_mountpoint(operation);
      return;
    }
    result = sd_bus_call_async(operation.manager->bus, &operation.systemd_slot,
                               message, systemd_reply, &operation, 0);
  }
  sd_bus_message_unref(message);
  if (result < 0) {
    if (mounting)
      remove_mountpoint(operation);
    fail(operation, OperationError::systemd_failed);
  }
}

void begin_mount(Operation &operation,
                 const plainroot_storage_snapshot *snapshot,
                 const MountPolicySnapshot &policy_snapshot,
                 uint64_t revision) {
  plainroot_storage_snapshot_retain_v1(
      const_cast<plainroot_storage_snapshot *>(snapshot));
  operation.validation_snapshot = const_cast<plainroot_storage_snapshot *>(snapshot);
  operation.status.object_revision = revision;
  MountPlan plan;
  const auto plan_error = plainroot::storaged::detail::make_mount_plan(
      policy_snapshot, operation.object_id, operation.caller_uid,
      operation.caller_gid, operation.request_read_only, &plan);
  if (plan_error != MountPlanError::none) {
    fail(operation, map_mount_policy_error(plan_error));
    return;
  }
  operation.mount_plan = std::move(plan);
  if (!revalidate_volume(operation, operation.object_id))
    return;
  begin_systemd(operation);
}

void begin_unmount(Operation &operation,
                   const plainroot_storage_snapshot *snapshot,
                   const MountPolicySnapshot &policy_snapshot,
                   uint64_t revision) {
  plainroot::storaged::detail::UnmountPlan plan;
  const auto plan_error = plainroot::storaged::detail::make_unmount_plan(
      policy_snapshot, operation.object_id, operation.caller_uid, &plan);
  if (plan_error != MountPlanError::none) {
    fail(operation, map_mount_policy_error(plan_error));
    return;
  }
  operation.status.object_revision = revision;
  plainroot_storage_snapshot_retain_v1(
      const_cast<plainroot_storage_snapshot *>(snapshot));
  operation.validation_snapshot = const_cast<plainroot_storage_snapshot *>(snapshot);
  operation.unmount_plan = std::move(plan);
  operation.mountpoint_managed = true;
  if (!revalidate_volume(operation, operation.unmount_plan.volume_id))
    return;
  begin_systemd(operation);
}

bool systemd_error_is_uncertain(const sd_bus_error *error) {
  if (error == nullptr || error->name == nullptr)
    return false;
  return std::strcmp(error->name, "org.freedesktop.DBus.Error.NoReply") == 0 ||
         std::strcmp(error->name, "org.freedesktop.DBus.Error.Timeout") == 0 ||
         std::strcmp(error->name,
                     "org.freedesktop.DBus.Error.Disconnected") == 0;
}

int systemd_reply(sd_bus_message *reply, void *userdata, sd_bus_error *error) {
  auto &operation = *static_cast<Operation *>(userdata);
  sd_bus_slot_unref(operation.systemd_slot);
  operation.systemd_slot = nullptr;
  const sd_bus_error *reply_error =
      reply == nullptr ? nullptr : sd_bus_message_get_error(reply);
  if (reply == nullptr || sd_bus_message_is_method_error(reply, nullptr) > 0) {
    operation.uncertain_systemd_reply =
        reply == nullptr || systemd_error_is_uncertain(error) ||
        systemd_error_is_uncertain(reply_error);
    if (operation.uncertain_systemd_reply) {
      if (transition(operation, OperationState::reconciling))
        request_reconciliation(operation);
    } else {
      if (operation.status.kind == OperationKind::mount)
        remove_mountpoint(operation);
      fail(operation, OperationError::systemd_failed);
    }
    return 1;
  }

  const char *job_path = nullptr;
  if (sd_bus_message_read(reply, "o", &job_path) < 0 || job_path == nullptr) {
    operation.uncertain_systemd_reply = true;
    if (transition(operation, OperationState::reconciling))
      request_reconciliation(operation);
    return 1;
  }
  operation.job_path = job_path;
  if (!transition(operation, OperationState::awaiting_job))
    return 1;
  if (operation.early_job_path == operation.job_path) {
    operation.job_result = std::move(operation.early_job_result);
    if (transition(operation, OperationState::reconciling))
      request_reconciliation(operation);
  }
  return 1;
}

void reconcile(Operation &operation, const MountPolicySnapshot &snapshot,
               uint64_t revision) {
  operation.status.object_revision = revision;
  bool target_present = false;
  bool expected_mount_present = false;
  const std::string_view target =
      operation.status.kind == OperationKind::mount
          ? operation.mount_plan.target
          : operation.unmount_plan.target;
  for (const auto &mount : snapshot.mounts) {
    if (mount.target != target)
      continue;
    target_present = true;
    if (operation.status.kind == OperationKind::mount &&
        mount.device_major == operation.mount_plan.device_major &&
        mount.device_minor == operation.mount_plan.device_minor &&
        mount.filesystem_type == operation.mount_plan.filesystem_type)
      expected_mount_present = true;
    break;
  }

  const bool desired_state = operation.status.kind == OperationKind::mount
                                 ? expected_mount_present
                                 : !target_present;
  if (desired_state) {
    if (operation.status.kind == OperationKind::unmount)
      remove_mountpoint(operation);
    (void)transition(operation, OperationState::succeeded);
  } else if (operation.uncertain_systemd_reply) {
    (void)transition(operation, OperationState::indeterminate,
                     OperationError::outcome_unknown);
  } else {
    if (operation.status.kind == OperationKind::mount)
      remove_mountpoint(operation);
    // A failed normal stop that leaves the target mounted is actionable as a
    // busy unmount: callers should close open files and retry.
    const OperationError error =
        operation.status.kind == OperationKind::unmount && target_present &&
                operation.job_result == "failed"
            ? OperationError::busy
            : OperationError::systemd_failed;
    (void)transition(operation, OperationState::failed, error);
  }
}

void fail_snapshot_waiters(plainroot_storaged_operation_manager *manager) {
  for (auto &[id, operation] : manager->operations) {
    (void)id;
    if (operation->status.state == OperationState::refreshing_snapshot)
      fail(*operation, OperationError::catalog_failed);
    else if (operation->status.state == OperationState::reconciling)
      (void)transition(*operation, OperationState::indeterminate,
                       OperationError::outcome_unknown);
  }
}

int job_removed(sd_bus_message *message, void *userdata, sd_bus_error *) {
  auto &manager = *static_cast<plainroot_storaged_operation_manager *>(userdata);
  uint32_t id = 0;
  const char *job_path = nullptr;
  const char *unit = nullptr;
  const char *result = nullptr;
  if (sd_bus_message_read(message, "uoss", &id, &job_path, &unit, &result) <
          0 ||
      job_path == nullptr || unit == nullptr || result == nullptr)
    return 0;
  (void)id;
  for (auto &[operation_id, operation] : manager.operations) {
    (void)operation_id;
    const std::string_view expected_unit =
        operation->status.kind == OperationKind::mount
            ? operation->mount_plan.unit_name
            : operation->unmount_plan.unit_name;
    if (unit != expected_unit)
      continue;
    if (operation->status.state == OperationState::starting_unit) {
      operation->early_job_path = job_path;
      operation->early_job_result = result;
      return 0;
    }
    if (operation->status.state != OperationState::awaiting_job ||
        operation->job_path != job_path)
      continue;
    operation->job_result = result;
    if (transition(*operation, OperationState::reconciling))
      request_reconciliation(*operation);
    return 0;
  }
  return 0;
}

bool read_array(sd_bus_message *call, std::string &value) {
  const void *data = nullptr;
  size_t size = 0;
  if (sd_bus_message_read_array(call, SD_BUS_TYPE_BYTE, &data, &size) < 0 ||
      (size != 0 && data == nullptr))
    return false;
  if (size == 0)
    value.clear();
  else
    value.assign(static_cast<const char *>(data), size);
  return true;
}

int reply_operation_id(sd_bus_message *call, std::string_view id) {
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_return(call, &reply);
  if (result >= 0)
    result = sd_bus_message_append_array(reply, SD_BUS_TYPE_BYTE, id.data(),
                                         id.size());
  if (result >= 0)
    result = sd_bus_send(sd_bus_message_get_bus(call), reply, nullptr);
  sd_bus_message_unref(reply);
  return result < 0 ? result : 1;
}

Operation *find_operation(plainroot_storaged_operation_manager *manager,
                          std::string_view id) {
  const auto found = manager->operations.find(std::string(id));
  return found == manager->operations.end() ? nullptr : found->second.get();
}

int request_operation(sd_bus_message *call,
                      plainroot_storaged_operation_manager *manager,
                      OperationKind kind, std::string object_id,
                      bool request_read_only) {
  const char *sender = sd_bus_message_get_sender(call);
  if (sender == nullptr || object_id.empty() || object_id.size() > 64 ||
      object_id.find('\0') != std::string::npos)
    return reply_invalid(call);
  if (duplicate_active_request(manager, kind, object_id))
    return reply_error(call, "org.plainroot.Storaged.Error.Busy",
                       "an operation for this entity is already active");

  prune_operations(manager);
  if (manager->operations.size() >= kMaximumOperations)
    return reply_error(call, "org.plainroot.Storaged.Error.Busy",
                       "too many storage operations are active");

  sd_bus_creds *credentials = nullptr;
  int result = sd_bus_query_sender_creds(
      call, SD_BUS_CREDS_EUID | SD_BUS_CREDS_EGID | SD_BUS_CREDS_AUGMENT,
      &credentials);
  if (result < 0)
    return reply_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                       "unable to identify the caller");
  uid_t uid = 0;
  gid_t gid = 0;
  result = sd_bus_creds_get_euid(credentials, &uid);
  if (result >= 0)
    result = sd_bus_creds_get_egid(credentials, &gid);
  sd_bus_creds_unref(credentials);
  if (result < 0)
    return reply_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                       "unable to identify the caller");

  auto operation = std::make_unique<Operation>();
  operation->manager = manager;
  operation->id = random_id();
  operation->object_id = std::move(object_id);
  operation->sender = sender;
  operation->caller_uid = static_cast<uint32_t>(uid);
  operation->caller_gid = static_cast<uint32_t>(gid);
  operation->request_read_only = request_read_only;
  operation->status.kind = kind;
  if (operation->id.empty())
    return reply_error(call, "org.freedesktop.DBus.Error.Failed",
                       "unable to create an operation identifier");
  result = sd_bus_track_new(manager->bus, &operation->sender_track,
                            sender_disconnected, operation.get());
  if (result >= 0)
    result = sd_bus_track_add_sender(operation->sender_track, call);
  if (result < 0)
    return reply_error(call, "org.freedesktop.DBus.Error.Failed",
                       "unable to track the operation requester");

  const std::string operation_id = operation->id;
  auto *raw_operation = operation.get();
  manager->operations.emplace(operation_id, std::move(operation));
  manager->insertion_order.push_back(operation_id);
  if (!transition(*raw_operation, OperationState::authorizing)) {
    manager->operations.erase(operation_id);
    return reply_error(call, "org.freedesktop.DBus.Error.Failed",
                       "unable to initialize operation");
  }
  result = request_authorization(*raw_operation);
  if (result < 0) {
    manager->operations.erase(operation_id);
    return reply_error(call, "org.freedesktop.DBus.Error.Failed",
                       "unable to start authorization");
  }
  result = reply_operation_id(call, operation_id);
  if (result < 0) {
    cancel_authorization(*raw_operation);
    manager->operations.erase(operation_id);
    return result;
  }
  return 1;
}

int read_operation_id(sd_bus_message *call, std::string &id) {
  if (!read_array(call, id) || id.empty() || id.size() > 64 ||
      id.find('\0') != std::string::npos)
    return -EINVAL;
  return 0;
}

} // namespace

int plainroot_storaged_operations_create(
    sd_bus *bus, plainroot_storage_catalog *catalog,
    plainroot_storaged_operation_manager **output) {
  if (bus == nullptr || catalog == nullptr || output == nullptr)
    return -EINVAL;
  *output = nullptr;
  auto manager = std::make_unique<plainroot_storaged_operation_manager>();
  manager->bus = bus;
  manager->catalog = catalog;
  const int result = sd_bus_match_signal(
      bus, &manager->job_removed_slot, kSystemdName, kSystemdPath,
      kSystemdInterface, "JobRemoved", job_removed, manager.get());
  if (result < 0)
    return result;
  *output = manager.release();
  return 0;
}

void plainroot_storaged_operations_destroy(
    plainroot_storaged_operation_manager *manager) {
  if (manager == nullptr)
    return;
  sd_bus_slot_unref(manager->job_removed_slot);
  delete manager;
}

void plainroot_storaged_operations_on_snapshot(
    plainroot_storaged_operation_manager *manager,
    const plainroot_storage_snapshot *snapshot) {
  if (manager == nullptr || snapshot == nullptr)
    return;
  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_storage_snapshot_get_info_v1(snapshot, &info) !=
      PLAINROOT_STORAGE_OK) {
    fail_snapshot_waiters(manager);
    return;
  }

  MountPolicySnapshot policy_snapshot;
  try {
    if (!build_policy_snapshot(snapshot, policy_snapshot)) {
      fail_snapshot_waiters(manager);
      return;
    }
  } catch (...) {
    fail_snapshot_waiters(manager);
    return;
  }

  for (auto &[id, operation] : manager->operations) {
    (void)id;
    if (operation->status.state == OperationState::refreshing_snapshot) {
      if (info.revision <= operation->refresh_baseline)
        continue;
      operation->status.object_revision = info.revision;
      if (!transition(*operation, OperationState::validating))
        continue;
      if ((info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0U) {
        fail(*operation, OperationError::incomplete_snapshot);
        continue;
      }
      if (operation->status.kind == OperationKind::mount)
        begin_mount(*operation, snapshot, policy_snapshot, info.revision);
      else
        begin_unmount(*operation, snapshot, policy_snapshot, info.revision);
      continue;
    }
    if (operation->status.state == OperationState::reconciling) {
      if (info.revision <= operation->status.object_revision)
        continue;
      operation->status.object_revision = info.revision;
      if ((info.flags & PLAINROOT_STORAGE_SNAPSHOT_PARTIAL) != 0U) {
        (void)transition(*operation, OperationState::indeterminate,
                         OperationError::outcome_unknown);
        continue;
      }
      reconcile(*operation, policy_snapshot, info.revision);
    }
  }
}

int plainroot_storaged_operations_mount(sd_bus_message *call, void *userdata,
                                       sd_bus_error *) {
  auto *manager = static_cast<plainroot_storaged_operation_manager *>(userdata);
  std::string volume_id;
  if (manager == nullptr || !read_array(call, volume_id) || volume_id.empty() ||
      volume_id.size() > 64 || volume_id.find('\0') != std::string::npos)
    return reply_invalid(call);
  int read_only = 0;
  if (sd_bus_message_read(call, "b", &read_only) < 0)
    return reply_invalid(call);
  return request_operation(call, manager, OperationKind::mount,
                           std::move(volume_id), read_only != 0);
}

int plainroot_storaged_operations_unmount(sd_bus_message *call, void *userdata,
                                          sd_bus_error *) {
  auto *manager = static_cast<plainroot_storaged_operation_manager *>(userdata);
  std::string mount_id;
  if (manager == nullptr || !read_array(call, mount_id) || mount_id.empty() ||
      mount_id.size() > 64 || mount_id.find('\0') != std::string::npos)
    return reply_invalid(call);
  return request_operation(call, manager, OperationKind::unmount,
                           std::move(mount_id), false);
}

int plainroot_storaged_operations_get(sd_bus_message *call, void *userdata,
                                      sd_bus_error *) {
  auto *manager = static_cast<plainroot_storaged_operation_manager *>(userdata);
  std::string id;
  if (manager == nullptr || read_operation_id(call, id) < 0)
    return reply_invalid(call);
  prune_operations(manager);
  Operation *operation = find_operation(manager, id);
  if (operation == nullptr)
    return reply_error(call, "org.plainroot.Storaged.Error.NotFound",
                       "operation does not exist");
  const char *sender = sd_bus_message_get_sender(call);
  if (sender == nullptr || operation->sender != sender)
    return reply_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                       "operation belongs to another caller");
  return sd_bus_reply_method_return(
      call, "uuut", static_cast<uint32_t>(operation->status.kind),
      static_cast<uint32_t>(operation->status.state),
      static_cast<uint32_t>(operation->status.error),
      operation->status.object_revision);
}

int plainroot_storaged_operations_cancel(sd_bus_message *call, void *userdata,
                                         sd_bus_error *) {
  auto *manager = static_cast<plainroot_storaged_operation_manager *>(userdata);
  std::string id;
  if (manager == nullptr || read_operation_id(call, id) < 0)
    return reply_invalid(call);
  prune_operations(manager);
  Operation *operation = find_operation(manager, id);
  if (operation == nullptr)
    return reply_error(call, "org.plainroot.Storaged.Error.NotFound",
                       "operation does not exist");
  const char *sender = sd_bus_message_get_sender(call);
  if (sender == nullptr || operation->sender != sender)
    return reply_error(call, "org.freedesktop.DBus.Error.AccessDenied",
                       "operation belongs to another caller");
  if (!cancel_pending_operation(*operation))
    return reply_error(call, "org.plainroot.Storaged.Error.TooLate",
                       "the system operation has already started");
  return sd_bus_reply_method_return(call, "");
}
