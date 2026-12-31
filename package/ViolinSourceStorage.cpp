// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinSourceStorage.cpp — Xiaomi Pad 7S Pro 12.5 (violin / O81A / XRING O1)
 * macOS 27.3 (26C5035r) native storage, watchdog, and Video-mode LCD display coordinator.
 *
 * CRITICAL VIOLIN HARDWARE INVARIANT (verified against display_kmdod_violin/o1disp.c):
 *   - Panel: 12.5" 3200x2136 Dual-DSI DSC LCD in CONTINUOUS VIDEO MODE @ 120 Hz.
 *   - Active RCH9 GOP framebuffer: 0x29BFF000.
 *   - Scene0 bit18 is set even in Video mode on violin (scene0=0x01840200):
 *     NEVER poke CMD-mode scene flush/start regs (0x304/0x308/0x310) and NEVER enable RCH9 TBU!
 *   - NativeGOPPresenter writes directly into 0x29BFF000 via 6-worker parallel WC jinghu_fastfb_copy()
 *     terminated by `dsb oshst`, which DPU scans out immediately at 120 Hz with zero risk of underflow.
 */

#include <IOKit/IOBufferMemoryDescriptor.h>
#include <IOKit/IODeviceTreeSupport.h>
#include <IOKit/IOLib.h>
#include <IOKit/IOLocks.h>
#include <IOKit/IOMemoryDescriptor.h>
#include <IOKit/IOPlatformExpert.h>
#include <IOKit/IOService.h>
#include <IOKit/storage/IOBlockStorageDevice.h>
#include <kern/sched_prim.h>
#include <kern/thread.h>
#include <libkern/OSKextLib.h>
#include <mach/kmod.h>
#include <pexpert/pexpert.h>
#include <string.h>

#include "XringUfsRoot.h"
#include "XringMaliCsf.h"

extern kmod_info_t g_kernel_kmod_info;

