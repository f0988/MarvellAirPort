#!/bin/bash
# MarvellAirPort 一键签名安装脚本
# 仅负责构建（必要时）、ad-hoc 签名、安装和尝试加载。
# 不修改 SIP、AMFI、NVRAM、boot-args 或 OpenCore 配置。
set -euo pipefail
cd "$(dirname "$0")" || exit 1

NAME="MarvellAirPort"
WANT_ID="org.marvellw8897.${NAME}"
DEST="/Library/Extensions/${NAME}.kext"
LOG_DIR="build/logs"
BACKUP_DIR="build/backup"

ASSUME_YES=0
CHECK_ONLY=0
UNINSTALL=0

say()  { printf '== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
die()  { printf 'error: %s\n' "$*" >&2; pause_if_terminal; exit 1; }

pause_if_terminal() {
    if [ -t 0 ]; then
        printf '\n按回车键关闭窗口 (press Return to close) ...'
        read -r _ || true
    fi
}

usage() {
    cat <<'EOF'
用法:
  双击「一键安装.command」
  bash 一键安装.command [选项]

选项:
  --check      只检查 kext、签名、安装和加载状态
  --uninstall  卸载已安装的 kext
  --yes, -y    不提问
  -h, --help   显示帮助

安装流程:
  查找 kext ->（必要时）构建 -> ad-hoc 签名 -> 安装 -> 尝试加载

注意:
  本脚本不会放宽或修改 SIP/AMFI，也不会修改 NVRAM/boot-args。
  macOS 若因安全策略拒绝加载，请按系统支持的方式处理；脚本不会绕过这些限制。
EOF
}

for arg in "$@"; do
    case "${arg}" in
        --check)     CHECK_ONLY=1 ;;
        --uninstall) UNINSTALL=1 ;;
        --yes|-y)    ASSUME_YES=1 ;;
        -h|--help)   usage; pause_if_terminal; exit 0 ;;
        *)           usage >&2; die "未知参数: ${arg}" ;;
    esac
done

if [ "$(uname -s)" != "Darwin" ]; then
    die "这是给 macOS 用的安装器，当前系统是 $(uname -s)。"
fi

OSVER="$(sw_vers -productVersion 2>/dev/null || echo unknown)"
OSBUILD="$(sw_vers -buildVersion 2>/dev/null || echo unknown)"
say "主机: macOS ${OSVER} (${OSBUILD}, $(uname -m))"

have() { command -v "$1" >/dev/null 2>&1; }

# --check 不需要 root；卸载和安装需要管理员权限。
if [ "${CHECK_ONLY}" = 0 ] && [ "$(id -u)" -ne 0 ]; then
    RELAUNCH="/bin/bash $(printf '%q' "$0") --yes"
    if [ "${UNINSTALL}" = 1 ]; then
        RELAUNCH="${RELAUNCH} --uninstall"
    fi
    if ! osascript -e "do shell script \"${RELAUNCH}\" with administrator privileges"; then
        die "没有取得管理员权限，未做任何改动。"
    fi
    pause_if_terminal
    exit 0
fi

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

blob_ok() {
    [ -f src/kext/mv_fw_blob.c ] || return 1
    local img
    for img in firmware/pcie8897_uapsta.bin firmware/pcie8897_uapsta_a0.bin; do
        if [ -f "${img}" ] && [ "${img}" -nt src/kext/mv_fw_blob.c ]; then
            return 1
        fi
    done
    return 0
}

if [ "${CHECK_ONLY}" = 1 ]; then
    say "kext"
    if KEXT="$(find_kext)"; then
        BID="$(plutil -extract CFBundleIdentifier raw "${KEXT}/Contents/Info.plist" 2>/dev/null || echo '?')"
        note "找到: ${KEXT} (${BID})"
        codesign -dv "${KEXT}" 2>&1 | grep -m1 'Signature' | sed 's/^Signature=/签名: /' || true
    else
        note "没有找到 ${NAME}.kext"
    fi
    if [ -d "${DEST}" ]; then note "已安装: ${DEST}"; else note "尚未安装: ${DEST}"; fi
    if have kmutil && kmutil showloaded 2>/dev/null | grep -qi "${NAME}"; then
        note "kext 已加载"
    else
        note "kext 当前未显示为已加载"
    fi
    pause_if_terminal
    exit 0
fi

if [ "${UNINSTALL}" = 1 ]; then
    if [ "${ASSUME_YES}" != 1 ]; then
        printf '将卸载 %s。继续？[y/N] ' "${DEST}"
        ANSWER=""
        read -r ANSWER || ANSWER=""
        case "${ANSWER}" in y|Y|yes|YES) ;; *) die "已取消" ;; esac
    fi
    say "卸载 ${WANT_ID}"
    if have kmutil; then
        kmutil unload -b "${WANT_ID}" 2>/dev/null || warn "未能卸载（可能本来就未加载）"
    fi
    if [ -d "${DEST}" ]; then
        rm -rf "${DEST}"
        say "已删除 ${DEST}"
    else
        note "${DEST} 不存在"
    fi
    pause_if_terminal
    exit 0
