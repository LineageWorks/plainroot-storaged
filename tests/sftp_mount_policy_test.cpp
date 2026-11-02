#include "sftp_mount_policy.hpp"

#include <algorithm>
#include <cstdio>
#include <string>

namespace {

#define CHECK(expression)                                                      \
  do {                                                                         \
    if (!(expression)) {                                                       \
      std::fprintf(stderr, "CHECK failed at %s:%d: %s\n", __FILE__, __LINE__, \
                   #expression);                                               \
      return 1;                                                                \
    }                                                                          \
  } while (false)

using plainroot::storaged::detail::make_sftp_mount_plan;
using plainroot::storaged::detail::SftpEndpoint;
using plainroot::storaged::detail::SftpMountPlan;
using plainroot::storaged::detail::SftpMountPlanError;

constexpr char kMountId[] = "0123456789abcdef0123456789abcdef";

} // namespace

int main() {
  SftpEndpoint endpoint{"files.example.test", "alex", "/home/alex/My Files",
                        2222};
  SftpMountPlan plan;

  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::none);
  CHECK(plan.remote_spec == "alex@files.example.test:/home/alex/My Files");
  CHECK(plan.target ==
        "/run/user/1000/plainroot/network/0123456789abcdef0123456789abcdef");
  CHECK(plan.arguments.size() == 16U);
  CHECK(plan.arguments[0] == "sshfs");
  CHECK(plan.arguments[1] == "-f");
  CHECK(plan.arguments[2] == "-p");
  CHECK(plan.arguments[3] == "2222");
  CHECK(plan.arguments[5] == "BatchMode=yes");
  CHECK(plan.arguments[7] == "StrictHostKeyChecking=yes");
  CHECK(plan.arguments[9] == "ServerAliveInterval=15");
  CHECK(plan.arguments[11] == "ServerAliveCountMax=3");
  CHECK(plan.arguments[14] == plan.remote_spec);
  CHECK(plan.arguments[15] == plan.target);
  CHECK(plan.arguments[14].find(' ') != std::string::npos);
  CHECK(std::find(plan.arguments.begin(), plan.arguments.end(), "allow_other") ==
        plan.arguments.end());

  endpoint = {"[2001:db8::1]", "", "", 22};
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::none);
  CHECK(plan.remote_spec == "[2001:db8::1]:");

  const SftpMountPlan previous = plan;
  endpoint.host = "-oProxyCommand=touch /tmp/injected";
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::invalid_argument);
  CHECK(plan.remote_spec == previous.remote_spec);
  CHECK(plan.target == previous.target);

  endpoint = {"example.test", "bad;user", "/", 22};
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::invalid_argument);
  endpoint = {"example.test", "alex", "relative/path", 22};
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::invalid_argument);
  endpoint = {"example.test", "alex", "/", 0};
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::invalid_argument);
  endpoint = {"2001:db8::1", "alex", "/", 22};
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", kMountId,
                             &plan) == SftpMountPlanError::invalid_argument);

  endpoint = {"example.test", "alex", "/", 22};
  CHECK(make_sftp_mount_plan(endpoint, 0, "/run/user/0", kMountId, &plan) ==
        SftpMountPlanError::invalid_argument);
  CHECK(make_sftp_mount_plan(endpoint, 1000, "run/user/1000", kMountId,
                             &plan) ==
        SftpMountPlanError::invalid_runtime_directory);
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/../1000", kMountId,
                             &plan) ==
        SftpMountPlanError::invalid_runtime_directory);
  CHECK(make_sftp_mount_plan(endpoint, 1000, "/run/user/1000", "../etc",
                             &plan) == SftpMountPlanError::invalid_mount_id);

  std::puts("plainroot-storaged SFTP mount policy: passed");
  return 0;
}
