# plainroot-storaged

`plainroot-storaged` exposes the `plainroot-storage` catalog on the system
D-Bus. It is the service boundary for consumers such as the future XDG
FileChooser backend. Device discovery and mount-table parsing remain in
`plainroot-storage`; the daemon relays revisioned snapshots and coalesced change
notifications, and implements authorized local mount and normal-unmount
operations through systemd transient mount units.

The local mount lifecycle passed disposable live-systemd acceptance on
2026-11-03. Through the typed Storaged CLI, the user's unmounted `/dev/sdb1`
VFAT volume mounted read/write, the logged-in user created/read/deleted a
disposable test file, and the service normally unmounted it. Temporary
D-Bus/Polkit descriptors and the systemd unit were removed; the USB was left
unmounted. On 2026-11-04, live busy-unmount returned the CLI's typed busy error
while retaining the mount; after releasing the holder process, normal unmount
succeeded. Live Storaged restart recovery also passed: the mount remained
available while the daemon stopped, a new instance rediscovered it, read a
probe file, and normally unmounted it. Temporary registrations were removed,
the probe file was deleted, and the USB was left unmounted. The private
integration harness continues to cover additional operation cases through fake
systemd and catalog endpoints, not a real block-device mount.
On 2026-11-04, physical unplug during mounted filesystem I/O also passed live
acceptance: while Storaged had `/dev/sdb1` mounted read/write, a bounded read
loop over a generated 32 MiB probe file returned an I/O error after the user
removed the USB. Fresh complete catalog and Storaged snapshots omitted both
the device and mount. After reinsertion, the probe checksum matched, the exact
generated file was removed, and Storaged normally unmounted the volume. The
temporary service descriptors were removed, Storaged was stopped, and the USB
was left unmounted.
`plainroot-networkd` is a separate unprivileged user-session
executable in this repository; it owns the first SFTP/SSHFS provider. Its
service contract and typed client are implemented and compile. Isolated D-Bus
tests exercise the daemon against a fake user-systemd manager and synthetic
mountinfo. Host runtime acceptance has verified systemd-mediated activation and
fail-closed rejection of an unknown SSH host key. On 2026-11-03, a live
transient user-systemd unit mounted `localhost:/etc`, read a file, and
unmounted successfully while `/usr/bin/fusermount3` was temporarily set to
root-owned mode `4755`. A second check stopped Networkd with the mount active,
started a new instance, read the recovered mount, and disconnected it. The
helper was restored to mode `0755`; at that point, future host-context SSHFS
mounts still required persistent FUSE permission configuration. On 2026-11-04,
live acceptance also imported a temporary
`SSH_AUTH_SOCK` into the user manager, started Networkd as a transient service,
then mounted `localhost:/etc`, read `/etc/os-release`, and disconnected it.
The prior manager environment was restored, Networkd was stopped, the temporary
agent was removed, and the helper was restored to `0755`. Eject, probing, and
destructive filesystem operations remain outside these service milestones.

An additional opt-in Networkd/SSHFS acceptance script simulates a network-link
outage in a private network namespace. It creates temporary SSH host and client
keys, starts a temporary SSH server, mounts its `/etc` through the real
Networkd service, disables only the namespace's loopback interface during a
read, restores the link, and verifies a fresh remote file read before normal
disconnect. The script uses `sudo` to create the isolated network and mount
namespaces; it does not change the host network, SSH service, FUSE helper, or
persistent SSH keys. This verifies interface-loss recovery in an isolated
runtime, not an outage on the host's physical Wi-Fi or Ethernet interface.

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
- `MountVolume(volume_id: ay, read_only: b) -> operation_id: ay` starts an
  authorized local-volume mount. The caller supplies a catalog ID and a typed
  read-only preference, never a device path or mount options.
- `UnmountMount(mount_id: ay) -> operation_id: ay` requests a normal stop of a
  Plainroot-managed local mount.
- `GetOperation(operation_id: ay)` returns `(kind: u, state: u, error: u,
  object_revision: t)`. The operation ID is scoped to the originating D-Bus
  connection and is queryable for up to ten minutes after it becomes terminal;
  old terminal records can be evicted sooner when the bounded history is full.
- `CancelOperation(operation_id: ay)` cancels before systemd dispatch. After
  dispatch, the service reports the reconciled or indeterminate outcome instead
  of claiming the system operation was cancelled.
- `OperationChanged(operation_id: ay, object_id: ay, kind: u, state: u,
  error: u, object_revision: t)` is unicast to the D-Bus connection that
  submitted the operation.

