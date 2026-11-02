#!/usr/bin/env bash
set -euo pipefail

if (($# != 2)); then
  printf 'usage: %s TEST_BINARY TEST_SERVICE\n' "${0##*/}" >&2
  exit 2
fi

test_binary=$1
service_binary=$2

if ! command -v unshare >/dev/null 2>&1 ||
   ! unshare --user --map-root-user --mount /bin/true >/dev/null 2>&1; then
  printf 'SKIP: user and mount namespaces are unavailable\n' >&2
  exit 77
fi

unshare --user --map-root-user --mount -- \
  dbus-run-session -- "$test_binary" "$service_binary"
