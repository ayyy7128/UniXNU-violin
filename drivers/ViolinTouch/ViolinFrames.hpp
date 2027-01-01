// SPDX-License-Identifier: Apache-2.0
// Require the checksum to cover the full O81A scan before advancing the frame counter.
#pragma once
#include "Nvt36536Core.h"
#include "ViolinReports.hpp"

namespace violin
{
#include "WoAThp.inc"
static_assert(GTP_SLOTS == capacity && NVT_THP_MAX_CELLS == NVT36536_NODES, "O81A report geometry");
struct Frames {
    bool seen = false;
    uint16_t last = 0, lastFrame = 0, lastMs = 0;
    enum Result { Bad = -1, Duplicate = 0, Accepted = 1 };
    Result parse(const uint8_t *frame, size_t bytes, Nvt36536FrameMeta &meta)
    {
        if (nvt36536_parse_thp_frame(frame, bytes, &meta, nullptr) != NVT36536_OK ||
            meta.num_col != NVT36536_COLS || meta.num_row != NVT36536_ROWS ||
            meta.crc_len < (int)((NVT36536_THP_MATRIX_OFF + 2 * NVT36536_NODES - 20 + 3) / 4) ||
            (meta.frame_data_type != 0 && meta.frame_data_type != 3 && meta.frame_data_type != 14))
            return Bad;
        // O81A reports the scan number and controller time *inside* the
        // checksummed region. A fixed packet header alone is not a replay.
        const uint16_t ms = nvt36536_u16le(frame + NVT36536_EVENT_HDR_LEN + 50u);
        if (seen && (lastFrame == meta.frame_no || (last == meta.head_cnt && lastMs == ms))) return Duplicate;
        last = meta.head_cnt;
        lastFrame = meta.frame_no;
        lastMs = ms;
        seen = true;
        return Accepted;
    }
};

inline int decode(Mailbox &box, uint32_t now, NVT_THP_TRACKER *tracker, const uint8_t *frame, unsigned orient)
{
    const uint8_t *matrix = frame + NVT36536_EVENT_HDR_LEN + NVT36536_THP_MATRIX_OFF;
    GTP_FRAME fingers;
    if (!o1_nvt_thp_decode(tracker, matrix, NVT36536_COLS, NVT36536_ROWS, &fingers)) return -1;
    int ids[capacity], xs[capacity], ys[capacity];
    unsigned n = 0;
    for (unsigned i = 0; i < capacity; i++) {
        const GTP_CONTACT &f = fingers.contact[i];
        if (!f.down) continue;
        // WoA already flipped Y. Restore row order before the O81A orientation mask.
        int x = f.x, y = 32767 - f.y;
        if (orient & 1u) {
            int temp = x;
            x = y;
            y = temp;
        }
        ids[n] = (int)i + 1;
        xs[n] = (orient & 2u) ? 32767 - x : x;
        ys[n] = (orient & 4u) ? 32767 - y : y;
        n++;
    }
    box.publish(now, n, ids, xs, ys);
    return (int)n;
}
} // namespace violin
