# MarvellAirPort 上手教程（简体中文）

> **先读这段。** 这是一个仍在开发中的项目：可移植驱动核心已经实现并有主机测试，
> 但 macOS kext 层从未在真实硬件上验证过，`docs/ACCEPTANCE.md` 里的 8 条验收标准
> **目前全部未验证**。本教程教你如何构建、测试、尝试加载以及采集证据；它**不**承诺
> 装完就能连 Wi-Fi。任何“成功”的结论都必须以 `docs/ACCEPTANCE.md` 要求的证据为准。

本教程分三条路线：

| 路线 | 需要什么 | 你能得到什么 |
|---|---|---|
| A. 主机核心 | Windows / Linux / macOS，CMake、C 编译器、Python 3 | 构建并运行 3000+ 项主机测试、静态一致性检查、固件镜像解析 |
| B. 编译 kext | macOS 15 + Xcode 16.x 命令行工具，Intel x86_64 目标 | `build/kext/MarvellAirPort.kext`，结构检查与签名 |
| C. 上机试验 | Surface Pro 6、macOS 15/OpenCore、88W8897、固件 blob | 加载驱动并按顺序采集日志与系统状态 |

---

## 0. 当前状态与边界

- 目标硬件：Microsoft Surface Pro 6，Marvell Avastar 88W8897（PCIe，
  `11ab:2b38`）。
- 目标系统：macOS Sequoia 15.x，Intel x86_64，通过 OpenCore/OCLP 安装。
- 固件：`pcie8897_uapsta.bin`（B0，chip rev `0x1200`）或
  `pcie8897_uapsta_a0.bin`（A0，`0x1100`）。仓库**不附带**固件。
- 私有 API：`IO80211Controller`、`IO80211Interface`、`apple80211_*` 都是 Apple
  私有接口，需要放宽 SIP/AMFI，且可能随 macOS 版本失效。
- 不要用“界面里出现 Wi-Fi”“扫描到 SSID”单独证明驱动可用；必须同时看到驱动日志、
  `kmutil showloaded`、`ioreg` 和真实的扫描/关联记录。

---

## 1. 准备环境

### 1.1 主机核心（路线 A）

- CMake ≥ 3.16。
- 任意 C99 编译器：
  - Windows：MinGW-w64（推荐）或 MSVC；
  - Linux/macOS：gcc 或 clang。
- Python 3（运行 `scripts/check-surface.py`）。
- 可选：CMake 的 `ctest`。

Windows 下如果使用 MinGW，确认：

```powershell
cmake --version
gcc --version
python --version
```

### 1.2 编译 kext（路线 B）

- macOS 15（CI 使用 macOS 15 + Xcode 16.4）。
- Xcode 命令行工具，且已选择正确的开发者目录：

```sh
xcode-select -p
xcrun --sdk macosx --show-sdk-path
```

- **Kernel.framework 头文件**。kext 需要 `IOKit/IOCommandGate.h` 等内核头，
  它们位于 SDK 的 `System/Library/Frameworks/Kernel.framework/Headers`。
  先检查：

```sh
SDK="$(xcrun --sdk macosx --show-sdk-path)"
ls "$SDK/System/Library/Frameworks/Kernel.framework/Headers/IOKit/IOCommandGate.h"
```

如果文件不存在，安装与当前 macOS 版本匹配的 **Kernel Debug Kit (KDK)**。
`scripts/build-kext.sh` 会自动在下面两个位置查找：

```text
$SDK/System/Library/Frameworks/Kernel.framework
/Library/Developer/KDKs/KDK_*.kdk/System/Library/Frameworks/Kernel.framework
```

也可以手动确认 KDK：

```sh
ls -d /Library/Developer/KDKs/KDK_*.kdk
```

- 目标架构是 **x86_64**（Intel kext）。Apple Silicon 机器可以交叉编译，但最终
  只能加载到 Intel 目标机上。

### 1.3 上机（路线 C）

- 一台已装好 macOS 15 的 Surface Pro 6，OpenCore 能正常启动。
- 一个**已知可启动的 U 盘**，里面有当前 `config.plist` 的备份；错误的 kext 配置
  可能导致无法启动。
- 固件 blob（见下一节）。

---

## 2. 获取代码与固件

进入仓库根目录：

```sh
cd /path/to/MarvellW8897
```

### 2.1 放置固件

从设备厂商包或 Linux firmware 包取得 8897 固件，放到：

```text
firmware/pcie8897_uapsta.bin       # B0，通常先试这个
# 或
firmware/pcie8897_uapsta_a0.bin    # A0
```

`firmware/*.bin` 已在 `.gitignore` 中，**不要提交固件**。

如果不确定卡是 A0 还是 B0：先按 B0 构建；驱动 probe 失败时再换 A0。芯片版本
可从寄存器 `0xC58` 读取（先写 `0x80C00000` 再读回），细节见
`firmware/README.md`。

### 2.2 可选：先检查固件结构

在路线 A 构建完成后运行：

```sh
./build/mv_fwinfo firmware/pcie8897_uapsta.bin
```

Windows：

```powershell
.\build\mv_fwinfo.exe firmware\pcie8897_uapsta.bin
```

它只做结构检查：记录链、段边界、payload 偏移；不验证 CRC，也不证明固件能被硬件接受。

---

## 3. 路线 A：构建并测试可移植核心

### 3.1 配置与编译

