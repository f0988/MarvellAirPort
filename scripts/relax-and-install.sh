#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# relax-and-install.sh -- the "one command" path from a source checkout to a
# loaded MarvellAirPort.kext on macOS.
#
#   sudo bash scripts/relax-and-install.sh
#
# What it does, in order:
#   1. checks the host (Darwin, Intel, toolchain, firmware blob),
#   2. lowers SIP/AMFI exactly as far as an ad-hoc signed kext needs
#      (amfi_get_out_of_my_way=1 in boot-args, CSR_ALLOW_UNTRUSTED_KEXTS |
#      CSR_ALLOW_UNAPPROVED_KEXTS in csr-active-config),
#   3. builds and structurally checks the kext (build-kext.sh + check-kext.sh),
#   4. ad-hoc signs it, copies it to /Library/Extensions and loads it,
#   5. prints the evidence commands -- and refuses to call a load "working".
#
# What it cannot do, and does not pretend to:
#   * prove the driver works.  docs/ACCEPTANCE.md is still all "not verified";
#     a loaded kext only proves the kernel accepted the bundle.
#   * disable SIP from the running system.  csr-active-config is protected;
#     lowering it is a Recovery / OpenCore action.  When the NVRAM write is
#     refused the script says exactly which recovery step is missing and exits
#     3, instead of failing halfway through an install.
#   * change Secure Boot / Startup Security on a T2 Mac.  That is Recovery-only
#     (Startup Security Utility, "Permit user management of kernel extensions").
#   * recover a machine that panics on load.  Have the OpenCore USB stick from
#     docs/HARDWARE-SETUP.md ready before you run this.
#
# Status: like the rest of the kext path, the macOS-only steps here have never
# been executed (no Apple SDK in the development environment).  They are written
# from the documented behaviour of nvram/csrutil/kmutil on macOS 15; expect to
# fix flags on the first real run rather than to trust this blindly.
#
# Exit codes: 0 = done (and, if loaded, verified to be loaded), 1 = error,
#             2 = usage error, 3 = restrictions need a reboot / Recovery step.
#
# Usage: sudo bash scripts/relax-and-install.sh [options]
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
NAME="MarvellAirPort"
SRC_BUNDLE="${ROOT}/build/kext/${NAME}.kext"
DEST="/Library/Extensions/${NAME}.kext"
PLIST_SRC="${ROOT}/src/kext/Info.plist"
FW_BLOB="${ROOT}/src/kext/mv_fw_blob.c"
FW_DIR="${ROOT}/firmware"
LOG_DIR="${ROOT}/build/logs"
BACKUP_DIR="${ROOT}/build/backup"

CHECK_ONLY=0
BUILD_ONLY=0
SKIP_BUILD=0
NO_RELAX=0
UNINSTALL=0
ASSUME_YES=0
DO_REBOOT=0
KEEP_GOING=0
VERBOSE=0
RELAX_PENDING=0

say()  { printf '== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
fail() { printf 'error: %s\n' "$*" >&2; exit 1; }

usage() {
    cat <<'EOF'
Usage: sudo bash scripts/relax-and-install.sh [options]

Build, sign and install MarvellAirPort.kext after relaxing SIP/AMFI just enough
for it to load.  Safe to re-run: after the reboot it continues where it stopped.

Options:
  --check          report host state (SIP, AMFI, toolchain, firmware, bundle)
                   without changing anything and without root
  --build-only     only generate the firmware blob and build the kext
  --skip-build     install build/kext/MarvellAirPort.kext as it is
  --no-relax       never write NVRAM; only report what is missing
  --uninstall      unload the kext and remove it from /Library/Extensions
  --yes            do not ask for confirmation
  --reboot         reboot automatically when NVRAM changes need one
  --keep-going     pass --keep-going to build-kext.sh (report all errors)
  --verbose        pass --verbose to build-kext.sh
  -h, --help       this text

Exit codes:
  0  installed (and, if loaded, confirmed by kmutil showloaded)
  1  error
  2  usage error
  3  restrictions are not in effect yet: reboot, or apply the printed
     Recovery / OpenCore change, then run the same command again

中文：在 macOS 上一条命令完成“放宽限制 + 编译 + 签名 + 安装 + 加载”。
第一次运行会改 NVRAM，需要重启后**再运行一次**才会继续安装；脚本不会
假装一条命令就能越过 SIP。
EOF
}

# Iterate without shifting, so "$@" is still the caller's argument list when the
# script re-executes itself under sudo below.
for arg in "$@"; do
    case "${arg}" in
        --check)       CHECK_ONLY=1 ;;
        --build-only)  BUILD_ONLY=1 ;;
        --skip-build)  SKIP_BUILD=1 ;;
        --no-relax)    NO_RELAX=1 ;;
        --uninstall)   UNINSTALL=1 ;;
        --yes|-y)      ASSUME_YES=1 ;;
        --reboot)      DO_REBOOT=1 ;;
        --keep-going)  KEEP_GOING=1 ;;
        --verbose)     VERBOSE=1 ;;
        -h|--help)     usage; exit 0 ;;
        *)             usage >&2; fail "unknown argument: ${arg}" ;;
    esac
