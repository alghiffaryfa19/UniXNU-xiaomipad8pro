<!-- SPDX-License-Identifier: BSD-2-Clause-Patent -->
# 在 x86_64 Linux 上构建（Docker 管线）

本文件给出把 27.3 线（`26C5035r`，`mac17j` 内核集合基座）移植到 x86_64 Linux + Docker 的完整架构，并划清
Phase 1 与 Phase 2 的边界。架构与数值取自 `yzddmr6/onepluspad-2pro-macos`（同一 27.3 线已在 Linux 上构建成功），
按 piano 的路径与输入重新组织；每个移植文件的头部保留其 SPDX 许可证与 `Origin:` 来源，汇总见
[NOTICE](../tooling/linux-build/NOTICE.md)。macOS 主机的现有构建入口见[构建指南](building.md)，本移植不改变它。

## 目标与约束

- 全部编译器在固定容器内运行；平板（XiaomiPad 8 Pro，`piano`）由本仓的 `unixnu.lock` 与
  [输入钉住](../tooling/repro/pins.json) 决定 Apple 成员。Apple 载荷永不随仓：IPSW、KDK 与 Xcode SDK 由用户下载。
- 主机需要 Python 3.12 以上（`tomllib`）、可用的 Docker 守护进程（能以 SYS_ADMIN、SYS_PTRACE、
  `seccomp=unconfined` 启动容器，rootless Docker 与 Podman 可能拒绝）、x86_64 QEMU 与可读写的 `/dev/kvm`、
  静态 busybox、GNU tar、cpio、make、C 编译器与 gcc-13、mtools、`dtc`、libelf 运行库、liblzfse 和 Python
  cryptography 包；构建容器要 8 个 CPU，主机至少 8 核。Ubuntu 24.04 一条命令装齐：
  `sudo apt install git patch tar cpio dpkg make gcc gcc-13 busybox-static qemu-system-x86 mtools dtc libelf1t64 python3-cryptography liblzfse1 docker.io`。
- `tooling/linux-build/preflight.py` 在第一步之前把主机程序、Docker 与容器权限、KVM、磁盘空间、全部 Apple
  输入与 SHA-256 一次查完并全部列出，不逐项失败；`--platform macos` 是 Mac 侧的干查，`--json` 输出机器可读清单。

## 端到端架构

1. **输入**：用户把 Xcode `.xip`、KDK `.dmg` 与 26C5035r IPSW 成员放进输入目录；锁文件
   [pins/linux-build.lock.toml](../pins/linux-build.lock.toml) 记下非 Apple 外部件（构建器、Darling、rcodesign、
   kit 基础镜像、dtc 等）与 Apple 输入的期望摘要。
2. **preflight**：全量检查一次列出所有问题（见上）。
3. **SDK 提取**：`tooling/linux-build/apple-sdk` 在 Linux 上读 `.xip`（xar → pbzx → cpio 并行解压），只留
   `iPhoneOS26.5.sdk` 与 `MacOSX26.1.sdk`，按 `SDKSettings.json` 的 SHA-256 与锁一致才装入，其余报告后丢弃。
   不需要 macOS `xip`。
4. **AEA 解密**：`tooling/linux-build/apple_aea.py` 在任何主机上解密官方 IPSW 的 Apple 加密归档（profile 1，
   FCS 密钥经 HPKE 解包，LZFSE 段由 liblzfse 解码，每段先认证再使用）；同一模块用 `dmg` 子命令读取 UDIF 尾部
   检查 KDK `.dmg`，不需要 macOS `hdiutil`/`xip`/`aa`。
5. **Apple 链接器**：`tooling/linux-build/darwin_ld.py` 从固定的 Command Line Tools `.pkg`（同样的
   xar/pbzx/cpio 层次，无 macOS `pkgutil`）取出 `ld-classic` 与其库；Phase 2 的 `linker()` 让它在 Darling
   的 Docker 容器里运行，Linux 交叉编译器通过本地链接请求套接字调用它（容器具 SYS_ADMIN、SYS_PTRACE）。
6. **XNU**：`xnu-12377.121.6`（[内核钉住](../tooling/kernel/xnu.json)）在 Docker LLVM21 kit 容器（固定 Ubuntu
   26.04 快照 + llvm-21/clang-21/lld-21）里用 Apple clang 交叉编译；已验证的输入组合为 iPhoneOS 26.5 SDK、
   macOS 26.1 SDK 与 KDK 26.5.2（build 25F84）头文件。
7. **原生 kext**：[原生 kext 清单](../configs/k27-native-kexts.txt) 列 28 项，默认集合链接其中 27 项；全部源码在
   `package/` 下，编译规则与 macOS 线一致。