Operation kinds are `0=mount`, `1=unmount`. States are `0=accepted`,
`1=authorizing`, `2=refreshing_snapshot`, `3=validating`, `4=starting_unit`,
`5=awaiting_job`, `6=reconciling`, `7=succeeded`, `8=failed`, `9=cancelled`,
`10=indeterminate`. Error codes are `0=none`, `1=invalid_request`,
`2=authorization_denied`, `3=incomplete_snapshot`, `4=stale_entity`,
`5=unsupported_filesystem`, `6=already_mounted`, `7=mount_not_owned`,
`8=busy` (normal unmount failed while the target remains mounted),
`9=systemd_failed`, `10=cancelled`, `11=authorization_unavailable`,
`12=catalog_failed`, `13=outcome_unknown`, `14=mountpoint_unavailable`.

The service uses `sd-bus` and has no GIO, GLib, or UDisks dependency. The
`--session` option is for development and isolated D-Bus tests; installed
service activation uses the system bus.

## User-session SFTP service

`plainroot-networkd` owns `org.plainroot.Networkd` on the user bus at
`/org/plainroot/Networkd`, interface `org.plainroot.Networkd1`. D-Bus activation
starts the separate `plainroot-networkd.service` user unit. It does not run in
the privileged system Storaged process.

- `ConnectSftp(host: s, username: s, port: q, remote_path: s) -> operation_id: s`
  accepts a typed endpoint and returns a short-lived opaque operation ID.
- `DisconnectSftp(mount_id: s) -> operation_id: s` requests ordinary
  `fusermount3 -u`; a busy mount remains available and reports the typed
  `unmount_failed` result.
- `GetOperation(operation_id: s) -> (kind: u, state: u, error: u,
  mount_id: s, mount_path: s)` queries the operation while it remains in the
  bounded in-memory history.
- `CancelOperation(operation_id: s)` requests cancellation of an in-progress
  connect. After systemd accepts a job, the service resolves the result and
  does not report cancellation prematurely.
- `GetMounts() -> (revision: t, mounts: a(sssss))` returns mount ID, path,
  endpoint host, username, and remote path. Mounts found after a service restart
  retain their IDs and paths; endpoint display fields may be empty because the
  current recovery record is intentionally derived from the live mount and
  private mount-point directory.
- `OperationChanged(operation_id: s, mount_id: s, kind: u, state: u, error: u,
  mount_path: s)` and `MountsChanged(revision: t)` report changes.

The daemon resolves `sshfs` and `fusermount3` from trusted absolute paths. It
constructs the SSHFS argument vector itself, requires batch authentication and
strict known-host verification, rejects caller-provided SSHFS options, and
mounts below `$XDG_RUNTIME_DIR/plainroot/network/`. A per-mount transient user
systemd service owns the foreground SSHFS process. The daemon reconciles its
private mount-point directories with `/proc/self/mountinfo` at startup and
during its event loop, so a service restart can rediscover active mounts. It
does not set `allow_other`, invoke a shell, or use forced or lazy unmounts.
Before accepting `ConnectSftp`, it verifies `/dev/fuse` and that the session
has either effective `CAP_SYS_ADMIN` with access to the device or a secure,
root-owned setuid `fusermount3` helper that is not blocked by
`NoNewPrivileges` or a `nosuid` filesystem. A missing device or mount
capability returns the typed D-Bus error
`org.plainroot.Networkd1.Error.FuseUnavailable` before creating a mountpoint or
systemd unit. The service never changes helper permissions.
Each transient SSHFS unit has `PartOf=graphical-session.target`, so systemd
stops its mount when the graphical session ends without coupling it to a
Networkd process restart.
Credentials and host keys remain owned by the user's SSH configuration and
agent; the D-Bus contract accepts no secrets. If Networkd starts with an
absolute `SSH_AUTH_SOCK`, it forwards only that socket path to the transient
SSHFS unit so OpenSSH can contact the user's agent. It does not forward private
key or passphrase data, add the path to process arguments, or log it. A user
session that starts Networkd through systemd should import `SSH_AUTH_SOCK` into
the user manager before Networkd's first activation; without it, OpenSSH can
still use its configured default identities.