Windows（MinGW）：

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
```

Linux/macOS：

```sh
cmake -S . -B build -G "Unix Makefiles"
cmake --build build
```

如果 `build/` 已用别的生成器配置过，换一个目录，例如 `build-core`，避免
CMake 报生成器不匹配。

### 3.2 运行测试

Windows：

```powershell
.\build\mv_tests.exe
ctest --test-dir build --output-on-failure
```

Linux/macOS：

```sh
./build/mv_tests
ctest --test-dir build --output-on-failure
```

`ctest --test-dir` 需要 CMake 3.20 及以上；旧版本可进入 `build/` 后运行
`ctest --output-on-failure`。直接运行 `mv_tests` 也足够。

预期最后一行类似：

```text
N checks, 0 failures
```

并返回退出码 0。测试数量会随固件是否存在而变化（`tests/test_fw_real.c` 在
`firmware/pcie8897_uapsta.bin` 存在时会多跑真实镜像检查），不要死记某个数字。

### 3.3 静态一致性检查

这些检查不需要 macOS，也不需要编译器：

```sh
python3 scripts/check-surface.py --self-test
python3 scripts/check-surface.py
```

Windows 上如果只有 `python`：

```powershell
python scripts/check-surface.py --self-test
python scripts/check-surface.py
```

预期：

```text
self-test ok: all 4 mistake classes detected
0 finding(s) over 6 source(s), ... core prototype(s), ... Apple symbols
```

它检查四类错误：kext 拼错核心符号、核心函数参数个数不对、`MV_LOG*` 格式串与参数
不匹配、使用了 `include/Airport/` 未声明的 Apple 符号。它**不是编译器**，不检查
类型，也不理解 IOKit。

---

## 4. 路线 B：在 macOS 上编译 kext

> 这一层在 CI 中仍在修编译错误。第一次运行很可能失败；请保留完整日志，不要为了
> “通过”而删掉检查。`--keep-going` 会尽量一次列出所有翻译单元的错误。

### 4.1 生成固件 C 数组

kext 通过 `mv_fw_8897_bin[]` / `mv_fw_8897_bin_len` 引用固件，这两个是**强符号**：
带弱引用的 kext 会被 kmutil 直接拒绝（见 §7.5.3），所以固件数组必须真的链进二进制。

`scripts/build-kext.sh` 现在会自己生成 `src/kext/mv_fw_blob.c`（该文件已被
`.gitignore` 忽略）：只要 `firmware/pcie8897_uapsta.bin` 存在且新于 blob，它就重新
生成；两者都没有就报错停下。需要手动生成时：

```sh
python3 - <<'PY'
src = 'firmware/pcie8897_uapsta.bin'
dst = 'src/kext/mv_fw_blob.c'
data = open(src, 'rb').read()
with open(dst, 'w') as f:
    f.write('/* generated from %s — SPDX-License-Identifier: GPL-2.0-or-later */\n' % src)
    f.write('#include <stdint.h>\n')
    f.write('const uint8_t mv_fw_8897_bin[] = {\n')
    for off in range(0, len(data), 16):
        f.write('    ' + ','.join('0x%02x' % b for b in data[off:off+16]) + ',\n')
    f.write('};\n')
    f.write('const uint32_t mv_fw_8897_bin_len = %d;\n' % len(data))
