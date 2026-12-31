// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinDisplayPerf.cpp — Xiaomi Pad 7S Pro 12.5 (violin / O81A / XRING O1)
 * macOS 27.3 (26C5035r) Display Performance, XRING O1 CPU/GPU/LPDDR5T DVFS Boost,
 * 6-Worker Parallel Write-Combining Fast Framebuffer Copy (dsb oshst -> Video-mode LCD),
 * and Dual-KTZ8866A LCD Backlight Telemetry / Optional Slider Service.
 *
 * CRITICAL VIOLIN SAFETY GUARANTEES:
 *   1. ZERO OLED DSI CRI MMIO accesses (NEVER touches DSI0 0xE8081000 / DSI1 0xE8181000
 *      or sends OLED DCS 0x51 / 0x6C / 0x2F / 0x5A!).
 *   2. NEVER dims or blanks the LCD at boot: UEFI boot brightness stays 100% lit.
 *   3. Read-only Dual-KTZ8866A probe on I2C3 (0xEC103000) & I2C11 (0xEC10B000) @ 0x11
 *      logged for diagnostics; writes ONLY 0x04/0x05 clamped [0x040..0x7FF] if
 *      explicitly opted in via `violin-ktz-bl=1` (NEVER writes 0x08 BL_EN or 0x000!).
 */

#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSData.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSMetaClass.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSSymbol.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern "C" {
void kprintf(const char *fmt, ...);
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
kern_return_t kernel_thread_start_priority(thread_continue_t continuation,
                                           void *parameter,
                                           integer_t priority,
                                           thread_t *new_thread);
extern volatile uint32_t xring_mali_ready;
extern volatile uint32_t xring_mali_submits __attribute__((weak_import));
extern volatile uint64_t xring_mali_job_irq_count __attribute__((weak_import));
extern volatile uint64_t xring_mali_irq_wakes __attribute__((weak_import));
extern volatile uint32_t xring_mali_irq_storm_trips __attribute__((weak_import));
extern volatile uint32_t xring_mali_tpc_applied __attribute__((weak_import));
extern volatile int32_t  xring_batt_temp_c10 __attribute__((weak_import));

volatile uint32_t jinghu_oled_hz = 120u;
volatile uint32_t jinghu_bl_stage = 0u;
volatile uint32_t jinghu_bl_dbv = 0x0500u;
volatile uint32_t jinghu_bl_reqs = 0u;
volatile uint32_t jinghu_bl_errs = 0u;
volatile uint32_t jinghu_dvfs_mode = 0u;
volatile uint32_t jinghu_dvfs_ddr_mbps = 0u;
volatile uint32_t jinghu_dvfs_cpu_mhz[5] = { 0u, 0u, 0u, 0u, 0u };
volatile uint32_t jinghu_dvfs_gpu_post_voted = 0u;
volatile uint64_t jinghu_fastfb_frames = 0u;
volatile uint64_t jinghu_fastfb_last_us = 0u;
volatile uint32_t jinghu_fastfb_workers = 0u;

void sheng_cpufreq_probe(void);
void sheng_backlight_probe(void);
void sheng_backlight_display(bool on);
void jinghu_oled_set_refresh(uint32_t hz);
void jinghu_dvfs_poll_mali(void);
void jinghu_dvfs_touch_kick(void);
void jinghu_dvfs_activity_kick(void);
void jinghu_backlight_set_lid_blank(uint32_t blank);
uint32_t jinghu_backlight_is_lid_blank(void);
uint32_t jinghu_backlight_is_display_blank(void);
int jinghu_fastfb_copy(volatile void *dst, uint64_t dstBytes, uint64_t dstStride,
                       const void *src, uint64_t srcBytes, uint64_t srcStride,
                       uint32_t width, uint32_t height, int flushSrc);
}