done

# ---------------------------------------------------------------------------
# host preflight
# ---------------------------------------------------------------------------

if [ "$(uname -s)" != "Darwin" ]; then
    fail "this installs a macOS kernel extension; it only runs on macOS (this is $(uname -s)).
       to build and test the portable core anywhere: cmake -S . -B build && cmake --build build"
fi

ARCH="$(uname -m)"
OSVER="$(sw_vers -productVersion 2>/dev/null || echo unknown)"
OSBUILD="$(sw_vers -buildVersion 2>/dev/null || echo unknown)"
IS_ARM64=0
if [ "$(sysctl -n hw.optional.arm64 2>/dev/null || echo 0)" = "1" ]; then
    IS_ARM64=1
fi

# root is needed for nvram writes, /Library/Extensions and kmutil.  --check and
# --build-only do not need it, and should not silently elevate.
NEED_ROOT=1
if [ "${CHECK_ONLY}" = 1 ] || [ "${BUILD_ONLY}" = 1 ]; then
    NEED_ROOT=0
fi
if [ "${NEED_ROOT}" = 1 ] && [ "$(id -u)" -ne 0 ]; then
    if [ ! -t 0 ]; then
        fail "root is required and there is no terminal to ask for a password; run it with sudo"
    fi
    exec sudo -E bash "${ROOT}/scripts/relax-and-install.sh" "$@"
fi

have() { command -v "$1" >/dev/null 2>&1; }

TOOLS=(clang clang++ xcrun codesign plutil ditto kmutil nvram python3)
MISSING=()
for tool in "${TOOLS[@]}"; do
    have "${tool}" || MISSING+=("${tool}")
done
if [ "${#MISSING[@]}" -gt 0 ]; then
    fail "missing tools: ${MISSING[*]}
       install the Xcode command line tools: xcode-select --install"
fi

if [ "${IS_ARM64}" = 1 ]; then
    fail "this host is Apple silicon.  The 8897 shipped in Intel Macs and the
       bundle is built x86_64-only; Apple silicon additionally cannot load
       third-party kexts of this kind.  Run this on the Intel target machine."
fi

say "host: macOS ${OSVER} (${OSBUILD}), ${ARCH}"
case "${OSVER}" in
    15.*|26.*) ;;
    *) warn "this kext is written against macOS 15 (Sequoia); ${OSVER} may need code changes" ;;
esac

# ---------------------------------------------------------------------------
# restriction state: SIP / csr-active-config and AMFI boot-arg
# ---------------------------------------------------------------------------

# Prints the raw value of an NVRAM variable, or nothing.  `nvram -p` separates
# name and value with a tab and renders bytes as %xx escapes.
nvram_value() {
    nvram -p 2>/dev/null | awk -F'\t' -v k="$1" '$1 == k { print $2; exit }' || true
}

# csr-active-config is four bytes, little-endian, rendered as %xx%xx%xx%xx.
# Echoes the value as a decimal integer; fails when it is absent or unparsable.
sip_value() {
    local raw hex
    raw="$(nvram_value csr-active-config)"
    [ -n "${raw}" ] || return 1
    hex="$(printf '%s' "${raw}" | tr -cd '0-9a-fA-F')"
    [ "${#hex}" -eq 8 ] || return 1
    python3 -c 'import sys; print(int.from_bytes(bytes.fromhex(sys.argv[1]), "little"))' "${hex}" 2>/dev/null
}

encode_csr() { # decimal -> %xx%xx%xx%xx, little-endian
    python3 -c 'import sys; v = int(sys.argv[1]) & 0xffffffff; print("".join("%%%02x" % b for b in v.to_bytes(4, "little")))' "$1"
}

# CSR_ALLOW_UNTRUSTED_KEXTS (0x1) lets a kext Apple did not sign load;
# CSR_ALLOW_UNAPPROVED_KEXTS (0x100) removes the per-machine approval step.
CSR_NEEDED=$(( 0x1 | 0x100 ))

sip_ok() {
    local v
    v="$(sip_value)" || return 1
    [ $(( v & CSR_NEEDED )) -eq "${CSR_NEEDED}" ]
}

