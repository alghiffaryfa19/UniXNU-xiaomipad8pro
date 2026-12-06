简体中文 | [English](CHANGELOG.en.md)

# 变更记录

格式参照 [Keep a Changelog](https://keepachangelog.com/zh-CN/1.1.0/)；版本号为 `主.次.修订-dpN`（dp = 开发者预览）。
每条注明验证状态：**已在平板验证**（设备与日期）、**仅主机/进程外**、**待平板验证**。完整说明见 `docs/release-notes/`。

## [v0.2.0-dp2] — 2026-12-06（候选，预发布，只发布源码）

参考构建 `w49-r5u6`。详见 [docs/release-notes/v0.2.0-dp2.md](docs/release-notes/v0.2.0-dp2.md)。

### 新增
- **两台参考设备统一到同一份源码**（16 GB/512 GB 与 24 GB/1 TB），每台设备读取自己的 Wi-Fi MAC（已在平板验证，12-05/12-06）。
- **安装说明** [docs/INSTALL.md](docs/INSTALL.md)（准备 / 安装 / 升级 / 恢复，写明新用户尚不能做的事）、issue 表单、
  `CONTRIBUTING.md`、`SECURITY.md`、`VERSION`。
- **设置文件说明**：SKILL §1.4 列出 `~/.config/piano/env` 的全部键。
- **相比 2026-11-29 源码的主要变化：**
  - 两台设备统一到同一份源码，并都已安装 `w49-r5u6`（已在平板验证）；
  - 120/60 Hz 动态刷新，p50 帧时间 8.3 ms（已在平板验证，Round 4-5、设备一 12-06）；
  - GPU 完成中断与显示围栏中断、零拷贝 DPU 翻页（已在平板验证，Round 4-5）；
  - 4K60 AVC 与 HEVC Main10 硬件解码，59.99 fps（已在平板验证，设备二 12-05）；
  - 锁屏动态壁纸的硬件解码与损坏帧恢复（未在本版确认；本版空闲时显示静态壁纸）；
  - UFS 直读，1 GiB 冷读约 459 → 739 MB/s（已在平板验证）；
  - 每台设备独立的 Wi-Fi MAC，两台平板可同网（已在平板验证，12-05/12-06）。

### 修复
- **GPU 长时运行锁在 160 MHz**：单路温感失效后剔除，至少 4 路新鲜读数（冷启已验证；长稳待平板验证）。
- **内置麦克风静音**：`piano-audio-mic-quad=0`（两台设备已验证，12-06）。
- **屏幕软键盘不出现**：9 项用户代理恢复为普通 LaunchAgents，修复了软键盘设置脚本。没有键盘时自动出现、可最小化、关不掉（1 秒内
  重新出现），蓝牙键盘连上 0.44 秒后隐藏、断开 0.36 秒后重现（已在平板验证，设备一，`w49-r5u6`）。
- **Metal 驱动 NAM `bac0381f`**：Electron GPU 加速（6 款应用 12 次启动中 11 次 GPU 进程正常）、着色器跨启动缓存（VS Code/Chrome 0 次重编译）、
  SuperTuxKart 完整 3D（已在平板验证，设备二，12-06）。
- **参考设备安装器**：无自动登录时先 HID 登录；登录窗口黑屏时先唤醒；尚在注册中的主应用记为警告（主机回放测试通过）。
- **Turnip 空设备崩溃**：`0023-turnip-darwin-null-cs-device.patch`（进程外已验证）。
- **安装工具**：没有序列号时真实会话停止，不再用占位符调用 fastboot；SKILL §4 改为启动 macOS RAM 镜像。
- `tooling/linux-build/apple_aea.py` 在回放中丢失，已按原提交恢复（许可证例外与 NOTICE 条目随附）。
- 文档链接检查 0 错误；`check-host.sh` 检查固件构建所需的 `nasm`/`mtoc`/`iasl`。

### 变更
- 自研代码许可证为 GPL-2.0-or-later（补丁系列与固件部分保持 BSD-2-Clause-Patent，见 `NOTICE.md`）。
- 维护者的存储卷路径改为 `PIANO_SCRATCH_ROOT`（默认 `out/scratch`）。
- README 改为中文在前（`README.md`）并附英文版（`README.en.md`）；支持状态表只把平板实测通过的项标为 ✅。

### 已知问题
- Firefox 窗口空白；窗口化 OpenGL 应用崩溃；OpenCL 只支持简单内核；睡眠后配对新蓝牙设备可能失败（先重启）；`pmset sleepnow`
  约 2 秒后醒来；红外无法发射；自动亮度不生效（12-06 实测）。早先的「音量键无效」「蓝牙无法配对」为测试环境造成，已更正。
- 新用户：四项构建输入尚未公开；写盘只支持参考设备；不能在 Linux 上构建。

## [v0.1.0-dp1] — 未发布

2026-12-01 至 12-05 准备的第一版开发者预览，从未公开；其内容已包含在 v0.2.0-dp2 的历史中。见
[docs/release-notes/v0.1.0-dp1.md](docs/release-notes/v0.1.0-dp1.md)。

[v0.2.0-dp2]: https://github.com/lenzhang/UniXNU-xiaomipad8pro/releases/tag/v0.2.0-dp2