namespace {

/* =========================================================================
 * 1. Dual KTZ8866A LCD Backlight (I2C3 @ 0xEC103000 & I2C11 @ 0xEC10B000, addr 0x11)
 * ========================================================================= */
constexpr uint64_t kPeriCrgPhys     = 0xEC001000ULL;
constexpr uint64_t kI2c3Phys        = 0xEC103000ULL;
constexpr uint64_t kI2c11Phys       = 0xEC10B000ULL;
constexpr uint32_t kCrgClkgt1W1s    = 0x010u;
constexpr uint32_t kCrgClkgt2W1s    = 0x020u;
constexpr uint32_t kCrgRst1W1s      = 0x110u;
constexpr uint32_t kCrgRst2W1s      = 0x120u;
constexpr uint32_t kCrgI2c3Bit      = (1u << 3);
constexpr uint32_t kCrgI2c11Bit     = (1u << 11);

constexpr uint32_t kDwI2cCon        = 0x00u;
constexpr uint32_t kDwI2cTar        = 0x04u;
constexpr uint32_t kDwI2cDataCmd    = 0x10u;
constexpr uint32_t kDwI2cFsHcnt     = 0x1Cu;
constexpr uint32_t kDwI2cFsLcnt     = 0x20u;
constexpr uint32_t kDwI2cIntrMask   = 0x30u;
constexpr uint32_t kDwI2cRawIntr    = 0x34u;
constexpr uint32_t kDwI2cClrIntr    = 0x40u;
constexpr uint32_t kDwI2cEnable     = 0x6Cu;
constexpr uint32_t kDwI2cStatus     = 0x70u;
constexpr uint32_t kDwI2cRxflr      = 0x78u;
constexpr uint32_t kDwI2cEnStatus   = 0x9Cu;
constexpr uint32_t kDwI2cCompType   = 0xFCu;

constexpr uint8_t  kKtzAddr7        = 0x11u;
constexpr uint8_t  kKtzRegDevId     = 0x01u;
constexpr uint8_t  kKtzRegBrtLsb    = 0x04u;
constexpr uint8_t  kKtzRegBrtMsb    = 0x05u;
constexpr uint8_t  kKtzRegBlEn      = 0x08u;

constexpr uint16_t kKtzMinSafe      = 0x040u; /* Never 0x000: always visibly lit */
constexpr uint16_t kKtzMax          = 0x7FFu; /* 11-bit KTZ8866A peak */
constexpr uint16_t kKtzDefault      = 0x500u;
constexpr uint32_t kNitsMin         = 5u;
constexpr uint32_t kNitsMid         = 250u;
constexpr uint32_t kNitsMax         = 700u;
constexpr uint32_t kMilliNitsMin    = 5000u;
constexpr uint32_t kMilliNitsMax    = 700000u;

static const int32_t kLcdMarketingTable[17] __attribute__((section("__DATA_CONST,__const"))) = {
    (5 << 16), (12 << 16), (22 << 16), (35 << 16), (55 << 16), (80 << 16),
    (110 << 16), (150 << 16), (195 << 16), (250 << 16), (310 << 16), (375 << 16),
    (440 << 16), (505 << 16), (570 << 16), (635 << 16), (700 << 16),
};

static IOLock *gKtzLock = nullptr;
static volatile uint8_t *gI2c3Va = nullptr;
static volatile uint8_t *gI2c11Va = nullptr;
static bool gKtzWriteEnabled = false;
static bool gKtz3Ok = false;
static bool gKtz11Ok = false;
static volatile uint32_t gDisplayBlanked = 0u;
static char gDpuRoStr[256] = "unprobed";

static inline uint32_t mmioRd32(volatile uint8_t *base, uint32_t off)
{
    uint32_t v = *reinterpret_cast<volatile uint32_t *>(base + off);
    __asm__ volatile("dmb ld" ::: "memory");
    return v;
}

static inline void mmioWr32(volatile uint8_t *base, uint32_t off, uint32_t val)
{
    __asm__ volatile("dmb st" ::: "memory");
    *reinterpret_cast<volatile uint32_t *>(base + off) = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

static bool dwI2cPrepare(volatile uint8_t *i2c, uint8_t addr7)
{
    if (!i2c || mmioRd32(i2c, kDwI2cCompType) != 0x44570140u) return false;
    mmioWr32(i2c, kDwI2cEnable, 0u);
    for (unsigned t = 0; t < 200u; ++t) {
        if ((mmioRd32(i2c, kDwI2cEnStatus) & 1u) == 0u) break;
        IODelay(10);
    }
    mmioWr32(i2c, kDwI2cIntrMask, 0u);
    mmioWr32(i2c, kDwI2cCon, 0x65u);
    mmioWr32(i2c, kDwI2cFsHcnt, 0x58u);
    mmioWr32(i2c, kDwI2cFsLcnt, 0xA4u);
    mmioWr32(i2c, kDwI2cTar, static_cast<uint32_t>(addr7 & 0x7Fu));
    (void)mmioRd32(i2c, kDwI2cClrIntr);
    mmioWr32(i2c, kDwI2cEnable, 1u);
    for (unsigned t = 0; t < 200u; ++t) {
        if ((mmioRd32(i2c, kDwI2cEnStatus) & 1u) != 0u) break;
        IODelay(10);
    }
    return true;
}

static bool dwI2cRead8(volatile uint8_t *i2c, uint8_t addr7, uint8_t reg, uint8_t *outVal)
{
    if (!outVal || !dwI2cPrepare(i2c, addr7)) return false;
    mmioWr32(i2c, kDwI2cDataCmd, static_cast<uint32_t>(reg));
    mmioWr32(i2c, kDwI2cDataCmd, 0x100u | 0x200u | 0x400u);
    bool ok = false;
    for (unsigned t = 0; t < 500u; ++t) {
        uint32_t raw = mmioRd32(i2c, kDwI2cRawIntr);
        if (raw & (1u << 6)) {
            (void)mmioRd32(i2c, kDwI2cClrIntr);
            break;
        }
        if (mmioRd32(i2c, kDwI2cRxflr) > 0u) {
            *outVal = static_cast<uint8_t>(mmioRd32(i2c, kDwI2cDataCmd) & 0xFFu);
            ok = true;
            break;
        }
        IODelay(20);
    }
    for (unsigned t = 0; t < 200u; ++t) {
        if ((mmioRd32(i2c, kDwI2cStatus) & 0x21u) == 0u) break;
        IODelay(10);
    }
    return ok;
}

static bool dwI2cWrite8(volatile uint8_t *i2c, uint8_t addr7, uint8_t reg, uint8_t val)
{
    /* Strict safety fence: ONLY KTZ8866A 0x04 (LSB) and 0x05 (MSB) brightness registers allowed! */
    if (addr7 != kKtzAddr7 || (reg != kKtzRegBrtLsb && reg != kKtzRegBrtMsb)) return false;
    if (!dwI2cPrepare(i2c, addr7)) return false;
    mmioWr32(i2c, kDwI2cDataCmd, static_cast<uint32_t>(reg));
    mmioWr32(i2c, kDwI2cDataCmd, static_cast<uint32_t>(val) | 0x200u);
    for (unsigned t = 0; t < 400u; ++t) {
        uint32_t raw = mmioRd32(i2c, kDwI2cRawIntr);
        if (raw & (1u << 6)) {
            (void)mmioRd32(i2c, kDwI2cClrIntr);
            return false;
        }
        if ((mmioRd32(i2c, kDwI2cStatus) & 0x25u) == 0x04u) return true;
        IODelay(15);
    }
    return false;
}

static void ktzProbeReadOnly(uint16_t *initialLevelOut)
{
    if (!gKtzLock) gKtzLock = IOLockAlloc();
    vm_offset_t crgVa = ml_io_map(static_cast<vm_offset_t>(kPeriCrgPhys), 0x1000u);
    vm_offset_t va3   = ml_io_map(static_cast<vm_offset_t>(kI2c3Phys), 0x1000u);
    vm_offset_t va11  = ml_io_map(static_cast<vm_offset_t>(kI2c11Phys), 0x1000u);
    if (!crgVa || !va3 || !va11) return;

    volatile uint8_t *crg = reinterpret_cast<volatile uint8_t *>(crgVa);
    const uint32_t bits = kCrgI2c3Bit | kCrgI2c11Bit;
    mmioWr32(crg, kCrgClkgt1W1s, bits);
    mmioWr32(crg, kCrgClkgt2W1s, bits);
    mmioWr32(crg, kCrgRst1W1s, bits);
    mmioWr32(crg, kCrgRst2W1s, bits);
    IODelay(30);

    gI2c3Va  = reinterpret_cast<volatile uint8_t *>(va3);
    gI2c11Va = reinterpret_cast<volatile uint8_t *>(va11);

    uint8_t id3 = 0xFFu, lsb3 = 0u, msb3 = 0u, en3 = 0u;
    uint8_t id11 = 0xFFu, lsb11 = 0u, msb11 = 0u, en11 = 0u;
    gKtz3Ok = dwI2cRead8(gI2c3Va, kKtzAddr7, kKtzRegDevId, &id3) && id3 != 0x00u && id3 != 0xFFu;
    if (gKtz3Ok) {
        (void)dwI2cRead8(gI2c3Va, kKtzAddr7, kKtzRegBrtLsb, &lsb3);
        (void)dwI2cRead8(gI2c3Va, kKtzAddr7, kKtzRegBrtMsb, &msb3);
        (void)dwI2cRead8(gI2c3Va, kKtzAddr7, kKtzRegBlEn, &en3);
    }
    gKtz11Ok = dwI2cRead8(gI2c11Va, kKtzAddr7, kKtzRegDevId, &id11) && id11 != 0x00u && id11 != 0xFFu;
    if (gKtz11Ok) {
        (void)dwI2cRead8(gI2c11Va, kKtzAddr7, kKtzRegBrtLsb, &lsb11);
        (void)dwI2cRead8(gI2c11Va, kKtzAddr7, kKtzRegBrtMsb, &msb11);
        (void)dwI2cRead8(gI2c11Va, kKtzAddr7, kKtzRegBlEn, &en11);
    }
    uint16_t cur3 = static_cast<uint16_t>((static_cast<uint16_t>(msb3) << 3) | (lsb3 & 0x7u));
    uint16_t cur11 = static_cast<uint16_t>((static_cast<uint16_t>(msb11) << 3) | (lsb11 & 0x7u));
    if (initialLevelOut) {
        if (gKtz3Ok && cur3 >= kKtzMinSafe && cur3 <= kKtzMax) *initialLevelOut = cur3;
        else if (gKtz11Ok && cur11 >= kKtzMinSafe && cur11 <= kKtzMax) *initialLevelOut = cur11;
    }
    printf("[VIOLIN_BL] RO KTZ8866A probe: i2c3(ok=%u id=0x%02x brt=0x%03x en=0x%02x) i2c11(ok=%u id=0x%02x brt=0x%03x en=0x%02x) write_en=%u\n",
           gKtz3Ok ? 1u : 0u, id3, cur3, en3,
           gKtz11Ok ? 1u : 0u, id11, cur11, en11,
           gKtzWriteEnabled ? 1u : 0u);
}

static bool ktzApplyLevel(uint16_t lvl)
{
    if (lvl < kKtzMinSafe) lvl = kKtzMinSafe;
    if (lvl > kKtzMax) lvl = kKtzMax;
    jinghu_bl_dbv = lvl;
    if (!gKtzWriteEnabled || !gKtzLock) return true;
    const uint8_t lsb = static_cast<uint8_t>(lvl & 0x07u);
    const uint8_t msb = static_cast<uint8_t>((lvl >> 3) & 0xFFu);
    bool ok = false;
    IOLockLock(gKtzLock);
    if (gKtz3Ok && gI2c3Va) {
        ok |= (dwI2cWrite8(gI2c3Va, kKtzAddr7, kKtzRegBrtLsb, lsb) &&
               dwI2cWrite8(gI2c3Va, kKtzAddr7, kKtzRegBrtMsb, msb));
    }
    if (gKtz11Ok && gI2c11Va) {
        ok |= (dwI2cWrite8(gI2c11Va, kKtzAddr7, kKtzRegBrtLsb, lsb) &&
               dwI2cWrite8(gI2c11Va, kKtzAddr7, kKtzRegBrtMsb, msb));
    }
    IOLockUnlock(gKtzLock);
    if (!ok) __atomic_add_fetch(&jinghu_bl_errs, 1u, __ATOMIC_RELAXED);
    return ok;
}

static uint16_t milliNitsToKtz(uint32_t milliNits)
{
    if (milliNits <= kMilliNitsMin) return kKtzMinSafe;
    if (milliNits >= kMilliNitsMax) return kKtzMax;
    uint64_t num = static_cast<uint64_t>(milliNits - kMilliNitsMin) *
                   static_cast<uint64_t>(kKtzMax - kKtzMinSafe);
    uint64_t den = static_cast<uint64_t>(kMilliNitsMax - kMilliNitsMin);
    uint32_t v = kKtzMinSafe + static_cast<uint32_t>((num + den / 2ULL) / den);
    if (v < kKtzMinSafe) v = kKtzMinSafe;
    if (v > kKtzMax) v = kKtzMax;
    return static_cast<uint16_t>(v);
}

static uint32_t ktzToMilliNits(uint16_t v)
{
    if (v <= kKtzMinSafe) return kMilliNitsMin;
    if (v >= kKtzMax) return kMilliNitsMax;
    uint64_t num = static_cast<uint64_t>(v - kKtzMinSafe) *
                   static_cast<uint64_t>(kMilliNitsMax - kMilliNitsMin);
    uint64_t den = static_cast<uint64_t>(kKtzMax - kKtzMinSafe);
    return kMilliNitsMin + static_cast<uint32_t>((num + den / 2ULL) / den);
}

/* =========================================================================
 * 2. XRING O1 CPU + Mali G925 GPU + LPDDR5T DVFS Governor
 * ========================================================================= */
constexpr uint64_t kFidBl31CpuProfileGet = 0xC3002400ULL;
constexpr uint64_t kVoteXctrlCpuPhys     = 0xEB010000ULL;
constexpr uint64_t kVoteXctrlDdrPhys     = 0xC0003000ULL;
constexpr uint64_t kLpisActrlPhys        = 0xE1508000ULL;
constexpr uint32_t kVoteMmioSize         = 0x1000u;
constexpr uint32_t kVoteM2ValidBit       = 0x00010000u;
constexpr uint32_t kVoteM2ArbStride      = 0xC0u;
constexpr uint32_t kVoteXctrlCpuCh0Dmd   = 0x12Cu;
constexpr uint32_t kVoteDdrCh1Max        = 0x2B0u;
constexpr uint32_t kVoteDdrCh1Min        = 0x2B4u;
constexpr uint32_t kVoteDdrCh1Dmd        = 0x2B8u;
constexpr uint32_t kLpisDdrFreqOff       = 0x794u;

static void publishPerfPropsToBacklight();
static bool gDvfsStarted = false;
static uint32_t gDvfsTargetMode = 0u;
static bool gGpuPostVoted = false;
static volatile uint8_t *gCpuVoteVa = nullptr;
static volatile uint8_t *gDdrVoteVa = nullptr;
static volatile uint8_t *gLpisVoteVa = nullptr;
static bool gDvfsGovStarted = false;
static uint32_t gActiveDvfsTier = 2u;
static IOLock *gDvfsWakeLock = nullptr;
static volatile uint32_t gDvfsTouchKick = 0u;

static bool sampleCpuClusterMhz(uint32_t cluster, uint32_t *mhzOut, uint32_t *mvOut)
{
    register uint64_t x0 __asm__("x0") = kFidBl31CpuProfileGet;
    register uint64_t x1 __asm__("x1") = cluster;
    register uint64_t x2 __asm__("x2") = 0ULL;
    register uint64_t x3 __asm__("x3") = 0ULL;
    register uint64_t x4 __asm__("x4") = 0ULL;
    register uint64_t x5 __asm__("x5") = 0ULL;
    register uint64_t x6 __asm__("x6") = 0ULL;
    register uint64_t x7 __asm__("x7") = 0ULL;
    __asm__ volatile(
        "smc #0\n"
        : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
        :
        : "x8", "x9", "x10", "x11", "x12", "x13", "x14", "x15", "x16", "x17", "memory"
    );
    if (x0 != 0ULL || x1 < 100000ULL || x1 > 5000000ULL) return false;
    if (mhzOut) *mhzOut = static_cast<uint32_t>((x1 + 500ULL) / 1000ULL);
    if (mvOut) *mvOut = static_cast<uint32_t>(x2);
    return true;
}

static void sampleAllCpuMhz(uint32_t mhz[5])
{
    for (uint32_t c = 0; c < 5u; ++c) {
        uint32_t f = 0u, mv = 0u;
        if (sampleCpuClusterMhz(c, &f, &mv)) {
            mhz[c] = f;
            jinghu_dvfs_cpu_mhz[c] = f;
        } else {
            mhz[c] = 0u;
        }
    }
}

static uint32_t readLiveDdrMbps(volatile uint8_t *lpisVa)
{
    if (!lpisVa) return 0u;
    uint32_t mbps = mmioRd32(lpisVa, kLpisDdrFreqOff) & 0x7FFFu;
    jinghu_dvfs_ddr_mbps = mbps;
    return mbps;
}

static uint32_t targetGpuMhzForMode(uint32_t mode)
{
    if (mode >= 2u) return 1075u; /* Conservative sustainable G925 opp on Pad 7S Pro */
    return 806u;
}

static uint32_t targetDdrMbpsForMode(uint32_t mode)
{
    if (mode >= 2u) return 8533u; /* Safe across LPDDR5X/5T violin SKUs */
    return 6400u;
}

static uint32_t writeCpuArbDmd(volatile uint8_t *cpuVoteVa, uint32_t arb, uint32_t mhz)
{
    const uint32_t off = arb * kVoteM2ArbStride + kVoteXctrlCpuCh0Dmd;
    mmioWr32(cpuVoteVa, off, kVoteM2ValidBit | (mhz & 0xFFFFu));
    return mmioRd32(cpuVoteVa, off) & 0xFFFFu;
}

static void dvfsEnsureMapped()
{
    if (!gCpuVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kVoteXctrlCpuPhys), kVoteMmioSize);
        if (va) gCpuVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    if (!gDdrVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kVoteXctrlDdrPhys), kVoteMmioSize);
        if (va) gDdrVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
    if (!gLpisVoteVa) {
        vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kLpisActrlPhys), kVoteMmioSize);
        if (va) gLpisVoteVa = reinterpret_cast<volatile uint8_t *>(va);
    }
}

