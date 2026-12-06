# 参与贡献 / Contributing

**中文**

- 先读 [docs/INSTALL.md](docs/INSTALL.md)、[docs/STATUS.zh-CN.md](docs/STATUS.zh-CN.md) 与 [docs/known-issues.md](docs/known-issues.md)。
- 每个改动只做一件事；提交前运行 `python3 scripts/ci/self-tests.py`、`python3 scripts/ci/privacy-scan.py --diff origin/main`
  与 `python3 tooling/ci/check-licences.py`，改了文档再运行 `python3 scripts/ci/test-doc-links.py`。
- 新文件带 SPDX 头（自研代码 `GPL-2.0-or-later`；补丁系列与固件目录按其目录的许可证）；从其他项目引入的代码保留原许可证头，并在
  `NOTICE.md` 与目录的 `UPSTREAM` 文件中写明来源与提交。
- **绝不提交**：苹果软件或由 IPSW 派生的文件、厂商固件、分区或启动镜像、密钥、单机校准数据、序列号、MAC 地址、Wi-Fi 信息、
  本地网络与主机信息、个人路径。
- 驱动改动请先对照参考实现（Linux / Android 的对应代码路径）说明差异；声称「已修复」需附平板上的证据（日志、读数或截图），
  主机测试不算。

**English**

- Read [docs/INSTALL.en.md](docs/INSTALL.en.md), [docs/STATUS.md](docs/STATUS.md) and [docs/known-issues.md](docs/known-issues.md)
  first.
- One topic per change; before sending, run `python3 scripts/ci/self-tests.py`, `python3 scripts/ci/privacy-scan.py --diff
  origin/main` and `python3 tooling/ci/check-licences.py`, plus `python3 scripts/ci/test-doc-links.py` for doc changes.
- New files carry an SPDX header (our code `GPL-2.0-or-later`; patch series and firmware directories follow their directory's
  licence); code taken from other projects keeps its licence header and gets a `NOTICE.md` row and an `UPSTREAM` file with its
  origin and commit.
- **Never commit** Apple software or IPSW-derived files, vendor firmware, partition or boot images, keys, per-unit calibration,
  serial numbers, MAC addresses, Wi-Fi details, local network or host details, or personal paths.
- For driver changes, compare with the reference implementation (the Linux / Android code path) and state the differences; a
  "fixed" claim needs tablet evidence (a log line, a reading or a screenshot), host tests alone do not count.
