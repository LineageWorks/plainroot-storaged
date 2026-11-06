#include "network_service.hpp"

#include <plainroot/storage/network_client.h>

#include <systemd/sd-bus-vtable.h>
#include <systemd/sd-bus.h>

#include <atomic>
#include <cerrno>
#include <chrono>
#include <csignal>
#include <cstdarg>
#include <cstdio>
#include <cstring>
#include <cstdlib>
#include <filesystem>
#include <fstream>
#include <mutex>
#include <net/if.h>
#include <sstream>
#include <string>
#include <string_view>
#include <sys/ioctl.h>
#include <sys/socket.h>
#include <sys/stat.h>
#include <sys/un.h>
#include <sys/wait.h>
#include <thread>
#include <unordered_map>
#include <unistd.h>
#include <utility>
#include <vector>

namespace {

constexpr char kNetworkName[] = "org.plainroot.Networkd";
constexpr char kNetworkPath[] = "/org/plainroot/Networkd";
constexpr char kNetworkInterface[] = "org.plainroot.Networkd1";
constexpr char kSystemdName[] = "org.freedesktop.systemd1";
constexpr char kSystemdPath[] = "/org/freedesktop/systemd1";
constexpr char kSystemdInterface[] = "org.freedesktop.systemd1.Manager";
constexpr char kSshfsPath[] = "/usr/bin/true";
constexpr char kFusermountPath[] = "/usr/bin/true";

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__,          \
                   __LINE__, #expression);                                     \
      return false;                                                            \
    }                                                                          \
  } while (0)

struct NetworkMount {
  std::string id;
  std::string path;
  std::string host;
  std::string username;
  std::string remote_path;
};

struct FakeSystemd {
  ~FakeSystemd();

  sd_bus *bus = nullptr;
  sd_bus_slot *object_slot = nullptr;
  sd_bus_slot *unit_fallback_slot = nullptr;
  std::thread worker;
  std::atomic<bool> stopping{false};
  std::mutex mutex;
  std::string mountinfo_path;
  std::string next_unmount_result = "done";
  bool clear_mount_on_next_unmount = false;
  std::string next_connect_state = "active";
  std::string expected_ssh_auth_socket;
  uint32_t next_job_id = 1;
  unsigned int start_calls = 0;
  unsigned int stop_calls = 0;
  std::vector<std::string> started_units;
  std::vector<std::string> stopped_units;
  std::unordered_map<std::string, std::string> unit_states;
  std::string failure;
  bool real_sshfs = false;
  std::string real_mount_path;
  std::string real_fusermount_path;
  pid_t sshfs_pid = -1;
};

struct Operation {
  uint32_t kind = 0;
  uint32_t state = 0;
  uint32_t error = 0;
  std::string mount_id;
  std::string mount_path;
};

struct EnvironmentRestore {
  std::string name;
  std::string previous_value;
  bool was_set = false;

  ~EnvironmentRestore() {
    if (was_set)
      (void)setenv(name.c_str(), previous_value.c_str(), 1);
    else
      (void)unsetenv(name.c_str());
  }
};

struct UnixSocketListener {
  std::string path;
  int fd = -1;

  ~UnixSocketListener() {
    if (fd >= 0)
      (void)close(fd);
    if (!path.empty())
      (void)unlink(path.c_str());
  }

  bool listen_at(const std::string &socket_path) {
    sockaddr_un address{};
    if (socket_path.empty() || socket_path.front() != '/' ||
        socket_path.size() >= sizeof(address.sun_path))
      return false;
    fd = socket(AF_UNIX, SOCK_STREAM | SOCK_CLOEXEC, 0);
    if (fd < 0)
      return false;
    address.sun_family = AF_UNIX;
    std::memcpy(address.sun_path, socket_path.c_str(),
                socket_path.size() + 1U);
    if (bind(fd, reinterpret_cast<const sockaddr *>(&address),
             sizeof(address)) != 0)
      return false;
    path = socket_path;
    return ::listen(fd, 4) == 0;
  }

  bool stop_listening() {
    if (fd < 0)
      return false;
    const int result = close(fd);
    fd = -1;
    return result == 0;
  }
};

