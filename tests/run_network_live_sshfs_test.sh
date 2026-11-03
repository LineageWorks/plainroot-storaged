#!/usr/bin/env bash
set -euo pipefail

test_binary=${1:?usage: run_network_live_sshfs_test.sh TEST_BINARY}

for command_name in sshfs fusermount3 unshare dbus-run-session ssh; do
  if ! command -v "$command_name" >/dev/null 2>&1; then
    printf 'SKIP: required command is unavailable: %s\n' "$command_name" >&2
    exit 77
  fi
done

ssh_username=${PLAINROOT_TEST_SSH_USER:-$(id -un)}
ssh_home=${HOME:?HOME must name the SSH home directory}
if [[ -z "${SSH_AUTH_SOCK:-}" || ! -S "$SSH_AUTH_SOCK" ]]; then
  printf 'SKIP: SSH_AUTH_SOCK must name an available agent socket\n' >&2
  exit 77
fi
if [[ ! -r "$ssh_home/.ssh/known_hosts" ]]; then
  printf 'SKIP: expected readable known-hosts file under %s/.ssh\n' "$ssh_home" >&2
  exit 77
fi
if ! ssh -F /dev/null -l "$ssh_username" \
    -o "IdentityAgent=$SSH_AUTH_SOCK" -o IdentityFile=none \
    -o IdentitiesOnly=no -o BatchMode=yes -o StrictHostKeyChecking=yes \
    -o "UserKnownHostsFile=$ssh_home/.ssh/known_hosts" \
    -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=5 localhost true; then
  printf 'SKIP: agent-backed strict-host-key SSH to localhost is unavailable\n' >&2
  exit 77
fi

runtime_directory=$(mktemp -d "${TMPDIR:-/tmp}/plainroot-network-live.XXXXXX")
chmod 700 "$runtime_directory"
trap 'rm -rf -- "$runtime_directory"' EXIT

sshfs_binary=$(command -v sshfs)
fusermount_binary=$(command -v fusermount3)
sshfs_wrapper="$runtime_directory/sshfs-with-user-agent"
cat >"$sshfs_wrapper" <<EOF
#!/bin/sh
exec "$sshfs_binary" -o 'ssh_command=/usr/bin/ssh -F /dev/null -o IdentityAgent=$SSH_AUTH_SOCK -o IdentityFile=none -o IdentitiesOnly=no -o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile=$ssh_home/.ssh/known_hosts -o GlobalKnownHostsFile=/dev/null' "\$@"
EOF
chmod 700 "$sshfs_wrapper"

unshare --user --map-root-user --mount --fork \
  bash -c 'export XDG_RUNTIME_DIR="$1" PLAINROOT_NETWORK_TEST_ALLOW_ROOT=1; exec dbus-run-session -- "$2" --real-sshfs "$3" "$4" "$5"' \
  plainroot-network-live-test "$runtime_directory" "$test_binary" "$sshfs_wrapper" \
  "$fusermount_binary" "$ssh_username"
