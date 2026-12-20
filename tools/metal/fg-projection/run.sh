#!/bin/sh
# Apple Silicon, macOS 26+ and its SDK. Only generated inputs, no Wine.
set -eu
cd "$(dirname "$0")"
case "${1:-}" in
    '') time=0 ;;
    --time) time=1 ;;
    *) echo "usage: $0 [--time]" >&2; exit 2 ;;
esac
tmp=$(mktemp -d)
trap 'rm -f "$tmp/probe"; rmdir "$tmp"' EXIT
for shape in ADAPTIVE BALANCED QUALITY WQHD; do
    /usr/bin/clang -O3 -Wall -Wextra -Werror -fobjc-arc -D"$shape" -mmacosx-version-min=26.0 \
        -framework Metal -framework MetalFX -framework Foundation probe.m -o "$tmp/probe"
    MTL_DEBUG_LAYER=1 "$tmp/probe" 0
    if [ "$time" = 1 ]; then
        MTL_DEBUG_LAYER=0 "$tmp/probe" 1
    fi
done
