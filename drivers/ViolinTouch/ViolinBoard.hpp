// SPDX-License-Identifier: BSD-2-Clause-Patent
#pragma once
#include <stddef.h>
#include <stdint.h>
#include <string.h>
namespace violin
{
// Same parent/divider model and 16 MHz ceiling as the O81A WoA driver.
// Never raise the board-selected clock, or program a parent divider.
inline unsigned baud(uint64_t div, unsigned requested)
{
    if (div > 63 || requested < 2 || (requested & 1) || requested > 65534) return 0;
    const uint64_t input = 491520000ull / (div + 1);
    const unsigned limit = (unsigned)(((input + 15999999) / 16000000 + 1) & ~1ull);
    return requested < limit ? limit : requested;
}
inline bool matches(const void *value, size_t size)
{
    const char board[] = "XiaoMi,Xring_o1-o81a-pad";
    const char *p = (const char *)value;
    for (size_t i = 0; i + sizeof board <= size; i++)
        if ((i == 0 || !p[i - 1]) && !memcmp(p + i, board, sizeof board)) return true;
    return false;
}
struct Options {
    unsigned input = 0, home = 0, touch = 0, hid = 0, split = 1, orient = 4, multi = 0;
    bool enabled() const
    {
        return input == 1 && home == 1 && touch == 1 && hid == 1 && split == 1 && orient <= 7 && multi <= 1;
    }
};
} // namespace violin
