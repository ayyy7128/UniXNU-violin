// SPDX-License-Identifier: BSD-2-Clause-Patent
/*
 * ViolinBoardStubs.cpp — Clean zero-hardware-touch stubs for Xiaomi Pad 7S Pro (violin / O81A)
 * Boot 1 one-shot bring-up:
 *   - Touch (Novatek NT36536): stubbed unless the board library selects VIOLIN_NT36536
 *   - Pogo (Nanosic WN8030 O81A): cleanly stubbed (NEVER flashes O80 FW onto O81A!)
 *   - Audio (AUD0): cleanly stubbed (ZERO CS35L45 / CS35L43 pokes!)
 *   - DP Alt-Mode, Stylus/Dock, Camera, Fingerprint: cleanly stubbed in Boot 1.
 */

#include <stdint.h>
#include <stddef.h>
#include <libkern/libkern.h>

extern "C" {

/* Legacy probe counters remain available in both builds. */
volatile uint32_t jinghu_touch_stage        = 0u;
volatile uint32_t jinghu_touch_frames       = 0u;
volatile uint32_t jinghu_touch_contacts     = 0u;
volatile int      jinghu_touch_error        = 0;
volatile uint32_t jinghu_touch_sclk_khz     = 0u;
volatile uint32_t jinghu_touch_full_frame   = 0u;
#ifndef VIOLIN_NT36536
volatile uint32_t native_touch_seq          = 0u;
volatile uint32_t native_touch_count        = 0u;
volatile uint32_t native_touch_hid_reports  = 0u;
volatile int      native_touch_xs[12]       = {};
volatile int      native_touch_ys[12]       = {};
volatile int      native_touch_ids[12]      = {};
void native_touch_set_sink(void (*cb)(void *), void *ctx) { (void)cb; (void)ctx; }
void native_touch_probe(void) {}
#endif
void jinghu_touch_probe(void) {}
void sheng_touch_probe(void) {}
void jinghu_touch_fod_set_mode(uint32_t) {}
uint32_t jinghu_touch_fod_get_state(void) { return 0u; }

/* Audio stubs (violin AUD0 deferred to Boot 2) */
volatile uint32_t jinghu_audio_stage        = 0u;
volatile uint32_t jinghu_audio_pa_mask      = 0u;
volatile uint32_t jinghu_audio_dsp_mask     = 0u;
volatile uint32_t jinghu_audio_adsp_ok      = 0u;
volatile uint32_t jinghu_audio_mldo7_ok     = 0u;
volatile uint32_t jinghu_audio_starts       = 0u;
volatile uint32_t jinghu_audio_periods      = 0u;
volatile int32_t  jinghu_audio_err          = 0;
void jinghu_audio_probe(void) {}
void sheng_audio_probe(void) {}

/* Pogo / Stylus / Dock stubs (NEVER upload O80 FW onto O81A!) */
volatile uint32_t jinghu_dock_tx_state      = 0u;
volatile uint32_t jinghu_pogo_stage         = 0u;
volatile uint32_t jinghu_pogo_attached      = 0u;
volatile uint32_t jinghu_pogo_frames        = 0u;
volatile uint32_t jinghu_pogo_boot_id       = 0u;
volatile uint32_t native_stylus_seq         = 0u;
volatile uint32_t native_stylus_hid_reports = 0u;
volatile uint32_t native_stylus_flags       = 0u;
volatile uint32_t native_stylus_x           = 0u;
volatile uint32_t native_stylus_y           = 0u;
volatile uint32_t native_stylus_pressure    = 0u;
volatile int32_t  native_stylus_tilt_x      = 0;
volatile int32_t  native_stylus_tilt_y      = 0;
volatile uint32_t jinghu_stylus_stage       = 0u;
volatile uint32_t jinghu_stylus_frames      = 0u;
volatile uint32_t jinghu_stylus_in_range    = 0u;
char jinghu_stylus_diag_str[192] = "violin: boot1 stub";
char jinghu_stylus_raw_str[256]  = "";
void native_stylus_set_sink(void (*cb)(void *), void *ctx) { (void)cb; (void)ctx; }
void jinghu_stylus_ble_set_connected(uint32_t, uint32_t) {}
void jinghu_stylus_ble_ingest_pressure(const uint8_t *, size_t) {}
void jinghu_stylus_ble_ingest_keys(const uint8_t *, size_t) {}
void jinghu_stylus_ble_set_battery(uint32_t) {}
void jinghu_pogo_probe(void) {}
void jinghu_sc9625_probe(void) {}
void jinghu_dock_init(void) {}
void jinghu_dock_on_hall_change(uint32_t, uint32_t, uint32_t) {}
void sheng_keyboard_probe(void) {}

/* DP Alt-Mode / Camera / Fingerprint / MITEE stubs */
void jinghu_dp_probe(void) {}
void sheng_dp_probe(void) {}
void jinghu_dp_notify_otg_ready(uint8_t) {}
size_t jinghu_dp_format_brief(char *out, size_t cap) {
    if (out && cap > 0u) out[0] = '\0';
    return 0u;
}
volatile uint32_t jinghu_fp_stage    = 0u;
volatile uint32_t jinghu_fp_mitee_sp = 0u;
volatile uint32_t jinghu_fp_sess_ok  = 0u;
volatile uint32_t jinghu_fp_powered  = 0u;
void jinghu_fp_probe(void) {}
void jinghu_camera_probe(void) {}
void sheng_camera_probe(void) {}
int jinghu_mitee_probe_ta_uuid(const uint8_t uuid[16], const char *label, uint32_t *outRet, uint32_t *outOrig) {
    (void)uuid; (void)label;
    if (outRet) *outRet = 0xFFFF0000u;
    if (outOrig) *outOrig = 0u;
    return -19;
}

} // extern "C"
