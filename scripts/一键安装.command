#!/bin/bash
# SPDX-License-Identifier: GPL-2.0-or-later
#
# MarvellAirPort - 一键安装（放宽限制 + 签名 + 安装 + 加载）
#
# 用法：把 MarvellAirPort.kext（和可选的 pcie8897_uapsta.bin）放到本文件同一个
#       目录，然后在访达里双击「一键安装.command」。
#
# Design: the whole procedure lives in this ONE file.  A .command is whatever is
# next to it, and a release is a folder someone copied to a USB stick, so a
# script that sources ../scripts/helper bash would break exactly where it is
# needed.  build-kext.sh and check-kext.sh are invoked here as subprocesses
# (.command files only run when the file itself is executable), and for a
# release folder that carries only the built .kext there is nothing to build.
#
# What it does, in order:
#   1. finds the kext next to this file (or in build/kext/ for a source tree),
#   2. lowers SIP/AMFI exactly as far as an unsigned kext needs
#      (amfi_get_out_of_my_way=1 in boot-args, CSR_ALLOW_UNTRUSTED_KEXTS |
#      CSR_ALLOW_UNAPPROVED_KEXTS in csr-active-config),
#   3. re-signs the bundle (ad-hoc) and verifies it,
#   4. backs up the previous install, copies to /Library/Extensions, loads,
#   5. checks with kmutil showloaded that the load actually happened.
#
# What it cannot do, and does not pretend to:
#   * prove Wi-Fi works.  A loaded kext proves the kernel accepted the bundle;
#     docs/ACCEPTANCE.md is still all "not verified".
#   * disable SIP on a running system.  csr-active-config is protected; lowering
#     it is a Recovery / OpenCore action.  When the write is refused the script
#     prints the exact recovery step and exits 3 instead of installing halfway.
#   * reboot for you unless asked: the new restrictions only take effect after a
#     restart (csr-active-config and boot-args are read once at boot), so the
#     FIRST run relaxes and stops (or reboots with --reboot) and the second run
#     installs.  Re-reading NVRAM cannot tell "just written" from "booted with
#     it", so a cookie variable (marvell_relax, value = a timestamp) is run
#     through the boot: a value already recorded in the sqlite state file was
#     written before this boot, therefore it took effect.
#
# Exit codes: 0 = done, 1 = error, 2 = usage, 3 = reboot / Recovery needed.

set -euo pipefail
cd "$(dirname "$0")" || exit 1

NAME="MarvellAirPort"
WANT_ID="org.marvellw8897.${NAME}"
DEST="/Library/Extensions/${NAME}.kext"
LOG_DIR="build/logs"
BACKUP_DIR="build/backup"

DO_REBOOT=0
ASSUME_YES=0
CHECK_ONLY=0
UNINSTALL=0

say()  { printf '== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die()  { printf 'error: %s\n' "$*" >&2; pause_if_terminal; exit 1; }
stuck() { printf 'error: %s\n' "$*" >&2; pause_if_terminal; exit 3; }

# A .command launched from the Finder closes its window the moment the script
# exits, which hides both the report and any error.  Only pause on a real
# terminal; a piped or scripted run must not wait for input.
pause_if_terminal() {
    if [ -t 0 ]; then
        printf '\n按回车键关闭窗口 (press Return to close) ...'
        read -r _ || true
    fi
}

usage() {
    cat <<'EOF'
用法: 双击「一键安装.command」，或在终端里
      bash 一键安装.command [选项]

  --check      只检查状态（SIP/AMFI/kext/是否已加载），不做任何改动
  --uninstall  卸载并删除已安装的 kext
  --yes        不提问
  --reboot     放宽限制后自动重启（第一次运行结束时）
  -h, --help   本帮助

第一次运行：放宽 SIP/AMFI 后停止，要求重启（或带 --reboot 直接重启）。
重启后再双击同一个文件：它会跳过放宽、直接签名安装并加载。

退出码: 0 完成, 1 错误, 2 用法错误, 3 需要重启/进恢复模式
EOF
}

for arg in "$@"; do
    case "${arg}" in
        --check)     CHECK_ONLY=1 ;;
        --uninstall) UNINSTALL=1 ;;
        --yes|-y)    ASSUME_YES=1 ;;
        --reboot)    DO_REBOOT=1 ;;
        -h|--help)   usage; pause_if_terminal; exit 0 ;;
        *)           usage >&2; die "未知参数: ${arg}" ;;
    esac
