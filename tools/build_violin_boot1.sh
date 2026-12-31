#!/usr/bin/env bash
set -euo pipefail
export PATH="/opt/unixnu-linux/CommandLineTools/usr/bin:/opt/unixnu-linux/bin:/home/ayyy/llvm20/root/usr/bin:$PATH"
export UNIXNU_XNU_ARCH=arm64e
export UNIXNU_IOS_VERSION=27.0

UNIXNU="/home/ayyy/jinghu_macos/UniXNU"
JINGHU_OUT="$UNIXNU/out/jinghu/macos-27.3-26C5035r"
VIOLIN_OUT="$UNIXNU/out/violin/macos-27.3-26C5035r"
TREE="$VIOLIN_OUT/violin_macos/tree"
OBJ="$TREE/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837"

echo "=== [0/6] Ensuring isolated violin XNU object tree (NEVER touches out/jinghu or out/dijun) ==="
if [ ! -d "$OBJ" ]; then
    mkdir -p "$VIOLIN_OUT"
    cp -a --reflink=auto "$JINGHU_OUT/feeds" "$VIOLIN_OUT/feeds"
    cp -a --reflink=auto "$JINGHU_OUT/jinghu_macos" "$VIOLIN_OUT/violin_macos"
    cp -a --reflink=auto "$JINGHU_OUT/state.json" "$VIOLIN_OUT/state.json"
    python3 - << 'PY'
