// SPDX-License-Identifier: MIT
/*
MIT License

Copyright (c) 2026 ayyy7128 and XRING O1 WoA Contributors

Permission is hereby granted, free of charge, to any person obtaining a copy
of this software and associated documentation files (the "Software"), to deal
in the Software without restriction, including without limitation the rights
to use, copy, modify, merge, publish, distribute, sublicense, and/or sell
copies of the Software, and to permit persons to whom the Software is
furnished to do so, subject to the following conditions:

The above copyright notice and this permission notice shall be included in all
copies or substantial portions of the Software.

THE SOFTWARE IS PROVIDED "AS IS", WITHOUT WARRANTY OF ANY KIND, EXPRESS OR
IMPLIED, INCLUDING BUT NOT LIMITED TO, THE IMPLIED WARRANTIES OF
MERCHANTABILITY, FITNESS FOR A PARTICULAR PURPOSE AND NONINFRINGEMENT. IN NO
EVENT SHALL THE AUTHORS OR COPYRIGHT HOLDERS BE LIABLE FOR ANY CLAIM, DAMAGES
OR OTHER LIABILITY, WHETHER IN AN ACTION OF CONTRACT, TORT OR OTHERWISE,
ARISING FROM, OUT OF OR IN CONNECTION WITH THE SOFTWARE OR THE USE OR OTHER
DEALINGS IN THE SOFTWARE.

*/
// O81A decoder adapted for XNU. Remove column and row bias before clustering.
static void o1_memzero(void *dst, size_t n)
{
    volatile uint8_t *p = (volatile uint8_t *)dst;
    for (size_t i = 0; i < n; ++i) p[i] = 0;
}
#define GTP_SLOTS               10u
#define NVT_ABS_X_MAX           3200u
#define NVT_ABS_Y_MAX           2136u
#define NVT_THP_MAX_CELLS       2400u
typedef struct _GTP_CONTACT {
    uint8_t  down;
    uint16_t x; /* 归一化 0..32767（变换前） */
    uint16_t y;
    uint16_t raw_x;
    uint16_t raw_y;
    uint16_t w;
} GTP_CONTACT;

typedef struct _GTP_FRAME {
    GTP_CONTACT contact[GTP_SLOTS];
    uint8_t     touch_num;
} GTP_FRAME;
typedef struct _NVT_THP_TRACKER {
    int32_t  base_fp[NVT_THP_MAX_CELLS]; /* per-cell baseline in Q4 fixed-point */
    int32_t  sig_buf[NVT_THP_MAX_CELLS]; /* scratch oriented delta buffer */
    uint16_t cal_frames;
    int32_t  last_peak;
    int32_t  last_sign;
    uint8_t  prev_valid[GTP_SLOTS];
    uint16_t prev_x[GTP_SLOTS];
    uint16_t prev_y[GTP_SLOTS];
} NVT_THP_TRACKER;
/*
 * Novatek THP 互容矩阵多点解码器（violin 60x40 int16 原始帧，纯整数运算，无浮点/SIMD）：
 *   - 前 8 帧建立每格 Q4 静态基线（空屏噪声实测仅 ±6~30）
 *   - 自动判定峰谷极性（正/负电容变化均支持），抑制反极性旁瓣
 *   - 强制多格手指聚类（3x3 至少 2 格 >=35 且总和 >=180），彻底杜绝单格毛刺
 *   - 原生翻转 Y 轴（row 0 在底部 -> 屏幕底部），5x5 加权质心 + 最近邻追踪 + 轻度 EMA 平滑
 * 返回：1 = 已生成有效帧（含抬起空帧，用于通知 HID 释放），0 = 仍在校准/空闲/尺寸无效
 */
// A whole row/column can move together while a real fingertip is local.
// Estimate that shared component without absorbing a stationary press into
// the baseline. O81A has 40 rows and 60 columns. No allocation per scan.
static void nvt_center_line(int32_t *line, unsigned length, unsigned stride)
{
    int32_t sorted[60];
    for (unsigned i = 0; i < length; ++i) {
        int32_t v = line[i * stride];
        unsigned j = i;
        while (j && sorted[j - 1] > v) {
            sorted[j] = sorted[j - 1];
            --j;
        }
        sorted[j] = v;
    }
    const int32_t bias = (sorted[length / 2 - 1] + sorted[length / 2]) / 2;
    if (bias)
        for (unsigned i = 0; i < length; ++i) line[i * stride] -= bias;
}

