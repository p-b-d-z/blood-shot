#!/bin/sh
# Verify the BloodShot build:
#   - Blood dead-code + repository anti-slop lint gate and its unit tests
#   - Blood check, test and build
#   - binary exists and links all shared libraries
set -eu
root=$(CDPATH= cd -- "$(dirname -- "$0")/.." && pwd)
cd "$root"

echo "== Blood gates"
if ! node --version >/dev/null 2>&1; then
    echo "error: node is required for the anti-slop lint gate" >&2
    exit 1
fi
"$root/scripts/blood-version.sh" check
node tools/blood-lint/cli.mjs
node tools/blood-lint/cli.mjs --debt
node --test tests/anti-slop.test.mjs
node --test tests/lint-policy.test.mjs
node --test tests/blood-version.test.mjs
"$root/scripts/blood.sh" check
"$root/scripts/blood.sh" test
mkdir -p dist
"$root/scripts/blood.sh" build bloodshot.main -o dist/bloodshot
chmod +x dist/bloodshot

echo "== binary shared libraries"
libs=$(ldd ./dist/bloodshot)
if printf '%s\n' "$libs" | grep -q 'not found'; then
    echo "FAIL: unresolved dependency found in ldd output" >&2
    printf '%s\n' "$libs" >&2
    exit 1
fi
echo "ok: all shared libraries resolve"
echo "== done"
