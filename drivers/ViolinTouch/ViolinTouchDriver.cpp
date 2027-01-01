// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinTouchDriver.cpp — XNU kernel driver for Xiaomi Pad 7S Pro (violin / O81A)
 * Novatek NT36536 TDDI Cascade touchscreen on XRING O1 SPI9 (0xE1507000).
 *
 * Security fence:
 *   - All secure SPI9 clocks, resets, and pinctrl go strictly through ARM FF-A v1.0
 *     direct requests to xsp1 (part_id = 0x8001) and EL3 SMC FID_SPI_MISC_PINCTRL.
 *   - Firmware must be supplied separately at build time.
 * Adapted from liang1228/UniXNU-violin for the O81A THP scan and macOS HID path.
 */

#include <IOKit/IODeviceMemory.h>
#include <IOKit/IOLib.h>
#include <kern/thread.h>
#include <pexpert/pexpert.h>
#include <pexpert/device_tree.h>
#include <stdint.h>
#include <string.h>

#include "XringFfaCore.h"
#include "XringSpi9Core.h"
#include "ViolinFrames.hpp"
#include "ViolinXnu.hpp"

extern "C" {
void kprintf(const char *fmt, ...);

extern const uint8_t violin_nvt_fw_blob[];
extern const uint32_t violin_nvt_fw_size;
violin::Mailbox violin_touch_box = {};
volatile uint32_t violin_touch_hid_reports = 0u;
static bool gTouchThreadStarted = false;

/* Live diagnostic telemetry */
volatile uint32_t violin_touch_stage = 0u;
volatile uint32_t violin_touch_ready = 0u;
volatile uint32_t violin_touch_frames = 0u;
volatile uint32_t violin_touch_bad_frames = 0u;
volatile uint32_t violin_touch_irq_count = 0u;
volatile uint32_t violin_touch_contacts_seen = 0u;

} // extern "C"

