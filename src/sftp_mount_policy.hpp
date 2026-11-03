#pragma once

#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

namespace plainroot::storaged::detail {

enum class SftpMountPlanError {
  none,
  invalid_argument,
  invalid_runtime_directory,
  invalid_mount_id,
};

struct SftpEndpoint {
  std::string host;
  std::string username;
  std::string remote_path;
  uint16_t port = 22;
};

struct SftpMountPlan {
  std::string remote_spec;
  std::string target;
  std::vector<std::string> arguments;
};

/* Builds a non-privileged SSHFS plan for the caller's private runtime
 * directory. The runtime daemon must additionally verify that the directory
 * is owned by caller_uid and is not accessible to other users before use.
 * Endpoint values are non-secret. Arbitrary SSHFS options are never accepted.
 * The root exception is only for the isolated namespace integration test.
 */
SftpMountPlanError make_sftp_mount_plan(const SftpEndpoint &endpoint,
                                       uint32_t caller_uid,
                                       std::string_view runtime_directory,
                                       std::string_view mount_id,
                                       SftpMountPlan *output,
                                       bool allow_root_for_test = false);

} // namespace plainroot::storaged::detail