done

# ---------------------------------------------------------------------------
# 0. 环境检查
# ---------------------------------------------------------------------------

if [ "$(uname -s)" != "Darwin" ]; then
    die "这是给 macOS 用的安装器，只会在 macOS 上运行（当前是 $(uname -s)）。
       在 Windows/Linux 上只能构建和测试可移植核心：
       cmake -S . -B build && cmake --build build"
fi

OSVER="$(sw_vers -productVersion 2>/dev/null || echo unknown)"
OSBUILD="$(sw_vers -buildVersion 2>/dev/null || echo unknown)"
IS_ARM64=0
if [ "$(sysctl -n hw.optional.arm64 2>/dev/null || echo 0)" = "1" ]; then
    IS_ARM64=1
fi

have() { command -v "$1" >/dev/null 2>&1; }

# --check 不需要 root；其余动作要写 NVRAM、/Library/Extensions 并调用 kmutil。
if [ "${CHECK_ONLY}" = 0 ] && [ "${UNINSTALL}" = 0 ] && [ "$(id -u)" -ne 0 ]; then
    # 用 osascript 弹出系统密码框：双击运行窗口里没有可以输入 sudo 密码的地方。
    # 这里只重新启动本脚本，不做任何改动；密码错误时 osascript 返回非零，原样透传。
    RELAUNCH="/bin/bash $(printf '%q' "$0") --yes"
    if [ "${DO_REBOOT}" = 1 ]; then
        RELAUNCH="${RELAUNCH} --reboot"
    fi
    if ! osascript -e "do shell script \"${RELAUNCH}\" with administrator privileges"; then
        die "没有取得管理员权限，未做任何改动。"
    fi
    pause_if_terminal
    exit 0
fi

if [ "${IS_ARM64}" = 1 ]; then
    die "这台机器是 Apple 芯片。88W8897 只出现在 Intel Mac 上，bundle 也只编了
       x86_64；请在目标 Intel 机器（Surface Pro 6）上运行。"
fi

say "主机: macOS ${OSVER} (${OSBUILD}, $(uname -m))"
case "${OSVER}" in
    15.*|26.*) ;;
    *) warn "这个 kext 是照 macOS 15 写的；${OSVER} 可能需要改代码" ;;
esac

# ---------------------------------------------------------------------------
# 1. 找到 kext
# ---------------------------------------------------------------------------

# 先找本目录（发布包），再找 build/kext（源码树）。
find_kext() {
    local candidate root
    for root in "." "build/kext"; do
        for candidate in "${root}/${NAME}.kext" "${root}"; do
            if [ -d "${candidate}/Contents" ] && [ -f "${candidate}/Contents/Info.plist" ]; then
                printf '%s' "${candidate}"
                return 0
            fi
        done
    done
    return 1
}

blob_ok() { # 0 when src/kext/mv_fw_blob.c exists and is not older than the image
    [ -f src/kext/mv_fw_blob.c ] || return 1
    local img
    for img in firmware/pcie8897_uapsta.bin firmware/pcie8897_uapsta_a0.bin; do
        if [ -f "${img}" ] && [ "${img}" -nt src/kext/mv_fw_blob.c ]; then
            return 1
        fi
    done
    return 0
}

# ---------------------------------------------------------------------------
# 2. SIP / AMFI 状态
# ---------------------------------------------------------------------------

# nvram -p 用制表符分隔名字和值，字节渲染成 %xx。打印值本身，或什么都不打印。
nvram_value() {
    nvram -p 2>/dev/null | awk -F'\t' -v k="$1" '$1 == k { print $2; exit }' || true
}