static void applyDvfsTier(uint32_t tier, bool verboseLog)
{
    dvfsEnsureMapped();
    if (!gCpuVoteVa && !gDdrVoteVa) return;

    uint32_t tgtC0 = 1795u, tgtC1 = 1891u, tgtC2 = 3043u, tgtC3 = 3398u, tgtL3 = 1594u;
    uint32_t tgtGpu = targetGpuMhzForMode(gDvfsTargetMode);
    uint32_t tgtDdr = targetDdrMbpsForMode(gDvfsTargetMode);

    if (tier == 0u) {
        tgtC0 = 1037u; tgtC1 = 1200u; tgtC2 = 1344u; tgtC3 = 1891u; tgtL3 = 960u;
        tgtGpu = 384u; tgtDdr = 3200u;
    } else if (tier == 1u) {
        tgtC0 = 1411u; tgtC1 = 1536u; tgtC2 = 2083u; tgtC3 = 2592u; tgtL3 = 1200u;
        tgtGpu = 806u; tgtDdr = 6400u;
    }

    if (gCpuVoteVa) {
        uint32_t rb0 = writeCpuArbDmd(gCpuVoteVa, 0u, tgtC0);
        uint32_t rb1 = writeCpuArbDmd(gCpuVoteVa, 1u, tgtC1);
        uint32_t rb2 = writeCpuArbDmd(gCpuVoteVa, 2u, tgtC2);
        uint32_t rb3 = writeCpuArbDmd(gCpuVoteVa, 3u, tgtC3);
        uint32_t rbl = writeCpuArbDmd(gCpuVoteVa, 4u, tgtL3);
        uint32_t rbg = writeCpuArbDmd(gCpuVoteVa, 6u, tgtGpu);
        jinghu_dvfs_gpu_post_voted = rbg;
        if (verboseLog) {
            printf("[VIOLIN_DVFS] tier=%u vote rb=(%u,%u,%u,%u,L3=%u,G=%u) ddr=%u\n",
                   tier, rb0, rb1, rb2, rb3, rbl, rbg, tgtDdr);
        }
    }

    if (gDdrVoteVa) {
        const uint32_t maxWord = kVoteM2ValidBit | 8533u;
        const uint32_t dmdWord = kVoteM2ValidBit | (tgtDdr & 0xFFFFu);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Max, maxWord);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Min, dmdWord);
        mmioWr32(gDdrVoteVa, kVoteDdrCh1Dmd, dmdWord);
    }

    gActiveDvfsTier = tier;
    jinghu_dvfs_mode = tier;
    jinghu_dvfs_cpu_mhz[0] = tgtC0;
    jinghu_dvfs_cpu_mhz[1] = tgtC1;
    jinghu_dvfs_cpu_mhz[2] = tgtC2;
    jinghu_dvfs_cpu_mhz[3] = tgtC3;
    jinghu_dvfs_cpu_mhz[4] = tgtL3;
    (void)readLiveDdrMbps(gLpisVoteVa);
}

