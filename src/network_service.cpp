#include "network_service.hpp"

#include "fuse_capability.hpp"
#include "sftp_mount_policy.hpp"
#include "sftp_mountpoint.hpp"

#include <systemd/sd-bus.h>

#include <fcntl.h>
#include <poll.h>
#include <signal.h>
#include <sys/random.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <fstream>
#include <memory>
#include <new>
#include <sstream>
#include <string>
#include <string_view>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

namespace {

using plainroot::storaged::detail::SftpEndpoint;
using plainroot::storaged::detail::SftpMountPlan;
using plainroot::storaged::detail::SftpMountpoint;
using plainroot::storaged::detail::SftpMountpointError;
using plainroot::storaged::detail::SftpMountPlanError;
using plainroot::storaged::detail::FuseMountCapabilityFailure;
using plainroot::storaged::detail::create_sftp_mountpoint;
using plainroot::storaged::detail::probe_fuse_mount_capability;
using plainroot::storaged::detail::make_sftp_mount_plan;
using plainroot::storaged::detail::remove_sftp_mountpoint;

constexpr char kBusName[] = "org.plainroot.Networkd";
constexpr char kObjectPath[] = "/org/plainroot/Networkd";
constexpr char kInterface[] = "org.plainroot.Networkd1";
constexpr char kSystemdName[] = "org.freedesktop.systemd1";
constexpr char kSystemdPath[] = "/org/freedesktop/systemd1";
constexpr char kSystemdInterface[] = "org.freedesktop.systemd1.Manager";
constexpr size_t kIdentifierSize = 32U;
constexpr size_t kMaximumOperations = 256U;
constexpr uint64_t kMountReadyTimeoutUsec = 20U * 1000000U;
constexpr uint64_t kUnmountStopTimeoutUsec = 30U * 1000000U;
constexpr uint64_t kLoopIntervalUsec = 100U * 1000U;
constexpr size_t kMaximumAgentSocketPath = 4096U;

volatile sig_atomic_t g_stopping = 0;

void handle_signal(int) { g_stopping = 1; }

bool is_usable_agent_socket(const std::string &path, uid_t expected_uid) {
  sockaddr_un address{};
  if (path.empty() || path.front() != '/' ||
      path.size() >= sizeof(address.sun_path))
    return false;

  struct stat info {};
  if (lstat(path.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
      info.st_uid != expected_uid)
    return false;

  const int socket_fd =
      socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC | SOCK_NONBLOCK, 0);
  if (socket_fd < 0)
    return false;

  address.sun_family = AF_UNIX;
  std::memcpy(address.sun_path, path.c_str(), path.size() + 1U);
  const bool connected =
      connect(socket_fd, reinterpret_cast<const sockaddr *>(&address),
              sizeof(address)) == 0;
  (void)close(socket_fd);
  return connected;
}

enum class OperationKind : uint32_t { connect = 0, disconnect = 1 };
enum class OperationState : uint32_t {
  accepted = 0,
  connecting = 1,
  unmounting = 2,
  stopping = 3,
  succeeded = 4,
  failed = 5,
  cancelled = 6,
  indeterminate = 7,
};
enum class OperationError : uint32_t {
  none = 0,
  invalid_request = 1,
  dependency_unavailable = 2,
  mountpoint_unavailable = 3,
  systemd_failed = 4,
  connection_failed = 5,
  unmount_failed = 6,
  cancelled = 7,
  outcome_unknown = 8,
  mount_failed = 9,
};
enum class Phase {
  queued,
  connect_method_reply,
  connect_job,
  waiting_for_mount,
  unmount_method_reply,
  unmount_job,
  stop_method_reply,
  stop_job,
  cancel_stop_method_reply,
  cancel_stop_job,
  timeout_stop_method_reply,
  timeout_stop_job,
  terminal,
};

struct Operation {
  plainroot_network_service *service = nullptr;
  std::string id;
  std::string mount_id;
  std::string mount_path;
  std::string host;
  std::string username;
  std::string remote_path;
  uint16_t port = 22;
  std::string mount_unit;
  std::string mount_unit_path;
  std::string job_path;
  OperationKind kind = OperationKind::connect;
  OperationState state = OperationState::accepted;
  OperationError error = OperationError::none;
  Phase phase = Phase::queued;
  SftpMountpoint pending_mountpoint;
  sd_bus_slot *systemd_call_slot = nullptr;
  sd_bus_slot *unit_state_call_slot = nullptr;
  bool cancel_requested = false;
  bool timed_out = false;
  uint64_t deadline_usec = 0;
  uint64_t next_unit_state_poll_usec = 0;
};

struct MountedShare {
  std::string id;
  std::string path;
  std::string host;
  std::string username;
  std::string remote_path;
  std::string unit_name;
  SftpMountpoint mountpoint;
  unsigned int missing_mount_checks = 0;
};

struct PendingJobResult {
  std::string unit;
  std::string result;
};

} // namespace

struct plainroot_network_service_impl {
  uid_t uid = 0;
  std::string runtime_directory;
  std::string sshfs_path;
  std::string fusermount_path;
  std::string ssh_auth_socket;
  bool allow_root_for_test = false;
  std::string mountinfo_path = "/proc/self/mountinfo";
  uint64_t revision = 1;
  std::unordered_map<std::string, std::unique_ptr<Operation>> operations;
  std::deque<std::string> operation_order;
  std::unordered_map<std::string, std::unique_ptr<MountedShare>> shares;
  std::unordered_map<std::string, std::string> active_by_mount;
  std::unordered_map<std::string, std::string> jobs_to_operations;
  std::unordered_map<std::string, PendingJobResult> early_job_results;
  std::unordered_set<std::string> mounted_paths;
};