# csr-active-config 是四个字节，小端序。打印十进制值；缺失或解析不了时返回非零。
sip_value() {
    local raw hex
    raw="$(nvram_value csr-active-config)"
    [ -n "${raw}" ] || return 1
    hex="$(printf '%s' "${raw}" | tr -cd '0-9a-fA-F')"
    [ "${#hex}" -eq 8 ] || return 1
    python3 -c 'import sys; print(int.from_bytes(bytes.fromhex(sys.argv[1]), "little"))' "${hex}" 2>/dev/null
}

encode_csr() { # 十进制 -> 小端 %xx%xx%xx%xx
    python3 -c 'import sys; v = int(sys.argv[1]) & 0xffffffff; print("".join("%" + "%02x" % b for b in v.to_bytes(4, "little")))' "$1"
}

# CSR_ALLOW_UNTRUSTED_KEXTS(0x1) 让非 Apple 签名的 kext 能加载；
# CSR_ALLOW_UNAPPROVED_KEXTS(0x100) 去掉逐台批准的要求。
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

restrictions_ok() {
    sip_ok || return 1
    amfi_ok || return 1
    return 0
}

print_restrictions() {
    local v
    if v="$(sip_value)"; then
        if sip_ok; then
            note "SIP:      csr-active-config = 0x$(printf '%08x' "${v}")  已允许未签名 kext"
        else
            note "SIP:      csr-active-config = 0x$(printf '%08x' "${v}")  不允许未签名 kext"
        fi
    else
        note "SIP:      csr-active-config 未设置（SIP 处于开机默认值）"
    fi
    note "AMFI:     boot-args = '$(nvram_value boot-args)'"
    if amfi_ok; then
        note "          amfi_get_out_of_my_way=1 已存在"
    else
        note "          amfi_get_out_of_my_way=1 缺失"
    fi
    if have csrutil; then
        note "csrutil:  $(csrutil status 2>/dev/null | head -n 1)"
    fi
}

# “这台机器已经按当前限制重启过”的标记。
#   state_get <key>          读上次写入的值
#   state_set <key> <value>  写（sqlite3 是系统自带的）
#   state_has_key <key>      是否存在
STATE_DB="${HOME:-/tmp}/.marvellw8897-install.sqlite"
state_run() { /usr/bin/sqlite3 -batch "${STATE_DB}" "CREATE TABLE IF NOT EXISTS s(k TEXT PRIMARY KEY, v TEXT); $1" 2>/dev/null; }
state_get() { /usr/bin/sqlite3 -batch "${STATE_DB}" "SELECT v FROM s WHERE k='$1'" 2>/dev/null || true; }
state_set() { state_run "INSERT INTO s VALUES('$1','$2') ON CONFLICT(k) DO UPDATE SET v=excluded.v" || true; }
state_has_key() { [ -n "$(state_get "$1")" ]; }

# NVRAM 里的标记值每次放宽都会变；值在 sqlite 里记过 = 这个值在本次开机前就已写入 =
# 机器已经带着它重启过。没记过 = 刚写入、还没生效。
COOKIE="marvell_relax"
COOKIE_TAG_PREFIX="cookie-"

# 0 = 已放宽且已生效
# 1 = 已写入，需要重启
# 2 = 写入失败（只能靠 OpenCore / 恢复模式）
RELAX_STATE=0