namespace
{

constexpr uint32_t kDwGpioDdr = 0x04u;
constexpr uint32_t kDwGpioDr0 = 0x08u; /* pins 0..15 with write-enable mask in [31:16] */
constexpr uint32_t kDwGpioDr1 = 0x0Cu; /* pins 16..31 with write-enable mask in [31:16] */
constexpr uint32_t kDwGpioExtPort = 0x50u;

// Latch O81A GPIO_076 falling edges locally, with delivery masked as in
// the board's WoA driver. Do not take over an active, unmasked interrupt.
constexpr uint32_t kTouchBit = 1u << XRING_TOUCH_IRQ_GPIO_BIT;
constexpr unsigned kIntEn = 0x30 / 4, kIntMask = 0x34 / 4, kEdge = 0x38 / 4;
constexpr unsigned kPolarity = 0x3c / 4, kRawStatus = 0x44 / 4, kEoi = 0x4c / 4;
static bool latchTouchEdges(volatile uint32_t *gpio)
{
    if ((gpio[kIntEn] & kTouchBit) && !(gpio[kIntMask] & kTouchBit)) return false;
    gpio[kIntMask] = gpio[kIntMask] | kTouchBit;
    gpio[kEdge] = gpio[kEdge] | kTouchBit;
    gpio[kPolarity] = gpio[kPolarity] & ~kTouchBit;
    gpio[kEoi] = kTouchBit;
    gpio[kIntEn] = gpio[kIntEn] | kTouchBit;
    __asm__ volatile("dsb sy" ::: "memory");
    return (gpio[kIntEn] & gpio[kIntMask] & gpio[kEdge] & ~gpio[kPolarity] & kTouchBit) != 0;
}

struct XnuSpi9Hw {
    volatile uint32_t *spiRegs;
    volatile uint32_t *gpio2Regs;
    uint32_t sampleDelay;
};

void xnuGpio2SetBit(XnuSpi9Hw *hw, uint32_t bit, int high)
{
    uint32_t reg = (bit >= 16u) ? kDwGpioDr1 : kDwGpioDr0;
    uint32_t sub = (bit >= 16u) ? (bit - 16u) : bit;
    uint32_t val = (1u << (sub + 16u)) | ((high ? 1u : 0u) << sub);
    hw->gpio2Regs[reg / 4u] = val;
    __asm__ volatile("dsb sy" ::: "memory");
}

void xnuSmcCall(uint64_t a0, uint64_t a1, uint64_t a2, uint64_t a3, uint64_t a4, uint64_t a5, uint64_t a6,
                uint64_t a7, uint64_t out[8], void *)
{
    register uint64_t x0 __asm__("x0") = a0;
    register uint64_t x1 __asm__("x1") = a1;
    register uint64_t x2 __asm__("x2") = a2;
    register uint64_t x3 __asm__("x3") = a3;
    register uint64_t x4 __asm__("x4") = a4;
    register uint64_t x5 __asm__("x5") = a5;
    register uint64_t x6 __asm__("x6") = a6;
    register uint64_t x7 __asm__("x7") = a7;
    __asm__ volatile("smc #0"
                     : "+r"(x0), "+r"(x1), "+r"(x2), "+r"(x3), "+r"(x4), "+r"(x5), "+r"(x6), "+r"(x7)
                     :
                     : "memory");
    out[0] = x0;
    out[1] = x1;
    out[2] = x2;
    out[3] = x3;
    out[4] = x4;
    out[5] = x5;
    out[6] = x6;
    out[7] = x7;
}

uint32_t spi9Rd32(void *ctx, uint32_t off)
{
    auto *hw = static_cast<XnuSpi9Hw *>(ctx);
    uint32_t v = hw->spiRegs[off / 4u];
    __asm__ volatile("dsb ld" ::: "memory");
    return v;
}

void spi9Wr32(void *ctx, uint32_t off, uint32_t val)
{
    auto *hw = static_cast<XnuSpi9Hw *>(ctx);
    // Only this controller uses the O81A Novatek sample point.
    if (off == XRING_DW_SPI_RX_SAMPLE_DLY) val = hw->sampleDelay;
    hw->spiRegs[off / 4u] = val;
    __asm__ volatile("dsb st" ::: "memory");
}

void spi9SetCs(void *ctx, int asserted)
{
    auto *hw = static_cast<XnuSpi9Hw *>(ctx);
    /* GPIO_080 (bit 16 on dw_gpio2) is active-low CS via XRING bit-masked DR1 (0x0C) */
    xnuGpio2SetBit(hw, XRING_SPI9_CS_GPIO_BIT, asserted ? 0 : 1);
}

void spi9DelayUs(void *, uint32_t us)
{
    IODelay(us);
}

int nvtBusXfer(void *ctx, const uint8_t *tx, uint8_t *rx, size_t len)
{
    auto *spi = static_cast<XringSpi9 *>(ctx);
    if (!rx || len <= NVT36536_EVENT_HDR_LEN) return xring_spi9_xfer(spi, tx, rx, len);

    // Full scans only. Count outstanding words, so neither FIFO can fill up.
    // For each received batch queue the next batch without a status read per byte.
    if (!spi->initialized || !tx || spi->fifo_len < 2 || spi->fifo_len > 64 ||
        len > NVT36536_EVENT_HDR_LEN + NVT36536_MAX_FRAME_LEN + 2u)
        return -1;
    auto &ops = spi->ops;
    auto *reg = static_cast<XnuSpi9Hw *>(ops.ctx)->spiRegs;
    const unsigned window = spi->fifo_len / 2;
    const unsigned data = XRING_DW_SPI_DR / 4, status = XRING_DW_SPI_SR / 4;
    for (unsigned i = 0; i < spi->fifo_len && (reg[status] & XRING_SPI_SR_RFNE); ++i)
        (void)reg[data];
    if ((reg[status] & (XRING_SPI_SR_RFNE | XRING_SPI_SR_BUSY | XRING_SPI_SR_TFE)) != XRING_SPI_SR_TFE)
        return -2;

    ops.set_cs(ops.ctx, 1);
    IODelay(2);
    size_t sent = 0, received = 0;
    unsigned stalls = 0;
    while (received < len) {
        size_t stop = received + window;
        if (stop > len) stop = len;
        while (sent < stop)
            reg[data] = tx[sent++];
        const unsigned available = reg[XRING_DW_SPI_RXFLR / 4];
        if (available > sent - received) break; // unexpected FIFO state, discard this scan
        if (!available) {
            if (++stalls > XRING_SPI_POLL_LIMIT) break;
            continue;
        }
        stalls = 0;
        for (unsigned j = 0; j < available; ++j)
            rx[received++] = static_cast<uint8_t>(reg[data]);
    }
    bool drained = false;
    for (unsigned wait = 0; wait < XRING_SPI_POLL_LIMIT; ++wait) {
        if ((reg[status] & (XRING_SPI_SR_TFE | XRING_SPI_SR_BUSY)) == XRING_SPI_SR_TFE) {
            drained = true;
            break;
        }
    }
    __asm__ volatile("dsb sy" ::: "memory");
    IODelay(2);
    ops.set_cs(ops.ctx, 0);
    return drained && received == len ? 0 : -2;
}

void nvtBusDelayMs(void *, unsigned ms)
{
    if (ms > 0u) IOSleep(ms);
}

void scanTouch(XnuSpi9Hw &hw, unsigned baudr, unsigned orient, Nvt36536Chip *chip,
               violin::NVT_THP_TRACKER *tracker, uint8_t *frameBuf)
{
    struct XringSpi9 spi{};
    struct XringSpi9Ops spiOps = {spi9Rd32, spi9Wr32, spi9SetCs, spi9DelayUs, &hw};
    struct Nvt36536Bus nvtBus = {nvtBusXfer, nvtBusDelayMs, &spi};

    /* Try endian_bit=1 first (matching spi-dw-core.c is_spi_dma), fallback to endian_bit=0 if ID fails */
    int idRc = -1;
    int endianUsed = 1;
    for (int tryEndian = 1; tryEndian >= 0; --tryEndian) {
        int spiRc = xring_spi9_init(&spi, &spiOps, baudr, tryEndian);
        kprintf("[VIOLIN_TOUCH] spi9_init(endian=%d,baudr=%u) rc=%d idr=0x%08x ver=0x%08x fifo=%u\n", tryEndian,
                baudr, spiRc, spi.idr, spi.version, spi.fifo_len);
        if (spiRc != 0) continue;
        memset(chip, 0, sizeof(*chip));
        chip->bus = &nvtBus;
        idRc = nvt36536_identify(chip);
        if (idRc == NVT36536_OK) {
            endianUsed = tryEndian;
            break;
        }
    }
    if (idRc != NVT36536_OK || !chip->is_cascade || chip->event_buf != NVT36536_EVENT_BUF_THP) {
        kprintf("[VIOLIN_TOUCH] FAIL: NVT-36536 identify failed\n");
        return;
    }

    violin_touch_stage = 5u;
    struct Nvt36536Fw fw = {};
    int parseRc = nvt36536_fw_parse(&fw, violin_nvt_fw_blob, violin_nvt_fw_size);
    kprintf("[VIOLIN_TOUCH] fw_parse rc=%d size=%u ver=0x%02x casc2=%u parts=%u\n", parseRc, violin_nvt_fw_size,
            fw.fw_ver, fw.cascade_2nd_header, fw.count);
    if (parseRc != NVT36536_OK || fw.fw_ver != 0x17u || fw.cascade_2nd_header != 1u || fw.count != 16u) {
        return;
    }

    violin_touch_stage = 6u;
    int dlRc = nvt36536_download_firmware(chip, &fw);
    kprintf("[VIOLIN_TOUCH] fw_download rc=%d attempt=%u stage=%u\n", dlRc, chip->dl_attempt, chip->dl_stage);
    if (dlRc != NVT36536_OK) {
        return;
    }

    violin_touch_stage = 7u;
    struct Nvt36536FwInfo info;
    if (nvt36536_get_fw_info(chip, &info) != NVT36536_OK || info.pid != 0x59A0u || info.fw_ver != fw.fw_ver) {
        kprintf("[VIOLIN_TOUCH] FAIL: controller firmware identity\n");
        return;
    }
    int c1 = nvt36536_set_custom_cmd(chip, 0x19u, 0x01u); /* idle baseline update */
    // Normal scan as used by o1_nvt_setup. Mode 2 is Android's locked scan.
    int c2 = nvt36536_set_custom_cmd(chip, 0x01u, 0x01u);
    kprintf("[VIOLIN_TOUCH] setup: fw_ver=0x%02x grid=%ux%u flen=%u cmds=(%d,%d) endian=%d orient=%u\n",
            info.fw_ver, info.x_num, info.y_num, info.frame_len, c1, c2, endianUsed, orient);

    // Existing O81A drivers poll the THP stream even after nonzero command
    // status. Transport errors are fatal. Require live, verified scans below.
    if ((c1 != NVT36536_OK && c1 != NVT36536_ERR_TIMEOUT) ||
        (c2 != NVT36536_OK && c2 != NVT36536_ERR_TIMEOUT)) {
        return;
    }
    violin::Frames frames;
    const bool latched = latchTouchEdges(hw.gpio2Regs);
    unsigned idlePolls = 0u;

    for (;;) {
        const bool edge = latched && (hw.gpio2Regs[kRawStatus] & kTouchBit);
        if (edge) {
            hw.gpio2Regs[kEoi] = kTouchBit;
            __asm__ volatile("dsb sy" ::: "memory");
        }
        const unsigned irqLevel = (hw.gpio2Regs[kDwGpioExtPort / 4u] & kTouchBit) ? 1u : 0u;
        if (edge || !irqLevel) {
            __atomic_add_fetch(&violin_touch_irq_count, 1u, __ATOMIC_RELAXED);
        } else if (++idlePolls < 16u) {
            IOSleep(1u);
            continue;
        }
        idlePolls = 0u;

        int rdRc = nvt36536_read_thp_frame(chip, frameBuf, NVT36536_EVENT_HDR_LEN + NVT36536_MAX_FRAME_LEN);
        if (rdRc != NVT36536_OK) {
            __atomic_add_fetch(&violin_touch_bad_frames, 1u, __ATOMIC_RELAXED);
            IOSleep(4u);
            continue;
        }

        struct Nvt36536FrameMeta meta = {};
        auto status = frames.parse(frameBuf, NVT36536_EVENT_HDR_LEN + chip->frame_len, meta);
        if (status == violin::Frames::Bad) {
            __atomic_add_fetch(&violin_touch_bad_frames, 1u, __ATOMIC_RELAXED);
            IOSleep(4u);
            continue;
        }

        if (status == violin::Frames::Duplicate) {
            IOSleep(2u);
            continue;
        }

        uint32_t fc = __atomic_add_fetch(&violin_touch_frames, 1u, __ATOMIC_RELAXED);
        // Frames::parse already checked the checksum, matrix coverage, type,
        // dimensions and scan number. Never feed an unchanging startup image.
        if (fc == 1u) continue;
        if (fc == 2u) {
            violin_touch_stage = 8u;
            __atomic_store_n(&violin_touch_ready, 1u, __ATOMIC_RELEASE);
        }
        int n = violin::decode(violin_touch_box, violin_ms(), tracker, frameBuf, orient);
        if (n >= 0) violin_touch_input_ready();
        if (n > 0 && __atomic_add_fetch(&violin_touch_contacts_seen, 1u, __ATOMIC_RELAXED) == 1u)
            kprintf("[VIOLIN_TOUCH] first contact published\n");
        IOSleep((n > 0 || irqLevel == 0u) ? 1u : 2u);
    }
}

void violinTouchThread(void *, wait_result_t)
{
    /* Wait briefly for early display/storage/HID attach to settle */
    IOSleep(2500u);

    unsigned isQemu = 0u;
    PE_parse_boot_argn("violin_qemu", &isQemu, sizeof(isQemu));
    if (isQemu != 0u) {
        kprintf("[VIOLIN_TOUCH] QEMU mode: skipping physical SPI9/FF-A touch bring-up\n");
        thread_terminate(current_thread());
        return;
    }

    // Row 0 is at the bottom of the panel.
    unsigned orient = 4u;
    PE_parse_boot_argn("touch-orient", &orient, sizeof(orient));
    // Same O81A divider policy as WoA. The existing board cap still applies.
    unsigned baudr = 2u;
    PE_parse_boot_argn("spi9-baudr", &baudr, sizeof(baudr));

    violin_touch_stage = 1u;
    struct XringFfaClient ffa{};
    int ffaRc = xring_ffa_init(&ffa, xnuSmcCall, nullptr);
    kprintf("[VIOLIN_TOUCH] ffa_init rc=%d ver=0x%x sender=0x%x dest=0x%x\n", ffaRc, ffa.version, ffa.sender_id,
            ffa.dest_id);
    if (ffaRc != 0) {
        thread_terminate(current_thread());
        return;
    }

    violin_touch_stage = 2u;
    const uint64_t gpioPageBase = XRING_DW_GPIO2_PHYS_BASE & ~0xFFFULL;
    const uint64_t gpioPageOff = XRING_DW_GPIO2_PHYS_BASE & 0xFFFULL;
    IODeviceMemory *gpioMem = IODeviceMemory::withRange(gpioPageBase, 0x1000ULL);
    IODeviceMemory *spiMem = IODeviceMemory::withRange(XRING_SPI9_PHYS_BASE, XRING_SPI9_MMIO_SIZE);
    IOMemoryMap *gpioMap = gpioMem ? gpioMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    IOMemoryMap *spiMap = spiMem ? spiMem->map(kIOMapAnywhere | kIOMapInhibitCache) : nullptr;
    OSSafeReleaseNULL(gpioMem);
    OSSafeReleaseNULL(spiMem);
    if (!gpioMap || !spiMap || !gpioMap->getVirtualAddress() || !spiMap->getVirtualAddress()) {
        kprintf("[VIOLIN_TOUCH] FAIL: MMIO map failed\n");
        OSSafeReleaseNULL(gpioMap);
        OSSafeReleaseNULL(spiMap);
        thread_terminate(current_thread());
        return;
    }

    XnuSpi9Hw hw = {
        reinterpret_cast<volatile uint32_t *>(spiMap->getVirtualAddress()),
        reinterpret_cast<volatile uint32_t *>(gpioMap->getVirtualAddress() + gpioPageOff),
        0u,
    };

    /* Configure GPIO_080 (CS) as output HIGH and GPIO_076 (IRQ) as input BEFORE pinctrl/clocks */
    spi9SetCs(&hw, 0);
    uint32_t ddr = hw.gpio2Regs[kDwGpioDdr / 4u];
    ddr |= (1u << XRING_SPI9_CS_GPIO_BIT);
    ddr &= ~(1u << XRING_TOUCH_IRQ_GPIO_BIT);
    hw.gpio2Regs[kDwGpioDdr / 4u] = ddr;
    __asm__ volatile("dsb sy" ::: "memory");
    spi9SetCs(&hw, 1);
    IODelay(2u);
    uint32_t csLo = (hw.gpio2Regs[kDwGpioExtPort / 4u] >> XRING_SPI9_CS_GPIO_BIT) & 1u;
    spi9SetCs(&hw, 0);
    IODelay(2u);
    uint32_t csHi = (hw.gpio2Regs[kDwGpioExtPort / 4u] >> XRING_SPI9_CS_GPIO_BIT) & 1u;
    kprintf("[VIOLIN_TOUCH] gpio2_cs_check lo=%u hi=%u ext=0x%x ddr=0x%x\n", csLo, csHi,
            hw.gpio2Regs[kDwGpioExtPort / 4u], hw.gpio2Regs[kDwGpioDdr / 4u]);

    violin_touch_stage = 3u;
    uint64_t clkDiv = 0;
    int pwrRc = xring_spi9_secure_power_up(&ffa, &clkDiv);
    baudr = violin::baud(clkDiv, baudr);
    if (pwrRc != 0 || !baudr) {
        kprintf("[VIOLIN_TOUCH] FAIL: SPI clock or power unavailable (rc=%d)\n", pwrRc);
        OSSafeReleaseNULL(gpioMap);
        OSSafeReleaseNULL(spiMap);
        thread_terminate(current_thread());
        return;
    }

    violin_touch_stage = 4u;
    hw.sampleDelay = baudr >> 1;
    auto *chip = static_cast<struct Nvt36536Chip *>(IOMallocZero(sizeof(struct Nvt36536Chip)));
    auto *tracker = static_cast<violin::NVT_THP_TRACKER *>(IOMallocZero(sizeof(violin::NVT_THP_TRACKER)));
    auto *frameBuf =
        static_cast<uint8_t *>(IOMallocZero(NVT36536_EVENT_HDR_LEN + NVT36536_MAX_FRAME_LEN + 64u));
    if (!chip || !tracker || !frameBuf) {
        kprintf("[VIOLIN_TOUCH] FAIL: IOMallocZero failed\n");
    } else {
        scanTouch(hw, baudr, orient, chip, tracker, frameBuf);
    }
    // The worker normally lives for the whole boot. A failed setup must
    // release its maps and allocations before terminating the thread.
    if (chip) IOFree(chip, sizeof(*chip));
    if (tracker) IOFree(tracker, sizeof(*tracker));
    if (frameBuf) IOFree(frameBuf, NVT36536_EVENT_HDR_LEN + NVT36536_MAX_FRAME_LEN + 64u);
    OSSafeReleaseNULL(gpioMap);
    OSSafeReleaseNULL(spiMap);
    thread_terminate(current_thread());
}

} // namespace

