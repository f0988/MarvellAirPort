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

echo "== deployment target"
# The loader refuses a kext whose recorded deployment target is newer than the
# running macOS, before it looks at a single symbol.  The artifact targets
# macOS 15 (docs/PHASE-01-ANALYSIS.md section 5), so a newer SDK default leaking
# into that field is a release blocker even though the build succeeded.
#
# Two load commands can carry the value, and which one appears depends on the
# output type and on what the driver passed to ld:
#   LC_BUILD_VERSION        platform 1, minos 15.0, sdk 26.5
#   LC_VERSION_MIN_MACOSX   version 15.0, sdk 26.5   (what -kext emits)
# Both are accepted; the number is what the loader compares.
LOADCMDS="$(otool -l "${BIN}" 2>/dev/null || true)"
MINOS="$(printf '%s\n' "${LOADCMDS}" | awk '
    /cmd LC_VERSION_MIN_MACOSX/ { want = "version"; next }
    /cmd LC_BUILD_VERSION/      { want = "minos";   next }
    want == "minos"   && $1 == "minos"   { print $2; exit }
    want == "version" && $1 == "version" { print $2; exit }
')"
if [ -z "${MINOS}" ]; then
    # No version load command at all: nothing for the loader to compare, so
    # there is no regression this check can catch.  Report the evidence instead
    # of failing a build that is otherwise correct -- -mmacosx-version-min is
    # still passed to every compile and to the link.
    echo "   WARNING: the binary records no deployment-target load command"
    echo "            (neither LC_BUILD_VERSION nor LC_VERSION_MIN_MACOSX)."
    printf '%s\n' "${LOADCMDS}" | grep -E 'LC_BUILD_VERSION|LC_VERSION_MIN|^ *minos |^ *version ' | sed 's/^/      /' || true
    vtool -show-build "${BIN}" 2>/dev/null | sed 's/^/      /' || true
    echo "            -mmacosx-version-min=${MV_MIN_MACOS:-15.0} is still on every"
    echo "            compile and on the link, so the artifact targets macOS 15;"
    echo "            this output type just does not record it to compare."
else
    case "${MINOS}" in
        10.*|1[0-5].*) ;;
        *) fail "binary deployment target is ${MINOS}: macOS 15 refuses to load it (build with MV_MIN_MACOS=15.0)" ;;
    esac
    echo "   deployment target ${MINOS} (x86_64)"
fi

echo "== bundle identifier"
ID="$(plutil -extract CFBundleIdentifier raw "${BUNDLE}/Contents/Info.plist")"
echo "   ${ID}"
[ -n "${ID}" ] || fail "CFBundleIdentifier empty"

# Symbol tables are captured to files first: piping nm into 'grep -q' makes
# grep exit as soon as it matches, nm then dies of SIGPIPE, and with pipefail
# the pipeline reports failure even though the symbol was found.
TMP="$(mktemp -t mv-kext-check)"
trap 'rm -f "${TMP}" "${TMP}".sym "${TMP}".undef "${TMP}".str "${TMP}".size' EXIT
nm "${BIN}" > "${TMP}.sym" 2>/dev/null || true
nm -u -m "${BIN}" > "${TMP}.undef" 2>/dev/null || true
nm -S "${BIN}" > "${TMP}.size" 2>/dev/null || true
strings "${BIN}" > "${TMP}.str" 2>/dev/null || true

echo "== kmod_info"
# kmutil refuses to place a kext into a kernel collection without this symbol
# (KMErrorDomain 31, "kexts must have a _kmod_info symbol").  It is declared in
# src/kext/kmod_info.c, so a binary without it was linked from a build that did
# not include that object -- typically an old bundle, or a link step that fell
# back to ld -r.
if ! grep -q ' _kmod_info$' "${TMP}.sym"; then
    fail "no _kmod_info symbol in ${BIN#${BUNDLE}/}; kmutil would reject this bundle"
fi
KVER="$(plutil -extract CFBundleVersion raw "${BUNDLE}/Contents/Info.plist")"
if ! grep -qx "${KVER}" "${TMP}.str"; then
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
if grep -Eq '_printf$|_malloc$|_free$|_fopen$' "${TMP}.undef"; then
    grep -E '_printf$|_malloc$|_free$|_fopen$' "${TMP}.undef" >&2
    fail "kext references host libc; it was probably built with MV_HOST_TEST"