8. **内核集合重链**：按 `mac17j` 基座 `26C5035r` 的段地址重链（[集合构建器](../tooling/kc/build-kc-k27.sh) 的
   段布局与 `__LINKEDIT` 压实规则）。
9. **ADT**：`dts/piano.dts` 与 IPSW 的 `DeviceTree.k114cap.im4p`；面板变体（BOE 与 CSOT，由 GPIO100 面板 ID
   区分，NT36532E 触控固件分厂商）在生成时选择。
10. **单池 APFS**：root 镜像为 SHNGROOT 清单加 OS 与 SystemOS 两个窗口（[root 镜像](../tooling/k273/make-root-image.sh)），
    Data 卷为压紧种子，启动时由 `NativeUfs`/`NativeRamBlock` 覆盖层展开。APFS 读写在一次性 x86_64 QEMU/KVM
    辅助 Linux 虚拟机内对本地镜像执行（锁定内核头 + gcc-13 编译 APFS 模块）。
11. **信任缓存**：[信任包](../tooling/k273/make-trust.py) = 本仓自有模块 + 27.3 IPSW 的 static、System、App 三个
    IM4P 信任缓存，DarwinBoot 以 `kernel.macho.trustcache` 边车消费它。Phase 2 对最终镜像做全 Mach-O 扫描
    （`tooling/linux-build/macho_inventory.c`，静态二进制在容器内编译），`tooling/linux-build/trust_gate.py`
    验证覆盖：每个可签名切片的 CDHash 必须在包内；GPU 着色器、启动内核镜像与未被选择的无签名 x86 FAT 切片
    单列记录，任何无签名 ARM64 用户程序都会使门失败。
12. **镜像**：RAM 镜像与 ESP 载荷封装后用[镜像校验](../tooling/bootimg/verify-ram-images.py) 离线核对（保持
    250,000,000 字节镜像上限）。

## Phase 1 与 Phase 2 的分界

**Phase 1（本分支已可运行）**：输入、preflight、SDK 提取、AEA 解密与 KDK 检查、信任缓存门与 Mach-O 扫描器、
Darling 链接封装（`.pkg` 提取可主机测试）与锁文件。全部有主机单元测试，不需要 Docker 镜像，不碰平板。

**Phase 2（交接，见下节）**：Docker LLVM21 的 XNU + kext 构建器、APFS 的 QEMU 辅助虚拟机集成、`mac17j` KC
重链、rcodesign 封装签名、最终镜像全扫描与信任缓存生成、`verify-ram-images.py` 对接。

## 输入（用户自备，不随仓）

| 输入目录内的路径 | 来源与用途 |
| --- | --- |
| `iPhoneOS26.5.sdk/` | Xcode 26.5 的 iPhoneOS SDK；用 `apple-sdk` 从 `.xip` 在 Linux 上提取。供 XNU 使用。 |
| `MacOSX26.1.sdk/` | Xcode 26.1 的 macOS SDK；同样用 `apple-sdk` 提取。供内核扩展与桌面程序使用。 |
| `Kernel_Debug_Kit_26.5.2_build_25F84.dmg` | Apple Developer Downloads 的同版 KDK（需登录），`.dmg` 原样放置；构建在 Linux 上直接核对 SHA-256 并提取头文件子集。 |
| `apple/26C5035r/kernelcache.release.mac17j` | 27.3 内核集合基座（[成员摘要](../tooling/repro/pins.json)），从 26C5035r IPSW 取得；加密成员用 `apple_aea.py` 解密。 |
| `apple/26C5035r/DeviceTree.k114cap.im4p` | piano 的 Apple 设备树（身份 `k114cap`），从同版 IPSW 取得。 |
| `CLTools-052-59890.pkg` | 可选。固定的 Apple Command Line Tools 软件包：`ld-classic` 与 kext 运行库从中提取。 |
| 信任基础包与 Data 种子 | 私有本机输入（27.0.1 基础信任包与已装系统的 Data 现状），preflight 用 `--trust-bundle` 与 `--data-seed` 指明。 |

## Phase 1 工具与用法

```sh
python3 tooling/linux-build/preflight.py --inputs /path/to/inputs --output /path/to/build --dry-run
tooling/linux-build/apple-sdk --inputs /path/to/inputs Xcode_26.5.xip Xcode_26.1.xip
python3 tooling/linux-build/apple_aea.py metadata FILE.aea
python3 tooling/linux-build/apple_aea.py dmg Kernel_Debug_Kit_26.5.2_build_25F84.dmg
python3 tooling/linux-build/apple_aea.py decrypt SRC TARGET [--fcs-pem FILE]
python3 tooling/linux-build/trust_gate.py --inventory inventory.json --bundle kernel.macho.trustcache
python3 tooling/linux-build/darwin_ld.py extract CLTools-052-59890.pkg
```

