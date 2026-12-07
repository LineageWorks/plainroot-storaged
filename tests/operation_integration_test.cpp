#include "operation_state.hpp"

#include <systemd/sd-bus.h>
#include <systemd/sd-bus-vtable.h>

#include <sys/mount.h>
#include <sys/stat.h>
#include <sys/wait.h>
#include <signal.h>
#include <unistd.h>

#include <cerrno>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <thread>

namespace {

constexpr char kStoragedName[] = "org.plainroot.Storaged";
constexpr char kStoragedPath[] = "/org/plainroot/Storaged";
constexpr char kStoragedInterface[] = "org.plainroot.Storaged1";
constexpr char kPolkitName[] = "org.freedesktop.PolicyKit1";
constexpr char kPolkitPath[] = "/org/freedesktop/PolicyKit1/Authority";
constexpr char kPolkitInterface[] = "org.freedesktop.PolicyKit1.Authority";
constexpr char kSystemdName[] = "org.freedesktop.systemd1";
constexpr char kSystemdPath[] = "/org/freedesktop/systemd1";
constexpr char kSystemdInterface[] = "org.freedesktop.systemd1.Manager";
constexpr char kJobPath[] = "/org/freedesktop/systemd1/job/1";
constexpr char kVolumeId[] = "volume-1";
constexpr char kOtherVolumeId[] = "unknown-volume";
constexpr char kMountId[] = "mount-1";
constexpr char kTargetSuffix[] = "/v766f6c756d652d31";

struct FakeServices {
  sd_bus *bus = nullptr;
  sd_bus_slot *polkit_slot = nullptr;
  sd_bus_slot *systemd_slot = nullptr;
  sd_bus_message *held_authorization = nullptr;
  sd_bus_message *held_systemd_job = nullptr;
  std::string scenario;
  std::string held_unit;
  std::string active_mount_unit;
  std::string held_job_result;
  std::string mount_options;
  std::string mount_target;
  unsigned authorization_calls = 0;
  unsigned authorization_cancellations = 0;
  unsigned start_calls = 0;
  unsigned stop_calls = 0;
  bool hold_authorization = false;
  bool hold_systemd_job = false;
};

std::string expected_mount_unit() {
  const std::string target =
      "/run/media/plainroot/u" +
      std::to_string(static_cast<uint32_t>(getuid())) + kTargetSuffix;
  std::string unit;
  for (const char value : target) {
    if (value == '/') {
      if (!unit.empty()) unit.push_back('-');
    } else {
      unit.push_back(value);
    }
  }
  unit += ".mount";
  return unit;
}

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                              \
      return false;                                                            \
    }                                                                          \
  } while (0)

int reply_authorized(sd_bus_message *call) {
  return sd_bus_reply_method_return(call, "(bba{ss})", 1, 0, 0);
}

int check_authorization(sd_bus_message *call, void *userdata,
                        sd_bus_error *) {
  auto &services = *static_cast<FakeServices *>(userdata);
  ++services.authorization_calls;
  if (services.scenario == "deny-authorization")
    return sd_bus_reply_method_return(call, "(bba{ss})", 0, 0, 0);
  if (services.hold_authorization) {
    services.held_authorization = sd_bus_message_ref(call);
    return 1;
  }
  return reply_authorized(call);
}

int cancel_authorization(sd_bus_message *call, void *userdata,
                         sd_bus_error *) {
  auto &services = *static_cast<FakeServices *>(userdata);
  const char *cancellation_id = nullptr;
  if (sd_bus_message_read(call, "s", &cancellation_id) < 0 ||
      cancellation_id == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.DBus.Error.InvalidArgs",
        "missing cancellation id");
  ++services.authorization_cancellations;
  if (services.held_authorization != nullptr) {
    (void)reply_authorized(services.held_authorization);
    sd_bus_message_unref(services.held_authorization);
    services.held_authorization = nullptr;
  }
  return sd_bus_reply_method_return(call, "");
}

