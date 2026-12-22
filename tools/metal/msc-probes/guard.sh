#!/bin/bash
# Times translated DXIL with and without WINMAC_SHADER_GUARD's pass on the Apple GPU. Set MSC_LIB or WINE.
set -eu
cd "$(dirname "$0")/../../.."
res="$(dirname "${WINE:-/nonexistent/bin/wine}")/../lib/external/D3DMetal.framework/Versions/A/Resources"
export MSC_LIB="${MSC_LIB:-$res/libmetalirconverter.dylib}"
test -r "$MSC_LIB" || { echo "Set MSC_LIB to libmetalirconverter.dylib" >&2; exit 1; }
out=$(mktemp -d)
trap 'rm -rf "$out"' EXIT
WINMAC_GUARD_TEST_DIR="$out" cargo test --locked -q -p winmac-shader --lib guarded_work_goes_behind_a_branch >/dev/null
xcrun clang -arch x86_64 -fobjc-arc -O2 -framework Metal -framework Foundation \
    tools/metal/msc-probes/guard.m -o "$out/probe"
cd "$out"
./probe plain.dxil guarded.dxil