relax_restrictions() {
    local args new v want before after
    before="$(nvram_value "${COOKIE}")"

    if restrictions_ok; then
        if [ -n "${before}" ] && state_has_key "${COOKIE_TAG_PREFIX}${before}"; then
            say "SIP/AMFI 已放宽，并且本机已在放宽后重启过"
            RELAX_STATE=0
        else
            say "SIP/AMFI 本来就已经放宽（由你自己的配置设置），无需改动"
            RELAX_STATE=0
        fi
        return 0
    fi

    args="$(nvram_value boot-args)"
    if amfi_ok; then
        say "AMFI: boot-args 里已有 amfi_get_out_of_my_way=1"
    else
        new="${args:+${args} }amfi_get_out_of_my_way=1"
        say "AMFI: 往 boot-args 添加 amfi_get_out_of_my_way=1"
        note "(保留原有 boot-args: '${args}')"
        nvram boot-args="${new}" 2>/dev/null || warn "AMFI: nvram 拒绝写入 boot-args"
        amfi_ok || warn "AMFI: 写入后 boot-args 仍不含该参数"
    fi

    if v="$(sip_value)"; then
        if sip_ok; then
            say "SIP: csr-active-config 0x$(printf '%08x' "${v}") 已允许未签名 kext"
        else
            want=$(( v | CSR_NEEDED ))
            say "SIP: csr-active-config 0x$(printf '%08x' "${v}") -> 0x$(printf '%08x' "${want}")"
            note "(只加 CSR_ALLOW_UNTRUSTED_KEXTS | CSR_ALLOW_UNAPPROVED_KEXTS)"
            nvram csr-active-config="$(encode_csr "${want}")" 2>/dev/null || warn "SIP: nvram 拒绝写入 csr-active-config"
            sip_ok || warn "SIP: 写入后 csr-active-config 仍不允许未签名 kext"
        fi
    else
        say "SIP: csr-active-config 未设置；写入 0x00000101"
        nvram csr-active-config="$(encode_csr 0x101)" 2>/dev/null || warn "SIP: nvram 拒绝写入 csr-active-config"
    fi

    after="$(nvram_value "${COOKIE}")"
    if [ -n "${after}" ] && state_has_key "${COOKIE_TAG_PREFIX}${after}"; then
        # NVRAM 已经有值但前面判断不一致：以实际读取为准。
        if restrictions_ok; then RELAX_STATE=0; else RELAX_STATE=1; fi
    elif restrictions_ok; then
        # 两个变量都读得到需要的值，但内核可能还没用上它们：只有标记证明重启过。
        RELAX_STATE=1
    else
        RELAX_STATE=2
    fi

    if [ "${RELAX_STATE}" = 1 ]; then
        local tag
        tag="$(date +%s)"
        if nvram "${COOKIE}"="${tag}" 2>/dev/null; then
            state_set "${COOKIE_TAG_PREFIX}${tag}" 1
            say "限制已写入 NVRAM（下次开机生效）"
        else
            warn "无法写入 NVRAM 标记；重启后请直接再运行一次本文件"
        fi
    fi
}

explain_stuck() {
    cat >&2 <<EOF

error: SIP 仍未放宽到能加载未签名 kext。

这不是脚本的问题：csr-active-config 受保护，降低它只能在 OpenCore 或恢复模式里做，
运行中的系统不允许改。

Surface Pro 6 + OpenCore（本项目支持的路径）：
  1. 挂载 EFI，打开 EFI/OC/config.plist（U 盘里的备份别拔）。
  2. NVRAM -> Add -> GUID 7C436110-AB2A-4BBB-A880-FE41995C9F82：
       csr-active-config = EF0F0000   (data，4 字节)
       boot-args        += amfi_get_out_of_my_way=1
  3. 重启，然后再次双击本文件。

真 Mac（含 T2）：
  1. 重启进恢复模式（Intel：Cmd-R；T2：长按电源键 -> 选项 -> 恢复）。
  2. 实用工具 -> 终端：csrutil disable   （或 csrutil enable --without kext）
  3. 仅 T2：启动安全性实用工具 -> “允许从已识别的开发者管理内核扩展”，重启。
  4. 重启，然后再次双击本文件。

不要靠“关掉所有安全检查”来修它：上面这两项位加上 AMFI 启动参数，就是本 kext 需要的
全部。
EOF
}

# ---------------------------------------------------------------------------
# --check
# ---------------------------------------------------------------------------

