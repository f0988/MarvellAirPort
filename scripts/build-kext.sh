#!/bin/bash
# Build MarvellAirPort.kext.
#
# This script only runs on macOS: the kernel headers, the kernel C++ dialect
# (-fapple-kext) and the kext bundle linker all come from the Xcode SDK.  The
# portable core is built by CMake instead; here the same sources are compiled a
# second time WITHOUT MV_HOST_TEST so the freestanding branch is what ships.
#
# Usage: ./scripts/build-kext.sh [--verbose]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build/kext"
BUNDLE="${BUILD}/MarvellAirPort.kext"
OBJ="${BUILD}/obj"
NAME="MarvellAirPort"
VERBOSE=0
[ "${1:-}" = "--verbose" ] && VERBOSE=1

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
    -D__IO80211_TARGET=__MAC_12_0
    -DKERNEL=1
    -D__KERNEL__=1
)
CFLAGS=(-std=c99 -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror)
CXXFLAGS=(-std=c++17 -fapple-kext -fno-exceptions -fno-rtti -fno-threadsafe-statics
          -nostdinc++ -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror)

SRCS_C=("${ROOT}"/src/core/*.c "${ROOT}"/src/crypto/*.c)
SRCS_CXX=("${ROOT}"/src/kext/*.cpp)

echo "== compiling portable core (freestanding)"
OBJS=()
for src in "${SRCS_C[@]}"; do
    obj="${OBJ}/$(basename "${src%.c}").o"
    [ "${VERBOSE}" = 1 ] && echo "   clang ${src}"
    clang "${CFLAGS[@]}" "${CPPFLAGS[@]}" -c "${src}" -o "${obj}"
    OBJS+=("${obj}")
done

echo "== compiling kext layer"
for src in "${SRCS_CXX[@]}"; do
    obj="${OBJ}/$(basename "${src%.cpp}").o"
    [ "${VERBOSE}" = 1 ] && echo "   clang++ ${src}"
    clang++ "${CXXFLAGS[@]}" "${CPPFLAGS[@]}" -c "${src}" -o "${obj}"
    OBJS+=("${obj}")
done

echo "== linking ${NAME}.kext"
# -r -kext produces the MH_KEXT_BUNDLE object the kernel loader expects while
# leaving kernel symbols undefined, which is normal for a kext: they are bound
# at load time.  Resolving them here would require the private KPI libs.
ld -r -kext -arch x86_64 -o "${BUNDLE}/Contents/MacOS/${NAME}" "${OBJS[@]}"

cp "${PLIST_SRC}" "${BUNDLE}/Contents/Info.plist"
plutil -lint "${BUNDLE}/Contents/Info.plist" >/dev/null

echo "== done: ${BUNDLE}"
du -sh "${BUNDLE}"