static void violinDvfsGovWorker(void *, wait_result_t)
{
    IOSleep(45000);

    uint64_t prevFrames = __atomic_load_n(&jinghu_fastfb_frames, __ATOMIC_RELAXED);
    uint32_t prevSubs = (&xring_mali_submits != nullptr) ? xring_mali_submits : 0u;
    uint32_t holdTurboTicks = 0u;
    uint32_t holdBalTicks = 0u;
    bool thermalHotCap0 = false;
    bool thermalWarmCap1 = false;
    uint32_t transitionCount = 0u;
    uint32_t ticks = 0u;

    for (;;) {
        const uint32_t sleepMs = 100u;
        if (gDvfsWakeLock) {
            IOLockLock(gDvfsWakeLock);
            if (__atomic_load_n(&gDvfsTouchKick, __ATOMIC_ACQUIRE) == 0u) {
                uint64_t dl = 0ULL;
                clock_interval_to_deadline(sleepMs, kMillisecondScale, &dl);
                (void)IOLockSleepDeadline(gDvfsWakeLock, const_cast<uint32_t *>(&gDvfsTouchKick), dl, THREAD_UNINT);
            }
            IOLockUnlock(gDvfsWakeLock);
        } else {
            IOSleep(sleepMs);
        }
        ticks++;
        const uint32_t kicked = __atomic_exchange_n(&gDvfsTouchKick, 0u, __ATOMIC_ACQ_REL);
        const uint64_t curFrames = __atomic_load_n(&jinghu_fastfb_frames, __ATOMIC_RELAXED);
        const uint32_t curSubs = (&xring_mali_submits != nullptr) ? xring_mali_submits : 0u;
        const int32_t tempC10 = (&xring_batt_temp_c10 != nullptr) ? xring_batt_temp_c10 : 250;

        const uint64_t dFrames = (curFrames >= prevFrames) ? (curFrames - prevFrames) : 0ULL;
        const uint32_t dSubs = curSubs - prevSubs;
        prevFrames = curFrames;
        prevSubs = curSubs;

        const bool heavyUi = (kicked != 0u || dFrames >= 4ULL || dSubs >= 8u);
        const bool lightUi = (dFrames >= 2ULL || dSubs >= 3u);

        if (heavyUi) {
            if (holdTurboTicks < 20u) holdTurboTicks = 20u;
            if (holdBalTicks < 40u)   holdBalTicks = 40u;
        } else if (lightUi) {
            if (holdBalTicks < 22u)   holdBalTicks = 22u;
        }

        uint32_t wantTier = 0u;
        if (holdTurboTicks > 0u) {
            wantTier = 2u;
            holdTurboTicks--;
            if (holdBalTicks > 0u) holdBalTicks--;
        } else if (holdBalTicks > 0u) {
            wantTier = 1u;
            holdBalTicks--;
        }

        if (tempC10 >= 420) thermalHotCap0 = true;
        else if (tempC10 <= 400) thermalHotCap0 = false;
        if (tempC10 >= 385) thermalWarmCap1 = true;
        else if (tempC10 <= 365) thermalWarmCap1 = false;

        uint32_t maxTier = thermalHotCap0 ? 0u : (thermalWarmCap1 ? 1u : 2u);
        if (wantTier > maxTier) wantTier = maxTier;

        if (wantTier != gActiveDvfsTier) {
            transitionCount++;
            applyDvfsTier(wantTier, transitionCount <= 24u);
        }

        if (ticks == 50u || (ticks % 100u) == 0u) {
            uint32_t liveCpu[5] = {};
            sampleAllCpuMhz(liveCpu);
            (void)readLiveDdrMbps(gLpisVoteVa);
            publishPerfPropsToBacklight();
        }
    }
}

