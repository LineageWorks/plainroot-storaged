#pragma once

#include <systemd/sd-bus.h>

#include <plainroot/storage/storage.h>

struct plainroot_storaged_operation_manager;

int plainroot_storaged_operations_create(
    sd_bus *bus, plainroot_storage_catalog *catalog,
    plainroot_storaged_operation_manager **output);
void plainroot_storaged_operations_destroy(
    plainroot_storaged_operation_manager *manager);
void plainroot_storaged_operations_on_snapshot(
    plainroot_storaged_operation_manager *manager,
    const plainroot_storage_snapshot *snapshot);

int plainroot_storaged_operations_mount(sd_bus_message *call, void *userdata,
                                       sd_bus_error *error);
int plainroot_storaged_operations_unmount(sd_bus_message *call, void *userdata,
                                          sd_bus_error *error);
int plainroot_storaged_operations_get(sd_bus_message *call, void *userdata,
                                      sd_bus_error *error);
int plainroot_storaged_operations_cancel(sd_bus_message *call, void *userdata,
                                         sd_bus_error *error);
