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
FORCE=0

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

# 装载期间实时抓驱动日志。macOS 的 log show 对第三方 kext 的历史消息经常
# 只能解出 <compose failure [UUID]>（格式串所在镜像的 UUID 对不上），而
# log stream 的实时消息是正常展开的；不抓这一份，start() 卡在哪一步只能猜。
STREAM_PID=""
STREAM_LOG=""
stop_stream() {
    if [ -n "${STREAM_PID}" ]; then
        # 用 SIGINT 而不是 SIGTERM：Ctrl-C 是 log stream 的正常停止方式，
        # 它会 flush 掉 stdio 缓冲再退出，重定向到文件时最后几行才不会丢。
        kill -INT "${STREAM_PID}" 2>/dev/null || true
        wait "${STREAM_PID}" 2>/dev/null || true
        STREAM_PID=""
    fi
}
trap stop_stream EXIT

print_stream() {
    stop_stream
    if [ -s "${STREAM_LOG}" ]; then
        say "装载期间的实时驱动日志"
        tail -n 80 "${STREAM_LOG}" | sed 's/^/   /' || true
    fi
}

# epoch 秒 → 本地时间，失败就原样返回（用于 kern.boottime / stat -f%m 的比较说明）。
_mv_time() { date -r "$1" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "$1"; }

