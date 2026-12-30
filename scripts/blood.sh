#!/usr/bin/env bash
# Run the pinned Blood toolchain with a locally discoverable Clang.
# Override BLOOD and BLOOD_CC to use another installation.
set -euo pipefail

ROOT=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)

if [[ -n "${BLOOD:-}" ]]; then
  blood="$BLOOD"
elif command -v blood >/dev/null 2>&1; then
  blood="$(command -v blood)"
elif [[ -x "$HOME/.blood/bin/blood" ]]; then
  blood="$HOME/.blood/bin/blood"
elif [[ -x "$HOME/.blood/toolchains/v0.0.28/blood" ]]; then
  blood="$HOME/.blood/toolchains/v0.0.28/blood"
else
  echo "error: Blood 0.0.28 was not found. Set BLOOD or install it from https://github.com/anomalyco/blood/releases/tag/v0.0.28" >&2
  exit 127
fi

if [[ -n "${BLOOD_CC:-}" ]]; then
  cc="$BLOOD_CC"
elif [[ -x /tmp/opencode/bin/blood-clang ]]; then
  cc="/tmp/opencode/bin/blood-clang"
elif [[ -x "$ROOT/scripts/blood-clang" ]]; then
  cc="$ROOT/scripts/blood-clang"
else
  echo "error: clang was not found. Set BLOOD_CC to a C compiler." >&2
  exit 127
fi

export BLOOD_CC="$cc"
exec "$blood" "$@"
