#!/bin/bash
# Structural checks on the kext bundle produced by build-kext.sh.
#
# These checks are deliberately shallow: they prove the bundle is shaped like a
# kext and that the plist says what the IO80211 stack needs to match us.  They
# do NOT prove the driver works -- only a loaded driver on the target machine
# can do that, and the README says so.
set -euo pipefail

ROOT="$(cd "$(dirname "${BASH_SOURCE[0]}")/.." && pwd)"
BUNDLE="${ROOT}/build/kext/MarvellAirPort.kext"
BIN="${BUNDLE}/Contents/MacOS/MarvellAirPort"
fail() { echo "FAIL: $*" >&2; exit 1; }

[ -d "${BUNDLE}" ] || fail "bundle missing: ${BUNDLE}"
[ -f "${BUNDLE}/Contents/Info.plist" ] || fail "Info.plist missing"
[ -f "${BIN}" ] || fail "binary missing"

echo "== bundle"
plutil -lint "${BUNDLE}/Contents/Info.plist"

echo "== binary"
file "${BIN}" | tee /tmp/kext-file.txt
grep -q "kext bundle" /tmp/kext-file.txt || fail "not an MH_KEXT_BUNDLE object"

echo "== bundle identifier"
ID="$(plutil -extract CFBundleIdentifier raw "${BUNDLE}/Contents/Info.plist")"
echo "   ${ID}"
[ -n "${ID}" ] || fail "CFBundleIdentifier empty"

echo "== kmod_info"
# kmutil refuses to place a kext into a kernel collection without this symbol
# (KMErrorDomain 31, "kexts must have a _kmod_info symbol").  It is declared in
# src/kext/kmod_info.c, so a binary without it was linked from a build that did
# not include that object -- typically an old bundle, or a link step that fell
# back to ld -r.
if ! nm "${BIN}" 2>/dev/null | grep -q ' _kmod_info$'; then
    fail "no _kmod_info symbol in ${BIN#${BUNDLE}/}; kmutil would reject this bundle"
fi
KVER="$(plutil -extract CFBundleVersion raw "${BUNDLE}/Contents/Info.plist")"
if ! strings "${BIN}" | grep -qx "${KVER}"; then
    fail "CFBundleVersion ${KVER} does not appear in the binary; kmod_info was built with a different version"
fi
echo "   _kmod_info present, module version ${KVER}"

echo "== personalities"
python3 - "${BUNDLE}/Contents/Info.plist" <<'PY'
import plistlib, sys
with open(sys.argv[1], "rb") as fh:
    info = plistlib.load(fh)
pers = info.get("IOKitPersonalities") or {}
if not pers:
    sys.exit("FAIL: no IOKitPersonalities")
for name, p in pers.items():
    print(f"   {name}: IOClass={p.get('IOClass')} provider={p.get('IOProviderClass')} match={p.get('IOPCIPrimaryMatch')}")
    if p.get("IOProviderClass") != "IOPCIDevice":
        sys.exit(f"FAIL: {name}: provider must be IOPCIDevice")
    match = (p.get("IOPCIPrimaryMatch") or "").lower()
    if "2b3811ab" not in match:
        sys.exit(f"FAIL: {name}: IOPCIPrimaryMatch must target 0x2b3811ab, got {match!r}")
libs = info.get("OSBundleLibraries") or {}
for need in ("com.apple.kpi.iokit", "com.apple.kpi.libkern", "com.apple.iokit.IOPCIFamily",
             "com.apple.iokit.IONetworkingFamily", "com.apple.iokit.IO80211FamilyLegacy"):
    if need not in libs:
        sys.exit(f"FAIL: OSBundleLibraries is missing {need}")
print("   OSBundleLibraries:", ", ".join(sorted(libs)))
PY

echo "== no host libc"
if nm -u "${BIN}" 2>/dev/null | grep -Eq '_printf$|_malloc$|_free$|_fopen$'; then
    nm -u "${BIN}" | grep -E '_printf$|_malloc$|_free$|_fopen$'
    fail "kext references host libc; it was probably built with MV_HOST_TEST"
fi

echo "== undefined symbols (bound at load time)"
nm -u "${BIN}" | wc -l

echo "all structural checks passed"