amfi_ok() {
    case " $(nvram_value boot-args) " in
        *" amfi_get_out_of_my_way="*) return 0 ;;
        *) return 1 ;;
    esac
}

restrictions_ok() { sip_ok && amfi_ok; }

print_restrictions() {
    local v
    if v="$(sip_value)"; then
        if sip_ok; then
            note "SIP:      csr-active-config = 0x$(printf '%08x' "${v}") (untrusted kexts allowed)"
        else
            note "SIP:      csr-active-config = 0x$(printf '%08x' "${v}") (does NOT allow untrusted kexts)"
        fi
    else
        note "SIP:      csr-active-config is not set (SIP is at its boot default)"
    fi
    note "AMFI:     boot-args = '$(nvram_value boot-args)'"
    if amfi_ok; then
        note "          amfi_get_out_of_my_way=1 present"
    else
        note "          amfi_get_out_of_my_way=1 MISSING"
    fi
    if have csrutil; then
        note "csrutil:  $(csrutil status 2>/dev/null | head -n 1)"
    fi
}

relax_restrictions() {
    local args new v want enc
    local wrote=0

    args="$(nvram_value boot-args)"
    if amfi_ok; then
        say "AMFI: amfi_get_out_of_my_way=1 already in boot-args"
    else
        new="${args:+${args} }amfi_get_out_of_my_way=1"
        say "AMFI: adding amfi_get_out_of_my_way=1 to boot-args"
        note "(keeping the existing boot-args: '${args}')"
        if ! nvram boot-args="${new}" 2>/dev/null; then
            warn "AMFI: nvram refused to write boot-args"
        fi
        if amfi_ok; then
            wrote=1
        else
            warn "AMFI: boot-args still does not contain the flag after the write"
        fi
    fi

    if v="$(sip_value)"; then
        if [ $(( v & CSR_NEEDED )) -eq "${CSR_NEEDED}" ]; then
            say "SIP: csr-active-config = 0x$(printf '%08x' "${v}") already allows untrusted kexts"
        else
            want=$(( v | CSR_NEEDED ))
            enc="$(encode_csr "${want}")"
            say "SIP: csr-active-config 0x$(printf '%08x' "${v}") -> 0x$(printf '%08x' "${want}")"
            note "(adding CSR_ALLOW_UNTRUSTED_KEXTS | CSR_ALLOW_UNAPPROVED_KEXTS only)"
            if nvram csr-active-config="${enc}" 2>/dev/null; then
                wrote=1
            else
                warn "SIP: nvram refused to write csr-active-config"
            fi
            if sip_ok; then
                :
            else
                warn "SIP: csr-active-config still does not allow untrusted kexts after the write"
            fi
        fi
    else
        say "SIP: csr-active-config is unset; writing 0x00000101"
        if nvram csr-active-config="$(encode_csr 0x101)" 2>/dev/null; then
            wrote=1
        else
            warn "SIP: nvram refused to write csr-active-config"
        fi
    fi

    # csr-active-config is read once, at boot: a write is not in effect until
    # the machine restarts, even though the NVRAM variable now reads back right.
    if [ "${wrote}" = 1 ]; then
        RELAX_PENDING=1
        say "restrictions updated in NVRAM (takes effect at next boot)"
    fi
}

explain_stuck() {
    cat >&2 <<EOF

error: SIP is still not relaxed enough to load an unsigned kext.

This is not a bug in the script: csr-active-config is protected, and lowering it
is a Recovery / OpenCore action, never something a running system may do.

OpenCore on the Surface Pro 6 (the supported path):
  1. Mount the ESP and open EFI/OC/config.plist (keep the USB-stick copy handy).
  2. NVRAM -> Add -> GUID 7C436110-AB2A-4BBB-A880-FE41995C9F82:
       csr-active-config = EF0F0000   (data, 4 bytes)
       boot-args        += amfi_get_out_of_my_way=1
  3. Reboot, then run this exact command again.

A real Mac (including T2 machines):
  1. Reboot into Recovery (Intel: Cmd-R; T2: hold power, Options, Recovery).
  2. Utilities -> Terminal: csrutil disable    (or: csrutil enable --without kext)
  3. T2 only: Startup Security Utility -> "Permit user management of kernel
     extensions from identified developers", then reboot.
  4. Reboot, then run this exact command again.

Do not "fix" this by disabling every check the kernel has; the two bits above
(plus the AMFI boot-arg) are the complete requirement for this kext.
EOF
    exit 3
}

# ---------------------------------------------------------------------------
# firmware blob
# ---------------------------------------------------------------------------

