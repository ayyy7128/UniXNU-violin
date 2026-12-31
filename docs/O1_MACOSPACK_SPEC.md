# UniXNU-violin 发布与 O1 多系统部署工具适配规范

> 面向 `UniXNU-violin` 维护者与共创协作者：本规范对齐 **O1 多系统一键部署工具（`o1_macospack_v1`）**、**UniXNU 上游自动收录机制**，以及同 SoC 已验收仓（`UniXNU-jinghu` v1.0.4 / `UniXNU-dijun`）的统一交付协议。按本规范打包的 Release 可被一键工具直接识别、自动下载、一键全新装机与保留数据原地升级。

---

## 1. 零闭源与安全红线（一票否决）

发布任何 Git 提交或 GitHub Release 资产前，必须确保满足以下全部要求：

1. **零 Apple 闭源系统文件**：严禁在仓库或 Release ZIP 内包含官方 `UniversalMac_*.ipsw`、DMG、原始 `kernelcache`、签名 kext 或 `SHNGROOT` 系统镜像（由用户在部署工具中自行导入官方 IPSW）。
2. **零小米专有固件二进制**：严禁打入 `mali_csffw.bin`、`WIFI_MT6639_*`、`BT_RAM_CODE_MT6639_*`、指纹 TA（`.ta`）、`libgf_hal.so`、ISP 固件或出厂校准数据。全部专有固件必须通过 `manifest.json` 的 `device_firmware` 字段声明，由部署工具从用户本机 Android 只读提取。
3. **零硬编码账号、密码与绕过文件**：
   - 公开 Release 内的 `scratch-data.img` 必须保持 **100% 纯净无账号**；
   - 严禁在包内或 `system_overlay` 中出现 `.AppleSetupDone`、`com.apple.SetupAssistant.managed.plist`、`kcpassword`、`autoLoginUser`、预置用户 plist（如 `unixnu.plist`）或个人设备序列号。
4. **严禁跨机型硬件盲写**：`violin` 为 **Video-mode LCD**，严禁混入 `jinghu`/`dijun` 的 OLED/DSI-CMD 序列、非 `violin` 触控驱动、功放寄存器盲写或电荷泵（SC8510/SC8577/SC8585/NU1652）写操作。
5. **严禁在包内包含 `storufs.sys` 或写死 LBA**：`unixnu.toml` 必须使用模板占位符，由部署工具按用户手机/平板实测 GPT 分区动态渲染。

---

## 2. Release 资产命名与目录结构（`o1_macospack_v1`）

### 2.1 GitHub Release 资产命名
每次发布至少上传以下两个文件：
- `O1-macOSPack-violin-27.3_26C5035r-v<主.次.修>.zip`（标准 ZIP，根目录或唯一一级子目录下含 `manifest.json`）
- `SHA256SUMS.txt`（ZIP 文件的 SHA-256 校验值）

### 2.2 ZIP 包内目录结构
```text
O1-macOSPack-violin-27.3_26C5035r-v1.0.0.zip
├── manifest.json                              # 必须：o1_macospack_v1 清单
├── SHA256SUMS.txt                             # 必须：恰好登记包内除自身外所有文件（<64位小写hex>  <相对路径>）
├── esp/EFI/UniXNU/
│   ├── unixnu.toml                            # 必须：LF 换行模板，严禁 CRLF 与硬编码 LBA
│   └── Payloads/
│       ├── kernel.macho                       # 必须：内层 @0x8008=0xC0000002 且 arm64e POST 封签
│       ├── kernel.macho.adt                   # 必须：violin 专用 ADT（无个人序列号）
│       ├── kernel.macho.gpuaddon              # 必须：含 NativeMaliMetalV2、apfs_boot_util、系统守护/脚本
│       ├── kernel.macho.trustcache            # 必须：覆盖包内全部自编译 Mach-O 的 CDHash
│       ├── root-policies.bin                  # 必须：策略文件
│       └── scratch-data.img                   # 强烈推荐：纯净 64 GiB DBRDISK1 基底（UUID 79157BD4-6A8C-45D6-A0EB-11FEA89BDE46）
└── system_overlay/                            # 可选：首次部署或升级同步的系统组件（严禁含账号/OOBE 绕过文件）
    ├── Library/LaunchDaemons/org.unixnu.securetoken-disable.plist
    ├── Library/LaunchDaemons/org.unixnu.violin-od-health.plist
    └── Library/PrivilegedHelperTools/
        ├── macos-local-user.sh
        ├── org.unixnu.violin-od-health.sh
        └── org.unixnu.violin-esp-bootstrap.pl
```

