#include "storage_service.hpp"

#include "storage_operations.hpp"

#include <poll.h>
#include <signal.h>
#include <sys/signalfd.h>
#include <systemd/sd-bus-vtable.h>
#include <unistd.h>

#include <algorithm>
#include <array>
#include <cerrno>
#include <climits>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <string>
#include <time.h>

namespace {

constexpr char kBusName[] = "org.plainroot.Storaged";
constexpr char kObjectPath[] = "/org/plainroot/Storaged";
constexpr char kInterface[] = "org.plainroot.Storaged1";

int reply_storage_error(sd_bus_message *call,
                        plainroot_storage_result_v1 result) {
  const char *name = "org.plainroot.Storaged.Error.Failed";
  if (result == PLAINROOT_STORAGE_NOT_READY)
    name = "org.plainroot.Storaged.Error.NotReady";
  else if (result == PLAINROOT_STORAGE_OUT_OF_MEMORY)
    name = "org.freedesktop.DBus.Error.NoMemory";
  else if (result == PLAINROOT_STORAGE_INVALID_ARGUMENT)
    name = "org.freedesktop.DBus.Error.InvalidArgs";
  return sd_bus_reply_method_errorf(call, name,
                                    "storage catalog operation failed (%u)",
                                    static_cast<unsigned int>(result));
}

int append_bytes(sd_bus_message *message,
                 const plainroot_storage_bytes_v1 &bytes) {
  if (bytes.size != 0U && bytes.data == nullptr)
    return -EINVAL;
  return sd_bus_message_append_array(message, SD_BUS_TYPE_BYTE, bytes.data,
                                     bytes.size);
}

template <typename Getter>
int append_records(sd_bus_message *message, const char *record_signature,
                   size_t count, Getter getter) {
  const std::string array_element_signature =
      std::string("(") + record_signature + ")";
  int result = sd_bus_message_open_container(message, SD_BUS_TYPE_ARRAY,
                                             array_element_signature.c_str());
  if (result < 0)
    return result;
  for (size_t index = 0; index < count; ++index) {
    result = sd_bus_message_open_container(message, SD_BUS_TYPE_STRUCT,
                                           record_signature);
    if (result < 0)
      return result;
    result = getter(index, message);
    if (result < 0)
      return result;
    result = sd_bus_message_close_container(message);
    if (result < 0)
      return result;
  }
  return sd_bus_message_close_container(message);
}

int append_drive(size_t index, sd_bus_message *message,
                 plainroot_storage_snapshot *snapshot) {
  plainroot_storage_drive_v1 item{};
  item.struct_size = sizeof(item);
  const auto result =
      plainroot_storage_snapshot_get_drive_v1(snapshot, index, &item);
  if (result != PLAINROOT_STORAGE_OK)
    return -EIO;
  for (const auto *field :
       {&item.id, &item.sysfs_path, &item.vendor, &item.model}) {
    const int append_result = append_bytes(message, *field);
    if (append_result < 0)
      return append_result;
  }
  return sd_bus_message_append(message, "u", item.flags);
}

int append_block_device(size_t index, sd_bus_message *message,
                        plainroot_storage_snapshot *snapshot) {
  plainroot_storage_block_device_v1 item{};
  item.struct_size = sizeof(item);
  const auto result =
      plainroot_storage_snapshot_get_block_device_v1(snapshot, index, &item);
  if (result != PLAINROOT_STORAGE_OK)
    return -EIO;
  for (const auto *field :
       {&item.id, &item.drive_id, &item.device_node, &item.sysfs_path}) {
    const int append_result = append_bytes(message, *field);
    if (append_result < 0)
      return append_result;
  }
  return sd_bus_message_append(message, "tuuu", item.size_bytes,
                               item.device_major, item.device_minor,
                               item.flags);
}

int append_volume(size_t index, sd_bus_message *message,
                  plainroot_storage_snapshot *snapshot) {
  plainroot_storage_volume_v1 item{};
  item.struct_size = sizeof(item);
  const auto result =
      plainroot_storage_snapshot_get_volume_v1(snapshot, index, &item);
  if (result != PLAINROOT_STORAGE_OK)
    return -EIO;
  for (const auto *field :
       {&item.id, &item.block_device_id, &item.filesystem_type,
        &item.filesystem_uuid, &item.label}) {
    const int append_result = append_bytes(message, *field);
    if (append_result < 0)
      return append_result;
  }
  return sd_bus_message_append(message, "u", item.flags);
}

int append_mount(size_t index, sd_bus_message *message,
                 plainroot_storage_snapshot *snapshot) {
  plainroot_storage_mount_v1 item{};
  item.struct_size = sizeof(item);
  const auto result =
      plainroot_storage_snapshot_get_mount_v1(snapshot, index, &item);
  if (result != PLAINROOT_STORAGE_OK)
    return -EIO;
  for (const auto *field :
       {&item.id, &item.source, &item.target, &item.filesystem_type}) {
    const int append_result = append_bytes(message, *field);
    if (append_result < 0)
      return append_result;
  }
  return sd_bus_message_append(message, "ttuuu", item.mount_id,
                               item.parent_mount_id, item.device_major,
                               item.device_minor, item.flags);
}

int append_snapshot_arrays(sd_bus_message *reply,
                           plainroot_storage_snapshot *snapshot) {
  const size_t drive_count =
      plainroot_storage_snapshot_drive_count_v1(snapshot);
  const size_t block_count =
      plainroot_storage_snapshot_block_device_count_v1(snapshot);
  const size_t volume_count =
      plainroot_storage_snapshot_volume_count_v1(snapshot);
  const size_t mount_count =
      plainroot_storage_snapshot_mount_count_v1(snapshot);

  int result =
      append_records(reply, "ayayayayu", drive_count,
                     [snapshot](size_t index, sd_bus_message *message) {
                       return append_drive(index, message, snapshot);
                     });
  if (result < 0)
    return result;

  result =
      append_records(reply, "ayayayaytuuu", block_count,
                     [snapshot](size_t index, sd_bus_message *message) {
                       return append_block_device(index, message, snapshot);
                     });
  if (result < 0)
    return result;

  result = append_records(reply, "ayayayayayu", volume_count,
                          [snapshot](size_t index, sd_bus_message *message) {
                            return append_volume(index, message, snapshot);
                          });
  if (result < 0)
    return result;

  return append_records(reply, "ayayayayttuuu", mount_count,
                        [snapshot](size_t index, sd_bus_message *message) {
                          return append_mount(index, message, snapshot);
                        });
}

int method_get_snapshot(sd_bus_message *call, void *userdata, sd_bus_error *) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  plainroot_storage_snapshot *snapshot = nullptr;
  const auto result =
      plainroot_storage_catalog_get_snapshot_v1(service.catalog, &snapshot);
  if (result != PLAINROOT_STORAGE_OK)
    return reply_storage_error(call, result);

  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  const auto info_result =
      plainroot_storage_snapshot_get_info_v1(snapshot, &info);
  if (info_result != PLAINROOT_STORAGE_OK) {
    plainroot_storage_snapshot_release_v1(snapshot);
    return reply_storage_error(call, info_result);
  }

