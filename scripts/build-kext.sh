#!/bin/bash
# Build MarvellAirPort.kext.
#
# This script only runs on macOS: the kernel headers, the kernel C++ dialect
# (-fapple-kext) and the kext bundle linker all come from the Xcode SDK.  The
# portable core is built by CMake instead; here the same sources are compiled a
# second time WITHOUT MV_HOST_TEST so the freestanding branch is what ships.
#
# Usage: ./scripts/build-kext.sh [--verbose] [--keep-going] [--allow-fw-stub]
#
# --allow-fw-stub (or MV_ALLOW_FW_STUB=1) links a zero-length firmware stub when
# firmware/*.bin is absent, so a checkout without the vendor image still compiles
# and links.  CI uses it; the resulting bundle cannot drive the card.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUILD="${ROOT}/build/kext"
BUNDLE="${BUILD}/MarvellAirPort.kext"
OBJ="${BUILD}/obj"
NAME="MarvellAirPort"
# Deployment target of the artifact: the driver is built for macOS 15 (Sequoia)
# on Intel, so the binary must declare 15.0 even when a newer SDK is the host's
# default.  A kext whose minos is 26.0 is refused by macOS 15 before any symbol
# is bound.  CI sets MV_MIN_MACOS; the default keeps local builds unchanged.
MIN_MACOS="${MV_MIN_MACOS:-15.0}"
VERBOSE=0
KEEP_GOING=0
ALLOW_FW_STUB="${MV_ALLOW_FW_STUB:-0}"
for arg in "$@"; do
    case "${arg}" in
        --verbose) VERBOSE=1 ;;
        --keep-going) KEEP_GOING=1 ;;
        --allow-fw-stub) ALLOW_FW_STUB=1 ;;
        *)
            echo "error: unknown argument: ${arg}" >&2
            echo "usage: $0 [--verbose] [--keep-going] [--allow-fw-stub]" >&2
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

# kmod_info carries the module version, which must be the same string as
# CFBundleVersion: kmutil showloaded prints both, and a kext whose module
# version disagrees with its bundle looks like a stale install.  Read it from
# the plist instead of keeping a second copy in src/kext/kmod_info.c.
KEXT_VERSION="$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "${PLIST_SRC}" 2>/dev/null || true)"
if [ -z "${KEXT_VERSION}" ]; then
    echo "error: ${PLIST_SRC} has no CFBundleVersion; kmod_info would claim an empty version." >&2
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
KDK_ROOT=""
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

# The vtable-length check kmutil runs compares this build against the running
# superclass, and the base classes' virtuals come from whichever SDK is selected
# here -- not from the vendored include/Airport headers.  Print it, so a later
# "Malformed vtable.  Super class has N entries" report can be matched against
# the toolchain that produced the binary (docs 7.5.6).
SDK_VERSION="$(xcrun --sdk macosx --show-sdk-version 2>/dev/null || true)"
echo "== toolchain"
echo "   SDK: ${SDKROOT:-<unset>}${SDK_VERSION:+ (${SDK_VERSION})}"
echo "   Kernel.framework: ${KERNEL_FRAMEWORK}"

# The final link needs the three kext runtime libraries: libkmod/libkmodc++
# provide the _start/_stop trampolines kmod_info points at and the C++ runtime
# the kernel dialect expects, libcc_kext the freestanding memcpy/strcmp the
# compiled core calls.  Xcode links them for a kernel-extension target; a link
# written by hand has to ask for them by name.
KEXT_LIBDIR=""
for dir in "${SDKROOT}/usr/lib" "${KDK_ROOT}/usr/lib" /usr/lib; do
    if [ -n "${dir}" ] && { [ -e "${dir}/libkmod.a" ] || [ -e "${dir}/libkmod.tbd" ]; }; then
        KEXT_LIBDIR="${dir}"
        break
    fi
done

# Cheapest checks first: a misspelled core symbol or a wrong argument count costs
# a full SDK compile to find otherwise, and the checker runs in a second.
if command -v python3 >/dev/null 2>&1; then
    python3 "${ROOT}/scripts/check-surface.py"
else
    echo "warning: python3 not found; skipping the kext surface checks" >&2