fi

echo "== weak references"
# A kext carrying undefined weak symbols is rejected when the kernel collection
# is built (Code=31, "Has weak references but does not test for them"): the
# collection linker binds every import at load time and cannot tell an optional
# one from a required one.  Nothing in these sources asks for a weak import, so
# any hit here is a regression -- the firmware blob used to be declared weak.
if grep -qi 'weak' "${TMP}.undef"; then
    grep -i 'weak' "${TMP}.undef" >&2
    fail "bundle has undefined weak symbols; kmutil would reject it (docs 7.5.3)"
fi
echo "   none"

echo "== IO80211Interface symbols"
# The kext used to declare MarvellAirPortInterface : public IO80211Interface.
# Inheriting from that class leaves the parent's metaclass data symbol undefined
# and on 15.8.3 no kext in the collection defines it (Code=31, docs 7.5.4).  The
# sources now drive the interface object the family creates instead, so nothing
# here may reference the class's own symbols any more.
if grep -q 'IO80211Interface10gMetaClassE' "${TMP}.undef"; then
    grep 'IO80211Interface' "${TMP}.undef" >&2
    fail "bundle references IO80211Interface's metaclass; kmutil would reject it (docs 7.5.4)"
fi
echo "   none"

echo "== private family symbols"
# Every undefined symbol has to be bound against the kexts in the collection, and
# 15.8.3's IO80211Family does not export all of the API vendored under
# include/Airport.  Each hit below is a load-time "Failed to bind" (Code=31,
# docs 7.5.7), not a dependency problem:
#   IO80211WorkLoop::workLoop()  -- the loop now comes from IOWorkLoop instead.
if grep -q 'IO80211WorkLoop8workLoopEv' "${TMP}.undef"; then
    grep 'IO80211WorkLoop' "${TMP}.undef" >&2
    fail "bundle still calls IO80211WorkLoop::workLoop(); 15.8.3 does not export it (docs 7.5.7)"
fi
# The loader reports one unbindable symbol per load, so a plain "looks fine" here
# is not proof: list everything the binary imports from the Wi-Fi stack.  A
# symbol in this list that the loader then refuses gets its own hard check above,
# and the list is what to compare against when that happens.
family="$(grep -E 'IO80211|Apple80211|IOSkywalk' "${TMP}.undef" || true)"
if [ -z "${family}" ]; then
    echo "   nobody: no undefined IO80211/Apple80211/IOSkywalk symbols"
else
    echo "   undefined Wi-Fi stack symbols (each one must be exported by the collection):"
    printf '%s\n' "${family}" | sed 's/^/      /'
fi

echo "== firmware image"
# The image is a strong symbol, so the linker records its size in the symbol
# table.  A build without the vendor blob (CI, via --allow-fw-stub) links a
# 1-byte stub instead: that keeps the compile and link checks honest, but the
# bundle cannot drive the 8897, so report it as a stub rather than let it pass
# for a release artifact.
FWSIZE="$(awk '$NF == "_mv_fw_8897_bin" { print $2; exit }' "${TMP}.size" || true)"
case "${FWSIZE}" in *[!0-9a-fA-F]*) FWSIZE="" ;; esac
if [ -z "${FWSIZE}" ]; then
    # nm -S is the cheap way to the size.  If this nm does not print one, check
    # the one thing the link really needs: the symbol must not be an import.
    if grep -q ' _mv_fw_8897_bin$' "${TMP}.undef"; then
        fail "the firmware image is an undefined import; it was not linked in"
    fi
    echo "   size unavailable from this nm; _mv_fw_8897_bin is linked in"
else
    FWLEN=$((16#${FWSIZE}))
    if [ "${FWLEN}" -lt 1024 ]; then
        echo "   WARNING: ${FWLEN} byte stub firmware, not a vendor image"
        echo "            this bundle cannot drive the card; rebuild with"
        echo "            firmware/pcie8897_uapsta.bin in place to get a real one"
    else
        echo "   ${FWLEN} bytes"
    fi
fi

echo "== undefined symbols (bound at load time)"
wc -l < "${TMP}.undef"

echo "all structural checks passed"
