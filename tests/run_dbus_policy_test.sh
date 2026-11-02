#!/bin/bash
set -euo pipefail

binary=${1:?usage: run_dbus_policy_test.sh PLAINROOT_STORAGED POLICY_FILE}
policy_file=${2:?usage: run_dbus_policy_test.sh PLAINROOT_STORAGED POLICY_FILE}
if (( EUID == 0 )); then
  echo "SKIP: policy denial must be tested from an unprivileged account"
  exit 77
fi
temporary_root=$(mktemp -d "${TMPDIR:-/tmp}/plainroot-storaged-policy.XXXXXX")
trap 'rm -rf -- "$temporary_root"' EXIT

service_dir="$temporary_root/services"
wrapper="$temporary_root/start-storaged"
config="$temporary_root/bus.conf"
service_file="$service_dir/org.plainroot.Storaged.service"
test_user=$(id -un)
mkdir -p "$service_dir"

cat >"$wrapper" <<'EOF'
#!/bin/sh
DBUS_SYSTEM_BUS_ADDRESS="${DBUS_SESSION_BUS_ADDRESS:-${DBUS_STARTER_ADDRESS:-}}" \
  exec "$1"
EOF
chmod +x "$wrapper"
printf '[D-BUS Service]\nName=org.plainroot.Storaged\nExec=%s %s\n' \
  "$wrapper" "$binary" >"$service_file"

cat >"$config" <<EOF
<!DOCTYPE busconfig PUBLIC
  "-//freedesktop//DTD D-BUS Bus Configuration 1.0//EN"
  "http://www.freedesktop.org/standards/dbus/1.0/busconfig.dtd">
<busconfig>
  <type>session</type>
  <listen>unix:tmpdir=$temporary_root</listen>
  <auth>EXTERNAL</auth>
  <policy context="default">
    <allow user="*"/>
    <deny own="*"/>
    <deny send_type="method_call"/>
    <allow send_type="signal"/>
    <allow send_requested_reply="true" send_type="method_return"/>
    <allow send_requested_reply="true" send_type="error"/>
    <allow receive_type="method_call"/>
    <allow receive_type="method_return"/>
    <allow receive_type="error"/>
    <allow receive_type="signal"/>
    <allow send_destination="org.freedesktop.DBus"
           send_interface="org.freedesktop.DBus"/>
    <allow send_destination="org.freedesktop.DBus"
           send_interface="org.freedesktop.DBus.Introspectable"/>
    <allow send_destination="org.freedesktop.DBus"
           send_interface="org.freedesktop.DBus.Properties"/>
  </policy>
  <policy user="$test_user">
    <allow own="org.plainroot.Storaged"/>
  </policy>
  <servicedir>$service_dir</servicedir>
  <include>$policy_file</include>
</busconfig>
EOF

dbus-run-session --config-file="$config" -- bash -eu -c '
  ready=0
  for _ in $(seq 1 100); do
    if timeout 1s busctl --user call org.plainroot.Storaged \
      /org/plainroot/Storaged org.plainroot.Storaged1 GetSnapshot \
      >/dev/null 2>&1; then
      ready=1
      break
    fi
    sleep 0.02
  done
  if [[ "$ready" != 1 ]]; then
    echo "FAIL: policy bus did not activate storaged or allow GetSnapshot" >&2
    exit 1
  fi

  error_file=$1
  if timeout 1s busctl --user call org.plainroot.Storaged \
    /org/plainroot/Storaged org.plainroot.Storaged1 RequestRefresh \
    >"$error_file" 2>&1; then
    echo "FAIL: unprivileged RequestRefresh was allowed" >&2
    exit 1
  fi
  if ! grep -Eiq "access denied|accessdenied|not authorized" "$error_file"; then
    echo "FAIL: RequestRefresh failed for an unexpected reason:" >&2
    cat "$error_file" >&2
    exit 1
  fi

  for method in MountVolume UnmountMount GetOperation CancelOperation; do
    if [[ "$method" == MountVolume ]]; then
      args=(ayb 0 false)
    else
      args=(ay 0)
    fi
    if timeout 1s busctl --user call org.plainroot.Storaged \
      /org/plainroot/Storaged org.plainroot.Storaged1 "$method" \
      "${args[@]}" >"$error_file" 2>&1; then
      echo "FAIL: invalid $method request unexpectedly succeeded" >&2
      exit 1
    fi
    if ! grep -Eiq "InvalidArgs|invalid storage operation request" \
      "$error_file"; then
      echo "FAIL: $method was blocked by bus policy or failed unexpectedly:" >&2
      cat "$error_file" >&2
      exit 1
    fi
  done
  echo "plainroot-storaged unprivileged D-Bus policy: passed"
' _ "$temporary_root/error"
