#include "sftp_mount_policy.hpp"

#include <algorithm>
#include <string>
#include <utility>

namespace plainroot::storaged::detail {
namespace {

constexpr size_t kMaximumHostLength = 255;
constexpr size_t kMaximumUsernameLength = 64;
constexpr size_t kMaximumRemotePathLength = 4096;
constexpr size_t kMountIdLength = 32;

bool is_ascii_alphanumeric(char value) {
  return (value >= 'a' && value <= 'z') ||
         (value >= 'A' && value <= 'Z') || (value >= '0' && value <= '9');
}

bool valid_host(std::string_view host) {
  if (host.empty() || host.size() > kMaximumHostLength || host.front() == '-')
    return false;

  if (host.front() == '[') {
    if (host.size() < 4U || host.back() != ']')
      return false;
    const auto address = host.substr(1U, host.size() - 2U);
    if (address.find(':') == std::string_view::npos)
      return false;
    return std::all_of(address.begin(), address.end(), [](char value) {
      return is_ascii_alphanumeric(value) || value == ':' || value == '.' ||
             value == '%';
    });
  }

  if (host.front() == '.' || host.back() == '.' || host.find("..") !=
                                                       std::string_view::npos)
    return false;
  return std::all_of(host.begin(), host.end(), [](char value) {
    return is_ascii_alphanumeric(value) || value == '.' || value == '-' ||
           value == '_';
  });
}

bool valid_username(std::string_view username) {
  if (username.empty())
    return true;
  if (username.size() > kMaximumUsernameLength || username.front() == '-')
    return false;
  return std::all_of(username.begin(), username.end(), [](char value) {
    return is_ascii_alphanumeric(value) || value == '.' || value == '_' ||
           value == '-';
  });
}

bool valid_remote_path(std::string_view path) {
  if (path.size() > kMaximumRemotePathLength ||
      (!path.empty() && path.front() != '/'))
    return false;
  return std::none_of(path.begin(), path.end(), [](unsigned char value) {
    return value < 0x20U || value == 0x7fU;
  });
}

bool valid_runtime_directory(std::string_view path) {
  if (path.size() < 2U || path.size() > 4096U || path.front() != '/' ||
      path.back() == '/' || path.find('\0') != std::string_view::npos)
    return false;

  size_t component_start = 1U;
  while (component_start <= path.size()) {
    const size_t separator = path.find('/', component_start);
    const size_t component_end = separator == std::string_view::npos
                                     ? path.size()
                                     : separator;
    const auto component =
        path.substr(component_start, component_end - component_start);
    if (component.empty() || component == "." || component == "..")
      return false;
    if (separator == std::string_view::npos)
      break;
    component_start = separator + 1U;
  }
  return true;
}

bool valid_mount_id(std::string_view mount_id) {
  return mount_id.size() == kMountIdLength &&
         std::all_of(mount_id.begin(), mount_id.end(), [](char value) {
           return (value >= '0' && value <= '9') ||
                  (value >= 'a' && value <= 'f');
         });
}

} // namespace

SftpMountPlanError make_sftp_mount_plan(const SftpEndpoint &endpoint,
                                       uint32_t caller_uid,
                                       std::string_view runtime_directory,
                                       std::string_view mount_id,
                                       SftpMountPlan *output,
                                       bool allow_root_for_test) {
  if (output == nullptr || (caller_uid == 0U && !allow_root_for_test) ||
      endpoint.port == 0U ||
      !valid_host(endpoint.host) || !valid_username(endpoint.username) ||
      !valid_remote_path(endpoint.remote_path) ||
      endpoint.remote_path.find('\0') != std::string::npos)
    return SftpMountPlanError::invalid_argument;
  if (!valid_runtime_directory(runtime_directory))
    return SftpMountPlanError::invalid_runtime_directory;
  if (!valid_mount_id(mount_id))
    return SftpMountPlanError::invalid_mount_id;

  SftpMountPlan plan;
  if (!endpoint.username.empty()) {
    plan.remote_spec = endpoint.username;
    plan.remote_spec.push_back('@');
  }
  plan.remote_spec += endpoint.host;
  plan.remote_spec.push_back(':');
  plan.remote_spec += endpoint.remote_path;
  plan.target = std::string(runtime_directory) + "/plainroot/network/" +
                std::string(mount_id);

  plan.arguments = {
      "sshfs",
      "-f",
      "-p",
      std::to_string(endpoint.port),
      "-o",
      "BatchMode=yes",
      "-o",
      "StrictHostKeyChecking=yes",
      "-o",
      "ServerAliveInterval=15",
      "-o",
      "ServerAliveCountMax=3",
      "-o",
      "reconnect",
      plan.remote_spec,
      plan.target,
  };

  *output = std::move(plan);
  return SftpMountPlanError::none;
}

} // namespace plainroot::storaged::detail