generate_firmware_blob() {
    local src="" candidate
    if [ -f "${FW_BLOB}" ]; then
        # Regenerate only when the blob predates the image it was made from.
        for candidate in "${FW_DIR}/pcie8897_uapsta.bin" "${FW_DIR}/pcie8897_uapsta_a0.bin"; do
            if [ -f "${candidate}" ] && { [ "${candidate}" -nt "${FW_BLOB}" ] \
                    || grep -q 'MV-FIRMWARE-STUB' "${FW_BLOB}"; }; then
                src="${candidate}"
                break
            fi
        done
        [ -n "${src}" ] || return 0
    else
        for candidate in "${FW_DIR}/pcie8897_uapsta.bin" "${FW_DIR}/pcie8897_uapsta_a0.bin"; do
            if [ -f "${candidate}" ]; then
                src="${candidate}"
                break
            fi
        done
    fi

    if [ -z "${src}" ]; then
        fail "no firmware image and no ${FW_BLOB#"${ROOT}/"}.
       the kext references mv_fw_8897_bin[] as a strong symbol (a kext that
       carries weak references cannot be placed in a kernel collection), so the
       image must be linked in.  place the vendor blob at
       firmware/pcie8897_uapsta.bin (B0, chip rev 0x1200) or
       firmware/pcie8897_uapsta_a0.bin (A0, rev 0x1100) before installing."
    fi
    [ -s "${src}" ] || fail "firmware image is empty: ${src}"

    say "firmware: embedding $(basename "${src}") ($(wc -c < "${src}" | tr -d ' ') bytes)"
    python3 - "${src}" "${FW_BLOB}" <<'PY'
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
PY
}

# ---------------------------------------------------------------------------
# --check
# ---------------------------------------------------------------------------

if [ "${CHECK_ONLY}" = 1 ]; then
    say "restrictions"
    print_restrictions
    say "toolchain"
    note "clang:  $(clang --version 2>/dev/null | head -n 1)"
    note "sdk:    $(xcrun --sdk macosx --show-sdk-path 2>/dev/null || echo 'not found')"
    say "firmware"
    if [ -f "${FW_BLOB}" ]; then
        note "src/kext/mv_fw_blob.c present ($(wc -c < "${FW_BLOB}" | tr -d ' ') bytes)"
    elif [ -f "${FW_DIR}/pcie8897_uapsta.bin" ]; then
        note "firmware/pcie8897_uapsta.bin present; the blob would be generated on install"
    elif [ -f "${FW_DIR}/pcie8897_uapsta_a0.bin" ]; then
        note "firmware/pcie8897_uapsta_a0.bin present; the blob would be generated on install"
    else
        note "no firmware image and no blob -- install would fail"
    fi
    say "bundle"
    if [ -d "${SRC_BUNDLE}" ]; then
        note "${SRC_BUNDLE#"${ROOT}/"} present"
    else
        note "not built yet"
    fi
    if [ -d "${DEST}" ]; then
        note "installed at ${DEST}"
    else
        note "not installed at ${DEST}"
    fi
    say "loaded"
    if ! LOADED="$(kmutil showloaded 2>/dev/null)"; then
        note "kmutil showloaded failed (run --check as root, or with sudo)"
    elif printf '%s\n' "${LOADED}" | grep -qi "${NAME}"; then
        note "kext is loaded (this says the kernel accepted it, not that Wi-Fi works)"
    else
        note "not loaded"
    fi
    echo
    note "a 'loaded' kext is not a working driver: docs/ACCEPTANCE.md is still all unverified."
    exit 0
fi

# ---------------------------------------------------------------------------
# --uninstall
# ---------------------------------------------------------------------------

if [ "${UNINSTALL}" = 1 ]; then
    BUNDLE_ID="$(plutil -extract CFBundleIdentifier raw "${PLIST_SRC}" 2>/dev/null || true)"
    [ -n "${BUNDLE_ID}" ] || BUNDLE_ID="org.marvellw8897.${NAME}"
    confirm_uninstall() {
        printf 'This will unload %s and delete %s.  Continue? [y/N] ' "${BUNDLE_ID}" "${DEST}"
        local a=""
        read -r a || a=""
        case "${a}" in y|Y|yes|YES) ;; *) fail "aborted" ;; esac
    }
    [ "${ASSUME_YES}" = 1 ] || confirm_uninstall
    say "unloading ${BUNDLE_ID}"
    kmutil unload -b "${BUNDLE_ID}" 2>/dev/null || warn "kmutil unload refused; it may not have been loaded"
    if [ -d "${DEST}" ]; then
        rm -rf "${DEST}"
        say "removed ${DEST}"
    else
        say "${DEST} was not installed"
    fi
    note "if the kext was injected through OpenCore (Kernel -> Add), remove that"
    note "entry from config.plist as well; deleting the bundle does not undo it."
    exit 0