### 2.3 `unixnu.toml` 模板要求
- 必须为 **LF** 换行；
- `[storage]` 节必须使用以下占位符：
  ```toml
  [storage]
  partition = "{{PARTITION}}"
  first_lba = {{FIRST_LBA}}
  last_lba = {{LAST_LBA}}
  lba_bytes = {{LBA_BYTES}}
  ```
- 默认引导项 `id = "xnu"`：
  - 必须包含 `path = "Payloads/kernel.macho"` 与 `initrd = "Payloads/scratch-data.img"`（否则 `DarwinBoot` 报 `Compromised Data`）；
  - 正式发布版默认项**不要**带 `serial=3`（保留在 `id = "safe"` 调试项即可），且**严禁**带 `data-reset=1`；
- 独立提供 `id = "install"`（带 `data-reset=1`）、`id = "safe"`（带 `serial=3`）、`id = "reset"` 与 `id = "shutdown"`。

---

## 3. `manifest.json` 规范模板（`violin`）

```json
{
  "schema": "o1_macospack_v1",
  "device": "violin",
  "os_build": "27.3_26C5035r",
  "version": "1.0.0",
  "shngroot_slot_mib": 20480,
  "esp": {
    "unixnu_toml": "esp/EFI/UniXNU/unixnu.toml",
    "payloads": {
      "kernel.macho": "esp/EFI/UniXNU/Payloads/kernel.macho",
      "kernel.macho.adt": "esp/EFI/UniXNU/Payloads/kernel.macho.adt",
      "kernel.macho.gpuaddon": "esp/EFI/UniXNU/Payloads/kernel.macho.gpuaddon",
      "kernel.macho.trustcache": "esp/EFI/UniXNU/Payloads/kernel.macho.trustcache",
      "root-policies.bin": "esp/EFI/UniXNU/Payloads/root-policies.bin",
      "scratch-data.img": "esp/EFI/UniXNU/Payloads/scratch-data.img"
    }
  },
  "device_firmware": [
    {
      "id": "mali_csffw",
      "android_src": "/vendor/firmware/mali_csffw.bin",
      "esp_dest": "EFI/UniXNU/Firmware/mali_csffw.bin",
      "devices": ["violin"],
      "optional": false
    },
    {
      "id": "mt6639_wifi_patch",
      "android_src": "/vendor/firmware/WIFI_MT6639_PATCH_MCU_x12_dx3_1_hdr.bin",
      "esp_dest": "EFI/UniXNU/Firmware/WIFI_MT6639_PATCH_MCU_x12_dx3_1_hdr.bin",
      "devices": ["violin"],
      "optional": false
    },
    {
      "id": "mt6639_wifi_ram",
      "android_src": "/vendor/firmware/WIFI_RAM_CODE_MT6639_x12_dx3_1.bin",
      "esp_dest": "EFI/UniXNU/Firmware/WIFI_RAM_CODE_MT6639_x12_dx3_1.bin",
      "devices": ["violin"],
      "optional": false
    },
    {
      "id": "mt6639_bt_ram",
      "android_src": "/vendor/firmware/BT_RAM_CODE_MT6639_x12_dx3_1_hdr.bin",
      "esp_dest": "EFI/UniXNU/Firmware/BT_RAM_CODE_MT6639_x12_dx3_1_hdr.bin",
      "devices": ["violin"],
      "optional": false
    }
  ],
  "system_overlay": [
    {
      "src": "system_overlay/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist",
      "dest": "/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist",
      "devices": ["violin"]
    },
    {
      "src": "system_overlay/Library/PrivilegedHelperTools/macos-local-user.sh",
      "dest": "/Library/PrivilegedHelperTools/macos-local-user.sh",
      "devices": ["violin"]
    }
  ]
}
```

