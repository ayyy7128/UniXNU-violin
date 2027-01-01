# O81A · NT36536 实验性触摸

仅适用于小米平板 7S Pro（`violin`，O81A，TM00 级联屏）和 Boot 1 的 macOS 27.3 `26C5035r`。默认构建沿用触摸占位。启用后以独立 HID 设备发送绝对鼠标报告，单指点按、按住拖移，两指纵向滚动。单指滑动可能拖动窗口。未实现原生触控板手势、缩放或手写笔。

## 编译与启用

使用[原板级库入口](../../tools/build_violin_legacy_display.py)，无需叠加旧补丁。准备已能构建 Boot 1 的 arm64e、16 KiB XNU 树，含编译命令记录、`refer/IOHIDFamily`（2238.120.5）及 `build/storage-abi/include`。保留原有 ABI 校验、`xcrun` 和晚注册流程。

- `SHENG` 指向 [UniXNU-sheng 57c10652](https://github.com/UniXNU/UniXNU-sheng/tree/57c106525f340cb869d4f6f98501bc7a1fcbc054)，需要 `package/HidInputProbe.cpp` 和配套的 `scripts/hid-device-26C5035r.json`。
- `COMMON` 指向 [feeds.toml](../../feeds.toml) 锁定的 [O1 公共仓 42939304](https://github.com/liang1228/UniXNU-xring-o1-common/tree/42939304126d8d211d0a5f234c2f0ec7cd6487be/drivers/XringSpi)，使用 `XringSpi9Core.h` 和 `XringFfaCore.h`。
- `NT36536_FW` 指向本地有权使用的 [TM00 v17 原厂文件](https://github.com/liang1228/UniXNU-violin/blob/6e95d7ef65b94eafc73de939658cbe4861f34f36/proprietary-files.txt) `novatek_nt36536_violin_fw_tm00.bin`。要求 253952 字节、SHA-256 `3effd0693bcd0277940e1b468b98feebffc2e03501d06eb26902d9fd1831185c`。缺件或不匹配即停止。固件、嵌入固件的对象、库和内核请留在本地。

先将上面三个变量设为本机路径并导出。在本仓根目录选择以下一种方式。传入固件选项时使用本仓源码。

```sh
export NT36536_FW="${NT36536_FW:?set firmware path}" SHENG="${SHENG:?set sheng root}" COMMON="${COMMON:?set common root}"

# 推荐：已有完整 Boot 1 树，重编显示与输入库，复用已有存储库并重链。
bash tools/build_violin_boot1.sh --touch-relink "$TREE"
```

如果使用原作者工作目录且需要完整 Boot 1 流程，可改为运行 `bash tools/build_violin_boot1.sh`。如只需板级库，单独运行以下代码。

```sh
export UNIXNU_IOS_VERSION=27.0 UNIXNU_XNU_ARCH=arm64e
python3 tools/build_violin_legacy_display.py --tree "$TREE" \
  --sheng "$SHENG" --common "$COMMON" --nt36536-fw "$NT36536_FW"
```

`--touch-relink` 需要已准备的 `TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837`、`.LDFLAGS`、核心归档、`mach.development.bcm2837.linkarchives` 和 `TREE/build/violin-source-storage/libViolinSourceStorage.a`。重链会更新该树的 `mach.development.bcm2837.unstripped`，随后退出，不执行预链接或打包。继续使用本仓根说明第 3 步中重链之后的流程。完整一键流程的其他阶段仍沿用上游固定路径，换目录时不要直接运行。

换目录时可按需覆盖原脚本的构建路径。`VIOLIN_HID_SDK` 和 `VIOLIN_MAC_SDK` 指向有 Kernel.framework 头的 SDK 根，`LLVM_OBJCOPY` 指向支持 Mach-O 的 llvm-objcopy 20。整库原有输入可通过 `VIOLIN_IONET`（IONetworkingFamily-188 根）、`VIOLIN_IRIS_KERNEL`（QcomIris 的 kernel 目录）、`VIOLIN_WOA_DRIVERS`（[WoA 的 drivers 目录](https://github.com/ayyy7128/O1-WoA-Drivers/tree/b3fec281e2fbdb24ae8d24b7b5734ba7933235fc/drivers)）、`VIOLIN_MT6639_FW`（原有三份固件所在目录）指定。

触摸模式下，重链前要求 `.linkarchives` 对本树的 `build/native-legacy-display/libNativeLegacyDisplay.late.a` 和上述存储库各有唯一的 `-Wl,-force_load,<绝对路径>`。显示库必须各含一个 `ViolinTouchDriver.o`、`Nvt36536FwBlob.o` 和 `NativeHidInput.late.o`。构建报告的 `touch_sha256` 记录输入摘要。不要在中间用旧脚本重建显示库。

在使用新内核的 `unixnu.toml` 条目中保留 `offline-hid-input=1 offline-hid-home=1`，替换原 `touch=0` 为 `touch=1 touch-hid=1`，不要重复键。默认 `touch-split=1 touch-orient=4 violin-multi=0 violin-scroll=1`。两指需在约 40 ms 内先后落下并同向滑动，已开始的单指拖动不会转为滚动。`violin-scroll=0` 可取消手势判定等待。另有 `violin-multi=1` 原始数字化仪模式，未验证桌面可用性。回退时还原 `touch=0` 并移除 `touch-hid=1`，用 `unset NT36536_FW` 后执行原有无参流程，或在只编库时省略固件参数并指定 `--device "$PWD"`，可恢复占位构建。

## 验证

用合成帧运行以下主机测试，无需系统、固件和设备。

```sh
t=drivers/ViolinTouch
out=$(mktemp -d)
c++ -std=c++17 -O2 -Wall -Wextra -Werror -I"$t" "$t/Test/test_touch.cpp" -o "$out/test_touch"
"$out/test_touch"
```

覆盖板型、分频、坏帧、重复与计数回绕、行列共模偏移、点击、拖移、滚轮、松手、重试、超时和队列溢出。控制器需连续取得两个不同的有效扫描才开始送入解码，校准前 8 帧请勿触碰。HID 收到新帧时唤醒工作循环，丢帧或 120 ms 无更新时尝试释放。

历史整合版在一台 16 GiB O81A 上观察到基本触控和双指滚动。此独立改动仍需完整构建和真机复测。请分别检查四角定位、快速轻点、长按拖动后抬手、双指滑动后单指不误点、离手后无漂移，以及原按键。休眠唤醒和长时间稳定性未确认。

## 来源与许可

感谢 **ayyya / ayyy7128**、XRING O1 WoA Contributors、liang1228、UniXNU 和 sheng 维护者。

- [liang1228 的同板驱动与协议](https://github.com/liang1228/UniXNU-violin/tree/6e95d7ef65b94eafc73de939658cbe4861f34f36/drivers/ViolinTouch)提供 SPI9、控制器识别和下载流程。本版调整采样、突发读取、命令等待和 THP 帧检查。板级外壳见 [BSD-2-Clause-Patent](LICENSE.violin)，协议核心及帧解析见 [Apache-2.0](LICENSE.Apache-2.0)。
- [WoA 同板解码](https://github.com/ayyy7128/O1-WoA-Drivers/blob/4cb5fbbf5959c1f16a03f2110b70678ff5390667/drivers/touch/novatek_nt36536_violin/o1touch.c#L773-L997)保留 [MIT 声明](WoAThp.inc)，加入行列中位数校正。共模处理思路参考 [piano](https://github.com/mccding/Snapdragon8Elite-Hackintosh/tree/0a94df8b80e8)，扫描字段对照 [MiCode O81A](https://github.com/MiCode/Xiaomi_Kernel_OpenSource/blob/99a9aff00a2856f065954672660bd0fe0ad0a064/xiaomi-modules/touch_driver/o81a/nt36xxx.c#L2687-L2725)。
- [jinghu HID](https://github.com/ayyy7128/UniXNU-jinghu/blob/f9be44617367833b23cf505d06498d66ef479158/drivers/JinghuPower/NativeHidInput.cpp) 的报告描述符与服务结构遵循 [原许可](LICENSE.jinghu)。新增接入与测试按文件标注和[仓库许可](../../LICENSE)。