namespace {

std::string hex_identifier(const std::array<unsigned char, 16> &bytes) {
  constexpr char digits[] = "0123456789abcdef";
  std::string output;
  output.resize(kIdentifierSize);
  for (size_t index = 0; index < bytes.size(); ++index) {
    output[index * 2U] = digits[bytes[index] >> 4U];
    output[index * 2U + 1U] = digits[bytes[index] & 0x0fU];
  }
  return output;
}

bool create_identifier(std::string *output) {
  if (output == nullptr)
    return false;
  std::array<unsigned char, 16> bytes{};
  size_t offset = 0;
  while (offset < bytes.size()) {
    const ssize_t count = getrandom(bytes.data() + offset,
                                    bytes.size() - offset, 0);
    if (count < 0) {
      if (errno == EINTR)
        continue;
      return false;
    }
    if (count == 0)
      return false;
    offset += static_cast<size_t>(count);
  }
  *output = hex_identifier(bytes);
  return true;
}

bool valid_identifier(std::string_view value) {
  if (value.size() != kIdentifierSize)
    return false;
  return std::all_of(value.begin(), value.end(), [](char character) {
    return (character >= '0' && character <= '9') ||
           (character >= 'a' && character <= 'f');
  });
}

bool is_terminal(OperationState state) {
  return state == OperationState::succeeded ||
         state == OperationState::failed ||
         state == OperationState::cancelled ||
         state == OperationState::indeterminate;
}

uint64_t monotonic_usec() {
  timespec now{};
  if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
    return 0;
  return static_cast<uint64_t>(now.tv_sec) * 1000000U +
         static_cast<uint64_t>(now.tv_nsec) / 1000U;
}

std::string normalized_program(const char *name,
                               const std::array<const char *, 6> &directories) {
  for (const char *directory : directories) {
    std::string candidate(directory);
    candidate.push_back('/');
    candidate += name;
    struct stat status {};
    if (stat(candidate.c_str(), &status) != 0 || !S_ISREG(status.st_mode) ||
        status.st_uid != 0 || (status.st_mode & 0022) != 0 ||
        access(candidate.c_str(), X_OK) != 0)
      continue;
    std::array<char, 4096> resolved{};
    if (realpath(candidate.c_str(), resolved.data()) == nullptr)
      continue;
    return resolved.data();
  }
  return {};
}

std::string decode_mountinfo_path(std::string_view value) {
  std::string output;
  output.reserve(value.size());
  for (size_t index = 0; index < value.size(); ++index) {
    if (value[index] == '\\' && index + 3U < value.size() &&
        value[index + 1U] >= '0' && value[index + 1U] <= '7' &&
        value[index + 2U] >= '0' && value[index + 2U] <= '7' &&
        value[index + 3U] >= '0' && value[index + 3U] <= '7') {
      const int byte = (value[index + 1U] - '0') * 64 +
                       (value[index + 2U] - '0') * 8 +
                       (value[index + 3U] - '0');
      output.push_back(static_cast<char>(byte));
      index += 3U;
    } else {
      output.push_back(value[index]);
    }
  }
  return output;
}

bool refresh_mount_snapshot(plainroot_network_service_impl *impl) {
  if (impl == nullptr)
    return false;
  std::ifstream mountinfo(impl->mountinfo_path);
  if (!mountinfo)
    return false;

  std::unordered_set<std::string> current;
  std::string line;
  try {
    while (std::getline(mountinfo, line)) {
      std::istringstream fields(line);
      std::string id;
      std::string parent;
      std::string device;
      std::string root;
      std::string mountpoint;
      if (!(fields >> id >> parent >> device >> root >> mountpoint))
        continue;
      std::string separator;
      while (fields >> separator && separator != "-") {
      }
      std::string filesystem_type;
      if (separator != "-" || !(fields >> filesystem_type) ||
          !std::string_view(filesystem_type).starts_with("fuse.sshfs"))
        continue;
      current.insert(decode_mountinfo_path(mountpoint));
    }
  } catch (...) {
    return false;
  }
  if (mountinfo.bad())
    return false;
  impl->mounted_paths.swap(current);
  return true;
}

bool fuse_mounted(const plainroot_network_service_impl &impl,
                  const std::string &path) {
  return !path.empty() && impl.mounted_paths.contains(path);
}

int sender_is_session_user(sd_bus_message *call, uid_t expected_uid) {
  sd_bus_creds *credentials = nullptr;
  int result = sd_bus_query_sender_creds(call, SD_BUS_CREDS_EUID,
                                         &credentials);
  if (result < 0)
    return result;
  uid_t sender_uid = static_cast<uid_t>(-1);
  result = sd_bus_creds_get_euid(credentials, &sender_uid);
  sd_bus_creds_unref(credentials);
  if (result < 0)
    return result;
  return sender_uid == expected_uid ? 0 : -EACCES;
}

int reply_error(sd_bus_message *call, const char *name, const char *message) {
  return sd_bus_reply_method_errorf(call, name, "%s", message);
}

int reply_operation_id(sd_bus_message *call, std::string_view operation_id) {
  const std::string id(operation_id);
  return sd_bus_reply_method_return(call, "s", id.c_str());
}

int append_property_string(sd_bus_message *message, const char *name,
                           const char *value) {
  return sd_bus_message_append(message, "(sv)", name, "s", value);
}

int append_property_bool(sd_bus_message *message, const char *name,
                         int value) {
  return sd_bus_message_append(message, "(sv)", name, "b", value != 0);
}

int append_property_u64(sd_bus_message *message, const char *name,
                        uint64_t value) {
  return sd_bus_message_append(message, "(sv)", name, "t", value);
}

int append_property_string_array(sd_bus_message *message, const char *name,
                                 const std::vector<std::string> &values) {
  int result = sd_bus_message_open_container(message, SD_BUS_TYPE_STRUCT,
                                             "sv");
  if (result >= 0)
    result = sd_bus_message_append(message, "s", name);
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_VARIANT, "as");
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY, "s");
  if (result >= 0) {
    for (const auto &value : values) {
      result = sd_bus_message_append(message, "s", value.c_str());
      if (result < 0)
        break;
    }
  }
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  return result;
}

int append_exec_array(sd_bus_message *message, const char *property_name,
                      const std::string &executable,
                      const std::vector<std::string> &arguments,
                      bool ignore_failure) {
  int result = sd_bus_message_open_container(message, SD_BUS_TYPE_STRUCT,
                                             "sv");
  if (result >= 0)
    result = sd_bus_message_append(message, "s", property_name);
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_VARIANT,
                                           "a(sasb)");
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY,
                                           "(sasb)");
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_STRUCT,
                                           "sasb");
  if (result >= 0)
    result = sd_bus_message_append(message, "s", executable.c_str());
  if (result >= 0)
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY, "s");
  if (result >= 0) {
    for (const auto &argument : arguments) {
      result = sd_bus_message_append(message, "s", argument.c_str());
      if (result < 0)
        break;
    }
  }
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_append(message, "b", ignore_failure);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  if (result >= 0)
    result = sd_bus_message_close_container(message);
  return result;
}

int open_unit_properties(sd_bus_message *message) {
  return sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY, "(sv)");
}

int close_unit_properties(sd_bus_message *message) {
  return sd_bus_message_close_container(message);
}

int append_mount_service_properties(sd_bus_message *message,
                                   const plainroot_network_service_impl &impl,
                                   const Operation &operation,
                                   const SftpMountPlan &plan) {
  int result = open_unit_properties(message);
  if (result >= 0) {
    const std::vector<std::string> session_targets{
        "graphical-session.target"};
    result = append_property_string_array(message, "PartOf",
                                          session_targets);
  }
  if (result >= 0)
    result = append_property_string(message, "Description",
                                    "Plainroot SFTP network mount");
  if (result >= 0)
    result = append_property_string(message, "Type", "exec");
  if (result >= 0) {
    if (is_usable_agent_socket(impl.ssh_auth_socket, impl.uid)) {
      // Forward only the user's live local agent endpoint; private key bytes
      // and passphrases never enter the transient unit properties.
      const std::vector<std::string> environment{
          "SSH_AUTH_SOCK=" + impl.ssh_auth_socket};
      result = append_property_string_array(message, "Environment",
                                            environment);
    } else {
      // A user manager may inject its own environment into transient units.
      // Explicitly clear a stale manager value when this process cannot
      // validate and safely forward the agent endpoint.
      const std::vector<std::string> unset_environment{"SSH_AUTH_SOCK"};
      result = append_property_string_array(message, "UnsetEnvironment",
                                            unset_environment);
    }
  }
  if (result >= 0)
    result = append_property_string(message, "KillMode", "control-group");
  if (result >= 0)
    result = append_property_string(message, "CollectMode",
                                    "inactive-or-failed");
  if (result >= 0)
    result = append_property_bool(message, "SendSIGKILL", 1);
  if (result >= 0)
    result = append_property_u64(message, "TimeoutStopUSec",
                                 kUnmountStopTimeoutUsec);
  if (result >= 0)
    result = append_exec_array(message, "ExecStart", impl.sshfs_path,
                               plan.arguments, false);
  if (result >= 0) {
    const std::vector<std::string> readiness_arguments{
        "/usr/bin/test", "-d", operation.mount_path};
    result = append_exec_array(message, "ExecStartPost", "/usr/bin/test",
                               readiness_arguments, false);
  }
  if (result >= 0)
    result = append_property_u64(message, "TimeoutStartUSec",
                                 kMountReadyTimeoutUsec);
  if (result >= 0) {
    const std::vector<std::string> cleanup_arguments{
        impl.fusermount_path, "-u", operation.mount_path};
    result = append_exec_array(message, "ExecStopPost", impl.fusermount_path,
                               cleanup_arguments, true);
  }
  if (result >= 0)
    result = close_unit_properties(message);
  return result;
}