fi

# The firmware image is linked as a strong symbol (a kext carrying weak
# references is refused by kmutil: "Has weak references but does not test for
# them"), so the generated blob has to exist before the link.  It is not checked
# in, and it goes stale whenever firmware/pcie8897_uapsta.bin is replaced, so
# regenerate it here instead of failing the link on an undefined symbol.
FW_BLOB="${ROOT}/src/kext/mv_fw_blob.c"
FW_IMG=""
for candidate in "${ROOT}/firmware/pcie8897_uapsta.bin" "${ROOT}/firmware/pcie8897_uapsta_a0.bin"; do
    if [ -f "${candidate}" ]; then
        FW_IMG="${candidate}"
        break
    fi
done
# The stub marker is checked as well: a stub left behind by an earlier
# --allow-fw-stub run keeps its old mtime, so a newer vendor image would not
# replace it on timestamp alone and the build would silently ship an empty image.
if [ -n "${FW_IMG}" ] && { [ ! -f "${FW_BLOB}" ] || [ "${FW_IMG}" -nt "${FW_BLOB}" ] \
        || grep -q 'MV-FIRMWARE-STUB' "${FW_BLOB}"; }; then
    if ! command -v python3 >/dev/null 2>&1; then
        echo "error: src/kext/mv_fw_blob.c is missing or stale and python3 is" >&2
        echo "       not installed to generate it." >&2
        exit 1
    fi
    echo "== generating src/kext/mv_fw_blob.c from firmware/$(basename "${FW_IMG}")"
    python3 - "${FW_IMG}" "${FW_BLOB}" <<'PYGEN'
import sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
with open(dst, "w") as f:
    f.write("/* generated from %s - SPDX-License-Identifier: GPL-2.0-or-later */\n" % src)
    f.write("#include <stdint.h>\n")
    f.write("const uint8_t mv_fw_8897_bin[] = {\n")
    for off in range(0, len(data), 16):
        f.write("    " + ",".join("0x%02x" % b for b in data[off:off + 16]) + ",\n")
    f.write("};\n")
    f.write("const uint32_t mv_fw_8897_bin_len = %d;\n" % len(data))
PYGEN
fi
# A checkout without the vendor image (CI, or a fresh clone) cannot link the
# strong symbol, so --allow-fw-stub links an empty image instead: the build still
# type-checks and links every source, the driver refuses to start at runtime
# (mv_fw_8897_bin_len == 0), and the installer reports the linked size and warns
# when it looks like this stub.  Without the flag the build stops here on purpose.
if [ ! -f "${FW_BLOB}" ] && [ -z "${FW_IMG}" ] && [ "${ALLOW_FW_STUB}" = 1 ]; then
    echo "warning: no firmware image under ${ROOT}/firmware; linking a zero-length stub" >&2
    echo "         so the sources still compile and link.  The bundle cannot drive" >&2
    echo "         the 8897, and scripts/一键安装.command warns about it when installing." >&2
    cat > "${FW_BLOB}" <<'FWSTUB'
/* Stub firmware image: this build had no vendor firmware file.  (Do not spell
 * the firmware path here with a slash-star pair: a block comment may not contain
 * one, and -Wcomment is fatal under -Werror.)
 * The kext links the image as a strong symbol, so the symbol must exist (a weak
 * declaration is refused by kmutil: "Has weak references but does not test for
 * them").  A zero length keeps the link satisfied while making the driver stop
 * in firmwareImage(): the probe fails with a logged error instead of streaming
 * a placeholder to the card.  scripts/一键安装.command reports the linked size
 * and warns when it looks like this stub. */