fi

# ---------------------------------------------------------------------------
# plan + confirmation
# ---------------------------------------------------------------------------

say "plan"
note "host:        macOS ${OSVER} ${ARCH}"
if [ "${BUILD_ONLY}" = 1 ]; then
    note "restrictions: untouched (--build-only)"
elif [ "${NO_RELAX}" = 1 ]; then
    note "restrictions: will NOT be changed (--no-relax); checked only"
else
    note "restrictions: add amfi_get_out_of_my_way=1 to boot-args and lower"
    note "              csr-active-config to allow untrusted kexts, if not already"
fi
if [ "${BUILD_ONLY}" = 1 ]; then
    note "build:       kext only (--build-only)"
else
    note "build:       build-kext.sh + check-kext.sh, ad-hoc codesign"
    note "install:     ${DEST}, then kmutil load"
fi
note "risk:        a bad kext can panic the machine on load.  docs/HARDWARE-SETUP.md"
note "             requires a bootable OpenCore USB stick with a known-good"
note "             config.plist before the first attempt; have it ready."

if [ "${ASSUME_YES}" != 1 ]; then
    if [ ! -t 0 ]; then
        fail "no terminal to confirm on; re-run with --yes to skip this prompt"
    fi
    printf 'Continue? [y/N] '
    ANSWER=""
    read -r ANSWER || ANSWER=""
    case "${ANSWER}" in
        y|Y|yes|YES) ;;
        *) fail "aborted by user" ;;
    esac
fi

# ---------------------------------------------------------------------------
# relax
# ---------------------------------------------------------------------------

say "restrictions"
print_restrictions
if [ "${BUILD_ONLY}" = 1 ]; then
    say "--build-only: NVRAM left untouched"
elif [ "${NO_RELAX}" = 1 ]; then
    say "--no-relax: NVRAM left untouched"
else
    relax_restrictions
fi

# ---------------------------------------------------------------------------
# build
# ---------------------------------------------------------------------------

mkdir -p "${LOG_DIR}"

if [ "${SKIP_BUILD}" = 0 ]; then
    generate_firmware_blob

    [ -f "${PLIST_SRC}" ] || fail "missing ${PLIST_SRC#"${ROOT}/"}"

    BUILD_ARGS=""
    [ "${VERBOSE}" = 1 ] && BUILD_ARGS="${BUILD_ARGS} --verbose"
    [ "${KEEP_GOING}" = 1 ] && BUILD_ARGS="${BUILD_ARGS} --keep-going"

    say "building (log: build/logs/build.log)"
    # BUILD_ARGS is intentionally word-split: it only ever holds our own two
    # flag names, and macOS bash 3.2 trips over empty arrays under `set -u`.
    if ! bash "${ROOT}/scripts/build-kext.sh" ${BUILD_ARGS} 2>&1 | tee "${LOG_DIR}/build.log"; then
        fail "build failed; first error is in ${LOG_DIR}/build.log
       the kext layer has never compiled in this project's environment, so this
       is an expected first-run failure, not something to hide by editing checks."
    fi

    say "structural checks"
    if ! bash "${ROOT}/scripts/check-kext.sh" 2>&1 | tee "${LOG_DIR}/check-kext.log"; then
        fail "structural checks failed; the bundle is not shaped like a loadable
       kext yet.  Full output: ${LOG_DIR}/check-kext.log"
    fi

    say "signing (ad-hoc)"
    codesign --force --deep --sign - "${SRC_BUNDLE}"
    if ! codesign --verify --strict "${SRC_BUNDLE}" 2>/dev/null; then
        warn "codesign --verify did not pass; the kernel may refuse to load this bundle"
    fi
else
    [ -d "${SRC_BUNDLE}" ] || fail "--skip-build was given but ${SRC_BUNDLE#"${ROOT}/"} does not exist"
    say "build skipped (--skip-build)"
fi

BUNDLE_ID="$(plutil -extract CFBundleIdentifier raw "${SRC_BUNDLE}/Contents/Info.plist")"
say "bundle: ${BUNDLE_ID}"

if [ "${BUILD_ONLY}" = 1 ]; then
    say "build-only: ${SRC_BUNDLE#"${ROOT}/"} is ready; nothing was relaxed or installed"
    exit 0
fi

# ---------------------------------------------------------------------------
# stop before install when the kernel would refuse the load
# ---------------------------------------------------------------------------

if [ "${RELAX_PENDING}" = 1 ]; then
    cat >&2 <<EOF