### `device_firmware` 白名单与扩展能力
- **允许的只读源路径前缀**：`/vendor/firmware/`、`/odm/firmware/`、`/mnt/vendor/nvdata/`、`/mnt/vendor/persist/`、`/system/vendor/firmware/`、`/odm/mitee/ta/`、`/vendor/mitee/ta/`、`/odm/lib64/`。
- **允许的 ESP 目标路径前缀**：仅限 `EFI/UniXNU/Firmware/`。
- **后续接入指纹 TA / 出厂校准时**：
  - 支持 `android_globs` 匹配机型 TA（如 `/odm/mitee/ta/<uuid>*.ta` → `EFI/UniXNU/Firmware/gf_ta.ta`）；
  - 支持 `"android_dir_jffs": "/mnt/vendor/persist/data/"` 将目录内常规文件打包为 `JFFS v1`（`magic=0x5346464A`）写入 ESP，由 macOS 首启守护导入并在核验后清理 ESP。

---

## 4. 首启用户账号协议（`o1_oobe_user_seed_v1`）与 SecureToken 说明

### 4.1 为什么不能仅依赖 macOS 27.3 原生 OOBE 建号
在无硬件 SEP / `AppleEffaceableStorage` 卷密钥袋的 UniXNU macOS 27.3 环境中，若用户记录未预先标记 `;DisabledTags;SecureToken`，`opendirectoryd` 在首次设置密码时会尝试签发 APFS SecureToken（`APFSVolumeSetUnlockRecord`），因无硬件卷密钥袋返回 `EILSEQ`，导致 `opendirectoryd` 丢弃整次密码写入（用户 plist 缺少 `ShadowHashData`，表现为 OOBE 卡顿且锁屏输对密码一直摇头）。

### 4.2 统一合规方案（对齐 `UniXNU` PR #429 与 `jinghu v1.0.4`）
1. **公开包 100% 纯净**：`scratch-data.img` 不含任何账号、密码或 `.AppleSetupDone`。
2. **部署工具本地一次性种子（仅全新装机）**：用户在 O1 部署工具中现填自己的用户名/密码，工具在设备 ESP 写入一次性文件 `EFI/UniXNU/Payloads/oobe-user-seed.json`（**保留数据升级严禁写入**）：
   ```json
   {
     "schema": "o1_oobe_user_seed_v1",
     "username": "user_chosen_name",
     "realname": "User Display Name",
     "password_b64": "<UTF-8 密码的 Base64>",
     "uid": 501,
     "admin": true,
     "skip_setup_assistant": true,
     "language": "zh-Hans",
     "locale": "zh_CN",
     "timezone": "Asia/Shanghai"
   }
   ```
3. **macOS 首启自动建号并彻底擦除种子**：
   - 参考 `UniXNU-jinghu` 的 `scripts/od/org.unixnu.jinghu-esp-bootstrap.pl`（将机型锁与日志名改为 `violin` / `o81a`）：
     1. 等待 `opendirectoryd` 就绪，调用苹果原生签名 `/usr/bin/dscl` 创建用户并**在设密码前**写入 `;DisabledTags;SecureToken`；
     2. 通过 `POSIX::setsid()` + stdin 管道设密码（严禁出现在进程 `argv` 中），再以 `dscl . -authonly` + `;ShadowHash;` 双重校验；
     3. 初始化主目录、管理员组、`.skipbuddy`、`SkipSetupItems` 与 `.AppleSetupDone`；
     4. **将 `oobe-user-seed.json` 在 4096B FAT32 ESP 占用的全部数据簇写零覆写后再释放簇链并删除目录项**（同时校验 `FAT1 == FAT2`），绝不残留凭据；
     5. 切换 `loginwindow` 至登录界面，用户输入自己设定的密码直进桌面。
