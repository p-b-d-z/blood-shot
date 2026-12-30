#!/bin/sh
# Build BloodShot into dist/bloodshot.
# Needs Blood 0.0.28+ on PATH (https://github.com/anomalyco/blood) and a Clang
# that can build pkg/ui (see README.md). Set BLOOD_CC if it is not the default.
set -eu
cd "$(dirname "$0")/.."

BLOOD="$PWD/scripts/blood.sh"
if ! "$BLOOD" --version >/dev/null 2>&1; then
    echo "blood is not installed; run: curl -fsSL https://blood-lang.org/install.sh | sh" >&2
    exit 1
fi

if [ -z "${BLOOD_CC:-}" ]; then
    # Prefer the full UI sysroot wrapper used by this workspace; on a normal
    # machine with the dev packages installed, use the local fallback wrapper.
    if [ -x /tmp/opencode/bin/blood-clang ]; then
        export BLOOD_CC=/tmp/opencode/bin/blood-clang
    elif [ -x "$PWD/scripts/blood-clang" ]; then
        export BLOOD_CC="$PWD/scripts/blood-clang"
    fi
fi

mkdir -p dist
"$BLOOD" pkg lock
"$BLOOD" check
"$BLOOD" test
"$BLOOD" build bloodshot.main -o dist/bloodshot
chmod +x dist/bloodshot
# Best-effort desktop integration for the freshly built executable (icon theme, launcher, GVfs icon).
chmod +x scripts/install-desktop.sh
"$PWD/scripts/install-desktop.sh" "$PWD/dist/bloodshot"
echo "built dist/bloodshot"
