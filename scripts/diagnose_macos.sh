#!/bin/bash
#
# MarvellAirPort - 快速诊断脚本
#
# 在真机上运行,收集驱动加载状态和错误信息。只读,不改任何东西。
#
# 判定顺序与 docs/GETTING-STARTED.zh-CN.md §7.6 一致:
#   1. 有没有加载        2. 有没有这块卡      3. personality 有没有匹配上
#   4. start() 走到哪一步 5. 有没有 Wi-Fi 接口  6. 装进来的是不是正在跑的那份
#
# SPDX-License-Identifier: GPL-2.0-or-later

set -uo pipefail

NAME="MarvellAirPort"
BUNDLE_ID="org.marvellw8897.${NAME}"
DEST="/Library/Extensions/${NAME}.kext"
VENDOR="ab110000"     # 11ab = Marvell
DEVICE="382b0000"     # 2b38 = 88W8897

say()  { printf '== %s\n' "$*"; }
note() { printf '   %s\n' "$*"; }
warn() { printf 'warning: %s\n' "$*" >&2; }
have() { command -v "$1" >/dev/null 2>&1; }
epoch_to_time() { date -r "$1" '+%Y-%m-%d %H:%M:%S' 2>/dev/null || echo "$1"; }

echo "=== MarvellAirPort 快速诊断 ==="
echo "时间: $(date)"
echo "主机: $(sw_vers -productVersion 2>/dev/null) ($(sw_vers -buildVersion 2>/dev/null), $(uname -m))"
echo ""

if [ "$(id -u)" -ne 0 ]; then
    warn "未以 root 运行: kmutil showloaded / log show 可能被拒，建议 sudo 再跑一次"
    echo ""
fi

# ---------------------------------------------------------------------------
say "检查 1: kext 是否已加载"
# grep -c 而不是 -q: -q 一命中就退出，让 kmutil 吃 SIGPIPE，pipefail 下判断会反过来。
if have kmutil && [ "$(kmutil showloaded 2>/dev/null | grep -c "${BUNDLE_ID}" || true)" -gt 0 ]; then
    note "已加载:"
    kmutil showloaded 2>/dev/null | grep "${BUNDLE_ID}" | sed 's/^/   /' || true
elif have kextstat && [ "$(kextstat 2>/dev/null | grep -c "${BUNDLE_ID}" || true)" -gt 0 ]; then
    note "已加载（kextstat）:"
    kextstat 2>/dev/null | grep "${BUNDLE_ID}" | sed 's/^/   /' || true
else
    warn "未显示为已加载。先跑 scripts/一键安装.command。"
fi

# ---------------------------------------------------------------------------
say "检查 2: 本机有没有 88W8897 (11ab:2b38)"
# 只按 vendor 判是假阳性: <ab110000> 是 Marvell 的厂商 id，任何一块 Marvell 设备
# (网卡、SATA 控制器) 都会命中。必须同一个节点里 vendor 和 device 都对上。
pci_nodes="$(ioreg -l -w0 -c IOPCIDevice 2>/dev/null | awk -v v="${VENDOR}" -v d="${DEVICE}" '
    function flush() {
        if (vid ~ v && did ~ d) { print nm; hit = 1 }
        vid = ""; did = ""
    }
    # ioreg 的树形前缀不只有空格/制表符，嵌套节点还带 "|"；只匹配 ^[ \t]*
    # 会漏掉所有非顶层节点，于是 11ab:2b38 明明在也判成没有。
    /^[ \t|]*\+-o / {
        flush()
        nm = $0
        sub(/^[ \t|]*\+-o /, "", nm)
        next
    }
    /"vendor-id"[ \t]*= <[0-9a-fA-F]+>/ { vid = $0 }
    /"device-id"[ \t]*= <[0-9a-fA-F]+>/ { did = $0 }
    END { flush(); exit (hit ? 0 : 1) }
' || true)"
if [ -n "${pci_nodes}" ]; then
    note "找到:"
    printf '%s\n' "${pci_nodes}" | sed 's/^/   /'
else
    warn "没有 11ab:2b38。"
    note "没有这块卡时 kext 照样能装载、能进内核集合，但永远匹配不上，probe 不会执行，驱动日志是空的。"
    note "这不是装载失败。当前所有 PCI 设备的 vendor/device:"
    ioreg -l -w0 -c IOPCIDevice 2>/dev/null \
        | grep -E '"(vendor|device)-id"' | sed 's/^/   /' | head -n 20 || true
fi