The isolated user-bus integration test starts the daemon with a private
mountinfo fixture and a fake user-systemd manager. It checks the SFTP method
contract, an early `JobRemoved` signal, successful connect and mount discovery,
service-restart recovery, busy normal-unmount retention, successful normal
unmount, and cancellation. It also asserts that SSHFS units use
`PartOf=graphical-session.target`, `KillMode=control-group`, and register
`ExecStopPost` for ordinary `fusermount3 -u` cleanup. This ties mount lifetime
to the graphical session while preserving recovery across a Networkd restart.
On 2026-11-04, a uniquely named disposable target and oneshot service were
started through the logged-in user-systemd manager. Stopping the target stopped
its `PartOf` service and ran `ExecStopPost`; the temporary units were removed,
and the real `graphical-session.target` remained active. This verifies systemd
stop propagation, but not cleanup of a production Networkd SSHFS mount. A real
graphical-session target stop or user-manager shutdown cleanup run remains a
live acceptance gate.
The typed client has a separate mock-bus test for
request and signal delivery, snapshot refresh, error mapping, and owner-thread
callbacks. These tests do not mount a host filesystem or start a real user
systemd unit. A private-bus test also checks the generated D-Bus descriptor and
user-unit configuration and activates the built daemon through the descriptor's
`Exec` fallback. Separately, on 2026-11-03, host runtime acceptance exercised
the `SystemdService=` handoff through temporary user-service and D-Bus
descriptors, queried the daemon's empty mount snapshot, and removed the
temporary descriptors. A live `ConnectSftp` request to an unknown host-key
alias returned `failed/connection_failed` in about 175 ms, with no mount,
mountpoint, or transient unit left behind. The daemon now polls the transient
unit's `ActiveState` asynchronously and resolves inactive or failed units
promptly. The transient SSHFS unit also runs `test -d <mountpoint>` as
`ExecStartPost`, so systemd reports startup complete only after the mounted
remote root responds; its 20-second startup timeout bounds that readiness
check and tears down a stalled process. After the local SSHD
was enabled, batch key-based SSH to `localhost` succeeded and a known-host
`ConnectSftp` request reached FUSE setup. `fusermount3` then returned
`Operation not permitted`; the operation resolved in about 162 ms and left no
mount or mountpoint. The opt-in `tests/run_network_live_sshfs_test.sh` now
exercises the real Networkd D-Bus service and a real read-only SSHFS mount in a
disposable user and mount namespace. It reads `/etc/os-release` through the
mount and disconnects it successfully. This check uses a fake user-systemd
manager to launch the exact transient `ExecStart`, `ExecStartPost`, and
unmount commands. It validates the daemon, SSHFS/FUSE data path, and normal
unmount, but not the live manager. Its fake manager expects the transient unit
to forward `SSH_AUTH_SOCK` only when the socket is owned by the service user
and accepts a connection, matching Networkd's production validation; otherwise
it requires `UnsetEnvironment=SSH_AUTH_SOCK`.

The live user's `systemd --user` manager first exercised the production
Networkd failure path: the SSHFS unit exited, Networkd reported failure,
`GetMounts` stayed empty, and the mountpoint and transient unit were cleaned.
The host's `/usr/bin/fusermount3` was mode `0755`, so FUSE mounting was denied.
With the helper temporarily set to root-owned mode `4755`, real-systemd
acceptance then mounted `localhost:/etc`, read `/etc/os-release`, and unmounted
normally. A second live run restarted Networkd while the share remained active;
a fresh instance recovered, read, and disconnected that share. Its remote root
used ordinary `0755` permissions. A follow-up held the live mount busy with a
process whose working directory was inside it. `DisconnectSftp` returned
`unmount_failed`, and both the operation query and `findmnt` confirmed the
share remained mounted. After releasing that process, normal disconnect
succeeded and Networkd removed its private mountpoint. The helper was restored
to `0755` after the tests, so future host-context SSHFS mounts still depend on
the system's FUSE helper being configured with mount-capable permissions. A
live systemd acceptance with a temporary agent socket has also mounted, read,
and disconnected successfully, verifying the user-manager environment reaches
Networkd and its transient SSHFS unit.

After the FUSE preflight was added, a 2026-11-04 live user-bus request to
`localhost:/etc` first returned `FuseUnavailable` with the helper at `0755`.
With the user-authorized temporary root-owned `4755` mode, the rebuilt
Networkd's `ConnectSftp` and `DisconnectSftp` operations both completed
successfully. `findmnt` confirmed the `fuse.sshfs` mount, `/etc/os-release` was
read through it, `GetMounts` returned an empty snapshot after disconnect, and
the helper was restored to `0755`. The permanent OS FUSE-helper configuration
remains unchanged.

Run the opt-in real-SSHFS integration check with:

