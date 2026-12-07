简体中文 | [English](README.en.md)

# UniXNU-piano

**在小米平板 8 Pro（骁龙 8 至尊版，SM8750）上原生运行 macOS 27.3。** XNU 直接以 EL1 运行在平板上（Gunyah 仍在 EL2），驱动专为这台
硬件编写：不是虚拟机，也不是模拟。仓库：https://github.com/lenzhang/UniXNU-xiaomipad8pro （本地检出名 UniXNU-piano），
[UniXNU](https://github.com/UniXNU/UniXNU) 设备仓库。

> [!WARNING]
> **v0.2.0-dp2 开发者预览版（只发布源码）。** 实验性质，不适合日常使用，也不面向非开发者。安装需要解锁 Bootloader（会清空
> 平板），写盘可能导致数据丢失；开发者两台参考设备以外的设备**暂不支持写盘安装**。请先读[安装说明](docs/INSTALL.md)与本页末尾的
> 免责声明。

<p align="center">
  <img src="docs/media/r5u6-02-about.jpg" width="49%" alt="关于本机">
  <img src="docs/media/r5u6-07-stk-race.jpg" width="49%" alt="SuperTuxKart 比赛">
</p>
<p align="center"><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></p>

## 亮点

- **原生 macOS 27.3（26C5035r）从平板自己的存储启动**，识别为 Mac17,11；启动选择器与 Android 并存，不接键盘保护套也能开机。
- **桌面 120/60 Hz 动态刷新**：重启后实测 101.5 Hz、帧时间中位数 8.3 ms（设备一，2026-12-06，帧时间采样工具）。
- **Adreno 830 GPU 加速**：经 Vulkan（Turnip）实现的 Metal 驱动；Chrome 与 Safari 的 GPU 加速、WebGPU 可用。
- **4K60 AVC 与 HEVC Main10 硬件解码**：59.99 fps、0 迟到帧（设备二，2026-12-05，解码基准测试）。
- **触摸、键盘保护套与触控板、Wi-Fi、扬声器、内置麦克风、摄像头、USB-PD 充电**均有驱动（各项状态见下表）。

## 截图 / Screenshots

设备二、`w49-r5u6`、2026-12-06 截取（另注明的除外）。动图采集帧率约 10-12 fps，比屏幕实际刷新慢。来源与隐私处理见 [docs/media/SOURCES.md](docs/media/SOURCES.md)。

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-01-desktop.jpg" alt="桌面"><br>桌面、程序坞与小组件</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-03-vscode.jpg" alt="VS Code"><br>VS Code（Electron，GPU 进程开启）</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-04-ghostty.jpg" alt="Ghostty"><br>Ghostty 终端</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-05-chrome-webgl.jpg" alt="Chrome WebGL2"><br>Chrome WebGL2 测试页，约 60 fps</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-06-safari.jpg" alt="Safari"><br>Safari 浏览维基百科</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-08-video-4k.jpg" alt="4K 视频"><br>QuickTime 硬件解码 4K60 视频<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-09a-osk-lockscreen.jpg" alt="锁屏软键盘"><br>不接键盘时锁屏上的软键盘（设备一）</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-09b-osk-textedit.jpg" alt="文本编辑软键盘"><br>文本编辑中的软键盘（设备一）</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-10-settings.jpg" alt="系统设置"><br>系统设置 › 通用</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-t1-testufo-chrome.jpg" alt="TestUFO"><br>Chrome 中 TestUFO：120 fps、120 Hz（Safari 默认限制 60 fps）</td>
  </tr>
</table>

**动图 / GIFs**

<table>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g2-mission-control.gif" alt="调度中心"><br>调度中心</td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g3-safari-scroll.gif" alt="Safari 滚动"><br>Safari 滚动</td>
  </tr>
  <tr>
    <td align="center" width="50%"><img src="docs/media/r5u6-g4-stk-race.gif" alt="SuperTuxKart"><br>SuperTuxKart 比赛<br><sub>SuperTuxKart (GPL-3.0, supertuxkart.net)</sub></td>
    <td align="center" width="50%"><img src="docs/media/r5u6-g5-video-4k.gif" alt="4K 视频"><br>4K60 视频播放<br><sub>Big Buck Bunny © 2008 Blender Foundation, CC BY 3.0, blender.org</sub></td>
  </tr>
</table>

## 支持状态

只有在平板上实测通过的才标 ✅（说明中注明设备与构建）；部分可用标 🟡；未通过或从未在平板上运行标 ❌。参考构建
`w49-r5u9d`（两台设备都已安装）。逐项结果与日期见 [docs/STATUS.zh-CN.md](docs/STATUS.zh-CN.md)（记到 `w49-r5u6`），之后的变化见
[发布说明](docs/release-notes/v0.2.0-dp2.md)。

| 状态 | 功能 | 说明 |
|---|---|---|
| ✅ | 从磁盘启动 | 发布内核集合在两台设备上 7 次启动中 5 次干净（2026-12-06）；偶尔开机早期会卡住并自动回到 fastboot，在 fastboot 里重启或长按电源键即可（12-06 全天约 50 次启动中 3 次） |
| ✅ | 启动选择器 / 无保护套开机 | `boot_a` 上的选择器开机选系统，不接保护套可开机（2026-12-01） |
| ✅ | 显示与刷新率 | 120/60 Hz 动态刷新，重启后 101.5 Hz、p50 8.3 ms（设备一，12-06）；Chrome 中 TestUFO 120 fps（12-06）；长时间运行后 GPU 曾锁在 160 MHz，修复已在本版，长稳待验证 |
| ✅ | 亮度（手动） | 设置值与面板读数一致（设备一，12-06） |
| ❌ | 自动亮度 | 没有环境光读数（设备一，12-06）；无高亮度模式 |
| ✅ | 触摸屏 | 修复了触摸失灵（驱动在控制器还在扫描时降速读取）：设备一机主连续点按 19 次全部响应（12-06）；手势本版未复测 |
| ✅ | 键盘保护套与触控板 | 打字与亮度键可用（设备一，12-06）；触控板在 2026-11-26 验证 |
| ✅ | 屏幕软键盘 | 不接键盘时自动出现、可最小化、无键盘时关不掉（1 秒内重新出现）；蓝牙键盘连上 0.44 秒后隐藏、断开 0.36 秒后重现（设备一，12-06）；开机后的登录窗口也有软键盘（设备一，两次冷启动，12-06）；小圆点 64 pt、在可见区域内不压程序坞、可拖动（设备二，12-06） |
| ✅ | Wi-Fi | 关/开后 11.5 秒重连（设备一）、唤醒后正常（设备二，12-06）；每台设备独立 MAC；VHT 路由器下限 20 MHz，省电模式关闭，WPA3 未开启 |
| ✅ | 蓝牙 | SSP 配对，蓝牙键盘与鼠标可用（两台设备，12-06）；蓝牙耳机本版未复测；睡眠后配对**新**设备可能失败，先重启 |
| ✅ | 扬声器与音量键 | 测试音余量约 50 dB；音量键改变响度（两台设备，麦克风实测，12-06）；设备二的扬声器保护已启用（12-06） |
| ✅ | 内置麦克风 | 两个测试音比静音录音高 21.6 / 15.4 dB（设备二）、26.2 / 12.4 dB（设备一）（12-06） |
| 🟡 | 摄像头 | Photo Booth 可用，硬件像素管线 1080p30（已安装系统，11-29；本版未复测）；FaceTime、后摄日光对焦未验证 |
| ✅ | 硬件视频解码 | 4K60 AVC/HEVC Main10 59.99 fps（设备二，12-05）；AVC 硬解 0 错误、VTDecoder CPU 0 %（设备一，12-06）；部分 4K60 AVC 电影片源仍退回软解；Chrome 的 4K VP9/AV1 为软解 |
| ✅ | Metal（Adreno 830） | 已安装系统上验证；重度 3D 偏慢 |
| ✅ | Chrome / Safari GPU 加速 | Chrome 用系统驱动恢复 GPU 加速（设备二，12-05）；Safari WebGPU 37-48 fps（Round 2） |
| ✅ | Electron 应用 GPU 加速 | VS Code、Chrome、Edge、Discord、Kimi Code、Antigravity：12 次启动中 11 次 GPU 进程正常、0 崩溃（设备二，12-06）；部分应用第二次启动仍重编译着色器 |
| ✅ | Vulkan 游戏 | SuperTuxKart 比赛完整 3D（设备二，12-06） |
| ❌ | Firefox | 窗口一直空白，不崩溃（设备二，12-06）；请用 Safari 或 Chrome |
| ❌ | 窗口化 OpenGL 老应用 | 首次交换缓冲时崩溃（设备二，12-06） |
| 🟡 | OpenCL | 简单内核正确；使用非常量内建立即数的内核编译失败（设备二，12-06） |
| ✅ | 充电（5 V）与电量显示 | 已安装系统上验证；充满为止，不再限制 80 % |
| 🟡 | 快充（USB-PD 9 V） | 直连 PD 充电头协商到 9 V（设备二，Apple 140 W，12-06）；重新协商后停在约 0.2 A 的问题已修复（主机回放，平板复测待验证）；电荷泵快充默认不启用；电脑 USB 口供电时功率有限 |
| ❌ | 睡眠 / 唤醒 | `pmset sleepnow` 约 2 秒后自行唤醒（设备二，12-06）；合盖与电源键睡眠未实测 |
| ✅ | 自动旋转 | 已安装系统上由机主手测（2026-11-30） |
| ❌ | 红外遥控发射 | 安全拒发（设备二，12-06）；接收未确认 |
| ❌ | USB 主机 / OTG | 平板能对外供电，但 USB 键盘、鼠标、Hub 枚举失败（设备一，12-06）；正在修，之后作为补丁发布 |
| ❌ | 外接显示器、手写笔、指纹、NPU | 本版不支持 |

## 安装

**[docs/INSTALL.md](docs/INSTALL.md)**（[English](docs/INSTALL.en.md)）：准备（平板、电脑与输入、会写入与绝不写入的分区）、安装
（先做只读的 RAM 启动预览）、升级、恢复（回到 Android）。简要：

1. 先装配套的 Ubuntu 移植项目（[xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline)）：解锁、备份、分区并
   提取本机数据。
2. 在 Apple 芯片 Mac（macOS 27.2 + Xcode 27.2）上构建：`bash tooling/repro/check-host.sh`，再 `bash tooling/repro/fetch-and-build.sh --dry-run`。
3. `fastboot boot` 做 RAM 启动（不写磁盘）。
4. 写盘安装：本版仅限参考设备。

**目前做不到的：** 完整构建还需要四项尚未公开的输入；非参考设备不能写盘；不能在 Linux 上构建。详见 INSTALL.md「尚不具备」。
本仓库及其发布中没有任何苹果文件或厂商固件：macOS 的根镜像与内核集合在你自己的 Mac 上用你从苹果下载的 IPSW 构建。
发布里附带哪些二进制、从源码能重建什么：见下文[「构建」](#构建)。

## 构建

**可以下载什么。** 发布里不附带任何用于安装的二进制，以后也不会：镜像包含苹果软件（macOS、内核集合、信任缓存）、微软启动文件、
厂商固件和单机校准数据，这些都不能再分发，所以每位用户都在自己的 Mac 上用自己下载的 IPSW、从自己的平板提取数据来构建。
`v0.2.0-dp2` 附带的二进制只有三个 GPU 驱动包文件：`NativeAdrenoMetal`、`nam-gl-compiler`、`libvulkan_freedreno.dylib`，连同
`SHA256SUMS`。信任缓存按 CDHash 识别驱动，因此参考构建的驱动身份应当可以核对；`tooling/metal/fetch-dp2-gpu-assets.sh`
下载它们，并逐项与 `tooling/w49-ultimate-r5u9d/release.py` 中的记录核对。

从源码能重建什么，分三档：

| 档 | 内容 | 需要 | 做法 |
|---|---|---|---|
| T1 | 全部用户态工具与应用；Turnip（Vulkan）驱动；Metal 驱动（`NativeAdrenoMetal`）及其 GL 编译器 | 标签本身，加上脚本自行获取的公开源码 | `tooling/userland/stage.py` 配合 `configs/userland.toml`；`tooling/metal/build-turnip-a830.sh`（Mesa `cecc0e96`、Droid-VM/UniXNU `527b8b7a`、macOS-DroidVM 补丁与 0001–0023，`MESA_PIN 72651a5e`）；[tooling/metal/nam-ssbo-range/README.md](tooling/metal/nam-ssbo-range/README.md) |
| T2 | 内核集合 | T1，再加上你自己准备的苹果文件：KDK、`ld-classic`、kext 头文件集、IPSW 里的基础内核集合 | [docs/building.md](docs/building.md) |
| T3 | 可启动的镜像 | 尚不能：KDK 头文件与 `ld-classic`、基础信任包、干净的 Data 种子尚未公开（第四项 GPU 驱动输入已由 T1 补齐） | [docs/INSTALL.md](docs/INSTALL.md#尚不具备对新用户) |

参考构建的 Metal 驱动此前并不公开；它的完整源码（含 116 个按字节固定的补丁的桥接清单、适配器与前端代码树、插件与前端补丁系列、
链接脚本和 GL 编译器）现在位于 `tooling/metal/nam-ssbo-range/`。参考构建的内核集合链接自开发者的私有代码树，而不是本标签（见下方第二条更正）。

**构建身份。** 代码树的说明、记录以及 v0.2.0-dp2 的提交说明里引用的提交哈希属于开发者的私有谱系，在 GitHub 上解析不到；
同样的改动在 `main` 上对应下列公开提交。标为*私有构建记录*的行，表示该二进制的源码不在公开代码树中。

| 引用的（私有）哈希 | 是什么 | 在 GitHub 上 |
|---|---|---|
| `e95034ab` | PianoTouch 忙时节奏（触摸修复） | `291e4a530` |
| `cb4bd433c` | PianoPower 9 V 充电电流（充电修复） | 已在标签中（`ChargePolicy.c`） |
| `8675d22a` | 分区 tsens（内核链接所用 A830 源码） | `3a6cdb6d3` |
| `67fd68dc`（`e95034ab` + `cb4bd433c`） | 参考内核集合自己的源码树 | 私有构建记录：标签不是这棵树 |
| `f6ee055f9`、`3a622114e`、`c8ff2993b` | 屏幕软键盘监视器这一线 | `1777a5ac6` |
| `35df14c0`、`dcce8fda` | Piano Monitor 的带符号功率读数 | `84cf488df` |
| `18dd3c375` | 安装器的面板预检 | `81cefb3af` |
| `145a45bf0`、`3015ccd2` | 静态壁纸、用户态清单条目 | 内容已在标签中 |
| `bffac679` | Turnip 的空 `cs` 指针保护 | `tooling/metal/turnip-a830/mesa/0023-turnip-darwin-null-cs-device.patch` |
| `d8c33782`、`f94fec00`、`293b05c2` | Metal 驱动这一线（头提交与两个基点） | 私有构建记录；源码在 `tooling/metal/nam-ssbo-range/` |
| `624bab39` | metal2vulkan 转换层基线 | 公开：steelbrain/metal2vulkan |

对早先文字的两处更正：

- 标签**不是**参考内核的源码树。`w49-r5u9d` 的内核集合链接自一棵私有代码树（`67fd68dc`），它与标签有 427 个已编译源文件不同；
  标签携带的是 `main` 上较新的内容，其中包含同样的三处修复。
- 维护镜像固定在配套 Ubuntu 移植项目的 v1.1.0，而该项目现在提供的是 v1.6.4 到 v1.6.7。参考构建中
  `EFI/UniXNU/Payloads/maint/` 下的副本哈希为 `7051dc04`（`Image`）、`67a8e4d5`（`initrd.gz`）、`50636eff`（`piano.dtb`）；
  没有试过该项目的更新的发布。

## 常见问题

| 设备 | 版本 | 固件 | 状态 |
|---|---|---|---|
| 小米平板 8 Pro（`piano`），25091RP04C | 16 GB / 512 GB | HyperOS OS3.0.303.0，国行，A 槽 | 参考设备（设备一） |
| 小米平板 8 Pro（`piano`） | 24 GB / 1 TB | HyperOS OS3.0.303.0，A 槽 | 参考设备（设备二） |
| 小米平板 8 Pro | 256 GB、其他地区或固件 | | 不支持（分区布局与固件锁定） |
| 小米平板 8 Pro SM8950 版本 | | | 不支持（SoC 不同） |

- **为什么没有可下载的镜像？** 苹果软件不能再分发；镜像中还有单机校准数据。每个人都从苹果下载 IPSW，在自己的 Mac 上构建。
- **能用 iCloud、App Store、系统更新吗？** 本项目固定 macOS 27.3（26C5035r），不支持系统更新；苹果账号服务的情况见 [docs/FAQ.md](docs/FAQ.md)。
- **会损坏平板吗？能回到 Android 吗？** 本项目从不写固件、校准分区和任何 `_b` 分区；任何时候都可以用你自己的 Android 启动组回到
  Android（INSTALL.md「恢复」）。
- 更多：[docs/FAQ.md](docs/FAQ.md)、[docs/known-issues.md](docs/known-issues.md)、[发布说明](docs/release-notes/v0.2.0-dp2.md)。

## 工作原理

ABL → BootShim → UEFI 固件（Mu-Silicium / piano-uefi 的 `pianoPkg` 加本仓库的增量）→ UniXNU 载荷与菜单 → DarwinBoot → XNU 27.3
（k27 源码树 + `patches/k27`、`patches/k273`）+ 本仓库的原生 kext。内核集合只链接本仓库的 kext（`configs/k27-native-kexts.txt`，
由 `tooling/k27/check-native-kexts.py` 在链接前后检查）。UniXNU、Mu-Silicium、piano-uefi、DarwinBoot 与 SoC 模块是固定版本的依赖
（`unixnu.lock`、`feeds.toml`），不是分叉。架构：[docs/architecture.md](docs/architecture.md)；启动链与无屏调试：
[docs/bringup-debugging.md](docs/bringup-debugging.md)；仓库地图：[docs/PROJECT-MAP.md](docs/PROJECT-MAP.md)；驱动：
[docs/drivers/README.md](docs/drivers/README.md)；构建：[docs/building.md](docs/building.md)；CI 与发布：[docs/ci.md](docs/ci.md)。

| 路径 | 内容 |
|---|---|
| `package/` | 原生 kext（无对应启动参数时不生效） |
| `patches/`、`firmware/` | k27/k273 内核补丁系列；UEFI、Mu-Silicium、UniXNU 的增量 |
| `configs/`、`dts/` | kext 列表、ADT 身份与显示节点、内核配置；ADT 用的硬件描述 |
| `tooling/` | 构建、RAM 镜像、安装（`persist/`）、测试循环（`native/`）、复现工具（`repro/`）、实验性 Linux 构建（`linux-build/`） |
| `skills/install-piano-macos/` | 面向编码助手的逐命令安装指南 |
| `private/`、`out/` | git 忽略：密钥、单机数据；构建产物 |

RAM 启动镜像最大 250,000,000 字节（ABL 把整个镜像载入 256 MiB 区域；`tooling/bootimg/build-ram-images.py` 的 `IMAGE_MAX_BYTES`）。

## 参与与反馈

见 [CONTRIBUTING.md](CONTRIBUTING.md)；安全问题见 [SECURITY.md](SECURITY.md)。提 issue 请使用表单，并在发帖前删除序列号、MAC
地址、校准文件、密钥与 Wi-Fi 网络名。变更记录：[CHANGELOG.md](CHANGELOG.md)。

## 致谢

UniXNU、Mu-Silicium 与 piano-uefi、DarwinBoot、macOS-DroidVM、Mesa/Turnip、metal2vulkan 与 AdrenoMetal、配套的 Ubuntu 移植项目，
以及 [NOTICE.md](NOTICE.md) 中按许可证列出的所有项目。`scripts/fetch-pins.py` 最初由 SorasakiHinaHusband 编写（PR #2）。

## 许可与免责声明

除文件 SPDX 头、包内 `LICENSE` 或 `UPSTREAM` 文件另有说明外，均为 GPL-2.0-or-later，Copyright (c) 2026 Leo Zhang；为 BSD 许可的
UniXNU/EDK2 代码树编写的补丁系列保持 BSD-2-Clause-Patent，所有例外见 [NOTICE.md](NOTICE.md)。厂商固件、苹果软件、分区镜像、
密钥、单机校准、本地网络与存储信息从不放入本仓库；你用苹果文件构建出的产物仅供你自己的设备使用，不得再分发。

本项目与 Apple、Qualcomm、小米均无关联，也未获其认可或赞助。macOS 与 Mac 是 Apple Inc. 的商标；Snapdragon（骁龙）是 Qualcomm 的
商标；小米是小米公司的商标。使用风险自负，不提供任何担保。使用 macOS 须遵守 Apple 的软件许可协议。

## 关注与支持 / Follow & Support

欢迎在小红书关注作者：**爸爸的魔法工坊**（小红书号：947800577），分享项目进展和折腾日常。

Follow the author on Xiaohongshu (RED): 爸爸的魔法工坊 (ID 947800577) for project updates.

如果这个项目对你有帮助，欢迎扫码请作者喝杯咖啡，完全自愿，感谢支持！

If this project helps you, you can support the author with a small tip via WeChat Pay or Alipay. Entirely optional — thank you!

<table align="center">
  <tr>
    <td align="center"><img src="docs/media/follow-xiaohongshu.png" width="200" alt="Xiaohongshu"><br>小红书 Xiaohongshu</td>
    <td align="center"><img src="docs/media/support-wechat.png" width="200" alt="WeChat Pay"><br>微信支付 WeChat Pay</td>
    <td align="center"><img src="docs/media/support-alipay.png" width="200" alt="Alipay"><br>支付宝 Alipay</td>
  </tr>
</table>

感谢赞助：Accelerator、内陆卡卡

Thanks to our sponsors: Accelerator, 内陆卡卡
