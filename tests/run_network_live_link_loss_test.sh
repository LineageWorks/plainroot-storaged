#!/usr/bin/env bash
set -euo pipefail

test_binary=${1:?usage: run_network_live_link_loss_test.sh TEST_BINARY}

for command_name in /usr/bin/sudo /usr/sbin/sshd /usr/bin/ssh-keygen /sbin/ip \
                    /usr/bin/sshfs /usr/bin/fusermount3 \
                    /usr/bin/unshare /usr/bin/dbus-run-session \
                    /usr/bin/timeout /usr/bin/mount; do
  if [[ ! -x "$command_name" ]]; then
    printf 'SKIP: required command is unavailable: %s\n' "$command_name" >&2
    exit 77
  fi
done

runtime_directory=$(mktemp -d /tmp/plainroot-network-link-loss.XXXXXX)
chmod 700 "$runtime_directory"
cleanup() {
  rm -rf -- "$runtime_directory"
}
trap cleanup EXIT

client_key="$runtime_directory/client_ed25519"
host_key="$runtime_directory/host_ed25519"
authorized_keys="$runtime_directory/authorized_keys"
known_hosts="$runtime_directory/known_hosts"
sshd_config="$runtime_directory/sshd_config"
port=2222
server_address=198.18.10.2
client_address=198.18.10.1

/usr/bin/ssh-keygen -q -t ed25519 -N '' -f "$client_key"
/usr/bin/ssh-keygen -q -t ed25519 -N '' -f "$host_key"
cp "$client_key.pub" "$authorized_keys"
chmod 600 "$authorized_keys"
awk -v host="$server_address" -v port="$port" \
  '{ print "[" host "]:" port " " $1 " " $2 }' \
  "$host_key.pub" >"$known_hosts"
chmod 600 "$known_hosts"

cat >"$sshd_config" <<EOF
Port $port
ListenAddress $server_address
HostKey $host_key
PidFile $runtime_directory/sshd.pid
AuthorizedKeysFile $authorized_keys
PermitRootLogin yes
PubkeyAuthentication yes
PasswordAuthentication no
KbdInteractiveAuthentication no
StrictModes no
AllowUsers root
LogLevel VERBOSE
Subsystem sftp internal-sftp
EOF

/usr/sbin/sshd -t -f "$sshd_config"

ssh_command="/usr/bin/ssh -F /dev/null -i $client_key -p $port -o IdentityAgent=none -o IdentitiesOnly=yes -o BatchMode=yes -o StrictHostKeyChecking=yes -o UserKnownHostsFile=$known_hosts -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=3"
sshfs_wrapper="$runtime_directory/sshfs-with-test-key"
printf '#!/bin/sh\nexec %q -o %q "$@"\n' /usr/bin/sshfs \
  "ssh_command=$ssh_command" >"$sshfs_wrapper"
chmod 700 "$sshfs_wrapper"

/usr/bin/sudo /usr/bin/timeout --signal=TERM 90s \
  /usr/bin/unshare --mount --net --fork \
  /bin/bash -c '
    set -euo pipefail
    sshd_config=$1
    client_key=$2
    known_hosts=$3
    sshfs_wrapper=$4
    fusermount_path=$5
    test_binary=$6
    port=$7
    server_address=$8
    client_address=$9

    /usr/bin/mount --make-rprivate /
    server_netns="plainroot-link-loss-server-$$"
    runtime_directory=""
    sshd_pid=""
    cleanup_namespace() {
      if [[ -n "$sshd_pid" ]]; then
        kill "$sshd_pid" 2>/dev/null || true
        wait "$sshd_pid" 2>/dev/null || true
      fi
      /sbin/ip netns del "$server_netns" 2>/dev/null || true
      if [[ -n "$runtime_directory" ]]; then
        rm -rf -- "$runtime_directory"
      fi
    }
    trap cleanup_namespace EXIT

    /sbin/ip netns add "$server_netns"
    /sbin/ip link add pr-client0 type veth peer name pr-server0
    /sbin/ip link set pr-server0 netns "$server_netns"
    /sbin/ip addr add "$client_address/30" dev pr-client0
    /sbin/ip link set pr-client0 up
    /sbin/ip -n "$server_netns" link set lo up
    /sbin/ip -n "$server_netns" addr add "$server_address/30" dev pr-server0
    /sbin/ip -n "$server_netns" link set pr-server0 up

    runtime_directory=$(/usr/bin/mktemp -d /tmp/plainroot-network-link-loss-runtime.XXXXXX)
    chmod 700 "$runtime_directory"
    /sbin/ip netns exec "$server_netns" /usr/sbin/sshd -D -e -f "$sshd_config" \
      >"$runtime_directory/sshd.log" 2>&1 &
    sshd_pid=$!

    ready=0
    for _ in {1..50}; do
      if /usr/bin/ssh -F /dev/null -i "$client_key" -p "$port" \
          -o IdentityAgent=none -o IdentitiesOnly=yes -o BatchMode=yes \
          -o StrictHostKeyChecking=yes -o "UserKnownHostsFile=$known_hosts" \
          -o GlobalKnownHostsFile=/dev/null -o ConnectTimeout=1 \
          "root@$server_address" true >/dev/null 2>&1; then
        ready=1
        break
      fi
      sleep 0.1
    done
    if [[ "$ready" != 1 ]]; then
      cat "$runtime_directory/sshd.log" >&2
      exit 1
    fi

    export XDG_RUNTIME_DIR="$runtime_directory"
    export PLAINROOT_NETWORK_TEST_ALLOW_ROOT=1
    /usr/bin/dbus-run-session -- "$test_binary" \
      --real-sshfs-link-loss "$sshfs_wrapper" "$fusermount_path" root \
      "$port" "$server_address"
  ' plainroot-network-link-loss "$sshd_config" "$client_key" \
    "$known_hosts" "$sshfs_wrapper" \
    /usr/bin/fusermount3 "$test_binary" "$port" "$server_address" \
    "$client_address"