```sh
bash tests/run_network_live_sshfs_test.sh \
  ../build/plainroot-storaged/plainroot-network-service-dbus-tests
```

It requires passwordless strict-host-key SSH to `localhost` through a live
SSH agent or a conventional default identity (`id_ed25519`, `id_ecdsa`, or
`id_rsa`), plus `sshfs`, `fusermount3`, and permission to create a user/mount
namespace. It prefers a working agent and otherwise pins the default identity
file paths so the test also works when run inside a root-mapped user
namespace. It does not modify host service configuration or touch block
devices. The test-only root override is enabled only in the test binary,
inside that namespace.

The private interface-outage test uses its own temporary SSH keys and server:

```sh
tests/run_network_live_link_loss_test.sh \
  ../build/plainroot-storaged/plainroot-network-service-dbus-tests
```

It requires `sudo`, OpenSSH server/client tools, `iproute2`, SSHFS, and FUSE
device access. The helper is invoked only to create disposable network and
mount namespaces; loopback is toggled only inside that network namespace.

To verify the imported SSH-agent environment through the live user manager,
run:

```sh
tests/run_network_live_user_systemd_test.sh \
  ../build/plainroot-storaged/plainroot-networkd
```

This opt-in check requires an active user systemd manager, an `SSH_AUTH_SOCK`
loaded with an identity trusted by localhost, strict localhost host-key data,
and a mount-capable `/usr/bin/fusermount3` plus `/dev/fuse`. It temporarily
imports the agent socket into the manager, starts a uniquely named transient
Networkd service, mounts `localhost:/etc`, reads `/etc/os-release`, and
disconnects. It restores the manager's previous `SSH_AUTH_SOCK` value and
stops the service on exit; it does not touch block devices. A live run on
2026-11-04 passed. The helper was temporarily set to root-owned mode `4755`
for that run and restored to `0755` afterward.

To verify SSHFS write access using the default SSH identity, opt into a
disposable probe under the localhost user's `/tmp` directory:

```sh
PLAINROOT_TEST_DEFAULT_IDENTITY=1 PLAINROOT_TEST_SFTP_WRITE_PROBE=1 \
  tests/run_network_live_user_systemd_test.sh \
  ../build/plainroot-storaged/plainroot-networkd
```

This mode mounts `localhost:/tmp`, creates a uniquely named probe file through
the mount, reads it back, removes it, and then disconnects. Cleanup retries
removal before disconnect if an earlier step fails. It cannot be combined with
the Editor document-lease probe.

To verify that the Editor's open document keeps the managed mount busy until
the document releases it, pass the compiled document-lease probe:

```sh
PLAINROOT_TEST_DEFAULT_IDENTITY=1 \
PLAINROOT_TEST_DOCUMENT_LEASE_PROBE=../plainroot-desktop-consumers/build/plainroot-editor/plainroot-editor-document-mount-lease-probe \
  tests/run_network_live_user_systemd_test.sh \
  ../build/plainroot-storaged/plainroot-networkd
```

The probe opens `/etc/os-release` through the real Editor `Document` class.
Networkd must report `BUSY` while that document is open, keep the file
readable, then disconnect normally after the document releases its lease.

If a Networkd process already owns the session bus name, the test normally
skips. Set `PLAINROOT_TEST_REUSE_NETWORKD=1` to reuse it, but only when its
mount catalog is empty. This mode neither changes the daemon or manager
environment nor stops the daemon; SSH authentication is exercised through the
existing process.

To verify production SSHFS unit teardown without stopping the desktop's actual
graphical-session target, set `PLAINROOT_TEST_STOP_MOUNT_UNIT=1` for the same
script. It checks the live unit's `PartOf=graphical-session.target`, stops only
that disposable `plainroot-sftp-*.service`, then verifies the mount and
Networkd catalog entry disappear. This exercises the production unit's
stop/cleanup path while leaving the real graphical session running.
On 2026-11-04 this mode passed through the existing Networkd process; the
production SSHFS mount and catalog entry disappeared after the unit stop, and
the actual graphical-session target stayed active. The FUSE helper was
restored to its original owner and mode.
The fake user-systemd manager executes the real daemon's transient-unit
commands. A separate live `systemd --user` check has now mounted, read, and
normally unmounted SSHFS, including recovery across a Networkd restart. The
network service has no GIO or GLib dependency. On 2026-11-04, a live
`systemd --user` Networkd session also recovered after its SSH transport child
was terminated: a bounded read of `/etc/os-release` through the existing mount
succeeded after SSHFS reconnected, then `DisconnectSftp` unmounted the share.
This simulates a dropped SSH transport, not a physical network-link outage.
The temporary setuid helper mode was restored to root-owned `0755` afterward.
Another live user-systemd run on 2026-11-04 imported a temporary SSH-agent
socket into the manager and completed the same mount/read/disconnect flow,
confirming agent-backed authentication through the production transient unit.

