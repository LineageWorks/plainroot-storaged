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

for command_name in busctl systemctl systemd-run ssh sshfs fusermount3 \
    python3 realpath stat findmnt sed seq sleep grep; do
  if ! command -v "$command_name" >/dev/null 2>&1; then
    printf 'SKIP: required command is unavailable: %s\n' "$command_name" >&2
    exit 77
  fi
done
if [[ ! -S "$runtime_directory/bus" ]] ||
   ! systemctl --user is-active --quiet default.target; then
  printf 'SKIP: an active user systemd manager and bus are required\n' >&2
  exit 77
fi
if busctl --address="$bus_address" --json=short call \
    org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus \
    NameHasOwner s "$network_name" |
    python3 -c 'import json,sys; raise SystemExit(0 if json.load(sys.stdin)["data"][0] else 1)'; then
  printf 'SKIP: Networkd already owns %s on the user bus\n' "$network_name" >&2
  exit 77
fi
if [[ -z "${SSH_AUTH_SOCK:-}" || ! -S "$SSH_AUTH_SOCK" ]]; then
  printf 'SKIP: SSH_AUTH_SOCK must name an available agent socket\n' >&2
  exit 77
fi
if [[ ! -r "$ssh_home/.ssh/known_hosts" ]]; then
  printf 'SKIP: expected readable known-hosts file under %s/.ssh\n' \
    "$ssh_home" >&2
  exit 77
fi
if ! ssh -F /dev/null -l "$ssh_username" \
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
networkd_unit="plainroot-network-live-$$"
old_agent_socket=$(systemctl --user show-environment |
  sed -n 's/^SSH_AUTH_SOCK=//p')
networkd_started=0
operation_id=
mount_id=
mount_path=
cleanup() {
  local saved_status=$?
  set +e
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
  if [[ -n "$old_agent_socket" ]]; then
    systemctl --user set-environment \
      "SSH_AUTH_SOCK=$old_agent_socket" >/dev/null 2>&1
  else
    systemctl --user unset-environment SSH_AUTH_SOCK >/dev/null 2>&1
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
trap cleanup EXIT
trap 'exit 130' INT
trap 'exit 143' TERM

systemctl --user import-environment SSH_AUTH_SOCK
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
if ! busctl --address="$bus_address" --json=short call \
    org.freedesktop.DBus /org/freedesktop/DBus org.freedesktop.DBus \
    NameHasOwner s "$network_name" |
    python3 -c 'import json,sys; raise SystemExit(0 if json.load(sys.stdin)["data"][0] else 1)'; then
  printf 'The transient Networkd service did not acquire its D-Bus name\n' >&2
  exit 1
fi

operation_id=$(busctl --address="$bus_address" --json=short call \
  "$network_name" "$network_path" "$network_interface" \
  ConnectSftp ssqs localhost "$ssh_username" 22 /etc |
  python3 -c 'import json,sys; print(json.load(sys.stdin)["data"][0])')
poll_operation "$operation_id" 30
operation_id=
if [[ -z "$mount_id" || -z "$mount_path" ]]; then
  printf 'Networkd succeeded without returning a mount identity and path\n' >&2
  exit 1
fi
if ! grep -q '^NAME=' "$mount_path/os-release"; then
  printf 'SSHFS mount did not return /etc/os-release\n' >&2
  exit 1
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

printf 'PASS: user-systemd Networkd inherited SSH_AUTH_SOCK, mounted localhost:/etc, read /etc/os-release, and disconnected\n'
