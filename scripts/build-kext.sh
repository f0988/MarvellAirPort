#!/bin/bash
# Build MarvellAirPort.kext.
#
# This script only runs on macOS: the kernel headers, the kernel C++ dialect
# (-fapple-kext) and the kext bundle linker all come from the Xcode SDK.  The
# portable core is built by CMake instead; here the same sources are compiled a
# second time WITHOUT MV_HOST_TEST so the freestanding branch is what ships.
#
# Usage: ./scripts/build-kext.sh [--verbose] [--keep-going]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build/kext"
BUNDLE="${BUILD}/MarvellAirPort.kext"
OBJ="${BUILD}/obj"
NAME="MarvellAirPort"
VERBOSE=0
KEEP_GOING=0
for arg in "$@"; do
    case "${arg}" in
        --verbose) VERBOSE=1 ;;
        --keep-going) KEEP_GOING=1 ;;
        *)
            echo "error: unknown argument: ${arg}" >&2
            echo "usage: $0 [--verbose] [--keep-going]" >&2
            exit 2
            ;;
    esac
done

if [ "$(uname -s)" != "Darwin" ]; then
    echo "error: a kernel extension can only be built on macOS (this is $(uname -s))." >&2
    echo "       the portable core is built with: cmake -S . -B build && cmake --build build" >&2
    exit 1
fi

PLIST_SRC="${ROOT}/src/kext/Info.plist"
if [ ! -f "${PLIST_SRC}" ]; then
    echo "error: ${PLIST_SRC} is missing; a kext without a bundle dictionary cannot load." >&2
    exit 1
fi

# Kernel IOKit classes (IOCommandGate, IOService, IOPCIDevice, ...) and the BSD
# KPI headers (<sys/kpi_mbuf.h>, <kern/clock.h>) are not on the default search
# path: they ship in Kernel.framework, never in the user-space IOKit.framework.
# Xcode puts it inside the macOS SDK; a machine with only a Kernel Debug Kit has
# it under /Library/Developer/KDKs.  Without adding Kernel.framework/Headers,
# <IOKit/IOCommandGate.h> matches the user-space IOKit framework (which has no
# such header) and the build stops with "file not found".
SDKROOT="$(xcrun --sdk macosx --show-sdk-path 2>/dev/null || true)"
KERNEL_FRAMEWORK=""
KERNEL_CANDIDATES=(
    "${SDKROOT}/System/Library/Frameworks/Kernel.framework"
    "$(xcode-select -p 2>/dev/null || true)/Platforms/MacOSX.platform/Developer/SDKs/MacOSX.sdk/System/Library/Frameworks/Kernel.framework"
)
for candidate in "${KERNEL_CANDIDATES[@]}"; do
    if [ -d "${candidate}/Headers/IOKit" ]; then
        KERNEL_FRAMEWORK="${candidate}"
        break
    fi
done
if [ -z "${KERNEL_FRAMEWORK}" ]; then
    KDK_ROOT="$(ls -d /Library/Developer/KDKs/KDK_*.kdk 2>/dev/null | sort -V | tail -n 1 || true)"
    if [ -n "${KDK_ROOT}" ] && [ -d "${KDK_ROOT}/System/Library/Frameworks/Kernel.framework/Headers/IOKit" ]; then
        KERNEL_FRAMEWORK="${KDK_ROOT}/System/Library/Frameworks/Kernel.framework"
    fi
fi
if [ -z "${KERNEL_FRAMEWORK}" ]; then
    echo "error: Kernel.framework headers not found." >&2
    echo "       looked in ${SDKROOT} and /Library/Developer/KDKs." >&2
    echo "       install a Kernel Debug Kit, or select an Xcode whose SDK ships them." >&2
    exit 1
fi

# Cheapest checks first: a misspelled core symbol or a wrong argument count costs
# a full SDK compile to find otherwise, and the checker runs in a second.
if command -v python3 >/dev/null 2>&1; then
    python3 "${ROOT}/scripts/check-surface.py"
else
    echo "warning: python3 not found; skipping the kext surface checks" >&2
fi

rm -rf "${BUILD}"
mkdir -p "${OBJ}" "${BUNDLE}/Contents/MacOS"

# __IO80211_TARGET is required by the vendored Apple headers; 12.0 is the
# layout the driver was written against (inline apple80211_ie_data).
CPPFLAGS=(
    -I"${ROOT}/include"
    -I"${ROOT}/include/Airport"
    -I"${KERNEL_FRAMEWORK}/Headers"
    -I"${KERNEL_FRAMEWORK}/PrivateHeaders"
    -D__IO80211_TARGET=__MAC_12_0
    -DKERNEL=1
    -D__KERNEL__=1
)
# -isysroot with an empty value is a hard clang error, and xcrun can fail on a
# host whose command line tools are not selected yet.
if [ -n "${SDKROOT}" ]; then
    CPPFLAGS+=(-isysroot "${SDKROOT}")
