# plainroot-storaged

`plainroot-storaged` exposes the read-only `plainroot-storage` catalog on the
system D-Bus. It is the service boundary for consumers such as the future XDG
FileChooser backend. Device discovery and mount-table parsing remain in
`plainroot-storage`; this daemon relays revisioned snapshots and coalesced
change notifications.

This first milestone does not mount, unmount, eject, probe, or modify devices.
Local mount lifecycle and user-session network providers will be added only
behind typed operations, caller authorization, and system-state reconciliation.

## D-Bus contract

The service owns `org.plainroot.Storaged`, object path
`/org/plainroot/Storaged`, and interface `org.plainroot.Storaged1`.

- `GetSnapshot` returns the revision, capture time, snapshot flags and warning
  count, followed by typed arrays for drives, block devices, volumes, and mount
  instances.
- Native fields are returned as byte arrays (`ay`), preserving names and paths
  that are not valid UTF-8.
- `SnapshotChanged(revision, flags)` tells clients to fetch a new full snapshot.
- `RequestRefresh` asks the catalog to coalesce a full rescan and is restricted
  to root on the system bus.

The service uses `sd-bus` and has no GIO, GLib, or UDisks dependency. The
`--session` option is for development and isolated D-Bus tests; installed
service activation uses the system bus.

## Build

The build requires Meson, a C++23 compiler, `libsystemd`, and the installed
`plainroot-storage` development package:

```sh
meson setup build --prefix=/usr
meson compile -C build
meson test -C build --print-errorlogs
meson install -C build
```

For an uninstalled workspace build, add the `plainroot-storage` build tree's
`meson-uninstalled` directory to `PKG_CONFIG_PATH`.

## Roadmap

The service currently bridges catalog snapshots only. The asynchronous typed
`sd-bus` client is provided by the separate `plainroot-storage-client` library
in `plainroot-storage`; it delivers immutable snapshots to an application's
creating thread without GIO or GLib. Remaining stages include authorized
local-volume mount and normal-unmount operations, and a user-session provider
for network mounts. A mount request will identify a catalog volume or mount
instance; clients will not supply arbitrary device nodes, mount targets,
commands, or option strings. The service will revalidate identities
immediately before operations and reconcile observed mount state after lost
replies or service restarts.

The local-mount policy gate contains an internal, side-effect-free planner. It
rejects partial snapshots, missing or ambiguous volume IDs, already mounted
devices, invalid `/dev` source paths, and filesystems outside the local
allowlist. It derives targets below `/run/media/plainroot/` from the caller UID
and opaque catalog ID, and generates `nosuid,nodev` options plus owner-only
`uid`, `gid`, `fmask`, and `dmask` settings for VFAT, MSDOS, exFAT, and NTFS3.
Read-only requests, read-only devices, and ISO9660 plans include `ro`.
The normal-unmount planner accepts only block-backed local mounts at the
exact per-user target derived from a catalog volume ID; it verifies that the
mount's filesystem type and device number still match that volume. Neither
planner performs a mount-table mutation or calls systemd.
`plainroot-storage` now exposes a metadata-only live volume revalidation API,
which compares the immutable snapshot with udev identity and filesystem
metadata, read-only state, and the block node's current device number. The
service does not yet request a fresh snapshot for operations, invoke that API,
authorize callers, contact systemd, or mount anything.

Storaged also now defines a tested operation state machine. It permits
cancellation before systemd dispatch; after dispatch, caller cancellation does
not imply the unit failed, so the operation must reconcile or end
indeterminate.

See `plainroot-docs/plainroot-storage-roadmap.md` for the storage and mount
plan. The live installed systemd activation check passed on 2026-11-02: the
system bus activated Storaged, and `GetSnapshot` returned the initial complete
catalog after its documented asynchronous scan delay. The temporary install
files used for that check were removed afterward.

The D-Bus contract tests exercise both the development `--session` mode and the
production system-bus connection path using `DBUS_SYSTEM_BUS_ADDRESS` pointed
at a private test bus. They verify snapshot delivery and refresh notifications;
they do not validate the installed system-bus policy or systemd activation.
An additional isolated test triggers the production system-bus connection path
through a temporary D-Bus `Exec` activation descriptor. A separate live host
check exercised the installed systemd activation unit and system-bus path.
The installed D-Bus policy is also loaded into a private test bus to verify
that an unprivileged caller can fetch snapshots but cannot request a refresh.