static int o1_nvt_thp_decode(NVT_THP_TRACKER *tr, const uint8_t *mat_bytes,
                             uint32_t ncol, uint32_t nrow, GTP_FRAME *out)
{
    o1_memzero(out, sizeof(*out));
    uint32_t cells = ncol * nrow;
    if (!tr || !mat_bytes || ncol != 60u || nrow != 40u) return 0;

    if (tr->cal_frames < 8u) {
        if (tr->cal_frames == 0u) o1_memzero(tr->base_fp, sizeof(tr->base_fp));
        for (uint32_t i = 0; i < cells; ++i) {
            int16_t v = (int16_t)(uint16_t)(mat_bytes[i * 2u] | ((uint16_t)mat_bytes[i * 2u + 1u] << 8));
            tr->base_fp[i] += ((int32_t)v * 2); /* 8 frames * (v<<1) == v<<4 (Q4 avg) */
        }
        tr->cal_frames++;
        return 0;
    }

    int32_t max_abs = 0;
    int32_t dom_sign = 1;
    int any_prev = 0;
    for (unsigned s = 0; s < GTP_SLOTS; ++s) {
        if (tr->prev_valid[s]) { any_prev = 1; break; }
    }
    for (uint32_t i = 0; i < cells; ++i) {
        int16_t v = (int16_t)(uint16_t)(mat_bytes[i * 2u] | ((uint16_t)mat_bytes[i * 2u + 1u] << 8));
        tr->sig_buf[i] = (int32_t)v - (tr->base_fp[i] >> 4);
    }
    for (uint32_t c = 0; c < ncol; ++c)
        nvt_center_line(tr->sig_buf + c, nrow, ncol);
    for (uint32_t r = 0; r < nrow; ++r)
        nvt_center_line(tr->sig_buf + r * ncol, ncol, 1);
    for (uint32_t i = 0; i < cells; ++i) {
        const int32_t d = tr->sig_buf[i];
        const int32_t ad = d >= 0 ? d : -d;
        if (ad > max_abs) {
            max_abs = ad;
            dom_sign = d >= 0 ? 1 : -1;
        }
    }
    tr->last_peak = max_abs;
    tr->last_sign = dom_sign;

    const int32_t kPeakThresh = any_prev ? 75 : 105;
    const int32_t kCellThresh = 35;
    if (max_abs < kPeakThresh) {
        /* 无触控：缓慢跟踪温漂（每帧 1/16 EMA），并清旧槽位让 HID 发抬起帧 */
        for (uint32_t i = 0; i < cells; ++i) {
            const int16_t raw = (int16_t)(mat_bytes[2 * i] | (mat_bytes[2 * i + 1] << 8));
            tr->base_fp[i] += (int32_t)raw - (tr->base_fp[i] >> 4);
        }
        if (any_prev) {
            o1_memzero(tr->prev_valid, sizeof(tr->prev_valid));
            return 1;
        }
        return 0;
    }

    /* 统一极性为正值，过滤反极性旁瓣 */
    for (uint32_t i = 0; i < cells; ++i) {
        int32_t s = (int32_t)tr->sig_buf[i] * dom_sign;
        tr->sig_buf[i] = s > 0 ? s : 0;
    }

    /* 1. 收集局部极大值候选（8 邻域），且要求 3x3 至少 2 格有效（过滤孤立单格毛刺） */
    typedef struct { uint32_t r, c; int32_t v; } THP_PEAK;
    THP_PEAK cand[32];
    uint32_t ncand = 0u;
    for (uint32_t r = 0; r < nrow; ++r) {
        for (uint32_t c = 0; c < ncol; ++c) {
            int32_t v = tr->sig_buf[r * ncol + c];
            if (v < kPeakThresh) continue;
            int is_max = 1;
            uint32_t nb_cnt = 0u;
            int32_t nb_sum = 0;
            for (int dr = -1; dr <= 1 && is_max; ++dr) {
                int nr = (int)r + dr;
                if (nr < 0 || nr >= (int)nrow) continue;
                for (int dc = -1; dc <= 1; ++dc) {
                    int nc = (int)c + dc;
                    if (nc < 0 || nc >= (int)ncol) continue;
                    int32_t nv = tr->sig_buf[(uint32_t)nr * ncol + (uint32_t)nc];
                    if (nv >= kCellThresh) { nb_cnt++; nb_sum += nv; }
                    if (dr == 0 && dc == 0) continue;
                    if (nv > v || (nv == v && (dr < 0 || (dr == 0 && dc < 0)))) {
                        is_max = 0;
                        break;
                    }
                }
            }
            if (!is_max || nb_cnt < 2u || nb_sum < 180) continue;
            if (ncand < 32u) {
                cand[ncand].r = r; cand[ncand].c = c; cand[ncand].v = v;
                ncand++;
            } else {
                uint32_t min_i = 0u;
                for (uint32_t k = 1u; k < 32u; ++k) if (cand[k].v < cand[min_i].v) min_i = k;
                if (v > cand[min_i].v) { cand[min_i].r = r; cand[min_i].c = c; cand[min_i].v = v; }
            }
        }
    }
    if (ncand == 0u) {
        if (any_prev) {
            o1_memzero(tr->prev_valid, sizeof(tr->prev_valid));
            return 1;
        }
        return 0;
    }

    /* 按峰值降序插入排序 */
    for (uint32_t i = 1u; i < ncand; ++i) {
        THP_PEAK key = cand[i];
        uint32_t j = i;
        while (j > 0u && cand[j - 1u].v < key.v) { cand[j] = cand[j - 1u]; --j; }
        cand[j] = key;
    }

    uint16_t det_x[GTP_SLOTS], det_y[GTP_SLOTS], det_rx[GTP_SLOTS], det_ry[GTP_SLOTS], det_w[GTP_SLOTS];
    uint32_t sel_r[GTP_SLOTS], sel_c[GTP_SLOTS];
    uint32_t ndet = 0u;
    uint32_t span_c = (ncol - 1u) * 256u;
    uint32_t span_r = (nrow - 1u) * 256u;
    for (uint32_t i = 0; i < ncand && ndet < GTP_SLOTS; ++i) {
        int too_close = 0;
        for (uint32_t k = 0; k < ndet; ++k) {
            int dr = (int)cand[i].r - (int)sel_r[k];
            int dc = (int)cand[i].c - (int)sel_c[k];
            if (dr < 0) dr = -dr;
            if (dc < 0) dc = -dc;
            if (dr <= 3 && dc <= 3) { too_close = 1; break; }
        }
        if (too_close) continue;
        sel_r[ndet] = cand[i].r;
        sel_c[ndet] = cand[i].c;

        /* 5x5 加权质心（Q8 亚像素坐标），Y 轴原生翻转以对齐 3200x2136 顶部为 0 */
        int64_t sum_w = 0, sum_c = 0, sum_r = 0;
        for (int dr = -2; dr <= 2; ++dr) {
            int nr = (int)cand[i].r + dr;
            if (nr < 0 || nr >= (int)nrow) continue;
            for (int dc = -2; dc <= 2; ++dc) {
                int nc = (int)cand[i].c + dc;
                if (nc < 0 || nc >= (int)ncol) continue;
                int32_t w = tr->sig_buf[(uint32_t)nr * ncol + (uint32_t)nc];
                if (w < kCellThresh) continue;
                sum_w += (int64_t)w;
                sum_c += (int64_t)w * (int64_t)((uint32_t)nc * 256u);
                sum_r += (int64_t)w * (int64_t)((uint32_t)nr * 256u);
            }
        }
        if (sum_w <= 0) continue;
        uint32_t cx_q8 = (uint32_t)(sum_c / sum_w);
        uint32_t cy_q8 = (uint32_t)(sum_r / sum_w);
        if (cx_q8 > span_c) cx_q8 = span_c;
        if (cy_q8 > span_r) cy_q8 = span_r;
        uint32_t cy_inv = span_r - cy_q8; /* violin 实测 row 0 在底部，翻转后上=0 下=32767 */
        det_x[ndet]  = (uint16_t)(((uint64_t)cx_q8 * 32767ULL) / span_c);
        det_y[ndet]  = (uint16_t)(((uint64_t)cy_inv * 32767ULL) / span_r);
        det_rx[ndet] = (uint16_t)(((uint64_t)cx_q8 * NVT_ABS_X_MAX) / span_c);
        det_ry[ndet] = (uint16_t)(((uint64_t)cy_inv * NVT_ABS_Y_MAX) / span_r);
        det_w[ndet]  = (uint16_t)(cand[i].v > 255 ? 255 : cand[i].v);
        ndet++;
    }

    /* 2. 最近邻槽位追踪 + 轻度 EMA 平滑与静默死区 */
    uint8_t slot_used[GTP_SLOTS];
    uint8_t det_slot[GTP_SLOTS];
    uint8_t is_matched[GTP_SLOTS];
    o1_memzero(slot_used, sizeof(slot_used));
    o1_memzero(is_matched, sizeof(is_matched));
    for (uint32_t d = 0; d < ndet; ++d) det_slot[d] = 0xFFu;

    for (uint32_t d = 0; d < ndet; ++d) {
        uint32_t best_dist = 4500u * 4500u;
        uint8_t best_s = 0xFFu;
        for (unsigned s = 0; s < GTP_SLOTS; ++s) {
            if (!tr->prev_valid[s] || slot_used[s]) continue;
            int32_t dx = (int32_t)det_x[d] - (int32_t)tr->prev_x[s];
            int32_t dy = (int32_t)det_y[d] - (int32_t)tr->prev_y[s];
            uint32_t dist2 = (uint32_t)(dx * dx + dy * dy);
            if (dist2 < best_dist) { best_dist = dist2; best_s = (uint8_t)s; }
        }
        if (best_s != 0xFFu) { det_slot[d] = best_s; slot_used[best_s] = 1u; is_matched[d] = 1u; }
    }
    for (uint32_t d = 0; d < ndet; ++d) {
        if (det_slot[d] != 0xFFu) continue;
        for (unsigned s = 0; s < GTP_SLOTS; ++s) {
            if (!slot_used[s]) { det_slot[d] = (uint8_t)s; slot_used[s] = 1u; break; }
        }
    }

    uint16_t old_x[GTP_SLOTS], old_y[GTP_SLOTS];
    for (unsigned s = 0; s < GTP_SLOTS; ++s) { old_x[s] = tr->prev_x[s]; old_y[s] = tr->prev_y[s]; }
    o1_memzero(tr->prev_valid, sizeof(tr->prev_valid));
    for (uint32_t d = 0; d < ndet; ++d) {
        uint8_t s = det_slot[d];
        if (s >= GTP_SLOTS) continue;
        uint16_t fx = det_x[d];
        uint16_t fy = det_y[d];
        if (is_matched[d]) {
            int32_t dx = (int32_t)fx - (int32_t)old_x[s];
            int32_t dy = (int32_t)fy - (int32_t)old_y[s];
            if (dx > -24 && dx < 24 && dy > -24 && dy < 24) {
                fx = old_x[s];
                fy = old_y[s];
            } else {
                fx = (uint16_t)(((uint32_t)old_x[s] + (uint32_t)fx * 3u + 2u) / 4u);
                fy = (uint16_t)(((uint32_t)old_y[s] + (uint32_t)fy * 3u + 2u) / 4u);
            }
        }
        out->contact[s].down  = 1u;
        out->contact[s].x     = fx;
        out->contact[s].y     = fy;
        out->contact[s].raw_x = det_rx[d];
        out->contact[s].raw_y = det_ry[d];
        out->contact[s].w     = det_w[d];
        tr->prev_valid[s] = 1u;
        tr->prev_x[s]     = fx;
        tr->prev_y[s]     = fy;
    }
    for (unsigned s = 0; s < GTP_SLOTS; ++s) out->touch_num += out->contact[s].down ? 1u : 0u;
    return 1;
}