# ---------------------------------------------------------------------------
say "检查 3: personality 是否匹配 (IORegistry 里有没有 ${NAME} 实例)"
if [ "$(ioreg -rc "${NAME}" -d 2 2>/dev/null | grep -c "${NAME}" || true)" -gt 0 ]; then
    note "已匹配，实例属性:"
    ioreg -rc "${NAME}" -l 2>/dev/null \
        | grep -E '"(IOClass|IOPCIMatch|IOProviderClass|IOModel|IO80211DriverVersion)"' \
        | head -n 8 | sed 's/^/   /' || true
else
    warn "没有实例。三层分开看:"
    note "  完全没有 'probe: offered' 日志 → personality 没匹配上（多半是没有这块卡）"
    note "  'probe: declined'              → 匹配上了但被拒"
    note "  'probe: accepted' 后没有 start → start() 之前就失败了"
fi

# ---------------------------------------------------------------------------
say "检查 4: 驱动日志 (最近 15 分钟)"
if have log; then
    # 驱动每条日志都带 "MarvellAirPort: " 前缀（src/kext/MarvellAirPort.cpp 的
    # marvellLogSink）。窗口不能太短: kext 若是开机时就加载的，start() 的报错在
    # 开机那一刻，最近几分钟里什么都没有。
    #
    # 15.x 上 log show 对第三方 kext 的历史消息经常只剩 <compose failure
    # [UUID]>（格式串所在镜像的 UUID 对不上），所以这里同时按 senderImagePath
    # 过滤：哪怕正文解不出来，至少能确认驱动说过话；正文看实时 log stream。
    out="$(log show --last 15m --info --style compact \
              --predicate "senderImagePath CONTAINS \"${NAME}\" OR eventMessage CONTAINS \"${NAME}:\"" \
              2>/dev/null | tail -n 40 || true)"
    if [ -n "${out}" ]; then
        printf '%s\n' "${out}" | sed 's/^/   /'
        if printf '%s\n' "${out}" | grep -q "compose failure"; then
            note ""
            note "上面有 <compose failure [UUID]>：这是 macOS 的日志归档解码问题，"
            note "不是驱动没说话。正文用实时流看（另开一个窗口，先跑命令再装卸）:"
            note "  log stream --style compact --level debug --predicate 'senderImagePath CONTAINS \"${NAME}\"'"
            note "  sudo kmutil unload -b ${BUNDLE_ID} && sudo kmutil load -p ${DEST}"
        fi
    else
        note "最近 15 分钟没有任何驱动日志。"
        note "也可能只是历史消息被归档成了 compose failure；用上面的 log stream 实时确认。"
    fi
else
    warn "没有 log 命令"
fi

# dmesg 走内核环形缓冲区，不经过 unified log 的归档解码，第三方 kext 的
# IOLog 常常仍可读——这是 compose failure 最快的一条旁路。
if have dmesg; then
    out="$(dmesg 2>/dev/null | grep -i "${NAME}" | tail -n 40 || true)"
    if [ -n "${out}" ]; then
        say "补充: dmesg 里的 ${NAME} 消息"
        printf '%s\n' "${out}" | sed 's/^/   /'
    fi
fi

# ---------------------------------------------------------------------------
say "检查 5: Wi-Fi 接口"
if [ "$(ifconfig -a 2>/dev/null | grep -c '^en' || true)" -gt 0 ]; then
    note "网络接口:"
    ifconfig -a 2>/dev/null | grep -E '^[a-z0-9]+:' | sed 's/^/   /' || true
else
    warn "一个 en* 接口都没有"
fi

# ---------------------------------------------------------------------------
say "检查 6: 内核里跑的是不是磁盘上这份"
boot_sec="$(sysctl -n kern.boottime 2>/dev/null | sed -n 's/.*sec = \([0-9][0-9]*\).*/\1/p' | head -n1)"
if [ -d "${DEST}" ]; then
    inst_sec="$(stat -f%m "${DEST}/Contents/MacOS/${NAME}" 2>/dev/null || true)"
    note "磁盘上的二进制: $([ -n "${inst_sec:-}" ] && epoch_to_time "${inst_sec}" || echo '不存在')"
    note "本次开机时间:   $([ -n "${boot_sec:-}" ] && epoch_to_time "${boot_sec}" || echo '未知')"
    if [ -n "${boot_sec:-}" ] && [ -n "${inst_sec:-}" ] && [ "${inst_sec}" -gt "${boot_sec}" ]; then
        warn "二进制比本次开机还新: 如果这个 kext 开机时就已加载，内核里跑的是旧二进制，重启后才换。"
    fi
else
    note "${DEST} 不存在"
fi

echo ""
say "诊断完成"
note "完整日志: log show --last 2h --info --predicate 'eventMessage CONTAINS \"${NAME}: \"'"
note "装载/卸载: sudo kmutil load -p ${DEST} / sudo kmutil unload -b ${BUNDLE_ID}"