fi

say "检查安装包"
KEXT="$(find_kext)" || die "找不到 ${NAME}.kext。请将它放在脚本同目录，或先运行构建脚本。"
KEXT_BID="$(plutil -extract CFBundleIdentifier raw "${KEXT}/Contents/Info.plist" 2>/dev/null || true)"
if [ "${KEXT_BID}" != "${WANT_ID}" ]; then
    die "Bundle ID 不匹配：实际 '${KEXT_BID}'，预期 '${WANT_ID}'。"
fi
say "找到: ${KEXT}"

for tool in plutil codesign ditto; do
    have "${tool}" || die "缺少系统工具: ${tool}"
done
if ! have kmutil && ! have kextutil; then
    die "缺少 kmutil/kextutil，无法尝试加载 kext。"
fi

if [ "${ASSUME_YES}" != 1 ]; then
    if [ ! -t 0 ]; then die "没有终端可以确认；请加 --yes。"; fi
    printf '继续签名并安装？[y/N] '
    ANSWER=""
    read -r ANSWER || ANSWER=""
    case "${ANSWER}" in y|Y|yes|YES) ;; *) die "已取消" ;; esac
fi

mkdir -p "${LOG_DIR}"

# 源码树中固件 blob 过期时，先重新生成并构建。
if [ "${KEXT}" = "build/kext/${NAME}.kext" ] && [ -x scripts/build-kext.sh ] && \
   { [ -f firmware/pcie8897_uapsta.bin ] || [ -f firmware/pcie8897_uapsta_a0.bin ]; } && \
   ! blob_ok; then
    SRC_IMG="firmware/pcie8897_uapsta.bin"
    [ -f "${SRC_IMG}" ] || SRC_IMG="firmware/pcie8897_uapsta_a0.bin"
    say "生成固件 blob"
    python3 - "${SRC_IMG}" src/kext/mv_fw_blob.c <<'PYGEN'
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
    say "重新构建 kext"
    if ! bash scripts/build-kext.sh --keep-going 2>&1 | tee "${LOG_DIR}/build.log"; then
        die "构建失败，日志: ${LOG_DIR}/build.log"
    fi
    KEXT="build/kext/${NAME}.kext"
    KEXT_BID="$(plutil -extract CFBundleIdentifier raw "${KEXT}/Contents/Info.plist" 2>/dev/null || true)"
    [ "${KEXT_BID}" = "${WANT_ID}" ] || die "构建产物的 Bundle ID 不匹配。"
fi

say "ad-hoc 签名"
codesign --force --deep --sign - "${KEXT}"
if ! codesign --verify --strict "${KEXT}"; then
    die "签名校验失败，停止安装。"
fi
note "签名校验通过"

say "安装到 ${DEST}"
if [ -d "${DEST}" ]; then
    mkdir -p "${BACKUP_DIR}"
    BACKUP="${BACKUP_DIR}/${NAME}.kext.$(date +%Y%m%d-%H%M%S)"
    ditto "${DEST}" "${BACKUP}"
    note "旧版本已备份: ${BACKUP}"
    rm -rf "${DEST}"
fi
mkdir -p /Library/Extensions
ditto "${KEXT}" "${DEST}"
chown -R root:wheel "${DEST}"
chmod -R go-w "${DEST}"
chmod 755 "${DEST}/Contents/MacOS/${NAME}"

say "尝试加载"
LOAD_OK=0
if have kmutil; then
    # tee 的退出码永远是 0：管道会吞掉 kmutil 的退出码，加载被拒也会被当成成功。
    # 先存日志再判退出码。
    if kmutil load -p "${DEST}" >"${LOG_DIR}/load.log" 2>&1; then
        LOAD_OK=1
    else
        LOAD_OK=0
    fi
    cat "${LOG_DIR}/load.log"
else
    kextutil -v "${DEST}" 2>&1 | tee "${LOG_DIR}/load.log" || true
fi

if have kmutil && kmutil showloaded 2>/dev/null | grep -qi "${NAME}"; then
    say "加载成功: ${KEXT_BID}"
elif [ "${LOAD_OK}" = 1 ]; then
    warn "加载命令已返回成功，但 kmutil showloaded 未确认。"
else
    warn "macOS 未确认 kext 已加载。"
    note "可查看诊断日志: ${LOG_DIR}/load.log"
    if have kextutil; then
        note "kextutil 依赖/诊断信息（它也会再尝试加载一次）:"
        kextutil -v "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
    note "本脚本没有修改 SIP/AMFI；若系统策略拒绝加载，需要由你自行在系统允许的配置下处理。"
    pause_if_terminal
    exit 1
fi

say "完成：已签名、安装并尝试加载 ${KEXT_BID}"
note "加载成功不等于 Wi-Fi 功能已通过验证。"
pause_if_terminal