int append_unmount_service_properties(sd_bus_message *message,
                                      const plainroot_network_service_impl &impl,
                                      const Operation &operation) {
  int result = open_unit_properties(message);
  if (result >= 0)
    result = append_property_string(message, "Description",
                                    "Plainroot SFTP normal unmount");
  if (result >= 0)
    result = append_property_string(message, "Type", "oneshot");
  if (result >= 0)
    result = append_property_string(message, "CollectMode",
                                    "inactive-or-failed");
  if (result >= 0) {
    const std::vector<std::string> arguments{
        impl.fusermount_path, "-u", operation.mount_path};
    result = append_exec_array(message, "ExecStart", impl.fusermount_path,
                               arguments, false);
  }
  if (result >= 0)
    result = append_property_u64(message, "TimeoutStartUSec", 10U * 1000000U);
  if (result >= 0)
    result = close_unit_properties(message);
  return result;
}

int append_empty_auxiliary_units(sd_bus_message *message) {
  return sd_bus_message_append(message, "a(sa(sv))", 0);
}

int emit_operation_changed(sd_bus *bus, const Operation &operation) {
  sd_bus_message *signal = nullptr;
  int result = sd_bus_message_new_signal(bus, &signal, kObjectPath, kInterface,
                                         "OperationChanged");
  if (result >= 0)
    result = sd_bus_message_append(signal, "s", operation.id.c_str());
  if (result >= 0)
    result = sd_bus_message_append(signal, "s", operation.mount_id.c_str());
  if (result >= 0)
    result = sd_bus_message_append(
        signal, "uuu", static_cast<uint32_t>(operation.kind),
        static_cast<uint32_t>(operation.state),
        static_cast<uint32_t>(operation.error));
  if (result >= 0)
    result = sd_bus_message_append(signal, "s", operation.mount_path.c_str());
  if (result >= 0)
    result = sd_bus_send(bus, signal, nullptr);
  sd_bus_message_unref(signal);
  return result;
}

int emit_mounts_changed(sd_bus *bus,
                        const plainroot_network_service_impl &impl) {
  return sd_bus_emit_signal(bus, kObjectPath, kInterface, "MountsChanged", "t",
                            impl.revision);
}

void transition(sd_bus *bus, Operation &operation, OperationState state,
                OperationError error = OperationError::none) {
  operation.state = state;
  operation.error = error;
  (void)emit_operation_changed(bus, operation);
}

void discard_operation(plainroot_network_service *service,
                      std::string id) {
  if (service == nullptr || service->impl == nullptr)
    return;
  auto &impl = *service->impl;
  impl.operations.erase(id);
  std::erase(impl.operation_order, id);
}

void trim_operation_history(plainroot_network_service_impl *impl) {
  if (impl == nullptr)
    return;
  while (impl->operations.size() >= kMaximumOperations) {
    bool erased = false;
    for (auto iterator = impl->operation_order.begin();
         iterator != impl->operation_order.end(); ++iterator) {
      const auto found = impl->operations.find(*iterator);
      if (found != impl->operations.end() &&
          is_terminal(found->second->state) &&
          found->second->systemd_call_slot == nullptr &&
          found->second->job_path.empty()) {
        impl->operations.erase(found);
        impl->operation_order.erase(iterator);
        erased = true;
        break;
      }
    }
    if (!erased)
      break;
  }
}

Operation *create_operation(plainroot_network_service *service,
                            OperationKind kind) {
  auto *impl = service != nullptr ? service->impl : nullptr;
  if (impl == nullptr)
    return nullptr;
  trim_operation_history(impl);
  if (impl->operations.size() >= kMaximumOperations)
    return nullptr;
  auto operation = std::make_unique<Operation>();
  if (!create_identifier(&operation->id))
    return nullptr;
  operation->service = service;
  operation->kind = kind;
  operation->phase = Phase::queued;
  const std::string id = operation->id;
  Operation *raw = operation.get();
  try {
    impl->operations.emplace(id, std::move(operation));
    impl->operation_order.push_back(id);
  } catch (...) {
    impl->operations.erase(id);
    return nullptr;
  }
  return raw;
}

int append_connect_unit_request(sd_bus_message *message,
                                const plainroot_network_service_impl &impl,
                                Operation &operation) {
  SftpEndpoint endpoint{operation.host, operation.username,
                        operation.remote_path, operation.port};
  SftpMountPlan plan;
  const auto plan_error = make_sftp_mount_plan(
      endpoint, static_cast<uint32_t>(impl.uid), impl.runtime_directory,
      operation.mount_id, &plan, impl.allow_root_for_test);
  if (plan_error != SftpMountPlanError::none)
    return -EINVAL;
  operation.mount_path = plan.target;
  operation.mount_unit = "plainroot-sftp-" + operation.mount_id + ".service";
  if (plan.arguments.empty())
    return -EINVAL;
  plan.arguments[0] = impl.sshfs_path;

  int result = sd_bus_message_append(message, "ss",
                                    operation.mount_unit.c_str(), "fail");
  if (result >= 0)
    result = append_mount_service_properties(message, impl, operation, plan);
  if (result >= 0)
    result = append_empty_auxiliary_units(message);
  return result;
}

int append_unmount_unit_request(sd_bus_message *message,
                                const plainroot_network_service_impl &impl,
                                const Operation &operation) {
  const std::string unit =
      "plainroot-sftp-unmount-" + operation.mount_id + ".service";
  int result = sd_bus_message_append(message, "ss", unit.c_str(), "fail");
  if (result >= 0)
    result = append_unmount_service_properties(message, impl, operation);
  if (result >= 0)
    result = append_empty_auxiliary_units(message);
  return result;
}

void process_job_result(plainroot_network_service *service,
                        plainroot_network_service_impl *impl,
                        Operation &operation, std::string_view unit,
                        std::string_view result);
int schedule_job_result_if_ready(plainroot_network_service *service,
                                 Operation &operation);

int method_reply_callback(sd_bus_message *reply, void *userdata,
                          sd_bus_error *return_error);

int begin_manager_call(plainroot_network_service *service,
                       Operation &operation, const char *method,
                       Phase expected_reply_phase) {
  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_method_call(
      service->systemd_bus, &message, kSystemdName, kSystemdPath,
      kSystemdInterface, method);
  if (result >= 0 && std::strcmp(method, "StartTransientUnit") == 0) {
    if (expected_reply_phase == Phase::unmount_method_reply)
      result = append_unmount_unit_request(message, *service->impl, operation);
    else if (operation.kind == OperationKind::connect)
      result = append_connect_unit_request(message, *service->impl, operation);
    else
      result = append_unmount_unit_request(message, *service->impl, operation);
  } else if (result >= 0) {
    result = sd_bus_message_append(message, "ss", operation.mount_unit.c_str(),
                                   "replace");
  }
  if (result >= 0)
    result = sd_bus_call_async(service->systemd_bus,
                               &operation.systemd_call_slot, message,
                               method_reply_callback, &operation,
                               5U * 1000000U);
  sd_bus_message_unref(message);
  if (result < 0)
    return result;
  operation.phase = expected_reply_phase;
  return 0;
}