static void applyXringDvfs(uint32_t mode)
{
    dvfsEnsureMapped();
    if (!gDvfsWakeLock) gDvfsWakeLock = IOLockAlloc();
    uint32_t preCpu[5] = {};
    sampleAllCpuMhz(preCpu);
    uint32_t preDdr = readLiveDdrMbps(gLpisVoteVa);

    applyDvfsTier((mode >= 2u) ? 2u : 1u, true);

    printf("[VIOLIN_DVFS] PRE  cpu=(%u,%u,%u,%u,L3=%u)MHz ddr=%uMbps\n",
           preCpu[0], preCpu[1], preCpu[2], preCpu[3], preCpu[4], preDdr);
    printf("[VIOLIN_DVFS] POST cpu=(%u,%u,%u,%u,L3=%u)MHz ddr=%uMbps\n",
           jinghu_dvfs_cpu_mhz[0], jinghu_dvfs_cpu_mhz[1], jinghu_dvfs_cpu_mhz[2],
           jinghu_dvfs_cpu_mhz[3], jinghu_dvfs_cpu_mhz[4], jinghu_dvfs_ddr_mbps);

    uint32_t govEn = 1u;
    (void)PE_parse_boot_argn("jinghu-dvfs-gov", &govEn, sizeof(govEn));
    if (govEn != 0u && !gDvfsGovStarted) {
        gDvfsGovStarted = true;
        thread_t th = nullptr;
        if (kernel_thread_start_priority(violinDvfsGovWorker, nullptr, 64, &th) == KERN_SUCCESS && th != nullptr) {
            thread_deallocate(th);
        }
    }
}

/* =========================================================================
 * 3. 6-Worker RT Work-Stealing Write-Combining Fast Framebuffer Copy (dsb oshst)
 * ========================================================================= */
constexpr uint32_t kFastFbTotalWorkers = 6u;
constexpr uint32_t kFastFbHelperCount  = kFastFbTotalWorkers - 1u;
constexpr uint32_t kFastFbStrips       = 24u;

struct FastFbJob {
    uint8_t *dst;
    uint64_t dstStride;
    const uint8_t *src;
    uint64_t srcStride;
    uint32_t width;
    uint32_t height;
    int flushSrc;
};

static IOLock *gFastFbLock = nullptr;
static bool gFastFbInited = false;
static bool gFastFbEnabled = true;
static bool gFastFbJobOpen = false;
static uint32_t gFastFbGen = 0u;
static volatile uint32_t gFastFbNextStrip = 0u;
static volatile uint32_t gFastFbInFlight = 0u;
static FastFbJob gFastFbJob = {};

static inline void fastFbFlushBandPoc(const uint8_t *va, uint64_t len)
{
    if (!va || len == 0ULL) return;
    uint64_t ctr = 0;
    __asm__ volatile("mrs %0, ctr_el0" : "=r"(ctr));
    uint64_t line = 4ULL << ((ctr >> 16) & 0xFU);
    if (line < 16ULL || line > 256ULL) line = 64ULL;
    uintptr_t p = reinterpret_cast<uintptr_t>(va) & ~static_cast<uintptr_t>(line - 1ULL);
    uintptr_t end = reinterpret_cast<uintptr_t>(va) + static_cast<uintptr_t>(len);
    for (; p < end; p += static_cast<uintptr_t>(line)) {
        __asm__ volatile("dc civac, %0" :: "r"(p) : "memory");
    }
    __asm__ volatile("dsb ish" ::: "memory");
}

static inline void fastFbCopyLine64(uint8_t *dst, const uint8_t *src, uint64_t rowBytes)
{
    uint64_t n = rowBytes;
    while (n >= 64ULL) {
        uint64_t a, b, c, d, e, f, g, h;
        __asm__ volatile(
            "ldp %0, %1, [%8, #0]\n\t"
            "ldp %2, %3, [%8, #16]\n\t"
            "ldp %4, %5, [%8, #32]\n\t"
            "ldp %6, %7, [%8, #48]\n\t"
            "stnp %0, %1, [%9, #0]\n\t"
            "stnp %2, %3, [%9, #16]\n\t"
            "stnp %4, %5, [%9, #32]\n\t"
            "stnp %6, %7, [%9, #48]\n\t"
            : "=&r"(a), "=&r"(b), "=&r"(c), "=&r"(d),
              "=&r"(e), "=&r"(f), "=&r"(g), "=&r"(h)
            : "r"(src), "r"(dst)
            : "memory"
        );
        src += 64;
        dst += 64;
        n -= 64ULL;
    }
    while (n >= 8ULL) {
        *reinterpret_cast<volatile uint64_t *>(dst) = *reinterpret_cast<const uint64_t *>(src);
        src += 8;
        dst += 8;
        n -= 8ULL;
    }
    while (n > 0ULL) {
        *reinterpret_cast<volatile uint8_t *>(dst) = *src;
        ++src;
        ++dst;
        --n;
    }
}

static void fastFbRunBand(const FastFbJob &job, uint32_t bandIdx, uint32_t totalBands)
{
    const uint32_t y0 = (job.height * bandIdx) / totalBands;
    const uint32_t y1 = (job.height * (bandIdx + 1u)) / totalBands;
    if (y0 >= y1) return;
    const uint64_t rowBytes = static_cast<uint64_t>(job.width) * 4ULL;
    if (job.flushSrc) {
        const uint8_t *bandSrc = job.src + static_cast<uint64_t>(y0) * job.srcStride;
        const uint64_t bandLen = static_cast<uint64_t>(y1 - y0 - 1u) * job.srcStride + rowBytes;
        fastFbFlushBandPoc(bandSrc, bandLen);
    }
    if (job.dstStride == rowBytes && job.srcStride == rowBytes) {
        fastFbCopyLine64(job.dst + static_cast<uint64_t>(y0) * rowBytes,
                         job.src + static_cast<uint64_t>(y0) * rowBytes,
                         static_cast<uint64_t>(y1 - y0) * rowBytes);
        return;
    }
    for (uint32_t y = y0; y < y1; ++y) {
        fastFbCopyLine64(job.dst + static_cast<uint64_t>(y) * job.dstStride,
                         job.src + static_cast<uint64_t>(y) * job.srcStride,
                         rowBytes);
    }
}

