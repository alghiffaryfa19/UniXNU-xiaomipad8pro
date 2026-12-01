[English](STATUS.md) | 简体中文

# 支持状态（功能行截至 2026-12-01；参考构建 `w49-r5u6`，2026-12-06）

每项功能一行。所有状态都来自平板上的实际运行；主机测试、分析以及“已构建但未运行”的工作都不算。

- **可用（已安装）**：在安装到平板磁盘、从磁盘启动的系统上验证过。
- **仅 RAM**：在 `fastboot boot` 的 RAM 镜像上验证过，尚未在已安装系统上验证。
- **部分可用**：可用，但有备注中列出的缺口。
- **尚未支持**：不能用，或从未在平板上运行过。
- **已构建，平板验证待做**：已合并并通过主机测试，从未在平板上运行。

## v0.2.0-dp2 的参考构建：`w49-r5u6`（2026-12-06）

两台参考设备（设备一：16 GB/512 GB；设备二：24 GB/1 TB）运行 `w49-r5u6`，用的是同一份源码。它是 Round-5 内核集合加上 GPU
温感容错修复、麦克风启动参数和新的用户态（Metal 驱动 NAM `bac0381f`、带空设备保护的 Turnip、屏幕软键盘守护及其设置修复、恢复为
普通 LaunchAgents 的 9 项用户代理）——见[发布说明](release-notes/v0.2.0-dp2.md)。**下方各功能行是在更早的构建上验证的（每行注明
构建与日期），并未全部在 `w49-r5u6` 上重跑。** 若下表 2026-12-06 的检查与某行不一致，以 2026-12-06 的结果为准。`r5u3`/`r5u5`
与 `w49-r5u6` 使用同一内核集合。

| 2026-12-06 检查项 | 结果 | 设备与构建 |
| --- | --- | --- |
| 用发布内核集合有序重启后干净启动 | ✅ 通过（设备二 6 次干净的二次启动，设备一 2 次） | 设备二 `r5u3`-`r5u6`；设备一 `r5u6` |
| 没有键盘时的屏幕软键盘 | ✅ 通过：自动出现、可最小化、关不掉（1 秒内重新出现）；蓝牙键盘连上 0.44 秒后隐藏、断开 0.36 秒后重现。小问题：我们自己的悬浮小圆点不显示，长按关闭够不着 | 设备一，`r5u6` |
| 内置麦克风录音（`piano-audio-mic-quad=0` 之后） | ✅ 通过（两个测试音：设备二 +21.6 / +15.4 dB，设备一 +26.2 / +12.4 dB） | 两台设备，`r5u6` |
| 扬声器测试音；音量键改变响度 | ✅ 通过（早先的音量失败为测试环境造成） | 两台设备，麦克风实测 |
| 蓝牙配对（SSP）、蓝牙键盘与鼠标 | ✅ 通过（早先的配对失败为测试对端的设置造成） | 设备二，`r5u5` |
| 睡眠后配对新的蓝牙设备 | 🟡 可能退回旧式 PIN 配对而失败；先重启 | 设备二，`r5u5` |
| 唤醒后 Wi-Fi；Wi-Fi 关/开后重连 | ✅ 通过 | 设备二 `r5u3`；设备一 Round 5（11.5 秒重连） |
| Electron/Chromium 应用（VS Code、Chrome、Edge、Discord、Kimi Code、Antigravity），各启动两次 | ✅ 12 次中 11 次 GPU 进程正常，0 崩溃；VS Code 与 Chrome 第二次启动 0 次重编译 | 设备二，`r5u5` |
| SuperTuxKart 比赛 | ✅ 完整 3D | 设备二，`r5u5` |
| Chrome WebGL2 / WebGPU；Safari WebGPU | ✅ 47-49 fps / 约 79 fps；约 37 fps；GPU 崩溃 0 | 设备二，`r5u5` |
| 15 分钟日常使用观察 | ✅ 无闪烁、无花屏，GPU 恢复 0 次 | 设备二，`r5u5` |
| Firefox 161 | ❌ 失败（窗口空白，不崩溃） | 设备二，`r5u5` |
| 窗口化 OpenGL 应用 | ❌ 失败（已安装路径下首次交换缓冲时 `SIGBUS`） | 设备二，`r5u5` |
| OpenCL | 🟡 简单内核通过；非常量内建立即数失败（CL -48） | 设备二，`r5u5` |
| `pmset sleepnow` 保持睡眠 | ❌ 失败（约 2 秒后醒来） | 设备二，`r5u3` |
| 红外发射 | ❌ 失败（安全拒发） | 设备二，`r5u3` |
| 自动亮度 | ❌ 失败（无环境光读数；手动亮度正常） | 设备一，Round 5 |
| `w49-r5u6` 数小时长稳；蓝牙耳机（A2DP） | ⏳ 待平板验证（测试对端不能充当音频接收端） | — |

<img src="media/r5u6-09a-osk-lockscreen.jpg" width="480" alt="设备一不接保护套时锁屏上的屏幕软键盘">