void finish_failed_connect(plainroot_network_service *service,
                           Operation &operation, OperationError error) {
  if (fuse_mounted(*service->impl, operation.mount_path)) {
    auto share = std::make_unique<MountedShare>();
    share->id = operation.mount_id;
    share->path = operation.mount_path;
    share->host = operation.host;
    share->username = operation.username;
    share->remote_path = operation.remote_path;
    share->unit_name = operation.mount_unit;
    share->mountpoint = std::move(operation.pending_mountpoint);
    service->impl->shares.insert_or_assign(share->id, std::move(share));
    ++service->impl->revision;
    (void)emit_mounts_changed(service->bus, *service->impl);
    transition(service->bus, operation, OperationState::indeterminate,
               OperationError::outcome_unknown);
  } else {
    if (operation.pending_mountpoint.directory_fd >= 0)
      (void)remove_sftp_mountpoint(&operation.pending_mountpoint);
    transition(service->bus, operation, OperationState::failed, error);
  }
  operation.phase = Phase::terminal;
  operation.job_path.clear();
}

void finish_successful_connect(plainroot_network_service *service,
                               Operation &operation) {
  auto share = std::make_unique<MountedShare>();
  share->id = operation.mount_id;
  share->path = operation.mount_path;
  share->host = operation.host;
  share->username = operation.username;
  share->remote_path = operation.remote_path;
  share->unit_name = operation.mount_unit;
  share->mountpoint = std::move(operation.pending_mountpoint);
  service->impl->shares.insert_or_assign(share->id, std::move(share));
  ++service->impl->revision;
  (void)emit_mounts_changed(service->bus, *service->impl);
  transition(service->bus, operation, OperationState::succeeded);
  operation.phase = Phase::terminal;
  operation.job_path.clear();
}

void complete_stop(plainroot_network_service *service, Operation &operation,
                   bool cancelled) {
  auto &impl = *service->impl;
  if (operation.kind == OperationKind::connect) {
    if (operation.pending_mountpoint.directory_fd >= 0) {
      if (fuse_mounted(impl, operation.mount_path)) {
        finish_failed_connect(service, operation,
                              OperationError::outcome_unknown);
        return;
      }
      (void)remove_sftp_mountpoint(&operation.pending_mountpoint);
    }
    if (cancelled || operation.cancel_requested) {
      transition(service->bus, operation, OperationState::cancelled,
                 OperationError::cancelled);
    } else if (operation.timed_out) {
      transition(service->bus, operation, OperationState::failed,
                 OperationError::connection_failed);
    } else {
      transition(service->bus, operation, OperationState::failed,
                 OperationError::systemd_failed);
    }
    operation.phase = Phase::terminal;
    operation.job_path.clear();
    return;
  }

  if (fuse_mounted(impl, operation.mount_path)) {
    transition(service->bus, operation, OperationState::failed,
               OperationError::unmount_failed);
    operation.phase = Phase::terminal;
    operation.job_path.clear();
    return;
  }
  const auto found = impl.shares.find(operation.mount_id);
  if (found != impl.shares.end()) {
    const auto remove_result =
        remove_sftp_mountpoint(&found->second->mountpoint);
    if (remove_result != SftpMountpointError::none) {
      transition(service->bus, operation, OperationState::failed,
                 OperationError::unmount_failed);
      operation.phase = Phase::terminal;
      operation.job_path.clear();
      return;
    }
    impl.shares.erase(found);
    ++impl.revision;
    (void)emit_mounts_changed(service->bus, impl);
  }
  impl.active_by_mount.erase(operation.mount_id);
  transition(service->bus, operation, OperationState::succeeded);
  operation.phase = Phase::terminal;
  operation.job_path.clear();
}

int begin_stop_mount(plainroot_network_service *service, Operation &operation,
                     Phase reply_phase) {
  transition(service->bus, operation, OperationState::stopping);
  const int result = begin_manager_call(service, operation, "StopUnit",
                                       reply_phase);
  if (result < 0) {
    if (operation.kind == OperationKind::connect)
      finish_failed_connect(service, operation, OperationError::systemd_failed);
    else {
      transition(service->bus, operation, OperationState::indeterminate,
                 OperationError::outcome_unknown);
      operation.phase = Phase::terminal;
    }
  }
  return result;
}

int begin_unmount(plainroot_network_service *service, Operation &operation) {
  transition(service->bus, operation, OperationState::unmounting);
  const int result = begin_manager_call(service, operation, "StartTransientUnit",
                                       Phase::unmount_method_reply);
  if (result < 0) {
    transition(service->bus, operation, OperationState::failed,
               OperationError::systemd_failed);
    operation.phase = Phase::terminal;
  }
  return result;
}

void resolve_exited_connect_unit(plainroot_network_service *service,
                                 Operation &operation) {
  auto &impl = *service->impl;
  if (!refresh_mount_snapshot(&impl)) {
    transition(service->bus, operation, OperationState::indeterminate,
               OperationError::outcome_unknown);
    operation.phase = Phase::terminal;
    operation.job_path.clear();
    return;
  }
  if (fuse_mounted(impl, operation.mount_path)) {
    if (operation.cancel_requested) {
      if (begin_unmount(service, operation) < 0)
        finish_failed_connect(service, operation,
                              OperationError::outcome_unknown);
    } else {
      finish_successful_connect(service, operation);
    }
    return;
  }

  if (operation.pending_mountpoint.directory_fd >= 0)
    (void)remove_sftp_mountpoint(&operation.pending_mountpoint);
  if (operation.cancel_requested) {
    transition(service->bus, operation, OperationState::cancelled,
               OperationError::cancelled);
  } else {
    transition(service->bus, operation, OperationState::failed,
               OperationError::mount_failed);
  }
  operation.phase = Phase::terminal;
  operation.job_path.clear();
}

void process_job_result(plainroot_network_service *service,
                        plainroot_network_service_impl *impl,
                        Operation &operation, std::string_view unit,
                        std::string_view result) {
  operation.job_path.clear();
  const bool done = result == "done";
  std::string expected_unit;
  if (operation.phase == Phase::connect_job ||
      operation.phase == Phase::stop_job ||
      operation.phase == Phase::cancel_stop_job ||
      operation.phase == Phase::timeout_stop_job)
    expected_unit = operation.mount_unit;
  else if (operation.phase == Phase::unmount_job)
    expected_unit = "plainroot-sftp-unmount-" + operation.mount_id +
                    ".service";
  if (!expected_unit.empty() && unit != expected_unit) {
    transition(service->bus, operation, OperationState::indeterminate,
               OperationError::outcome_unknown);
    operation.phase = Phase::terminal;
    return;
  }
  if (operation.phase == Phase::connect_job) {
    if (!done) {
      finish_failed_connect(service, operation,
                            operation.cancel_requested
                                ? OperationError::cancelled
                                : OperationError::mount_failed);
      return;
    }
    if (operation.cancel_requested) {
      (void)begin_stop_mount(service, operation,
                             Phase::cancel_stop_method_reply);
      return;
    }
    operation.phase = Phase::waiting_for_mount;
    operation.deadline_usec = monotonic_usec() + kMountReadyTimeoutUsec;
    return;
  }

  if (operation.phase == Phase::unmount_job) {
    if (done || !fuse_mounted(*impl, operation.mount_path)) {
      (void)begin_stop_mount(service, operation, Phase::stop_method_reply);
    } else if (operation.kind == OperationKind::connect) {
      finish_failed_connect(service, operation,
                            OperationError::outcome_unknown);
    } else {
      transition(service->bus, operation, OperationState::failed,
                 OperationError::unmount_failed);
      operation.phase = Phase::terminal;
    }
    return;
  }

  if (operation.phase == Phase::stop_job ||
      operation.phase == Phase::cancel_stop_job ||
      operation.phase == Phase::timeout_stop_job) {
    const bool cancelled = operation.cancel_requested ||
                           operation.phase == Phase::cancel_stop_job;
    if (operation.kind == OperationKind::disconnect) {
      if (done || !fuse_mounted(*impl, operation.mount_path))
        complete_stop(service, operation, false);
      else {
        transition(service->bus, operation, OperationState::failed,
                   OperationError::unmount_failed);
        operation.phase = Phase::terminal;
      }
    } else if (done || !fuse_mounted(*impl, operation.mount_path)) {
      complete_stop(service, operation, cancelled);
    } else {
      finish_failed_connect(service, operation,
                            OperationError::outcome_unknown);
    }
    return;
  }
  (void)impl;
  (void)unit;
}

