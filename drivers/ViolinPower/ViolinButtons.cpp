// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinButtons.cpp — Xiaomi Pad 7S Pro 12.5 (violin / O81A / XRING O1)
 * Physical Power & Volume +/- Buttons + PMIC Hardware RTC over Non-Secure SPMI Ch1.
 *
 * Strictly scoped to verified XRING O1 SPMI Ch1 registers (< 0x2000 NS fence):
 *   - Buttons: TOP_REG_PCTRL_STATUS3 (0x0E04, active-LOW bits 3/4/5)
 *   - RTC    : 0x0228..0x022B (RO), 0x0230 / 0x0239..0x023C / 0x0244 (RW allowlist)
 *   - ZERO unverified board-specific GPIO/I2C4/I2C5 probes in Boot 1!
 */

#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <stdint.h>

extern "C" {
int printf(const char *fmt, ...);
int jinghu_spmi_ch1_read8(uint16_t reg, uint8_t *outVal);
int jinghu_spmi_ch1_write8(uint16_t reg, uint8_t val);
int jinghu_spmi_ch1_read_n(uint16_t reg, uint8_t *outBuf, uint32_t bc);
int jinghu_spmi_ch1_write_n(uint16_t reg, const uint8_t *inBuf, uint32_t bc);
void armdt_platform_clock_register(int (*read)(uint64_t *seconds), void (*set)(uint64_t seconds)) __attribute__((weak_import));
void clock_initialize_calendar(void);
void jinghu_dvfs_touch_kick(void) __attribute__((weak_import));
void jinghu_npu_probe(void);

volatile uint32_t jinghu_btn_stage  = 0u;
volatile uint32_t jinghu_btn_raw    = 0xFFu;
volatile uint32_t jinghu_btn_mask   = 0u;
volatile uint32_t jinghu_btn_events = 0u;
volatile uint64_t jinghu_rtc_epoch  = 0ULL;
volatile uint32_t jinghu_rtc_reads  = 0u;
volatile uint32_t jinghu_rtc_writes = 0u;

volatile uint32_t jinghu_hall_stage      = 0u;
volatile uint32_t jinghu_hall_lid_raw    = 1u;
volatile uint32_t jinghu_hall_table_raw  = 1u;
volatile uint32_t jinghu_hall_lid_closed = 0u;
volatile uint32_t jinghu_hall_events     = 0u;
volatile uint32_t jinghu_dock_mask       = 0x7Fu;
volatile uint32_t jinghu_dock_present    = 0u;
volatile uint32_t jinghu_sc9625_ok       = 0u;
volatile uint32_t jinghu_sc9625_id       = 0xFFu;
volatile uint32_t jinghu_cam_wldo_ok     = 0u;
volatile uint32_t jinghu_cam_wldo_id     = 0xFFu;
volatile uint32_t jinghu_cam_wldo_en     = 0u;
volatile uint32_t jinghu_cam_pmic_m6     = 0u;
volatile uint32_t jinghu_cam_pmic_h2     = 0u;
volatile uint32_t jinghu_fp_irq_raw      = 0u;
volatile uint32_t jinghu_fp_spi1_tee     = 1u;
}

