# 构建身份与更正（v0.2.0-dp2）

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