int method_reply_callback(sd_bus_message *reply, void *userdata,
                          sd_bus_error *return_error) {
  auto &operation = *static_cast<Operation *>(userdata);
  auto *service = operation.service;
  sd_bus_slot_unref(operation.systemd_call_slot);
  operation.systemd_call_slot = nullptr;
  if (service == nullptr || service->impl == nullptr)
    return 1;

  const Phase reply_phase = operation.phase;
  const sd_bus_error *error =
      return_error != nullptr && sd_bus_error_is_set(return_error)
          ? return_error
          : (reply != nullptr ? sd_bus_message_get_error(reply) : nullptr);
  if (reply == nullptr || error != nullptr) {
    const std::string error_name =
        error != nullptr && error->name != nullptr ? error->name : "";
    if (reply_phase == Phase::stop_method_reply ||
        reply_phase == Phase::cancel_stop_method_reply ||
        reply_phase == Phase::timeout_stop_method_reply) {
      /* StopUnit may race a child that exited on its own. */
      if (error_name.ends_with("NoSuchUnit") ||
          error_name.ends_with("UnitNotFound")) {
        complete_stop(service, operation,
                      operation.cancel_requested ||
                          reply_phase == Phase::cancel_stop_method_reply);
      } else {
        transition(service->bus, operation, OperationState::indeterminate,
                   OperationError::outcome_unknown);
        operation.phase = Phase::terminal;
      }
    } else if (reply_phase == Phase::unmount_method_reply) {
      if (!fuse_mounted(*service->impl, operation.mount_path))
        (void)begin_stop_mount(service, operation, Phase::stop_method_reply);
      else if (operation.kind == OperationKind::connect)
        finish_failed_connect(service, operation,
                              OperationError::outcome_unknown);
      else {
        transition(service->bus, operation, OperationState::failed,
                   OperationError::unmount_failed);
        operation.phase = Phase::terminal;
      }
    } else {
      if (operation.cancel_requested &&
          !fuse_mounted(*service->impl, operation.mount_path)) {
        if (operation.pending_mountpoint.directory_fd >= 0)
          (void)remove_sftp_mountpoint(&operation.pending_mountpoint);
        transition(service->bus, operation, OperationState::cancelled,
                   OperationError::cancelled);
        operation.phase = Phase::terminal;
      } else {
        finish_failed_connect(service, operation,
                              OperationError::systemd_failed);
      }
    }
    return 1;
  }

  const char *job_path = nullptr;
  int result = sd_bus_message_read(reply, "o", &job_path);
  if (result <= 0 || job_path == nullptr) {
    transition(service->bus, operation, OperationState::indeterminate,
               OperationError::outcome_unknown);
    operation.phase = Phase::terminal;
    return 1;
  }
  operation.job_path = job_path;
  if (reply_phase == Phase::connect_method_reply)
    operation.phase = Phase::connect_job;
  else if (reply_phase == Phase::unmount_method_reply)
    operation.phase = Phase::unmount_job;
  else if (reply_phase == Phase::cancel_stop_method_reply)
    operation.phase = Phase::cancel_stop_job;
  else if (reply_phase == Phase::timeout_stop_method_reply)
    operation.phase = Phase::timeout_stop_job;
  else
    operation.phase = Phase::stop_job;
  if (schedule_job_result_if_ready(service, operation) < 0) {
    transition(service->bus, operation, OperationState::indeterminate,
               OperationError::outcome_unknown);
    operation.phase = Phase::terminal;
  }
  return 1;
}

int on_job_removed(sd_bus_message *message, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<plainroot_network_service *>(userdata);
  auto &impl = *service.impl;
  (void)refresh_mount_snapshot(&impl);
  uint32_t job_id = 0;
  const char *job_path = nullptr;
  const char *unit = nullptr;
  const char *result = nullptr;
  const int read_result =
      sd_bus_message_read(message, "uoss", &job_id, &job_path, &unit, &result);
  (void)job_id;
  if (read_result <= 0 || job_path == nullptr || unit == nullptr ||
      result == nullptr)
    return read_result < 0 ? read_result : 0;

  const auto mapping = impl.jobs_to_operations.find(job_path);
  if (mapping == impl.jobs_to_operations.end()) {
    if (std::string_view(unit).starts_with("plainroot-sftp-") &&
        impl.early_job_results.size() < kMaximumOperations * 2U) {
      try {
        impl.early_job_results.insert_or_assign(
            job_path, PendingJobResult{unit, result});
      } catch (...) {
        return -ENOMEM;
      }
    }
    return 1;
  }
  const auto operation_iter = impl.operations.find(mapping->second);
  impl.jobs_to_operations.erase(mapping);
  if (operation_iter == impl.operations.end())
    return 1;
  process_job_result(&service, &impl, *operation_iter->second, unit, result);
  return 1;
}

int schedule_job_result_if_ready(plainroot_network_service *service,
                                 Operation &operation) {
  auto &impl = *service->impl;
  const auto found = impl.early_job_results.find(operation.job_path);
  if (found == impl.early_job_results.end()) {
    try {
      impl.jobs_to_operations.insert_or_assign(operation.job_path,
                                                operation.id);
    } catch (...) {
      return -ENOMEM;
    }
    return 0;
  }
  const PendingJobResult result = found->second;
  impl.early_job_results.erase(found);
  process_job_result(service, &impl, operation, result.unit, result.result);
  return 0;
}

int unit_state_reply_callback(sd_bus_message *reply, void *userdata,
                              sd_bus_error *return_error) {
  auto &operation = *static_cast<Operation *>(userdata);
  operation.unit_state_call_slot =
      sd_bus_slot_unref(operation.unit_state_call_slot);
  if (operation.service == nullptr || operation.service->impl == nullptr ||
      operation.phase != Phase::waiting_for_mount)
    return 1;

  const sd_bus_error *error =
      return_error != nullptr && sd_bus_error_is_set(return_error)
          ? return_error
          : (reply != nullptr ? sd_bus_message_get_error(reply) : nullptr);
  if (reply == nullptr || error != nullptr) {
    const std::string_view name =
        error != nullptr && error->name != nullptr ? error->name : "";
    if (name.ends_with("NoSuchUnit") || name.ends_with("UnitNotFound") ||
        name.ends_with("UnknownObject")) {
      resolve_exited_connect_unit(operation.service, operation);
    } else {
      operation.next_unit_state_poll_usec =
          monotonic_usec() + kLoopIntervalUsec;
    }
    return 1;
  }

  int result = sd_bus_message_enter_container(reply, SD_BUS_TYPE_VARIANT, "s");
  const char *active_state = nullptr;
  if (result > 0)
    result = sd_bus_message_read(reply, "s", &active_state);
  (void)sd_bus_message_exit_container(reply);
  if (result <= 0 || active_state == nullptr) {
    operation.next_unit_state_poll_usec =
        monotonic_usec() + kLoopIntervalUsec;
    return 1;
  }
  if (std::strcmp(active_state, "failed") == 0 ||
      std::strcmp(active_state, "inactive") == 0) {
    resolve_exited_connect_unit(operation.service, operation);
  } else {
    operation.next_unit_state_poll_usec =
        monotonic_usec() + kLoopIntervalUsec;
  }
  return 1;
}

