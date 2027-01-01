// SPDX-License-Identifier: BSD-2-Clause-Patent
// Boot 1 reuses the iOS compiler invocation. Select the macOS IOKit headers
// before either touch translation unit includes TargetConditionals indirectly.
#pragma once
#include <TargetConditionals.h>
#undef TARGET_OS_OSX
#define TARGET_OS_OSX 1