extern "C" {
void kprintf(const char *fmt, ...);
int printf(const char *fmt, ...);
vm_offset_t ml_io_map(vm_offset_t phys_addr, vm_size_t size);
void halt_all_cpus(boolean_t reboot);

volatile uint64_t jinghu_dpu_tbu_flips = 0ULL;
volatile uint64_t jinghu_dpu_tbu_hits = 0ULL;
volatile uint64_t jinghu_dpu_tbu_misses = 0ULL;
volatile uint32_t jinghu_dpu_tbu_faults = 0u;
volatile uint32_t jinghu_dpu_tbu_fault_dbg = 0u;
volatile uint32_t jinghu_dpu_tbu_fault_st = 0u;
volatile uint64_t jinghu_dpu_irq_count = 0ULL;
volatile uint32_t jinghu_dpu_irq_attached = 0u;

extern volatile uint32_t armcpu_smp_requested;
extern volatile uint32_t armcpu_smp_running;
extern volatile uint64_t armcpu_timer_interrupts;
extern volatile uint64_t armcpu_ipi_interrupts;
extern volatile uint32_t armcpu_smp_step[16];
extern volatile int sheng_software_aes_state;
extern volatile int sheng_ethernet_state;
extern volatile uint64_t violin_ram_overlay_resident_pages;
extern volatile uint32_t xring_mali_stage;
extern volatile uint32_t xring_mali_ready;
extern volatile uint32_t xring_mali_hw_live;
extern volatile uint32_t xring_mali_gpu_id;
extern volatile uint32_t xring_mali_selftest_ok;
extern volatile uint32_t xring_mali_accel_published;
extern volatile uint32_t xring_mali_submits;
extern volatile uint32_t xring_mali_clients;
extern volatile uint32_t xring_mali_live_bo_count;
extern volatile uint64_t xring_mali_live_bo_bytes;
extern volatile uint64_t xring_mali_tiler_bytes;
extern volatile uint32_t xring_mali_bo_free_busy;

extern volatile uint32_t native_legacy_swap_accepted_count;
extern volatile uint32_t native_legacy_swap_rejected_count;
extern volatile uint32_t native_legacy_rej_reason;
extern volatile uint32_t native_legacy_frame_count;
extern volatile uint64_t native_legacy_rej_surfaces[4];
extern volatile uint32_t native_legacy_rej_state[3];
extern volatile uint32_t native_legacy_rej_options[3];
extern volatile uint32_t native_legacy_rej_size[2];
extern volatile uint32_t native_legacy_rej_rects[2][4];
extern volatile uint64_t native_legacy_rej_surface[7];
extern volatile uint32_t jinghu_touch_stage;
extern volatile uint32_t jinghu_touch_frames;
extern volatile uint32_t jinghu_touch_contacts;
extern volatile int jinghu_touch_error;
extern volatile uint32_t native_touch_hid_reports;
extern volatile uint32_t jinghu_usb_stage;
extern volatile uint32_t jinghu_usb_irqs;
extern volatile uint32_t jinghu_usb_ports;
extern volatile uint32_t jinghu_usb_devs;
extern volatile uint32_t jinghu_usb_portsc1;
extern volatile uint32_t jinghu_usb_portsc2;
extern volatile uint32_t jinghu_usb_vbus_ext;
extern volatile uint32_t jinghu_usb_db_calls;
extern volatile uint32_t jinghu_usb_trb_rewrites;
extern volatile uint32_t jinghu_oled_hz;
extern volatile uint32_t jinghu_bl_stage;
extern volatile uint32_t jinghu_bl_dbv;
extern volatile uint32_t jinghu_bl_reqs;
extern volatile uint32_t jinghu_bl_errs;
extern volatile uint32_t jinghu_dvfs_mode;
extern volatile uint32_t jinghu_dvfs_ddr_mbps;
extern volatile uint32_t jinghu_dvfs_cpu_mhz[5];
extern volatile uint32_t jinghu_dvfs_gpu_post_voted;
extern volatile uint64_t jinghu_fastfb_frames;
extern volatile uint64_t jinghu_fastfb_last_us;
extern volatile uint32_t jinghu_fastfb_workers;
extern volatile uint32_t xring_pcie1_stats[4];
extern volatile uint32_t xring_wifi_diag[6];
extern volatile uint32_t xring_wifinet_diag[6];
extern volatile uint32_t xring_batt_ready;
extern volatile uint32_t xring_batt_fg_mask;
extern volatile uint32_t xring_batt_soc;
extern volatile uint32_t xring_batt_mv;
extern volatile int32_t  xring_batt_ma;
extern volatile uint32_t xring_batt_charging;
extern volatile uint32_t xring_batt_ext;
extern volatile int32_t  xring_batt_temp_c10;
extern volatile uint32_t jinghu_btn_stage;
extern volatile uint32_t jinghu_btn_raw;
extern volatile uint32_t jinghu_btn_events;
extern volatile uint64_t jinghu_rtc_epoch;
extern volatile uint32_t jinghu_rtc_reads;
extern volatile uint32_t jinghu_rtc_writes;
extern size_t xring_bt_format_diag(char *out, size_t cap) __attribute__((weak_import));
extern void jinghu_dvfs_activity_kick(void) __attribute__((weak_import));

extern "C" char PE_builtin_boot_args[] =
    "no-lc=1 ci-mps=0 vm_compression_limit=163840 "
    "exec-env=iconservicesagent:CI_ENABLE_MPS=0 "
    "disable-jobs=com.apple.ReportMemoryException,com.apple.routined "
    "vmm-hide=adid,fairplayd,fairplaydeviceidentityd,akd,accountsd,amsaccountsd,"
    "amsengagementd,storeaccountd,appstoreagent,appstored,storeuid,"
    "cloudd,cdpd,AppleIDSettings,apsd,identityservicesd,imagent,"
    "corebrightnessd,sharingd,rapportd,ControlCenter";
extern void jinghu_dvfs_poll_mali(void);
extern bool xring_mali_scanout_init(void);

void jinghu_ioblockstoragedevice_init(void) __asm__("__GLOBAL__sub_I_IOBlockStorageDevice.cpp");
void jinghu_ufs_root_init(void) __asm__("__GLOBAL__sub_I_JinghuUfsRoot.cpp");
void jinghu_ram_block_init(void) __asm__("__GLOBAL__sub_I_NativeRamBlock.cpp");

volatile uint32_t jinghu_wdt_kicks = 0;
volatile uint32_t jinghu_dpu_frames = 0;
volatile uint32_t jinghu_dpu_fails = 0;
}

