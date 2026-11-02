#include "operation_state.hpp"

#include <systemd/sd-bus.h>

#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdio>
#include <cstring>
#include <string>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>

namespace {

constexpr char kName[] = "org.plainroot.Storaged";
constexpr char kPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";

struct SignalObservation {
  bool seen = false;
};

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                              \
      return false;                                                            \
    }                                                                          \
  } while (false)

bool wait_for_service(sd_bus *bus) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(4);
  while (std::chrono::steady_clock::now() < deadline) {
    sd_bus_message *reply = nullptr;
    const int result = sd_bus_call_method(
        bus, kName, kPath, kInterface, "GetSnapshot", nullptr, &reply, "");
    sd_bus_message_unref(reply);
    if (result >= 0)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool request_mount(sd_bus *bus, std::string &operation_id) {
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  sd_bus_error dbus_error = SD_BUS_ERROR_NULL;
  int result = sd_bus_message_new_method_call(bus, &call, kName, kPath,
                                              kInterface, "MountVolume");
  const std::string volume_id = "unknown-volume";
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         volume_id.data(), volume_id.size());
  if (result >= 0)
    result = sd_bus_message_append(call, "b", 0);
  if (result >= 0)
    result = sd_bus_call(bus, call, 2'000'000, &dbus_error, &reply);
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
  if (result < 0)
    std::fprintf(stderr, "MountVolume call failed: %s (%s): %s\n",
                 std::strerror(-result),
                 dbus_error.name == nullptr ? "no D-Bus error name"
                                            : dbus_error.name,
                 dbus_error.message == nullptr ? "no message"
                                               : dbus_error.message);
  sd_bus_error_free(&dbus_error);
  return result >= 0;
}

bool get_operation(sd_bus *bus, const std::string &operation_id,
                   uint32_t &kind, uint32_t &state, uint32_t &error,
                   uint64_t &revision) {
  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  int result = sd_bus_message_new_method_call(bus, &call, kName, kPath,
                                              kInterface, "GetOperation");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_call(bus, call, 2'000'000, nullptr, &reply);
  if (result >= 0)
    result = sd_bus_message_read(reply, "uuut", &kind, &state, &error,
                                 &revision);
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  return result >= 0;
}

int on_operation_changed(sd_bus_message *, void *userdata, sd_bus_error *) {
  static_cast<SignalObservation *>(userdata)->seen = true;
  return 0;
}

bool verify_denied_async_authorization(sd_bus *bus) {
  sd_bus *other_bus = nullptr;
  CHECK(sd_bus_open_user(&other_bus) >= 0);
  SignalObservation owner_signal;
  SignalObservation other_signal;
  sd_bus_slot *owner_slot = nullptr;
  sd_bus_slot *other_slot = nullptr;
  CHECK(sd_bus_match_signal(bus, &owner_slot, kName, kPath, kInterface,
                           "OperationChanged", on_operation_changed,
                           &owner_signal) >= 0);
  CHECK(sd_bus_match_signal(other_bus, &other_slot, kName, kPath, kInterface,
                           "OperationChanged", on_operation_changed,
                           &other_signal) >= 0);

  std::string operation_id;
  CHECK(request_mount(bus, operation_id));
  CHECK(operation_id.size() == 32);

  uint32_t kind = 0;
  uint32_t state = 0;
  uint32_t error = 0;
  uint64_t revision = 0;
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(3);
  while (std::chrono::steady_clock::now() < deadline) {
    CHECK(get_operation(bus, operation_id, kind, state, error, revision));
    if (state == static_cast<uint32_t>(
                     plainroot::storaged::detail::OperationState::failed))
      break;
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  }
  CHECK(kind == static_cast<uint32_t>(
                    plainroot::storaged::detail::OperationKind::mount));
  CHECK(state == static_cast<uint32_t>(
                     plainroot::storaged::detail::OperationState::failed));
  CHECK(error == static_cast<uint32_t>(
                     plainroot::storaged::detail::OperationError::
                         authorization_unavailable));
  CHECK(revision == 0);

  for (int count = 0; count < 8; ++count) {
    const int owner_result = sd_bus_process(bus, nullptr);
    const int other_result = sd_bus_process(other_bus, nullptr);
    CHECK(owner_result >= 0);
    CHECK(other_result >= 0);
    if (owner_result == 0 && other_result == 0)
      break;
  }
  CHECK(owner_signal.seen);

  sd_bus_message *call = nullptr;
  sd_bus_message *reply = nullptr;
  sd_bus_error dbus_error = SD_BUS_ERROR_NULL;
  int result = sd_bus_message_new_method_call(other_bus, &call, kName, kPath,
                                              kInterface, "GetOperation");
  if (result >= 0)
    result = sd_bus_message_append_array(call, SD_BUS_TYPE_BYTE,
                                         operation_id.data(),
                                         operation_id.size());
  if (result >= 0)
    result = sd_bus_call(other_bus, call, 2'000'000, &dbus_error, &reply);
  CHECK(result < 0);
  CHECK(sd_bus_error_has_name(&dbus_error,
                             "org.freedesktop.DBus.Error.AccessDenied") > 0);
  CHECK(!other_signal.seen);
  sd_bus_error_free(&dbus_error);
  sd_bus_message_unref(reply);
  sd_bus_message_unref(call);
  sd_bus_slot_unref(owner_slot);
  sd_bus_slot_unref(other_slot);
  sd_bus_flush_close_unref(other_bus);
  return true;
}

} // namespace

int main(int argc, char **argv) {
  if (argc != 2) {
    std::fprintf(stderr, "usage: %s PLAINROOT_STORAGED\n", argv[0]);
    return 2;
  }

  const pid_t child = fork();
  if (child < 0) {
    std::perror("fork");
    return 1;
  }
  if (child == 0) {
    execl(argv[1], argv[1], "--session", static_cast<char *>(nullptr));
    _exit(127);
  }

  sd_bus *bus = nullptr;
  const int open_result = sd_bus_open_user(&bus);
  if (open_result < 0) {
    std::fprintf(stderr, "FAIL: open private session bus: %s\n",
                 std::strerror(-open_result));
    kill(child, SIGTERM);
    (void)waitpid(child, nullptr, 0);
    return 1;
  }

  const bool passed = wait_for_service(bus) &&
                      verify_denied_async_authorization(bus);
  sd_bus_flush_close_unref(bus);
  kill(child, SIGTERM);
  (void)waitpid(child, nullptr, 0);
  if (!passed)
    return 1;

  std::puts("plainroot-storaged async authorization lifecycle: passed");
  return 0;
}
