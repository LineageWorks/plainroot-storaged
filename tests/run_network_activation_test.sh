#!/usr/bin/env bash
set -euo pipefail

if (($# != 4)); then
  printf 'usage: %s NETWORKD DBUS_SERVICE USER_SERVICE TEST_BINARY\n' \
    "${0##*/}" >&2
  exit 2
fi

networkd=$1
installed_dbus_service=$2
installed_user_service=$3
test_binary=$4
temporary_root=$(mktemp -d "${TMPDIR:-/tmp}/plainroot-networkd-activation.XXXXXX")
trap 'rm -rf -- "$temporary_root"' EXIT

service_dir="$temporary_root/data/dbus-1/services"
runtime_dir="$temporary_root/runtime"
mkdir -p "$service_dir" "$runtime_dir"
chmod 0700 "$runtime_dir"

grep -Fxq 'Name=org.plainroot.Networkd' "$installed_dbus_service"
grep -Fxq 'SystemdService=plainroot-networkd.service' \
  "$installed_dbus_service"
grep -Fxq 'Type=dbus' "$installed_user_service"
grep -Fxq 'BusName=org.plainroot.Networkd' "$installed_user_service"
grep -Eq '^ExecStart=/[^[:space:]]*/plainroot-networkd$' \
  "$installed_user_service"
grep -Fxq 'NoNewPrivileges=yes' "$installed_user_service"
grep -Fxq 'RestrictAddressFamilies=AF_UNIX' "$installed_user_service"

# Preserve the generated activation descriptor while pointing Exec at the
# uninstalled build binary. The private bus uses the non-systemd Exec fallback;
# the generated SystemdService unit is checked separately above.
awk -v networkd="$networkd" '
  /^Exec=/ { print "Exec=" networkd; next }
  { print }
' "$installed_dbus_service" \
  > "$service_dir/org.plainroot.Networkd.service"

XDG_DATA_HOME="$temporary_root/data" \
XDG_RUNTIME_DIR="$runtime_dir" \
dbus-run-session -- "$test_binary"
