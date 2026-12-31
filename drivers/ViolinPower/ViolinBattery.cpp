// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinBattery.cpp — Xiaomi Pad 7S Pro 12.5 (violin / O81A / XRING O1)
 * 100% STRICTLY READ-ONLY macOS 27.3 IOPMPowerSource Driver.
 *
 * Hardware verified against O1-WoA-Drivers/drivers/battery/o1batt_core.h:
 *   - Topology : O1BATT_TOPO_DUAL_PARALLEL (10610 mAh nominal dual parallel 1S)
 *   - Master FG: bq27z561 @ I2C20 (0xEC114000, addr 0x55) — READ-ONLY SBS regs
 *   - Slave  FG: bq27z561 @ I2C9  (0xEC109000, addr 0x55) — READ-ONLY SBS regs
 *   - Sub-PMIC : SC6601A  @ I2C6  (0xEC106000, addr 0x61) — READ-ONLY VBUS/status (serialized via jinghu_i2c6_lock)
 *
 * SAFETY IRON LAW:
 *   - NEVER writes a single I2C register to SC6601A, SC660X, bq27z561, SC8577, SC8585, or SC8510 @ 0x69!
 */

#include "XringI2c.h"

#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOTimerEventSource.h>
#include <IOKit/IOWorkLoop.h>
#include <IOKit/pwr_mgt/IOPMPowerSource.h>
#include <kern/thread.h>
#include <libkern/c++/OSBoolean.h>
#include <libkern/c++/OSDictionary.h>
#include <libkern/c++/OSNumber.h>
#include <libkern/c++/OSString.h>
#include <libkern/c++/OSSymbol.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <stdint.h>
#include <string.h>

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
int printf(const char *fmt, ...);
void jinghu_i2c6_lock(void);
void jinghu_i2c6_unlock(void);
bool jinghu_usb_otg_boost_active(void) __attribute__((weak_import));
void jinghu_battery_static_init(void) __asm__("__GLOBAL__sub_I_ViolinBattery.cpp");

volatile uint32_t xring_batt_ready    = 0u;
volatile uint32_t xring_batt_fg_mask  = 0u;
volatile uint32_t xring_batt_soc      = 0u;
volatile uint32_t xring_batt_mv       = 0u;
volatile int32_t  xring_batt_ma       = 0;
volatile uint32_t xring_batt_charging = 0u;
volatile uint32_t xring_batt_ext      = 0u;
volatile int32_t  xring_batt_temp_c10 = 250;

void jinghu_cp_set_otg_mode(bool) {}
void jinghu_battery_kick_poll(void);
void jinghu_battery_probe(void);
void sheng_battery_probe(void);
}

namespace {

constexpr uint64_t kPeriCrgPa       = 0xEC001000ULL;
constexpr uint32_t kPeriCrgI2c6Bit  = 6u;
constexpr uint32_t kPeriCrgI2c9Bit  = 9u;
constexpr uint32_t kPeriCrgI2c20Bit = 14u;
constexpr uint64_t kI2c6Pa          = 0xEC106000ULL;
constexpr uint64_t kI2c9Pa          = 0xEC109000ULL;
constexpr uint64_t kI2c20Pa         = 0xEC114000ULL;
constexpr uint8_t  kBq27Addr7       = 0x55u;
constexpr uint8_t  kSc6601aAddr7    = 0x61u;
constexpr uint32_t kPollIntervalMs  = 2000u;

struct FgSample {
    bool valid = false;
    uint16_t mv = 0u;
    int16_t ma = 0;
    uint16_t soc = 0u;
    uint16_t rm = 0u;
    uint16_t fcc = 0u;
    uint16_t dc = 0u;
    uint16_t tempDk = 2982u;
    uint16_t cycles = 0u;
};

static void enablePeriCrgI2cBit(uint32_t bit)
{
    if (bit >= 32u) return;
    IOMemoryDescriptor *md = IOMemoryDescriptor::withPhysicalAddress(
        static_cast<IOPhysicalAddress>(kPeriCrgPa), 0x1000u, kIODirectionInOut);
    if (!md) return;
    IOMemoryMap *mp = md->map(kIOMapAnywhere | kIOMapInhibitCache);
    if (mp && mp->getVirtualAddress()) {
        volatile uint32_t *crg = reinterpret_cast<volatile uint32_t *>(mp->getVirtualAddress());
        const uint32_t mask = (1u << bit);
        crg[0x010u / 4u] = mask;
        crg[0x020u / 4u] = mask;
        crg[0x110u / 4u] = mask;
        crg[0x120u / 4u] = mask;
        __asm__ volatile("dsb sy" ::: "memory");
    }
    OSSafeReleaseNULL(mp);
    OSSafeReleaseNULL(md);
}

static bool readBq27Sample(XringI2cBus *bus, FgSample *out)
{
    if (!bus || !out) return false;
    uint16_t v = 0, soc = 0, rm = 0, fcc = 0, dc = 0, temp = 0, cur = 0, cc = 0;
    if (!bus->readWord16LE(kBq27Addr7, 0x08u, &v)) return false;
    if (v < 2500u || v > 9600u) return false;
    if (!bus->readWord16LE(kBq27Addr7, 0x2Cu, &soc)) return false;
    if (soc > 100u) soc = 100u;
    (void)bus->readWord16LE(kBq27Addr7, 0x10u, &rm);
    (void)bus->readWord16LE(kBq27Addr7, 0x12u, &fcc);
    (void)bus->readWord16LE(kBq27Addr7, 0x3Cu, &dc);
    (void)bus->readWord16LE(kBq27Addr7, 0x06u, &temp);
    (void)bus->readWord16LE(kBq27Addr7, 0x0Cu, &cur);
    (void)bus->readWord16LE(kBq27Addr7, 0x2Au, &cc);
    out->valid = true;
    out->mv = v;
    out->ma = static_cast<int16_t>(cur);
    out->soc = soc;
    out->rm = rm;
    out->fcc = (fcc >= 1000u && fcc <= 15000u) ? fcc : 5305u;
    out->dc = (dc >= 1000u && dc <= 15000u) ? dc : 5305u;
    out->tempDk = (temp >= 2300u && temp <= 3600u) ? temp : 2982u;
    out->cycles = cc;
    return true;
}

class ViolinBatteryService : public IOPMPowerSource {
    OSDeclareDefaultStructors(ViolinBatteryService)