bool read_mount_properties(sd_bus_message *message, FakeServices &services) {
  int result = sd_bus_message_enter_container(message, SD_BUS_TYPE_ARRAY,
                                               "(sv)");
  if (result <= 0)
    return false;
  for (;;) {
    result = sd_bus_message_enter_container(message, SD_BUS_TYPE_STRUCT,
                                             "sv");
    if (result < 0)
      return false;
    if (result == 0)
      break;
    const char *property = nullptr;
    if (sd_bus_message_read(message, "s", &property) < 0 || property == nullptr)
      return false;
    char type = 0;
    const char *contents = nullptr;
    if (sd_bus_message_peek_type(message, &type, &contents) <= 0 ||
        type != SD_BUS_TYPE_VARIANT || contents == nullptr ||
        sd_bus_message_enter_container(message, SD_BUS_TYPE_VARIANT,
                                       contents) < 0)
      return false;
    if (std::strcmp(property, "Options") == 0 &&
        std::strcmp(contents, "s") == 0) {
      const char *value = nullptr;
      if (sd_bus_message_read(message, "s", &value) < 0 || value == nullptr)
        return false;
      services.mount_options = value;
    } else if (std::strcmp(property, "Where") == 0 &&
               std::strcmp(contents, "s") == 0) {
      const char *value = nullptr;
      if (sd_bus_message_read(message, "s", &value) < 0 || value == nullptr)
        return false;
      services.mount_target = value;
    } else if (sd_bus_message_skip(message, contents) < 0) {
      return false;
    }
    if (sd_bus_message_exit_container(message) < 0 ||
        sd_bus_message_exit_container(message) < 0)
      return false;
  }
  return sd_bus_message_exit_container(message) >= 0;
}

int complete_systemd_job(FakeServices &services, sd_bus_message *call,
                         const std::string &unit,
                         const std::string &job_result) {
  int result = sd_bus_emit_signal(services.bus, kSystemdPath,
                                  kSystemdInterface, "JobRemoved", "uoss",
                                  1U, kJobPath, unit.c_str(),
                                  job_result.c_str());
  if (result >= 0)
    result = sd_bus_reply_method_return(call, "o", kJobPath);
  return result;
}

int start_transient_unit(sd_bus_message *call, void *userdata,
                         sd_bus_error *) {
  auto &services = *static_cast<FakeServices *>(userdata);
  const char *unit = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit, &mode) < 0 || unit == nullptr ||
      mode == nullptr || std::strcmp(mode, "fail") != 0 ||
      !read_mount_properties(call, services))
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.DBus.Error.InvalidArgs",
        "invalid transient mount request");
  ++services.start_calls;
  const std::string unit_name(unit);
  const std::string result = "done";
  if (services.hold_systemd_job) {
    services.held_systemd_job = sd_bus_message_ref(call);
    services.held_unit = unit_name;
    services.held_job_result = result;
    return 1;
  }
  services.active_mount_unit = unit_name;
  const int reply = complete_systemd_job(services, call, unit_name, result);
  return reply < 0 ? reply : 1;
}

int stop_unit(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &services = *static_cast<FakeServices *>(userdata);
  const char *unit = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit, &mode) < 0 || unit == nullptr ||
      mode == nullptr || std::strcmp(mode, "fail") != 0)
    return sd_bus_reply_method_errorf(call,
                                      "org.freedesktop.DBus.Error.InvalidArgs",
                                      "invalid stop request");
  ++services.stop_calls;
  const std::string unit_name(unit);
  if (unit_name != services.active_mount_unit)
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.systemd1.NoSuchUnit",
        "mount unit is not active");
  const std::string result =
      services.scenario == "unmount-busy" ? "failed" : "done";
  if (result == "done")
    services.active_mount_unit.clear();
  const int reply = complete_systemd_job(services, call, unit_name, result);
  return reply < 0 ? reply : 1;
}