## 验证（主机单元测试）

```sh
python3 -m unittest tooling/linux-build/tests/test_linux_build_phase1.py -v
python3 scripts/ci/privacy-scan.py --diff claude/zz-c175-merge
python3 scripts/ci/test-doc-links.py
```

`scripts/ci/self-tests.py` 会把 `tooling/linux-build/tests/` 里的 `test_*.py` 收进独立运行；测试不需要
cryptography、不需要 Docker、不碰平板。

## Phase 2 交接

1. `tooling/linux-build/Dockerfile`：以锁文件 `[kit]` 的 Ubuntu 26.04 摘要为基础镜像，按固定快照装
   llvm-21/clang-21/lld-21 等（对齐 macOS-DroidVM 的 `configs/env.lock.json`）；镜像 tag 后缀必须是本文件
   SHA-256 的前 16 位十六进制，preflight 已内置该检查（文件存在即生效）。
2. Darling：锁文件 `[darling]` 的 deb 集合装入 Apple clang 容器镜像；`darwin_ld.linker()` 套接字封装直接可用。
3. XNU 与 kext 在容器内用两套 SDK 与 KDK 头编译；`mac17j` 段地址表沿用参考实现（参考仓的 `[mac17j_segments]`），
   与 [集合构建器](../tooling/kc/build-kc-k27.sh) 的布局校验对接。
4. ADT：生成 `k114cap` 设备树与 BOE/CSOT 面板变体；rcodesign（锁文件 `[signer]`）做 bundle 签名。
5. APFS：QEMU/KVM 辅助虚拟机 + 锁定内核头 + gcc-13 模块；`macho_inventory.c` 在容器内以 `-static` 编译，
   对最终 root 与 Data 镜像做只读全扫描，`trust_gate.make_trust()` 生成自有模块并前置到基础包。
6. 镜像：封装 RAM 镜像与 ESP 载荷；`verify-ram-images.py` 与 `test-privacy-scan.py` 一并回归。

## English summary

**Goal.** Port the proven x86_64-Linux + Docker build of the same macOS 27.3 (`26C5035r`, `mac17j` kernel-collection
base) line from `yzddmr6/onepluspad-2pro-macos` to piano, with per-file SPDX and `Origin:` attribution.

**Phase 1 (this branch, runnable and host-tested).** `pins/linux-build.lock.toml` pins the non-Apple externals
(macOS-DroidVM builder commit, the LLVM 21 kit image base digest and snapshot, Darling debs, rcodesign, rustup,
dtc/libfdt) and the digests of the user-supplied Apple inputs (KDK 26.5.2 build 25F84, iPhoneOS 26.5 and macOS
26.1 SDK settings, CLTools package, the `mac17j`/`vma2` kernel-collection members, `k114cap` device tree) —
no Apple payload is ever vendored. `tooling/linux-build/preflight.py` checks host programs, Docker and the
linker container's privileges, KVM, disk space and every Apple input in one pass, listing all problems at once
(`--platform linux|macos`, `--json`, `--dry-run`). `apple-sdk` extracts the pinned SDKs from Xcode `.xip` files
on Linux (xar → pbzx → cpio, no macOS `xip`); `apple_aea.py` decrypts Apple Encrypted Archives (profile 1, FCS
key over HPKE, authenticated LZFSE segments) and inspects a UDIF `.dmg` KDK without macOS `hdiutil`/`xip`/`aa`;
`darwin_ld.py` extracts `ld-classic` from the pinned Command-Line-Tools `.pkg` and wraps the Phase 2
Darling-in-Docker linker over a Unix socket; `trust_gate.py` validates a Mach-O inventory against the piano
trust bundle (`make_trust` adds the own module; coverage fails on any unsigned ARM64 userspace slice, GPU
shaders, boot kernels and unselected x86 FAT slices are recorded separately). Host unit tests:
`tooling/linux-build/tests/test_linux_build_phase1.py`.

**Phase 2 handoff.** Docker LLVM21 XNU + kext builder (kit base digest + snapshot from `[kit]`; image tag suffix
equals the first 16 hex digits of the Dockerfile SHA-256), `mac17j` kernel-collection relink, ADT generation for
`k114cap` with BOE/CSOT panel variants, rcodesign bundle signing, a QEMU/KVM APFS helper VM (pinned kernel
headers, gcc-13 module) that populates the single-pool root image (SHNGROOT manifest plus OS and SystemOS
windows) and the Data seed, a full Mach-O scan (`macho_inventory.c`, static, in-container) whose coverage is
gated by `trust_gate.py`, and `verify-ram-images.py` for the final RAM/ESP images.
