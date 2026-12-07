#pragma once

#include <systemd/sd-bus.h>

#include <plainroot/storage/storage.h>

struct plainroot_storaged_operation_manager;

struct plainroot_storaged_service {
  sd_bus *bus = nullptr;
  sd_bus_slot *object_slot = nullptr;
  plainroot_storage_catalog *catalog = nullptr;
  plainroot_storaged_operation_manager *operations = nullptr;
  int catalog_fd = -1;
  int signal_fd = -1;
};

int plainroot_storaged_service_start(plainroot_storaged_service *service,
                                     bool session_bus);
int plainroot_storaged_service_run(plainroot_storaged_service *service);
void plainroot_storaged_service_stop(plainroot_storaged_service *service);