usage() {
    cat <<'EOF'
用法:
  双击「一键安装.command」
  bash 一键安装.command [选项]

选项:
  --check      只检查 kext、签名、安装和加载状态
  --uninstall  卸载已安装的 kext
  --yes, -y    不提问
  --force, -f  跳过装载前的 kext 形态预检（_kmod_info、弱符号、固件尺寸）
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
        --force|-f)  FORCE=1 ;;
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
    if [ "${FORCE}" = 1 ]; then
        RELAUNCH="${RELAUNCH} --force"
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
    # 占位镜像（--allow-fw-stub 的产物）不算“已就绪”：它的时间戳可能比新放进来的
    # 固件还新，光比时间会一直复用空镜像。
    if grep -q 'MV-FIRMWARE-STUB' src/kext/mv_fw_blob.c; then
        return 1
    fi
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
    # grep -c（而不是 -q）读完整份输入：-q 一命中就退出会让 kmutil 吃到 SIGPIPE。
    if have kmutil && [ "$(kmutil showloaded 2>/dev/null | grep -ci "${NAME}" || true)" -gt 0 ]; then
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
# 建内核集合时，kmutil 会拒绝两类二进制，报错都是 KMErrorDomain Code=31：
#   1. 缺 _kmod_info（符号由 src/kext/kmod_info.c 提供）
#      "kexts must have a _kmod_info symbol"
#   2. 带未定义的弱符号（多半是固件 blob 没链进去）
#      "Has weak references but does not test for them"
# 两种都必然装不上，所以在改动系统之前就拦下来说清楚。
require_linkable() {   # $1 = bundle 路径
    local bin="$1/Contents/MacOS/${NAME}" weak syms binsize stub
    [ -f "${bin}" ] || return 0
    have nm || return 0
    if [ "${FORCE}" = 1 ]; then
        # 用户明确要求装就不再拦；但把看到的东西打出来，别让“跳过预检”变成
        # “什么都不知道”。
        note "跳过 kext 形态预检（--force）"
        note "kext 二进制: $(stat -f%z "${bin}" 2>/dev/null || echo '?') 字节"
        # nm -S 在 Mach-O 上对每个符号都报 0 尺寸，旧版这里一直打印 0000000000000000。
        # 占位固件的判据是 build-kext.sh 写进去的标记串。
        if [ "$(LC_ALL=C grep -a -c "MV-FIRMWARE-STUB" "${bin}" 2>/dev/null || true)" -gt 0 ]; then
            note "固件: 占位镜像（MV-FIRMWARE-STUB）"
        else
            note "固件: 已链入（无占位标记）"
        fi
        return 0
    fi
    # 符号表先落盘再 grep：nm 输出很大，grep -q 一命中就退出会让 nm 吃到
    # SIGPIPE，pipefail 于是把“找到了”判成失败。
    syms="$(mktemp -t mv-install-nm)"
    nm "${bin}" > "${syms}" 2>/dev/null || true
    nm -u -m "${bin}" > "${syms}.u" 2>/dev/null || true
    # 弱引用同样会被拒：Has weak references but does not test for them.
    weak="$(grep -i weak "${syms}.u" || true)"
    if [ -n "${weak}" ]; then
        rm -f "${syms}" "${syms}.u"
        warn "${1} 带未定义的弱符号，装上去 kmutil 会报 Has weak references…"
        printf '%s\n' "${weak}" | awk 'NR<=5 { print "      " $0 }'
        note "这通常说明固件 blob 没链进去：请重新构建（build-kext.sh 会生成它）。"
        return 1
    fi
    if [ ! -s "${syms}" ]; then
        # nm 本身失败（未选 Xcode、权限、受限 PATH）时输出为空。此时不能
        # 断言符号缺失：用户那台 15.8.3 上就是这样误报，而 kmutil 实际装载成功。
        rm -f "${syms}" "${syms}.u"
        warn "nm 对 ${bin} 没有输出，无法确认 _kmod_info；不拦这次安装。"
        return 0
    fi
    if ! grep -q ' _kmod_info$' "${syms}"; then
        rm -f "${syms}" "${syms}.u"
        warn "${1} 里没有 _kmod_info 符号，装上去 kmutil 也会拒绝它。"
        note "报错会是: kexts must have a _kmod_info symbol (KMErrorDomain Code=31)。"
        note "这个符号由 src/kext/kmod_info.c 提供，请在源码树里重新构建:"
        note "    bash scripts/build-kext.sh --keep-going"
        note "构建产物在 build/kext/${NAME}.kext；让安装脚本用它，或在源码目录里直接跑本脚本。"
        return 1
    fi
    # 固件到底链没链进去，用占位标记串判断，不用 nm -S 的尺寸列：
    # Mach-O 的 nlist 不带符号尺寸，nm -S 在 kext 上对每个符号都打印 0，
    # 于是“0 字节”既可能是占位 stub，也可能是 723540 字节的真镜像——
    # 这条信息毫无分辨力，之前还误导过一轮。占位 blob 由 build-kext.sh 写入
    # 固定标记串（见 mv_fw_blob.c 里的 MV-FIRMWARE-STUB），带真固件的构建里没有它。
    binsize="$(stat -f%z "${bin}" 2>/dev/null || echo 0)"
    note "kext 二进制: ${binsize} 字节"
    # grep -c 读完整份输入，别用 -q（提前退出会让 stat/grep 吃 SIGPIPE）。
    stub="$(LC_ALL=C grep -a -c "MV-FIRMWARE-STUB" "${bin}" 2>/dev/null || true)"
    rm -f "${syms}" "${syms}.u"
    if [ "${stub:-0}" -gt 0 ]; then
        warn "固件是占位镜像（找到 MV-FIRMWARE-STUB 标记）：能装载，但 probe 必失败。"
        note "要真固件：把 pcie8897_uapsta.bin 放进源码树 firmware/ 后重新构建。"
    elif [ "${binsize}" -gt 0 ] && [ "${binsize}" -lt 600000 ]; then
        warn "二进制只有 ${binsize} 字节，像是没把固件链进去（真镜像约 900 KB）。"
    else
        note "固件已链进二进制（无占位标记）"
    fi
    return 0
}

say "找到: ${KEXT}"
require_linkable "${KEXT}" || die "kext 二进制形态不合格，未改动系统。（确认要装就加 --force）"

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

# 固件 blob 缺失或过期时先重新构建：blob 是强符号依赖，缺了链不进去，
# 而带弱引用的二进制会被 kmutil 拒绝（Has weak references…）。
# 生成 blob 的代码只在 build-kext.sh 里有一份，避免两处漂移。
if [ "${KEXT}" = "build/kext/${NAME}.kext" ] && [ -x scripts/build-kext.sh ] && ! blob_ok; then
    say "固件 blob 缺失或过期，重新构建 kext"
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

# kmutil load -p 对“已经加载”的 kext 是空操作：它只把新 bundle 收进内核集合，
# 内核里跑的还是开机时那份旧二进制。不先卸载，装完看到的日志全是旧代码的，
# 甚至一条都没有——上一轮就是这样把“新二进制没跑”误判成“probe 没匹配”。
WAS_LOADED=0
if have kmutil && [ "$(kmutil showloaded 2>/dev/null | grep -ci "${WANT_ID}" || true)" -gt 0 ]; then
    WAS_LOADED=1
    note "${WANT_ID} 已经在运行；装完要卸载旧实例或重启，新二进制才会执行"
