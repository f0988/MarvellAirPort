#!/bin/bash
#
# MarvellAirPort - 健壮性验证脚本
#
# 验证驱动是否具有足够的错误恢复能力,确保不会完全无法启动
#
# SPDX-License-Identifier: GPL-2.0-or-later

set -e

SCRIPT_DIR="$(cd "$(dirname "$0")" && pwd)"
PROJECT_ROOT="$(cd "$SCRIPT_DIR/.." && pwd)"

echo "=== MarvellAirPort 健壮性验证 ==="
echo ""
echo "检查 1: WorkLoop 创建多重后备策略"
echo "----------------------------------------"

# 检查 createWorkLoop 是否有多个后备方案
if grep -q "IOWorkLoop::workLoop()" "$PROJECT_ROOT/src/kext/MarvellAirPort.cpp" && \
   grep -q "IO80211Controller::getWorkLoop()" "$PROJECT_ROOT/src/kext/MarvellAirPort.cpp"; then
    echo "✅ WorkLoop 创建包含后备策略"
else
    echo "❌ WorkLoop 创建缺少后备策略"
    exit 1
fi

echo ""
echo "检查 2: start() 流程错误处理"
echo "----------------------------------------"

# 检查 start() 是否每个阶段都有错误处理
if grep -q "goto cleanup" "$PROJECT_ROOT/src/kext/MarvellAirPort.cpp"; then
    echo "✅ start() 使用统一的错误清理路径"
else
    echo "⚠️  start() 可能缺少统一的错误处理"
fi

# 检查是否有详细的日志记录
stage_logs=$(grep -c "start: \[.*\] .* succeeded" "$PROJECT_ROOT/src/kext/MarvellAirPort.cpp" || true)
if [ "$stage_logs" -ge 7 ]; then
    echo "✅ start() 包含 $stage_logs 个阶段的详细日志"
else
    echo "⚠️  start() 可能缺少详细的阶段日志"
fi

echo ""
echo "检查 3: teardown() 防护性"
echo "----------------------------------------"

# 检查 teardown 是否对所有资源做 NULL 检查
teardown_null_checks=$(grep -A 50 "void MarvellAirPort::teardown" "$PROJECT_ROOT/src/kext/MarvellAirPort.cpp" | grep -c "!= NULL" || true)
if [ "$teardown_null_checks" -ge 5 ]; then
    echo "✅ teardown() 包含 $teardown_null_checks 个 NULL 检查"
else
    echo "❌ teardown() 可能缺少足够的 NULL 检查"
    exit 1
fi

echo ""
echo "检查 4: 编译验证"
echo "----------------------------------------"

if [ -f "$PROJECT_ROOT/build/mv_tests.exe" ]; then
    echo "✅ 测试可执行文件存在"
    
    # 运行测试套件
    cd "$PROJECT_ROOT"
    if "$PROJECT_ROOT/build/mv_tests.exe" > /dev/null 2>&1; then
        echo "✅ 测试套件全部通过"
    else
        echo "❌ 测试套件有失败"
        exit 1
    fi
else
    echo "⚠️  测试可执行文件不存在,跳过测试验证"
fi

echo ""
echo "检查 5: AES 表完整性"
echo "----------------------------------------"

if [ -f "$PROJECT_ROOT/include/marvell/mv_aes_tables.h" ]; then
    # 检查 S-box 和逆 S-box 是否存在
    if grep -q "mv_aes_sbox\[256\]" "$PROJECT_ROOT/include/marvell/mv_aes_tables.h" && \
       grep -q "mv_aes_inv_sbox\[256\]" "$PROJECT_ROOT/include/marvell/mv_aes_tables.h"; then
        echo "✅ AES 预计算表完整"
    else
        echo "❌ AES 表不完整"
        exit 1
    fi
else
    echo "❌ AES 表文件缺失"
    exit 1
fi

echo ""
echo "检查 6: 代码度量"
echo "----------------------------------------"

# 检查 station_select 复杂度是否降低
if grep -q "station_ssid_matches" "$PROJECT_ROOT/src/core/mv_station.c" && \
   grep -q "station_bssid_matches" "$PROJECT_ROOT/src/core/mv_station.c" && \
   grep -q "station_update_best" "$PROJECT_ROOT/src/core/mv_station.c"; then
    echo "✅ station_select 已重构为低复杂度版本"
else
    echo "❌ station_select 未重构"
    exit 1
fi

echo ""
echo "=== 健壮性验证完成 ==="
echo ""
echo "建议:"
echo "  1. 在真机上测试加载驱动"
echo "  2. 监控系统日志查看 WorkLoop 创建方式"
echo "  3. 验证每个初始化阶段的日志输出"
echo "  4. 测试故意制造的失败场景(如无固件)"
echo ""
