简体中文 | [English](INSTALL.en.md)

# 安装、升级与恢复（v0.2.0-dp2 开发者预览）

本页说明拿到这个项目之后，从头到尾要做什么：准备什么、怎么构建、怎样安全地试运行、怎样回到 Android。每一步都指向实际执行
它的脚本或文档。凡是项目外的人目前还做不到的步骤，本页直接写明**尚不可用**，不做推测。

> [!CAUTION]
> **这是实验性的开发者预览版，不是成品。** 驱动全部自行编写，会有 bug、功能缺失，平板上的数据有丢失的可能。
> - 需要**解锁 Bootloader**，解锁会清空平板，并可能影响保修。
> - **永远可用的逃生方式：** 任何状态下按住**电源键 + 音量减 15-20 秒**进入 ABL fastboot（ABL 从不被写入）。
> - **绝不把另一台设备的文件**（内核集合、ADT、GPT 校验值、Data 种子、ESP、Android 启动组）复制到你的设备上
>   （[quick-start.md](quick-start.md) 中的 never-copy 表）。

**一句话现状：** 本版只发布源码。仅凭公开仓库，你可以阅读和测试代码、获取并校验苹果的输入文件、检查本机分区布局；完整构建
镜像还需要四项尚未公开的输入，所以零写入的 RAM 启动要在补齐它们之后才能做；写盘安装目前只支持开发者的两台参考设备。

## 准备

### 平板

| 项目 | 要求 | 出处 |
|---|---|---|
| 型号 | 小米平板 8 Pro，25091RP04C，骁龙 8 至尊版（SM8750）；不是 SM8950 版本 | [SKILL §1.3](../skills/install-piano-macos/SKILL.zh-CN.md) |
| 存储 | 512 GB（工具的默认布局）；1 TB 布局在工具中存在；256 GB 尚未覆盖 | SKILL「Known gaps」G10 |
| 系统 | 原厂 HyperOS **OS3.0.303.0**，**A 槽**；更新的版本需先降级 | [quick-start.md](quick-start.md) §0 |
| 内存 | 16 GB：两台参考设备上验证。8 GB / 12 GB：RAM 配置表已定义，**未在真机上验证**；其他容量被工具拒绝 | 本文「RAM SKU（8 GB / 12 GB / 16 GB）」 |
| Bootloader | 已通过小米官方流程解锁（需小米账号与等待期）；`fastboot getvar unlocked` 为 `yes` | SKILL §1.3 |
| 电量与线材 | 电量高于 50 %；USB-C 数据线直连电脑，不经 Hub | SKILL §1.3 |

### RAM SKU（8 GB / 12 GB / 16 GB）

XNU 只管理一段连续的 DRAM：每台设备的无空洞区间都从 `0x8c0000000` 开始，到该 SKU 的 DDR 顶端为止。下表是三个 SKU 的配置，
数值只来自 `tooling/adt/ram_profiles.py`（2026-12-07 的 RAM 配置分析给出的设计，并按同样的规则扩展到 8 GB）：

| SKU | DDR 顶端 | DRAM 区间 | XNU 窗口 | `/pram`（崩溃日志区） | GPU 内存上限 | 状态 |
|---|---|---|---|---|---|---|
| 16g | `0xc00000000` | 13 GiB | 13308 MiB | `0xbffe00000` | 10240 MiB | 参考设备的运行设备树实测；两台参考设备安装的都是它 |
| 12g | `0xb00000000` | 9 GiB | 9212 MiB | `0xaffe00000` | 6144 MiB | **未在真机上验证**：按磁盘上 SM8750 12 GB 机型（2+4+6 GiB）的内存图推断 |
| 8g | `0xa00000000` | 5 GiB | 5116 MiB | `0x9ffe00000` | 2048 MiB | **未在真机上验证**：只按地址算术推断（DDR 顶端 = `0x800000000` + 标称容量），从未读到过 8 GB 的内存图 |

- **窗口** = 区间减 4 MiB（`/pram` 的 1 MiB 加内核集合在其 2 MiB 块中的偏移）；**GPU 内存上限** = 窗口减 3068 MiB（16 GB 发布版留在
  上限之外的余量），取整到 GiB。8 GB 行里其余内核预算不需要单独的值，理由逐项写在 `ram_profiles.py` 的文件头。