bool is_usable_agent_socket_for_current_user(const std::string &path) {
  sockaddr_un address{};
  if (path.empty() || path.front() != '/' ||
      path.size() >= sizeof(address.sun_path))
    return false;

  struct stat info {};
  if (lstat(path.c_str(), &info) != 0 || !S_ISSOCK(info.st_mode) ||
      info.st_uid != geteuid())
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

bool write_mountinfo(const std::string &path, std::string_view mount_path) {
  std::ofstream output(path, std::ios::out | std::ios::trunc);
  if (!output) return false;
  if (!mount_path.empty())
    output << "42 1 0:42 / " << mount_path
           << " rw,relatime - fuse.sshfs#files.example:/docs rw\n";
  output.flush();
  return output.good();
}

bool set_test_link(bool enabled) {
  const int socket_fd = socket(AF_INET, SOCK_DGRAM | SOCK_CLOEXEC, 0);
  if (socket_fd < 0) return false;

  ifreq interface_request{};
  std::memcpy(interface_request.ifr_name, "pr-client0", sizeof("pr-client0"));
  bool success = ioctl(socket_fd, SIOCGIFFLAGS, &interface_request) == 0;
  if (success) {
    if (enabled)
      interface_request.ifr_flags |= static_cast<short>(IFF_UP);
    else
      interface_request.ifr_flags &= static_cast<short>(~IFF_UP);
    success = ioctl(socket_fd, SIOCSIFFLAGS, &interface_request) == 0;
  }
  (void)close(socket_fd);
  return success;
}

void emit_job_removed(FakeSystemd &systemd, uint32_t job_id,
                      const std::string &job_path, const std::string &unit,
                      const char *result) {
  const int emit_result = sd_bus_emit_signal(
      systemd.bus, kSystemdPath, kSystemdInterface, "JobRemoved", "uoss",
      job_id, job_path.c_str(), unit.c_str(), result);
  if (emit_result < 0) {
    std::lock_guard lock(systemd.mutex);
    systemd.failure = "could not emit JobRemoved signal";
  }
}

bool mountinfo_contains(std::string_view target) {
  std::ifstream input("/proc/self/mountinfo");
  std::string line;
  while (std::getline(input, line)) {
    std::istringstream fields(line);
    std::string field;
    bool complete = true;
    for (unsigned int index = 0; index < 5U; ++index) {
      if (!(fields >> field)) {
        complete = false;
        break;
      }
    }
    if (!complete) continue;
    if (field == target)
      return true;
  }
  return false;
}

bool wait_for_mountinfo(std::string_view target, bool mounted,
                        std::chrono::milliseconds timeout) {
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  do {
    if (mountinfo_contains(target) == mounted)
      return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  } while (std::chrono::steady_clock::now() < deadline);
  return mountinfo_contains(target) == mounted;
}

bool read_exec_command(sd_bus_message *call, const char *property_name,
                       std::string *executable,
                       std::vector<std::string> *arguments) {
  if (call == nullptr || property_name == nullptr || executable == nullptr ||
      arguments == nullptr ||
      sd_bus_message_rewind(call, 1) < 0)
    return false;
  const char *unit_name = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit_name, &mode) <= 0 ||
      unit_name == nullptr || mode == nullptr ||
      sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY, "(sv)") <= 0)
    return false;
  bool found = false;
  int result = 0;
  while ((result = sd_bus_message_enter_container(
              call, SD_BUS_TYPE_STRUCT, "sv")) > 0) {
    const char *key = nullptr;
    char type = 0;
    const char *contents = nullptr;
    if (sd_bus_message_read(call, "s", &key) <= 0 || key == nullptr ||
        sd_bus_message_peek_type(call, &type, &contents) <= 0 ||
        type != SD_BUS_TYPE_VARIANT || contents == nullptr ||
        sd_bus_message_enter_container(call, SD_BUS_TYPE_VARIANT,
                                       contents) <= 0)
      return false;
    if (std::strcmp(key, property_name) == 0) {
      if (std::strcmp(contents, "a(sasb)") != 0 ||
          sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY,
                                         "(sasb)") <= 0 ||
          sd_bus_message_enter_container(call, SD_BUS_TYPE_STRUCT,
                                         "sasb") <= 0)
        return false;
      const char *path = nullptr;
      int ignored = 0;
      if (sd_bus_message_read(call, "s", &path) <= 0 || path == nullptr ||
          sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY, "s") <= 0)
        return false;
      executable->assign(path);
      arguments->clear();
      for (;;) {
        const char *argument = nullptr;
        const int read_result = sd_bus_message_read(call, "s", &argument);
        if (read_result == 0)
          break;
        if (read_result < 0 || argument == nullptr)
          return false;
        arguments->emplace_back(argument);
      }
      if (sd_bus_message_exit_container(call) < 0 ||
          sd_bus_message_read(call, "b", &ignored) <= 0 ||
          sd_bus_message_exit_container(call) < 0 ||
          sd_bus_message_exit_container(call) < 0)
        return false;
      found = true;
    } else if (sd_bus_message_skip(call, contents) < 0) {
      return false;
    }
    if (sd_bus_message_exit_container(call) < 0 ||
        sd_bus_message_exit_container(call) < 0)
      return false;
    if (found)
      break;
  }
  return result >= 0 && found;
}

bool read_string_array_property(sd_bus_message *call, const char *property_name,
                                std::vector<std::string> *values,
                                bool *found) {
  if (call == nullptr || property_name == nullptr || values == nullptr ||
      found == nullptr || sd_bus_message_rewind(call, 1) < 0)
    return false;
  *found = false;
  values->clear();
  const char *unit_name = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit_name, &mode) <= 0 ||
      unit_name == nullptr || mode == nullptr ||
      sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY, "(sv)") <= 0)
    return false;
  int result = 0;
  while ((result = sd_bus_message_enter_container(
              call, SD_BUS_TYPE_STRUCT, "sv")) > 0) {
    const char *key = nullptr;
    char type = 0;
    const char *contents = nullptr;
    if (sd_bus_message_read(call, "s", &key) <= 0 || key == nullptr ||
        sd_bus_message_peek_type(call, &type, &contents) <= 0 ||
        type != SD_BUS_TYPE_VARIANT || contents == nullptr ||
        sd_bus_message_enter_container(call, SD_BUS_TYPE_VARIANT,
                                       contents) <= 0)
      return false;
    if (std::strcmp(key, property_name) == 0) {
      if (std::strcmp(contents, "as") != 0 ||
          sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY, "s") <= 0)
        return false;
      for (;;) {
        const char *value = nullptr;
        const int read_result = sd_bus_message_read(call, "s", &value);
        if (read_result == 0)
          break;
        if (read_result < 0 || value == nullptr)
          return false;
        values->emplace_back(value);
      }
      if (sd_bus_message_exit_container(call) < 0)
        return false;
      *found = true;
    } else if (sd_bus_message_skip(call, contents) < 0) {
      return false;
    }
    if (sd_bus_message_exit_container(call) < 0 ||
        sd_bus_message_exit_container(call) < 0)
      return false;
    if (*found)
      break;
  }
  return result >= 0;
}

bool read_mount_start_policy(sd_bus_message *call, uint64_t *timeout_usec,
                             int *send_sigkill, bool *kill_control_group) {
  if (call == nullptr || timeout_usec == nullptr || send_sigkill == nullptr ||
      kill_control_group == nullptr || sd_bus_message_rewind(call, 1) < 0)
    return false;
  const char *unit_name = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit_name, &mode) <= 0 ||
      unit_name == nullptr || mode == nullptr ||
      sd_bus_message_enter_container(call, SD_BUS_TYPE_ARRAY, "(sv)") <= 0)
    return false;

  bool found_timeout = false;
  bool found_sigkill = false;
  bool found_kill_mode = false;
  int result = 0;
  while ((result = sd_bus_message_enter_container(
              call, SD_BUS_TYPE_STRUCT, "sv")) > 0) {
    const char *key = nullptr;
    char type = 0;
    const char *contents = nullptr;
    if (sd_bus_message_read(call, "s", &key) <= 0 || key == nullptr ||
        sd_bus_message_peek_type(call, &type, &contents) <= 0 ||
        type != SD_BUS_TYPE_VARIANT || contents == nullptr ||
        sd_bus_message_enter_container(call, SD_BUS_TYPE_VARIANT,
                                       contents) <= 0)
      return false;

    bool property_ok = true;
    if (std::strcmp(key, "TimeoutStartUSec") == 0) {
      property_ok = std::strcmp(contents, "t") == 0 &&
                    sd_bus_message_read(call, "t", timeout_usec) > 0;
      found_timeout = property_ok;
    } else if (std::strcmp(key, "SendSIGKILL") == 0) {
      property_ok = std::strcmp(contents, "b") == 0 &&
                    sd_bus_message_read(call, "b", send_sigkill) > 0;
      found_sigkill = property_ok;
    } else if (std::strcmp(key, "KillMode") == 0) {
      const char *kill_mode = nullptr;
      property_ok = std::strcmp(contents, "s") == 0 &&
                    sd_bus_message_read(call, "s", &kill_mode) > 0 &&
                    kill_mode != nullptr;
      *kill_control_group = property_ok &&
                            std::strcmp(kill_mode, "control-group") == 0;
      found_kill_mode = property_ok;
    } else {
      property_ok = sd_bus_message_skip(call, contents) >= 0;
    }

    if (!property_ok || sd_bus_message_exit_container(call) < 0 ||
        sd_bus_message_exit_container(call) < 0)
      return false;
  }
  return result >= 0 && sd_bus_message_exit_container(call) >= 0 &&
         found_timeout && found_sigkill && found_kill_mode &&
         *kill_control_group;
}

