#!/usr/bin/env bash
set -Eeuo pipefail

networkd_binary=${1:?usage: run_network_live_user_systemd_test.sh NETWORKD_BINARY}
ssh_username=${PLAINROOT_TEST_SSH_USER:-$(id -un)}
ssh_home=${HOME:?HOME must name the SSH home directory}
runtime_directory=${XDG_RUNTIME_DIR:-/run/user/$(id -u)}
bus_address="unix:path=$runtime_directory/bus"
network_name=org.plainroot.Networkd
network_path=/org/plainroot/Networkd
network_interface=org.plainroot.Networkd1
default_identity_mode=${PLAINROOT_TEST_DEFAULT_IDENTITY:-0}
reuse_networkd_mode=${PLAINROOT_TEST_REUSE_NETWORKD:-0}
document_lease_probe=${PLAINROOT_TEST_DOCUMENT_LEASE_PROBE:-}
write_probe_mode=${PLAINROOT_TEST_SFTP_WRITE_PROBE:-0}
stop_graphical_session_mode=${PLAINROOT_TEST_STOP_GRAPHICAL_SESSION:-0}
remote_directory=/etc
identity_file=
write_probe_path=
write_probe_content=
restore_hyprland_session_target=0

if [[ "$write_probe_mode" != 0 && "$write_probe_mode" != 1 ]]; then
  printf 'PLAINROOT_TEST_SFTP_WRITE_PROBE must be 0 or 1\n' >&2
  exit 2
fi
if [[ "$write_probe_mode" == 1 ]]; then
  if [[ -n "$document_lease_probe" ]]; then
    printf 'SFTP write probe cannot be combined with the document lease probe\n' >&2
    exit 2
  fi
  remote_directory=/tmp
fi
if [[ "$stop_graphical_session_mode" != 0 && "$stop_graphical_session_mode" != 1 ]]; then
  printf 'PLAINROOT_TEST_STOP_GRAPHICAL_SESSION must be 0 or 1\n' >&2
  exit 2
fi
if [[ "$stop_graphical_session_mode" == 1 ]]; then
  if [[ "${PLAINROOT_TEST_STOP_MOUNT_UNIT:-0}" == 1 ||
        "$reuse_networkd_mode" == 1 || "$write_probe_mode" == 1 ]]; then
    printf 'Graphical-session stop probe requires an isolated read-only test run\n' >&2
    exit 2
  fi
fi

for command_name in busctl systemctl systemd-run ssh sshfs fusermount3 \
    python3 realpath stat findmnt sed seq sleep grep mktemp touch rm cat; do
  if ! command -v "$command_name" >/dev/null 2>&1; then
    printf 'SKIP: required command is unavailable: %s\n' "$command_name" >&2
    exit 77
  fi
done
if [[ -n "$document_lease_probe" && ! -x "$document_lease_probe" ]]; then
  printf 'Document mount-lease probe is not executable: %s\n' \
    "$document_lease_probe" >&2
  exit 2
fi
if [[ ! -S "$runtime_directory/bus" ]] ||
   ! systemctl --user is-active --quiet default.target; then
  printf 'SKIP: an active user systemd manager and bus are required\n' >&2
  exit 77
fi
if [[ "$stop_graphical_session_mode" == 1 ]] &&
   { ! systemctl --user is-active --quiet graphical-session.target ||
     ! systemctl --user is-active --quiet hyprland-session.target; }; then
  printf 'SKIP: active graphical-session.target and hyprland-session.target are required\n' >&2
  exit 77
fi
networkd_is_running=0
if busctl --address="$bus_address" --json=short call \
    org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus \
    NameHasOwner s "$network_name" |
    python3 -c 'import json,sys; raise SystemExit(0 if json.load(sys.stdin)["data"][0] else 1)'; then
  networkd_is_running=1
fi
if ((networkd_is_running)) && [[ "$reuse_networkd_mode" != 1 ]]; then
  printf 'SKIP: Networkd already owns %s on the user bus\n' "$network_name" >&2
  exit 77
elif ((!networkd_is_running)) && [[ "$reuse_networkd_mode" == 1 ]]; then
  printf 'SKIP: reuse mode requires an already-running Networkd\n' >&2
  exit 77
fi
if ((networkd_is_running)); then
  existing_mounts=$(busctl --address="$bus_address" --json=short call \
    "$network_name" "$network_path" "$network_interface" GetMounts)
  if ! python3 -c '