static void fastFbHelperThread(void *, wait_result_t)
{
    uint32_t seenGen = 0u;
    for (;;) {
        FastFbJob job;
        IOLockLock(gFastFbLock);
        while (!gFastFbJobOpen || gFastFbGen == seenGen) {
            IOLockSleep(gFastFbLock, &gFastFbGen, THREAD_UNINT);
        }
        seenGen = gFastFbGen;
        job = gFastFbJob;
        __atomic_add_fetch(&gFastFbInFlight, 1u, __ATOMIC_ACQ_REL);
        IOLockUnlock(gFastFbLock);

        for (;;) {
            uint32_t s = __atomic_fetch_add(&gFastFbNextStrip, 1u, __ATOMIC_ACQ_REL);
            if (s >= kFastFbStrips) break;
            fastFbRunBand(job, s, kFastFbStrips);
        }
        __asm__ volatile("dsb oshst" ::: "memory");

        if (__atomic_sub_fetch(&gFastFbInFlight, 1u, __ATOMIC_ACQ_REL) == 0u) {
            IOLockLock(gFastFbLock);
            IOLockWakeup(gFastFbLock, const_cast<uint32_t *>(&gFastFbInFlight), false);
            IOLockUnlock(gFastFbLock);
        }
    }
}

static void fastFbLazyInit()
{
    if (gFastFbInited) return;
    gFastFbInited = true;

    unsigned en = 1u;
    PE_parse_boot_argn("jinghu-fast-fb", &en, sizeof(en));
    if (en == 0u) {
        gFastFbEnabled = false;
        printf("[VIOLIN_FASTFB] disabled by jinghu-fast-fb=0\n");
        return;
    }

    gFastFbLock = IOLockAlloc();
    if (!gFastFbLock) {
        gFastFbEnabled = false;
        return;
    }

    uint32_t helpers = 0u;
    for (uint32_t i = 0u; i < kFastFbHelperCount; ++i) {
        thread_t th = nullptr;
        if (kernel_thread_start_priority(fastFbHelperThread,
                                         reinterpret_cast<void *>(static_cast<uintptr_t>(i + 1u)),
                                         80,
                                         &th) == KERN_SUCCESS && th != nullptr) {
            thread_deallocate(th);
            ++helpers;
        } else {
            break;
        }
    }
    jinghu_fastfb_workers = 1u + helpers;
    printf("[VIOLIN_FASTFB] online: workers=%u (1 caller + %u RT pri=80 helpers, 24 strips, Video-mode WC dsb oshst)\n",
           jinghu_fastfb_workers, helpers);
}

} // namespace

/* =========================================================================
 * 4. Native macOS 27.3 LCD Backlight Service (AppleARMBacklight impersonation)
 * ========================================================================= */
class ViolinLcdBacklight : public IOService {
    OSDeclareDefaultStructors(ViolinLcdBacklight)

    IOWorkLoop *loop_ = nullptr;
    IOTimerEventSource *reqTimer_ = nullptr;
    IOTimerEventSource *attachTimer_ = nullptr;
    uint16_t level_ = kKtzDefault;
    uint32_t retryCount_ = 0u;
    bool published_ = false;

    static inline const OSMetaClass *gAppleClass = nullptr;
    static inline bool gImpersonating = false;
    static inline volatile uint32_t gPendingReq = 0u;

    static bool impersonate()
    {
        const OSSymbol *name = OSSymbol::withCString("AppleARMBacklight");
        gAppleClass = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
        OSSafeReleaseNULL(name);
        if (!gAppleClass) return false;
        __atomic_store_n(&gImpersonating, true, __ATOMIC_RELEASE);
        return true;
    }

    void publishCalibration()
    {
        const uint32_t lmax1616 = kNitsMax << 16;
        setProperty("LminProduct", kNitsMin, 32u);
        setProperty("LmidProduct", kNitsMid, 32u);
        if (OSData *d = OSData::withBytes(&lmax1616, sizeof(lmax1616))) {
            setProperty("LmaxProduct", d);
            d->release();
        }
        if (OSData *tbl = OSData::withBytes(kLcdMarketingTable, sizeof(kLcdMarketingTable))) {
            setProperty("backlight-marketing-table", tbl);
            tbl->release();
        }
    }