int begin_unit_state_query(Operation &operation) {
  auto *service = operation.service;
  if (service == nullptr || service->systemd_bus == nullptr ||
      operation.mount_unit_path.empty())
    return -EINVAL;

  sd_bus_message *message = nullptr;
  int result = sd_bus_message_new_method_call(
      service->systemd_bus, &message, kSystemdName,
      operation.mount_unit_path.c_str(), "org.freedesktop.DBus.Properties",
      "Get");
  if (result >= 0)
    result = sd_bus_message_append(message, "ss",
                                   "org.freedesktop.systemd1.Unit",
                                   "ActiveState");
  if (result >= 0)
    result = sd_bus_call_async(service->systemd_bus,
                               &operation.unit_state_call_slot, message,
                               unit_state_reply_callback, &operation,
                               2U * 1000000U);
  sd_bus_message_unref(message);
  operation.next_unit_state_poll_usec =
      monotonic_usec() + kLoopIntervalUsec;
  return result;
}

int return_network_error(sd_bus_message *call, const char *suffix,
                         const char *message) {
  const std::string name = std::string(kInterface) + ".Error." + suffix;
  return reply_error(call, name.c_str(), message);
}

Operation *find_operation(plainroot_network_service *service,
                          const char *id) {
  if (service == nullptr || service->impl == nullptr || id == nullptr)
    return nullptr;
  const auto found = service->impl->operations.find(id);
  return found == service->impl->operations.end() ? nullptr
                                                   : found->second.get();
}

int method_connect_sftp(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto *service = static_cast<plainroot_network_service *>(userdata);
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  int result = sender_is_session_user(call, service->impl->uid);
  if (result < 0)
    return return_network_error(call, "AccessDenied",
                                "The caller is not the session user.");

  const char *host = nullptr;
  const char *username = nullptr;
  uint16_t port = 0;
  const char *remote_path = nullptr;
  result = sd_bus_message_read(call, "ssqs", &host, &username, &port,
                               &remote_path);
  if (result <= 0 || host == nullptr || username == nullptr ||
      remote_path == nullptr)
    return return_network_error(call, "InvalidRequest",
                                "The SFTP endpoint is malformed.");
  if (service->impl->sshfs_path.empty() ||
      service->impl->fusermount_path.empty())
    return return_network_error(call, "DependencyUnavailable",
                                "sshfs and fusermount3 are required.");
#ifndef PLAINROOT_NETWORK_TESTING
  if (probe_fuse_mount_capability(service->impl->fusermount_path.c_str()) !=
      FuseMountCapabilityFailure::none)
    return return_network_error(
        call, "FuseUnavailable",
        "This session does not have permission to create FUSE mounts.");
#endif

  Operation *operation = create_operation(service, OperationKind::connect);
  if (operation == nullptr)
    return return_network_error(call, "Busy",
                                "The operation limit has been reached.");
  try {
    operation->host = host;
    operation->username = username;
    operation->remote_path = remote_path;
    operation->port = port;
    if (!create_identifier(&operation->mount_id)) {
      discard_operation(service, operation->id);
      return return_network_error(call, "Unavailable",
                                  "Could not allocate an operation ID.");
    }
    SftpEndpoint endpoint{operation->host, operation->username,
                          operation->remote_path, operation->port};
    SftpMountPlan plan;
    const auto plan_error = make_sftp_mount_plan(
        endpoint, static_cast<uint32_t>(service->impl->uid),
        service->impl->runtime_directory, operation->mount_id, &plan,
        service->impl->allow_root_for_test);
    if (plan_error != SftpMountPlanError::none) {
      discard_operation(service, operation->id);
      return return_network_error(call, "InvalidRequest",
                                  "The SFTP endpoint is not allowed.");
    }
    operation->mount_path = plan.target;
    operation->mount_unit = "plainroot-sftp-" + operation->mount_id +
                            ".service";
    char *raw_unit_path = nullptr;
    if (sd_bus_path_encode("/org/freedesktop/systemd1/unit",
                           operation->mount_unit.c_str(),
                           &raw_unit_path) < 0 ||
        raw_unit_path == nullptr)
      throw std::bad_alloc();
    const std::unique_ptr<char, decltype(&std::free)> unit_path_owner(
        raw_unit_path, &std::free);
    operation->mount_unit_path = raw_unit_path;
    const auto mountpoint_error = create_sftp_mountpoint(
        static_cast<uint32_t>(service->impl->uid),
        service->impl->runtime_directory, operation->mount_id,
        &operation->pending_mountpoint, nullptr,
        service->impl->allow_root_for_test);
    if (mountpoint_error != SftpMountpointError::none) {
      discard_operation(service, operation->id);
      return return_network_error(call, "MountpointUnavailable",
                                  "Could not create a private mount point.");
    }
  } catch (...) {
    if (operation->pending_mountpoint.directory_fd >= 0)
      (void)remove_sftp_mountpoint(&operation->pending_mountpoint);
    discard_operation(service, operation->id);
    return return_network_error(call, "Unavailable",
                                "Could not allocate the SFTP operation.");
  }

  transition(service->bus, *operation, OperationState::connecting);
  result = begin_manager_call(service, *operation, "StartTransientUnit",
                              Phase::connect_method_reply);
  if (result < 0)
    finish_failed_connect(service, *operation,
                          OperationError::systemd_failed);
  return reply_operation_id(call, operation->id);
}

int method_disconnect_sftp(sd_bus_message *call, void *userdata,
                           sd_bus_error *) {
  auto *service = static_cast<plainroot_network_service *>(userdata);
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  if (sender_is_session_user(call, service->impl->uid) < 0)
    return return_network_error(call, "AccessDenied",
                                "The caller is not the session user.");
  const char *mount_id = nullptr;
  if (sd_bus_message_read(call, "s", &mount_id) <= 0 || mount_id == nullptr ||
      !valid_identifier(mount_id))
    return return_network_error(call, "InvalidRequest",
                                "The mount ID is malformed.");

  auto &impl = *service->impl;
  const auto active = impl.active_by_mount.find(mount_id);
  if (active != impl.active_by_mount.end()) {
    Operation *existing = find_operation(service, active->second.c_str());
    if (existing != nullptr && !is_terminal(existing->state))
      return reply_operation_id(call, existing->id);
    impl.active_by_mount.erase(active);
  }

  const auto share_iter = impl.shares.find(mount_id);
  if (share_iter == impl.shares.end())
    return return_network_error(call, "NotFound",
                                "The network mount is not active.");
  if (impl.fusermount_path.empty())
    return return_network_error(call, "DependencyUnavailable",
                                "fusermount3 is required to disconnect.");
  Operation *operation = create_operation(service, OperationKind::disconnect);
  if (operation == nullptr)
    return return_network_error(call, "Busy",
                                "The operation limit has been reached.");
  try {
    const auto &share = *share_iter->second;
    operation->mount_id = share.id;
    operation->mount_path = share.path;
    operation->host = share.host;
    operation->username = share.username;
    operation->remote_path = share.remote_path;
    operation->mount_unit = share.unit_name;
    impl.active_by_mount.insert_or_assign(operation->mount_id, operation->id);
  } catch (...) {
    service->impl->active_by_mount.erase(operation->mount_id);
    discard_operation(service, operation->id);
    return return_network_error(call, "Unavailable",
                                "Could not allocate the disconnect request.");
  }

  (void)begin_unmount(service, *operation);
  return reply_operation_id(call, operation->id);
}