const sd_bus_vtable kPolkitVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("CheckAuthorization", "(sa{sv})sa{ss}us", "(bba{ss})",
                  check_authorization, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelCheckAuthorization", "s", "", cancel_authorization,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

const sd_bus_vtable kSystemdVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("StartTransientUnit", "ssa(sv)a(sa(sv))", "o",
                  start_transient_unit, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("StopUnit", "ss", "o", stop_unit,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

bool setup_fake_services(FakeServices &services) {
  CHECK(sd_bus_open_user(&services.bus) >= 0);
  CHECK(sd_bus_add_object_vtable(services.bus, &services.polkit_slot,
                                 kPolkitPath, kPolkitInterface,
                                 kPolkitVtable, &services) >= 0);
  CHECK(sd_bus_add_object_vtable(services.bus, &services.systemd_slot,
                                 kSystemdPath, kSystemdInterface,
                                 kSystemdVtable, &services) >= 0);
  CHECK(sd_bus_request_name(services.bus, kPolkitName, 0) >= 0);
  CHECK(sd_bus_request_name(services.bus, kSystemdName, 0) >= 0);
  return true;
}

void teardown_fake_services(FakeServices &services) {
  sd_bus_message_unref(services.held_authorization);
  sd_bus_message_unref(services.held_systemd_job);
  sd_bus_slot_unref(services.polkit_slot);
  sd_bus_slot_unref(services.systemd_slot);
  sd_bus_flush_close_unref(services.bus);
  services = {};
}

bool mount_private_runtime_root() {
  if (mount(nullptr, "/", nullptr, MS_REC | MS_PRIVATE, nullptr) != 0) {
    std::fprintf(stderr, "SKIP: cannot make the test mount namespace private: %s\n",
                 std::strerror(errno));
    return false;
  }
  if (mount("tmpfs", "/run", "tmpfs", MS_NOSUID | MS_NODEV,
            "mode=0755,size=8m") != 0) {
    std::fprintf(stderr, "SKIP: cannot create private runtime filesystem: %s\n",
                 std::strerror(errno));
    return false;
  }
  return true;
}

bool make_owned_mountpoint() {
  const std::string uid = std::to_string(static_cast<uint32_t>(getuid()));
  const std::string root = "/run/media/plainroot";
  const std::string user = root + "/u" + uid;
  const std::string target = user + kTargetSuffix;
  const auto ensure_directory = [](const std::string &path, mode_t mode) {
    if (mkdir(path.c_str(), mode) != 0 && errno != EEXIST)
      return false;
    struct stat status{};
    return lstat(path.c_str(), &status) == 0 && S_ISDIR(status.st_mode) &&
           status.st_uid == getuid() && (status.st_mode & 0777) == mode;
  };
  if (!ensure_directory(root, 0755) || !ensure_directory(user, 0711) ||
      !ensure_directory(target, 0700)) {
    std::fprintf(stderr,
                 "FAIL: create or verify fake mounted volume target: %s\n",
                 std::strerror(errno));
    return false;
  }
  return true;
}

pid_t start_storaged(const std::string &scenario, const char *binary) {
  const pid_t child = fork();
  if (child < 0) {
    std::perror("fork");
    return -1;
  }
  if (child == 0) {
    if (setenv("PLAINROOT_STORAGED_TEST_SCENARIO", scenario.c_str(), 1) != 0)
      _exit(126);
    execl(binary, binary, "--session", static_cast<char *>(nullptr));
    _exit(127);
  }
  return child;
}

bool wait_for_service(sd_bus *bus) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    sd_bus_message *reply = nullptr;
    const int result = sd_bus_call_method(bus, kStoragedName, kStoragedPath,
                                          kStoragedInterface, "GetSnapshot",
                                          nullptr, &reply, "");
    sd_bus_message_unref(reply);
    if (result >= 0)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool stop_storaged(pid_t child) {
  if (child <= 0)
    return false;
  (void)kill(child, SIGTERM);
  int status = 0;
  if (waitpid(child, &status, 0) < 0) {
    std::perror("waitpid");
    return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

bool request_mount(sd_bus *bus, std::string_view volume_id,
                   bool read_only, std::string &operation_id,
                   sd_bus_error *output_error = nullptr) {
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  sd_bus_error local_error = SD_BUS_ERROR_NULL;
  sd_bus_error *error = output_error == nullptr ? &local_error : output_error;
  int result = sd_bus_message_new_method_call(bus, &call, kStoragedName,
                                              kStoragedPath,
                                              kStoragedInterface, "MountVolume");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         volume_id.data(), volume_id.size());
  if (result >= 0)
    result = sd_bus_message_append(call, "b", read_only ? 1 : 0);
  if (result >= 0)
    result = sd_bus_call(bus, call, 2'000'000, error, &reply);
  if (result >= 0) {
    const void *data = nullptr;
    size_t size = 0;
    result = sd_bus_message_read_array(reply, SD_BUS_TYPE_BYTE, &data, &size);
    if (result >= 0 && data != nullptr && size != 0)
      operation_id.assign(static_cast<const char *>(data), size);
    else
      result = -EBADMSG;
  }
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  if (output_error == nullptr)
    sd_bus_error_free(&local_error);
  return result >= 0;
}

bool request_unmount(sd_bus *bus, std::string_view mount_id,
                     std::string &operation_id) {
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_call(bus, &call, kStoragedName,
                                              kStoragedPath,
                                              kStoragedInterface, "UnmountMount");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         mount_id.data(), mount_id.size());
  if (result >= 0)
    result = sd_bus_call(bus, call, 2'000'000, nullptr, &reply);
  if (result >= 0) {
    const void *data = nullptr;
    size_t size = 0;
    result = sd_bus_message_read_array(reply, SD_BUS_TYPE_BYTE, &data, &size);
    if (result >= 0 && data != nullptr && size != 0)
      operation_id.assign(static_cast<const char *>(data), size);
    else
      result = -EBADMSG;
  }
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  return result >= 0;
}

bool process_fake_bus(FakeServices &services) {
  for (unsigned count = 0; count < 128; ++count) {
    const int result = sd_bus_process(services.bus, nullptr);
    if (result < 0)
      return false;
    if (result == 0)
      return true;
  }
  return true;
}

bool get_operation(sd_bus *bus, FakeServices &services,
                   const std::string &operation_id,
                   uint32_t &kind, uint32_t &state, uint32_t &error,
                   uint64_t &revision) {
  if (!process_fake_bus(services))
    return false;
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_call(bus, &call, kStoragedName,
                                              kStoragedPath,
                                              kStoragedInterface, "GetOperation");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_call(bus, call, 1'000'000, nullptr, &reply);
  if (result >= 0)
    result = sd_bus_message_read(reply, "uuut", &kind, &state, &error,
                                 &revision);
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  return result > 0;
}

bool wait_for_terminal(sd_bus *bus, FakeServices &services,
                       const std::string &operation_id,
                       uint32_t &state, uint32_t &error,
                       uint64_t &revision) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(3);
  uint32_t kind = 0;
  while (std::chrono::steady_clock::now() < deadline) {
    if (!get_operation(bus, services, operation_id, kind, state, error,
                       revision))
      return false;
    if (plainroot::storaged::detail::operation_state_is_terminal(
            static_cast<plainroot::storaged::detail::OperationState>(state)))
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  std::fprintf(stderr,
               "timed out waiting for terminal operation: state=%u error=%u "
               "revision=%llu auth-calls=%u start-calls=%u stop-calls=%u\n",
               state, error, static_cast<unsigned long long>(revision),
               services.authorization_calls, services.start_calls,
               services.stop_calls);
  return false;
}

bool call_cancel(sd_bus *bus, const std::string &operation_id,
                 sd_bus_error *error) {
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_call(bus, &call, kStoragedName,
                                              kStoragedPath,
                                              kStoragedInterface,
                                              "CancelOperation");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_call(bus, call, 2'000'000, error, &reply);
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  return result >= 0;
}

bool wait_for_start_call(sd_bus *bus, FakeServices &services,
                         const std::string &operation_id) {
  uint32_t kind = 0;
  uint32_t state = 0;
  uint32_t error = 0;
  uint64_t revision = 0;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    if (!get_operation(bus, services, operation_id, kind, state, error,
                       revision))
      return false;
    if (services.start_calls != 0)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  return false;
}

bool send_duplicate_request(sd_bus *bus) {
  std::string ignored;
  sd_bus_error error = SD_BUS_ERROR_NULL;
  const bool accepted = request_mount(bus, kVolumeId, false, ignored, &error);
  const bool busy = !accepted &&
      sd_bus_error_has_name(&error, "org.plainroot.Storaged.Error.Busy") > 0;
  sd_bus_error_free(&error);
  return busy;
}

bool verify_requester_disconnect(FakeServices &services, bool while_authorizing) {
  sd_bus *requester_bus = nullptr;
  CHECK(sd_bus_open_user(&requester_bus) >= 0);
  // Keep this connection independent from the fixture's authority and manager.
  std::unique_ptr<sd_bus, decltype(&sd_bus_flush_close_unref)> requester(
      requester_bus, sd_bus_flush_close_unref);
  std::string operation;
  CHECK(request_mount(requester.get(), kVolumeId, false, operation));
  const auto expected = while_authorizing
      ? plainroot::storaged::detail::OperationState::authorizing
      : plainroot::storaged::detail::OperationState::refreshing_snapshot;
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  uint32_t kind = 0, state = 0, error = 0;
  uint64_t revision = 0;
  do {
    CHECK(get_operation(requester.get(), services, operation, kind, state, error, revision));
    if (state == static_cast<uint32_t>(expected) &&
        (!while_authorizing || services.held_authorization != nullptr))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (std::chrono::steady_clock::now() < deadline);
  CHECK(state == static_cast<uint32_t>(expected));
  CHECK(!while_authorizing || services.held_authorization != nullptr);
  requester.reset();

  // A new requester can retry the same volume once the pending work is retired.
  // Deny that retry so the fixture also verifies that neither request dispatches.
  services.hold_authorization = false;
  services.scenario = "deny-authorization";
  std::string retry;
  const auto retry_deadline = std::chrono::steady_clock::now() + std::chrono::seconds(3);
  do {
    CHECK(process_fake_bus(services));
    if (request_mount(services.bus, kVolumeId, false, retry))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  } while (std::chrono::steady_clock::now() < retry_deadline);
  CHECK(!retry.empty() && retry != operation);
  CHECK(wait_for_terminal(services.bus, services, retry, state, error, revision));
  CHECK(state == static_cast<uint32_t>(plainroot::storaged::detail::OperationState::failed));
  CHECK(error == static_cast<uint32_t>(plainroot::storaged::detail::OperationError::authorization_denied));
  CHECK(services.authorization_calls == 2);
  CHECK(services.authorization_cancellations == (while_authorizing ? 1U : 0U));
  CHECK(services.start_calls == 0 && services.stop_calls == 0);
  return true;
}

bool run_case(FakeServices &services, const char *service_binary,
              const std::string &scenario) {
  services.scenario = scenario;
  services.authorization_calls = 0;
  services.authorization_cancellations = 0;
  services.start_calls = 0;
  services.stop_calls = 0;
  services.mount_options.clear();
  services.mount_target.clear();
  services.hold_authorization = scenario == "cancel-before-auth" ||
                                scenario == "disconnect-before-auth";
  services.hold_systemd_job = scenario == "duplicate-active" ||
                              scenario == "cancel-after-dispatch";

  if (scenario.starts_with("unmount-") && !make_owned_mountpoint())
    return false;
  if (scenario == "unmount-after-restart" &&
      services.active_mount_unit != expected_mount_unit()) {
    std::fprintf(stderr,
                 "FAIL: no systemd mount survived the Storaged restart\n");
    return false;
  }
  if (scenario == "unmount-busy")
    services.active_mount_unit = expected_mount_unit();

  const pid_t child = start_storaged(scenario, service_binary);
  CHECK(child > 0);
  if (!wait_for_service(services.bus)) {
    std::fprintf(stderr, "FAIL: service did not start for %s\n",
                 scenario.c_str());
    (void)kill(child, SIGTERM);
    (void)waitpid(child, nullptr, 0);
    return false;
  }
  if (scenario.starts_with("disconnect-")) {
    const bool passed = verify_requester_disconnect(services, scenario == "disconnect-before-auth");
    return stop_storaged(child) && passed;
  }

  std::string operation_id;
  uint32_t state = 0;
  uint32_t error = 0;
  uint64_t revision = 0;
  uint32_t expected_state = static_cast<uint32_t>(
      plainroot::storaged::detail::OperationState::succeeded);
  uint32_t expected_error = static_cast<uint32_t>(
      plainroot::storaged::detail::OperationError::none);

  if (scenario.starts_with("unmount-")) {
    CHECK(request_unmount(services.bus, kMountId, operation_id));
  } else {
    const std::string_view id =
        scenario == "unknown-volume" ? kOtherVolumeId : kVolumeId;
    CHECK(request_mount(services.bus, id, scenario == "mount-read-only",
                        operation_id));
  }
  CHECK(operation_id.size() == 32);

  if (scenario == "cancel-before-auth") {
    uint32_t kind = 0;
    CHECK(get_operation(services.bus, services, operation_id, kind, state, error,
                        revision));
    CHECK(state == static_cast<uint32_t>(
                       plainroot::storaged::detail::OperationState::authorizing));
    CHECK(call_cancel(services.bus, operation_id, nullptr));
    expected_state = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationState::cancelled);
    expected_error = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationError::cancelled);
  } else if (scenario == "duplicate-active") {
    CHECK(wait_for_start_call(services.bus, services, operation_id));
    CHECK(send_duplicate_request(services.bus));
    CHECK(services.held_systemd_job != nullptr);
    const int result = complete_systemd_job(
        services, services.held_systemd_job, services.held_unit,
        services.held_job_result);
    CHECK(result >= 0);
    sd_bus_message_unref(services.held_systemd_job);
    services.held_systemd_job = nullptr;
  } else if (scenario == "cancel-after-dispatch") {
    CHECK(wait_for_start_call(services.bus, services, operation_id));
    sd_bus_error cancel_error = SD_BUS_ERROR_NULL;
    CHECK(!call_cancel(services.bus, operation_id, &cancel_error));
    CHECK(sd_bus_error_has_name(
              &cancel_error, "org.plainroot.Storaged.Error.TooLate") > 0);
    sd_bus_error_free(&cancel_error);
    CHECK(services.held_systemd_job != nullptr);
    const int result = complete_systemd_job(
        services, services.held_systemd_job, services.held_unit,
        services.held_job_result);
    CHECK(result >= 0);
    sd_bus_message_unref(services.held_systemd_job);
    services.held_systemd_job = nullptr;
  }

  if (scenario == "deny-authorization") {
    expected_state = static_cast<uint32_t>(plainroot::storaged::detail::OperationState::failed);
    expected_error = static_cast<uint32_t>(plainroot::storaged::detail::OperationError::authorization_denied);
  } else if (scenario == "stale-volume" || scenario == "unknown-volume") {
    expected_state = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationState::failed);
    expected_error = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationError::stale_entity);
  } else if (scenario == "partial-snapshot") {
    expected_state = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationState::failed);
    expected_error = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationError::incomplete_snapshot);
  } else if (scenario == "unmount-busy" || scenario == "mount-unplug") {
    expected_state = static_cast<uint32_t>(
        plainroot::storaged::detail::OperationState::failed);
    expected_error = static_cast<uint32_t>(
        scenario == "unmount-busy"
            ? plainroot::storaged::detail::OperationError::busy
            : plainroot::storaged::detail::OperationError::systemd_failed);
  }

  CHECK(wait_for_terminal(services.bus, services, operation_id, state, error,
                          revision));
  CHECK(state == expected_state);
  CHECK(error == expected_error);
  CHECK(services.authorization_calls == 1);

  if (scenario == "mount-success" || scenario == "mount-read-only" ||
      scenario == "duplicate-active" ||
      scenario == "cancel-after-dispatch" || scenario == "mount-unplug") {
    CHECK(services.start_calls == 1);
    CHECK(services.stop_calls == 0);
    CHECK(services.mount_target.find(kTargetSuffix) != std::string::npos);
    CHECK(services.mount_options.find("nosuid,nodev") != std::string::npos);
    const bool option_is_read_only =
        services.mount_options.find(",ro") != std::string::npos;
    CHECK(option_is_read_only == (scenario == "mount-read-only"));
  } else if (scenario.starts_with("unmount-")) {
    CHECK(services.start_calls == 0);
    CHECK(services.stop_calls == 1);
    struct stat target_status{};
    const std::string target = "/run/media/plainroot/u" +
        std::to_string(static_cast<uint32_t>(getuid())) + kTargetSuffix;
    const bool target_exists = stat(target.c_str(), &target_status) == 0;
    CHECK(target_exists == (scenario == "unmount-busy"));
  } else {
    CHECK(services.start_calls == 0);
    CHECK(services.stop_calls == 0);
  }

  if (scenario == "cancel-before-auth")
    CHECK(services.authorization_cancellations == 1);

  CHECK(stop_storaged(child));
  return true;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s PLAINROOT_STORAGED_TEST_SERVICE\n", argv[0]);
    return 2;
  }
  if (!mount_private_runtime_root())
    return 77;

  FakeServices services;
  if (!setup_fake_services(services)) {
    teardown_fake_services(services);
    return 1;
  }

  const char *scenarios[] = {
      "mount-success",      "unmount-after-restart", "mount-read-only",
      "unmount-busy",       "stale-volume",      "unknown-volume",
      "partial-snapshot",   "mount-unplug",      "cancel-before-auth",
      "duplicate-active",   "cancel-after-dispatch",
      "deny-authorization", "disconnect-before-auth", "disconnect-while-refreshing",
  };
  bool passed = true;
  for (const char *scenario : scenarios) {
    std::fprintf(stderr, "Storaged operation integration: %s\n", scenario);
    if (!run_case(services, argv[1], scenario)) {
      passed = false;
      break;
    }
  }
  teardown_fake_services(services);
  if (!passed)
    return 1;
  std::puts("plainroot-storaged isolated mount operation integration: passed");
  return 0;
}