    void publishLevel(uint16_t lvl)
    {
        auto makeRange = [](uint32_t minV, uint32_t maxV, uint32_t curV) -> OSDictionary * {
            OSDictionary *d = OSDictionary::withCapacity(3u);
            if (!d) return nullptr;
            if (OSNumber *n = OSNumber::withNumber(minV, 32u)) { d->setObject("min", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(maxV, 32u)) { d->setObject("max", n); n->release(); }
            if (OSNumber *n = OSNumber::withNumber(curV, 32u)) { d->setObject("value", n); n->release(); }
            return d;
        };
        if (OSDictionary *params = OSDictionary::withCapacity(2u)) {
            if (OSDictionary *br = makeRange(0u, kKtzMax, lvl)) {
                params->setObject("brightness", br);
                br->release();
            }
            if (OSDictionary *mn = makeRange(kMilliNitsMin, kMilliNitsMax, ktzToMilliNits(lvl))) {
                params->setObject("BrightnessMilliNits", mn);
                mn->release();
            }
            setProperty("IODisplayParameters", params);
            params->release();
        }
    }

    void tryPublish()
    {
        if (published_) return;

        uint32_t control = 1u;
        PE_parse_boot_argn("backlight-control", &control, sizeof(control));
        if (control == 1u) {
            if (!impersonate()) {
                if (++retryCount_ < 40u && attachTimer_) {
                    attachTimer_->setTimeoutMS(250);
                    return;
                }
                jinghu_bl_stage = 2u;
            } else {
                setProperty("NativeSandboxGrantProcess", "backboardd,WindowServer,corebrightnessd");
                setProperty("backlight-control", kOSBooleanTrue);
                const uint8_t force = 1u;
                if (OSData *fd = OSData::withBytes(&force, sizeof(force))) {
                    setProperty("force-brightness-control", fd);
                    fd->release();
                }
                jinghu_bl_stage = 4u;
            }
        } else {
            jinghu_bl_stage = 3u;
        }

        published_ = true;
        setName("backlight");
        publishCalibration();
        publishLevel(level_);
        registerService();
        /* NEVER write KTZ8866A at boot: preserve 100% lit UEFI boot brightness! */
        printf("[VIOLIN_BL] published stage=%u impersonated=%u init_lvl=0x%03x ktz_wr=%u\n",
               jinghu_bl_stage, gImpersonating ? 1u : 0u, level_, gKtzWriteEnabled ? 1u : 0u);
    }

    static void attachTimerFired(OSObject *owner, IOTimerEventSource *)
    {
        ViolinLcdBacklight *self = static_cast<ViolinLcdBacklight *>(owner);
        if (self) self->tryPublish();
    }

    static void reqTimerFired(OSObject *owner, IOTimerEventSource *)
    {
        ViolinLcdBacklight *self = static_cast<ViolinLcdBacklight *>(owner);
        if (!self) return;
        uint32_t pending = __atomic_exchange_n(&gPendingReq, 0u, __ATOMIC_ACQUIRE);
        if ((pending & 0x80000000u) == 0u) return;
        uint16_t target = static_cast<uint16_t>(pending & 0x7FFu);
        if (target < kKtzMinSafe) target = kKtzMinSafe;
        self->level_ = target;
        (void)ktzApplyLevel(target);
    }

public:
    bool startBacklight(uint16_t initLvl)
    {
        if (initLvl >= kKtzMinSafe && initLvl <= kKtzMax) level_ = initLvl;
        loop_ = IOWorkLoop::workLoop();
        reqTimer_ = IOTimerEventSource::timerEventSource(this, &ViolinLcdBacklight::reqTimerFired);
        attachTimer_ = IOTimerEventSource::timerEventSource(this, &ViolinLcdBacklight::attachTimerFired);
        if (!loop_ || !reqTimer_ || !attachTimer_) return false;
        if (loop_->addEventSource(reqTimer_) != kIOReturnSuccess ||
            loop_->addEventSource(attachTimer_) != kIOReturnSuccess) {
            return false;
        }
        jinghu_bl_stage = 1u;
        attachTimer_->setTimeoutMS(50);
        return true;
    }

    IOReturn setProperties(OSObject *properties) override
    {
        OSDictionary *dict = OSDynamicCast(OSDictionary, properties);
        if (!dict) return kIOReturnBadArgument;

        uint16_t target = level_;
        bool hasReq = false;
        if (OSNumber *nitsObj = OSDynamicCast(OSNumber, dict->getObject("brightness-nits"))) {
            const uint32_t bits = nitsObj->numberOfBits();
            uint32_t milliNits = 0u;
            if (bits == 31u || bits == 63u) {
                uint32_t wholeNits = nitsObj->unsigned32BitValue();
                if (wholeNits > kNitsMax) wholeNits = kNitsMax;
                milliNits = wholeNits * 1000u;
            } else {
                int32_t fixed1616 = static_cast<int32_t>(nitsObj->unsigned32BitValue());
                milliNits = (fixed1616 <= 0) ? 0u : static_cast<uint32_t>((static_cast<uint64_t>(fixed1616) * 1000ULL) >> 16);
            }
            target = milliNitsToKtz(milliNits);
            hasReq = true;
        } else if (OSNumber *brObj = OSDynamicCast(OSNumber, dict->getObject("brightness"))) {
            int32_t raw = static_cast<int32_t>(brObj->unsigned32BitValue());
            if (raw <= kKtzMinSafe) target = kKtzMinSafe;
            else if (raw > kKtzMax) target = kKtzMax;
            else target = static_cast<uint16_t>(raw);
            hasReq = true;
        }
        if (!hasReq) return kIOReturnSuccess;
        __atomic_add_fetch(&jinghu_bl_reqs, 1u, __ATOMIC_RELAXED);
        __atomic_store_n(&gPendingReq, 0x80000000u | static_cast<uint32_t>(target), __ATOMIC_RELEASE);
        if (reqTimer_) reqTimer_->setTimeoutUS(1);
        publishLevel(target);
        return kIOReturnSuccess;
    }
};

#if __has_feature(ptrauth_calls)
ViolinLcdBacklight::MetaClass ViolinLcdBacklight::gMetaClass;
const OSMetaClass * const ViolinLcdBacklight::metaClass = &ViolinLcdBacklight::gMetaClass;
const OSMetaClass * const ViolinLcdBacklight::superClass = &IOService::gMetaClass;
ViolinLcdBacklight::ViolinLcdBacklight(const OSMetaClass *meta) : IOService(meta) {}
ViolinLcdBacklight::~ViolinLcdBacklight() {}
const OSMetaClass *ViolinLcdBacklight::getMetaClass() const
{
    return __atomic_load_n(&gImpersonating, __ATOMIC_ACQUIRE) && gAppleClass ? gAppleClass : &gMetaClass;
}
OSMetaClassConstructorInit(ViolinLcdBacklight, IOService, )
OSDefineDefaultStructors(ViolinLcdBacklight, IOService)
#else
OSDefineMetaClassAndStructors(ViolinLcdBacklight, IOService)
#endif

static ViolinLcdBacklight *gLcdBacklight = nullptr;

namespace {
static void publishPerfPropsToBacklight()
{
    if (!gLcdBacklight) return;
    char buf[192] = {};
    const uint64_t mirq = (&xring_mali_job_irq_count != nullptr) ? xring_mali_job_irq_count : 0ULL;
    const uint64_t mwake = (&xring_mali_irq_wakes != nullptr) ? xring_mali_irq_wakes : 0ULL;
    const uint32_t mstorm = (&xring_mali_irq_storm_trips != nullptr) ? xring_mali_irq_storm_trips : 0u;
    const uint32_t mtpc = (&xring_mali_tpc_applied != nullptr) ? xring_mali_tpc_applied : 0u;
    snprintf(buf, sizeof(buf), "j=%llu w=%llu s=%u tpc=%u fb=w%u/%lluus t=%u",
             static_cast<unsigned long long>(mirq), static_cast<unsigned long long>(mwake),
             mstorm, mtpc, jinghu_fastfb_workers,
             static_cast<unsigned long long>(jinghu_fastfb_last_us), gActiveDvfsTier);
    gLcdBacklight->setProperty("violin-dpu-ro", gDpuRoStr);
    gLcdBacklight->setProperty("jinghu-perf-diag", buf);
}
} // namespace

/* =========================================================================
 * 5. Public C Entry Points
 * ========================================================================= */
extern "C" void sheng_cpufreq_probe(void)
{
    if (gDvfsStarted) return;
    gDvfsStarted = true;

    uint32_t mode = 2u;
    (void)PE_parse_boot_argn("xdvfs", &mode, sizeof(mode));
    gDvfsTargetMode = mode;
    if (mode == 0u) {
        printf("[VIOLIN_DVFS] disabled by xdvfs=0\n");
        return;
    }
    applyXringDvfs(mode);
}

extern "C" void jinghu_dvfs_poll_mali(void)
{
    if (gDvfsTargetMode == 0u || gGpuPostVoted || xring_mali_ready == 0u) return;
    gGpuPostVoted = true;
    dvfsEnsureMapped();
    if (!gCpuVoteVa) return;
    const uint32_t tgtGpu = (gActiveDvfsTier == 0u) ? 384u : ((gActiveDvfsTier == 1u) ? 806u : targetGpuMhzForMode(gDvfsTargetMode));
    uint32_t rbg = writeCpuArbDmd(gCpuVoteVa, 6u, tgtGpu);
    jinghu_dvfs_gpu_post_voted = rbg;
    printf("[VIOLIN_DVFS] GPU_POST_PWR tier=%u tgt=%uMHz rb=%uMHz\n", gActiveDvfsTier, tgtGpu, rbg);
}

extern "C" void jinghu_dvfs_touch_kick(void)
{
    if (!gDvfsWakeLock || __atomic_load_n(&jinghu_dvfs_mode, __ATOMIC_RELAXED) >= 2u) return;
    if (__atomic_exchange_n(&gDvfsTouchKick, 1u, __ATOMIC_ACQ_REL) == 0u) {
        IOLockLock(gDvfsWakeLock);
        IOLockWakeup(gDvfsWakeLock, const_cast<uint32_t *>(&gDvfsTouchKick), true);
        IOLockUnlock(gDvfsWakeLock);
    }
}

extern "C" void jinghu_dvfs_activity_kick(void)
{
    if (!gDvfsWakeLock || __atomic_load_n(&jinghu_dvfs_mode, __ATOMIC_RELAXED) >= 2u) return;
    static volatile uint64_t sWinStartAbs = 0ULL;
    static volatile uint32_t sWinCount = 0u;
    static uint64_t sWin50msAbs = 0ULL;
    if (__builtin_expect(sWin50msAbs == 0ULL, 0)) {
        nanoseconds_to_absolutetime(50000000ULL, &sWin50msAbs);
    }
    const uint64_t now = mach_absolute_time();
    const uint64_t start = __atomic_load_n(&sWinStartAbs, __ATOMIC_RELAXED);
    if (now < start || (now - start) > sWin50msAbs) {
        __atomic_store_n(&sWinStartAbs, now, __ATOMIC_RELAXED);
        __atomic_store_n(&sWinCount, 1u, __ATOMIC_RELAXED);
        return;
    }
    if (__atomic_add_fetch(&sWinCount, 1u, __ATOMIC_RELAXED) >= 10u) {
        __atomic_store_n(&sWinCount, 0u, __ATOMIC_RELAXED);
        jinghu_dvfs_touch_kick();
    }
}

extern "C" void jinghu_oled_set_refresh(uint32_t)
{
    /* Continuous Video-mode LCD @ 120 Hz: NEVER send OLED DSI CRI 0x2F/0x6C! */
}

extern "C" void sheng_backlight_display(bool on)
{
    /* Never blank LCD backlight in Boot 1 so screen is always visible. */
    __atomic_store_n(&gDisplayBlanked, on ? 0u : 1u, __ATOMIC_RELEASE);
    if (on) jinghu_dvfs_touch_kick();
}

extern "C" void jinghu_backlight_set_lid_blank(uint32_t) {}
extern "C" uint32_t jinghu_backlight_is_lid_blank(void) { return 0u; }
extern "C" uint32_t jinghu_backlight_is_display_blank(void) { return 0u; }

extern "C" void sheng_backlight_probe(void)
{
    /* Strictly read-only DPU 0xE7000000 snapshot for diagnostics (ZERO writes!) */
    {
        vm_offset_t dpuVa = ml_io_map(static_cast<vm_offset_t>(0xE7000000ULL), 0x14000u);
        if (dpuVa) {
            volatile uint8_t *dpu = reinterpret_cast<volatile uint8_t *>(dpuVa);
            const uint32_t sc0Ctl   = mmioRd32(dpu, 0x0300u);
            const uint32_t r9BaseLo = mmioRd32(dpu, 0x13034u);
            const uint32_t r9BaseHi = mmioRd32(dpu, 0x13038u);
            snprintf(gDpuRoStr, sizeof(gDpuRoStr),
                     "video_lcd sc0=%08x r9=%x_%08x", sc0Ctl, r9BaseHi, r9BaseLo);
            printf("[VIOLIN_DPU_RO] %s\n", gDpuRoStr);
        }
    }

    if (gLcdBacklight != nullptr) return;
    uint32_t blEn = 1u;
    (void)PE_parse_boot_argn("jinghu-backlight", &blEn, sizeof(blEn));
    if (blEn == 0u) {
        printf("[VIOLIN_BL] disabled by jinghu-backlight=0\n");
        return;
    }

    uint32_t ktzWr = 0u;
    (void)PE_parse_boot_argn("violin-ktz-bl", &ktzWr, sizeof(ktzWr));
    gKtzWriteEnabled = (ktzWr != 0u);

    uint16_t initLvl = kKtzDefault;
    ktzProbeReadOnly(&initLvl);
    jinghu_bl_dbv = initLvl;

    ViolinLcdBacklight *bl = OSTypeAlloc(ViolinLcdBacklight);
    if (!bl || !bl->init() || !bl->attach(IOService::getPlatform()) || !bl->startBacklight(initLvl)) {
        if (bl) bl->release();
        printf("[VIOLIN_BL] FAIL: service init/start failed\n");
        return;
    }
    gLcdBacklight = bl;
    publishPerfPropsToBacklight();
}

extern "C" int jinghu_fastfb_copy(volatile void *dst, uint64_t dstBytes, uint64_t dstStride,
                                  const void *src, uint64_t srcBytes, uint64_t srcStride,
                                  uint32_t width, uint32_t height, int flushSrc)
{
    fastFbLazyInit();
    if (!gFastFbEnabled || !dst || !src || width == 0u || height == 0u) return 0;

    const uint64_t rowBytes = static_cast<uint64_t>(width) * 4ULL;
    if (dstStride < rowBytes || srcStride < rowBytes) return 0;
    const uint64_t dstNeed = dstStride * static_cast<uint64_t>(height - 1u) + rowBytes;
    const uint64_t srcNeed = srcStride * static_cast<uint64_t>(height - 1u) + rowBytes;
    if (dstBytes < dstNeed || srcBytes < srcNeed) return 0;

    uint64_t t0 = 0, t1 = 0, freq = 0;
    __asm__ volatile("isb\n\tmrs %0, cntpct_el0" : "=r"(t0));

    FastFbJob job = {
        reinterpret_cast<uint8_t *>(const_cast<void *>(dst)),
        dstStride,
        reinterpret_cast<const uint8_t *>(src),
        srcStride,
        width,
        height,
        flushSrc
    };

    const uint32_t totalW = jinghu_fastfb_workers;
    if (totalW <= 1u || height < kFastFbStrips * 2u) {
        fastFbRunBand(job, 0u, 1u);
        __asm__ volatile("dsb oshst" ::: "memory");
    } else {
        IOLockLock(gFastFbLock);
        gFastFbJob = job;
        __atomic_store_n(&gFastFbNextStrip, 0u, __ATOMIC_RELEASE);
        gFastFbJobOpen = true;
        ++gFastFbGen;
        IOLockWakeup(gFastFbLock, &gFastFbGen, false);
        IOLockUnlock(gFastFbLock);

        for (;;) {
            uint32_t s = __atomic_fetch_add(&gFastFbNextStrip, 1u, __ATOMIC_ACQ_REL);
            if (s >= kFastFbStrips) break;
            fastFbRunBand(job, s, kFastFbStrips);
        }
        __asm__ volatile("dsb oshst" ::: "memory");

        IOLockLock(gFastFbLock);
        gFastFbJobOpen = false;
        while (__atomic_load_n(&gFastFbInFlight, __ATOMIC_ACQUIRE) != 0u) {
            IOLockSleep(gFastFbLock, const_cast<uint32_t *>(&gFastFbInFlight), THREAD_UNINT);
        }
        IOLockUnlock(gFastFbLock);
    }

    __asm__ volatile("dsb sy\n\tisb\n\tmrs %0, cntpct_el0\n\tmrs %1, cntfrq_el0" : "=r"(t1), "=r"(freq));
    uint64_t us = freq ? ((t1 - t0) * 1000000ULL) / freq : 0ULL;
    jinghu_fastfb_last_us = us;
    __atomic_add_fetch(&jinghu_fastfb_frames, 1ULL, __ATOMIC_RELAXED);
    return 1;
}