4. **必须内置的两项 UniXNU 上游组件**：
   - `/Library/LaunchDaemons/org.unixnu.securetoken-disable.plist`：防止系统为新账户误发 SecureToken；
   - `/Library/PrivilegedHelperTools/macos-local-user.sh`（软链至 `/usr/local/bin/macos-local-user.sh`）：源自 `UniXNU` PR #429，方便用户在桌面内命令行安全改密或新增本地管理员账户。

---

## 5. `SHNGDATA v1` 持久化与升级保护红线

1. **全新装机**：部署工具推送 `scratch-data.img` 后，自动在 `slot_bytes + 4 MiB` 写入匹配该 `scratch-data.img` 的 `SHNGDATA v1` 头部（含 `seed_hash`）并清零存在位图，首启默认第 1 项即自动 `Resumed` 持久化。
2. **保留数据升级**：升级新版本适配包时，若 ESP 已存在 `scratch-data.img`，**严禁覆写**（否则 `seedHash` 变化导致已有 `SHNGDATA` 数据卷失效）；仅更新 `kernel.macho*`、`root-policies.bin` 与 `unixnu.toml`。
3. **跨系统固件同步（`o1_esp_sync_v1`）**：如需从 Windows (WoA) 或 Android 向 macOS 回写新固件/校准，可将文件暂存到 `EFI/UniXNU/Firmware/` 并附 `EFI/UniXNU/Firmware/sync_manifest.json`（`schema: "o1_esp_sync_v1"`），切回 macOS 后由 `esp-bootstrap` 自动校验导入并清理 ESP，严禁删除 `kernel.macho*`、`unixnu.toml`、`root-policies.bin`、`mali_csffw.bin`、`WIFI_MT6639_*`、`BT_RAM_CODE_MT6639_*`。

---

## 6. 建议优先同步的 `jinghu v1.0.4` 通用修复

在 `violin` 完成触摸/USB 联调进入桌面阶段前，建议直接合入以下两项已实机验证的玄戒 O1 通用补丁（均可在 `UniXNU-jinghu/patches/upstream/` 获取）：
1. **`NativeMaliMetal` 堆分配器防 OOM 修复**：将 `NmMaliHeap` 单调 bump 分配器替换为 best-fit 合并空闲链表并实现 `makeAliasable` / `NMV2Heap::setPurgeableState:`，避免 OOBE / `WindowServer` 触发 6.5 GiB wired 内存 OOM 假死；
2. **`AppleKeyStoreState` ACM 解包修复**：在 `kSelChangeSecret` (`sel=15`) 与 `kSelUnlockDevice` (`sel=9`) 中接入 `unwrapAcmSecretInPlace()`（fail-closed），修复系统设置密码弹窗校验链路。

---

## 7. 打包、校验与上游收录检查清单

1. **生成并校验适配包**（使用 `o1_multiboot_deployer` 仓库中的打包脚本）：
   ```powershell
   python scripts/make_pack.py --device violin ./staging/O1-macOSPack-violin-27.3_26C5035r-v1.0.0 ./dist/O1-macOSPack-violin-27.3_26C5035r-v1.0.0.zip
   ```
   确保 `check_macospack()` 与 `render_unixnu_toml()`（全新装机 + 保留数据升级）全部 100% 通过。
2. **校验 `UniXNU` 上游收录记录**：
   - 保持仓库公开且具备 GitHub Topic **`unixnu`**；
   - 每次硬件状态变化后更新根目录 [`porting.toml`](../porting.toml) 与 [`board.toml`](../board.toml)，并运行上游 `scripts/porting-record.py check` 确认 13 个领域零报错。
3. **发布 GitHub Release**：
   - Tag 推荐 `v1.0.0`、`v1.0.1` 等语义化版本，附带 `O1-macOSPack-violin-27.3_26C5035r-v<版本>.zip` 与 `SHA256SUMS.txt`；
   - 在 Release Notes 明确标注配合的 `Mu-XringO1` UEFI 版本、新增修复与当前已知问题（Known Issues）。