- **属于哪个 SKU 由平板自己的设备树决定**（XBL 训练 DDR，ABL 据此写入 `/memory`），不看 `hw.memsize`（那是我们自己的窗口），
  也不猜。Android 下无需 root：

  ```sh
  adb shell cat /sys/firmware/devicetree/base/memory/reg > memory-reg.bin
  python3 tooling/adt/ram_profiles.py --dt-reg memory-reg.bin
  ```

  它打印 SKU；表里没有的容量会被拒绝（exit 2）并给出量到的顶端。
- **构建：** `PIANO_RAM_PROFILE=12g`（或 `8g`）运行 `tooling/k27/build-native-image.sh`，得到 `out/adt/piano-k27-12g.adt`；再
  `tooling/persist/build-esp.py --profile daily --ram 12g`。显式 `--ram 8g|12g|16g` 是覆盖：给出的 ADT 必须就是该 SKU 的，条目
  会带上该 SKU 的 `piano-gpu-mem-cap-mib`。`check-ram-window.py --unit-run-top` 用量到的顶端核对一个 ADT。
- **16 GB 设备的一切产物与之前逐字节相同**（默认与 `--ram 16g` 的 ADT 相同；16 GB 的 ESP 记录不加字段）。
- **安装器**只在 ESP 的 SKU 放得进这台设备的 DDR 区间时才写入（放不进时两边顶端都会打印）；8 GB / 12 GB 的 ESP 从未在真机上
  验证，所以还需要显式的 `--unverified-ram`。

### 电脑与输入

| 角色 | 要求 | 状态 |
|---|---|---|
| **构建主机** | Apple 芯片 Mac（M1 及以后），macOS 27.2.1 + **完整 Xcode 27.2**，Homebrew 位于 `/opt/homebrew`，Python 3.11+，约 90 GiB 可用空间；`bash tooling/repro/check-host.sh` 须为 `0 FAIL` | 可用（[SKILL §1.1-1.2](../skills/install-piano-macos/SKILL.zh-CN.md)） |
| Intel Mac / Linux 构建主机 | — | **尚不可用。** `tooling/linux-build/` 中的 Linux 管线只有主机单元测试、没有端到端运行记录；内核与 kext 阶段仍调用 Xcode 工具（`tooling/kernel/build-kernel.py` 第 75-84 行），也没有固件、GPU 组件、用户态和 RAM 镜像阶段 |
| **苹果文件**（自己下载，本项目从不分发） | macOS 27.3（26C5035r）IPSW 成员与 AEA 密钥：`tooling/repro/fetch-ipsw.py`；Kernel Debug Kit 头文件与 `ld-classic`（KDK 需要 Apple 开发者账号） | IPSW 可用；KDK 一项见下文「尚不具备」 |
| **Ubuntu 移植项目的发布**（外部） | [xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) 的 v1.1.0 发布：维护用 RAM 镜像与启动 DTB（`tooling/repro/boot-dtb.py`），以及回到 Android 用的 `piano-switch.py` | 可用（外部项目） |
| **安装主机**（连接平板） | 同一台 Mac：`fastboot`、前台终端（Terminal 中运行，后台进程会因「本地网络」权限丢失 USB 网络）；`~/.config/piano/env` 设置文件（[SKILL §1.4](../skills/install-piano-macos/SKILL.zh-CN.md)） | 可用；Linux 上只有 `fastboot boot`、`ssh` 和串口终端可用，仓库自带的控制台辅助脚本是为 macOS 写的 |

### 会写入什么、绝不写入什么

| 分区 / 区域 | 谁写 | 说明 |
|---|---|---|
| 分区布局、`linux_rootfs`、`linux_data` | 先由 Ubuntu 移植项目的安装器建立 | 它会先做全分区与 GPT 备份；Android 的 `userdata` 被缩小，Android 下次启动时会重新格式化它（设计如此） |
| LUN 0 GPT（新增一个 ESP 分区，从 `linux_rootfs` 末尾切出）、ESP、`boot_a`、根镜像区域、Data 存储区域 | 本项目的 `tooling/persist/maint-session.py`，只在维护 RAM 镜像中用 `dd` 写，写前备份、写后全区回读校验 | 仅限参考设备，见「安装」第 5 步 |
| `xbl`、`abl`、`tz`、`hyp`、`vbmeta`、`dtbo`、`persist`、modem/EFS/校准分区、**任何 `_b` 分区**、`userdata`、`super`、`metadata`、`vendor_boot_a`、`init_boot_a` | **绝不写入** | 也绝不使用 `fastboot flash`/`erase`/`set_active`/`oem` 或 `flash_all_lock`（[SKILL §5.1](../skills/install-piano-macos/SKILL.zh-CN.md)） |

