#!/bin/bash
set -euo pipefail

test_binary=${1:?usage: run_network_dbus_test.sh TEST_BINARY}
dbus-run-session -- "$test_binary"