import shutil
from pathlib import Path
obj = Path("/home/ayyy/jinghu_macos/UniXNU/out/violin/macos-27.3-26C5035r/violin_macos/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
la = obj / "mach.development.bcm2837.link/mach.development.bcm2837.linkarchives"
txt = la.read_text()
txt = txt.replace("/out/jinghu/macos-27.3-26C5035r/jinghu_macos/", "/out/violin/macos-27.3-26C5035r/violin_macos/")
txt = txt.replace("/build/jinghu-source-storage/libJinghuSourceStorage.a", "/build/violin-source-storage/libViolinSourceStorage.a")
la.write_text(txt)
stale = Path("/home/ayyy/jinghu_macos/UniXNU/out/violin/macos-27.3-26C5035r/violin_macos/tree/build/jinghu-source-storage")
if stale.exists():
    shutil.rmtree(stale)
for jname in ("iokit/DEVELOPMENT/IOPlatformExpert.cpo.json", "osfmk/DEVELOPMENT/startup.o.json"):
    jp = obj / jname
    if jp.is_file():
        jt = jp.read_text().replace("/out/jinghu/macos-27.3-26C5035r/jinghu_macos/", "/out/violin/macos-27.3-26C5035r/violin_macos/")
        jp.write_text(jt)
print("[OK] Isolated violin XNU build tree prepared.")
PY
fi

echo "=== [1/6] Building violin libNativeLegacyDisplay.late.a (Video-mode LCD + MT6639 + GPIO7[14] USB + RO Dual-Parallel Batt) ==="
python3 /mnt/f/WOA/violin_macos/scripts/build_violin_legacy_display.py --tree "$TREE"

echo "=== [2/6] Building violin libViolinSourceStorage.a (Video-mode LCD FB=0x29BFF000 + XringUfs + Mali CSF) ==="
python3 /mnt/f/WOA/violin_macos/scripts/build_violin_source_storage.py --tree "$TREE"

echo "=== [3/6] Relinking violin XNU mach.development.bcm2837.unstripped ==="
python3 - << 'PY'
import shlex, subprocess
from pathlib import Path
obj = Path("/home/ayyy/jinghu_macos/UniXNU/out/violin/macos-27.3-26C5035r/violin_macos/tree/build/xnu/ios-obj/DEVELOPMENT_ARM64_BCM2837")
linkdir = obj / "mach.development.bcm2837.link"
ldflags_txt = (obj / ".LDFLAGS").read_bytes().replace(b"\x00", b" ").decode().replace(
    "/out/jinghu/macos-27.3-26C5035r/jinghu_macos/",
    "/out/violin/macos-27.3-26C5035r/violin_macos/",
)
ldflags = shlex.split(ldflags_txt)
archives = shlex.split((linkdir / "mach.development.bcm2837.linkarchives").read_text())
cmd = [
    ldflags[0],
    "-target", "arm64e-apple-ios27.0.0",
    *ldflags[1:],
    "-Wl,-force_load", str(linkdir / "mach.development.bcm2837.a"),
    *archives,
    "-o", "mach.development.bcm2837.unstripped",
]
subprocess.check_call(cmd, cwd=obj)
print("Relinked violin mach.development.bcm2837.unstripped cleanly!")
PY

echo "=== [4/6] Sealing unstripped & running unixnu prelink (violin) ==="
python3 "$UNIXNU/scripts/seal-source-crypto-kernel.py" "$OBJ/mach.development.bcm2837.unstripped"
cp -f "$OBJ/mach.development.bcm2837.unstripped" "$OBJ/mach.development.bcm2837.unstripped.noctf"
cd "$UNIXNU"
./unixnu prelink --device /home/ayyy/violin_macos/UniXNU-violin --os macos-27

echo "=== [5/6] Staging violin kernel.macho, patching @0x8008 -> 0xC0000002 & generating ADT ==="
PRELINKED=$(find "$VIOLIN_OUT" -name "kernel.prelinked" -o -name "kernel.macho" | head -n 1)
OUT_DIR="/mnt/f/WOA/violin_macos/out/esp_stage/EFI/UniXNU/Payloads"
mkdir -p "$OUT_DIR"
OUT_MACHO="$OUT_DIR/kernel.macho"
cp -f "$PRELINKED" "$OUT_MACHO"
python3 - << 'PY'
import struct
p = "/mnt/f/WOA/violin_macos/out/esp_stage/EFI/UniXNU/Payloads/kernel.macho"
with open(p, "r+b") as f:
    f.seek(0x8008)
    old = struct.unpack("<I", f.read(4))[0]
    assert old in (0x80000002, 0xC0000002), f"Unexpected @0x8008: 0x{old:08x}"
    f.seek(0x8008)
    f.write(struct.pack("<I", 0xC0000002))
    print(f"Patched @0x8008: 0x{old:08x} -> 0xC0000002")
PY
python3 "$UNIXNU/scripts/seal-source-crypto-kernel.py" "$OUT_MACHO"
rm -f "${OUT_MACHO}.crypto-hmac.json"

python3 /mnt/f/WOA/violin_macos/scripts/build_violin_adt.py

echo "=== [6/6] Auditing violin Boot 1 kernel, ADT & unixnu.toml ==="
python3 - << 'PY'
import hashlib, re
p = "/mnt/f/WOA/violin_macos/out/esp_stage/EFI/UniXNU/Payloads/kernel.macho"
b = open(p, "rb").read()
print("VIOLIN BOOT 1 KERNEL SIZE:", len(b))
print("VIOLIN BOOT 1 KERNEL SHA256:", hashlib.sha256(b).hexdigest())

must_present = (
    b"VIOLIN_DPU",
    b"VIOLIN_BL",
    b"VIOLIN_BATT",
    b"VIOLIN_BTN",
    b"VIOLIN_FASTFB",
    b"XRING_MT6639",
    b"XRING_UFS_ESP",
    b"GROUP_RECOVERED",
)
for m in must_present:
    cnt = b.count(m)
    print(f"  [PRESENT] {m.decode():20s}: {cnt}")
    assert cnt > 0, f"Missing expected marker {m!r}!"

must_absent = (
    b"JINGHU_OLED",
    b"JINGHU_DPU_TBU",
    b"Synaptics S3910P",
    b"goodix_brl",
    b"Nanosic",
    b"CS35L45",
    b"CS35L43",
    b"NU1652",
    b"SC8585",
    b"SC8577",
)
for bad in must_absent:
    cnt = b.count(bad)
    print(f"  [ABSENT ] {bad.decode():20s}: {cnt}")
    assert cnt == 0, f"Forbidden cross-board marker found: {bad!r} ({cnt})!"

toml = open("/mnt/f/WOA/violin_macos/out/esp_stage/EFI/UniXNU/unixnu.toml", "rb").read()
for m in re.finditer(rb'args = "([^"]+)"', toml):
    print("  unixnu.toml args len:", len(m.group(1)))
    assert len(m.group(1)) < 1000, "args too long!"
print("ALL VIOLIN BOOT 1 KERNEL, ADT & TOML AUDIT CHECKS PASSED!")
PY