PY
```

`scripts/build-kext.sh` 会自动编译 `src/kext/*.c`，所以生成后不需要改脚本。
**少了这个文件不能构建**：链接会报 `undefined symbol: _mv_fw_8897_bin`，这是有意的，
因为弱引用版本虽然能链出来，却会在加载时被拒（§7.5.3）。

没有厂商镜像的构建机可以传 `--allow-fw-stub`，或设 `MV_ALLOW_FW_STUB=1`。它链进去
的数组长度是 0：链接与符号检查照常通过，`firmwareImage()` 却返回 NULL，probe 一定会
失败。这种产物只是用来验证源码还能编译，`scripts/check-kext.sh` 会打印
`WARNING: … byte stub firmware`，`scripts/一键安装.command` 会直接拒绝安装它。

CI 不把固件放进仓库（见 NOTICE），而是**在构建前下载**：kext 作业从 linux-firmware
取 `mrvl/pcie8897_uapsta.bin`（该项目以 LICENCE.Marvell 分发这个二进制），并要求
SHA-256 等于 `cf4f51f41bd7ef4d7fe65fb76b8a2a0897bc70a0742bc4aea13d93b03fffd03a`——
即 `include/marvell/mv_fw.h` 里记录的那份 723,540 字节镜像，换一份就得重测记录布局。
下载成功时产物名是 `MarvellAirPort-kext`（可加载的 kext）。下载失败，或下到的文件不是
那份 723,540 字节的镜像时，回落到占位镜像，产物名变成
`MarvellAirPort-kext-nofirmware`，日志里会有对应说明；大小对得上但哈希变了（上游重建过
镜像）仍然会用，只是打一条 warning，提示必要时重测 `mv_fw.h` 的记录布局。想指向自己的
镜像，就设仓库变量 `MV_FW_URL`（此时不校验哈希，只打印摘要和大小）。

### 4.2 构建

```sh
bash scripts/build-kext.sh --keep-going
```

常用参数：

- `--keep-going`：某个文件失败后继续编译其他文件，最后一次报告所有错误；
- `--verbose`：打印每个 `clang` / `clang++` 命令；
- `--allow-fw-stub`（或 `MV_ALLOW_FW_STUB=1`）：没有 `firmware/*.bin` 时也把链接
  走完，链进去的是零长度占位镜像。产物能加载、驱动不起来，只用于在没有厂商镜像的
  机器上验证源码还能编译（CI 就是这么用的）。占位 blob 里会写一个固定标记串
  `MV-FIRMWARE-STUB`（见 `scripts/build-kext.sh` 生成的 `mv_fw_blob.c`），安装脚本靠
  `grep -a` 找这个标记判断固件真假，并打印 bundle 大小做交叉验证，但**不阻止安装**；
  想跳过全部预检可以加 `--force`。

  不要用 `nm -S` 的尺寸列判断固件大小：Mach-O 的符号表不带尺寸，`nm -S` 在 kext 上
  对每个符号都报 0，所以真镜像（723540 字节）和占位 stub 读出来都是
  `0000000000000000`。这条曾经误导过一轮排查。

成功时最后会看到：

```text
== done: .../build/kext/MarvellAirPort.kext
```

如果失败，先看第一个 `error:`，再对照第 7 节排查。

### 4.3 结构检查

```sh
bash scripts/check-kext.sh
```

它会检查：

- bundle、`Info.plist`、可执行文件存在；
- `plutil -lint` 通过；
- 二进制是 `MH_KEXT_BUNDLE`；
- `CFBundleIdentifier` 非空；
- PCI personality 匹配 `0x2b3811ab`；
- `OSBundleLibraries` 包含 IOKit、libkern、IOPCIFamily、IONetworkingFamily、
  IO80211FamilyLegacy；
- 没有泄漏宿主 libc 符号（`printf`/`malloc` 等）。

成功最后一行：

```text
all structural checks passed
```

这些只是结构检查，不证明能加载或工作。

### 4.4 签名

放宽 AMFI 后，ad-hoc 签名通常够用：

```sh
codesign --force --deep --sign - build/kext/MarvellAirPort.kext
```

检查签名信息：

```sh
codesign -dv --verbose=4 build/kext/MarvellAirPort.kext
```

### 4.5 检查产物

```sh
file build/kext/MarvellAirPort.kext/Contents/MacOS/MarvellAirPort
plutil -p build/kext/MarvellAirPort.kext/Contents/Info.plist
```

`file` 应显示 `Mach-O 64-bit kext bundle x86_64`。

---

## 5. 路线 C：安装并加载到 Surface Pro 6

> 以下步骤来自 `docs/HARDWARE-SETUP.md`，全部属于**未在真机执行过**的 runbook。
> 操作前先备份 OpenCore 的 `config.plist` 到 U 盘。

### 5.1 放宽 AMFI / SIP

先确认当前状态：

```sh
nvram boot-args
csrutil status
nvram csr-active-config
```

要求：

- `boot-args` 包含 `amfi_get_out_of_my_way=1`（OCLP 在非 Apple 硬件上通常已设置）；
- SIP 已按 OCLP 的方式放宽（常见 `csr-active-config` 为 `EF0F0000`，以你的
  OpenCore 配置为准）。

如果不满足，修改 OpenCore 的 `NVRAM` 配置并重启。不要把“关掉所有安全检查”当作
解决方案；只放宽加载这个 kext 所必需的部分。

### 5.2 方式一：OpenCore 注入（推荐，可复现）

1. 把整个 bundle 复制到：

   ```text
   EFI/OC/Kexts/MarvellAirPort.kext
   ```

2. 编辑 `config.plist` 的 `Kernel -> Add`，新增一项：

   | 键 | 值 |
   |---|---|
   | `BundlePath` | `MarvellAirPort.kext` |
   | `ExecutablePath` | `Contents/MacOS/MarvellAirPort` |
   | `PlistPath` | `Contents/Info.plist` |
   | `Enabled` | `true` |
   | `Arch` | `x86_64` |

   `MinKernel` / `MaxKernel` 可留空。不要把这个 kext 加到 `Kernel -> Block`。

3. 重启，然后按 5.4 检查。

### 5.3 方式二：临时加载（仅用于迭代）

```sh
sudo kmutil load -p build/kext/MarvellAirPort.kext
```

macOS 15 可能拒绝这种按路径加载的方式；如果被拒绝，用 5.2 的 OpenCore 注入，
不要反复尝试绕过签名/依赖检查。加载后检查：

```sh
kmutil showloaded | grep -i marvell
```

卸载（bundle id 来自 `src/kext/Info.plist`）：

```sh
sudo kmutil unload -b org.marvellw8897.MarvellAirPort
```

如果 `kmutil` 报 unsigned、wrong identifier 或 unsatisfied `OSBundleLibraries`，
那条消息就是诊断，不要删检查来“修好”它。

### 5.4 加载后的第一轮检查

```sh
kmutil showloaded | grep -i marvell
ioreg -r -n MarvellAirPort -l
ioreg -p IOService -n IOPCIDevice
```

- `kmutil showloaded` 有输出：kext 至少被内核接受。
- `ioreg` 出现 `MarvellAirPort`：personality 匹配到了 PCI 设备。
- 接下来看驱动日志：

```sh
log show --last 5m --predicate 'process == "kernel"' | grep -iE 'marvell|airport'
```

重点找：PCIe BAR 映射、固件下载、HW spec、MAC 地址、第一条失败原因。

---

## 6. 采证：怎样判断“真的工作了”

按顺序保存原始输出，不要只截一张“已连接”的图。

```sh
# 1. 驱动是否加载
kmutil showloaded | grep -i marvell

# 2. 驱动自己的日志（固件下载、bring-up、关联、密钥）
log show --last 5m --predicate 'process == "kernel"' | grep -iE 'marvell|airport'

# 3. PCI 设备与驱动对象
ioreg -r -n MarvellAirPort -l
ioreg -p IOService -n IOPCIDevice

# 4. 是否出现原生 Wi-Fi 硬件端口
networksetup -listallhardwareports
ifconfig -l

# 5. 扫描（airport 在新系统中可能已被移除或行为变化）
airport -s
# 如果 airport 不存在，可用图形界面的「无线诊断」查看，或直接以驱动日志中的
# SCAN 请求 / SCAN_RESULT 为准（见第 6 节）
```

判定标准（与 `docs/ACCEPTANCE.md` 一致）：

| 现象 | 不能证明什么 | 需要同时看到什么 |
|---|---|---|
| 界面出现 Wi-Fi | 驱动已关联 | 驱动日志里的 bring-up、`setSCAN_REQ` / `SCAN_RESULT` |
| 扫描到 SSID | 扫描是实时的 | 新鲜的扫描请求、匹配的 BSSID/RSSI、手机也能看到同一网络 |
| UI 显示“已连接” | 4-way handshake 成功 | EAPOL 日志、`install_ptk`、`install_gtk`、密钥被接受 |
| DHCP 拿到地址 | 流量走的是这张卡 | `ifconfig enX` 的 BSSID 与驱动日志一致，网关 ARP/`ping` 成功 |
| `enN` 存在 | 驱动还活着 | 同一秒的 `kmutil showloaded` 和驱动日志 |

完整验收表见 `docs/ACCEPTANCE.md`；目前 8 条全部是 **not verified**。

---

## 7. 常见问题

### 7.1 `error: a kernel extension can only be built on macOS`

`scripts/build-kext.sh` 只能在 Darwin 上运行。Windows 上请走路线 A；kext 必须
在 macOS 上编译。

### 7.2 `'IOKit/IOCommandGate.h' file not found`

SDK 里没有 Kernel.framework 内核头。安装匹配的 KDK，或确认
`xcrun --sdk macosx --show-sdk-path` 指向正确的 Xcode。脚本会回退到
`/Library/Developer/KDKs/KDK_*.kdk`。

### 7.3 编译报 `-Werror` / 大量错误

使用：

```sh
bash scripts/build-kext.sh --keep-going
```

把完整日志保存下来。当前 kext 层仍在修编译，失败是正常阶段，不要通过删除
`-Werror` 或检查脚本来“通过”。

### 7.4 `check-kext.sh` 说 bundle missing / not MH_KEXT_BUNDLE

构建没有成功，或链接步骤失败。先看 `build-kext.sh` 的输出；不要只跑
`check-kext.sh`。

### 7.5 `kmutil load` 被拒绝

常见原因：

- 未放宽 AMFI/SIP；
- 签名不被接受；
- `OSBundleLibraries` 依赖不满足；
- bundle id 或架构不匹配；
- 加载的是 arm64 而不是 x86_64。

先看 `log show` 里的拒绝原因和 `kmutil` 的原始报错。

#### 7.5.1 `could not find version compatible with '1.0'`

完整报错形如：

```
Error Domain=KMErrorDomain Code=71 "Unable to resolve dependencies: 'Kext
org.marvellw8897.MarvellAirPort v0.7.0 ...' names a dependency on
'com.apple.kpi.iokit', but could not find version compatible with '1.0'."
```

这是 `Info.plist` 里 `OSBundleLibraries` 的**版本号**问题，与 SIP、AMFI
(`amfi_get_out_of_my_way=1`)、ad-hoc 签名都无关——加载在依赖解析阶段就被拒绝了。

匹配规则不是“最低版本”，而是**区间**：写下的 required 版本必须落在被依赖库的
`[OSBundleCompatibleVersion, CFBundleVersion]` 区间内（含端点）。由此可知：

- `com.apple.kpi.*` 的下界是 Darwin 8.0。所以 `8.0.0` 在 10.4 到 15 之间都能用；
  写 `1.0` 或 `0.0` **都低于下界**，会被拒——`0.0` 并不表示“任意版本”，
  这是常见误解，改之前实测过两次：`1.0` 和 `0.0` 都被拒。
- `com.apple.iokit.*`（IOPCIFamily、IONetworkingFamily、IO80211Family…）的版本
  是各家自己的编号，`1.0` 同样不保证落在区间内。

修法（已经做进脚本）：`一键安装.command` 在安装时读运行中的系统，
把 `com.apple.kpi.*` 写成 `$(uname -r)`（本机 Darwin 版本，正好是区间上界），
把 `com.apple.iokit.*` 写成对应库已加载的 `CFBundleVersion`，然后重新签名。
所以 plist 里不用写死版本号。

手工核对用：

```sh
uname -r                                        # 本机 Darwin 版本
kmutil showloaded | grep -E 'IO80211|IONetworking|IOPCI'
kextlibs -xml /Library/Extensions/MarvellAirPort.kext   # 本机对这组符号给出的依赖清单
```

改完之后如果换成 `names a dependency on 'com.apple.iokit.IO80211FamilyLegacy', which was not found`，
说明的是另一件事：这个库在你系统上不存在。**15.8.3 (24H241) 实测**：

```
$ ls -d /System/Library/Extensions/IO80211*.kext
/System/Library/Extensions/IO80211Family.kext
```

也就是只剩下 `IO80211Family.kext`，`IO80211FamilyLegacy.kext` 已经没有了。两个 bundle 的
identifier 不同（`com.apple.iokit.IO80211FamilyLegacy` / `com.apple.iokit.IO80211Family`），
所以依赖名不能写死。

脚本现在这样处理，不需要你先跑任何命令：

1. 用 `find` 扫 `/System/Library/Extensions`、`/System/Library/DriverExtensions`、
   `/Library/Extensions`（最多 4 层）下的 `IO80211*.kext`，**包括
   `Contents/PlugIns` 里的插件**——15.x 上真正的实现常常是插件，而不是顶层那个 bundle；
2. 读每个 bundle 的真实 `CFBundleIdentifier` / `CFBundleVersion`（不猜名字）；
3. 用 `nm -gU` 查它的 `Contents/MacOS` 里有没有 `IO80211Interface10gMetaClassE`，
   有就认定为“定义 IO80211Interface 的那一个”，日志打 `IO80211Interface 定义在: <路径>`；
4. 先把这一个单独 `kmutil load` 一次（插件装不上就退回装载它所属的外层家族），
   再把这一个的真实 id 写成依赖、其余 IO80211 键全部删掉，避免上次安装的残留挡路。

日志里会打出 `本机的 IO80211 候选: ...`、`IO80211Interface 定义在: ...` 和
`依赖 <id> (<version>)`，直接看就知道用了哪个。

自己核对：

```sh
ls -d /System/Library/Extensions/IO80211*.kext
/usr/libexec/PlistBuddy -c "Print :CFBundleIdentifier" \
    /System/Library/Extensions/IO80211Family.kext/Contents/Info.plist
/usr/libexec/PlistBuddy -c "Print :CFBundleVersion" \
    /System/Library/Extensions/IO80211Family.kext/Contents/Info.plist
```

`kextutil -v <bundle>` 会一次列出**全部**解析不了的依赖，比 `kmutil` 只报第一个有用。
注意 `kextlibs` 必须用 `sudo` 跑：安装后的 bundle 是 `root:wheel` 且 `Info.plist` 权限 700，
非 root 读不到，会误报 `has no Info.plist file`。

#### 7.5.2 `kexts must have a _kmod_info symbol`

完整报错形如：

```
Error Domain=KMErrorDomain Code=31 "Error occurred while building a collection:
   1: One or more binaries has an error which prevented linking.  See other errors.
   2: Could not use 'org.marvellw8897.MarvellAirPort' because: cannot be placed in
      kernel collection because: kexts must have a _kmod_info symbol"
```

依赖这一关已经过了（日志里会先打出 `依赖 com.apple.iokit.IO80211Family (1200.13.1)`
这样的行），被拒的是**二进制形态**：`_kmod_info` 是每个 kext 都必须导出的模块符号
（`kmod_info_t`：bundle id、模块版本、入口函数指针）。IOKit 驱动类是通过
`IOKitPersonalities` 匹配到设备的，不需要在 C++ 里写模块入口，所以源码里**很容易漏掉
它**；漏了同样能链接成功，只有真正加载时才暴露。

Xcode 的 kernel extension target 会自动生成这个文件。本项目由
`src/kext/kmod_info.c` 提供，其中 `KMOD_EXPLICIT_DECL(org.marvellw8897.MarvellAirPort, …)`
的版本串由 `scripts/build-kext.sh` 从 `Info.plist` 的 `CFBundleVersion` 读出来
（`-DMV_KEXT_VERSION`），两份不会漂移。与此配套，链接步骤也必须是完整的 kext 链接：

```sh
clang++ -arch x86_64 -mkernel -nostdlib -Xlinker -kext -Xlinker -export_dynamic \
    -o build/kext/MarvellAirPort.kext/Contents/MacOS/MarvellAirPort <objects> \
    -lkmodc++ -lkmod -lcc_kext
```

只用 `ld -r -kext` 重定位不够：它不做这次的收尾链接，`_kmod_info` 也不会凭空出现。

修法是在源码树里重新构建，再装新产物：

```sh
bash scripts/build-kext.sh --keep-going
bash scripts/check-kext.sh            # 现在会检查 _kmod_info 存在、版本与 plist 一致
bash scripts/一键安装.command          # 在源码目录里跑，用的是 build/kext/ 的产物
```

直接核对二进制：

```sh
nm build/kext/MarvellAirPort.kext/Contents/MacOS/MarvellAirPort | grep _kmod_info
```

安装包目录里那份 `MarvellAirPort.kext` 如果是旧构建产物，`一键安装.command` 现在
会在改系统之前停下来说明原因（`kext 二进制形态不合格` 加具体缺什么），而不是让
`kmutil` 再报一次 Code=31。

装上 `_kmod_info` 之后，日志里还留着 `kextlibs` 的
`621 symbols not found in any library kext`。**这一行本身不必当作判据**：现代 macOS 上
内核符号由启动内核集合提供，`kextlibs` 只查 kext 库，因而任何用内核 KPI 的 kext 都会
得到一大串“未找到”，真正决定成败的是 `kmutil load` 的报错。要确认某个具体符号（例如
`IO80211Controller` 的方法）在目标系统上是否存在：

```sh
sudo nm -gU /System/Library/Extensions/IO80211Family.kext/Contents/MacOS/IO80211Family \
    | grep <符号名>
```

本机那份 `IO80211Family` 里确有该符号，问题就在 kext 自己的链接/依赖；没有，则是
目标系统的 ABI 变了，属于另一类问题。

注意 15.x 上这个 kext 的二进制**可能不在** `/System/Library/Extensions/IO80211Family.kext/
Contents/MacOS/` 下（sealed volume 上有的系统 kext 只剩 Info.plist，代码在启动内核集合里）。
先确认路径本身存在：

```sh
ls -l /System/Library/Extensions/IO80211Family.kext/Contents/
ls -l /System/Library/Extensions/IO80211Family.kext/Contents/MacOS/ 2>/dev/null
```

真的只剩 plist 时，符号表只能从内核集合读：

```sh
kmutil inspect /System/Library/KernelCollections/BootKernelExtensions.kc 2>/dev/null | head
```

#### 7.5.3 `Has weak references but does not test for them`

完整报错：

```
Error Domain=KMErrorDomain Code=31 "... Could not use 'org.marvellw8897.MarvellAirPort'
because: Has weak references but does not test for them.  Test for weak references with
OSKextSymbolIsResolved()."
```

出现这条，说明 `_kmod_info` 那一关已经过了（二进制已经是正常 kext 形态），被拒的是
**弱引用**：内核集合在装载时要把未定义符号一次绑定完，一个符号要么必须存在，要么必须
由 kext 自己用 `OSKextSymbolIsResolved()` 探测之后再使用。只写
`__attribute__((weak_import))` 内核无法判断属于哪一种，于是整份拒绝——这跟用户态 dyld
对弱符号的宽容行为正好相反。

本项目踩的就是这个坑：固件数组原本声明成 `weak_import`，好让“没有 blob 也能链接”。
那样链出来的二进制永远装不上。现在的做法：

- `src/kext/MarvellAirPort.cpp` 里 `mv_fw_8897_bin` / `mv_fw_8897_bin_len` 是普通强引用；
- `scripts/build-kext.sh` 负责生成 `src/kext/mv_fw_blob.c`，缺固件镜像时直接报错
  （`--allow-fw-stub` 只给没有镜像的构建机用：数组长度为 0，能链接、装不上）；
- `scripts/check-kext.sh` 会检查二进制里没有未定义的弱符号。

自查（`-u` 只看未定义符号，`-m` 打印类型）：

```sh
nm -u -m build/kext/MarvellAirPort.kext/Contents/MacOS/MarvellAirPort | grep -i weak
```

有输出就是还带弱引用，装上去一定还是这条错误。

#### 7.5.4 `Cannot find symbol for metaclass … IO80211Interface10gMetaClassE`

完整报错（15.8.3 实测）：

```
Error Domain=KMErrorDomain Code=31 "... Could not use 'org.marvellw8897.MarvellAirPort'
because: Cannot find symbol for metaclass pointed to by
'__ZN23MarvellAirPortInterface10superClassE'.  Expected symbol
'__ZN16IO80211Interface10gMetaClassE' to be defined in another kext"
```

到这步说明**依赖已经全部解析通过**（kpi、IONetworkingFamily、IOPCIFamily、IO80211Family
的版本都对上了），`_kmod_info` 和弱引用两关也过了，拒绝发生在**符号绑定**这一步。

原因：早先的代码写了一个 `MarvellAirPortInterface : public IO80211Interface`，继承会在
二进制里留下一个指向父类元类的**数据符号**（`__ZN16IO80211Interface10gMetaClassE`），
而内核集合在装载时要把数据符号一次绑定完，找不到就整份拒绝。报错只点名
`IO80211Interface`、不点名 `IO80211Controller`——说明家族本体是在的（否则
`OSDefineMetaClassAndStructors(MarvellAirPort, IO80211Controller)` 那一半会先炸），
缺的只是“这个类名”。

现在的代码**不再继承** `IO80211Interface`：

- `MarvellAirPort::createInterface()` 直接调用 `IO80211Controller::createInterface()`，
  用家族自己创建的那个接口对象，只调它的公开方法（虚调用走对象自身的 vtable，不需要
  导入任何 `gMetaClass` 数据符号）；
- `src/kext/MarvellAirPortLink.{hpp,cpp}` 只持有这个接口的借用指针，镜像
  SSID/BSSID/channel/RSSI/rates，并负责 `injectRxPacket()` 与 `publishLink()`；
- 二进制里因此只剩 `IO80211Controller` 的符号（这个在所有 15.x 上都能解析）。

代价：接口对象的类由家族决定，我们不再能 override `inputPacket()` 之类的虚函数。
当前设计不需要 override——RX 是从 `fLink.injectRxPacket()` 调 `inputPacket()` 注入的。

安装脚本仍然会打印它找到的依赖提供者，那是用来确认“家族本体到底从哪个 bundle 来”：

```
本机的 IO80211 候选: com.apple.iokit.IO80211Family=... com.apple.iokit.IO80211FamilyLegacy=...
依赖 com.apple.iokit.IO80211FamilyLegacy (<版本>)
```

### 7.5.5 装载成功但 `createInterface()` 返回 NULL

`IO80211Controller::createInterface()` 是框架方法，理论上由家族实现；如果它返回
`NULL`，日志里会有 `if: IO80211Controller::createInterface() returned NULL`，此时 kext
能装载、但没有 Wi-Fi 接口。这说明该系统把接口创建的责任完全交给了驱动子类——那时才
需要改走 Skywalk 路线（`IO80211InfraProtocol`，itlwm 的 `AirportItlwmSkywalkInterface`
就是这么写的），而不是继承 `IO80211Interface`。

### 7.5.6 `Malformed vtable.  Super class '__ZTV17IO80211Controller' has N entries`

完整报错（15.8.3 实测）：

```
Error Domain=KMErrorDomain Code=31 "... Could not use 'org.marvellw8897.MarvellAirPort'
because: Malformed vtable.  Super class '__ZTV17IO80211Controller' has 463 entries vs
subclass '__ZTV14MarvellAirPort' with 457 entries"
```

出现这条，说明元类符号和依赖两关都过了，装载器进到了**vtables 校验**：它拿我们编出来的
`MarvellAirPort` 虚函数表和运行中 `IO80211Controller` 的比，要求子类的表**不短于**父类。

差 6 项的原因在头文件的写法上，不在我们的代码里：`include/Airport/IO80211Controller.h`
的虚函数列表最后是 16 个 `OSMetaClassDeclareReservedUnused(IO80211Controller, 0..15)`。
这个宏**什么都不声明**，所以它一个虚表项都不产生，它的作用只是替苹果自己预留“位置”。
于是用这份头文件编出来的子类，表的长度就等于“苹果到今天为止用掉了几个预留槽”，
15.8.3 用掉了 6 个，所以我们比它短 6 项。（不是头文件“少写了 6 个虚函数”，而是那 6 个
函数在头文件里根本不会出现在虚表里。）

做法（`src/kext/MarvellAirPort.hpp`、`MarvellAirPort.cpp`）：在 `MarvellAirPort` 类末尾补
6 个虚函数 `mvVtablePad0`…`mvVtablePad5`。预留槽位在父类里就是**最后**一批声明（在
`protected: uint8_t filler[0x500]` 之前），所以追加在自己末尾正好落在同样的下标上、顺序一致。
它们不产生任何新的未定义符号（这正是修元类符号时想避免的东西）。

**这 6 项不是不可达的死代码**：虚函数调用是按**下标**分派的，框架调它自己的第 N 个新方法时，
落到的就是我们第 N 个 pad。我们不知道那些方法的签名，所以每个 pad 都 `return 0`——
对 bool 是 false、对指针是 NULL、对整型是 0，比让返回寄存器留着上一次调用的垃圾值要安全。
这也是不把它们写成 `void` 空函数体的原因。

为什么不去改 Apple 的 reserved 槽位：改 `IO80211Controller.h` 意味着押注 15.8.3 的
虚函数顺序与我们手上这份头文件一致；补自己的槽位不需要知道 Apple 的顺序。

如果下次报的是“463 vs 465”这类新数字，把差值加进 `MarvellAirPort.hpp` 那段 padding
即可——装载器每次都会把两个数字打出来。补上这 6 个之后，15.8.3 上这条错误消失，装载器前进到
下一关（§7.5.7）。

### 7.5.7 `Failed to bind '__ZN15IO80211WorkLoop8workLoopEv' … as could not find a kext which exports this symbol`

完整报错（15.8.3 实测，vtable 那关过了之后）：

```
Error Domain=KMErrorDomain Code=31 "Error occurred while building a collection: 
    1: One or more binaries has an error which prevented linking.  See other errors.
    2: Could not use 'org.marvellw8897.MarvellAirPort' because: Failed to bind
       '__ZN15IO80211WorkLoop8workLoopEv' in 'org.marvellw8897.MarvellAirPort'
       (at offset 0xa857 in __TEXT, __text) as could not find a kext which exports
       this symbol"
```

这一条和依赖、plist、SIP 全都无关：依赖解析早就全过了（`com.apple.iokit.IO80211Family
1200.13.1` 已写进 OSBundleLibraries）。装载器在**绑定符号**这一步失败——我们的二进制引用了
`IO80211WorkLoop::workLoop()`，而 15.8.3 的 IO80211Family 并没有把这个符号导出给第三方 kext。

这类错误的判别方法很简单：报错里的符号能在 `nm -u` 的未定义符号表里用 `c++filt` 反解出
来，就是“我们引用了运行中系统不提供的 API”。已被验证**能**绑定的（15.8.3 实测通过）：
`IO80211Controller::init/free/start/stop/createInterface/configureInterface/attachInterface/
detachInterface/dataLinkLayerAttachComplete`。

修法（`src/kext/MarvellAirPort.cpp` 的 `createWorkLoop()`）：改用公开工厂
`IOWorkLoop::workLoop()`（属于 `com.apple.kpi.iokit`，任何系统都绑定得到）。家族只需要
“一个”工作循环，它会通过 `getWorkLoop()` 这个虚函数拿到我们的那一个，所以接口层不受影响。
同一处还去掉了 `IO80211Controller::getWorkLoop()` 这个回落调用——qualified 调用又是一根要
绑定的符号，而 `createWorkLoop()` 失败时 `start()` 早就返回了，没有回落的必要。

一般规律，以后写这块代码时按它判断：`include/Airport` 下 vendored 的私有接口，
**虚函数**（走 vtable）和“在家族自己创建的对象上调用方法”是安全的；**静态成员函数或
qualified 调用的非虚函数**需要在装载时绑定符号，15.x 上随时可能不导出。`scripts/check-kext.sh`
的 `private family symbols` 段就是给这类符号留的闸门——再遇到新的，把符号名加进那段即可。

### 7.5.8 `Code=27 not approved to load`（策略层，不是二进制层）

完整报错（15.8.3 实测）：

```
Error Domain=KMErrorDomain Code=27 "Extension with identifiers
org.marvellw8897.MarvellAirPort not approved to load. Please approve using
System Settings." UserInfo={NSLocalizedDescription=Extension with identifiers
org.marvellw8897.MarvellAirPort not approved to load. Please approve using
System Settings.}
```

这条和二进制无关：kext 还没进内核集合，系统在**批准**这一层就把请求退回来了。实测证据：
同一份 bundle 连跑三次，前两次都是 Code=27，第三次 `== 加载成功`；中间没有重新构建、没有改
plist，恢复的仍是同一份 `MarvellAirPort.kext`。

两种错误的区分方式（这一路踩坑最需要的一条）：

| 报错 | 层次 | 该看什么 |
| --- | --- | --- |
| `Code=27 … not approved to load` | 系统策略 | 系统设置 → 隐私与安全性 → 底部“允许”；或走 §5.2 的 OpenCore 注入 |
| `Code=31 … Failed to bind` / `Malformed vtable` / `_kmod_info` / `weak references` | 二进制 | 二进制本身的问题，见 §7.5.1–§7.5.7 |

结论：Code=31 系列才是我们代码要改；Code=27 出现时二进制哪怕完全正确也会被同样拒绝，
别去改 plist 或反复重签。

装载成功也不等于驱动起来了，三层要分开看：

1. **收进内核集合**：`kmutil load -p` 返回 0，`kmutil showloaded` 里出现 bundle id；
2. **personality 匹配**：IORegistry 里出现 `MarvellAirPort` 实例（PCI 11ab:2b38 被匹配上）；
3. **start() 成功**：BAR 映射、固件下载、工作循环都过了，才会创建接口。

第 1 层过了、第 2/3 层失败是常态，尤其链接了占位固件（`--allow-fw-stub`）的构建：
`start()` 里 `firmwareImage()` 会因为长度为 0 直接失败。`scripts/一键安装.command` 现在在
“加载成功”之后自动跑 `verify_started()`，一次打出 IORegistry 实例、最近 15 分钟的驱动日志和
当前网络接口列表，不用再手敲 `ioreg` / `log show`。注意这一层还受“内核里跑的是不是磁盘上
这份”影响，见 §7.6 第 1 步。

### 7.6 加载后没有 Wi-Fi 接口

按顺序查（第 0、1 步最容易漏，15.8.3 实测就卡在这里）：

0. **这台机器上到底有没有这块卡**：跑 `scripts/diagnose_macos.sh` 的检查 2，或手敲
   `ioreg -l -w0 -c IOPCIDevice | grep -E '"(vendor|device)-id"'`，看有没有**同一个**
   节点同时是 vendor `<ab110000>`、device `<382b0000>`。没有就到此为止——kext 能装载、
   能进内核集合，但永远匹配不上，`probe` 不会执行，驱动日志因此完全是空的。没有硬件
   时任何代码改动都不会有输出。（注意：装 OpenCore 的普通 PC 是目标环境；在真正的
   MacBook Pro 上这块 Marvell 卡不存在，表现为“装载成功但什么都不发生”。
   不要再只 grep `<ab110000>`：那是 Marvell 的厂商 id，任何一块 Marvell 设备——网卡、
   SATA 控制器——都会命中，这条假阳性曾把“没有卡”判成“有卡”。）
1. **磁盘上这份是不是内核里正在跑的那份**：`kmutil load -p` 对已经加载的 kext 是空操作，
   它只把新 bundle 收进内核集合，内核里跑的仍是开机时那份旧二进制。于是“装完、加载成功”
   之后日志全空，其实是旧代码的结果，`start()` 的报错发生在开机那一刻，
   `log show --last 3m` 里当然没有。两个判据：
   `kmutil showloaded -b org.marvellw8897.MarvellAirPort` 是否早就在列；
   `stat -f%m /Library/Extensions/MarvellAirPort.kext/Contents/MacOS/MarvellAirPort`
   是否大于 `sysctl -n kern.boottime` 里的 sec（大于就是开机后才装进来的）。
   `scripts/一键安装.command` 现在安装前先记下“是否已加载”，装完先
   `kmutil unload -b` 再加载；卸不掉会提示“本次二进制要重启后才生效”。
2. `kmutil showloaded | grep -i marvell` 是否真的加载；
3. `ioreg -r -n MarvellAirPort -l` 是否出现；没有实例时先抓**实时**日志（15.x 的
   `log show` 常把第三方 kext 的历史消息解成 `<compose failure [UUID]>`，那不代表
   驱动没说话，不要据此判“没有日志 = 没匹配上”）：
   `log stream --style compact --level debug --predicate 'senderImagePath CONTAINS "MarvellAirPort" OR eventMessage CONTAINS "MarvellAirPort:"'`
   另开一个窗口跑上面这条，然后 `sudo kmutil unload -b org.marvellw8897.MarvellAirPort && sudo kmutil load -p /Library/Extensions/MarvellAirPort.kext`。
   看实时流分三层：没有 `probe: offered` = personality 没匹配上；`probe: declined` =
   匹配上了但被拒；`probe: accepted` 之后没有 `start:` = `start()` 早期失败；
   `start: [N/7] ... failed` 直接指出失败阶段；
   如果 `log show` 已经只剩 compose failure，先试 `sudo dmesg | grep -i MarvellAirPort`
   ——`dmesg` 读内核环形缓冲区，通常还保留格式化后的正文；
4. 驱动日志是否报 BAR 映射失败、work loop 为空、固件缺失；
5. 如果日志说 `the linked firmware image is empty`，确认 `firmware/pcie8897_uapsta.bin`
   存在，重新跑一次 `scripts/build-kext.sh`（它会重新生成 blob），再装。

`scripts/一键安装.command` 在“加载成功”之后会自动跑 `verify_started()`，把上面的 PCI
判定、IORegistry 实例、最近 15 分钟的驱动日志和当前网络接口一次打出来，不需要手敲这些命令。
它现在会在装载前挂一个 `log stream`，装载后把实时驱动日志打出来——15.x 上 `log show`
解不出的 `<compose failure [UUID]>` 不会再把 `start()` 的阶段信息一起吞掉。
`probe()` 的日志是这一轮新加的：没有它，“没匹配上”和“匹配上了但 start 失败”只能靠猜。

### 7.7 加载时 panic

用备份的 OpenCore 配置启动，移除 kext 条目，然后收集 panic 日志：
`/Library/Logs/DiagnosticReports/` 或 `nvram` 里的 `panic` 输出。`start()` 中的
panic 常见于 BAR2 映射失败或 NULL work loop；驱动在日志里通常会先打印原因。

### 7.8 卸载后 `enN` 还在

不要因此认为驱动仍在工作。以 `kmutil showloaded` 和驱动日志为准；接口对象可能
比 kext 活得更久。

### 7.9 CI 里能验证到哪一步

GitHub 托管的 macOS runner 是虚拟机，SIP 开着、完整安全启动，关不掉（要进
recovery 改 boot 策略），也没有嵌套虚拟化，所以起不了自己的 OpenCore 虚拟机。
结论：**在托管 CI 上无法真正 `kmutil load` 这个 kext，也就没有“安装测试”**。
（runner 上没有 88W8897 只是“跑不了网”的原因，不是不能装载的原因。）

能做的、而且正好是这几轮踩坑的那一层：用 `kmutil create` 建一个一次性的内核集合。
元类符号（`Cannot find symbol ... gMetaClassE`）和 vtable 长度（`Malformed vtable.
Super class ... 463 entries vs subclass ... 457 entries`）都是内核集合**链接器**报的，
不是编译器、也不是 `kextlibs` 报的，`kmutil create` 跑的就是这个链接器。

CI 里的 `link-check` 作业（`macos-15-intel`，与 x86_64 产物同架构）解析
`scripts/ci-link-check.sh` 并跑它：宿主建不了集合时脚本打印 skipped 并 `exit 0`；
只有 kmutil 真的拒绝这个 bundle（上面那几类错误）时作业才红。换了 runner 标签不可用的
仓库，删掉这个作业即可，其余作业不受影响。

真正的安装测试只能在这台 MacBook 上做：给它装一个 self-hosted runner（SIP 已经关了），
在 workflow 里 `workflow_dispatch` 手动触发，跑 `scripts/一键安装.command --force`、
`kmutil load -p`，再用 `ioreg` 断言 kext 已加载。本仓库没有这一步，因为托管 runner
做不到，而不是因为忘了写。

---

## 8. 最短命令清单

Windows（核心测试）：

```powershell
cmake -S . -B build -G "MinGW Makefiles"
cmake --build build
.\build\mv_tests.exe
python scripts/check-surface.py --self-test
python scripts/check-surface.py
```

macOS（kext）：

```sh
# 1. 放好 firmware/pcie8897_uapsta.bin
# 2. 生成 src/kext/mv_fw_blob.c（见 4.1）
bash scripts/build-kext.sh --keep-going
bash scripts/check-kext.sh
codesign --force --deep --sign - build/kext/MarvellAirPort.kext
```

Surface Pro 6（加载与检查）：

```sh
sudo kmutil load -p build/kext/MarvellAirPort.kext
kmutil showloaded | grep -i marvell
ioreg -r -n MarvellAirPort -l
log show --last 5m --predicate 'process == "kernel"' | grep -iE 'marvell|airport'
sudo kmutil unload -b org.marvellw8897.MarvellAirPort
```

---

## 9. 接下来读什么

| 文档 | 用途 |
|---|---|
| `README.md` | 项目范围、限制、模块地图 |
| `docs/ARCHITECTURE.md` | 分层、bring-up 顺序、私有 API 策略 |
| `docs/HARDWARE-SETUP.md` | 上机 runbook 与取证顺序 |
| `docs/ACCEPTANCE.md` | 8 条验收标准与“看似成功”的陷阱 |
| `docs/PHASE-02-PCIE-FIRMWARE.md` | PCIe 与固件下载 |
| `docs/PHASE-04-SCAN.md` | 扫描结果解析 |
| `docs/PHASE-05-ASSOCIATION.md` / `PHASE-05-STATION.md` | 关联与 WPA2 状态机 |
| `docs/PHASE-07-IO80211.md` | IO80211 私有接口风险 |
| `src/kext/README.md` | kext 层结构、编译参数、固件嵌入 |
