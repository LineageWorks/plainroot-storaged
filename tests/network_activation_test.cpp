#include <systemd/sd-bus.h>

#include <poll.h>
#include <signal.h>

#include <cstdio>
#include <cstring>
#include <cstdint>
#include <string>

namespace {

constexpr char kNetworkdName[] = "org.plainroot.Networkd";
constexpr char kNetworkdPath[] = "/org/plainroot/Networkd";
constexpr char kNetworkdInterface[] = "org.plainroot.Networkd1";
constexpr char kBusName[] = "org.freedesktop.DBus";
constexpr char kBusPath[] = "/org/freedesktop/DBus";
constexpr char kBusInterface[] = "org.freedesktop.DBus";

bool activated_service_pid(sd_bus *bus, uint32_t *pid) {
  sd_bus_message *reply = nullptr;
  sd_bus_error error = SD_BUS_ERROR_NULL;
  int result = sd_bus_call_method(bus, kBusName, kBusPath, kBusInterface,
                                  "GetNameOwner", &error, &reply, "s",
                                  kNetworkdName);
  const char *owner = nullptr;
  if (result >= 0)
    result = sd_bus_message_read(reply, "s", &owner);
  std::string owner_name = owner == nullptr ? "" : owner;
  sd_bus_message_unref(reply);
  sd_bus_error_free(&error);
  if (result < 0 || owner_name.empty()) return false;

  reply = nullptr;
  error = SD_BUS_ERROR_NULL;
  result = sd_bus_call_method(bus, kBusName, kBusPath, kBusInterface,
                              "GetConnectionUnixProcessID", &error, &reply,
                              "s", owner_name.c_str());
  if (result >= 0)
    result = sd_bus_message_read(reply, "u", pid);
  sd_bus_message_unref(reply);
  sd_bus_error_free(&error);
  return result >= 0;
}

bool stop_activated_service(sd_bus *bus, uint32_t pid) {
  if (pid == 0U || kill(static_cast<pid_t>(pid), SIGTERM) < 0) {
    std::fprintf(stderr, "FAIL: stop private-bus Networkd process\n");
    return false;
  }
  for (int attempt = 0; attempt < 100; ++attempt) {
    sd_bus_message *reply = nullptr;
    sd_bus_error error = SD_BUS_ERROR_NULL;
    const int result = sd_bus_call_method(
        bus, kBusName, kBusPath, kBusInterface, "GetNameOwner", &error,
        &reply, "s", kNetworkdName);
    sd_bus_message_unref(reply);
    const bool stopped =
        result < 0 && sd_bus_error_has_name(
                          &error, "org.freedesktop.DBus.Error.NameHasNoOwner");
    sd_bus_error_free(&error);
    if (stopped) return true;
    (void)poll(nullptr, 0, 10);
  }
  std::fprintf(stderr, "FAIL: private-bus Networkd did not stop\n");
  return false;
}

bool verify_empty_mount_snapshot(sd_bus *bus) {
  (void)sd_bus_set_method_call_timeout(bus, 5000000);
  sd_bus_message *reply = nullptr;
  sd_bus_error error = SD_BUS_ERROR_NULL;
  const int result = sd_bus_call_method(
      bus, kNetworkdName, kNetworkdPath, kNetworkdInterface, "GetMounts",
      &error, &reply, "");
  if (result < 0) {
    std::fprintf(stderr, "FAIL: activated Networkd GetMounts: %s\n",
                 error.message == nullptr ? std::strerror(-result)
                                          : error.message);
    sd_bus_error_free(&error);
    sd_bus_message_unref(reply);
    return false;
  }

  uint64_t revision = 0;
  bool valid = sd_bus_message_read(reply, "t", &revision) >= 0 &&
               sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY,
                                              "(sssss)") > 0;
  size_t mounts = 0;
  while (valid) {
    const int next = sd_bus_message_enter_container(
        reply, SD_BUS_TYPE_STRUCT, "sssss");
    if (next < 0) {
      valid = false;
      break;
    }
    if (next == 0) break;
    const char *id = nullptr;
    const char *path = nullptr;
    const char *host = nullptr;
    const char *username = nullptr;
    const char *remote_path = nullptr;
    valid = sd_bus_message_read(reply, "sssss", &id, &path, &host,
                                &username, &remote_path) >= 0 &&
            sd_bus_message_exit_container(reply) >= 0;
    ++mounts;
  }
  if (valid) valid = sd_bus_message_exit_container(reply) >= 0;
  if (!valid || mounts != 0) {
    std::fprintf(stderr,
                 "FAIL: malformed or non-empty activated mount snapshot\n");
    sd_bus_message_unref(reply);
    return false;
  }
  std::printf(
      "Networkd D-Bus Exec activation passed; empty snapshot revision=%llu\n",
      static_cast<unsigned long long>(revision));
  sd_bus_message_unref(reply);
  return true;
}

}  // namespace

int main() {
  sd_bus *bus = nullptr;
  if (sd_bus_open_user(&bus) < 0) {
    std::fprintf(stderr, "FAIL: connect to private session bus\n");
    return 1;
  }
  uint32_t service_pid = 0;
  const bool snapshot_ok = verify_empty_mount_snapshot(bus);
  const bool found_pid = activated_service_pid(bus, &service_pid);
  if (!found_pid)
    std::fprintf(stderr,
                 "FAIL: D-Bus activation process was not identifiable\n");
  const bool stopped = found_pid && stop_activated_service(bus, service_pid);
  sd_bus_flush_close_unref(bus);
  return snapshot_ok && found_pid && stopped ? 0 : 1;
}