if [ "${CHECK_ONLY}" = 1 ]; then
    say "SIP / AMFI"
    print_restrictions
    say "kext"
    if KEXT="$(find_kext)"; then
        BID="$(plutil -extract CFBundleIdentifier raw "${KEXT}/Contents/Info.plist" 2>/dev/null || echo '?')"
        note "在本目录找到: ${KEXT}  (${BID})"
        note "签名: $(codesign -dv "${KEXT}" 2>&1 | grep -m1 'Signature' | sed 's/^Signature=//')"
    else
        note "本目录没有 ${NAME}.kext，也没有 build/kext/${NAME}.kext"
    fi
    if [ -d "${DEST}" ]; then
        note "已安装到 ${DEST}"
    else
        note "未安装到 ${DEST}"
    fi
    say "加载状态"
    if LOADED="$(kmutil showloaded 2>/dev/null)"; then
        if printf '%s\n' "${LOADED}" | grep -qi "${NAME}"; then
            note "已加载（这只说明内核接受了 bundle，不代表 Wi-Fi 能用）"
        else
            note "未加载"
        fi
    else
        note "kmutil showloaded 需要 root：sudo bash \"$0\" --check"
    fi
    note "下一步：双击本文件（会要求管理员密码）"
    pause_if_terminal
    exit 0
fi

# ---------------------------------------------------------------------------
# --uninstall
# ---------------------------------------------------------------------------

if [ "${UNINSTALL}" = 1 ]; then
    confirm() {
        printf '将卸载 %s 并删除 %s。继续？[y/N] ' "${WANT_ID}" "${DEST}"
        local a=""
        read -r a || a=""
        case "${a}" in y|Y|yes|YES) ;; *) die "已取消" ;; esac
    }
    [ "${ASSUME_YES}" = 1 ] || confirm
    say "卸载 ${WANT_ID}"
    kmutil unload -b "${WANT_ID}" 2>/dev/null || warn "kmutil unload 被拒绝；它可能本来就没加载"
    if [ -d "${DEST}" ]; then
        rm -rf "${DEST}"
        say "已删除 ${DEST}"
    else
        say "${DEST} 本来就不存在"
    fi
    note "如果 kext 是通过 OpenCore 注入的（Kernel -> Add），还要从 config.plist"
    note "里删掉那一条；删掉 bundle 并不会撤销注入。"
    pause_if_terminal
    exit 0
fi

# ---------------------------------------------------------------------------
# 3. 预检 + 确认
# ---------------------------------------------------------------------------

say "检查"
print_restrictions

KEXT="$(find_kext)" || die "本目录里找不到 ${NAME}.kext。
       发布包：把 ${NAME}.kext 放在本文件同一目录。
       源码树：先编译（bash scripts/build-kext.sh）。"

KEXT_BID="$(plutil -extract CFBundleIdentifier raw "${KEXT}/Contents/Info.plist")"
if [ "${KEXT_BID}" != "${WANT_ID}" ]; then
    die "${KEXT} 的 CFBundleIdentifier 是 '${KEXT_BID}'，不是 '${WANT_ID}'。
       这看来不是本项目的 kext，不会加载它。"
fi
say "kext: ${KEXT} (${KEXT_BID})"

EMBED_NOTE=0
for tool in plutil codesign ditto; do
    have "${tool}" || die "缺少系统工具 ${tool}"
done
if ! have kmutil && ! have kextutil; then
    die "缺少 kmutil/kextutil，无法加载 kext"
fi
if grep -a -q "${NAME}\.kext" "${KEXT}/Contents/MacOS/${NAME}" 2>/dev/null || \
   grep -a -q "pcie8897_uapsta" "${KEXT}/Contents/MacOS/${NAME}" 2>/dev/null; then
    EMBED_NOTE=1
fi
note "固件: $([ "${EMBED_NOTE}" = 1 ] && echo 'bundle 内似乎已嵌入镜像' || echo '无法确认是否嵌入固件（不影响安装）')"

note "风险: 坏的 kext 在加载时可能让机器 panic。第一次尝试前，按
       docs/HARDWARE-SETUP.md 准备好能启动的 OpenCore U 盘和 config.plist 备份。"

