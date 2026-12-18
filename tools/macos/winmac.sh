#!/bin/sh
# Builds WinMac for Windows and runs it on macOS under CrossOver Wine with
# Apple's D3DMetal. Arguments go to winmac.exe, for example:
#   tools/macos/winmac.sh config
#   tools/macos/winmac.sh run --execute <path to the game's executable>
# WINE defaults to the Wine that tools/macos/build-crossover-wine.sh builds:
# this checkout's own (target/wine-cx), else the one behind the space-free
# link in ~/Library/Caches/winmac-macos. Every checkout's setup points that
# link at its own target/, so it names whichever ran setup last; only the
# build needs it.
# WINMAC_DIAGNOSTICS=1 builds with the diagnostics feature (debug logs,
# black-frame reports, frame capture and the other debugging switches).
set -e
# Resolve a caller-supplied relative path before entering the checkout.
case "${WINE:-}" in
    ''|/*) ;;
    *) WINE="$PWD/$WINE" ;;
esac
case "${WINMAC_VISE_DIR:-}" in
    ''|/*) ;;
    *) WINMAC_VISE_DIR="$PWD/$WINMAC_VISE_DIR" ;;
esac
cd "$(dirname "$0")/../.."
ROOT="$PWD"
TARGET=x86_64-pc-windows-gnullvm
export PATH="/opt/homebrew/opt/rustup/bin:$PATH"
if [ -z "${WINE:-}" ]; then
    WINE="$ROOT/target/wine-cx/bin/wine"
    [ -x "$WINE" ] || WINE="$HOME/Library/Caches/winmac-macos/target/wine-cx/bin/wine"
fi
[ -x "$WINE" ] || { echo "no Wine at $WINE: run tools/macos/build-crossover-wine.sh first" >&2; exit 1; }
[ -d "$(dirname "$WINE")/../lib/external/D3DMetal.framework" ] || {
    echo "D3DMetal is missing: copy the redist/lib folder of Apple's evaluation environment over $(dirname "$WINE")/../lib" >&2
    exit 1
}
# The 64-thread argument clamp is compiled at build time with the DXC that
# D3DMetal ships: CrossOver's own compiler refuses it, and without it the
# one-thread form runs instead. A WINMAC_HELPER_DXC already set wins.
DXC_LIB="$(dirname "$WINE")/../lib/external/D3DMetal.framework/Versions/A/Resources/libdxcompiler.dylib"
if [ -z "${WINMAC_HELPER_DXC:-}" ] && [ -f "$DXC_LIB" ]; then
    # A build product of this checkout, as its target/ holds them.
    helper="$ROOT/target/dxc-d3dmetal"
    mkdir -p "$ROOT/target"
    if [ ! -x "$helper" ] || [ tools/macos/dxc-d3dmetal.sh -nt "$helper" ]; then
        sh tools/macos/dxc-d3dmetal.sh "$helper" || helper=
    fi
    if [ -n "$helper" ]; then
        export DXC_LIB WINMAC_HELPER_DXC="$helper"
    fi
fi
# CrossOver can run a Windows program as a named link to wine-preloader.
# MetalFX temporal upscaling checks that the running process has a valid code signature.
# Check all launchers on every start, including after a source build of Wine.
wine_loader="$(dirname "$WINE")/../lib/wine/x86_64-unix/wine"
for loader in "$WINE" "$wine_loader" "$wine_loader-preloader"; do
    [ -f "$loader" ] || continue
    codesign --verify "$loader" 2> /dev/null || codesign -f -s - "$loader" > /dev/null 2>&1 ||
        echo "winmac.sh: could not sign $loader; MetalFX temporal upscaling will fall back to spatial" >&2
done
# Ask Cargo where it builds executables, including any configured target directory.
metadata=$(cargo metadata --format-version 1 --no-deps)
target_dir=$(printf '%s\n' "$metadata" | /usr/bin/plutil -extract target_directory raw -o - -)

ensure_windows_build() {
    [ -z "${_WINMAC_WIN_BUILT:-}" ] || return 0
    if [ "${WINMAC_DIAGNOSTICS:-0}" = 1 ]; then
        cargo build --quiet --release -p winmac --features diagnostics --target "$TARGET"
    else
        cargo build --quiet --release -p winmac --target "$TARGET"
    fi
    _WINMAC_WIN_BUILT=1
}

# Native ARM64 offline prebuilder: runs Stage-1 Rust DXIL and Stage-3 Metal 4
# natively on Apple Silicon (zero Wine / zero Rosetta), spawning the x86_64
# winmac-msc-worker pool for Stage-2 libmetalirconverter. Set WINMAC_NATIVE_PREBUILD=0
# to force Wine winmac.exe instead.
NATIVE_WINMAC=
ensure_native_prebuilder() {
    [ "${WINMAC_GPU:-}" = metal ] || return 1
    [ "${WINMAC_NATIVE_PREBUILD:-1}" != 0 ] || return 1
    [ "$(uname -m)" = arm64 ] || return 1
    _dylib="${WINMAC_METAL_DYLIB:-}"
    if [ -z "$_dylib" ] && [ -n "${WINMAC_METAL_DLL:-}" ]; then
        _dll_posix=$(printf '%s' "$WINMAC_METAL_DLL" | sed 's/^[Zz]://' | tr '\\' '/')
        _dylib="$(dirname "$(dirname "$_dll_posix")")/arm64-unix/winmac_metal.dylib"
    fi
    if [ -z "$_dylib" ] || [ ! -f "$_dylib" ]; then
        _dylib="$ROOT/target/metal/arm64-unix/winmac_metal.dylib"
    fi
    [ -f "$_dylib" ] || return 1
    if [ -z "${WINMAC_MSC_LIB:-}" ]; then
        _msc="$(dirname "$WINE")/../lib/external/D3DMetal.framework/Versions/A/Resources/libmetalirconverter.dylib"
        [ -f "$_msc" ] && export WINMAC_MSC_LIB="$_msc"
    fi
    if [ -z "${_WINMAC_NATIVE_BUILT:-}" ]; then
        cargo build --quiet --release -p winmac || return 1
        _WINMAC_NATIVE_BUILT=1
    fi
    [ -x "$target_dir/release/winmac" ] || return 1
    export WINMAC_METAL_DYLIB="$_dylib"
    NATIVE_WINMAC="$target_dir/release/winmac"
    return 0
}
# WINMAC_SET=<name> reads the switches in tools/macos/sets/<name>.txt (one
# NAME=value a line, # comments), as a named set testers can compare runs by.
# A variable already set in the environment wins over the set.
if [ -n "${WINMAC_SET:-}" ]; then
    case "$WINMAC_SET" in
        *[!A-Za-z0-9_-]*) echo "WINMAC_SET names a file in tools/macos/sets: $WINMAC_SET" >&2; exit 1 ;;
    esac
    applied=
    set_file="$ROOT/tools/macos/sets/$WINMAC_SET.txt"
    [ -f "$set_file" ] || { echo "no switch set $WINMAC_SET: the sets are $(ls "$ROOT/tools/macos/sets" | sed 's/\.txt$//' | tr '\n' ' ')" >&2; exit 1; }
    while IFS= read -r line || [ -n "$line" ]; do
        case "$line" in
            ''|'#'*) continue ;;
        esac
        name=${line%%=*}
        case "$name" in
            WINMAC_*|WINE*) ;;
            *) echo "$set_file: not a WINMAC_ or WINE variable: $line" >&2; exit 1 ;;
        esac
        if ! printenv "$name" > /dev/null; then
            export "$name=${line#*=}"
        fi
        applied="${applied:+$applied }$name=$(printenv "$name")"
    done < "$set_file"
    echo "switch set $WINMAC_SET: $applied" >&2
fi
export WINEPREFIX="${WINEPREFIX:-$ROOT/target/wineprefix-play}"
export WINEDEBUG="${WINEDEBUG:--all}"
export WINEDLLOVERRIDES="mscoree,mshtml=;winedbg.exe=d;d3d12,d3d12core,dxgi=b${WINEDLLOVERRIDES:+;$WINEDLLOVERRIDES}"
# Wine prefers raw HID for Sony pads, hiding them from XInput. Use SDL in our
# dedicated play prefix only. Respect an existing explicit choice (including 0).
if [ "$WINEPREFIX" = "$ROOT/target/wineprefix-play" ] &&
   { [ -f "$(dirname "$WINE")/../lib/libSDL2-2.0.0.dylib" ] || [ -f "$(dirname "$WINE")/../lib64/libSDL2-2.0.0.dylib" ]; } &&
   [ "${WINMAC_HOST_PADS:-1}" != 0 ] &&
   { [ "${1:-}" = --version ] || [ "${1:-}" = run ]; } &&
   ! grep -qi '^"DisableHidraw"=' "$WINEPREFIX/system.reg" 2>/dev/null; then
    bus='HKLM\System\CurrentControlSet\Services\winebus'
    if ! "$WINE" reg query "$bus" /v DisableHidraw >/dev/null 2>&1; then
        if "$WINE" reg add "$bus" /v DisableHidraw /t REG_DWORD /d 1 /f >/dev/null; then
            echo "Enabled SDL controller input in WinMac. If your pad is missing, quit Wine and relaunch." >&2
        else
            echo "Could not enable SDL controller input. See docs/macos.md." >&2
        fi
    fi
fi
# Rosetta tells the game about AVX and AVX2, which it may check for.
export ROSETTA_ADVERTISE_AVX=1
# WINMAC_METAL=1: the native Metal bridge (docs/metal/). Builds the Mac-side
# dylib and injects it into Wine's process; winmac.exe connects to it through
# the file WINMAC_METAL_BOX names.
# Direct native ARM64 execution for offline `translate --cache`
# when WINMAC_GPU=metal (falls through to Wine if native prebuilder is unavailable).
if [ "${WINMAC_GPU:-}" = metal ]; then
    if [ "${1:-}" = translate ]; then
        for _a in "$@"; do
            if [ "$_a" = --cache ]; then
                if ensure_native_prebuilder; then
                    WINMAC_PREBUILD=1 exec "$NATIVE_WINMAC" "$@"
                fi
                break
            fi
        done
    fi
fi

# Save the raw POSIX exe path (for native ARM64 prewarm) before Wine Z:\ rewriting.
raw_exe="${3:-}"
# A macOS path is turned into the Wine one (Z: is the Mac's /): the title profile
# (WINMAC_TITLE_PROFILE), and any argument that names an existing file or folder.
case "${WINMAC_TITLE_PROFILE:-}" in /*) WINMAC_TITLE_PROFILE="Z:$(printf '%s' "$WINMAC_TITLE_PROFILE" | tr '/' '\\')"; export WINMAC_TITLE_PROFILE ;; esac
for arg in "$@"; do
    case "$arg" in
        /*) [ -e "$arg" ] && arg="Z:$(printf '%s' "$arg" | tr '/' '\\')" ;;
    esac
    set -- "$@" "$arg"
    shift
done
# Warm with the final launch environment, including the selected switch set.
# Resolve the pack after Wine path conversion using the launcher executable path.
start_prewarm_window() {
    [ "${WINMAC_PREWARM_WINDOW:-1}" != 0 ] || return 0
    _win="$ROOT/target/prewarm-window"
    _src="$ROOT/tools/macos/prewarm-window.swift"
    if [ ! -x "$_win" ] || [ "$_src" -nt "$_win" ]; then
        if ! swiftc -swift-version 5 "$_src" -o "$_win.$$" || ! mv -f "$_win.$$" "$_win"; then
            echo "Progress window unavailable. Continuing in the terminal." >&2
            return 0
        fi
    fi
    "$_win" "$1" "$$" </dev/null >/dev/null 2>&1 &
}

run_logged_step() {
    _log="$1"
    shift
    _rc_file=$(mktemp "${TMPDIR:-/tmp}/winmac-prebuild-rc.XXXXXX")
    _pid_file=$(mktemp "${TMPDIR:-/tmp}/winmac-prebuild-pid.XXXXXX")
    trap '
        _p=$(cat "$_pid_file" 2>/dev/null || true)
        [ -n "$_p" ] && kill "$_p" 2>/dev/null || true
        printf "\nWINMAC_END 130\n" >> "$_log"
        rm -f "$_rc_file" "$_pid_file"
        exit 130
    ' INT TERM
    {
        "$@" 2>&1 &
        _child=$!
        printf '%s\n' "$_child" > "$_pid_file"
        wait "$_child"
        printf '%s\n' "$?" > "$_rc_file"
    } | tee -i -a "$_log" >&2
    trap - INT TERM
    _rc=$(cat "$_rc_file" 2>/dev/null || echo 1)
    rm -f "$_rc_file" "$_pid_file"
    return "$_rc"
}

run_pack_pipelines_step() {
    _log="$1"
    _mode="$2"
    _jobs="$3"
    if [ -n "${NATIVE_WINMAC:-}" ]; then
        run_logged_step "$_log" env WINMAC_PREBUILD=1 WINMAC_PREWARM="$_mode" "$NATIVE_WINMAC" translate --cache --pipelines --jobs "$_jobs" "$native_pack"
    else
        ensure_windows_build
        run_logged_step "$_log" env WINMAC_PREBUILD=1 WINMAC_PREWARM="$_mode" "$WINE" "$target_dir/$TARGET/release/winmac.exe" translate --cache --pipelines --jobs "$_jobs" "$pack"
    fi
}

if [ "${1:-}" = run ] && [ "${2:-}" = --execute ] && [ "${WINMAC_GPU:-}" = metal ]; then
    mode=${WINMAC_PREWARM:-auto}
    case "$mode" in
        0) ;;
        auto|1|only|recent|pipelines|full)
            if [ -n "${WINMAC_PREWARM_JOBS:-}" ]; then
                jobs=$WINMAC_PREWARM_JOBS
            else
                ncpu=$(sysctl -n hw.ncpu 2>/dev/null || echo 4)
                mem_bytes=$(sysctl -n hw.memsize 2>/dev/null || echo 17179869184)
                mem_gb=$((mem_bytes / 1073741824))
                if [ "$mem_gb" -ge 24 ] 2>/dev/null && [ "$ncpu" -ge 4 ] 2>/dev/null; then
                    jobs=$ncpu
                elif [ "$ncpu" -ge 8 ] 2>/dev/null; then
                    jobs=8
                else
                    jobs=4
                fi
            fi
            case "$jobs" in ''|*[!0-9]*|0*) echo "Expected positive WINMAC_PREWARM_JOBS" >&2; exit 2 ;; esac
            pack=$(printf '%s' "$3" | tr '\\' '/')
            pack="${pack%/*}/shaders.rpf"
            native_pack=$(printf '%s' "$raw_exe" | sed 's/^[Zz]://' | tr '\\' '/')
            native_pack="${native_pack%/*}/shaders.rpf"
            if [ "$mode" = recent ] || [ "$mode" = pipelines ] || [ "$mode" = full ]; then
                if [ -n "${WINMAC_METAL_NO_CACHE+x}" ] || [ "${WINMAC_METAL_CACHE:-}" = 0 ]; then
                    echo "Metal pipeline preparation requires Metal caching" >&2
                    exit 2
                fi
                mkdir -p "$ROOT/target"
                prebuild_log=$(mktemp "$ROOT/target/prebuild.XXXXXXXX")
                echo "Metal pipeline preparation log: $prebuild_log" >&2
                if [ "$mode" = recent ]; then
                    printf 'WINMAC_STEPS 1\nWINMAC_STAGE pipelines\n' >> "$prebuild_log"
                else
                    printf 'WINMAC_STEPS 2\n' >> "$prebuild_log"
                    [ "$mode" = full ] && printf 'WINMAC_LAUNCH 1\n' >> "$prebuild_log"
                    printf 'WINMAC_STAGE shaders\n' >> "$prebuild_log"
                fi
                start_prewarm_window "$prebuild_log"
                ensure_native_prebuilder || true
                _rc=0
                run_pack_pipelines_step "$prebuild_log" "$mode" "$jobs" || _rc=$?
                printf '\nWINMAC_END %s\n' "$_rc" >> "$prebuild_log"
                [ "$_rc" -eq 0 ] || exit "$_rc"
                [ "$mode" = full ] || exit 0
            elif [ "$mode" = auto ] && { [ -n "${WINMAC_METAL_NO_CACHE+x}" ] || [ "${WINMAC_METAL_CACHE:-}" = 0 ]; }; then
                echo "Skipping shader preparation with caching disabled" >&2
            elif ensure_native_prebuilder; then
                if WINMAC_PREBUILD=1 WINMAC_PREWARM="$mode" bash tools/macos/prewarm-metal.sh "" "$NATIVE_WINMAC" "$native_pack" "$jobs" "${3:-}"; then
                    [ "$mode" != only ] || exit 0
                else
                    status=$?
                    [ "$mode" = auto ] || exit "$status"
                    echo "Shader preparation failed. Continuing with in-game translation." >&2
                fi
            else
                ensure_windows_build
                if WINMAC_PREBUILD=1 WINMAC_PREWARM="$mode" bash tools/macos/prewarm-metal.sh "$WINE" "$target_dir/$TARGET/release/winmac.exe" "$pack" "$jobs"; then
                    [ "$mode" != only ] || exit 0
                else
                    status=$?
                    [ "$mode" = auto ] || exit "$status"
                    echo "Shader preparation failed. Continuing with in-game translation." >&2
                fi
            fi
            ;;
        *) echo "Expected WINMAC_PREWARM=auto, 0, 1, only, recent, pipelines or full" >&2; exit 2 ;;
    esac
fi
ensure_windows_build
winmac_exe="$target_dir/$TARGET/release/winmac.exe"
# WINMAC_VISE=1 (or WINMAC_VISE_DIR=<dir>): run winmac.exe from a VISE mod
# directory (default target/vise) with Wine's xinput1_4 override so VISE's
# xinput1_4.dll proxy loads vise_core.dll and plugins.
if [ "${1:-}" = run ] && { [ "${WINMAC_VISE:-0}" = 1 ] || [ -n "${WINMAC_VISE_DIR:-}" ]; }; then
    vise_dir="${WINMAC_VISE_DIR:-$ROOT/target/vise}"
    [ -f "$vise_dir/xinput1_4.dll" ] && [ -f "$vise_dir/vise_core.dll" ] || {
        echo "winmac.sh: VISE not found in $vise_dir (expected xinput1_4.dll and vise_core.dll)" >&2
        exit 1
    }
    ln -f "$winmac_exe" "$vise_dir/winmac.exe" 2>/dev/null || cp -f "$winmac_exe" "$vise_dir/winmac.exe"
    winmac_exe="$vise_dir/winmac.exe"
    export WINEDLLOVERRIDES="${WINEDLLOVERRIDES};xinput1_4=n,b"
    echo "winmac.sh: VISE enabled in $vise_dir" >&2
fi
set --  "$WINE" "$winmac_exe" "$@"
if [ "${WINMAC_METAL:-0}" = 1 ]; then
    cargo build --quiet --release -p winmac-metal-host --target x86_64-apple-darwin
    export WINMAC_METAL_BOX="$target_dir/metal-box.txt"
    rm -f "$WINMAC_METAL_BOX" "${WINMAC_METAL_BOX%.txt}.claimed"
    set -- /usr/bin/env DYLD_INSERT_LIBRARIES="$target_dir/x86_64-apple-darwin/release/libwinmac_metal_host.dylib" "$@"
fi
exec "$@"