#include <stdint.h>
const uint8_t mv_fw_8897_bin[1] = { 0 };
const uint32_t mv_fw_8897_bin_len = 0;
const char mv_fw_stub_marker[] = "MV-FIRMWARE-STUB";
FWSTUB
fi
if [ ! -f "${FW_BLOB}" ]; then
    echo "error: src/kext/mv_fw_blob.c is missing and no firmware image was found" >&2
    echo "       under ${ROOT}/firmware.  The kext links the image as a strong" >&2
    echo "       symbol, so it cannot be built without one: put pcie8897_uapsta.bin" >&2
    echo "       in ${ROOT}/firmware and rerun." >&2
    echo "       (a build machine without the image can pass --allow-fw-stub to" >&2
    echo "       link an empty stub and check that the sources still compile.)" >&2
    exit 1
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
# kmod_info's version string, quoted twice on purpose: the shell strips one
# pair, so clang receives -DMV_KEXT_VERSION="0.7.0" with the quotes intact.
CPPFLAGS+=(-DMV_KEXT_VERSION="\"${KEXT_VERSION}\"")
if [ -z "${KEXT_LIBDIR}" ]; then
    CPPFLAGS+=(-DMV_KMOD_NO_LIBKMOD)
    echo "warning: no libkmod under ${SDKROOT}/usr/lib; kmod_info will use null entry points" >&2
fi
# The bundle is an Intel kext (the 8897 shipped in x86_64 Macs) and the linker
# below asks for x86_64, so the objects must be built for that slice as well.
# On an Apple silicon runner clang would otherwise default to arm64.
# -ferror-limit=0 removes clang's default 20-diagnostic cap, so one failed
# translation unit reports every error it can reach instead of stopping early.
CFLAGS=(-std=c99 -arch x86_64 -mmacosx-version-min="${MIN_MACOS}" -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror -ferror-limit=0)
# Kernel.framework's own headers are not override-clean and mark the whole
# IOKit networking family deprecated in favour of DriverKit.  Those warnings are
# in Apple's headers, cannot be fixed here, and -Werror would turn them into
# build failures.
CXXFLAGS=(-std=c++17 -arch x86_64 -mmacosx-version-min="${MIN_MACOS}" -fapple-kext -fno-exceptions -fno-rtti -fno-threadsafe-statics
          -nostdinc++ -mkernel -O2 -g -fno-builtin -fvisibility=hidden -Wall -Wextra -Werror
          -Wno-inconsistent-missing-override -Wno-deprecated-declarations
          -ferror-limit=0)

SRCS_C=("${ROOT}"/src/core/*.c "${ROOT}"/src/crypto/*.c)
# Every .c in src/kext: the generated firmware blob (mv_fw_blob.c) and
# kmod_info.c, which supplies the module symbol the kernel collection requires.
# They are C, so the C++ glob below would miss them; a missing blob now fails the
# link on _mv_fw_8897_bin (a strong reference, see the comment above it), and a
# missing kmod_info makes kmutil reject the bundle (Code=31).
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
    echo "== compiling kext C sources (firmware blob, kmod_info)"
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
# A kext must be a fully linked MH_KEXT_BUNDLE carrying a _kmod_info symbol;
# anything else is rejected when the kernel collection is built:
#   KMErrorDomain Code=31 "... kexts must have a _kmod_info symbol"
# ld -r only relocates the objects and produces neither a finished bundle nor
# that symbol, so the link below does what an Xcode kernel-extension target
# does: -kext output format, kernel symbols left undefined (they are bound at
# load time -- resolving them here would need Apple's private KPI libraries),
# the kext runtime libraries linked explicitly because -nostdlib drops the
# defaults, and -export_dynamic so the symbol table the collection linker reads
# survives.
if [ -n "${KEXT_LIBDIR}" ]; then
    clang++ -arch x86_64 -mmacosx-version-min="${MIN_MACOS}" -mkernel -nostdlib \
        -Xlinker -kext -Xlinker -export_dynamic \
        -o "${BUNDLE}/Contents/MacOS/${NAME}" "${OBJS[@]}" \
        -L"${KEXT_LIBDIR}" -lkmodc++ -lkmod -lcc_kext
else
    clang++ -arch x86_64 -mmacosx-version-min="${MIN_MACOS}" -mkernel -nostdlib \
        -Xlinker -kext -Xlinker -export_dynamic \
        -o "${BUNDLE}/Contents/MacOS/${NAME}" "${OBJS[@]}"
fi

cp "${PLIST_SRC}" "${BUNDLE}/Contents/Info.plist"
plutil -lint "${BUNDLE}/Contents/Info.plist" >/dev/null

echo "== done: ${BUNDLE}"
du -sh "${BUNDLE}"