// The early display callback only checks the board. Start SPI9 after HID starts.
extern "C" bool violin_touch_allowed(void)
{
    violin::Options o;
    PE_parse_boot_argn("offline-hid-input", &o.input, sizeof(o.input));
    PE_parse_boot_argn("offline-hid-home", &o.home, sizeof(o.home));
    PE_parse_boot_argn("touch", &o.touch, sizeof(o.touch));
    PE_parse_boot_argn("touch-hid", &o.hid, sizeof(o.hid));
    PE_parse_boot_argn("touch-split", &o.split, sizeof(o.split));
    PE_parse_boot_argn("touch-orient", &o.orient, sizeof(o.orient));
    PE_parse_boot_argn("violin-multi", &o.multi, sizeof(o.multi));
    unsigned qemu = 0;
    PE_parse_boot_argn("violin_qemu", &qemu, sizeof(qemu));
    DTEntry root = nullptr;
    const void *data = nullptr;
    unsigned size = 0;
    return !qemu && o.enabled() && violin_nvt_fw_size == 253952u &&
           SecureDTLookupEntry(nullptr, "/", &root) == kSuccess &&
           SecureDTGetProperty(root, "compatible", &data, &size) == kSuccess && violin::matches(data, size);
}

extern "C" void native_touch_probe(void)
{
    kprintf("[VIOLIN_TOUCH] O81A preflight=%u, waiting for HID\n", violin_touch_allowed() ? 1u : 0u);
}

extern "C" bool violin_touch_start(void)
{
    if (!violin_touch_allowed()) return false;
    if (__atomic_exchange_n(&gTouchThreadStarted, true, __ATOMIC_ACQ_REL)) return true;
    thread_t thread = nullptr;
    if (kernel_thread_start(violinTouchThread, nullptr, &thread) != KERN_SUCCESS) {
        __atomic_store_n(&gTouchThreadStarted, false, __ATOMIC_RELEASE);
        kprintf("[VIOLIN_TOUCH] kernel_thread_start failed\n");
        return false;
    }
    thread_deallocate(thread);
    return true;
}
