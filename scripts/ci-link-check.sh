#!/bin/bash
#
# Opportunistic kernel-collection link check.
#
# The two failures this project spent the longest on -- an undefined parent
# metaclass symbol and a subclass vtable shorter than the superclass's -- are
# both raised by the kernel collection *linker*, not by the compiler and not by
# kextlibs.  That linker is kmutil, so the only way to see them before a user
# installs the bundle is to ask kmutil to build a throwaway collection that
# contains it:
#
#   kmutil create --arch x86_64 --variant-suffix develop --no-authorization \
#       --boot-path ... --system-path ... --aux-path ... <bundle>
#
# Hosted CI runners are VMs with SIP on and full boot security, where creating a
# collection is refused, so this script treats "the host will not do it" as a
# skip and only fails when kmutil actually rejects the bundle.  Dropping it on a
# self-hosted runner on a Mac with SIP disabled turns it into a real gate: the
# same linking step the installer's kmutil load performs, without touching the
# machine's own collections.
#
# Exit codes: 0 = accepted or skipped, 1 = rejected, 2 = usage error.
set -u

BUNDLE="${1:-build/kext/MarvellAirPort.kext}"

# The comparison this script makes is against the *running* IO80211Controller.
# macOS 26 renumbered that vtable (V2, out of scope -- docs/PHASE-01-ANALYSIS.md),
# so on a newer host an otherwise correct 15-targeted bundle fails for the wrong
# reason.  Hosted runners are now macOS 26 arm64, which cannot hold an x86_64
# collection either.  Only a macOS 15 x86_64 host gives a meaningful answer.
HOST_OS="$(sw_vers -productVersion 2>/dev/null || echo unknown)"
HOST_ARCH="$(uname -m)"
case "${HOST_OS}" in
    15.*) ;;
    *) echo "== skipped: needs a macOS 15 host (this is ${HOST_OS} ${HOST_ARCH})"; exit 0 ;;
esac
if [ "${HOST_ARCH}" != "x86_64" ]; then
    echo "== skipped: needs an x86_64 host (this is ${HOST_OS} ${HOST_ARCH})"
    exit 0
fi

if [ ! -d "${BUNDLE}" ]; then
    echo "no bundle at ${BUNDLE}; build it first" >&2
    exit 2
fi

if ! command -v kmutil >/dev/null 2>&1; then
    echo "no kmutil on this host; skipping the link check"
    exit 0
fi

if ! sudo -n true 2>/dev/null; then
    echo "no passwordless sudo; skipping the link check"
    exit 0
fi

WORK="$(mktemp -d "${TMPDIR:-/tmp}/mv-linkcheck.XXXXXX")"
trap 'rm -rf "${WORK}"' EXIT

echo "== kmutil create (throwaway collection)"
sudo kmutil create \
    --arch x86_64 \
    --variant-suffix develop \
    --no-authorization \
    --new-name com.apple.kernel.develop \
    --boot-path "${WORK}/BootKernelExtensions.kc" \
    --system-path "${WORK}/SystemKernelExtensions.kc" \
    --aux-path "${WORK}/AuxiliaryKernelExtensions.kc" \
    "${BUNDLE}" > "${WORK}/out.txt" 2>&1
RC=$?
cat "${WORK}/out.txt"

if [ "${RC}" -eq 0 ]; then
    echo "== accepted: the collection linker took the bundle as-is"
    exit 0
fi

# A rejection is checked first, so a message that also mentions the host (for
# example an authorization failure while building a collection) is not mistaken
# for a skip.  These are the four verdicts this project has actually hit, plus
# the generic kmutil wrapper.
if grep -qiE 'building a collection|cannot be placed in kernel collection|Malformed vtable|Cannot find symbol|_kmod_info|weak reference' "${WORK}/out.txt"; then
    echo "== REJECTED: the collection linker refused the bundle (see the output above)" >&2
    exit 1
fi

# Everything here means the host would not create a collection at all -- or its
# kmutil does not take this command form -- which says nothing about the bundle.
if grep -qiE 'not permitted|permission denied|authorization|not supported|cannot create|read-only|secure boot|unrecognized|invalid option|unknown option|usage:' "${WORK}/out.txt"; then
    echo "== skipped: this host will not create a kernel collection (see the output above)"
    exit 0
fi

echo "== kmutil create failed for an unrecognised reason (see the output above)" >&2
exit 1
