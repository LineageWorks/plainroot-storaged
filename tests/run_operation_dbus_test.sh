#!/bin/bash
set -euo pipefail

test_binary=${1:?usage: run_operation_dbus_test.sh TEST_BINARY PLAINROOT_STORAGED}
storaged_binary=${2:?usage: run_operation_dbus_test.sh TEST_BINARY PLAINROOT_STORAGED}

dbus-run-session -- "$test_binary" "$storaged_binary"
