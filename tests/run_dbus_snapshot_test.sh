#!/bin/bash
set -euo pipefail

binary=${1:?usage: run_dbus_snapshot_test.sh PLAINROOT_STORAGED}
mode=${2:-session}

dbus-run-session -- bash -eu -c '
  binary=$1
  mode=$2
  case "$mode" in
    session)
      "$binary" --session &
      ;;
    system-address)
      DBUS_SYSTEM_BUS_ADDRESS="$DBUS_SESSION_BUS_ADDRESS" "$binary" &
      ;;
    *)
      echo "unknown test mode: $mode" >&2
      exit 2
      ;;
  esac
  service_pid=$!
  monitor_pid=
  monitor_log=$(mktemp)
  cleanup() {
    if [[ -n "$monitor_pid" ]]; then
      kill "$monitor_pid" 2>/dev/null || true
      wait "$monitor_pid" 2>/dev/null || true
    fi
    kill "$service_pid" 2>/dev/null || true
    wait "$service_pid" 2>/dev/null || true
    rm -f "$monitor_log"
  }
  trap cleanup EXIT

  ready=0
  for _ in $(seq 1 100); do
    if busctl --user introspect org.plainroot.Storaged \
      /org/plainroot/Storaged org.plainroot.Storaged1 >/dev/null 2>&1; then
      ready=1
      break
    fi
    sleep 0.02
  done
  if [[ "$ready" != 1 ]]; then
    echo "FAIL: storaged did not own its session-bus name" >&2
    exit 1
  fi

  contract=$(busctl --user introspect org.plainroot.Storaged \
    /org/plainroot/Storaged org.plainroot.Storaged1)
  grep -q "GetSnapshot" <<<"$contract"
  grep -q "RequestRefresh" <<<"$contract"
  grep -q "SnapshotChanged" <<<"$contract"
  grep -q "MountVolume" <<<"$contract"
  grep -q "UnmountMount" <<<"$contract"
  grep -q "GetOperation" <<<"$contract"
  grep -q "CancelOperation" <<<"$contract"
  grep -q "OperationChanged" <<<"$contract"
  expected_signature="txuua(ayayayayu)a(ayayayaytuuu)a(ayayayayayu)a(ayayayayttuuu)"
  if [[ "$contract" != *"$expected_signature"* ]]; then
    echo "FAIL: D-Bus snapshot signature changed unexpectedly" >&2
    echo "$contract" >&2
    exit 1
  fi

  snapshot_ready=0
  snapshot_error=
  for _ in $(seq 1 100); do
    if snapshot_error=$(busctl --user call org.plainroot.Storaged \
      /org/plainroot/Storaged org.plainroot.Storaged1 GetSnapshot 2>&1); then
      snapshot_ready=1
      break
    fi
    sleep 0.02
  done
  if [[ "$snapshot_ready" != 1 ]]; then
    echo "FAIL: GetSnapshot never returned a catalog snapshot: $snapshot_error" >&2
    exit 1
  fi

  busctl --user call org.plainroot.Storaged /org/plainroot/Storaged \
    org.plainroot.Storaged1 RequestRefresh
  busctl --user monitor org.plainroot.Storaged >"$monitor_log" 2>&1 &
  monitor_pid=$!
  sleep 0.05
  busctl --user call org.plainroot.Storaged /org/plainroot/Storaged \
    org.plainroot.Storaged1 RequestRefresh >/dev/null
  signal_seen=0
  for _ in $(seq 1 100); do
    if grep -q "SnapshotChanged" "$monitor_log"; then
      signal_seen=1
      break
    fi
    sleep 0.02
  done
  if [[ "$signal_seen" != 1 ]]; then
    echo "FAIL: catalog refresh did not emit SnapshotChanged" >&2
    cat "$monitor_log" >&2
    exit 1
  fi
  echo "plainroot-storaged D-Bus snapshot bridge: passed"
' _ "$binary" "$mode"