  sd_bus_message *reply = nullptr;
  int status = sd_bus_message_new_method_return(call, &reply);
  if (status >= 0)
    status = sd_bus_message_append(reply, "txuu", info.revision,
                                   info.captured_unix_nanoseconds, info.flags,
                                   info.warning_count);
  if (status >= 0)
    status = append_snapshot_arrays(reply, snapshot);
  if (status >= 0)
    status = sd_bus_send(service.bus, reply, nullptr);
  if (status < 0)
    std::fprintf(stderr, "storaged: encode/send snapshot reply failed: %s\n",
                 std::strerror(-status));
  sd_bus_message_unref(reply);
  plainroot_storage_snapshot_release_v1(snapshot);
  return status < 0 ? status : 1;
}

int method_request_refresh(sd_bus_message *call, void *userdata,
                           sd_bus_error *) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  const auto result =
      plainroot_storage_catalog_request_refresh_v1(service.catalog);
  if (result != PLAINROOT_STORAGE_OK)
    return reply_storage_error(call, result);
  return sd_bus_reply_method_return(call, "");
}

int method_mount_volume(sd_bus_message *call, void *userdata,
                        sd_bus_error *error) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  return plainroot_storaged_operations_mount(call, service.operations, error);
}

int method_unmount_mount(sd_bus_message *call, void *userdata,
                         sd_bus_error *error) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  return plainroot_storaged_operations_unmount(call, service.operations,
                                               error);
}