int method_get_operation(sd_bus_message *call, void *userdata,
                         sd_bus_error *) {
  auto *service = static_cast<plainroot_network_service *>(userdata);
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  if (sender_is_session_user(call, service->impl->uid) < 0)
    return return_network_error(call, "AccessDenied",
                                "The caller is not the session user.");
  const char *id = nullptr;
  if (sd_bus_message_read(call, "s", &id) <= 0 || id == nullptr ||
      !valid_identifier(id))
    return return_network_error(call, "InvalidRequest",
                                "The operation ID is malformed.");
  Operation *operation = find_operation(service, id);
  if (operation == nullptr)
    return return_network_error(call, "NotFound",
                                "The operation is no longer available.");
  return sd_bus_reply_method_return(
      call, "uuuss", static_cast<uint32_t>(operation->kind),
      static_cast<uint32_t>(operation->state),
      static_cast<uint32_t>(operation->error), operation->mount_id.c_str(),
      operation->mount_path.c_str());
}

int method_cancel_operation(sd_bus_message *call, void *userdata,
                            sd_bus_error *) {
  auto *service = static_cast<plainroot_network_service *>(userdata);
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  if (sender_is_session_user(call, service->impl->uid) < 0)
    return return_network_error(call, "AccessDenied",
                                "The caller is not the session user.");
  const char *id = nullptr;
  if (sd_bus_message_read(call, "s", &id) <= 0 || id == nullptr ||
      !valid_identifier(id))
    return return_network_error(call, "InvalidRequest",
                                "The operation ID is malformed.");
  Operation *operation = find_operation(service, id);
  if (operation == nullptr)
    return return_network_error(call, "NotFound",
                                "The operation is no longer available.");
  if (operation->kind != OperationKind::connect)
    return return_network_error(call, "NotCancellable",
                                "An unmount already in progress cannot be cancelled.");
  if (is_terminal(operation->state))
    return sd_bus_reply_method_return(call, "");

  operation->cancel_requested = true;
  if (operation->phase == Phase::waiting_for_mount) {
    if (fuse_mounted(*service->impl, operation->mount_path)) {
      if (begin_unmount(service, *operation) < 0)
        finish_failed_connect(service, *operation,
                              OperationError::outcome_unknown);
    } else {
      (void)begin_stop_mount(service, *operation,
                             Phase::cancel_stop_method_reply);
    }
  }
  return sd_bus_reply_method_return(call, "");
}

int method_get_mounts(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto *service = static_cast<plainroot_network_service *>(userdata);
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  if (sender_is_session_user(call, service->impl->uid) < 0)
    return return_network_error(call, "AccessDenied",
                                "The caller is not the session user.");

  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_return(call, &reply);
  if (result >= 0)
    result = sd_bus_message_append(reply, "t", service->impl->revision);
  if (result >= 0)
    result = sd_bus_message_open_container(reply, SD_BUS_TYPE_ARRAY,
                                           "(sssss)");
  if (result >= 0) {
    for (const auto &[id, share] : service->impl->shares) {
      result = sd_bus_message_open_container(reply, SD_BUS_TYPE_STRUCT,
                                             "sssss");
      if (result >= 0)
        result = sd_bus_message_append(reply, "sssss", id.c_str(),
                                       share->path.c_str(),
                                       share->host.c_str(),
                                       share->username.c_str(),
                                       share->remote_path.c_str());
      if (result >= 0)
        result = sd_bus_message_close_container(reply);
      if (result < 0)
        break;
    }
  }
  if (result >= 0)
    result = sd_bus_message_close_container(reply);
  if (result >= 0)
    result = sd_bus_send(sd_bus_message_get_bus(call), reply, nullptr);
  sd_bus_message_unref(reply);
  return result < 0 ? result : 1;
}

const sd_bus_vtable kNetworkVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("ConnectSftp", "ssqs", "s", method_connect_sftp,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("DisconnectSftp", "s", "s", method_disconnect_sftp,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetOperation", "s", "uuuss", method_get_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelOperation", "s", "", method_cancel_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetMounts", "", "ta(sssss)", method_get_mounts,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("OperationChanged", "ssuuus", 0),
    SD_BUS_SIGNAL("MountsChanged", "t", 0),
    SD_BUS_VTABLE_END,
};

int process_bus(sd_bus *bus) {
  for (;;) {
    const int result = sd_bus_process(bus, nullptr);
    if (result <= 0)
      return result;
  }
}

void update_pending_operations(plainroot_network_service *service) {
  if (service == nullptr || service->impl == nullptr)
    return;
  const uint64_t now = monotonic_usec();
  for (auto &[id, operation_ptr] : service->impl->operations) {
    (void)id;
    Operation &operation = *operation_ptr;
    if (operation.phase != Phase::waiting_for_mount)
      continue;
    if (fuse_mounted(*service->impl, operation.mount_path)) {
      if (operation.cancel_requested) {
        if (begin_unmount(service, operation) < 0)
          finish_failed_connect(service, operation,
                                OperationError::outcome_unknown);
      } else {
        finish_successful_connect(service, operation);
      }
    } else if (operation.cancel_requested) {
      (void)begin_stop_mount(service, operation,
                             Phase::cancel_stop_method_reply);
    } else if (operation.deadline_usec != 0U &&
               now >= operation.deadline_usec) {
      operation.timed_out = true;
      (void)begin_stop_mount(service, operation,
                             Phase::timeout_stop_method_reply);
    } else if (operation.unit_state_call_slot == nullptr &&
               now >= operation.next_unit_state_poll_usec) {
      (void)begin_unit_state_query(operation);
    }
  }
}

uint64_t bus_wait_usec(sd_bus *bus, uint64_t maximum_wait) {
  uint64_t deadline = UINT64_MAX;
  if (sd_bus_get_timeout(bus, &deadline) < 0 || deadline == UINT64_MAX)
    return maximum_wait;
  const uint64_t now = monotonic_usec();
  if (deadline <= now)
    return 0;
  return std::min(maximum_wait, deadline - now);
}

int reconcile_existing_mounts(plainroot_network_service *service) {
  if (service == nullptr || service->impl == nullptr)
    return -EINVAL;
  auto &impl = *service->impl;
  std::vector<SftpMountpoint> mountpoints;
  const auto list_result = list_sftp_mountpoints(
      static_cast<uint32_t>(impl.uid), impl.runtime_directory, &mountpoints,
      nullptr, impl.allow_root_for_test, &impl.mounted_paths);
  if (list_result != SftpMountpointError::none)
    return -EACCES;

  bool changed = false;
  for (auto &mountpoint : mountpoints) {
    if (fuse_mounted(impl, mountpoint.path)) {
      try {
        auto share = std::make_unique<MountedShare>();
        share->id = mountpoint.id;
        share->path = mountpoint.path;
        share->unit_name = "plainroot-sftp-" + mountpoint.id + ".service";
        share->mountpoint = std::move(mountpoint);
        impl.shares.insert_or_assign(share->id, std::move(share));
        changed = true;
      } catch (...) {
        return -ENOMEM;
      }
    } else {
      (void)remove_sftp_mountpoint(&mountpoint);
    }
  }
  if (changed) {
    ++impl.revision;
    (void)emit_mounts_changed(service->bus, impl);
  }
  return 0;
}

int start_network_service(plainroot_network_service *service,
                          const char *runtime_directory,
                          const char *sshfs_path,
                          const char *fusermount_path,
                          const char *mountinfo_path) {
  if (service == nullptr || runtime_directory == nullptr ||
      sshfs_path == nullptr || fusermount_path == nullptr ||
      mountinfo_path == nullptr)
    return -EINVAL;
  if (service->impl != nullptr || service->bus != nullptr ||
      service->systemd_bus != nullptr)
    return -EALREADY;
  const uid_t uid = geteuid();
  bool allow_root_for_test = false;
#ifdef PLAINROOT_NETWORK_TESTING
  const char *test_root_override =
      std::getenv("PLAINROOT_NETWORK_TEST_ALLOW_ROOT");
  allow_root_for_test = uid == 0U && test_root_override != nullptr &&
                        std::strcmp(test_root_override, "1") == 0;
#endif
  if (uid == 0U && !allow_root_for_test)
    return -EPERM;
  if (runtime_directory[0] != '/' || mountinfo_path[0] != '/' ||
      (sshfs_path[0] != '\0' && sshfs_path[0] != '/') ||
      (fusermount_path[0] != '\0' && fusermount_path[0] != '/'))
    return -EINVAL;

  auto *impl = new (std::nothrow) plainroot_network_service_impl{};
  if (impl == nullptr)
    return -ENOMEM;
  try {
    impl->uid = uid;
    impl->runtime_directory = runtime_directory;
    impl->sshfs_path = sshfs_path;
    impl->fusermount_path = fusermount_path;
    const char *ssh_auth_socket = std::getenv("SSH_AUTH_SOCK");
    if (ssh_auth_socket != nullptr && ssh_auth_socket[0] == '/') {
      const size_t length =
          strnlen(ssh_auth_socket, kMaximumAgentSocketPath);
      if (length > 0U && length < kMaximumAgentSocketPath)
        impl->ssh_auth_socket.assign(ssh_auth_socket, length);
    }
    impl->allow_root_for_test = allow_root_for_test;
    impl->mountinfo_path = mountinfo_path;
  } catch (...) {
    delete impl;
    return -ENOMEM;
  }
  service->impl = impl;

  int result = sd_bus_open_user(&service->bus);
  if (result >= 0)
    result = sd_bus_open_user(&service->systemd_bus);
  if (result >= 0)
    result = sd_bus_add_object_vtable(service->bus, &service->object_slot,
                                      kObjectPath, kInterface, kNetworkVtable,
                                      service);
  if (result >= 0)
    result = sd_bus_match_signal(service->systemd_bus,
                                 &service->job_removed_slot, kSystemdName,
                                 kSystemdPath, kSystemdInterface, "JobRemoved",
                                 on_job_removed, service);
  if (result >= 0)
    result = sd_bus_request_name(service->bus, kBusName, 0);
  if (result >= 0 && !refresh_mount_snapshot(service->impl))
    result = -EIO;
  if (result >= 0)
    result = reconcile_existing_mounts(service);
  if (result < 0)
    plainroot_network_service_stop(service);
  return result;
}

void reconcile_live_mounts(plainroot_network_service *service) {
  if (service == nullptr || service->impl == nullptr)
    return;
  auto &impl = *service->impl;
  bool changed = false;
  for (auto iterator = impl.shares.begin(); iterator != impl.shares.end();) {
    auto &share = *iterator->second;
    if (fuse_mounted(impl, share.path)) {
      share.missing_mount_checks = 0;
      ++iterator;
      continue;
    }
    if (++share.missing_mount_checks < 3U) {
      ++iterator;
      continue;
    }
    if (remove_sftp_mountpoint(&share.mountpoint) !=
        SftpMountpointError::none) {
      ++iterator;
      continue;
    }
    impl.active_by_mount.erase(iterator->first);
    iterator = impl.shares.erase(iterator);
    changed = true;
  }
  if (changed) {
    ++impl.revision;
    (void)emit_mounts_changed(service->bus, impl);
  }
}

} // namespace

