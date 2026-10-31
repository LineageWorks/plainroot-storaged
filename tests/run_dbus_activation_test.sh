#!/bin/bash
set -euo pipefail

binary=${1:?usage: run_dbus_activation_test.sh PLAINROOT_STORAGED}
temporary_root=$(mktemp -d "${TMPDIR:-/tmp}/plainroot-storaged-activation.XXXXXX")
trap 'rm -rf -- "$temporary_root"' EXIT

data_home="$temporary_root/data"
service_dir="$data_home/dbus-1/services"
wrapper="$temporary_root/start-storaged"
service_file="$service_dir/org.plainroot.Storaged.service"
mkdir -p "$service_dir"

cat >"$wrapper" <<'EOF'
#!/bin/sh
DBUS_SYSTEM_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-${DBUS_STARTER_ADDRESS:-}}" \
  exec "$1"
EOF
chmod +x "$wrapper"
printf '[D-BUS Service]\nName=org.plainroot.Storaged\nExec=%s %s\n' \
  "$wrapper" "$binary" >"$service_file"

XDG_DATA_HOME="$data_home" dbus-run-session -- bash -eu -c '
  response_file=$1
  ready=0
  for _ in $(seq 1 100); do
    if timeout 1s busctl --user call org.plainroot.Storaged \
      /org/plainroot/Storaged org.plainroot.Storaged1 GetSnapshot \
      >"$response_file" 2>&1; then
      ready=1
      break
    fi
    sleep 0.02
  done
  if [[ "$ready" != 1 ]]; then
    echo "FAIL: D-Bus did not activate storaged: $(cat "$response_file")" >&2
    exit 1
  fi
  echo "plainroot-storaged private D-Bus activation: passed"
' _ "$temporary_root/response"