if [ "${ASSUME_YES}" != 1 ]; then
    if [ ! -t 0 ]; then
        die "没有终端可以确认；加 --yes 跳过提问"
    fi
    printf '继续？[y/N] '
    ANSWER=""
    read -r ANSWER || ANSWER=""
    case "${ANSWER}" in y|Y|yes|YES) ;; *) die "已取消" ;; esac
fi

# ---------------------------------------------------------------------------
# 4. 放宽限制
# ---------------------------------------------------------------------------

say "放宽限制"
relax_restrictions

mkdir -p "${LOG_DIR}"

# 需要重新编译时（源码树 + 有固件），用项目自己的脚本；否则直接用现有 bundle。
if [ "${KEXT}" = "build/kext/${NAME}.kext" ] && [ -x scripts/build-kext.sh ] && \
   { [ -f firmware/pcie8897_uapsta.bin ] || [ -f firmware/pcie8897_uapsta_a0.bin ]; } && \
   ! blob_ok; then
    SRC_IMG="firmware/pcie8897_uapsta.bin"
    [ -f "${SRC_IMG}" ] || SRC_IMG="firmware/pcie8897_uapsta_a0.bin"
    say "源码树：生成固件 blob 并重新编译"
    python3 - "${SRC_IMG}" src/kext/mv_fw_blob.c <<'PY'
import sys
src, dst = sys.argv[1], sys.argv[2]
data = open(src, "rb").read()
with open(dst, "w") as f:
    f.write("/* generated from %s - SPDX-License-Identifier: GPL-2.0-or-later */\n" % src)
    f.write("#include <stdint.h>\n")
    f.write("const uint8_t mv_fw_8897_bin[] = {\n")
    for off in range(0, len(data), 16):
        f.write("    " + ",".join("0x" + "%02x" % b for b in data[off:off + 16]) + ",\n")
    f.write("};\n")
    f.write("const uint32_t mv_fw_8897_bin_len = %d;\n" % len(data))
PY
    if ! bash scripts/build-kext.sh --keep-going 2>&1 | tee "${LOG_DIR}/build.log"; then
        die "编译失败，第一个 error 在 ${LOG_DIR}/build.log。kext 层在本项目里
       从未编译成功过，这是预期的首轮失败，请不要靠删检查来“通过”。"
    fi
    KEXT="build/kext/${NAME}.kext"
fi

# ---------------------------------------------------------------------------
# 5. 签名（每次安装都重新签，bundle 可能被复制过、权限被改过）
# ---------------------------------------------------------------------------

say "签名（ad-hoc）"
codesign --force --deep --sign - "${KEXT}"
if ! codesign --verify --strict "${KEXT}" 2>/dev/null; then
    warn "codesign --verify 没通过；内核可能会拒绝加载这个 bundle"
else
    note "签名校验通过"
fi

# ---------------------------------------------------------------------------
# 6. 需要重启就停在这里，不要在旧限制下硬装
# ---------------------------------------------------------------------------

if [ "${RELAX_STATE}" = 2 ]; then
    explain_stuck
    stuck "限制没有生效，未安装。"
fi

if [ "${RELAX_STATE}" = 1 ]; then
    cat >&2 <<EOF

== 限制已写入，但只有重启后才生效
   csr-active-config 和 boot-args 由内核在开机时读取一次。

  未安装任何东西。kext 已编好并签好名。

  下一步：重启后，再次双击同一个「一键安装.command」——
          它会跳过放宽，直接安装并加载。
EOF
    if [ "${DO_REBOOT}" = 1 ]; then
        say "即将重启"
        sync
        if have shutdown; then
            /sbin/shutdown -r now
        else
            reboot
        fi
        exit 0
    fi
    stuck "请重启后再双击一次。"
fi

if ! restrictions_ok; then
    explain_stuck
    stuck "限制没有生效，未安装。"
fi

# ---------------------------------------------------------------------------
# 7. 安装
# ---------------------------------------------------------------------------