error: the kext is built and signed, but the new restrictions are not in
effect until the machine restarts.  csr-active-config and boot-args are read by
the kernel once, at boot.

  1. reboot now  (or run this script again with --reboot)
  2. run the same command again; it will skip the build and install the kext

Nothing was installed.  The bundle is at build/kext/${NAME}.kext.
EOF
    if [ "${DO_REBOOT}" = 1 ]; then
        say "rebooting"
        sync
        reboot
    fi
    exit 3
fi

if ! restrictions_ok; then
    explain_stuck
fi

# ---------------------------------------------------------------------------
# install
# ---------------------------------------------------------------------------

say "installing to ${DEST}"
mkdir -p /Library/Extensions
if [ -d "${DEST}" ]; then
    mkdir -p "${BACKUP_DIR}"
    BACKUP="${BACKUP_DIR}/${NAME}.kext.$(date +%Y%m%d-%H%M%S)"
    ditto "${DEST}" "${BACKUP}"
    note "previous bundle backed up to ${BACKUP#"${ROOT}/"}"
    rm -rf "${DEST}"
fi
ditto "${SRC_BUNDLE}" "${DEST}"
chown -R root:wheel "${DEST}"
chmod -R go-w "${DEST}"
chmod 755 "${DEST}/Contents/MacOS/${NAME}"

# ---------------------------------------------------------------------------
# dependency versions
#   The rule is an interval match: the version written in OSBundleLibraries
#   must fall inside the dependency's
#   [OSBundleCompatibleVersion, CFBundleVersion] range. com.apple.kpi.* bottoms
#   out at Darwin 8.0, so 1.0 and 0.0 are below it and the load dies with
#   "could not find version compatible with '...'" (KMErrorDomain 71) -- nothing
#   to do with SIP, AMFI or signing. These numbers move with the OS, so they are
#   derived from the running system instead of being hard-coded.
# ---------------------------------------------------------------------------
say "syncing OSBundleLibraries"
PLIST="${DEST}/Contents/Info.plist"

get_lib() { /usr/libexec/PlistBuddy -c "Print :OSBundleLibraries:$1" "${PLIST}" 2>/dev/null || true; }

set_lib() {  # $1=id  $2=version
    local id="$1" ver="$2" old
    old="$(get_lib "${id}")"
    [ "${old}" = "${ver}" ] && return 0
    if [ -n "${old}" ]; then
        /usr/libexec/PlistBuddy -c "Set :OSBundleLibraries:${id} ${ver}" "${PLIST}"
    else
        /usr/libexec/PlistBuddy -c "Add :OSBundleLibraries:${id} string ${ver}" "${PLIST}"
    fi
    note "${id}: ${old:-<absent>} -> ${ver}"
}

