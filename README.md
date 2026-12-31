# UniXNU-violin — macOS 27.3 on Xiaomi Pad 7S Pro 12.5 (`violin` / XRING O1)

[![Platform](https://img.shields.io/badge/Device-Xiaomi%20Pad%207S%20Pro%2012.5%20(violin)-orange)]()
[![SoC](https://img.shields.io/badge/SoC-Xiaomi%20XRING%20O1%20(O81A)-blue)]()
[![OS](https://img.shields.io/badge/macOS-27.3%20(26C5035r%20arm64e)-black)]()
[![License](https://img.shields.io/badge/License-BSD--2--Clause--Patent-green)](LICENSE)

小米平板 7S Pro 12.5（代号 **`violin` / `O81A`**，玄戒 **XRING O1** 10 核 3 集群 AMP + **Immortalis-G925 MC16** GPU + 12.5" 3200×2136 144Hz Video-mode LCD）的 **macOS 27.3 (`26C5035r`, arm64e, 16 KiB 页)** UniXNU 设备仓、板级驱动源码、补丁与构建脚本。

> **当前状态：共创开发版（Boot 1 基线）**  
> 本仓为 `violin` 早期实机 bring-up 共创仓库（与同 SoC 已验收仓 [UniXNU-jinghu](https://github.com/ayyy7128/UniXNU-jinghu) / [UniXNU-dijun](https://github.com/ayyy7128/UniXNU-dijun) 保持同构）。  
> **免责声明**：本仓库仅包含开源驱动源码、设备树、补丁与构建脚本，**不包含**任何 Apple 闭源系统文件（IPSW / kernelcache / kext）或小米专有固件（`.bin` / `.wmfw` / `.fw`）。

---

## 硬件适配状态（Boot 1 基线 & 共创清单）

| 模块 | 源码位置 | 当前状态 |
| --- | --- | --- |
| **Project Silicium UEFI 多系统引导** | [Mu-XringO1](https://github.com/ayyy7128/Mu-XringO1) (`Mu-violin-v84-oled-macos.img`) | ✅ 动态适配 8/12/16 GiB RAM 与 256/512/1TB UFS |
| **10 核 SMP / 16 KiB XNU 27.3 内核 / RAMOOPS** | `board.toml`, `dts/violin.dts`, `patches/xnu/` | ✅ Boot 1 构建与自检通过 |
| **UFS 4.1 持久化存储（6 层围栏，零改 GPT）** | `drivers/XringUfs/`, `package/ViolinSourceStorage.cpp` | ✅ 动态匹配 `unixnu` / `linux` 分区 + `SHNGROOT v2` |
| **12.5" Video-mode LCD 显示与背光** | `drivers/ViolinDisplay/ViolinDisplayPerf.cpp`, `package/ViolinSourceStorage.cpp` | ✅ Video-mode LCD 安全路径（不触碰 OLED/DSI-CMD 序列），FB `0x29BFF000` |
| **Immortalis-G925 MC16 GPU (`NativeMaliMetalV2`) & VC9000D** | `drivers/XringMaliCsf/`, `drivers/JinghuVdec/` | ✅ 与 `jinghu`/`dijun` 同构 CSF v13 + TILER_OOM |
| **MT6639 Wi-Fi 7 & 蓝牙 (`UART3 4Mbps`)** | `drivers/JinghuWifi/`, `drivers/JinghuBt/` | ✅ PCIe1 Wi-Fi 7 + UART3 蓝牙 |
| **物理按键 / 双并电池只读遥测 / NPU 遥测** | `drivers/ViolinPower/` | ✅ 只读安全遥测（严禁误写电荷泵） |
| **USB-C Host (xHCI)** | `drivers/ViolinUsb/JinghuUsbXhci.cpp` | 🚧 联调中（GPIO7[14] 供电使能 + 诊断补丁待真机合入） |
| **触控（Novatek NT36536）** | `drivers/ViolinPower/NativeHidInput.cpp`, `drivers/ViolinStubs/ViolinBoardStubs.cpp` | 🚧 **共创重点**：`touch=0` 占位，欢迎合入 NT36536 → macOS HID 驱动 |
| **音频 / 侧边指纹 / 摄像头 / Pogo** | `drivers/ViolinStubs/ViolinBoardStubs.cpp` | 🚧 占位中（按 `violin` 实机 DTS 逐步补齐） |

---

## 构建 `kernel.macho` 与 `kernel.macho.adt`（Linux / WSL2）

### 1. 上游依赖（详见 [`feeds.toml`](feeds.toml) 与 [`unixnu.lock`](unixnu.lock)）
- [UniXNU/UniXNU](https://github.com/UniXNU/UniXNU)（主构建框架与 macOS 27.3 `26C5035r` 交叉工具链）
- [liang1228/UniXNU-xring-o1-common](https://github.com/liang1228/UniXNU-xring-o1-common)（玄戒 O1 公共驱动）
- [liang1228/NativeMaliMetal](https://github.com/liang1228/NativeMaliMetal)（Mali Valhall CSF v13 Metal 栈）

应用 `patches/upstream/*.patch` 与 `patches/xnu/*.patch` 后，使用 `configs/violin_macos_defconfig` 完成基础 XNU 目标树构建。

### 2. 一键增量重编 `kernel.macho`（对应 `tools/build_violin_boot1.sh`）
1. **编译显示 / HID / Wi-Fi / BT / VDEC / USB / 电源板级库**：
   ```bash
   python3 tools/build_violin_legacy_display.py --tree "$TREE"
   ```
2. **编译 UFS 存储 / Mali CSF / Video-mode LCD 帧缓冲核心库**：
   ```bash
   python3 tools/build_violin_source_storage.py --tree "$TREE"
   ```
3. **重链 XNU + 封签 + `unixnu prelink`**：
   - 使用 `.LDFLAGS` 与 `mach.development.bcm2837.linkarchives` 重链 `mach.development.bcm2837.unstripped`（**严禁**用 `ar r` 修改 `mach.development.bcm2837.a`，否则破坏末尾 `lastkerneldataconst.o`）；
   - 同步 `.unstripped -> .unstripped.noctf`（`unixnu prelink` 读取 `.noctf`）；
   - 执行 `./unixnu prelink --device <UniXNU-violin> --os macos-27`；
   - **必须修补内层 Mach-O 头 `@0x8008`**：将 `0x80000002` 改为 `0xC0000002`（避免 `DarwinBoot.efi` 报 `load error`）；
   - 以 `UNIXNU_XNU_ARCH=arm64e` 运行 `seal-source-crypto-kernel.py` 完成最终 POST 封签。
4. **生成 `kernel.macho.adt`**：
   ```bash
   python3 tools/build_violin_adt.py
   ```

### 3. 接入 Novatek NT36536 触摸与 USB 诊断补丁的推荐位置
- **NT36536 触摸驱动**：
  - 在 `drivers/ViolinTouch/` 新增驱动源码（参考 [UniXNU-dijun `DijunSynapticsTouch.cpp`](https://github.com/ayyy7128/UniXNU-dijun/blob/main/drivers/DijunTouch/DijunSynapticsTouch.cpp) 的 `NativeHidInput` 对接方式）；
  - 在 `tools/build_violin_legacy_display.py` 中将其编入 `libNativeLegacyDisplay.late.a`，并移除 `drivers/ViolinStubs/ViolinBoardStubs.cpp` 里对应的触摸弱/空桩符号；
  - `unixnu.toml` 中将 `touch=0` 切为 `touch-hid=1 touch=1`。
- **USB 诊断补丁**：
  - 直接修改 `drivers/ViolinUsb/JinghuUsbXhci.cpp` 并重跑 `tools/build_violin_boot1.sh`。

---

## 硬件安全红线（严格遵守）

1. **严禁跨机型硬拷驱动**：`violin` 为 **Video-mode LCD**（非 OLED），严禁混入 `jinghu`/`dijun` 的 OLED/DSI-CMD 序列、Goodix 7997F / Synaptics S3910P 触摸、CS35L45/CS35L43 盲写或 SC8577/SC8585/NU1652 电荷泵写操作；
2. **PRJ-060 TrustZone 防火墙**：严禁非安全态直访 NPU Secure CRG (`0xE9C64000..0xE9C6FFFF`) 与未上电 SMMUv3；
3. **纯净 OOBE & `scratch-data.img`**：`unixnu.toml` 必须携带 `initrd = "Payloads/scratch-data.img"`（`DBRDISK1` 64 GiB 基底，UUID `79157BD4-6A8C-45D6-A0EB-11FEA89BDE46`），否则 `DarwinBoot` 会报 `Compromised Data`。

---

## 发布与一键部署工具规范（维护者必读）

本仓库发布 GitHub Release 适配包（`O1-macOSPack-violin-27.3_26C5035r-v<版本>.zip`）并接入 **O1 多系统一键部署工具** 时，请严格遵守：
- **[`docs/O1_MACOSPACK_SPEC.md`](docs/O1_MACOSPACK_SPEC.md)**：涵盖零闭源合规红线、`o1_macospack_v1` 目录与 `manifest.json` 模板、`unixnu.toml` 动态 LBA 模板、`o1_oobe_user_seed_v1` 首启用户建号与 FAT32 簇清零擦除协议、`SHNGDATA v1` 升级不覆写保护、`o1_esp_sync_v1` 跨系统固件同步协议，以及 `jinghu v1.0.4` 通用 GPU/AKS 修复同步指引。

---

## 开源协议

本项目采用 **[BSD-2-Clause-Patent](LICENSE)** 协议开源。
