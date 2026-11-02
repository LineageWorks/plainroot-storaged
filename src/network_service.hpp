#pragma once

#include <systemd/sd-bus.h>

struct plainroot_network_service_impl;

struct plainroot_network_service {
  sd_bus *bus = nullptr;
  sd_bus *systemd_bus = nullptr;
  sd_bus_slot *object_slot = nullptr;
  sd_bus_slot *job_removed_slot = nullptr;
  plainroot_network_service_impl *impl = nullptr;
};

int plainroot_network_service_start(plainroot_network_service *service);
int plainroot_network_service_run(plainroot_network_service *service);
void plainroot_network_service_stop(plainroot_network_service *service);

#ifdef PLAINROOT_NETWORK_TESTING
int plainroot_network_service_start_for_test(
    plainroot_network_service *service, const char *runtime_directory,
    const char *sshfs_path, const char *fusermount_path,
    const char *mountinfo_path);
#endif