此前状态（2026-12-01）：当时已安装的日常版本是 **c17.2 线（pass-7）**，于 2026-12-01 写入磁盘，并通过真实磁盘启动验证（机主 Data 正常恢复）：
`boot_a` 携带静默启动选择器固件（无保护套可开机）、c17.2 ESP 与内核集合、**120 Hz** 日常刷新率（144 Hz 手动启用）、
夜览、DPU M2 清理跳过、磁盘 M5 写回加 M4 Data 并发模式、USB 调试发送流控，以及电池驱动的充满策略（80/75 % 上限已退役）。
**c17.3 候选版本**已构建并通过模拟平板演练；2026-12-01 晚间已装到参考机，但装后校验尚未达标（6 通过 / 2 失败 / 1 跳过——达标线为 8 通过 / 0 失败）；
其新增内容（macOS 内系统切换、启动磁盘、Windows 选择器、红外发送保护——发送本身仍未修复、事件驱动充电、启动参数治理）均为**已构建，平板验证待做**。原生面板休眠和动态刷新率切换保持关闭。
“验证”一栏列出取得该结果时所用的版本和日期。
每日结果见 [results-2026-12-01.md](results-2026-12-01.md)、[results-2026-11-30.md](results-2026-11-30.md) 及更早的 `results-*.md` 页面（英文）。
未决问题的用户视角清单（各附最新证据日期）见 [known-issues.md](known-issues.md)（英文）。

历史记录：11 月 27 日，BH-2 电池健康与无发射 SE15 红外经仅写 ESP 的日常安装升至当时的磁盘日常版 `v13.1y12v`
（77 项通过 / 0 项失败，44 秒冷重启存活；M5 面板休眠维持 **KEEP HOLD**）；槽位 A 切换器（`OWNER-1038`）验证了直接从磁盘
冷启动进入已安装系统；B7 Phase-U Arm 1 闭环（127/0）、B3 自动旋转 RAM 验收（104/0）、RAM16G GPU 分层 mode 1/2 通过。
详见 [results-2026-11-27.md](results-2026-11-27.md)（英文）。当前安装线自 2026-12-01 起为 c17.2（pass-7），见上文。

✅ 完整支持 · 🟡 部分支持 / 进行中 · ❌ 尚不支持