fi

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

# ---------------------------------------------------------------------------
# 依赖版本对齐
#   规则是区间匹配：OSBundleLibraries 里写的版本必须落在依赖库的
#   [OSBundleCompatibleVersion, CFBundleVersion] 区间内。com.apple.kpi.* 的下界
#   是 Darwin 8.0，写 1.0 / 0.0 都在下界以下，于是报
#   "could not find version compatible with '...'"(KMErrorDomain 71)——与 SIP、
#   AMFI、签名都无关。这些值随系统版本变，所以按本机现算，不写死。
# ---------------------------------------------------------------------------
say "对齐依赖版本 (OSBundleLibraries)"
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
    note "${id}: ${old:-<无>} -> ${ver}"
}

loaded_ver() {  # $1=bundle id -> CFBundleVersion（已加载的优先，没加载就读磁盘上的 bundle）
    local v="" short f
    # pipefail 下 head 提前关管道会让 grep 收到 SIGPIPE，必须用 || true 兜住。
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
    warn "本机找不到这些依赖库，加载大概率仍会失败:${MISSING}"
    note "用 kextlibs -xml \"${DEST}\" 查看本机真实的库名与版本。"
fi

# IO80211 家族在 15.x 上不再固定：IO80211Interface 这个类可能被挪进
# IO80211Family.kext 的 Contents/PlugIns/ 里，也可能整个家族换了名字。
# 所以不写死路径：扫本机的 IO80211*.kext（含插件），读每个 bundle 真实的
# id 和版本，再用 nm 找出到底是谁导出了 IO80211Interface 的元类符号 ——
# 我们的二进制要的正是这个符号，依赖里必须写它自己的 id。
WIFI_CHOICES=""
WIFI_PROVIDER=""

add_wifi_choice() {   # $1 = bundle 路径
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
# 老 id 优先：名字里带 Legacy 的先来。
for k in ${WIFI_KEXTS}; do
    case "${k}" in
        *IO80211FamilyLegacy*) add_wifi_choice "${k}" ;;
    esac
done
for k in ${WIFI_KEXTS}; do
    add_wifi_choice "${k}"
done
if [ -z "${WIFI_CHOICES}" ]; then
    warn "本机没有任何 IO80211* 依赖库，WLAN 驱动不可能加载。"
else
    note "本机的 IO80211 候选:${WIFI_CHOICES}"
fi

PROVIDER_ID=""
if [ -n "${WIFI_PROVIDER}" ]; then
    PROVIDER_ID="$(/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" "${WIFI_PROVIDER}/Contents/Info.plist" 2>/dev/null || true)"
    note "IO80211Interface 定义在: ${WIFI_PROVIDER} (id=${PROVIDER_ID})"
else
    # 我们已不再继承 IO80211Interface（§7.5.4），所以“本机没有 kext 导出它的元类
    # 符号”是正常状态：15.x 里家族的可执行文件在启动内核集合中，根本不在
    # /System/Library/Extensions 下，nm 自然找不到。只有二进制里仍存在这个**未定义**
    # 符号时才是问题。
    metabin="${KEXT}/Contents/MacOS/${NAME}"
    metaref=0
    if [ -f "${metabin}" ] && have nm; then
        metaref="$(nm -u -m "${metabin}" 2>/dev/null | grep -c "IO80211Interface10gMetaClassE" || true)"
    fi
    if [ "${metaref:-0}" -gt 0 ]; then
        warn "二进制仍引用 IO80211Interface 的元类符号，而本机没有 kext 导出它——装载会报 Cannot find symbol for metaclass。"
        note "见 docs §7.5.4：不要子类化它，用家族自己创建的接口对象。"
    else
        note "二进制不再引用 IO80211Interface 元类符号，无需别人提供（14.x/15.x 上家族二进制在启动内核集合里）"
    fi
fi

WIFI_IDS=""
for pair in ${WIFI_CHOICES}; do WIFI_IDS="${WIFI_IDS} ${pair%%=*}"; done