import json
import sys
data = json.load(sys.stdin)["data"]
raise SystemExit(0 if len(data) == 2 and data[1] == [] else 1)
' <<<"$existing_mounts"; then
    printf 'SKIP: refusing to run while the existing Networkd has mounted shares\n' >&2
    exit 77
  fi
fi
if [[ ! -r "$ssh_home/.ssh/known_hosts" ]]; then
  printf 'SKIP: expected readable known-hosts file under %s/.ssh\n' \
    "$ssh_home" >&2
  exit 77
fi
if [[ "$reuse_networkd_mode" == 1 ]]; then
  : # The live Networkd process owns its authentication environment.
elif [[ "$default_identity_mode" == 1 ]]; then
  for candidate in id_ed25519 id_ecdsa id_rsa; do
    if [[ -r "$ssh_home/.ssh/$candidate" ]]; then
      identity_file="$ssh_home/.ssh/$candidate"
      break
    fi
  done
  if [[ -z "$identity_file" ]] || ! ssh -F /dev/null -l "$ssh_username" \
      -i "$identity_file" -o IdentityAgent=none -o IdentitiesOnly=yes \
      -o BatchMode=yes -o StrictHostKeyChecking=yes \
      -o "UserKnownHostsFile=$ssh_home/.ssh/known_hosts" \
      -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=5 localhost true \
      >/dev/null 2>&1; then
    printf 'SKIP: a default identity cannot authenticate to localhost with strict host-key checking\n' >&2
    exit 77
  fi
elif [[ -z "${SSH_AUTH_SOCK:-}" || ! -S "$SSH_AUTH_SOCK" ]] || \
    ! ssh -F /dev/null -l "$ssh_username" \
      -o "IdentityAgent=$SSH_AUTH_SOCK" -o IdentityFile=none \
      -o IdentitiesOnly=no -o BatchMode=yes -o StrictHostKeyChecking=yes \
      -o "UserKnownHostsFile=$ssh_home/.ssh/known_hosts" \
      -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=5 localhost true \
      >/dev/null 2>&1; then
  printf 'SKIP: agent-backed strict-host-key SSH to localhost is unavailable\n' >&2
  exit 77
fi
helper_mode=$(stat -c '%a:%u' "$(command -v fusermount3)")
if [[ "$helper_mode" != 4755:0 ]] || [[ ! -c /dev/fuse ]]; then
  printf 'SKIP: mount-capable fusermount3 permissions and /dev/fuse are required\n' >&2
  exit 77
fi

export DBUS_SESSION_BUS_ADDRESS="$bus_address"
networkd_binary=$(realpath "$networkd_binary")
if [[ -n "$document_lease_probe" ]]; then
  document_lease_probe=$(realpath "$document_lease_probe")
fi
networkd_unit="plainroot-network-live-$$"
old_agent_socket=$(systemctl --user show-environment |
  sed -n 's/^SSH_AUTH_SOCK=//p')