int method_get_operation(sd_bus_message *call, void *userdata,
                         sd_bus_error *error) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  return plainroot_storaged_operations_get(call, service.operations, error);
}

int method_cancel_operation(sd_bus_message *call, void *userdata,
                            sd_bus_error *error) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  return plainroot_storaged_operations_cancel(call, service.operations, error);
}

const sd_bus_vtable kVtable[] = {
    SD_BUS_VTABLE_START(0),
    SD_BUS_METHOD(
        "GetSnapshot", "",
        "txuua(ayayayayu)a(ayayayaytuuu)a(ayayayayayu)a(ayayayayttuuu)",
        method_get_snapshot, SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("RequestRefresh", "", "", method_request_refresh,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("MountVolume", "ayb", "ay", method_mount_volume,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("UnmountMount", "ay", "ay", method_unmount_mount,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("GetOperation", "ay", "uuut", method_get_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_METHOD("CancelOperation", "ay", "", method_cancel_operation,
                  SD_BUS_VTABLE_UNPRIVILEGED),
    SD_BUS_SIGNAL("SnapshotChanged", "tu", 0),
    SD_BUS_SIGNAL("OperationChanged", "ayayuuut", 0),
    SD_BUS_VTABLE_END,
};

void on_catalog_snapshot(const plainroot_storage_snapshot *snapshot,
                         uint32_t change_flags, void *userdata) {
  auto &service = *static_cast<plainroot_storaged_service *>(userdata);
  plainroot_storage_snapshot_info_v1 info{};
  info.struct_size = sizeof(info);
  if (plainroot_storage_snapshot_get_info_v1(snapshot, &info) !=
      PLAINROOT_STORAGE_OK)
    return;
  plainroot_storaged_operations_on_snapshot(service.operations, snapshot);
  const int result =
      sd_bus_emit_signal(service.bus, kObjectPath, kInterface,
                         "SnapshotChanged", "tu", info.revision, change_flags);
  if (result < 0)
    std::fprintf(stderr, "plainroot-storaged: snapshot signal failed: %s\n",
                 std::strerror(-result));
}

} // namespace

int plainroot_storaged_service_start(plainroot_storaged_service *service,
                                     bool session_bus) {
  if (service == nullptr)
    return -EINVAL;
  // Block shutdown signals before the catalog can start worker threads.
  sigset_t shutdown_signals;
  sigemptyset(&shutdown_signals);
  sigaddset(&shutdown_signals, SIGINT);
  sigaddset(&shutdown_signals, SIGTERM);
  if (sigprocmask(SIG_BLOCK, &shutdown_signals, nullptr) != 0)
    return -errno;
  service->signal_fd = signalfd(-1, &shutdown_signals, SFD_CLOEXEC);
  if (service->signal_fd < 0)
    return -errno;

  int result = session_bus ? sd_bus_open_user(&service->bus)
                           : sd_bus_open_system(&service->bus);
  if (result < 0)
    return result;

  result = plainroot_storage_catalog_create_v1(&service->catalog, nullptr);
  if (result != PLAINROOT_STORAGE_OK)
    return -EIO;
  result = plainroot_storaged_operations_create(
      service->bus, service->catalog, &service->operations);
  if (result < 0)
    return result;
  service->catalog_fd =
      plainroot_storage_catalog_notification_fd_v1(service->catalog);
  if (service->catalog_fd < 0)
    return -EIO;

  result = sd_bus_add_object_vtable(service->bus, &service->object_slot,
                                    kObjectPath, kInterface, kVtable, service);
  if (result < 0)
    return result;
  return sd_bus_request_name(service->bus, kBusName, 0);
}

int plainroot_storaged_service_run(plainroot_storaged_service *service) {
  if (service == nullptr || service->bus == nullptr ||
      service->catalog == nullptr || service->signal_fd < 0)
    return -EINVAL;

  const int bus_fd = sd_bus_get_fd(service->bus);
  if (bus_fd < 0)
    return bus_fd;

  for (;;) {
    int result;
    do {
      result = sd_bus_process(service->bus, nullptr);
    } while (result > 0);
    if (result < 0) {
      std::fprintf(stderr, "plainroot-storaged: sd-bus dispatch failed: %s\n",
                   std::strerror(-result));
      return result;
    }

    const int bus_events = sd_bus_get_events(service->bus);
    if (bus_events < 0) {
      std::fprintf(stderr, "plainroot-storaged: sd-bus event query failed: %s\n",
                   std::strerror(-bus_events));
      return bus_events;
    }
    uint64_t bus_deadline = UINT64_MAX;
    result = sd_bus_get_timeout(service->bus, &bus_deadline);
    if (result < 0) {
      std::fprintf(stderr, "plainroot-storaged: sd-bus timeout query failed: %s\n",
                   std::strerror(-result));
      return result;
    }
    int poll_timeout_ms = -1;
    if (bus_deadline != UINT64_MAX) {
      timespec now{};
      if (clock_gettime(CLOCK_MONOTONIC, &now) != 0)
        return -errno;
      const uint64_t now_usec = static_cast<uint64_t>(now.tv_sec) * 1000000U +
                                static_cast<uint64_t>(now.tv_nsec) / 1000U;
      const uint64_t remaining_usec =
          bus_deadline > now_usec ? bus_deadline - now_usec : 0;
      const uint64_t remaining_msec = remaining_usec / 1000U +
                                      (remaining_usec % 1000U != 0U ? 1U : 0U);
      poll_timeout_ms = static_cast<int>(
          std::min<uint64_t>(remaining_msec, static_cast<uint64_t>(INT_MAX)));
    }
    std::array<pollfd, 3> descriptors{{
        {bus_fd, static_cast<short>(bus_events), 0},
        {service->catalog_fd, POLLIN, 0},
        {service->signal_fd, POLLIN, 0},
    }};
    do {
      result = poll(descriptors.data(), descriptors.size(), poll_timeout_ms);
    } while (result < 0 && errno == EINTR);
    if (result < 0) {
      std::fprintf(stderr, "plainroot-storaged: event poll failed: %s\n",
                   std::strerror(errno));
      return -errno;
    }

    if ((descriptors[2].revents & POLLIN) != 0)
      return 0;
    if ((descriptors[2].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0)
      return -EIO;

    if ((descriptors[0].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      std::fprintf(stderr,
                   "plainroot-storaged: sd-bus descriptor failed (revents=0x%x)\n",
                   descriptors[0].revents);
      return -EIO;
    }
    if ((descriptors[1].revents & (POLLERR | POLLHUP | POLLNVAL)) != 0) {
      std::fprintf(stderr,
                   "plainroot-storaged: catalog descriptor failed (revents=0x%x)\n",
                   descriptors[1].revents);
      return -EIO;
    }
    if ((descriptors[1].revents & POLLIN) != 0) {
      size_t dispatched = 0;
      const auto dispatch_result = plainroot_storage_catalog_dispatch_v1(
          service->catalog, on_catalog_snapshot, service, &dispatched, nullptr);
      if (dispatch_result != PLAINROOT_STORAGE_OK)
        std::fprintf(stderr,
                     "plainroot-storaged: catalog dispatch returned %u\n",
                     static_cast<unsigned int>(dispatch_result));
    }
  }
}

void plainroot_storaged_service_stop(plainroot_storaged_service *service) {
  if (service == nullptr)
    return;
  if (service->object_slot != nullptr)
    sd_bus_slot_unref(service->object_slot);
  service->object_slot = nullptr;
  if (service->operations != nullptr)
    plainroot_storaged_operations_destroy(service->operations);
  service->operations = nullptr;
  if (service->bus != nullptr)
    sd_bus_flush_close_unref(service->bus);
  service->bus = nullptr;
  if (service->catalog != nullptr)
    (void)plainroot_storage_catalog_release_v1(service->catalog);
  service->catalog = nullptr;
  service->catalog_fd = -1;
  if (service->signal_fd >= 0)
    close(service->signal_fd);
  service->signal_fd = -1;
}