set_wifi_dep() {   # $1=id $2=ver，先删掉其它 IO80211 家族的键再加这一个
    local id
    for id in com.apple.iokit.IO80211FamilyLegacy com.apple.iokit.IO80211Family ${WIFI_IDS}; do
        if [ "${id}" != "$1" ]; then
            /usr/libexec/PlistBuddy -c "Delete :OSBundleLibraries:${id}" "${PLIST}" 2>/dev/null || true
        fi
    done
    set_lib "$1" "$2"
}

# 本机是否真的有 11ab:2b38。只按 vendor 判会假阳性：<ab110000> 是 Marvell 的厂商
# id，任何一块 Marvell 设备（网卡、SATA 控制器）都会命中；真 device id 是 <382b0000>。
# 之前两个模式一起 grep -c，于是“没有这块卡”被判成“有”，误导了一整轮排查。
pci_8897_nodes() {
    ioreg -l -w0 -c IOPCIDevice 2>/dev/null | awk '
        function flush() {
            if (vid ~ /ab110000/ && did ~ /382b0000/) { print nm; hit = 1 }
            vid = ""; did = ""
        }
        # ioreg 的树形前缀不只有空格/制表符，嵌套节点还带 "|"：
        #   | |   +-o pci11ab,2b38@0  <class IOPCIDevice, ...>
        # 只匹配 ^[ \t]* 会漏掉所有非顶层节点，于是 11ab:2b38 明明在也判成没有。
        /^[ \t|]*\+-o / {
            flush()
            nm = $0
            sub(/^[ \t|]*\+-o /, "", nm)
            next
        }
        /"vendor-id"[ \t]*= <[0-9a-fA-F]+>/ { vid = $0 }
        /"device-id"[ \t]*= <[0-9a-fA-F]+>/ { did = $0 }
        END { flush(); exit (hit ? 0 : 1) }
    '
}