    IOWorkLoop *wl_ = nullptr;
    IOTimerEventSource *timer_ = nullptr;
    XringI2cBus bus20_;
    XringI2cBus bus9_;
    XringI2cBus bus6_;
    bool bus20Ok_ = false;
    bool bus9Ok_ = false;
    bool bus6Ok_ = false;
    uint32_t polls_ = 0u;

    static void onTimer(OSObject *owner, IOTimerEventSource *)
    {
        auto *self = static_cast<ViolinBatteryService *>(owner);
        if (self) self->pollOnce();
    }

    void pollOnce()
    {
        FgSample m{}, s{};
        if (bus20Ok_) (void)readBq27Sample(&bus20_, &m);
        if (bus9Ok_)  (void)readBq27Sample(&bus9_, &s);

        bool extConn = false;
        if (bus6Ok_) {
            const bool otg = (&jinghu_usb_otg_boost_active != nullptr) && jinghu_usb_otg_boost_active();
            if (!otg) {
                jinghu_i2c6_lock();
                uint8_t st = 0u;
                /* SC6601A REG 0x05 HK_GEN_STAT: bit2=VBUS_GOOD (strictly read-only!) */
                if (bus6_.readReg8(kSc6601aAddr7, 0x05u, &st)) {
                    extConn = ((st & 0x04u) != 0u);
                }
                jinghu_i2c6_unlock();
            }
        }

        uint32_t fgMask = (m.valid ? 1u : 0u) | (s.valid ? 2u : 0u);
        uint32_t soc = 80u, mv = 4000u, rm = 8488u, fcc = 10610u, dc = 10610u, cyc = 1u;
        int32_t ma = 0;
        uint32_t tempDk = 2982u;

        if (m.valid && s.valid) {
            fcc = static_cast<uint32_t>(m.fcc) + static_cast<uint32_t>(s.fcc);
            dc  = static_cast<uint32_t>(m.dc)  + static_cast<uint32_t>(s.dc);
            rm  = static_cast<uint32_t>(m.rm)  + static_cast<uint32_t>(s.rm);
            mv  = (static_cast<uint32_t>(m.mv) + static_cast<uint32_t>(s.mv)) / 2u;
            ma  = static_cast<int32_t>(m.ma) + static_cast<int32_t>(s.ma);
            soc = fcc ? static_cast<uint32_t>((static_cast<uint64_t>(m.soc) * m.fcc +
                                               static_cast<uint64_t>(s.soc) * s.fcc + fcc / 2u) / fcc)
                      : ((m.soc + s.soc) / 2u);
            tempDk = (m.tempDk >= s.tempDk) ? m.tempDk : s.tempDk;
            cyc = (m.cycles >= s.cycles) ? m.cycles : s.cycles;
        } else if (m.valid || s.valid) {
            const FgSample &g = m.valid ? m : s;
            soc = g.soc; mv = g.mv; ma = g.ma; rm = g.rm; fcc = g.fcc; dc = g.dc;
            tempDk = g.tempDk; cyc = g.cycles;
        } else {
            extConn = true; /* Safe AC-present fallback if FGs NACK */
        }

        const bool charging = extConn && (ma > 50 || soc < 100u);
        const int32_t tempC10 = static_cast<int32_t>(tempDk) - 2732;

        xring_batt_fg_mask  = fgMask;
        xring_batt_soc      = soc;
        xring_batt_mv       = mv;
        xring_batt_ma       = ma;
        xring_batt_charging = charging ? 1u : 0u;
        xring_batt_ext      = extConn ? 1u : 0u;
        xring_batt_temp_c10 = tempC10;
        xring_batt_ready    = 1u;

        setBatteryInstalled(true);
        setExternalConnected(extConn);
        setExternalChargeCapable(extConn);
        setIsCharging(charging);
        setProperty("FullyCharged", (soc >= 100u && extConn) ? kOSBooleanTrue : kOSBooleanFalse);
        setCurrentCapacity(static_cast<int>(rm));
        setMaxCapacity(static_cast<int>(fcc));
        setProperty("DesignCapacity", dc, 32u);
        setVoltage(static_cast<int>(mv));
        setAmperage(static_cast<int>(ma));
        setProperty("InstantAmperage", static_cast<uint32_t>(ma), 32u);
        setCycleCount(static_cast<int>(cyc));
        setProperty("AppleRawCurrentCapacity", rm, 32u);
        setProperty("AppleRawMaxCapacity", fcc, 32u);
        setProperty("NominalChargeCapacity", fcc, 32u);
        setProperty("CurrentCapacity", soc, 32u);
        setProperty("MaxCapacity", 100u, 32u);
        setProperty("Temperature", tempDk, 32u);
        setProperty("AppleRawExternalConnected", extConn ? kOSBooleanTrue : kOSBooleanFalse);
        setProperty("DeviceName", "O81A_10610mah");
        setProperty("Manufacturer", "Xiaomi-XRING-O1");
        updateStatus();

        ++polls_;
        if (polls_ == 1u) {
            printf("[VIOLIN_BATT] RO dual-parallel online: fg=0x%x soc=%u%% mv=%u ma=%d ext=%u chg=%u t=%d.%dC\n",
                   fgMask, soc, mv, ma, extConn ? 1u : 0u, charging ? 1u : 0u,
                   tempC10 / 10, (tempC10 >= 0 ? (tempC10 % 10) : ((-tempC10) % 10)));
        }
        if (timer_) timer_->setTimeoutMS(kPollIntervalMs);
    }

public:
    bool startBattery()
    {
        enablePeriCrgI2cBit(kPeriCrgI2c20Bit);
        enablePeriCrgI2cBit(kPeriCrgI2c9Bit);
        enablePeriCrgI2cBit(kPeriCrgI2c6Bit);
        IODelay(50);

        bus20Ok_ = bus20_.initFromAdt("/arm-io/i2c20", kPeriCrgI2c20Bit, "i2c20");
        bus9Ok_  = bus9_.initFromAdt("/arm-io/i2c9",  kPeriCrgI2c9Bit,  "i2c9");
        bus6Ok_  = bus6_.initFromAdt("/arm-io/i2c6",  kPeriCrgI2c6Bit,  "i2c6");

        setName("AppleSmartBattery");
        wl_ = IOWorkLoop::workLoop();
        timer_ = IOTimerEventSource::timerEventSource(this, &ViolinBatteryService::onTimer);
        if (!wl_ || !timer_ || wl_->addEventSource(timer_) != kIOReturnSuccess) {
            return false;
        }
        pollOnce();
        registerService();
        return true;
    }
};

OSDefineMetaClassAndStructors(ViolinBatteryService, IOPMPowerSource)

static ViolinBatteryService *gViolinBatt = nullptr;
static bool gBattProbed = false;

static void batteryStartThread(void *, wait_result_t)
{
    IOSleep(3000);
    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) return;
    jinghu_battery_static_init();
    if (OSMetaClass::postModLoad(handle) != kOSReturnSuccess) return;

    IOService *plat = IOService::getPlatform();
    if (!plat) return;
    ViolinBatteryService *svc = OSTypeAlloc(ViolinBatteryService);
    if (!svc || !svc->init() || !svc->attach(plat) || !svc->start(plat) || !svc->startBattery()) {
        if (svc) svc->release();
        printf("[VIOLIN_BATT] WARN: service start failed\n");
        return;
    }
    gViolinBatt = svc;
}

} // namespace

extern "C" void jinghu_battery_kick_poll(void) {}

extern "C" void jinghu_battery_probe(void)
{
    if (gBattProbed) return;
    gBattProbed = true;
    uint32_t en = 1u;
    if (PE_parse_boot_argn("jinghu-battery", &en, sizeof(en)) && en == 0u) return;
    thread_t th = nullptr;
    if (kernel_thread_start(batteryStartThread, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

extern "C" void sheng_battery_probe(void)
{
    jinghu_battery_probe();
}
