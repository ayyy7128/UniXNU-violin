// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <kern/clock.h>
#include <mach/mach_time.h>
#include "ViolinReports.hpp"
#include "ViolinBoard.hpp"
#if !defined(XNU_TARGET_OS_OSX) || !XNU_TARGET_OS_OSX || !TARGET_OS_OSX
#error "For the O81A macOS target only"
#endif
extern "C" {
extern violin::Mailbox violin_touch_box;
extern volatile uint32_t violin_touch_hid_reports;
bool violin_touch_allowed(void);
bool violin_touch_start(void);
void violin_touch_input_ready(void);
}
static inline uint32_t violin_ms()
{
    uint64_t ns = 0;
    absolutetime_to_nanoseconds(mach_absolute_time(), &ns);
    return (uint32_t)(ns / 1000000u);
}