networkd_started=0
manager_environment_changed=0
operation_id=
mount_id=
mount_path=
lease_probe_pid=
lease_probe_directory=
lease_probe_release=
lease_probe_output=
cleanup() {
  local saved_status=$?
  set +e
  if [[ -n "$lease_probe_pid" ]]; then
    touch "$lease_probe_release"
    wait "$lease_probe_pid"
    lease_probe_pid=
  fi
  if [[ -n "$lease_probe_directory" ]]; then
    rm -rf -- "$lease_probe_directory"
    lease_probe_directory=
  fi
  if [[ -n "$write_probe_path" && -e "$write_probe_path" ]]; then
    rm -f -- "$write_probe_path"
    if [[ -e "$write_probe_path" ]]; then
      saved_status=1
      printf 'Unable to remove the temporary SSHFS write probe: %s\n' \
        "$write_probe_path" >&2
    fi
  fi
  if [[ -n "$mount_id" ]]; then
    disconnect_id=$(busctl --address="$bus_address" --json=short call \
      "$network_name" "$network_path" "$network_interface" \
      DisconnectSftp s "$mount_id" 2>/dev/null |
      python3 -c 'import json,sys; print(json.load(sys.stdin)["data"][0])')
    if [[ -n "$disconnect_id" ]]; then
      if poll_operation "$disconnect_id" 15 >/dev/null 2>&1; then
        mount_id=
        mount_path=
      fi
    fi
  elif [[ -n "$operation_id" ]]; then
    busctl --address="$bus_address" call "$network_name" "$network_path" \
      "$network_interface" CancelOperation s "$operation_id" \
      >/dev/null 2>&1
  fi
  if ((networkd_started)); then
    systemctl --user stop "$networkd_unit.service" >/dev/null 2>&1
  fi
  if ((manager_environment_changed)); then
    if [[ -n "$old_agent_socket" ]]; then
      systemctl --user set-environment \
        "SSH_AUTH_SOCK=$old_agent_socket" >/dev/null 2>&1
    else
      systemctl --user unset-environment SSH_AUTH_SOCK >/dev/null 2>&1
    fi
  fi
  if ((restore_hyprland_session_target)); then
    if systemctl --user start hyprland-session.target >/dev/null 2>&1 &&
       systemctl --user is-active --quiet hyprland-session.target &&
       systemctl --user is-active --quiet graphical-session.target; then
      restore_hyprland_session_target=0
    else
      saved_status=1
      printf 'Unable to restore the Hyprland graphical session after acceptance\n' >&2
    fi
  fi
  return "$saved_status"
}
poll_operation() {
  local id=$1 timeout_seconds=$2 response state error
  local deadline=$((SECONDS + timeout_seconds))
  while ((SECONDS < deadline)); do
    response=$(busctl --address="$bus_address" --json=short call \
      "$network_name" "$network_path" "$network_interface" \
      GetOperation s "$id") || return 1
    IFS=$'\t' read -r operation_kind state error mount_id mount_path \
      < <(python3 -c 'import json,sys; print("\t".join(str(x) for x in json.load(sys.stdin)["data"]))' <<<"$response")
    if [[ "$state" == 4 || "$state" == 5 || "$state" == 6 || "$state" == 7 ]]; then
      [[ "$state" == 4 && "$error" == 0 ]]
      return
    fi
    sleep 0.2
  done
  printf 'Networkd operation %s did not finish within %ss\n' \
    "$id" "$timeout_seconds" >&2
  return 1
}
poll_operation_error() {
  local id=$1 expected_error=$2 timeout_seconds=$3 response
  local operation_kind state error operation_mount_id operation_mount_path
  local deadline=$((SECONDS + timeout_seconds))
  while ((SECONDS < deadline)); do
    response=$(busctl --address="$bus_address" --json=short call \
      "$network_name" "$network_path" "$network_interface" \
      GetOperation s "$id") || return 1
    IFS=$'\t' read -r operation_kind state error operation_mount_id operation_mount_path \
      < <(python3 -c 'import json,sys; print("\t".join(str(x) for x in json.load(sys.stdin)["data"]))' <<<"$response")
    if [[ "$state" == 4 || "$state" == 5 || "$state" == 6 || "$state" == 7 ]]; then
      if [[ "$state" == 5 && "$error" == "$expected_error" ]]; then
        return 0
      fi
      printf 'Networkd operation %s ended state=%s error=%s; expected failure error=%s\n' \
        "$id" "$state" "$error" "$expected_error" >&2
      return 1
    fi
    sleep 0.2
  done
  printf 'Networkd operation %s did not reach the expected error within %ss\n' \
    "$id" "$timeout_seconds" >&2
  return 1
}
mount_snapshot_is_empty() {
  local snapshot
  snapshot=$(busctl --address="$bus_address" --json=short call \
    "$network_name" "$network_path" "$network_interface" GetMounts) ||
    return 1
  python3 -c '
import json
import sys
data = json.load(sys.stdin)["data"]
raise SystemExit(0 if len(data) == 2 and data[1] == [] else 1)
' <<<"$snapshot"
}
wait_for_mount_teardown() {
  local path=$1
  for _ in $(seq 1 100); do
    if [[ -z "$(findmnt -rn --mountpoint "$path")" ]] &&
       mount_snapshot_is_empty; then
      return 0
    fi
    sleep 0.2
  done
  printf 'Networkd did not remove the stopped SSHFS mount\n' >&2
  return 1
}
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