pid_t spawn_command(const std::string &executable,
                    const std::vector<std::string> &arguments) {
  if (executable.empty() || arguments.empty())
    return -1;
  std::vector<char *> argv;
  argv.reserve(arguments.size() + 1U);
  for (const std::string &argument : arguments)
    argv.push_back(const_cast<char *>(argument.c_str()));
  argv.push_back(nullptr);
  const pid_t child = fork();
  if (child < 0)
    return -1;
  if (child == 0) {
    execv(executable.c_str(), argv.data());
    _exit(127);
  }
  return child;
}

enum class ChildExit { success, failure, timeout };

ChildExit wait_for_success_or_timeout(pid_t child,
                                      std::chrono::milliseconds timeout) {
  if (child <= 0)
    return ChildExit::failure;
  const auto deadline = std::chrono::steady_clock::now() + timeout;
  int status = 0;
  do {
    const pid_t result = waitpid(child, &status, WNOHANG);
    if (result == child)
      return WIFEXITED(status) && WEXITSTATUS(status) == 0
                 ? ChildExit::success
                 : ChildExit::failure;
    if (result < 0 && errno != EINTR)
      return ChildExit::failure;
    std::this_thread::sleep_for(std::chrono::milliseconds(25));
  } while (std::chrono::steady_clock::now() < deadline);
  return ChildExit::timeout;
}

bool wait_for_exit(pid_t child, std::chrono::milliseconds timeout) {
  return wait_for_success_or_timeout(child, timeout) == ChildExit::success;
}

