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
if [[ ! -r "$ssh_home/.ssh/known_hosts" ]]; then
  printf 'SKIP: expected readable known-hosts file under %s/.ssh\n' "$ssh_home" >&2
  exit 77
fi

ssh_options=(-F /dev/null -l "$ssh_username" -o BatchMode=yes
  -o StrictHostKeyChecking=yes
  -o "UserKnownHostsFile=$ssh_home/.ssh/known_hosts"
  -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=5)
ssh_command='/usr/bin/ssh -F /dev/null'
use_agent=0
if [[ -n "${SSH_AUTH_SOCK:-}" && -S "$SSH_AUTH_SOCK" ]]; then
  agent_options=(-o "IdentityAgent=$SSH_AUTH_SOCK" -o IdentityFile=none
    -o IdentitiesOnly=no)
  if ssh "${ssh_options[@]}" "${agent_options[@]}" localhost true; then
    use_agent=1
    ssh_options+=("${agent_options[@]}")
    ssh_command+=" -o IdentityAgent=$SSH_AUTH_SOCK -o IdentityFile=none -o IdentitiesOnly=no"
  else
    unset SSH_AUTH_SOCK
  fi
fi

if ((use_agent == 0)); then
  ssh_options+=(-o IdentityAgent=none -o IdentitiesOnly=yes)
  ssh_command+=' -o IdentityAgent=none -o IdentitiesOnly=yes'
  identity_count=0
  for identity_name in id_ed25519 id_ecdsa id_rsa; do
    identity_path="$ssh_home/.ssh/$identity_name"
    if [[ -r "$identity_path" ]]; then
      ssh_options+=(-o "IdentityFile=$identity_path")
      ssh_command+=" -o IdentityFile=$identity_path"
      identity_count=$((identity_count + 1))
    fi
  done
  if ((identity_count == 0)); then
    printf 'SKIP: no supported default SSH identity file is readable\n' >&2
    exit 77
  fi
fi

if ! ssh "${ssh_options[@]}" localhost true; then
  printf 'SKIP: strict-host-key SSH with an agent or default identity is unavailable\n' >&2
  exit 77
fi

runtime_directory=$(mktemp -d "${TMPDIR:-/tmp}/plainroot-network-live.XXXXXX")
chmod 700 "$runtime_directory"
trap 'rm -rf -- "$runtime_directory"' EXIT

sshfs_binary=$(command -v sshfs)
fusermount_binary=$(command -v fusermount3)
sshfs_wrapper="$runtime_directory/sshfs-with-auth"
ssh_command+=" -o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile=$ssh_home/.ssh/known_hosts -o GlobalKnownHostsFile=/dev/null"
printf '#!/bin/sh\nexec %q -o %q "$@"\n' "$sshfs_binary" \
  "ssh_command=$ssh_command" >"$sshfs_wrapper"
chmod 700 "$sshfs_wrapper"

unshare --user --map-root-user --mount --fork \
  bash -c 'export XDG_RUNTIME_DIR="$1" PLAINROOT_NETWORK_TEST_ALLOW_ROOT=1; exec dbus-run-session -- "$2" --real-sshfs "$3" "$4" "$5"' \
  plainroot-network-live-test "$runtime_directory" "$test_binary" "$sshfs_wrapper" \
  "$fusermount_binary" "$ssh_username"