if [[ "$reuse_networkd_mode" != 1 ]]; then
  manager_environment_changed=1
  if [[ "$default_identity_mode" == 1 ]]; then
    systemctl --user unset-environment SSH_AUTH_SOCK
    unset SSH_AUTH_SOCK
  else
    systemctl --user import-environment SSH_AUTH_SOCK
  fi
  systemd-run --user --unit="$networkd_unit" --collect \
    --property=Restart=no "$networkd_binary" >/dev/null
  networkd_started=1
  for attempt in $(seq 1 100); do
    if busctl --address="$bus_address" --json=short call \
        org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus \
        NameHasOwner s "$network_name" 2>/dev/null |
        python3 -c 'import json,sys; raise SystemExit(0 if json.load(sys.stdin)["data"][0] else 1)'; then
      break
    fi
    sleep 0.1
  done
fi
if ! busctl --address="$bus_address" --json=short call \
    org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus \
    NameHasOwner s "$network_name" |
    python3 -c 'import json,sys; raise SystemExit(0 if json.load(sys.stdin)["data"][0] else 1)'; then
  printf 'The transient Networkd service did not acquire its D-Bus name\n' >&2
  exit 1
fi

operation_id=$(busctl --address="$bus_address" --json=short call \
  "$network_name" "$network_path" "$network_interface" \
  ConnectSftp ssqs localhost "$ssh_username" 22 "$remote_directory" |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["data"][0])')
poll_operation "$operation_id" 30
operation_id=
if [[ -z "$mount_id" || -z "$mount_path" ]]; then
  printf 'Networkd succeeded without returning a mount identity and path\n' >&2
  exit 1
fi
if [[ "$write_probe_mode" == 1 ]]; then
  write_probe_path="$mount_path/.plainroot-networkd-write-probe-${BASHPID}-${RANDOM}"
  if [[ -e "$write_probe_path" ]]; then
    printf 'Refusing to overwrite an existing SSHFS write probe\n' >&2
    write_probe_path=
    exit 1
  fi
  write_probe_content="plainroot-networkd-write-probe-${BASHPID}-${RANDOM}"
  printf '%s\n' "$write_probe_content" >"$write_probe_path"
  if [[ "$(cat -- "$write_probe_path")" != "$write_probe_content" ]]; then
    printf 'SSHFS write probe content did not read back correctly\n' >&2
    exit 1
  fi
  rm -- "$write_probe_path"
  removed=0
  for _ in $(seq 1 10); do
    if [[ ! -e "$write_probe_path" ]]; then
      removed=1
      break
    fi
    sleep 0.1
  done
  if ((removed == 0)); then
    printf 'SSHFS write probe still exists after removal\n' >&2
    exit 1
  fi
  write_probe_path=
  printf 'PASS: SSHFS created, read, and removed a temporary file in localhost:/tmp\n'
elif ! grep -q '^NAME=' "$mount_path/os-release"; then
  printf 'SSHFS mount did not return /etc/os-release\n' >&2
  exit 1
fi

if [[ -n "$document_lease_probe" ]]; then
  lease_probe_directory=$(mktemp -d \
    "${TMPDIR:-/tmp}/plainroot-editor-mount-lease.XXXXXX")
  lease_probe_release=$lease_probe_directory/release
  lease_probe_output=$lease_probe_directory/output
  "$document_lease_probe" "$mount_path/os-release" "$lease_probe_release" \
    >"$lease_probe_output" 2>&1 &
  lease_probe_pid=$!
  probe_ready=0
  for _ in $(seq 1 100); do
    if grep -q '^READY$' "$lease_probe_output"; then
      probe_ready=1
      break
    fi
    if ! kill -0 "$lease_probe_pid" 2>/dev/null; then
      cat "$lease_probe_output" >&2
      printf 'Editor document did not acquire its filesystem lease\n' >&2
      exit 1
    fi
    sleep 0.1
  done
  if ((probe_ready == 0)); then
    cat "$lease_probe_output" >&2
    printf 'Timed out waiting for Editor document filesystem lease\n' >&2
    exit 1
  fi

  busy_disconnect_id=$(busctl --address="$bus_address" --json=short call \
    "$network_name" "$network_path" "$network_interface" \
    DisconnectSftp s "$mount_id" |
    python3 -c 'import json,sys; print(json.load(sys.stdin)["data"][0])')
  poll_operation_error "$busy_disconnect_id" 10 35
  if [[ -z "$(findmnt -rn --mountpoint "$mount_path")" ]] ||
     ! grep -q '^NAME=' "$mount_path/os-release"; then
    printf 'Busy disconnect removed or invalidated the leased SSHFS mount\n' >&2
    exit 1
  fi
  touch "$lease_probe_release"
  wait "$lease_probe_pid"
  lease_probe_pid=
  if ! grep -q '^RELEASED$' "$lease_probe_output"; then
    cat "$lease_probe_output" >&2
    printf 'Editor document did not release its filesystem lease\n' >&2
    exit 1
  fi
  rm -rf -- "$lease_probe_directory"
  lease_probe_directory=
  printf 'PASS: Editor document lease made Networkd report BUSY; the mount remained readable until the document released it\n'