| 功能 | 状态 | 验证（版本，日期） | 说明 |
| --- | --- | --- | --- |
| 从磁盘启动、持久安装 | ✅ 可用（已安装） | v13.1y12v，2026-11-27 | 已安装 **v13.1y12v**（`inst-v131y12v-20261127-132723`，77 项通过 / 0 项失败，`OWNER-1225` 第 1 批）仅写入 2 文件 19 MiB ESP 增量（`kernel.macho` + `kernel.macho.adt`），双路径整分区回读校验通过（`32e3f763…`），保持 `v13.1y12q` 用户态层不变，并顺利通过 44 秒磁盘冷重启（`DAILY_GATE PASS`，机主 Data 恢复挂载，保留 `v13.1y12u` 回滚）。此前 `v13.1y12q` 磁盘启动已确认 +32 秒登录及 `cs-native4k-skip=1`（跳过 896 个文件共 7496 MiB）。[已安装 v13.1y12v](results-2026-11-27.md#installed-v131y12v-esp-only-update-post-install-webgpu-and-cold-reboot-check-owner-1225-round-1) |
| 显示 | ✅ 可用（已安装），120 Hz | 已安装 v13.1y12u，2026-11-27；RAM v131y12u-daily1 与 m5ab1，2026-11-27 | 日常 **v13.1y12u** 运行固定 **120 Hz** 双链路扫描（`120.016 Hz`）、**DPU M2** WC 清理跳过（`piano-dpu-clean-skip=1`，6,177 次翻页仅 3 次初始化清理、0 欠载、最大锁存 `8.375 ms`）、**夜览** DSPP0/1 PCC 路由开启（`native-gop-display-night-shift=1`）及原生截图。合并 RAM `v131y12u-daily1` 在 120 Hz 下同时验证了屏幕解锁夜览 `off→warm→off`（0 失败、关闭恢复 `1.000/0.999/0.999`）与 100% M2 跳过（C920 光学检查 `transient_frames=0`）。原生面板休眠保持关闭（`piano-dpu-panel=0`，`v131y12u-m5ab1` 消除 `CMD_MODE_EN` 争用后唤醒光学仍黑屏 `YAVG 21.5`，M5 维持 **KEEP HOLD**）。[已安装 v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [合并 RAM 资格测试](results-2026-11-27.md#v131y12u-daily1-2026-11-27) · [M5 唤醒结果](results-2026-11-27.md#v131y12u-m5ab1-2026-11-27) |
| 120 Hz / 144 Hz | 🟡 可用（已安装）120 Hz；144 Hz 手动启用 | 已安装 v13.1y12u，2026-11-27；RAM m120c-144，2026-11-26 | **120 Hz** 已成为已安装 **v13.1y12u** 的日常默认刷新率（`piano-dpu-modes=120`，双链路实测 `120.016 Hz`、`IOMFBDisplayRefresh` 全部 6 项字段精确匹配、0 欠载、重启保持，`OWNER-0748`）。**144 Hz** 保留手动启用（`m120c-144` RAM 实测 `144.146 Hz`、0 欠载）。高刷应用呈现节奏（`v131y12t-m120d` 上 `pipe120` 511/511 回退、50.71 次回调/秒、`presentedTime` 为零）维持 **HOLD** 待后续分析。[已安装 v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [120 Hz RAM 探测](results-2026-11-27.md#120-hz-pipe--presented-time-probe-ram-v131y12t-m120d) |
| 触摸屏（原生） | ✅ 可用（已安装） | v13.1y12l，2026-11-26；手势在 RAM touch-native3，2026-11-23 | 绑定到显示器的原生内置触摸屏：点按、长按（右键）、在滚动视图中拖动与滚动、双指缩放、旋转、智能缩放、防误触、90 度坐标（RAM 上 44 项通过 / 0 项失败）。已安装系统：开机即发布并被系统接管。原生路径的长期手动使用仍待验证。 |
| 键盘保护套与触控板 | ✅ 可用（已安装） | 机主实测，v12，2026-11-19；v13.1y12l，2026-11-26 | 打字和触控板可用；登录窗口能识别保护套键盘。 |
| Wi-Fi | 🟡 可用（已安装），部分 | v13.1y12l，2026-11-26；v13.1x，2026-11-21 | 开机自动连接（WPA2、DHCP、DNS）；开关关闭再打开后重新连接；强制断线后几秒内重连；国家码已设置。待验证：手动点击网络列表中的某一行加入、热点消失又恢复后的自动重连、多接入点的办公室网络。 |
| 蓝牙 | 🟡 部分可用 | 板级 NVM 修复与 A2DP 在已安装 `combined4`–`combined6`，2026-11-29；机主记录 2026-11-30 | 已安装系统上，对 Linux 测试对端的链路与 HID 输入可用：低功耗蓝牙报告、GATT、经典蓝牙绑定、HID 键鼠输入，以及 A2DP 流（0 丢包）；接收端“耳聋”的根因是通用 NVM，现已加载板级文件。机主 2026-11-30 检查的已知问题：A2DP 右声道在双耳同时播放、HFP 通话麦克风近乎无声、机主自己的键盘/鼠标/耳机从未配对。睡眠后重连尚未解决。 |
| 扬声器 | ✅ 可用（已安装） | v13.1u，2026-11-21（有声测试音）；v13.1y12q，2026-11-27（`inst-y12q-obs6` 实机全双工）；RAM v131y12u-ram2，2026-11-27 | 播放、音量和静音可用。扬声器保护（增益 243）和原厂杜比 “Movie” 音效在 DSP 上运行。已安装 `v13.1y12q` 的 `inst-y12q-obs6` 通过了录音期间并发 `afplay` 播放（`underruns=0`、`failed=0`、`fallbacks=0`，音量和静音恢复一致）。手动启用的静音探测 `spk-probe1` 在连续两次 RAM 资格测试中均通过（四路功放 `ok`，25.0 °C，测完关闭）。[已安装全双工结果](results-2026-11-27.md#installed-microphone-and-active-duplex-inst-y12q-obs6) · [静音探测结果](results-2026-11-27.md#second-silent-speaker-and-emission-free-ir-passes) |
| 麦克风 | ✅ 可用（已安装） | 已安装 v13.1y12q（`inst-y12q-obs6`），2026-11-27；RAM y12t-obs1，2026-11-27；降噪在 RAM mic-ns4b，2026-11-23 | 已安装系统提供原始 “Mic”（默认输入）和 “Mic (noise reduced)”（RNNoise）。在已安装 `v13.1y12q`（`inst-y12q-obs6`，零 TCC 绕过）上，直接采集通过安静底噪（`-44.45 dBFS`）、硬件静音全零（`3.13 s` 内 `0` 个非零采样）及扬声器+麦克风并发全双工（`994.93 Hz`、`28.16 dB SNR`、`-4.26 dBFS`、`0` 削波、前后对比度 `63 dB`、两次冷释放干净；仅在 `duplex-hold=0` 冷启扬声器时出现一次 `37 ms` FIFO 间隔）。RAM `y12t-obs1` 也通过了 −36 dBFS AVFoundation 录音和 C920 声学回放；QuickTime/语音备忘录界面权限弹窗留作可选现场检查。[已安装麦克风与全双工](results-2026-11-27.md#installed-microphone-and-active-duplex-inst-y12q-obs6) · [麦克风 RAM 结果](results-2026-11-27.md#calibrated-microphone-and-c920-playback) |
| 摄像头：Photo Booth | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 前置摄像头实时预览，无授权弹窗；特效网格可以打开。 |
| 摄像头：QuickTime | 🟡 部分可用 | v13.1y12l，2026-11-26 | 前置和后置摄像头都能录 10 秒 H.264 视频（AVFoundation，QuickTime 高质量预设）。手动“新建影片录制”并保存回放仍待验证。编码为软件编码。 |
| 摄像头：FaceTime | 🟡 尚未验证 | 权限已预先授予，v13.1y12l，2026-11-26 | 两个摄像头都已列出，FaceTime 已有摄像头和麦克风权限；尚未检查 FaceTime 自拍预览。 |
| 充电：5 V | ✅ 可用（已安装） | v13.1y12u，2026-11-27；v13.1y12d，2026-11-24 | 3 A 电源下最高 3 A（`ICLReadback=3000 mA`、`AppliedFCC=1500 mA`）。在 Mac 5 V USB-C 接口上，硬件 AICL 稳在 `1650 mA`（`IBUS=1644 mA @ 4.72 V`，输入 `7.77 W`），唤醒状态与息屏+低功耗模式下均可保持 **`+2.0–2.7 W`**（`+514 至 +701 mA`）净正向充入电池。[充电实测](results-2026-11-27.md#live-5-v-usb-c-charging-and-low-power-check) |
| 充电：PD 9 V（降压） | ✅ 可用（已安装） | v13.1y12d，2026-11-24 | 默认开启。原装充电器上的固定 9 V PD：9 V / 1.6 A（约 14 W，即充电器固件请求的电流，与 Ubuntu 相同）。PPS 9 V（最高 2.5 A）已构建但未运行。 |
| 充电：80 % 上限 | ✅ 已退役 | 电池驱动充满，已安装线，2026-11-29 | 80/75 % 上限已退役：电池按电池驱动策略充至满电。充电边缘情况（拔电后“已接交流、未充电”、快充带载失败、部分充电器不协商 PD）为已知问题，2026-12-01 验证。 |
| 充电：电荷泵 / MiPPS | ❌ 尚未支持 | 首次有人值守尝试，2026-11-24 | 默认关闭。首次尝试时输入限流停在 100 mA（一个未映射的厂商电源对象）；已在版本中修复，下一次有人值守测试待进行。 |
| 电池电量百分比 | ✅ 可用（已安装） | 已安装 v13.1y12u 与 RAM v131y12u-daily1，2026-11-27 | 已安装系统显示电池电量百分比和电源状态。 |
| 电池健康（BH-2） | ✅ 可用（已安装，方案 A 易失 NVRAM） | 已安装 **v13.1y12v**，2026-11-27 | 按 `OWNER-1225` 第 1 批正式安装至磁盘（`inst-v131y12v-20261127-132723`、`post-y12v-20261127-134331` 及冷重启 `reboot-verify-20261127-135722`）。`0076-opt`（`ArmDTPlatform::excludeList() = "('options')"`）使 `IODeviceTree:/options` 唯一解析为 `IODTNVRAM` 且保留全部 6 个同级节点；未修改的 27.3 `powerd` 写入并回读 `battery-health` JSON（装机 `0/882`、重启后 `0/655` 错误），`system_profiler SPPowerDataType` 报告 `Cycle Count: 122`、`Condition: Normal`、`Maximum Capacity: 96%`。跨重启持久化（方案 B `IONVRAMController`）单独维持 **HOLD**。[已安装 v13.1y12v](results-2026-11-27.md#installed-v131y12v-esp-only-update-post-install-webgpu-and-cold-reboot-check-owner-1225-round-1) · [NVRAM 设计](drivers/power-bh2-powerd-analysis.md#durable-nvram-persistence-design-post-v131y12u-bh2-opt1) |
| 睡眠与唤醒 | 🟡 部分可用 | v13.1y12m，2026-11-26（已安装策略及 RAM 测试）；RAM v131y12t-qual1，2026-11-27 | v13.1y12m 的测试记录了唤醒后 Wi-Fi 和 USB 链路恢复并返回锁屏界面。已安装版本启用了保护套和电源键策略。最新 RAM 资格测试通过了挂起到空闲并定时唤醒，以及模拟电源键和保护套开合策略。此前 RAM 测试覆盖了接着充电器时合上保护套（锁屏但不挂起）和模拟按电源键睡眠及唤醒。物理电源键和用电池时合上保护套仍待现场检查。 |
| 亮度：手动 | 🟡 部分可用 | 按键在已安装 v12，2026-11-19；滑块路径在 v13.1i | 亮度键可用。通过系统亮度控制的滑块路径可用；在控制中心手动拖动仍待验证。 |
| 亮度：自动 | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 光线传感器驱动自动亮度；手动调整不会退出自动模式。真实光线变化范围的测试仍待进行。 |
| GPU：Metal（Adreno 830） | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 我们的 Metal 插件驱动 WindowServer、桌面和应用；ImageIO、基于 Metal 的 Core Image、MetalKit 纹理加载和快速查看缩略图全部通过：30 条评分路径 30 条通过，包括此前内存不足的 4032 像素 Core Image 和 HEIC 纹理路径；预览能打开 4032 像素的照片。 |
| GPU：分页内存 | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 4 KiB 分页 GPU 内存（上限 7168 MiB，无固定池），无拒绝、无缺页错误；默认开启重放式挂起恢复。 |
| GPU：Android 级频率曲线 | ✅ 可用（已安装） | v13.1y12q，2026-11-27；v13.1y12l，2026-11-26 | 采用 Android 的 14 级 GPU 频率表，最高 1100 MHz，带表面温度和热控限频及 KGSL 式调频器，并采用 Android 的 CPU 频率表。已安装系统上的 10 分钟 Metal 3D 测试平均 59.98 fps，GPU 持续运行在 967–1050 MHz，GPU 故障 0 次。帧率按 Metal 完成事件计算（`presented=0`）。[Metal 3D 持续测试结果](results-2026-11-27.md#sustained-metal-3d-installed-v131y12q) |
| GPU：4 GiB 窗口 | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 256 GiB 地址空间中 64 个 4 GiB 客户端窗口，单个对象 1 GiB，没有被拒绝的 GPU 打开请求。修复了 4032 像素 Core Image 内存不足的路径（Metal 图像检查 30/30）。 |
| Safari：WebGL 2 和 WebGPU | ✅ 可用（已安装） | v13.1y12o，2026-11-26 | WebGL 2 和 WebGPU 复测通过。v13.1y12m 上的 WebGPU 适配器为 “adreno”，测试页面约 52 fps，回读正确。 |
| Safari：硬件视频解码 | ✅ 可用（已安装） | v13.1y12o，2026-11-26；v13.1y12i，2026-11-25 | 1920x1088 以内的 H.264 在 Iris 视频核心上解码。1080p 复测仍为零丢帧。 |
| Safari：HEVC 和 4K | ✅ 可用（已安装），软件解码 | v13.1y12j，2026-11-25；HEVC 在 v13.1y12o 上复测 | v13.1y12j 上的 HEVC 2160p 解码 600 帧、丢 0 帧（29.9 fps），H.264 2160p 解码 591 帧、丢 5 帧，均由 Apple 的软件解码器完成。不支持 VP9 和 AV1。 |
| Chrome：GPU 加速 | ✅ 可用（已安装） | v13.1y12q，2026-11-27；v13.1y12o，2026-11-26；此前在 v13.1y12m 和 v13.1y12l 测试 | 无需启动参数，WebGL 2 经 ANGLE Metal（Adreno 830，`GraphiteDawnMetal`）在 3200 × 1738 下实测 37.89 fps。Chrome 播放 1080p 和 4K 的 H.264 与 HEVC、1080p 的 VP9 与 AV1，丢帧 0–1。HEVC 经 VideoToolbox 播放。本次运行未记录到崩溃、PianoA830 故障或沙盒拒绝。此前在开启 GPU 沙盒时验证了 GPU 合成、2D canvas 56 fps、滚动 60 fps 且没有超过 34 ms 的帧。RAM 启动下 Chrome 可能耗尽基于内存的 Data 盘。 |
| Chrome：WebGPU | ✅ 可用（已安装） | v13.1y12u，2026-11-27；v13.1y12q，2026-11-27；v13.1y12o，2026-11-26 | 已在安装的 **v13.1y12u**（`post-y12u-20261127-100037`）上复验通过：未使用 GPU、WebGPU 或沙盒启动参数，`qualcomm` / `adreno-8xx` 适配器（`fallback_adapter = false`）上 6/6 个上下文创建成功，计算结果正确，离屏和 canvas 的 `bgra8unorm` 像素回读完全一致，WebGL `37.4 fps`，上下文/环形/传输错误均为零，内核补丁 0075 提供 47 位用户地址空间，17/17 个 Chrome 进程处于安全 V8 沙盒模式（bucket 0，预留 1152 GB）。 |
| 视频播放（QuickTime） | ✅ 可用（已安装） | 已安装 v13.1u/v13.1x，2026-11-21；已安装 v13.1y12u 与 RAM v131y12u-daily1，2026-11-27 | AVC High 和 HEVC Main10 硬件解码；各播放约 100 秒，摄像头记录中没有闪烁或黑帧。VideoToolbox 待处理帧取消修复（`a426ce70`）在连续 RAM 运行（含 `v131y12u-daily1`）中通过 `video-v6 --qualify` 13/13（`V6_TOOL_EXIT=0`、4/4 终止 `Demt`、`encs=0`）后已随已安装 **v13.1y12u** 生效。[合并 RAM 资格测试](results-2026-11-27.md#v131y12u-daily1-2026-11-27) |
| 能耗模式 | 🟡 部分可用 | v13.1y12l，2026-11-26 | 用 `pmset` 设置的低功耗、自动和高功率（日常设置）都能传到电源和热控策略。系统设置中的选择器尚未手动验证。 |
| 登录窗口空闲 CPU | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 已修复：一个音频守护进程在登录窗口反复循环（约占 1.3 个核心）；现在它会被暂停到登录之后。 |
| 应用启动 | ✅ 可用（已安装） | v13.1y12l，2026-11-26 | 计算器、文本编辑和备忘录的第一个窗口都在 2.5 秒内打开。 |
| USB 调试（控制台、root shell、ssh） | ✅ 可用（已安装） | 已安装 v13.1y12q 和 RAM v131y12t-qual1，2026-11-27；已安装 v13.1y12q，2026-11-26 | USB-C 调试控制台、root shell 和有线 SSH 可用。补丁 0076 让 shell 读到旧接口在 1024 字节处截断的启动参数。发送流控自 v13.1y12q 起默认开启，11 月 27 日的磁盘启动检查确认已启用。同日的 RAM 矩阵测试中，66/66 次传输数据完全一致，驱动零丢包。 |
| 系统切换（Android / macOS） | 🟡 部分可用（槽位 A 已部署，macOS 磁盘启动已验证） | 已安装 `v13.1y12u`，2026-11-27 | `OWNER-1038` 在槽位 A 部署了 Magisk `init_boot_a`（`dce4a752…`）、Android `vendor_boot_a`（`99ef425b…`）及在本地完成 AVB 签名的选择器 `boot_a`（`ef51f723…`）。写入前的备份和写入后的整分区回读均通过 SHA-256 校验。冷启动（`fastboot reboot`，本次验证使用 `fastboot boot` 0 次）直接从磁盘进入已安装的 `v13.1y12u`（13 秒可通过 SSH 连接，120 Hz、夜览及 DPU M2 生效，Data 以磁盘 M5 写回模式恢复）。可进入已解锁的 ABL，槽位 A 已标记为启动成功，回滚已就绪。手动切换到 Android 及 `piano-bootflag-write=1` 均未测试。启动标志写入默认关闭。[切换器安装结果](results-2026-11-27.md#os-switcher-three-partition-install-and-cold-disk-boot-owner-1038) |
| USB 主机 / OTG（B7） | 🟡 仅 RAM Phase-U Arm 1 闭环 | RAM `v131y12u-usb-phaseu2`，2026-11-27 | `v131y12u-usb-phaseu2`（`9ce65286`，127 项通过 / 0 项失败）彻底闭环 Arm 1 两项代码问题：无截断 ≤220 B `real loan armed` 日志（`IOLog` 自动换行）与连续 33 次新鲜快照 **0 次** `fresh 0` 抖动（`PIANO_USBC_NOTIFY_GRACE_MS=1000`，充电 fail-closed 策略未动），同时验证 427 槽 `PianoXhciHost`、唯一共享 SMMU S1 READY、`pianousb-shell` 全程不中断、`OwnBusGuard=1`、80/75% + 电荷泵关闭、0 故障及 `PianoTouch` + `PianoBluetooth` 共存。Phase-U U3 诊断租约与恢复测试进行中；VBUS 带载供电及 UFP 外设枚举仍待机主在场验证（**`needs-owner-attended`**）。[Phase-U 测试结果](results-2026-11-27.md#b7-usb-c-host-phase-u-arm-1-fix-verification-v131y12u-usb-phaseu2) |
| 外接显示器（USB-C DP） | ❌ 尚未支持 | 无 | 仅有设计。 |
| 自动旋转及其他传感器 | 🟡 仅 RAM 四角度 C920 + 实时 SSC 通过 | RAM `v131y12u-b3-rot1`，2026-11-27 | 光线传感器已在磁盘日常版可用。`v131y12u-b3-rot1`（104 项通过 / 0 项失败，`piano-rotated` `561d7b0c` + `5b2f22fa` QTimer）以 C920 静帧与 8,926 帧视频光学实证 `TestEdge` 0°/90°/180°/270°/0° 旋转（`1600×1068` ↔ `1068×1600`）、`-1` 保持、`6× 250 ms` 防抖、20/20 循环、实时 SSC 加速度流（`+222` 样本、`+8.452 s` QTimer）及 `PianoTouch` `axes=panel`。日常保持关闭；物理四边翻转、保护套吸合及四角触控待机主现场核验。[B3 RAM 结果](results-2026-11-27.md#b3-auto-rotate-4-angle-c920--live-ssc-qualification-v131y12u-b3-rot1) |
| 硬件视频编码（Iris VPU 3.5） | 🟡 E1 自检通过（480p 与 1080p，仅 RAM） | 已安装 `v13.1y12q`；RAM `v131y12u-e1fix1` 与 `v131y12u-e1-1080p`，2026-11-27 | 已安装版录像使用软件编码，日常 `v13.1y12v` 默认关闭（`piano-video-enc=0`、`encs=0`）。手动启用的 RAM 内核自检已通过 **640×480@30**（`v131y12u-e1fix1`，105/0，`22,439 B`、`314 ms`、平均 PSNR-Y `51.6 dB`）和 **1920×1080@30**（`v131y12u-e1-1080p`，113/0，14 项 `56,180,736 B`、`88,882 B`、`358 ms`、平均 PSNR-Y `44.3 dB`）H.264 硬件编码，两次均在同启复用常驻 Iris 核心通过 13/13 阶段 AVC 解码。VideoToolbox 编码器注册（E2+）维持 **HOLD**。[480p E1](results-2026-11-27.md#v131y12u-e1fix1-2026-11-27) · [1080p E1](results-2026-11-27.md#v131y12u-e1-1080p-2026-11-27) |
| 红外发射、手写笔、手电筒 | 🟡 红外接收驱动 ✅ 就绪（实际接收未确认）；红外发送 ❌ 已安装候选版上同样未修复；手电筒主机验证；手写笔 ❌ | 红外 RAM 运行，2026-12-01 13:47；已安装 c17.3 候选版巡查，2026-12-01 17:0x；手电筒 400 mA 主机配置，2026-11-27 | 红外 **接收**：驱动在已安装线上干净拉起（`ready: GENI SE15 at 1920000 Hz`），但尚未在硬件上捕获到实际接收。红外 **发送在已安装的 c17.3 候选版上仍无任何效果**（2026-12-01 17:0x 巡查）：SE15 的 FIFO 接口被固件禁用（`IF_DISABLE=1`），拒绝保护直接拒发请求而不是让整机挂死；真正可用的发送路径（GPI DMA）尚未落地。手电筒：每通道 200 mA（总计 400 mA）配置电流，带温控保护，主机验证；现场点亮测试待做。手写笔仍未支持。[12 月 1 日红外运行](results-2026-12-01.md) · [手电筒清单](drivers/torch.md#attended-t4-ram-qualification-checklist) |后置手电筒在 macOS 上此前仅试过 20 mA 和 50 mA（`flip4`/`hands1`，12/12 写入回读正常、LED 未亮）；机主于 2026-11-27 批准 400 mA 总电流（2×200 mA）原厂安全上限（`OWNER-0717`）并将 **每通道 200 mA（总计 400 mA）** 设为默认点亮电流（不仅限于阶梯顶档，`OWNER-0801`），保留全部温控保护、回读校验和默认关闭启动行为（已通过主机测试，点亮测试待机主在场）。手写笔仍未支持。[已安装 v13.1y12v](results-2026-11-27.md#installed-v131y12v-esp-only-update-post-install-webgpu-and-cold-reboot-check-owner-1225-round-1) · [手电筒清单](drivers/torch.md#attended-t4-ram-qualification-checklist) |
| 内存（16 GB） | 🟡 部分可用（GPU 分层 mode 1/2 + HEVC 混合区 RAM 通过） | 已安装 v13.1y12v；RAM `ram16g-hevc1`、`tier4`、`tier4-m2`，2026-11-26–27 | 已安装日常 **v13.1y12v** 使用 13 GiB（13310 MiB）。RAM 上 `piano-gpu-tier=1`（`tier4`，130/0）与 `piano-gpu-tier=2`（`tier4-m2`，**132 项通过 / 0 项失败**）均通过验证（870 MiB `region1`、`piano-tier-workload` `0→126→0 MiB`、`video-v6 --qualify` 13/13、Metal 图像 30/30、`PianoGpuBench` 60 fps、Safari WebGPU + H.264 1080p 与 322 块 EFI 审计，`0` MiB 固件释放）；`ram16g-hevc1` 在 684 MiB 混合 `region0`/XNU 区通过 24/24 4K Main10 金样本。按 **`OWNER-1355`**，第 2 批（`v13.1y12w`）将组合 `0077 + 0076-opt`、GPU `region1` 与视频 `region0` 进行合并 RAM 与 `>=960 s` 长稳资格测试。[RAM16G mode 2](results-2026-11-27.md#ram16g-private-gpu-tier-mode-2-qualification-v131y12u-ram16g-tier4-m2) · [GPU 分层](drivers/ram-extra.md) |
| 内置存储（UFS） | ✅ 可用（已安装） | 已安装 v13.1y12u，2026-11-27；临时测试区 A/B 与断电测试，2026-11-26–27 | 已安装 **v13.1y12u** 默认运行 **M4 并发模式**（`mode=concurrent depth=8`）加 **磁盘 M5 写回**（`data-store-write-back=1`，`OWNER-0748`，在完成新鲜的 SHA-256 回读校验机主 Data 备份后启用）：实机磁盘启动记录 `write_back=1`、`fua=0`、`cached=31,298`（均写约 `27.9 µs`）、`flushes=1,311`、`errors=0`，并干净通过重启（`cached=3,966`、`flushes=137`、`errors=0`）。此前 A/B 测得 4.9–5.6 倍随机读 IOPS（M4）、1.71–4.12 倍写吞吐且同步延迟 p50 降 42%–58%（M5-wb），断电测试 32/32 通过。`data-store-queue=0` 保持关闭（不适合日常）。[已安装 v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [临时测试区结果](results-2026-11-27.md#disk-m5-scratch-window-ab) |
| 指纹、NPU | ❌ 暂缓 | 无 | 没有安全隔区（无法使用触控 ID）；此 SoC 上没有 Core ML 后端。 |

## 已知缺口

- 日常版本的蓝牙预检已就绪。键盘和鼠标配对仍待机主进行 20 分钟实机测试。射频共存正在分析，蓝牙音频尚待实现。
- 待现场检查的项目包括物理电源键、用电池时合上保护套、能耗模式选择器和手动拖动亮度滑块。
- RAM 启动下的 Chrome。
- 电荷泵 / MiPPS 快充；PPS 9 V。
- **120 Hz** 扫描已成为已安装 **v13.1y12u** 的日常默认刷新率（144 Hz 保留手动启用，`OWNER-0748`）；120 Hz 应用高刷呈现与正值 `presentedTime` 仍维持 **HOLD**。
- 夜览路由与 DPU M2（`piano-dpu-clean-skip=1`）已在已安装 **v13.1y12u** 上默认启用。原生面板休眠保持关闭，M5 在 `v131y12u-m5ab1`（`0x1f7→0x1f3`）唤醒仍黑屏后维持 **KEEP HOLD**。
  [已安装 v13.1y12u](results-2026-11-27.md#installed-v131y12u-esp-only-update-and-reboot-check) · [M5 唤醒结果](results-2026-11-27.md#v131y12u-m5ab1-2026-11-27)
- BH-2 已通过 RAM 资格测试，仍待决定是否纳入日常版。跨重启 NVRAM 持久化（`IONVRAMController`）维持 **HOLD**，设计建议采用方案 A 的易失性代理。
  [NVRAM 设计](drivers/power-bh2-powerd-analysis.md#durable-nvram-persistence-design-post-v131y12u-bh2-opt1)
- EFI 审计仍待机主核验，实际释放 0 MiB。混合内存区的 4K Main10 HEVC 解码在 RAM 启动下通过。GPU 内存分层和驱动内存池仍在开发。
- USB 主机 / OTG（B7）的 VBUS 带载供电及 UFP 外设枚举仍待机主在场验证（`needs-owner-attended`）。
- 外接显示器、自动旋转（分析中）、VideoToolbox 硬件编码（E2+）、Safari 中的 VP9/AV1。
- 安装指南在其他机器上的验证。
- 已安装系统的麦克风采集与并发全双工已在 `inst-y12q-obs6` 上通过；QuickTime 与语音备忘录手动界面权限弹窗、QuickTime 录像、FaceTime 自拍预览、从菜单手动点击加入 Wi-Fi 网络及热点恢复后的自动重连仍待现场检查。

## 效果展示

各项功能的截图和短片，均在平板上直接截取（原生屏幕截图）。只有在需要看到实物的场景（旋转、触摸）才使用摄像头拍摄的画面。
每个文件发布前都会逐帧检查：网络名称、账户名、通知、序列号和个人内容会被模糊或裁掉，元数据会被清除。每个文件的来源列在
[media/SOURCES.md](media/SOURCES.md)（英文）。

| 场景 | 媒体 | 状态 |
| --- | --- | --- |
| Safari 播放视频，12 秒短片（24 帧原生截图，间隔 0.5 秒） | <img src="media/y12m-safari-video-clip.gif" width="320" alt="Safari 视频短片"> | ✅ 原生截图，v13.1y12m |
| 关于本机（Snapdragon 8 Elite、可见 13 GB、macOS 27.3） | <img src="media/y12m-about.jpg" width="320" alt="关于本机"> | ✅ 原生截图，v13.1y12m |
| 显示器设置（内建显示器、亮度、原彩、夜览） | <img src="media/y12m-display-settings.jpg" width="320" alt="显示器设置"> | ✅ 原生截图，v13.1y12m |
| 电池设置（充电中、能耗模式为高功率） | <img src="media/y12m-battery-settings.jpg" width="320" alt="电池设置"> | ✅ 原生截图，v13.1y12m |
| 桌面与访达（应用程序） | <img src="media/y12m-finder.jpg" width="320" alt="桌面与访达"> | ✅ 原生截图，v13.1y12m |
| 活动监视器（磁盘） | <img src="media/y12m-activity-monitor.jpg" width="320" alt="活动监视器"> | ✅ 原生截图，v13.1y12m |
| Metal 3D 演示（GPU 测试场景） | <img src="media/y12m-metal.jpg" width="320" alt="Metal 3D 演示"> | ✅ 原生截图，v13.1y12m |
| Safari 播放测试视频（硬件解码） | <img src="media/y12m-safari-video.jpg" width="320" alt="Safari 播放测试视频"> | ✅ 原生截图，v13.1y12m |
| Photo Booth 摄像头实时画面 | 即将提供 | 原生截图已安排 |
| Wi-Fi 网络列表 | 即将提供 | 原生截图已安排（网络名称会被模糊） |
| 触摸手势（点按、缩放、旋转、滚动） | 即将提供 | 现有摄像头录像失焦，需要重新录制 |
| 旋转到竖屏 | 即将提供 | 现有摄像头录像失焦，需要重新录制 |
| 启用 GPU 加速的 Chrome | <img src="media/y12q-chrome-webgpu.jpg" width="320" alt="Adreno 830 上的免参数 Chrome WebGPU"> | ✅ 原生截图，v13.1y12q |