fi
# The bundle is an Intel kext (the 8897 shipped in x86_64 Macs) and the linker
# below asks for x86_64, so the objects must be built for that slice as well.
# On an Apple silicon runner clang would otherwise default to arm64.
# -ferror-limit=0 removes clang's default 20-diagnostic cap, so one failed
# translation unit reports every error it can reach instead of stopping early.
CFLAGS=(-std=c99 -arch x86_64 -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror -ferror-limit=0)
# Kernel.framework's own headers are not override-clean and mark the whole
# IOKit networking family deprecated in favour of DriverKit.  Those warnings are
# in Apple's headers, cannot be fixed here, and -Werror would turn them into
# build failures.
CXXFLAGS=(-std=c++17 -arch x86_64 -fapple-kext -fno-exceptions -fno-rtti -fno-threadsafe-statics
          -nostdinc++ -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror
          -Wno-inconsistent-missing-override -Wno-deprecated-declarations
          -ferror-limit=0)

SRCS_C=("${ROOT}"/src/core/*.c "${ROOT}"/src/crypto/*.c)
# Optional generated firmware blob (src/kext/mv_fw_blob.c).  It is a .c file,
# so the C++ glob below would miss it; without it the weak_import symbols in
# the controller stay unresolved and start() refuses to run.
SRCS_KEXT_C=()
for src in "${ROOT}"/src/kext/*.c; do
    if [ -e "${src}" ]; then
        SRCS_KEXT_C+=("${src}")
    fi
done
SRCS_CXX=("${ROOT}"/src/kext/*.cpp)

# Compile one source per clang invocation, so a diagnostic in one file cannot
# mask diagnostics in the others.  Without --keep-going the first failure exits
# as before; with it every translation unit is attempted and the link is skipped
# at the end, which is what CI uses to surface all errors in one run.
COMPILE_FAILED=0

echo "== compiling portable core (freestanding)"
OBJS=()
for src in "${SRCS_C[@]}"; do
    obj="${OBJ}/$(basename "${src%.c}").o"
    [ "${VERBOSE}" = 1 ] && echo "   clang ${src}"
    if ! clang "${CFLAGS[@]}" "${CPPFLAGS[@]}" -c "${src}" -o "${obj}"; then
        COMPILE_FAILED=1
        [ "${KEEP_GOING}" = 1 ] || exit 1
        continue
    fi
    OBJS+=("${obj}")
done

if [ "${#SRCS_KEXT_C[@]}" -gt 0 ]; then
    echo "== compiling embedded firmware blob"
    for src in "${SRCS_KEXT_C[@]}"; do
        obj="${OBJ}/$(basename "${src%.c}").o"
        [ "${VERBOSE}" = 1 ] && echo "   clang ${src}"
        if ! clang "${CFLAGS[@]}" "${CPPFLAGS[@]}" -c "${src}" -o "${obj}"; then
            COMPILE_FAILED=1
            [ "${KEEP_GOING}" = 1 ] || exit 1
            continue
        fi
        OBJS+=("${obj}")
    done
fi

echo "== compiling kext layer"
for src in "${SRCS_CXX[@]}"; do
    obj="${OBJ}/$(basename "${src%.cpp}").o"
    [ "${VERBOSE}" = 1 ] && echo "   clang++ ${src}"
    if ! clang++ "${CXXFLAGS[@]}" "${CPPFLAGS[@]}" -c "${src}" -o "${obj}"; then
        COMPILE_FAILED=1
        [ "${KEEP_GOING}" = 1 ] || exit 1
        continue
    fi
    OBJS+=("${obj}")
done

if [ "${COMPILE_FAILED}" = 1 ]; then
    echo "error: one or more translation units failed; not linking." >&2
    exit 1
fi

echo "== linking ${NAME}.kext"
# -r -kext produces the MH_KEXT_BUNDLE object the kernel loader expects while
# leaving kernel symbols undefined, which is normal for a kext: they are bound
# at load time.  Resolving them here would require the private KPI libs.
ld -r -kext -arch x86_64 -o "${BUNDLE}/Contents/MacOS/${NAME}" "${OBJS[@]}"

cp "${PLIST_SRC}" "${BUNDLE}/Contents/Info.plist"
plutil -lint "${BUNDLE}/Contents/Info.plist" >/dev/null

echo "== done: ${BUNDLE}"
du -sh "${BUNDLE}"