say "安装到 ${DEST}"
if [ -d "${DEST}" ]; then
    mkdir -p "${BACKUP_DIR}"
    BACKUP="${BACKUP_DIR}/${NAME}.kext.$(date +%Y%m%d-%H%M%S)"
    ditto "${DEST}" "${BACKUP}"
    note "旧 bundle 已备份到 ${BACKUP}"
    rm -rf "${DEST}"
fi
mkdir -p /Library/Extensions
ditto "${KEXT}" "${DEST}"
chown -R root:wheel "${DEST}"
chmod -R go-w "${DEST}"
chmod 755 "${DEST}/Contents/MacOS/${NAME}"

say "加载"
LOAD_OK=0
if have kmutil; then
    if kmutil load -p "${DEST}" 2>&1 | tee "${LOG_DIR}/load.log"; then
        LOAD_OK=1
    fi
else
    warn "没有 kmutil（macOS 11 以前），改用 kextutil -l"
fi
if [ "${LOAD_OK}" = 0 ]; then
    warn "加载没有成功，上面的信息就是诊断"
    if have kextutil; then
        note "kextutil 诊断（它也会再尝试加载一次）："
        kextutil -v "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
fi

if kmutil showloaded 2>/dev/null | grep -qi "${NAME}" || \
   systemextensionsctl list 2>/dev/null | grep -q "${NAME}"; then
    say "已加载: ${KEXT_BID} 出现在 kmutil showloaded 里"
else
    warn "${KEXT_BID} 没有出现在 kmutil showloaded 里——没有加载成功。"
    note "先读拒绝原因，别急着怪驱动："
    note "sudo kmutil load -p ${DEST}"
    note "sudo kextutil -v ${DEST}"
    note "log show --last 3m --predicate 'process == \"kernel\"' | grep -i -E 'marvell|airport'"
    pause_if_terminal
    exit 1
fi

cat <<EOF

== 关于 /Library/Extensions 与受系统保护的目录
   本脚本以 sudo 身份（双击时经系统密码框提权）直接调用 kmutil，不经过守护进程，
   所以“受系统保护的目录”限制对它不生效，不需要额外放行。只有改成由 LaunchDaemon
   或系统扩展代理代劳时，才需要在脚本里加上对应 daemon 的放行。

== 请按回车查看加载后的状态
EOF
if [ -t 0 ]; then
    [ "${ASSUME_YES}" = 1 ] || { printf '[回车=查看] '; read -r _ || true; }
fi

say "状态"
ioreg -r -n "${NAME}" -l 2>/dev/null | grep -E '"(IOClass|IOModel|IOPCIPrimaryMatch|IOProviderClass|IODeviceMemory|name)"' || \
    note "IORegistry 里暂时没有 ${NAME} 对象：personality 还没附着"
note "查 PCI: ioreg -p IOService -n IOPCIDevice | grep -i -A2 marvell"
note "查端口: networksetup -listallhardwareports"
note "查扫描: airport -s   # 或 sudo wdutil scan"
note "查日志: log show --last 5m --predicate 'process == \"kernel\"' | grep -iE 'marvell|airport'"

cat <<EOF

== 这次加载撑不过重启
   kmutil load -p 是开发用加载；重启后需要重跑本文件（会再签名再加载），
   或者通过 OpenCore 的 Kernel -> Add 注入（docs/HARDWARE-SETUP.md §3）。
   kext 虽然复制进了 /Library/Extensions，但没有进 kernel collection，
   所以下次开机它不会自己回来——这是预期行为，不是加载失败。

== 回退
   bash "一键安装.command" --uninstall

EOF

say "完成：签名 + 安装 + 加载了 ${KEXT_BID}"
note "注意：这只说明内核接受了 bundle。docs/ACCEPTANCE.md 的八条验收标准仍全部未验证，"
note "      必须在内核日志里看到 bring-up、固件下载、四步握手和密钥安装，才算 Wi-Fi 真的工作。"
pause_if_terminal
