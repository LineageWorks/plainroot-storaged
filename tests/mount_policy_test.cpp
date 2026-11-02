#include "mount_policy.hpp"

#include <plainroot/storage/storage.h>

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

using plainroot::storaged::detail::make_mount_plan;
using plainroot::storaged::detail::MountPlan;
using plainroot::storaged::detail::MountPlanError;
using plainroot::storaged::detail::MountPolicyBlockDevice;
using plainroot::storaged::detail::MountPolicyMount;
using plainroot::storaged::detail::MountPolicySnapshot;
using plainroot::storaged::detail::MountPolicyVolume;

MountPolicySnapshot vfat_snapshot() {
  MountPolicySnapshot snapshot;
  snapshot.volumes.push_back({"V-1", "B-1", "vfat", 0});
  snapshot.block_devices.push_back(
      {"B-1", "/dev/sdb1", PLAINROOT_STORAGE_BLOCK_PARTITION, 8, 17});
  return snapshot;
}

} // namespace

int main() {
  auto snapshot = vfat_snapshot();
  MountPlan plan;

  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::none);
  CHECK(plan.source == "/dev/sdb1");
  CHECK(plan.filesystem_type == "vfat");
  CHECK(plan.target == "/run/media/plainroot/u1000/v562d31");
  CHECK(plan.unit_name == "run-media-plainroot-u1000-v562d31.mount");
  CHECK(plan.options ==
        "nosuid,nodev,uid=1000,gid=1000,fmask=0177,dmask=0077");
  CHECK(!plan.read_only);
  CHECK(make_mount_plan(snapshot, "V-404", 1000, 1000, false, &plan) ==
        MountPlanError::volume_not_found);

  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, true, &plan) ==
        MountPlanError::none);
  CHECK(plan.read_only);
  CHECK(plan.options.ends_with(",ro"));

  snapshot.flags = PLAINROOT_STORAGE_SNAPSHOT_PARTIAL;
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::partial_snapshot);
  snapshot.flags = 0;

  snapshot.mounts.push_back({"/mnt/existing", 8, 17});
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::already_mounted);
  snapshot.mounts.clear();

  snapshot.volumes[0].filesystem_type = "cifs";
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::unsupported_filesystem);
  snapshot.volumes[0].filesystem_type = "vfat";

  snapshot.volumes.push_back(snapshot.volumes[0]);
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::invalid_argument);
  snapshot.volumes.pop_back();

  snapshot.block_devices[0].device_node = "/dev/sdb1/../../etc/passwd";
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::invalid_source);
  snapshot.block_devices[0].device_node = "/dev/sdb1";

  snapshot.block_devices[0].flags |= PLAINROOT_STORAGE_BLOCK_READ_ONLY;
  CHECK(make_mount_plan(snapshot, "V-1", 1000, 1000, false, &plan) ==
        MountPlanError::none);
  CHECK(plan.read_only);
  CHECK(plan.options.ends_with(",ro"));

  snapshot.volumes.push_back({"V-2", "B-2", "iso9660", 0});
  snapshot.block_devices.push_back(
      {"B-2", "/dev/sr0", 0, 11, 0});
  CHECK(make_mount_plan(snapshot, "V-2", 1000, 1000, false, &plan) ==
        MountPlanError::none);
  CHECK(plan.read_only);
  CHECK(plan.options == "nosuid,nodev,ro");

  snapshot.volumes.push_back({"V-3", "B-3", "ext4", 0});
  snapshot.block_devices.push_back(
      {"B-3", "/dev/sdc1", 0, 8, 33});
  CHECK(make_mount_plan(snapshot, "V-3", 1000, 1000, false, &plan) ==
        MountPlanError::none);
  CHECK(!plan.read_only);
  CHECK(plan.options == "nosuid,nodev");

  std::puts("plainroot-storaged mount policy: passed");
  return 0;
}