fi

if [[ "$stop_graphical_session_mode" == 1 ]]; then
  mount_unit="plainroot-sftp-${mount_id}.service"
  part_of=$(systemctl --user show "$mount_unit" -p PartOf --value)
  if [[ "$part_of" != *graphical-session.target* ]]; then
    printf '%s is not tied to graphical-session.target: %s\n' \
      "$mount_unit" "$part_of" >&2
    exit 1
  fi
  tested_mount_path=$mount_path
  restore_hyprland_session_target=1
  systemctl --user stop graphical-session.target
  wait_for_mount_teardown "$tested_mount_path"
  if systemctl --user is-active --quiet graphical-session.target; then
    printf 'graphical-session.target remained active after stop\n' >&2
    exit 1
  fi
  mount_id=
  mount_path=
  systemctl --user start hyprland-session.target
  if ! systemctl --user is-active --quiet hyprland-session.target ||
     ! systemctl --user is-active --quiet graphical-session.target; then
    printf 'Hyprland graphical-session targets did not return to active state\n' >&2
    exit 1
  fi
  restore_hyprland_session_target=0
  printf 'PASS: stopping graphical-session.target removed the production SSHFS mount and Networkd catalog entry; the Hyprland session targets were restored active\n'
  exit 0
fi

if [[ "${PLAINROOT_TEST_STOP_MOUNT_UNIT:-0}" == 1 ]]; then
  mount_unit="plainroot-sftp-${mount_id}.service"
  part_of=$(systemctl --user show "$mount_unit" -p PartOf --value)
  if [[ "$part_of" != *graphical-session.target* ]]; then
    printf '%s is not tied to graphical-session.target: %s\n' \
      "$mount_unit" "$part_of" >&2
    exit 1
  fi
  tested_mount_path=$mount_path
  systemctl --user stop "$mount_unit"
  wait_for_mount_teardown "$tested_mount_path"
  mount_id=
  mount_path=
  printf 'PASS: stopping the production SSHFS transient unit removed its mount and Networkd catalog entry; PartOf=graphical-session.target is active\n'
  exit 0
fi

disconnect_id=$(busctl --address="$bus_address" --json=short call \
  "$network_name" "$network_path" "$network_interface" \
  DisconnectSftp s "$mount_id" |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["data"][0])')
tested_mount_path=$mount_path
poll_operation "$disconnect_id" 20
disconnect_id=
mount_id=
mount_path=
if findmnt -rn --mountpoint "$tested_mount_path" | grep -q .; then
  printf 'A SSHFS mount remains after Networkd disconnect\n' >&2
  exit 1
fi

if [[ "$reuse_networkd_mode" == 1 ]]; then
  if [[ "$write_probe_mode" == 1 ]]; then
    printf 'PASS: reused the existing Networkd, mounted localhost:/tmp read/write, and disconnected\n'
  else
    printf 'PASS: reused the existing Networkd, mounted localhost:/etc, read /etc/os-release, and disconnected\n'
  fi
elif [[ "$default_identity_mode" == 1 ]]; then
  if [[ "$write_probe_mode" == 1 ]]; then
    printf 'PASS: user-systemd Networkd used the default SSH identity, mounted localhost:/tmp read/write, and disconnected\n'
  else
    printf 'PASS: user-systemd Networkd used the default SSH identity, mounted localhost:/etc, read /etc/os-release, and disconnected\n'
  fi
else
  if [[ "$write_probe_mode" == 1 ]]; then
    printf 'PASS: user-systemd Networkd inherited SSH_AUTH_SOCK, mounted localhost:/tmp read/write, and disconnected\n'
  else
    printf 'PASS: user-systemd Networkd inherited SSH_AUTH_SOCK, mounted localhost:/etc, read /etc/os-release, and disconnected\n'
  fi
fi