namespace {

constexpr uint64_t kXringDwApbWdt0Phys = 0xEC00C000ULL;
constexpr uint32_t kDwApbWdtCrrOffset  = 0x0Cu;
constexpr uint32_t kDwApbWdtRestartKey = 0x76u;

static const OSMetaClass *gStorageParent = nullptr;
static bool gStorageAttempted = false;
static bool gWdtThreadStarted = false;
static bool gHbThreadStarted = false;

static void xringWdtKickThread(void *, wait_result_t)
{
    vm_offset_t va = ml_io_map(static_cast<vm_offset_t>(kXringDwApbWdt0Phys), static_cast<vm_size_t>(0x1000ULL));
    if (va == 0) {
        printf("[VIOLIN_WDT] WARN: ml_io_map(0xEC00C000) failed\n");
        return;
    }
    volatile uint32_t *crr = reinterpret_cast<volatile uint32_t *>(va + kDwApbWdtCrrOffset);
    printf("[VIOLIN_WDT] DW_APB_WDT0 feeder online (PA=0xEC00C000 VA=0x%llx period=30s)\n",
           static_cast<unsigned long long>(va));
    for (;;) {
        *crr = kDwApbWdtRestartKey;
        __asm__ volatile("dsb sy" ::: "memory");
        __atomic_fetch_add(&jinghu_wdt_kicks, 1u, __ATOMIC_RELEASE);
        IOSleep(30000);
    }
}

static void startXringWdtFeederIfRequested()
{
    if (gWdtThreadStarted) return;
    uint32_t wdtKick = 1u;
    PE_parse_boot_argn("xring-wdt-kick", &wdtKick, sizeof(wdtKick));
    if (wdtKick == 0u) return;
    gWdtThreadStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(xringWdtKickThread, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

static void violinHeartbeatThread(void *, wait_result_t)
{
    uint32_t diagRebootSec = 0u;
    PE_parse_boot_argn("jinghu-diag-reboot", &diagRebootSec, sizeof(diagRebootSec));
    uint32_t elapsed = 0u;
    for (;;) {
        IOSleep(10000);
        elapsed += 10u;
        printf("[VIOLIN_HB] t=%us smp=%u/%u tirq=%llu aes=%d eth=%d fb=%llu mali=st%u/hw%u/st%u/ac%u/cl%u/sub%u/flt%u/fop%u/tun%u/mk0x%x bo=%u(%lluM) til=%lluM bsy=%u ovl=%llu\n",
               elapsed,
               armcpu_smp_running, armcpu_smp_requested,
               static_cast<unsigned long long>(armcpu_timer_interrupts),
               sheng_software_aes_state, sheng_ethernet_state,
               static_cast<unsigned long long>(jinghu_fastfb_frames),
               xring_mali_stage, xring_mali_hw_live, xring_mali_selftest_ok,
               xring_mali_accel_published, xring_mali_clients, xring_mali_submits,
               xring_mali_faults, xring_mali_metal_diag.foreign_opens,
               xring_mali_metal_diag.tunnel_calls, xring_mali_metal_diag.last_mark,
               xring_mali_live_bo_count,
               static_cast<unsigned long long>(xring_mali_live_bo_bytes >> 20),
               static_cast<unsigned long long>(xring_mali_tiler_bytes >> 20),
               xring_mali_bo_free_busy,
               static_cast<unsigned long long>(violin_ram_overlay_resident_pages));
        if (native_legacy_swap_accepted_count != 0u || native_legacy_swap_rejected_count != 0u ||
            native_legacy_frame_count != 0u) {
            printf("[VIOLIN_DISP_HB] t=%us ok=%u rej=%u frm=%u r=%u dim=%ux%u\n",
                   elapsed,
                   native_legacy_swap_accepted_count, native_legacy_swap_rejected_count,
                   native_legacy_frame_count, native_legacy_rej_reason,
                   native_legacy_rej_size[0], native_legacy_rej_size[1]);
        }
        if (jinghu_usb_stage != 0u) {
            printf("[VIOLIN_IO_HB] t=%us usb=st%u/irq%u/db%u/rw%u/p%u/d%u/vext%u/p1=0x%x/p2=0x%x\n",
                   elapsed,
                   jinghu_usb_stage, jinghu_usb_irqs, jinghu_usb_db_calls, jinghu_usb_trb_rewrites,
                   jinghu_usb_ports, jinghu_usb_devs,
                   jinghu_usb_vbus_ext, jinghu_usb_portsc1, jinghu_usb_portsc2);
        }
        jinghu_dvfs_poll_mali();
        printf("[VIOLIN_PERF_HB] t=%us lcd=%uHz bl=st%u/0x%04x/r%u/e%u dvfs=m%u/cpu(%u,%u,%u,%u)/ddr%u/gp%u fastfb=w%u/f%llu/%lluus\n",
               elapsed,
               jinghu_oled_hz,
               jinghu_bl_stage, jinghu_bl_dbv, jinghu_bl_reqs, jinghu_bl_errs,
               jinghu_dvfs_mode,
               jinghu_dvfs_cpu_mhz[0], jinghu_dvfs_cpu_mhz[1],
               jinghu_dvfs_cpu_mhz[2], jinghu_dvfs_cpu_mhz[3],
               jinghu_dvfs_ddr_mbps, jinghu_dvfs_gpu_post_voted,
               jinghu_fastfb_workers,
               static_cast<unsigned long long>(jinghu_fastfb_frames),
               static_cast<unsigned long long>(jinghu_fastfb_last_us));
        printf("[VIOLIN_WIFI_HB] t=%us wifi=(%08x,%08x,%08x,%08x) wdiag=sc(%u/%u/%u)/bss%u/bcn%u/prb%u/rx(%u,%u)/nv(%u,%u)/f%08x wnet=r%u/sq(%u,%u)/sr(%u,%u)/ev%u/se%u/l(%u,%u)/pa(%u,%u)\n",
               elapsed,
               xring_pcie1_stats[0], xring_pcie1_stats[1],
               xring_pcie1_stats[2], xring_pcie1_stats[3],
               xring_wifi_diag[0] & 0xFFFFu, xring_wifi_diag[0] >> 16,
               xring_wifi_diag[1] & 0xFFFFu, xring_wifi_diag[1] >> 16,
               xring_wifi_diag[2] & 0xFFFFu, xring_wifi_diag[2] >> 16,
               xring_wifi_diag[3] & 0xFFFFu, xring_wifi_diag[3] >> 16,
               xring_wifi_diag[4] & 0xFFFFu, xring_wifi_diag[4] >> 16,
               xring_wifi_diag[5],
               xring_wifinet_diag[0],
               xring_wifinet_diag[1] & 0xFFFFu, xring_wifinet_diag[1] >> 16,
               xring_wifinet_diag[2] & 0xFFFFu, xring_wifinet_diag[2] >> 16,
               xring_wifinet_diag[3] & 0xFFFFu, xring_wifinet_diag[3] >> 16,
               xring_wifinet_diag[4] & 0xFFFFu, xring_wifinet_diag[4] >> 16,
               xring_wifinet_diag[5] & 0xFFFFu, xring_wifinet_diag[5] >> 16);
        if (xring_bt_format_diag != nullptr) {
            char btDiag[448];
            btDiag[0] = '\0';
            if (xring_bt_format_diag(btDiag, sizeof(btDiag)) > 0u) {
                printf("[VIOLIN_BT_HB] t=%us %s\n", elapsed, btDiag);
            }
        }
        printf("[VIOLIN_PWR_HB] t=%us batt=r%u/fg0x%x/soc%u%%/mv%u/ma%d/chg%u/ext%u/t%d.%dC btn=st%u/raw0x%02x/ev%u rtc=%llu(r%u/w%u)\n",
               elapsed,
               xring_batt_ready, xring_batt_fg_mask, xring_batt_soc,
               xring_batt_mv, xring_batt_ma, xring_batt_charging, xring_batt_ext,
               xring_batt_temp_c10 / 10,
               (xring_batt_temp_c10 >= 0 ? (xring_batt_temp_c10 % 10) : ((-xring_batt_temp_c10) % 10)),
               jinghu_btn_stage, jinghu_btn_raw, jinghu_btn_events,
               static_cast<unsigned long long>(jinghu_rtc_epoch), jinghu_rtc_reads, jinghu_rtc_writes);
        if (elapsed == 10u) {
            uint32_t noLc = 0;
            char vmmHide[256] = {};
            PE_parse_boot_argn("no-lc", &noLc, sizeof(noLc));
            bool hasVmm = PE_parse_boot_arg_str("vmm-hide", vmmHide, sizeof(vmmHide));
            printf("[VIOLIN_HB] smp_steps=%u,%u,%u,%u,%u,%u,%u,%u,%u,%u gpu_id=0x%08x no_lc=%u vmm_hide=%u\n",
                   armcpu_smp_step[0], armcpu_smp_step[1], armcpu_smp_step[2], armcpu_smp_step[3],
                   armcpu_smp_step[4], armcpu_smp_step[5], armcpu_smp_step[6], armcpu_smp_step[7],
                   armcpu_smp_step[8], armcpu_smp_step[9], xring_mali_gpu_id,
                   noLc, hasVmm ? static_cast<unsigned>(strlen(vmmHide)) : 0u);
        }
        if (diagRebootSec != 0u && elapsed >= diagRebootSec) {
            printf("[VIOLIN_HB] jinghu-diag-reboot=%us reached; triggering clean PSCI warm reboot\n",
                   diagRebootSec);
            xring_mali_csf_prepare_reboot();
            IOSleep(200);
            halt_all_cpus(TRUE);
        }
    }
}

static void startViolinHeartbeat()
{
    if (gHbThreadStarted) return;
    gHbThreadStarted = true;
    thread_t th = nullptr;
    if (kernel_thread_start(violinHeartbeatThread, nullptr, &th) == KERN_SUCCESS && th != nullptr) {
        thread_deallocate(th);
    }
}

static void startDataDisk(IOService *provider)
{
    IORegistryEntry *map = IORegistryEntry::fromPath("/chosen/memory-map", gIODTPlane);
    const bool hasSeed = map != nullptr &&
                         (map->getProperty("PackedRAMDisk") != nullptr || map->getProperty("RAMDisk") != nullptr);
    OSSafeReleaseNULL(map);
    if (!hasSeed) {
        printf("[VIOLIN_STORAGE] no RAMDisk / PackedRAMDisk seed in /chosen/memory-map\n");
        return;
    }
    IOService *disk = OSDynamicCast(IOService, OSMetaClass::allocClassWithName("NativeRamBlock"));
    if (!disk) {
        panic("ViolinSourceStorage: cannot allocate NativeRamBlock");
    }
    const char *step = !disk->init() ? "init" : !disk->attach(provider) ? "attach" : !disk->start(provider) ? "start" : nullptr;
    if (step) {
        panic("ViolinSourceStorage: NativeRamBlock %s failed", step);
    }
    printf("[VIOLIN_STORAGE] NativeRamBlock Data disk started\n");
}

} // namespace

/*
 * Continuous Video-mode LCD scanout hooks:
 *   - jinghu_dpu_tbu_flip() unconditionally returns 0 so NativeGOPPresenter uses
 *     6-worker parallel WC jinghu_fastfb_copy() + `dsb oshst` directly into 0x29BFF000.
 *   - NEVER pokes DPU CMD-mode scene flush/start registers (0x304/0x308/0x310)!
 */
extern "C" int jinghu_dpu_tbu_flip(IOMemoryDescriptor *, uint32_t, uint32_t, uint64_t)
{
    return 0;
}

extern "C" void jinghu_dpu_copy_begin(void)
{
}

extern "C" void jinghu_dpu_copy_end(void)
{
    __atomic_add_fetch(&jinghu_dpu_frames, 1u, __ATOMIC_RELAXED);
    if (&jinghu_dvfs_activity_kick != nullptr) {
        jinghu_dvfs_activity_kick();
    }
}

extern "C" const OSMetaClass *native_source_storage_parent(void)
{
    if (!gStorageParent) {
        panic("ViolinSourceStorage: metaclass initialized before IOStorageFamily");
    }
    return gStorageParent;
}

extern "C" void native_exit_trace(int pid, const char *name, int status)
{
    const bool interesting = name != nullptr && (
        strcmp(name, "WindowServer") == 0 ||
        strcmp(name, "loginwindow") == 0 ||
        strcmp(name, "SecurityAgent") == 0 ||
        strcmp(name, "clocksyncd") == 0 ||
        strcmp(name, "opendirectoryd") == 0 ||
        strcmp(name, "configd") == 0 ||
        strncmp(name, "Installer-Progr", 15) == 0);
    if (interesting) {
        printf("[VIOLIN_EXIT] pid=%d name=%s status=0x%x\n", pid, name ? name : "?", status);
    } else if (pid <= 64 || (status != 0 && (status & 0x7f) != 0)) {
        kprintf("[VIOLIN_EXIT] pid=%d name=%s status=0x%x\n", pid, name ? name : "?", status);
    }
}

struct NativeUfsStoreRun {
    uint64_t rel;
    uint32_t blocks;
    void *dst;
};

extern "C" int native_ufs_store_read(uint64_t block, uint32_t count, void *dst);

extern "C" int native_ufs_store_readv(const NativeUfsStoreRun *runs, uint32_t count)
{
    if (!runs) return 0;
    for (uint32_t i = 0; i < count; ++i) {
        if (runs[i].blocks == 0u) continue;
        if (!native_ufs_store_read(runs[i].rel, runs[i].blocks, runs[i].dst)) {
            return 0;
        }
    }
    return 1;
}

extern "C" void native_source_storage_start(void)
{
    startXringWdtFeederIfRequested();
    printf("[VIOLIN_DPU] Continuous VIDEO-mode LCD (3200x2136 @ 120Hz, RCH9 FB=0x29BFF000) -> FastFB WC scanout; CMD-mode flush & TBU permanently disabled\n");
    startViolinHeartbeat();

    unsigned enabled = 0;
    if (!PE_parse_boot_argn("native-source-storage", &enabled, sizeof(enabled)) || enabled != 1 || gStorageAttempted) {
        return;
    }
    gStorageAttempted = true;

    printf("[VIOLIN_STORAGE] starting XRING O1 macOS 27.3 source storage (dynamic unixnu/linux GPT)\n");
    OSReturn status = OSKextLoadKextWithIdentifier("com.apple.iokit.IOStorageFamily");
    if (status != kOSReturnSuccess) {
        panic("ViolinSourceStorage: IOStorageFamily load failed 0x%x", status);
    }
    const OSSymbol *name = OSSymbol::withCString("IOBlockStorageDevice");
    gStorageParent = name ? OSMetaClass::getMetaClassWithName(name) : nullptr;
    if (name) name->release();
    if (!gStorageParent || gStorageParent->getClassSize() != sizeof(IOBlockStorageDevice)) {
        panic("ViolinSourceStorage: original IOBlockStorageDevice size %u != compiled %lu",
              gStorageParent ? gStorageParent->getClassSize() : 0u,
              static_cast<unsigned long>(sizeof(IOBlockStorageDevice)));
    }

    status = OSKextLoadKextWithIdentifier("com.apple.filesystems.apfs");
    if (status != kOSReturnSuccess) {
        panic("ViolinSourceStorage: APFS load failed 0x%x", status);
    }

    void *handle = OSMetaClass::preModLoad(g_kernel_kmod_info.name);
    if (!handle) {
        panic("ViolinSourceStorage: OSMetaClass::preModLoad failed");
    }
    jinghu_ioblockstoragedevice_init();
    jinghu_ufs_root_init();
    jinghu_ram_block_init();
    status = OSMetaClass::postModLoad(handle);
    if (status != kOSReturnSuccess) {
        panic("ViolinSourceStorage: OSMetaClass::postModLoad failed 0x%x", status);
    }

    OSDictionary *matching = IOService::serviceMatching("IOPlatformExpertDevice");
    IOService *provider = matching ? IOService::waitForMatchingService(matching, 5000000000ULL) : nullptr;
    OSSafeReleaseNULL(matching);
    if (!provider) {
        panic("ViolinSourceStorage: IOPlatformExpertDevice unavailable");
    }

    if (!xring_ufs_root_start(provider)) {
        panic("ViolinSourceStorage: xring_ufs_root_start failed");
    }
    printf("[VIOLIN_STORAGE] XringUfsRoot online: %u verified RO windows\n", xring_ufs_root_windows);

    startDataDisk(provider);

    unsigned maliEn = 0;
    if (PE_parse_boot_argn("xring-mali", &maliEn, sizeof(maliEn)) && maliEn != 0u) {
        bool scanoutOk = xring_mali_scanout_init();
        printf("[VIOLIN_STORAGE] starting XRING O1 Immortalis-G925 MC16 KMD (XringMaliCsf, scanout_sync=%u)\n",
               scanoutOk ? 1u : 0u);
        xring_mali_csf_start(provider);
        jinghu_dvfs_poll_mali();
    }
}
