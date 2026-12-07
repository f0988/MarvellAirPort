#!/bin/bash
#
# MarvellAirPort - 快速诊断脚本
#
# 在真机上运行,收集驱动加载状态和错误信息
#
# SPDX-License-Identifier: GPL-2.0-or-later

set -e

echo "=== MarvellAirPort 快速诊断 ==="
echo ""
echo "时间: $(date)"
echo ""

# 检查是否以 root 运行
if [ "$(id -u)" -ne 0 ]; then
    echo "⚠️  警告: 未以 root 运行,某些检查可能失败"
    echo ""
fi

echo "检查 1: 驱动是否已加载"
echo "----------------------------------------"
if kextstat | grep -q "com.marvell.MarvellAirPort"; then
    echo "✅ 驱动已加载"
    kextstat | grep "com.marvell.MarvellAirPort"
else
    echo "❌ 驱动未加载"
fi

echo ""
echo "检查 2: PCI 设备是否存在"
echo "----------------------------------------"
if system_profiler SPPCIDataType | grep -q "88W8897"; then
    echo "✅ 检测到 Marvell 88W8897 设备"
    system_profiler SPPCIDataType | grep -A 10 "88W8897"
else
    echo "❌ 未检测到 Marvell 88W8897 设备"
fi

echo ""
echo "检查 3: Wi-Fi 接口是否存在"
echo "----------------------------------------"
if ifconfig | grep -q "en"; then
    echo "✅ 检测到网络接口:"
    ifconfig | grep "^en" | cut -d: -f1
else
    echo "⚠️  未检测到网络接口"
fi

echo ""
echo "检查 4: 最近的驱动日志 (最近 5 分钟)"
echo "----------------------------------------"
log show --predicate 'subsystem == "com.marvell.MarvellAirPort"' --last 5m --style compact | tail -20

echo ""
echo "检查 5: 错误日志"
echo "----------------------------------------"
log show --predicate 'subsystem == "com.marvell.MarvellAirPort" AND eventType == error' --last 10m --style compact | tail -10

echo ""
echo "检查 6: 关键初始化日志"
echo "----------------------------------------"
log show --predicate 'subsystem == "com.marvell.MarvellAirPort" AND eventMessage CONTAINS "workloop:"' --last 10m --style compact | tail -5
log show --predicate 'subsystem == "com.marvell.MarvellAirPort" AND eventMessage CONTAINS "start:"' --last 10m --style compact | tail -15

echo ""
echo "=== 诊断完成 ==="
echo ""
echo "建议:"
echo "  - 如果驱动未加载,尝试: sudo kmutil load -b com.marvell.MarvellAirPort"
echo "  - 如果设备未检测到,检查硬件连接"
echo "  - 如果接口不存在,查看错误日志找出失败原因"
echo "  - 完整日志: log show --predicate 'subsystem == \"com.marvell.MarvellAirPort\"' --last 1h"
echo ""