# 装载成功只是第一关：kmutil 把 kext 收进内核集合，并不代表它匹配上了 PCI 设备，
# 更不代表 start() 成功了。最省事的两个判据：IORegistry 里有没有服务实例，以及
# 内核日志里它在说什么。用户不必再自己敲 ioreg/log。
verify_started() {
    local io_class out pci_nodes boot_sec inst_sec
    io_class="${NAME}"      # bundle 名与本类的 IOClass 一致；若哪天改名，这里只是少打一行
    if have ioreg; then
        pci_nodes="$(pci_8897_nodes || true)"
        if [ -n "${pci_nodes}" ]; then
            note "PCI: 本机存在 11ab:2b38"
            printf '%s\n' "${pci_nodes}" | sed 's/^/   /' || true
        else
            warn "IORegistry 里找不到 PCI 设备 11ab:2b38。"
            note "注意 ioreg 打印的 <382b0000> 是 little-endian 字节序，实际 device id 是 0x2b38；"
            note "要同一个节点里 vendor <ab110000> 与 device <382b0000> 同时出现才算这块卡。"
            note "自己核对: ioreg -l -w0 -c IOPCIDevice | grep -E '\"(vendor|device)-id\"'"
        fi
        # kmutil load 返回时 start() 可能还在跑：固件 ready 等待本身最长
        # 150 x 100 ms = 15 秒，加上下载/握手，所以这里最多等 20 秒。
        # 只查一次会把“还没发布”误判成“没有实例”。
        note "等待 start() 完成（固件握手最长约 15 秒）..."
        out=""
        for ((_try = 0; _try < 40; _try++)); do
            out="$(ioreg -rc "${io_class}" -d 2 2>/dev/null || true)"
            if [ -n "${out}" ]; then
                break
            fi
            sleep 0.5
        done
        # grep -c 而不是 -q：-q 一命中就退出，让 printf 吃 SIGPIPE，pipefail 下判断会反过来。
        if [ -n "${out}" ] && [ "$(printf '%s\n' "${out}" | grep -c "${io_class}" || true)" -gt 0 ]; then
            say "设备已匹配: IORegistry 里有 ${io_class} 实例"
            printf '%s\n' "${out}" | grep -E '"(IOClass|IOPCIMatch|IOProviderClass|IOModel)"' \
                | head -n 8 | sed 's/^/   /' || true
        else
            warn "kext 已收进内核集合，但 IORegistry 里没有 ${io_class} 实例。"
            note "分三层看：完全没有 probe 日志 = personality 没匹配上（卡不在或匹配串不对）；"
            note "probe: declined = 匹配上了但被拒；probe: accepted 之后没有 start 日志 = start() 之前就失败。"
            note "probe 里 config space 读回 ffff:ffff、而 ioreg 里是 <ab110000>/<382b0000> = 活体"
            note "config space 读不通（D3cold/链路断开/配置空间受保护），不是卡不对；身份以 IORegistry 属性为准。"
            if [ "${NEED_REBOOT:-0}" = 1 ]; then
                note "注意：本次装的二进制还没运行过（旧实例卸不掉），先重启再判断。"
            else
                # 装进来的时间晚于开机时间，说明开机时加载的不可能是这份文件；
                # 若它开机时就在，内核里跑的就是旧二进制。
                boot_sec="$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*sec = \([0-9][0-9]*\).*/\1/p' | head -n1)"
                inst_sec="$(stat -f%m "${DEST}/Contents/MacOS/${NAME}" 2>/dev/null || true)"
                if [ -n "${boot_sec}" ] && [ -n "${inst_sec}" ] && [ "${inst_sec}" -gt "${boot_sec}" ]; then
                    note "当前二进制 $(_mv_time "${inst_sec}") 才装进来，晚于本次开机 $(_mv_time "${boot_sec}")；"
                    note "如果这个 kext 开机时就已加载，内核里跑的还是旧二进制，重启后再判断。"
                fi
            fi
        fi
    fi
    # dmesg 读的是内核环形缓冲区，不经过 unified log 的归档/解码，第三方 kext
    # 的 IOLog 常常在这里仍是完整可读的；log show 只剩 compose failure 时，
    # 这是最快的旁路。
    if have dmesg; then
        out="$(dmesg 2>/dev/null | grep -i "${NAME}" | tail -n 40 || true)"
        if [ -n "${out}" ]; then
            say "dmesg 里的 ${NAME} 消息（内核缓冲区，通常可直接读）"
            printf '%s\n' "${out}" | sed 's/^/   /'
        fi
    fi
    if have ifconfig; then
        note "当前网络接口:"
        ifconfig -a 2>/dev/null | grep -E '^[a-z0-9]+:' | sed 's/^/   /' || true
    fi
    # 先把实时流停掉并打出来：它覆盖了装载和上面的 start() 等待窗口，
    # 比后面要跑十几秒的 log show 更直接。
    print_stream
    # log show 在这台机器上要十几秒（全量扫描系统日志）。放在最后，前面有用的
    # 信息已经打完，按 ^C 也不会白跑。窗口取 15 分钟而不是 3 分钟：kext 若是开机时
    # 就装载的，start() 的报错发生在开机那一刻，最近几分钟里什么都没有。
    # 按 "MarvellAirPort: " 前缀过滤：驱动每条日志都带它（见 marvellLogSink）。
    if have log; then
        note "历史日志若显示 <compose failure [UUID]>，那是 macOS 对第三方 kext 的"
        note "归档解码问题，不是驱动没说话；以本次的实时捕获为准。"
        note "最近 15 分钟与 ${NAME} 有关的内核日志（末尾 40 行，可能要十几秒，可 ^C 跳过）:"
        log show --last 15m --info --style compact \
            --predicate "senderImagePath CONTAINS \"${NAME}\" OR eventMessage CONTAINS \"${NAME}:\"" \
            2>/dev/null | tail -n 40 | sed 's/^/   /' || true
    fi
}

# 已加载的 kext 没有“热替换”：内核里跑的还是旧代码，换文件、重建 aux KC 都要重启
# 才生效。现场能做的只有先卸载旧实例，让下面的 load 真的把新二进制装进去。
NEED_REBOOT=0
if [ "${WAS_LOADED}" = 1 ]; then
    say "卸载正在运行的旧实例"
    if kmutil unload -b "${WANT_ID}" >"${LOG_DIR}/unload.log" 2>&1; then
        note "旧实例已卸载，接下来加载的是刚装进去的二进制"
    else
        NEED_REBOOT=1
        warn "旧实例卸不掉（可能仍在使用），本次装的二进制要重启后才生效。"
        sed 's/^/   /' "${LOG_DIR}/unload.log" 2>/dev/null || true
    fi
fi

say "尝试加载"
LOAD_OK=0