int plainroot_network_service_start(plainroot_network_service *service) {
  if (service == nullptr)
    return -EINVAL;
  if (geteuid() == 0U)
    return -EPERM;
  const char *runtime_directory = std::getenv("XDG_RUNTIME_DIR");
  if (runtime_directory == nullptr || runtime_directory[0] != '/')
    return -EINVAL;
  constexpr std::array<const char *, 6> kTrustedDirectories{
      "/usr/bin", "/usr/sbin", "/bin", "/sbin", "/usr/local/bin",
      "/usr/local/sbin"};
  const std::string sshfs_path =
      normalized_program("sshfs", kTrustedDirectories);
  const std::string fusermount_path =
      normalized_program("fusermount3", kTrustedDirectories);
  return start_network_service(service, runtime_directory, sshfs_path.c_str(),
                               fusermount_path.c_str(),
                               "/proc/self/mountinfo");
}

#ifdef PLAINROOT_NETWORK_TESTING
int plainroot_network_service_start_for_test(
    plainroot_network_service *service, const char *runtime_directory,
    const char *sshfs_path, const char *fusermount_path,
    const char *mountinfo_path) {
  return start_network_service(service, runtime_directory, sshfs_path,
                               fusermount_path, mountinfo_path);
}
#endif

int plainroot_network_service_run(plainroot_network_service *service) {
  if (service == nullptr || service->impl == nullptr || service->bus == nullptr ||
      service->systemd_bus == nullptr)
    return -EINVAL;

  g_stopping = 0;
  struct sigaction action {};
  action.sa_handler = handle_signal;
  sigemptyset(&action.sa_mask);
  if (sigaction(SIGINT, &action, nullptr) < 0 ||
      sigaction(SIGTERM, &action, nullptr) < 0)
    return -errno;

  while (g_stopping == 0) {
    (void)refresh_mount_snapshot(service->impl);
    int result = process_bus(service->bus);
    if (result < 0)
      return result;
    result = process_bus(service->systemd_bus);
    if (result < 0)
      return result;
    (void)refresh_mount_snapshot(service->impl);
    update_pending_operations(service);
    reconcile_live_mounts(service);

    const int user_fd = sd_bus_get_fd(service->bus);
    const int systemd_fd = sd_bus_get_fd(service->systemd_bus);
    const int user_events = sd_bus_get_events(service->bus);
    const int systemd_events = sd_bus_get_events(service->systemd_bus);
    if (user_fd < 0 || systemd_fd < 0 || user_events < 0 ||
        systemd_events < 0)
      return user_fd < 0 ? user_fd
                         : systemd_fd < 0 ? systemd_fd
                                          : user_events < 0 ? user_events
                                                            : systemd_events;

    pollfd descriptors[2] = {
        {user_fd, static_cast<short>(user_events), 0},
        {systemd_fd, static_cast<short>(systemd_events), 0},
    };
    uint64_t wait_usec = std::min(bus_wait_usec(service->bus,
                                                kLoopIntervalUsec),
                                  bus_wait_usec(service->systemd_bus,
                                                kLoopIntervalUsec));
    const uint64_t now = monotonic_usec();
    for (const auto &[id, operation] : service->impl->operations) {
      (void)id;
      if (operation->phase != Phase::waiting_for_mount ||
          operation->deadline_usec == 0U)
        continue;
      const uint64_t until_deadline = operation->deadline_usec <= now
                                          ? 0U
                                          : operation->deadline_usec - now;
      wait_usec = std::min(wait_usec, until_deadline);
    }
    const int timeout_msec = static_cast<int>((wait_usec + 999U) / 1000U);
    const int polled = poll(descriptors, 2, timeout_msec);
    if (polled < 0 && errno != EINTR)
      return -errno;
  }
  return 0;
}

void plainroot_network_service_stop(plainroot_network_service *service) {
  if (service == nullptr)
    return;
  if (service->impl != nullptr) {
    for (auto &[id, operation] : service->impl->operations) {
      (void)id;
      operation->unit_state_call_slot =
          sd_bus_slot_unref(operation->unit_state_call_slot);
    }
  }
  service->job_removed_slot = sd_bus_slot_unref(service->job_removed_slot);
  service->object_slot = sd_bus_slot_unref(service->object_slot);
  service->systemd_bus = sd_bus_flush_close_unref(service->systemd_bus);
  service->bus = sd_bus_flush_close_unref(service->bus);
  delete service->impl;
  service->impl = nullptr;
}