loaded_ver() {  # $1=bundle id -> CFBundleVersion (loaded first, else the bundle on disk)
    local v="" short f
    # Under pipefail, head closing the pipe early can SIGPIPE grep; || true absorbs it.
    v="$(kmutil showloaded 2>/dev/null | grep -F " $1 " | head -n 1 | sed -n 's/.*(\([^)]*\)).*/\1/p' || true)"
    if [ -z "${v}" ]; then
        short="${1##*.}"     # com.apple.iokit.IOPCIFamily -> IOPCIFamily
        for f in "/System/Library/Extensions/${short}.kext" \
                 /System/Library/Extensions/*/Contents/PlugIns/"${short}".kext; do
            if [ -d "${f}" ]; then
                v="$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "${f}/Contents/Info.plist" 2>/dev/null || true)"
                if [ -n "${v}" ]; then break; fi
            fi
        done
    fi
    printf '%s' "${v}"
}

DARWIN_VER="$(uname -r)"
for kpi in com.apple.kpi.bsd com.apple.kpi.iokit com.apple.kpi.libkern com.apple.kpi.mach; do
    set_lib "${kpi}" "${DARWIN_VER}"
done

MISSING=""
for lib in com.apple.iokit.IONetworkingFamily com.apple.iokit.IOPCIFamily; do
    v="$(loaded_ver "${lib}")"
    if [ -n "${v}" ]; then set_lib "${lib}" "${v}"; else MISSING="${MISSING} ${lib}"; fi
done

if [ -n "${MISSING}" ]; then
    warn "these libraries do not exist on this machine, the load will likely fail:${MISSING}"
    note "run kextlibs -xml \"${DEST}\" for the real identifiers and versions."
fi

# The IO80211 family moves around between releases: on 15.x IO80211Interface
# can live in a plugin inside IO80211Family.kext/Contents/PlugIns, and the
# bundle identifier is not something to hard-code. Scan every IO80211*.kext on
# this machine (plugins included), read each bundle's real id and version, and
# use nm to find which one actually exports the IO80211Interface metaclass --
# the symbol this kext's binary references, so the dependency has to name that
# bundle's own id.
WIFI_CHOICES=""
WIFI_PROVIDER=""

add_wifi_choice() {   # $1 = bundle path
    local id ver exe bin cnt
    id="$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "$1/Contents/Info.plist" 2>/dev/null || true)"
    ver="$(/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" "$1/Contents/Info.plist" 2>/dev/null || true)"
    if [ -z "${id}" ] || [ -z "${ver}" ]; then return 0; fi
    case " ${WIFI_CHOICES} " in
        *" ${id}="*) return 0 ;;
    esac
    WIFI_CHOICES="${WIFI_CHOICES} ${id}=${ver}"
    if [ -z "${WIFI_PROVIDER}" ] && have nm; then
        exe="$(/usr/libexec/PlistBuddy -c "Print :CFBundleExecutable" "$1/Contents/Info.plist" 2>/dev/null || true)"
        if [ -z "${exe}" ]; then exe="$(basename "$1" .kext)"; fi
        bin="$1/Contents/MacOS/${exe}"
        if [ -f "${bin}" ]; then
            # grep -c 读完整份输入：-q 会提前退出，让 nm 吃到 SIGPIPE，pipefail 下整个判断变假。
            cnt="$(nm -gU "${bin}" 2>/dev/null | grep -c "IO80211Interface10gMetaClassE" || true)"
            if [ "${cnt:-0}" -gt 0 ]; then WIFI_PROVIDER="$1"; fi
        fi
    fi
}

WIFI_KEXTS="$( { find /System/Library/Extensions /System/Library/DriverExtensions /Library/Extensions \
                   -maxdepth 4 -name 'IO80211*.kext' -type d 2>/dev/null || true; } | sort )"
# legacy ids first
for k in ${WIFI_KEXTS}; do
    case "${k}" in
        *IO80211FamilyLegacy*) add_wifi_choice "${k}" ;;
    esac
done
for k in ${WIFI_KEXTS}; do
    add_wifi_choice "${k}"
done
if [ -z "${WIFI_CHOICES}" ]; then
    warn "no IO80211* library on this machine: the WLAN driver cannot load."
else
    note "IO80211 candidates here:${WIFI_CHOICES}"
fi

PROVIDER_ID=""
if [ -n "${WIFI_PROVIDER}" ]; then
    PROVIDER_ID="$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "${WIFI_PROVIDER}/Contents/Info.plist" 2>/dev/null || true)"
    note "IO80211Interface is defined in: ${WIFI_PROVIDER} (id=${PROVIDER_ID})"
else
    warn "no kext exports the IO80211Interface metaclass; on 15.x the Skywalk interface may have replaced it."
fi

WIFI_IDS=""
for pair in ${WIFI_CHOICES}; do WIFI_IDS="${WIFI_IDS} ${pair%%=*}"; done

set_wifi_dep() {   # $1=id $2=ver; drop the other IO80211 keys, then write this one
    local id
    for id in com.apple.iokit.IO80211FamilyLegacy com.apple.iokit.IO80211Family ${WIFI_IDS}; do
        if [ "${id}" != "$1" ]; then
            /usr/libexec/PlistBuddy -c "Delete :OSBundleLibraries:${id}" "${PLIST}" 2>/dev/null || true
        fi
    done
    set_lib "$1" "$2"
}

say "loading"
LOAD_RC=0

# Load the provider once on its own first: if it is a plugin inside
# IO80211Family.kext, plugins generally cannot be loaded directly, so fall back
# to loading the family that owns it and get the symbols into the collection
# that way.
if [ -n "${WIFI_PROVIDER}" ] && have kmutil; then
    note "loading ${WIFI_PROVIDER} first"
    if kmutil load -p "${WIFI_PROVIDER}" >"${LOG_DIR}/provider.log" 2>&1; then
        note "provider loaded"
    else
        OUTER="${WIFI_PROVIDER%%/Contents/PlugIns/*}"
        if [ "${OUTER}" != "${WIFI_PROVIDER}" ]; then
            note "it is a plugin of ${OUTER}; plugins cannot be loaded alone, trying the family instead"
            if kmutil load -p "${OUTER}" >"${LOG_DIR}/provider.log" 2>&1; then
                note "family loaded"
            else
                note "family did not load either; continuing with the dependency attempt"
            fi
        else
            note "provider did not load alone; continuing with the dependency attempt"
        fi
    fi
fi

# The provider goes first in the candidate list.
FIRST_PAIR=""
if [ -n "${PROVIDER_ID}" ]; then
    for pair in ${WIFI_CHOICES}; do
        if [ "${pair%%=*}" = "${PROVIDER_ID}" ]; then FIRST_PAIR="${pair}"; fi
    done
fi
APPLY_LIST="${FIRST_PAIR}"
for pair in ${WIFI_CHOICES}; do
    if [ "${pair}" != "${FIRST_PAIR}" ]; then APPLY_LIST="${APPLY_LIST} ${pair}"; fi
done
if [ -z "${APPLY_LIST}" ]; then APPLY_LIST="=none"; fi
for pair in ${APPLY_LIST}; do
    WID="${pair%%=*}"
    WVER="${pair#*=}"
    if [ -n "${WID}" ]; then
        note "depending on ${WID} (${WVER})"
        set_wifi_dep "${WID}" "${WVER}"
    fi
    plutil -lint "${PLIST}" >/dev/null || { printf 'error: rewritten Info.plist is invalid; stopping.\n' >&2; exit 1; }
    # The plist changed, so the signature has to be redone or the kernel rejects the bundle.
    codesign --force --deep --sign - "${DEST}" >/dev/null 2>&1 || warn "re-signing after the plist rewrite failed"
    if ! have kmutil; then
        kextutil -v "${DEST}" 2>&1 | tee "${LOG_DIR}/load.log" || true
        break
    fi
    # tee always exits 0, so the log is written first and the exit status judged after.
    if kmutil load -p "${DEST}" >"${LOG_DIR}/load.log" 2>&1; then
        LOAD_RC=0
        cat "${LOG_DIR}/load.log"
        break
    fi
    LOAD_RC=1
    cat "${LOG_DIR}/load.log"
    if [ -n "${WID}" ] && grep -q "which was not found" "${LOG_DIR}/load.log"; then
        note "${WID} is not on this machine; trying the next candidate."
        continue
    fi
    break
done
if [ "${LOAD_RC}" != 0 ]; then
    warn "kmutil load -p was refused; the messages above are the diagnosis"
    if have kextutil; then
        note "kextutil diagnosis (this also attempts the load):"
        kextutil -v "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
    if have kextlibs; then
        note "dependencies this machine reports for the binary (real versions):"
        kextlibs -xml "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
fi

# ---------------------------------------------------------------------------
# verify what was actually achieved
# ---------------------------------------------------------------------------

# grep -c reads the whole listing: -q would let grep exit early and make kmutil
# die of SIGPIPE, which pipefail then reports as "not loaded".
if [ "$(kmutil showloaded 2>/dev/null | grep -ci "${NAME}" || true)" -gt 0 ]; then
    say "loaded: ${BUNDLE_ID} appears in kmutil showloaded"
else
    warn "${BUNDLE_ID} does not appear in kmutil showloaded -- it did not load."
    warn "read the refusal before blaming the driver:"
    note "sudo kmutil load -p ${DEST}"
    note "sudo kextutil -v ${DEST}"
    note "log show --last 3m --predicate 'process == \"kernel\"' | grep -i -E 'marvell|airport'"
    exit 1
fi

say "personality"
if [ "$(ioreg -r -n "${NAME}" -l 2>/dev/null | grep -c "${NAME}" || true)" -gt 0 ]; then
    note "an ${NAME} object exists in the IORegistry: the PCI personality matched 11ab:2b38"
else
    note "no ${NAME} object in the IORegistry yet: the personality did not attach"
    note "check: ioreg -p IOService -n IOPCIDevice | grep -i -A2 marvell"
fi

cat <<EOF

== evidence still to collect (a loaded kext proves none of this)
   kmutil showloaded | grep -i marvell
   log show --last 5m --predicate 'process == "kernel"' | grep -iE 'marvell|airport'
   ioreg -r -n ${NAME} -l
   networksetup -listallhardwareports
   airport -s          # or: sudo wdutil scan

== what "loaded" does not mean
   docs/ACCEPTANCE.md lists eight criteria, all still "not verified".  Wi-Fi in
   the menu bar, an SSID in the scan list, or DHCP on some enN each have a named
   way of being true without this driver working (docs/PHASE-08 §6).  The
   bring-up, firmware download, 4-way handshake and key install must be visible
   in the kernel log before any of it counts.

== this load does not survive a reboot
   kmutil load -p is a development load: the kext holds until the machine
   restarts.  To make it persistent, inject the bundle through OpenCore
   (Kernel -> Add; docs/HARDWARE-SETUP.md §3) or re-run this script with
   --skip-build after each boot.

== iterate / undo
   sudo bash scripts/relax-and-install.sh --skip-build   # reinstall after a rebuild
   sudo bash scripts/relax-and-install.sh --uninstall    # unload and remove

EOF

say "done"