# 先挂实时日志，再装载。这样即使 log show 那边的历史消息全是
# <compose failure [UUID]>，probe/start 的阶段日志也已经落到文件里了。
STREAM_LOG="${LOG_DIR}/driver-stream.log"
if have log; then
    : >"${STREAM_LOG}"
    log stream --style compact --level debug \
        --predicate "senderImagePath CONTAINS \"${NAME}\" OR eventMessage CONTAINS \"${NAME}:\"" \
        >"${STREAM_LOG}" 2>&1 &
    STREAM_PID=$!
    sleep 1
fi

# 先把提供者单独装载一次：它若在 IO80211Family.kext 的 PlugIns 里，插件通常
# 不能单独装载，那就退而装载它所属的家族，让符号先进内核集合。
if [ -n "${WIFI_PROVIDER}" ] && have kmutil; then
    note "先装载 ${WIFI_PROVIDER}"
    if kmutil load -p "${WIFI_PROVIDER}" >"${LOG_DIR}/provider.log" 2>&1; then
        note "提供者已装载"
    else
        OUTER="${WIFI_PROVIDER%%/Contents/PlugIns/*}"
        if [ "${OUTER}" != "${WIFI_PROVIDER}" ]; then
            note "它是 ${OUTER} 的插件，插件不能单独装载，改试外层家族"
            if kmutil load -p "${OUTER}" >"${LOG_DIR}/provider.log" 2>&1; then
                note "外层家族已装载"
            else
                note "外层家族也没能装载，继续按依赖试一次"
            fi
        else
            note "提供者没能单独装载，继续按依赖试一次"
        fi
    fi
fi

# 提供者排在候选列表最前面。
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
        note "依赖 ${WID} (${WVER})"
        set_wifi_dep "${WID}" "${WVER}"
    fi
    plutil -lint "${PLIST}" >/dev/null || die "改写后的 Info.plist 不合法，停止安装。"
    # plist 改过，签名必须重做，否则内核会因为 bundle 被改动而拒绝。
    codesign --force --deep --sign - "${DEST}" >/dev/null 2>&1 || warn "改写 plist 后重新签名失败"
    if ! have kmutil; then
        kextutil -v "${DEST}" 2>&1 | tee "${LOG_DIR}/load.log" || true
        break
    fi
    # tee 的退出码永远是 0：管道会吞掉 kmutil 的退出码，加载被拒也会被当成成功。
    if kmutil load -p "${DEST}" >"${LOG_DIR}/load.log" 2>&1; then
        LOAD_OK=1
        cat "${LOG_DIR}/load.log"
        break
    fi
    cat "${LOG_DIR}/load.log"
    if [ -n "${WID}" ] && grep -q "which was not found" "${LOG_DIR}/load.log"; then
        note "${WID} 在本机不存在，换下一个候选。"
        continue
    fi
    break
done

# grep -c（而不是 -q）读完整份输入：-q 一命中就退出会让 kmutil 吃到 SIGPIPE。
if have kmutil && [ "$(kmutil showloaded 2>/dev/null | grep -ci "${NAME}" || true)" -gt 0 ]; then
    say "加载成功: ${KEXT_BID}"
    verify_started
elif [ "${LOAD_OK}" = 1 ]; then
    warn "加载命令已返回成功，但 kmutil showloaded 未确认。"
else
    warn "macOS 未确认 kext 已加载。"
    note "可查看诊断日志: ${LOG_DIR}/load.log"
    if have kextutil; then
        note "kextutil 依赖/诊断信息（它也会再尝试加载一次）:"
        kextutil -v "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
    if have kextlibs; then
        note "本机对这组符号给出的依赖清单（含真实版本号）:"
        kextlibs -xml "${DEST}" 2>&1 | sed 's/^/   /' || true
    fi
    note "本脚本没有修改 SIP/AMFI；若系统策略拒绝加载，需要由你自行在系统允许的配置下处理。"
    print_stream
    pause_if_terminal
    exit 1
fi

say "完成：已签名、安装并尝试加载 ${KEXT_BID}"
note "加载成功不等于 Wi-Fi 功能已通过验证。"
if [ "${NEED_REBOOT:-0}" = 1 ]; then
    note "旧实例仍在运行：本次装的二进制要重启后才执行，重启后再跑一次本脚本就能看到它是否 probe/start。"
fi
pause_if_terminal