### 先装 Ubuntu 移植项目

解锁、全分区备份、分区布局和本机专属文件，全部来自配套的 Ubuntu 移植项目
[xiaomipad-8pro-mainline](https://github.com/yzddmr6/xiaomipad-8pro-mainline) 的 `docs/INSTALL.en.md`。请先完整走完它。
以下文件请永久保存在平板之外：每个 LUN 的全分区 + GPT 备份；本机自己的 AVB 签名密钥 `boot-signing.pem` 与
`boot-profile.json`；A 槽 Android 启动组（`boot`、`init_boot`、`vendor_boot`）。

然后只读检查本机布局：`python3 -I tooling/repro/unit-profile.py --lun0 "$LUN0_GPT" --lun4 "$LUN4_GPT"`（SKILL §2.5）。

### 本机数据（只来自你自己的设备）

触摸校准、传感器包、扬声器保护参数、蓝牙/Wi-Fi 地址与原厂固件，全部从**你自己的**设备提取（Ubuntu 项目的工具），见
SKILL §2.4。放在 `private/`（git 忽略），绝不贴到 issue。GPU、键盘、触摸 kext 的构建从 `PIANO_GPU_FW`、`PIANO_KEYBOARD_FW`、
`PIANO_TOUCH_FW_DIR` 读取原厂固件，构建前请指向你自己的副本。**本项目不在仓库中分发任何厂商固件。**

### 尚不具备（对新用户）

- **四项构建输入尚未公开**（SKILL「Known gaps」G1-G4）：KDK 头文件与 `ld-classic`，以及四组原生 kext 头文件（后者目前既没有
  公开下载也没有生成脚本）；基础信任包（`K273_BASE_TRUST`）；干净的 Data 种子（`K273_SEED`，开发者的种子含账户数据，永不分发）；
  GPU 驱动输入（Mesa/Turnip、Metal 翻译层、绑定辅助程序、arm64e bridge，[tooling/metal/UPSTREAM](../tooling/metal/UPSTREAM)）。
- **写盘安装：仅两台参考设备已实测，四种存储容量按规则计算**（G6-G8）。布局工具不再写死磁盘容量或某一台设备的原厂 GPT：容量等级是按设备自身
  LUN 0 块数划分的区间，默认分区表（可启动的三系统布局）只由这个数字按等级推算。对以下平板，写入工具仍会**有意拒绝**：缺少设备配置文件、
  原厂 GPT 与其自身记录的哈希不符、或 Android 前缀分区不是原厂布局；日常更新器仍绑定参考设备的 AVB 公钥与安装记录。

  | 存储等级 | Android `userdata` | ESP | macOS 池 | Linux | `shared_data` | 预留尾部 | 布局 |
  |---|---|---|---|---|---|---|---|
  | 128 GB（约 122 GiB） | 16 GiB | 2 GiB | 其余空间，约 88 GiB（80 GiB Data 种子） | — | — | 2 GiB | 仅 Android + macOS |
  | 256 GB（约 245 GiB） | 32 GiB | 2 GiB | 128 GiB | 32 GiB | 约 34 GiB | 2 GiB | 三系统 |
  | 512 GB（约 475 GiB） | 64 GiB | 2 GiB | 128 GiB | 128 GiB | 约 136 GiB | 2 GiB | 三系统 |
  | 1 TB（约 984 GiB） | 128 GiB | 2 GiB | 512 GiB | 128 GiB | 约 197 GiB | 2 GiB | 三系统 |

  **未在真实的 128 / 256 / 512 GB 设备上验证。** 512 GB 与 1 TB 两行是规则对两台参考设备所报告块数给出的结果；从未读取过 128 GB 或 256 GB
  设备，同一标称容量的其他 UFS 颗粒可能报告不同的块数（区间会吸收这种差异，尺寸随之按同一规则移动）。已安装的设备保留各自的分区表：
  1 TB 参考设备在其配置文件中为 Windows 预留 199 GiB，512 GB 设备沿用原有布局、不重新分区。**128 GB 等级只有 Android + macOS**
  （没有 Linux，没有共享卷）：macOS 需要至少 16 GiB 的 Data 池；放不下 Android 的 16 GiB `userdata`、2 GiB ESP、这样的池和 2 GiB
  尾部的设备会被点名拒绝。
- **没有 Linux 构建主机路径**（见上表）。
- **没有「原厂 Android → 直接安装」的公开路径。** 工具中的三系统安装器（`tooling/persist/install-pad2.sh`）只在带有该设备自身
  原厂 GPT 哈希的设备配置文件下运行，没有用户文档，请勿运行。

## 安装

### 1. 获取源码与固定版本的依赖

```sh
git clone https://github.com/lenzhang/UniXNU-xiaomipad8pro.git UniXNU-piano && cd UniXNU-piano
git checkout v0.2.0-dp2
export UNIXNU_RESEARCH="$PWD/out/unixnu-research"   # 在每个用于构建的终端里都保持导出
python3 scripts/fetch-pins.py --dry-run && python3 scripts/fetch-pins.py
bash tooling/repro/check-host.sh                     # 只有 0 FAIL 才继续
```

`UNIXNU_RESEARCH` 未设置时，部分脚本会回落到另一个默认目录（例如 `tooling/firmware/build-fd.sh` 第 17 行），所以请始终导出。

### 2. 获取苹果的文件

```sh
python3 -I tooling/repro/fetch-ipsw.py --dry-run
python3 -I tooling/repro/fetch-ipsw.py --remove-aea      # 只下载需要的成员，逐个比对 tooling/repro/pins.json
python3 -I tooling/repro/boot-dtb.py "$PIANO_V110/release/boot/boot-ram-maintenance.img"
```

（SKILL §2.2-2.3。KDK 头文件与 `ld-classic` 见 [ci.md](ci.md)「Phase 3 standalone kernel build」。）

### 3. 构建（只在 Mac 上，不接触平板）

```sh
bash tooling/repro/fetch-and-build.sh --dry-run                  # 列出全部命令；不下载、不构建、不写入
bash tooling/repro/fetch-and-build.sh host inputs systemos root  # 用你自己的 IPSW 在本地重建根镜像
K273_ROOT_PART=linux_data PIANO_GPU=2 PIANO_RESET_AFTER=900 bash tooling/repro/fetch-and-build.sh kernel fd image
```

之后三项镜像检查（`check-piano-bootargs-kc.py`、`check-ram-window.py`、`verify-ram-images.py`）必须全部返回 0（SKILL §3，
[building.md](building.md)）。缺少「尚不具备」中的四项输入时，脚本会在对应步骤拒绝继续。

### 4. RAM 启动：只读预览，不写磁盘

`fastboot boot` 只把镜像载入内存，**不写任何分区**（SKILL §4）：

1. `python3 tooling/persist/maint-session.py --serial SERIAL abl-check`（只读；SERIAL 取自 `fastboot devices`，也可写入
   `~/.config/piano/env` 的 `PIANO_SERIAL`；没有序列号时真实运行会直接停止）；
2. `python3 tooling/native/usb-console.py --capture 960`（通过 USB 获取内核日志）；
3. `fastboot boot out/ram/boot-piano-macos-ram-A-bundled.img`，对照 SKILL §4 第 3 步检查控制台输出；
4. 可选：`maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`。在参考设备以外的设备上，`map` 会在 GPT 检查处
   **有意停止**。

磁盘上还没有根卷时，启动会停在等待根卷处——这正是第一次 RAM 启动的预期终点。启动异常只需重启：什么都没有写入。

### 5. 写入磁盘

> **尚不可用（参考设备以外的设备）。** 绝不要强行绕过写入工具的拒绝。如果你走到了第 4 步，请提 issue：你的构建产物、RAM
> 验证结果和 Ubuntu 侧的备份包，正是一次安装需要的材料。已有一个只读的本机探测工具，可用你自己设备的数据校验写入计划
> （[persistent-boot.md](persistent-boot.md)「Live-unit probe」），但写入工具尚未接入它。

参考设备上的每次写入都遵守：先 `--dry-run` 并逐行阅读；先备份（三重 SHA-256 校验）；写后丢弃缓存全区回读校验；同一时间只有
一个会话；绝不中断正在进行的写入（SKILL §5.1-5.2，[persistent-boot.md](persistent-boot.md)）。

### 6. 首次启动检查

从磁盘首次启动时：启动守护报告健康、RAM 窗口、Data 存储状态、`sw_vers` 为 27.3 26C5035r、`hw.model` 为 Mac17,11、登录窗口、
触摸、键盘保护套、Wi-Fi、声音、电池、一次冷启动循环（SKILL §6）。

## 升级

- **新用户：** 每个版本都从对应标签重新构建；不存在可下载的二进制升级包。
- **参考设备：** 日常更新只替换 ESP 与 Data 侧的用户态层，上一版 ESP 保留为回退；若用户态层引入了旧 ESP 不信任的新签名，先在
  仍信任新旧两套的 ESP 下恢复旧用户态，再写回旧 ESP（[install-esp-v3.md](install-esp-v3.md)）。所用的维护者工具
  （`tooling/w49-ultimate-installer/`）只为参考设备编写，不是用户安装器。本版的参考构建 `w49-r5u9d` 就是这样装到两台设备上的
  （12-06），平板竖着放时安装器的面板检查也能通过。设备二的扬声器校准文件从它自己的 persist 备份中提取后放进 ESP，不在仓库里。
- 变更记录：[CHANGELOG.md](../CHANGELOG.md)；本版说明：[release-notes/v0.2.0-dp2.md](release-notes/v0.2.0-dp2.md)。

## 恢复

由轻到重（SKILL §5.3，[persistent-boot.md](persistent-boot.md) §7）：

- **备份在哪里：** Ubuntu 安装器做的全分区 + GPT 备份（你自己保存的外置磁盘）；本项目每次写入前的区域备份在
  `PIANO_BACKUP_DIR`；会话状态在 `out/persistent/<serial>/`。
- **无法启动 / 卡死 / 内核崩溃：** 启动守护会在 180 秒内退回 ABL fastboot；或按住电源键 + 音量减 15-20 秒。从 ABL 起任何 RAM
  镜像都能照常启动，RAM 镜像自带的载荷优先于磁盘上的 ESP。
- **安装中断：** 不要重试同一次写入。先进入 fastboot，用 `maint-session.py --serial SERIAL --dry-run maint-boot map maint-exit`
  只读查看当前状态；再用 `maint-session.py rollback boot-a | esp | store | gpt` 从经过校验的备份撤销对应步骤（每次回滚都会回读校验）。
  `maint-session.py` 以退出码 3 停止时表示进入保护状态，先查明状态再继续。
- **回到 Android：** 在 ABL 下，用 Ubuntu 发布包中的 `tools/piano-switch.py` 和**你自己的** `android-set` 把 A 槽 Android 启动组写回
  （[persistent-boot.md](persistent-boot.md) §7 的 Android 一行）。本项目从不触碰 `userdata`、`super`、`metadata`。Android 也是
  macOS 关机充电不可用时的充电途径。
- **多系统切换：** `boot_a` 上的启动选择器在开机时选择系统；切回 Android 用上面的 `piano-switch.py`，切回 macOS 用同一工具写回
  macOS 启动组，然后由 `maint-session.py ... slot-success-crc` 修正槽位标记（persistent-boot.md §7）。
- **恢复出厂：** 在维护镜像中用你自己的全量备份恢复。绝不使用 `flash_all_lock`。

## 已知问题

- 本页「尚不具备」中的各项：四项非公开构建输入、仅参考设备可写盘、没有 Linux 构建主机、没有原厂 Android 直接安装路径。
- 只覆盖 512 GB 与 1 TB 型号、HyperOS OS3.0.303.0（A 槽）；其他地区/固件的 Wi-Fi `board.bin` 不同（G11）。
- 固件（FD）构建不能逐位复现（EDK II 时间戳），请只以哈希标识它（G9）。
- 回到 Android 与维护镜像依赖 Ubuntu 移植项目的 v1.1.0 发布。
- USB 主机还不能用（USB 键盘、鼠标、Hub 枚举失败，正在修）；不支持外接显示器。安装与恢复请用键盘保护套或屏幕软键盘，
  不要依赖 USB 键盘。
- 系统层面的已知问题（蓝牙配对、睡眠、充电、软键盘、红外等）见[发布说明](release-notes/v0.2.0-dp2.md)与 [known-issues.md](known-issues.md)。

**反馈问题：** 用 GitHub 的 issue 表单（构建问题 / 启动报告 / 设备与功能报告），附上发布标签、本页的步骤、完整命令与控制台日志；
发帖前删除序列号、MAC 地址、校准文件、密钥与 Wi-Fi 网络名。
