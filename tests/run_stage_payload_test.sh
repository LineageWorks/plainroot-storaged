#!/usr/bin/env bash
set -Eeuo pipefail

ROOT_DIR="$(cd -- "$(dirname -- "${BASH_SOURCE[0]}")/../.." && pwd -P)"
STAGE_ROOT="${1:-$ROOT_DIR/.stage}"
if [[ "$STAGE_ROOT" != /* ]]; then
  STAGE_ROOT="$ROOT_DIR/$STAGE_ROOT"
fi

SOURCE_RULE="$ROOT_DIR/plainroot-storaged/data/plainroot-fuse.conf"
STAGED_RULE="$STAGE_ROOT/usr/lib/tmpfiles.d/plainroot-fuse.conf"

if [[ ! -f "$STAGED_RULE" ]]; then
  printf 'error: staged Storaged tmpfiles rule not found: %s\nRun `just stage` first.\n' \
    "$STAGED_RULE" >&2
  exit 1
fi

if ! cmp -s -- "$SOURCE_RULE" "$STAGED_RULE"; then
  printf 'error: staged FUSE tmpfiles rule differs from the source payload\n' >&2
  diff -u -- "$SOURCE_RULE" "$STAGED_RULE" >&2 || true
  exit 1
fi

printf 'Storaged FUSE tmpfiles rule is staged at /usr/lib/tmpfiles.d/plainroot-fuse.conf\n'