namespace {

constexpr uint16_t kRegPctrlStatus3 = 0x0E04u;
constexpr uint8_t  kBitVolDown      = (1u << 3);
constexpr uint8_t  kBitVolUp        = (1u << 4);
constexpr uint8_t  kBitPower        = (1u << 5);
constexpr uint8_t  kBitsAll         = kBitVolDown | kBitVolUp | kBitPower;

constexpr uint32_t kRepPower        = (1u << 1);
constexpr uint32_t kRepVolUp        = (1u << 2);
constexpr uint32_t kRepVolDown      = (1u << 3);
constexpr uint32_t kRepLockPulse    = (1u << 4);
constexpr uint32_t kRepLockDown     = (1u << 4) | (1u << 5);
constexpr uint32_t kLongPressTicks  = 28u;

constexpr uint16_t kPmicRtcTime0        = 0x0228u;
constexpr uint16_t kPmicSwReloadRtcEn   = 0x0230u;
constexpr uint16_t kPmicSwReloadRtcCfg0 = 0x0239u;
constexpr uint16_t kPmicSwRtcCntEn      = 0x0244u;
constexpr uint32_t kPmicRtcMinEpoch     = 1700000000u;
constexpr uint32_t kPmicRtcMaxEpoch     = 4100000000u;

static bool gStarted = false;
static void (*volatile gSinkFn)(void *, uint32_t) = nullptr;
static void *volatile gSinkCtx = nullptr;

static inline uint32_t decodeLe32(const uint8_t b[4])
{
    return static_cast<uint32_t>(b[0]) |
           (static_cast<uint32_t>(b[1]) << 8) |
           (static_cast<uint32_t>(b[2]) << 16) |
           (static_cast<uint32_t>(b[3]) << 24);
}

static uint32_t rawToReportMask(uint8_t raw)
{
    uint8_t pressed = static_cast<uint8_t>((~raw) & kBitsAll);
    uint32_t mask = 0u;
    if (pressed & kBitPower)   mask |= kRepPower;
    if (pressed & kBitVolUp)   mask |= kRepVolUp;
    if (pressed & kBitVolDown) mask |= kRepVolDown;
    return mask;
}

static void buttonsWorker(void *, wait_result_t)
{
    IOSleep(2500);
    jinghu_btn_stage = 1u;

    uint8_t initRaw = 0x39u;
    int rc = -1;
    for (unsigned i = 0; i < 10u; ++i) {
        rc = jinghu_spmi_ch1_read8(kRegPctrlStatus3, &initRaw);
        if (rc == 0) break;
        IOSleep(100);
    }
    if (rc != 0) {
        jinghu_btn_stage = 0xE0u;
        printf("[VIOLIN_BTN] WARN: SPMI PCTRL_STATUS3(0x0E04) read failed rc=%d\n", rc);
        thread_terminate(current_thread());
        return;
    }

    jinghu_btn_raw = initRaw;
    uint32_t ignoreUntilRelease = rawToReportMask(initRaw);
    uint32_t stableMask = 0u;
    uint32_t candMask = 0u;
    uint32_t candTicks = 0u;
    uint32_t powerHeldTicks = 0u;
    bool powerLongSent = false;
    uint32_t reportedMask = 0u;
    jinghu_btn_stage = 2u;
    printf("[VIOLIN_BTN] SPMI Ch1 online PCTRL_STATUS3(0x0E04)=0x%02x ignore=0x%x\n",
           static_cast<unsigned>(initRaw), ignoreUntilRelease);

    for (;;) {
        uint8_t raw = initRaw;
        if (jinghu_spmi_ch1_read8(kRegPctrlStatus3, &raw) == 0) {
            jinghu_btn_raw = raw;
            uint32_t cur = rawToReportMask(raw);
            ignoreUntilRelease &= cur;
            cur &= ~ignoreUntilRelease;

            if (cur == candMask) {
                if (candTicks < 4u) ++candTicks;
            } else {
                candMask = cur;
                candTicks = 1u;
            }
            if (candTicks >= 2u) {
                stableMask = candMask;
            }

            if (stableMask & kRepPower) {
                ++powerHeldTicks;
                if (powerHeldTicks >= kLongPressTicks && !powerLongSent) {
                    powerLongSent = true;
                }
            } else if (powerHeldTicks > 0u) {
                if (!powerLongSent) {
                    auto cb = __atomic_load_n(&gSinkFn, __ATOMIC_ACQUIRE);
                    auto ctx = __atomic_load_n(&gSinkCtx, __ATOMIC_ACQUIRE);
                    if (cb) {
                        cb(ctx, kRepLockDown);
                        IOSleep(35);
                        cb(ctx, kRepLockPulse);
                    }
                    __atomic_fetch_add(&jinghu_btn_events, 1u, __ATOMIC_RELAXED);
                }
                powerHeldTicks = 0u;
                powerLongSent = false;
            }

            uint32_t outMask = stableMask & ~kRepPower;
            if ((stableMask & kRepPower) != 0u && powerLongSent) {
                outMask |= kRepPower;
            }
            if (outMask != reportedMask) {
                reportedMask = outMask;
                jinghu_btn_mask = reportedMask;
                __atomic_fetch_add(&jinghu_btn_events, 1u, __ATOMIC_RELAXED);
                auto cb = __atomic_load_n(&gSinkFn, __ATOMIC_ACQUIRE);
                auto ctx = __atomic_load_n(&gSinkCtx, __ATOMIC_ACQUIRE);
                if (cb) cb(ctx, reportedMask);
            }
        }
        IOSleep(25);
    }
}

static int violinPmicRtcRead(uint64_t *outSeconds)
{
    if (!outSeconds) return -1;
    uint8_t rawA[4] = {}, rawB[4] = {};
    for (unsigned attempt = 0u; attempt < 4u; ++attempt) {
        if (jinghu_spmi_ch1_read_n(kPmicRtcTime0, rawA, 4u) != 0) return -2;
        if (jinghu_spmi_ch1_read_n(kPmicRtcTime0, rawB, 4u) != 0) return -2;
        uint32_t eA = decodeLe32(rawA);
        uint32_t eB = decodeLe32(rawB);
        if (eA >= kPmicRtcMinEpoch && eA <= kPmicRtcMaxEpoch &&
            eB >= kPmicRtcMinEpoch && eB <= kPmicRtcMaxEpoch &&
            eB >= eA && (eB - eA) <= 1u) {
            *outSeconds = static_cast<uint64_t>(eB);
            __atomic_store_n(&jinghu_rtc_epoch, static_cast<uint64_t>(eB), __ATOMIC_RELEASE);
            __atomic_fetch_add(&jinghu_rtc_reads, 1u, __ATOMIC_RELAXED);
            return 0;
        }
        IODelay(100);
    }
    return -3;
}

static void violinPmicRtcSet(uint64_t seconds)
{
    if (seconds < kPmicRtcMinEpoch || seconds > kPmicRtcMaxEpoch) return;
    uint8_t cntEn = 0u;
    if (jinghu_spmi_ch1_read8(kPmicSwRtcCntEn, &cntEn) == 0 && (cntEn & 1u) == 0u) {
        (void)jinghu_spmi_ch1_write8(kPmicSwRtcCntEn, static_cast<uint8_t>(cntEn | 1u));
    }
    const uint32_t tgt = static_cast<uint32_t>(seconds);
    const uint8_t le4[4] = {
        static_cast<uint8_t>(tgt & 0xFFu),
        static_cast<uint8_t>((tgt >> 8) & 0xFFu),
        static_cast<uint8_t>((tgt >> 16) & 0xFFu),
        static_cast<uint8_t>((tgt >> 24) & 0xFFu),
    };
    if (jinghu_spmi_ch1_write_n(kPmicSwReloadRtcCfg0, le4, 4u) != 0) return;
    if (jinghu_spmi_ch1_write8(kPmicSwReloadRtcEn, 1u) != 0) return;
    IODelay(40);
    uint64_t verify = 0ULL;
    if (violinPmicRtcRead(&verify) == 0) {
        __atomic_fetch_add(&jinghu_rtc_writes, 1u, __ATOMIC_RELAXED);
    }
}

static void initPmicRtcOnce()
{
    static bool sRtcInited = false;
    if (sRtcInited) return;
    sRtcInited = true;
    uint32_t rtcEn = 1u;
    if (PE_parse_boot_argn("jinghu-rtc", &rtcEn, sizeof(rtcEn)) && rtcEn == 0u) return;
    if (&armdt_platform_clock_register != nullptr) {
        armdt_platform_clock_register(violinPmicRtcRead, violinPmicRtcSet);
    }
    uint64_t ep = 0ULL;
    if (violinPmicRtcRead(&ep) == 0) {
        clock_initialize_calendar();
        printf("[VIOLIN_RTC] PASS: PMIC SPMI Ch1 RTC online epoch=%llu\n",
               static_cast<unsigned long long>(ep));
    }
}

} // namespace

extern "C" void native_buttons_set_sink(void (*cb)(void *, uint32_t), void *ctx)
{
    __atomic_store_n(&gSinkCtx, ctx, __ATOMIC_RELEASE);
    __atomic_store_n(&gSinkFn, cb, __ATOMIC_RELEASE);
}

extern "C" int jinghu_buttons_trigger_fp_unlock(void) { return -19; }

extern "C" void jinghu_buttons_probe(void)
{
    initPmicRtcOnce();
    jinghu_npu_probe();
    uint32_t dis = 0u;
    if (PE_parse_boot_argn("jinghu-buttons", &dis, sizeof(dis)) && dis == 0u) return;
    if (gStarted) return;
    gStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(buttonsWorker, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" void sheng_buttons_probe(void)
{
    jinghu_buttons_probe();
}