To verify teardown when the actual user graphical-session target stops, run:

```sh
PLAINROOT_TEST_DEFAULT_IDENTITY=1 PLAINROOT_TEST_STOP_GRAPHICAL_SESSION=1 \
  tests/run_network_live_user_systemd_test.sh \
  ../build/plainroot-storaged/plainroot-networkd
```

This mode requires active `graphical-session.target` and
`hyprland-session.target` units and starts a temporary Networkd instance. It
mounts `localhost:/etc`, confirms the production mount unit is tied to the
target, stops `graphical-session.target`, verifies the mount and Networkd
catalog entry disappear, then restores the session through
`hyprland-session.target` because the graphical target rejects direct manual
starts. This deliberately interrupts the graphical session and must not be
used when that disruption is unacceptable.

On 2026-11-07 this acceptance passed in the active Hyprland session. Stopping
the real target removed the localhost SSHFS mount and Networkd catalog entry;
the harness restored both session targets through `hyprland-session.target`.
No SSHFS mount or temporary Networkd unit remained afterward.

### FUSE deployment requirement

Plainroot does not change `fusermount3` permissions. The OS image or libfuse
package must provide the helper root-owned with setuid enabled (conventionally
mode `04755`) for unprivileged SSHFS mounts in the host mount namespace.
`plainroot-storaged` installs
`/usr/lib/tmpfiles.d/plainroot-fuse.conf`, which creates the static `/dev/fuse`
character-device node at boot with mode `0666` and major/minor `10:229`. This
systemd-tmpfiles static-node rule is boot-only and does not replace an existing
node during later tmpfiles runs. This follows the
[systemd tmpfiles documentation](https://github.com/systemd/systemd/blob/main/man/tmpfiles.d.xml),
which recommends the `!` suffix for static device nodes because udev does not
manage nodes created at runtime. The OS image must run the system tmpfiles setup
service during boot. Run `just check-storaged-stage-payload` after staging to
verify the installed rule matches the source payload. The test suite also
parses the rule in boot dry-run mode when `systemd-tmpfiles` is installed. The
rule was executed against a disposable alternate root and created the expected
node. A host reboot also confirmed `/dev/fuse` availability and the installed
libfuse helper mode, but the Plainroot rule was not installed in that host
prefix; installation into and fresh-boot acceptance of a complete OS image
remain deployment checks.

On 2026-11-06, the live host was rebooted and `/dev/fuse` was already present
before `systemd-tmpfiles-setup-dev.service` completed. It was character device
`10:229`, mode `0666`, owned by `root:root`; `/usr/bin/fusermount3` was
root-owned mode `04755`. Networkd mounted `localhost:/etc`, read
`/etc/os-release`, then the live test stopped only the production transient
SSHFS mount unit. The mount disappeared from `findmnt` and Networkd's catalog,
and `PartOf=graphical-session.target` was confirmed while the real target
stayed active. No helper permission changes were needed. The staged Plainroot
tmpfiles rule was not installed in this host prefix, so this verifies this
host's fresh-boot FUSE availability and mount lifecycle, not a clean OS image
install of Plainroot's rule.
Networkd reports mount setup failures; it does not create the node, elevate the
helper, or change system permissions. Mounting in a private user namespace is
suitable for isolated tests, but those mounts are not visible to applications
outside that namespace.

See the
[storage and mount roadmap](../plainroot-docs/plainroot-storage-roadmap.md#fuse-helper-provisioning)
for acceptance evidence and policy.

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

The asynchronous typed `sd-bus` client is provided by the separate
`plainroot-storage-client` library in `plainroot-storage`; it delivers
immutable snapshots to an application's creating thread without GIO or GLib.
The client also exposes queued typed mount, unmount, operation-query, and
cancellation requests, delivering request completions and coalesced operation
status updates through its owner-thread dispatch callback. Private-namespace
orchestration tests cover the operation control flow with fake Polkit,
systemd, and catalog endpoints. The first Plainroot FileChooser integration
lists removable volumes and already-mounted network locations, then requests
local mount and unmount operations through this client. Live chooser
acceptance mounted, browsed, and unmounted the disposable VFAT volume, and
connected to `localhost:/etc`, opened `os-release`, and disconnected the
managed SSHFS share. The first user-session SFTP provider is implemented as the
separate `plainroot-networkd` executable described above, with a typed client
in `plainroot-storage`. Private-bus and live localhost SSHFS acceptance pass,
including service restart, agent authentication, busy leases, and isolated
link-loss recovery. Deployment into a complete OS image and testing against a
separate remote SSH host remain separate acceptance checks.

The local-mount policy planner rejects partial snapshots, missing or ambiguous
volume IDs, already mounted devices, invalid `/dev` source paths, and
filesystems outside the local allowlist. It derives targets below
`/run/media/plainroot/u<uid>/` from the caller UID and opaque catalog ID, and
generates `nosuid,nodev` plus owner-only `uid`, `gid`, `fmask`, and `dmask`
settings for VFAT, MSDOS, exFAT, and NTFS3. Read-only requests, read-only
devices, and ISO9660 plans include `ro`. The normal-unmount planner accepts
only block-backed local mounts at the exact per-user target derived from a
catalog volume ID; it verifies the filesystem type and device number.

The service now authorizes the original D-Bus sender asynchronously through
Polkit, requests a fresh catalog snapshot, revalidates the selected volume's
current udev, sysfs, filesystem, read-only, and `/dev` device-number metadata,
then submits a systemd transient `.mount` unit or ordinary `StopUnit` job. Mount
targets and parent directories are root-owned, avoiding user-controlled path
replacement between validation and systemd dispatch. `JobRemoved` and fresh
catalog snapshots determine the observed result. Lost or timed-out systemd
replies are treated as uncertain and reconciled. Bus deadlines participate in
the service poll loop, so asynchronous calls can expire without unrelated bus
traffic.

Storaged permits explicit cancellation before systemd dispatch and cancels
pending work when the requesting D-Bus connection closes. It checks the
requester's presence again before handing work to systemd. After dispatch the
service reconciles the operation or reports `indeterminate`. Terminal operation
records become unqueryable after ten minutes and may be evicted sooner when
the bounded history is full. Tests cover D-Bus operation creation, caller
scoped status access, fail-closed behavior when Polkit is unavailable, and
state-machine transitions. An additional integration harness runs in private
user and mount namespaces with fake Polkit, systemd, and catalog endpoints. It
exercises mount and read-only unit properties, unmount and busy outcomes, stale
and partial snapshots, device disappearance during reconciliation, duplicate
requests, explicit denial, requester loss during authorization and refresh,
and cancellation before and after dispatch. This verifies Storaged's
orchestration without invoking the host system manager or mounting a block
device. Separate live acceptance on 2026-11-03 mounted the disposable VFAT
`/dev/sdb1` read/write through Storaged, verified a user write/read/delete, and
unmounted it normally. This exercised live catalog revalidation and transient
systemd mount behavior. A held mount returned the expected busy result and
remained mounted, then unmounted after the holder exited. A restarted Storaged
instance rediscovered a mounted volume, read a probe file, and unmounted it.
Physical unplug during mounted filesystem I/O was verified live on 2026-11-04:
the read returned an I/O error, and complete catalog snapshots dropped the
device and mount. The acceptance also fixed Polkit's struct-shaped
authorization reply parsing and secure per-user
mountpoint traversal; the fake-Polkit integration test matches the live reply
signature.

See `plainroot-docs/plainroot-storage-roadmap.md` for the storage and mount
plan. The live installed systemd activation check passed on 2026-11-02: the
system bus activated Storaged, and `GetSnapshot` returned the initial complete
catalog after its documented asynchronous scan delay. The temporary install
files used for that check were removed afterward.

The D-Bus contract tests exercise both the development `--session` mode and the
production system-bus connection path using `DBUS_SYSTEM_BUS_ADDRESS` pointed
at a private test bus. They verify snapshot delivery, refresh notifications,
operation method availability, and fail-closed authorization. They do not
validate an authorized mount through the real system manager or successful
live-volume revalidation; the separate 2026-11-03 acceptance above covers that
path for the disposable VFAT volume.
An additional isolated test triggers the production system-bus connection path
through a temporary D-Bus `Exec` activation descriptor. A separate live host
check exercised the installed systemd activation unit and system-bus path.
The installed D-Bus policy is also loaded into a private test bus to verify
that an unprivileged caller can fetch snapshots but cannot request a refresh.