int start_transient_unit(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &systemd = *static_cast<FakeSystemd *>(userdata);
  const char *unit_name = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit_name, &mode) <= 0 ||
      unit_name == nullptr || mode == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.systemd1.InvalidArgs", "missing unit or mode");
  (void)mode;
  const bool unmount =
      std::string_view(unit_name).starts_with("plainroot-sftp-unmount-");
  std::string executable;
  std::vector<std::string> arguments;
  std::string readiness_executable;
  std::vector<std::string> readiness_arguments;
  std::string cleanup_executable;
  std::vector<std::string> cleanup_arguments;
  if (!unmount) {
    std::vector<std::string> environment;
    bool has_environment = false;
    const bool environment_valid = read_string_array_property(
        call, "Environment", &environment, &has_environment);
    std::vector<std::string> unset_environment;
    bool has_unset_environment = false;
    const bool unset_environment_valid = read_string_array_property(
        call, "UnsetEnvironment", &unset_environment,
        &has_unset_environment);
    std::vector<std::string> part_of;
    bool has_part_of = false;
    const bool part_of_valid =
        read_string_array_property(call, "PartOf", &part_of, &has_part_of);
    std::string expected_ssh_auth_socket;
    {
      std::lock_guard lock(systemd.mutex);
      expected_ssh_auth_socket = systemd.expected_ssh_auth_socket;
    }
    const std::vector<std::string> expected_environment =
        expected_ssh_auth_socket.empty()
            ? std::vector<std::string>{}
            : std::vector<std::string>{
                  "SSH_AUTH_SOCK=" + expected_ssh_auth_socket};
    const std::vector<std::string> expected_unset_environment =
        expected_ssh_auth_socket.empty()
            ? std::vector<std::string>{"SSH_AUTH_SOCK"}
            : std::vector<std::string>{};
    uint64_t startup_timeout_usec = 0;
    int send_sigkill = 0;
    bool kill_control_group = false;
    const bool start_valid =
        read_exec_command(call, "ExecStart", &executable, &arguments);
    const bool readiness_valid = read_exec_command(
        call, "ExecStartPost", &readiness_executable, &readiness_arguments);
    const bool cleanup_valid = read_exec_command(
        call, "ExecStopPost", &cleanup_executable, &cleanup_arguments);
    const bool policy_valid = read_mount_start_policy(
        call, &startup_timeout_usec, &send_sigkill, &kill_control_group);
    std::vector<std::string> invalid_properties;
    const auto invalid = [&invalid_properties](bool valid,
                                               const char *property) {
      if (!valid) invalid_properties.emplace_back(property);
    };
    invalid(environment_valid, "Environment parse");
    invalid(has_environment == !expected_environment.empty(),
            "Environment presence");
    invalid(environment == expected_environment, "Environment value");
    invalid(unset_environment_valid, "UnsetEnvironment parse");
    invalid(has_unset_environment == !expected_unset_environment.empty(),
            "UnsetEnvironment presence");
    invalid(unset_environment == expected_unset_environment,
            "UnsetEnvironment value");
    invalid(part_of_valid && has_part_of &&
                part_of == std::vector<std::string>{"graphical-session.target"},
            "PartOf");
    invalid(start_valid, "ExecStart parse");
    invalid(readiness_valid, "ExecStartPost parse");
    invalid(cleanup_valid, "ExecStopPost parse");
    invalid(policy_valid, "TimeoutStartUSec/SendSIGKILL/KillMode parse");
    invalid(startup_timeout_usec == 20U * 1000000U, "TimeoutStartUSec value");
    invalid(send_sigkill != 0, "SendSIGKILL value");
    invalid(kill_control_group, "KillMode value");
    invalid(!cleanup_executable.empty() &&
                std::filesystem::path(cleanup_executable).is_absolute() &&
                cleanup_arguments.size() == 3U &&
                cleanup_arguments[0] == cleanup_executable &&
                cleanup_arguments[1] == "-u" && !arguments.empty() &&
                cleanup_arguments[2] == arguments.back(),
            "ExecStopPost shape");
    invalid(readiness_executable == "/usr/bin/test" &&
                readiness_arguments.size() == 3U &&
                readiness_arguments[0] == "/usr/bin/test" &&
                readiness_arguments[1] == "-d" && !arguments.empty() &&
                readiness_arguments[2] == arguments.back(),
            "ExecStartPost shape");
    if (!invalid_properties.empty()) {
      std::lock_guard lock(systemd.mutex);
      systemd.failure = "invalid transient mount properties:";
      for (const auto &property : invalid_properties)
        systemd.failure += " " + property;
      return sd_bus_reply_method_errorf(
          call, "org.freedesktop.systemd1.InvalidArgs",
          "invalid transient SFTP properties");
    }
  } else if (systemd.real_sshfs &&
             !read_exec_command(call, "ExecStart", &executable,
                                &arguments)) {
    std::lock_guard lock(systemd.mutex);
    systemd.failure = "could not read transient ExecStart command";
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.systemd1.InvalidArgs",
        "missing transient ExecStart");
  }

  uint32_t job_id = 0;
  char *raw_unit_path = nullptr;
  if (sd_bus_path_encode("/org/freedesktop/systemd1/unit", unit_name,
                         &raw_unit_path) < 0 ||
      raw_unit_path == nullptr)
    return -ENOMEM;
  const std::string unit_path(raw_unit_path);
  std::free(raw_unit_path);
  {
    std::lock_guard lock(systemd.mutex);
    ++systemd.start_calls;
    systemd.started_units.emplace_back(unit_name);
    job_id = systemd.next_job_id++;
    std::string active_state = "active";
    if (!unmount)
      active_state = std::exchange(systemd.next_connect_state,
                                   std::string("active"));
    systemd.unit_states.insert_or_assign(unit_path, active_state);
  }
  const std::string job_path =
      "/org/freedesktop/systemd1/job/" + std::to_string(job_id);
  std::string result = "done";
  if (systemd.real_sshfs) {
    if (arguments.empty()) {
      result = "failed";
      std::lock_guard lock(systemd.mutex);
      systemd.failure = "transient ExecStart has no arguments";
    } else if (!unmount) {
      const std::string target = arguments.back();
      const pid_t child = spawn_command(executable, arguments);
      if (child <= 0 ||
          !wait_for_mountinfo(target, true, std::chrono::seconds(10))) {
        if (child > 0) {
          (void)kill(child, SIGTERM);
          int status = 0;
          (void)waitpid(child, &status, 0);
        }
        result = "failed";
        std::lock_guard lock(systemd.mutex);
        systemd.failure = "real SSHFS command did not create its mount";
        systemd.unit_states.insert_or_assign(unit_path, "failed");
      } else if (!write_mountinfo(systemd.mountinfo_path, target)) {
        (void)kill(child, SIGTERM);
        int status = 0;
        (void)waitpid(child, &status, 0);
        result = "failed";
        std::lock_guard lock(systemd.mutex);
        systemd.failure = "could not publish real SSHFS mount fixture";
        systemd.unit_states.insert_or_assign(unit_path, "failed");
      } else {
        const pid_t probe = spawn_command(readiness_executable,
                                          readiness_arguments);
        const ChildExit probe_result = wait_for_success_or_timeout(
            probe, std::chrono::seconds(20));
        if (probe_result != ChildExit::success) {
          if (probe_result == ChildExit::timeout && probe > 0) {
            (void)kill(probe, SIGTERM);
            int status = 0;
            (void)waitpid(probe, &status, 0);
          }
          (void)kill(child, SIGTERM);
          int status = 0;
          (void)waitpid(child, &status, 0);
          (void)write_mountinfo(systemd.mountinfo_path, {});
          result = "failed";
          {
            std::lock_guard lock(systemd.mutex);
            systemd.failure = "SFTP mount readiness probe did not complete";
            systemd.unit_states.insert_or_assign(unit_path, "failed");
          }
          const int emit_result = sd_bus_emit_signal(
              systemd.bus, kSystemdPath, kSystemdInterface, "JobRemoved",
              "uoss", job_id, job_path.c_str(), unit_name,
              result.c_str());
          if (emit_result < 0)
            return emit_result;
          return sd_bus_reply_method_return(call, "o", job_path.c_str());
        }
        std::lock_guard lock(systemd.mutex);
        systemd.real_mount_path = target;
        systemd.sshfs_pid = child;
        systemd.unit_states.insert_or_assign(unit_path, "active");
      }
    } else {
      const std::string target = arguments.back();
      const pid_t child = spawn_command(executable, arguments);
      const bool command_succeeded =
          child > 0 && wait_for_exit(child, std::chrono::seconds(10));
      const bool mount_gone =
          command_succeeded &&
          wait_for_mountinfo(target, false, std::chrono::seconds(10));
      if (!command_succeeded || !mount_gone ||
          !write_mountinfo(systemd.mountinfo_path, {})) {
        result = "failed";
        std::lock_guard lock(systemd.mutex);
        systemd.failure = "real SSHFS unmount command did not clear mount";
      } else {
        pid_t sshfs_pid = -1;
        {
          std::lock_guard lock(systemd.mutex);
          sshfs_pid = std::exchange(systemd.sshfs_pid, -1);
          systemd.real_mount_path.clear();
        }
        if (sshfs_pid > 0 &&
            !wait_for_exit(sshfs_pid, std::chrono::seconds(5))) {
          result = "failed";
          std::lock_guard lock(systemd.mutex);
          systemd.failure = "SSHFS did not exit after normal unmount";
        }
      }
    }
  } else if (unmount) {
    bool clear_mount = false;
    {
      std::lock_guard lock(systemd.mutex);
      result = std::exchange(systemd.next_unmount_result, "done");
      clear_mount =
          std::exchange(systemd.clear_mount_on_next_unmount, false);
    }
    if (clear_mount && !write_mountinfo(systemd.mountinfo_path, {})) {
      std::lock_guard lock(systemd.mutex);
      systemd.failure = "could not clear synthetic mountinfo";
    }
  }

  /* Emit before the method reply to exercise the daemon's early-job path. */
  const int emit_result = sd_bus_emit_signal(
      systemd.bus, kSystemdPath, kSystemdInterface, "JobRemoved", "uoss",
      job_id, job_path.c_str(), unit_name, result.c_str());
  if (emit_result < 0) {
    std::lock_guard lock(systemd.mutex);
    systemd.failure = "could not emit StartTransientUnit JobRemoved";
    return emit_result;
  }
  return sd_bus_reply_method_return(call, "o", job_path.c_str());
}

int get_unit_active_state(sd_bus *, const char *path, const char *,
                          const char *, sd_bus_message *reply, void *userdata,
                          sd_bus_error *) {
  auto &systemd = *static_cast<FakeSystemd *>(userdata);
  std::lock_guard lock(systemd.mutex);
  const auto found = systemd.unit_states.find(path);
  if (found == systemd.unit_states.end())
    return -ENOENT;
  return sd_bus_message_append(reply, "s", found->second.c_str());
}

const sd_bus_vtable kFakeUnitVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_PROPERTY("ActiveState", "s", get_unit_active_state, 0,
                    SD_BUS_VTABLE_PROPERTY_CONST),
    SD_BUS_VTABLE_END,
};

int stop_unit(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &systemd = *static_cast<FakeSystemd *>(userdata);
  const char *unit_name = nullptr;
  const char *mode = nullptr;
  if (sd_bus_message_read(call, "ss", &unit_name, &mode) <= 0 ||
      unit_name == nullptr || mode == nullptr)
    return sd_bus_reply_method_errorf(
        call, "org.freedesktop.systemd1.InvalidArgs", "missing unit or mode");
  uint32_t job_id = 0;
  {
    std::lock_guard lock(systemd.mutex);
    ++systemd.stop_calls;
    systemd.stopped_units.emplace_back(unit_name);
    job_id = systemd.next_job_id++;
  }
  const std::string job_path =
      "/org/freedesktop/systemd1/job/" + std::to_string(job_id);
  emit_job_removed(systemd, job_id, job_path, unit_name, "done");
  return sd_bus_reply_method_return(call, "o", job_path.c_str());
}

const sd_bus_vtable kSystemdVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD("StartTransientUnit", "ssa(sv)a(sa(sv))", "o",
                  start_transient_unit, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("StopUnit", "ss", "o", stop_unit,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_VTABLE_END,
};

bool start_fake_systemd(FakeSystemd &systemd,
                        const std::string &mountinfo_path) {
  systemd.mountinfo_path = mountinfo_path;
  if (sd_bus_open_user(&systemd.bus) < 0) return false;
  if (sd_bus_add_object_vtable(systemd.bus, &systemd.object_slot,
                               kSystemdPath, kSystemdInterface,
                               kSystemdVtable, &systemd) < 0)
    return false;
  if (sd_bus_add_fallback_vtable(
          systemd.bus, &systemd.unit_fallback_slot,
          "/org/freedesktop/systemd1/unit", "org.freedesktop.systemd1.Unit",
          kFakeUnitVtable, nullptr, &systemd) < 0)
    return false;
  if (sd_bus_request_name(systemd.bus, kSystemdName, 0) < 0) return false;
  systemd.worker = std::thread([&systemd] {
    while (!systemd.stopping.load()) {
      for (;;) {
        const int result = sd_bus_process(systemd.bus, nullptr);
        if (result <= 0) break;
      }
      (void)sd_bus_wait(systemd.bus, 10'000U);
    }
  });
  return true;
}

void stop_fake_systemd(FakeSystemd &systemd) {
  pid_t sshfs_pid = -1;
  std::string mount_path;
  {
    std::lock_guard lock(systemd.mutex);
    sshfs_pid = std::exchange(systemd.sshfs_pid, -1);
    mount_path = systemd.real_mount_path;
    systemd.real_mount_path.clear();
  }
  if (sshfs_pid > 0) {
    if (!mount_path.empty()) {
      const pid_t unmount_pid = spawn_command(
          systemd.real_fusermount_path,
          {systemd.real_fusermount_path, "-u", mount_path});
      if (unmount_pid > 0)
        (void)wait_for_exit(unmount_pid, std::chrono::seconds(10));
    }
    if (!wait_for_exit(sshfs_pid, std::chrono::seconds(5))) {
      (void)kill(sshfs_pid, SIGTERM);
      int status = 0;
      (void)waitpid(sshfs_pid, &status, 0);
    }
    if (systemd.real_sshfs)
      (void)write_mountinfo(systemd.mountinfo_path, {});
  }
  systemd.stopping.store(true);
  if (systemd.worker.joinable()) systemd.worker.join();
  systemd.unit_fallback_slot = sd_bus_slot_unref(systemd.unit_fallback_slot);
  systemd.object_slot = sd_bus_slot_unref(systemd.object_slot);
  systemd.bus = sd_bus_flush_close_unref(systemd.bus);
}

FakeSystemd::~FakeSystemd() { stop_fake_systemd(*this); }

bool start_service_process(const char *executable,
                           const std::string &runtime_directory,
                           const std::string &mountinfo_path, pid_t *output,
                           const char *sshfs_path = kSshfsPath,
                           const char *fusermount_path = kFusermountPath) {
  if (output == nullptr) return false;
  const pid_t child = fork();
  if (child < 0) return false;
  if (child == 0) {
    execl(executable, executable, "--service", runtime_directory.c_str(),
          sshfs_path, fusermount_path, mountinfo_path.c_str(), nullptr);
    _exit(127);
  }
  *output = child;
  return true;
}

bool stop_service_process(pid_t child) {
  if (child <= 0) return false;
  if (kill(child, SIGTERM) < 0 && errno != ESRCH) return false;
  int status = 0;
  while (waitpid(child, &status, 0) < 0) {
    if (errno == EINTR) continue;
    return false;
  }
  return WIFEXITED(status) && WEXITSTATUS(status) == 0;
}

struct ServiceProcess {
  pid_t pid = -1;

  ~ServiceProcess() {
    if (pid <= 0) return;
    (void)kill(pid, SIGTERM);
    int status = 0;
    while (waitpid(pid, &status, 0) < 0 && errno == EINTR) {
    }
  }

  bool stop() {
    if (pid <= 0) return false;
    const bool result = stop_service_process(pid);
    pid = -1;
    return result;
  }
};

struct BusOwner {
  sd_bus *bus = nullptr;
  ~BusOwner() { bus = sd_bus_flush_close_unref(bus); }
};

int call_method(sd_bus *bus, const char *method, const char *signature,
                sd_bus_message **reply, ...) {
  va_list arguments;
  va_start(arguments, reply);
  const int result = sd_bus_call_methodv(
      bus, kNetworkName, kNetworkPath, kNetworkInterface, method, nullptr,
      reply, signature, arguments);
  va_end(arguments);
  return result;
}

bool wait_for_service(sd_bus *bus) {
  const auto deadline = std::chrono::steady_clock::now() +
                        std::chrono::seconds(4);
  while (std::chrono::steady_clock::now() < deadline) {
    sd_bus_message *reply = nullptr;
    const int result = sd_bus_call_method(
        bus, "org.freedesktop.DBus", "/org/freedesktop/DBus",
        "org.freedesktop.DBus", "NameHasOwner", nullptr, &reply, "s",
        kNetworkName);
    int owned = 0;
    const bool has_owner = result >= 0 &&
                           sd_bus_message_read(reply, "b", &owned) > 0 &&
                           owned != 0;
    sd_bus_message_unref(reply);
    if (has_owner) return true;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool connect_sftp(sd_bus *bus, std::string *operation_id,
                  const char *host = "files.example",
                  const char *username = "alex", const char *remote = "/docs",
                  uint16_t port = 22) {
  sd_bus_message *reply = nullptr;
  const int result = call_method(bus, "ConnectSftp", "ssqs", &reply,
                                 host, username, port, remote);
  if (result < 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  const char *id = nullptr;
  const int read_result = sd_bus_message_read(reply, "s", &id);
  const bool valid = read_result > 0 && id != nullptr;
  if (valid) *operation_id = id;
  sd_bus_message_unref(reply);
  return valid;
}

bool get_operation(sd_bus *bus, const std::string &id, Operation *output) {
  if (output == nullptr) return false;
  sd_bus_message *reply = nullptr;
  const int result = call_method(bus, "GetOperation", "s", &reply, id.c_str());
  if (result < 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  const char *mount_id = nullptr;
  const char *mount_path = nullptr;
  const int read_result = sd_bus_message_read(
      reply, "uuuss", &output->kind, &output->state, &output->error, &mount_id,
      &mount_path);
  if (read_result > 0 && mount_id != nullptr && mount_path != nullptr) {
    output->mount_id = mount_id;
    output->mount_path = mount_path;
  }
  const bool valid = read_result > 0 && mount_id != nullptr &&
                     mount_path != nullptr;
  sd_bus_message_unref(reply);
  return valid;
}

bool wait_for_operation(sd_bus *bus, const std::string &id,
                        uint32_t expected_state, uint32_t expected_error,
                        Operation *output,
                        std::chrono::seconds timeout = std::chrono::seconds(4)) {
  const auto deadline = std::chrono::steady_clock::now() +
                        timeout;
  while (std::chrono::steady_clock::now() < deadline) {
    Operation operation;
    if (get_operation(bus, id, &operation)) {
      if (output != nullptr) *output = operation;
      if (operation.state == expected_state &&
          operation.error == expected_error) {
        return true;
      }
      if (operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED ||
          operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_CANCELLED ||
          operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED ||
          operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_INDETERMINATE)
        return false;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  }
  return false;
}

bool get_mounts(sd_bus *bus, std::vector<NetworkMount> *output) {
  if (output == nullptr) return false;
  output->clear();
  sd_bus_message *reply = nullptr;
  const int result = call_method(bus, "GetMounts", "", &reply);
  if (result < 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  uint64_t revision = 0;
  int read_result = sd_bus_message_read(reply, "t", &revision);
  if (read_result <= 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  (void)revision;
  read_result = sd_bus_message_enter_container(reply, SD_BUS_TYPE_ARRAY,
                                               "(sssss)");
  if (read_result <= 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  for (;;) {
    read_result = sd_bus_message_enter_container(reply, SD_BUS_TYPE_STRUCT,
                                                 "sssss");
    if (read_result < 0) break;
    if (read_result == 0) break;
    const char *id = nullptr;
    const char *path = nullptr;
    const char *host = nullptr;
    const char *username = nullptr;
    const char *remote_path = nullptr;
    read_result = sd_bus_message_read(reply, "sssss", &id, &path, &host,
                                      &username, &remote_path);
    if (read_result <= 0 || id == nullptr || path == nullptr || host == nullptr ||
        username == nullptr || remote_path == nullptr)
      break;
    output->push_back({id, path, host, username, remote_path});
    read_result = sd_bus_message_exit_container(reply);
    if (read_result < 0) break;
  }
  if (read_result >= 0)
    read_result = sd_bus_message_exit_container(reply);
  sd_bus_message_unref(reply);
  return read_result >= 0;
}

bool request_disconnect(sd_bus *bus, const std::string &mount_id,
                        std::string *operation_id) {
  sd_bus_message *reply = nullptr;
  const int result = call_method(bus, "DisconnectSftp", "s", &reply,
                                 mount_id.c_str());
  if (result < 0) {
    sd_bus_message_unref(reply);
    return false;
  }
  const char *id = nullptr;
  const int read_result = sd_bus_message_read(reply, "s", &id);
  const bool valid = read_result > 0 && id != nullptr;
  if (valid) *operation_id = id;
  sd_bus_message_unref(reply);
  return valid;
}

bool cancel_operation(sd_bus *bus, const std::string &id) {
  sd_bus_message *reply = nullptr;
  const int result = call_method(bus, "CancelOperation", "s", &reply,
                                 id.c_str());
  sd_bus_message_unref(reply);
  return result >= 0;
}

bool run_service_test(const char *executable) {
  char runtime_template[] = "/tmp/plainroot-network-test-XXXXXX";
  char *runtime_name = mkdtemp(runtime_template);
  CHECK(runtime_name != nullptr);
  const std::string runtime_directory(runtime_name);
  const std::string mountinfo_path = runtime_directory + "/mountinfo";
  const char *previous_ssh_auth_socket = std::getenv("SSH_AUTH_SOCK");
  EnvironmentRestore restore_ssh_auth_socket{
      "SSH_AUTH_SOCK",
      previous_ssh_auth_socket == nullptr ? "" : previous_ssh_auth_socket,
      previous_ssh_auth_socket != nullptr};
  const std::string test_ssh_auth_socket = runtime_directory + "/agent.sock";
  UnixSocketListener agent_socket;
  CHECK(agent_socket.listen_at(test_ssh_auth_socket));
  CHECK(setenv("SSH_AUTH_SOCK", test_ssh_auth_socket.c_str(), 1) == 0);
  struct RuntimeCleanup {
    const std::string &path;
    ~RuntimeCleanup() { std::filesystem::remove_all(path); }
  } runtime_cleanup{runtime_directory};
  CHECK(chmod(runtime_directory.c_str(), 0700) == 0);
  CHECK(write_mountinfo(mountinfo_path, {}));

  FakeSystemd systemd;
  systemd.expected_ssh_auth_socket = test_ssh_auth_socket;
  CHECK(start_fake_systemd(systemd, mountinfo_path));

  BusOwner client_bus;
  CHECK(sd_bus_open_user(&client_bus.bus) >= 0);
  ServiceProcess service_process;
  CHECK(start_service_process(executable, runtime_directory, mountinfo_path,
                              &service_process.pid));
  CHECK(wait_for_service(client_bus.bus));

  std::string connect_id;
  CHECK(connect_sftp(client_bus.bus, &connect_id));
  Operation operation;
  CHECK(get_operation(client_bus.bus, connect_id, &operation));
  CHECK(operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING);
  CHECK(operation.mount_id.size() == 32U && !operation.mount_path.empty());
  CHECK(write_mountinfo(mountinfo_path, operation.mount_path));
  CHECK(wait_for_operation(
      client_bus.bus, connect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, &operation));
  std::vector<NetworkMount> mounts;
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.size() == 1U && mounts[0].id == operation.mount_id &&
        mounts[0].path == operation.mount_path &&
        mounts[0].host == "files.example" && mounts[0].username == "alex" &&
        mounts[0].remote_path == "/docs");
  /* A live remote root can have ordinary remote permissions. Startup must
   * identify the FUSE mount before inspecting this covered mountpoint. */
  CHECK(chmod(operation.mount_path.c_str(), 0755) == 0);
  CHECK(service_process.stop());

  CHECK(start_service_process(executable, runtime_directory, mountinfo_path,
                              &service_process.pid));
  CHECK(wait_for_service(client_bus.bus));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.size() == 1U && mounts[0].id == operation.mount_id &&
        mounts[0].path == operation.mount_path);

  {
    std::lock_guard lock(systemd.mutex);
    systemd.next_unmount_result = "failed";
    systemd.clear_mount_on_next_unmount = false;
  }
  std::string unmount_id;
  CHECK(request_disconnect(client_bus.bus, operation.mount_id, &unmount_id));
  CHECK(wait_for_operation(
      client_bus.bus, unmount_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_UNMOUNT_FAILED, nullptr));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.size() == 1U && mounts[0].id == operation.mount_id);

  {
    std::lock_guard lock(systemd.mutex);
    systemd.next_unmount_result = "done";
    systemd.clear_mount_on_next_unmount = true;
  }
  CHECK(request_disconnect(client_bus.bus, operation.mount_id, &unmount_id));
  CHECK(wait_for_operation(
      client_bus.bus, unmount_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, nullptr));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.empty());

  // SSH agents commonly leave their socket pathname behind when they exit.
  // A stale path must not be forwarded to sshfs as a usable agent.
  CHECK(agent_socket.stop_listening());
  {
    std::lock_guard lock(systemd.mutex);
    systemd.expected_ssh_auth_socket.clear();
  }

  std::string lost_connect_id;
  CHECK(connect_sftp(client_bus.bus, &lost_connect_id));
  Operation lost_operation;
  CHECK(get_operation(client_bus.bus, lost_connect_id, &lost_operation));
  CHECK(lost_operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING);
  CHECK(write_mountinfo(mountinfo_path, lost_operation.mount_path));
  CHECK(wait_for_operation(
      client_bus.bus, lost_connect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, &lost_operation));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.size() == 1U && mounts[0].id == lost_operation.mount_id);

  CHECK(write_mountinfo(mountinfo_path, {}));
  const auto loss_deadline = std::chrono::steady_clock::now() +
                             std::chrono::seconds(3);
  do {
    CHECK(get_mounts(client_bus.bus, &mounts));
    if (mounts.empty()) break;
    std::this_thread::sleep_for(std::chrono::milliseconds(20));
  } while (std::chrono::steady_clock::now() < loss_deadline);
  CHECK(mounts.empty());
  CHECK(!std::filesystem::exists(lost_operation.mount_path));

  std::string cancelled_connect_id;
  CHECK(connect_sftp(client_bus.bus, &cancelled_connect_id));
  CHECK(get_operation(client_bus.bus, cancelled_connect_id, &operation));
  CHECK(operation.state == PLAINROOT_STORAGE_NETWORK_OPERATION_CONNECTING);
  CHECK(cancel_operation(client_bus.bus, cancelled_connect_id));
  CHECK(wait_for_operation(
      client_bus.bus, cancelled_connect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_CANCELLED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_CANCELLED, nullptr));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.empty());

  {
    std::lock_guard lock(systemd.mutex);
    systemd.next_connect_state = "failed";
  }
  std::string exited_connect_id;
  const auto exited_connect_start = std::chrono::steady_clock::now();
  CHECK(connect_sftp(client_bus.bus, &exited_connect_id));
  CHECK(wait_for_operation(
      client_bus.bus, exited_connect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_FAILED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_MOUNT_FAILED,
      &operation));
  CHECK(std::chrono::steady_clock::now() - exited_connect_start <
        std::chrono::seconds(2));
  CHECK(!operation.mount_path.empty());
  CHECK(!std::filesystem::exists(operation.mount_path));
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.empty());

  {
    std::lock_guard lock(systemd.mutex);
    CHECK(systemd.failure.empty());
    CHECK(systemd.start_calls >= 5U && systemd.stop_calls >= 2U);
    for (const auto &unit : systemd.started_units)
      CHECK(unit.starts_with("plainroot-sftp-"));
    for (const auto &unit : systemd.stopped_units)
      CHECK(unit.starts_with("plainroot-sftp-"));
  }

  CHECK(service_process.stop());
  return true;
}

bool run_real_sshfs_service_test(const char *executable,
                                const char *sshfs_wrapper,
                                const char *fusermount_path,
                                const char *host, const char *username,
                                uint16_t port,
                                bool simulate_link_loss) {
  if (sshfs_wrapper == nullptr || sshfs_wrapper[0] != '/' ||
      fusermount_path == nullptr || fusermount_path[0] != '/' ||
      host == nullptr || host[0] == '\0' || username == nullptr ||
      username[0] == '\0')
    return false;
  char runtime_template[] = "/tmp/plainroot-network-live-test-XXXXXX";
  char *runtime_name = mkdtemp(runtime_template);
  CHECK(runtime_name != nullptr);
  const std::string runtime_directory(runtime_name);
  const std::string mountinfo_path = runtime_directory + "/mountinfo";
  struct RuntimeCleanup {
    const std::string &path;
    ~RuntimeCleanup() { std::filesystem::remove_all(path); }
  } runtime_cleanup{runtime_directory};
  CHECK(chmod(runtime_directory.c_str(), 0700) == 0);
  CHECK(write_mountinfo(mountinfo_path, {}));

  FakeSystemd systemd;
  systemd.real_sshfs = true;
  const char *ssh_auth_socket = std::getenv("SSH_AUTH_SOCK");
  if (ssh_auth_socket != nullptr && ssh_auth_socket[0] == '/' &&
      std::strlen(ssh_auth_socket) < 4096U &&
      is_usable_agent_socket_for_current_user(ssh_auth_socket))
    systemd.expected_ssh_auth_socket = ssh_auth_socket;
  systemd.real_fusermount_path = fusermount_path;
  CHECK(start_fake_systemd(systemd, mountinfo_path));

  BusOwner client_bus;
  CHECK(sd_bus_open_user(&client_bus.bus) >= 0);
  ServiceProcess service_process;
  CHECK(start_service_process(executable, runtime_directory, mountinfo_path,
                              &service_process.pid, sshfs_wrapper,
                              fusermount_path));
  CHECK(wait_for_service(client_bus.bus));

  std::string connect_id;
  CHECK(connect_sftp(client_bus.bus, &connect_id, host, username,
                     "/etc", port));
  Operation operation;
  const bool connected = wait_for_operation(
      client_bus.bus, connect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, &operation,
      std::chrono::seconds(25));
  if (!connected) {
    std::string systemd_failure;
    {
      std::lock_guard lock(systemd.mutex);
      systemd_failure = systemd.failure;
    }
    std::fprintf(stderr,
                 "Networkd SSHFS connect ended with state=%u error=%u; "
                 "fake systemd: %s\n",
                 operation.state, operation.error,
                 systemd_failure.empty() ? "no failure detail"
                                         : systemd_failure.c_str());
  }
  CHECK(connected);
  CHECK(!operation.mount_id.empty() && !operation.mount_path.empty());

  std::vector<NetworkMount> mounts;
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.size() == 1U && mounts[0].id == operation.mount_id &&
        mounts[0].path == operation.mount_path &&
        mounts[0].host == host && mounts[0].username == username &&
        mounts[0].remote_path == "/etc");
  {
    std::ifstream os_release(operation.mount_path + "/os-release");
    const std::string contents((std::istreambuf_iterator<char>(os_release)),
                               std::istreambuf_iterator<char>());
    CHECK(os_release.good() || os_release.eof());
    CHECK(contents.find("NAME=") != std::string::npos);
  }

  if (simulate_link_loss) {
    CHECK(set_test_link(false));
    struct LinkRestore {
      ~LinkRestore() { (void)set_test_link(true); }
    } restore_link;

    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    const std::string outage_path = operation.mount_path + "/hostname";
    const std::vector<std::string> outage_read_command{
        "/bin/sh", "-c", "/usr/bin/cat -- \"$1\" >/dev/null",
        "plainroot-link-outage-read", outage_path};
    const pid_t outage_reader =
        spawn_command("/bin/sh", outage_read_command);
    CHECK(outage_reader > 0);
    std::this_thread::sleep_for(std::chrono::milliseconds(700));
    CHECK(set_test_link(true));

    const ChildExit outage_result = wait_for_success_or_timeout(
        outage_reader, std::chrono::seconds(20));
    if (outage_result == ChildExit::timeout) {
      (void)kill(outage_reader, SIGTERM);
      int status = 0;
      (void)waitpid(outage_reader, &status, 0);
    }
    CHECK(outage_result != ChildExit::timeout);

    const std::string recovery_path = operation.mount_path + "/issue";
    const std::vector<std::string> recovery_read_command{
        "/bin/sh", "-c", "/usr/bin/cat -- \"$1\" >/dev/null",
        "plainroot-link-recovery-read", recovery_path};
    const pid_t recovery_reader =
        spawn_command("/bin/sh", recovery_read_command);
    CHECK(recovery_reader > 0);
    const ChildExit recovery_result = wait_for_success_or_timeout(
        recovery_reader, std::chrono::seconds(30));
    if (recovery_result == ChildExit::timeout) {
      (void)kill(recovery_reader, SIGTERM);
      int status = 0;
      (void)waitpid(recovery_reader, &status, 0);
    }
    CHECK(recovery_result == ChildExit::success);
    CHECK(get_mounts(client_bus.bus, &mounts));
    CHECK(mounts.size() == 1U && mounts[0].id == operation.mount_id &&
          mounts[0].path == operation.mount_path);
    std::fprintf(stderr,
                 "PASS: SSHFS remained mounted through a private veth "
                 "link outage and served a new file after link recovery\n");
  }

  std::string disconnect_id;
  CHECK(request_disconnect(client_bus.bus, operation.mount_id, &disconnect_id));
  Operation disconnect_operation;
  const bool disconnected = wait_for_operation(
      client_bus.bus, disconnect_id,
      PLAINROOT_STORAGE_NETWORK_OPERATION_SUCCEEDED,
      PLAINROOT_STORAGE_NETWORK_OPERATION_ERROR_NONE, &disconnect_operation,
      std::chrono::seconds(15));
  if (!disconnected)
    std::fprintf(stderr,
                 "Networkd SSHFS disconnect ended with state=%u error=%u\n",
                 disconnect_operation.state, disconnect_operation.error);
  CHECK(disconnected);
  CHECK(get_mounts(client_bus.bus, &mounts));
  CHECK(mounts.empty());
  CHECK(!mountinfo_contains(operation.mount_path));
  CHECK(service_process.stop());
  {
    std::lock_guard lock(systemd.mutex);
    CHECK(systemd.failure.empty());
    CHECK(systemd.start_calls == 2U && systemd.stop_calls == 1U);
  }
  std::fprintf(stderr,
               "PASS: Networkd connected, read /etc/os-release through SSHFS, "
               "and disconnected (transient unit commands exercised by fake "
               "systemd)\n");
  return true;
}

int run_service_child(int argc, char **argv) {
  if (argc != 6) return 2;
  plainroot_network_service service{};
  const int result = plainroot_network_service_start_for_test(
      &service, argv[2], argv[3], argv[4], argv[5]);
  if (result < 0) {
    plainroot_network_service_stop(&service);
    return 3;
  }
  const int run_result = plainroot_network_service_run(&service);
  plainroot_network_service_stop(&service);
  return run_result < 0 ? 4 : 0;
}

} // namespace

int main(int argc, char **argv) {
  if (argc >= 2 && std::strcmp(argv[1], "--service") == 0)
    return run_service_child(argc, argv);
  if (argc == 5 && std::strcmp(argv[1], "--real-sshfs") == 0)
    return run_real_sshfs_service_test(argv[0], argv[2], argv[3], "localhost",
                                       argv[4], 22, false)
               ? 0
               : 1;
  if (argc == 7 &&
      std::strcmp(argv[1], "--real-sshfs-link-loss") == 0) {
    char *port_end = nullptr;
    const unsigned long port_value = std::strtoul(argv[5], &port_end, 10);
    if (port_end == argv[5] || *port_end != '\0' || port_value == 0UL ||
        port_value > 65535UL)
      return 2;
    return run_real_sshfs_service_test(
               argv[0], argv[2], argv[3], argv[6], argv[4],
               static_cast<uint16_t>(port_value), true)
               ? 0
               : 1;
  }
  if (argc != 1) return 2;
  if (geteuid() == 0U) {
    std::fprintf(stderr,
                 "SKIP: plainroot-networkd refuses to run as root\n");
    return 77;
  }
  return run_service_test(argv[0]) ? 0 : 1;
}
