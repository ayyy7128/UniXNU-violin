// SPDX-License-Identifier: BSD-2-Clause-Patent
// O81A NT36536 -> macOS absolute mouse (4), wheel (6), or native digitizer (3).
// One producer, one IOHID work-loop consumer. No borrowed pointers or IRQ callbacks.
#pragma once
#include <stdint.h>

namespace violin
{
constexpr unsigned capacity = 10;
constexpr unsigned staleMs = 120; // Candidate policy, not a measured O81A timeout.
struct Point {
    int id, x, y;
};
struct Sample {
    uint32_t time, epoch, count;
    Point p[capacity];
    const Point *find(int id) const
    {
        for (unsigned i = 0; i < count; i++)
            if (p[i].id == id) return p + i;
        return nullptr;
    }
    bool valid() const
    {
        if (count > capacity) return false;
        for (unsigned i = 0; i < count; i++) {
            const Point &v = p[i];
            if (v.id < 1 || v.id > (int)capacity || (unsigned)v.x > 32767 || (unsigned)v.y > 32767 ||
                find(v.id) != p + i)
                return false;
        }
        return true;
    }
};

// One SPI producer and one work-loop consumer. Only a fully committed slot
// becomes visible. An all-up changes epoch even if the queue is full.
struct Mailbox {
    static constexpr unsigned depth = 16;
    Sample slots[depth];
    uint32_t head, tail, drops, epoch;
    void publish(uint32_t t, unsigned n, const int *id, const int *x, const int *y)
    {
        if (!n) ++epoch;
        uint32_t h = __atomic_load_n(&head, __ATOMIC_RELAXED);
        if (h - __atomic_load_n(&tail, __ATOMIC_ACQUIRE) == depth) {
            __atomic_add_fetch(&drops, 1, __ATOMIC_RELEASE);
            return;
        }
        Sample &s = slots[h % depth];
        s.time = t;
        s.count = n;
        s.epoch = epoch;
        for (unsigned i = 0; i < n && i < capacity; i++)
            s.p[i] = {id[i], x[i], y[i]};
        __atomic_store_n(&head, h + 1, __ATOMIC_RELEASE);
    }
};

struct Reports {
    Sample sent{};
    bool inhibit = false;
    uint32_t seenDrops = 0;
    static void xy(uint8_t *d, const Point &p)
    {
        d[0] = (uint8_t)p.x;
        d[1] = (uint8_t)(p.x >> 8);
        d[2] = (uint8_t)p.y;
        d[3] = (uint8_t)(p.y >> 8);
    }
    template <class Submit> bool emit(const Sample &next, bool multi, Submit submit)
    {
        if (!sent.count && !next.count) {
            sent = next;
            return true;
        }
        // A stationary hold is still fresh, but reporting the same absolute
        // pointer every 8 ms fights a physical mouse and wakes the compositor.
        if (!multi && sent.count && next.count && sent.p[0].id == next.p[0].id && sent.p[0].x == next.p[0].x &&
            sent.p[0].y == next.p[0].y) {
            sent = next;
            return true;
        }
        bool ok;
        if (!multi) {
            uint8_t report[6] = {4, (uint8_t)next.count, 0, 0, 0, 0};
            xy(report + 2, next.count ? next.p[0] : sent.p[0]);
            ok = submit(report, sizeof report);
        } else {
            uint8_t report[62] = {3};
            unsigned n = 0;
            // With IDs 1..10, the union of previous and current IDs always fits.
            for (unsigned i = 0; i < sent.count; i++) {
                const Point &v = sent.p[i];
                if (next.find(v.id)) continue;
                uint8_t *d = report + 1 + 6 * n++;
                d[0] = 2;
                d[1] = (uint8_t)v.id;
                xy(d + 2, v);
            }
            for (unsigned i = 0; i < next.count; i++) {
                const Point &v = next.p[i];
                uint8_t *d = report + 1 + 6 * n++;
                d[0] = 3;
                d[1] = (uint8_t)v.id;
                xy(d + 2, v);
            }
            report[61] = (uint8_t)n;
            ok = submit(report, sizeof report);
        }
        if (ok) sent = next;
        return ok;
    }
    // Only the absolute mouse path uses gestures. Keep the original button
    // report (ID 4) and add a relative vertical wheel (ID 6).
    bool scrollEnabled = false;
    Sample landing{};
    int wheelY = 0;
    bool scrolling = false;

    static bool jumped(const Point &a, const Point &b)
    {
        const int dx = a.x - b.x, dy = a.y - b.y;
        return dx * dx + dy * dy >= 4500 * 4500;
    }
    enum Step { Ordinary, Consumed, Retry };
    template <class Submit> Step gesture(const Sample &in, uint32_t now, Submit submit)
    {
        constexpr int graceMs = 40; // second finger must arrive before a click or drag
        constexpr int stride = 368; // 24 vertical panel pixels per tick
        const auto cancel = [&] {
            landing.count = 0;
            scrolling = false;
            inhibit = in.count != 0;
            return Ordinary;
        };
        if (landing.count == 1) {
            const Point &origin = landing.p[0];
            const Point *a = in.find(origin.id);
            if ((int32_t)(now - landing.time) >= (int32_t)staleMs || (in.count && (!a || jumped(*a, origin))))
                return cancel();
            const bool early = (int32_t)(in.time - landing.time) < graceMs;
            if (in.count == 1 && early) {
                int dx = a->x - origin.x, dy = a->y - origin.y;
                if (dx * dx + dy * dy < 192 * 192) return Consumed;
            }
            if (in.count < 2) {
                // Deliver a short tap even if its lift precedes the grace period.
                // For a drag the original down precedes the new position.
                if (!emit(landing, false, submit)) return Retry;
                landing.count = 0;
                return Ordinary;
            }
            if (!early || in.count != 2) return cancel();
            landing.count = 0;
        }
        if (landing.count == 0) {
            if (!in.count) return Ordinary;
            if (in.count > 2) return cancel();
            landing = in;
            scrolling = false;
            if (in.count == 2) wheelY = (in.p[0].y + in.p[1].y) / 2;
            return Consumed;
        }
        // Track the same two fingers. Never turn the survivor into a click.
        if (in.count != 2) return cancel();
        const Point *a = in.find(landing.p[0].id), *b = in.find(landing.p[1].id);
        if (!a || !b || jumped(*a, landing.p[0]) || jumped(*b, landing.p[1])) return cancel();
        const int y = (a->y + b->y) / 2;
        if (!scrolling) {
            int da = a->y - landing.p[0].y, db = b->y - landing.p[1].y;
            int dx = a->x + b->x - landing.p[0].x - landing.p[1].x;
            if (dx > stride * 3 || dx < -stride * 3 || da - db > stride * 3 || db - da > stride * 3)
                return cancel();
            if (!((da >= stride && db >= stride) || (da <= -stride && db <= -stride))) {
                landing.time = in.time; // Still receiving scans. Do not age out a resting pair.
                return Consumed;
            }
            // Hover without a button so the window under the chord receives the wheel.
            const Point anchor = {0, (landing.p[0].x + landing.p[1].x) / 2, wheelY};
            uint8_t hover[6] = {4, 0};
            xy(hover + 2, anchor);
            if (!submit(hover, sizeof hover)) return Retry;
            scrolling = true;
        }
        int ticks = (wheelY - y) / stride;
        if (ticks) {
            const uint8_t wheel[2] = {6, (uint8_t)(int8_t)ticks};
            if (!submit(wheel, sizeof wheel)) return Retry;
            wheelY -= stride * ticks;
        }
        landing = in;
        return Consumed;
    }
    template <class Submit> void poll(Mailbox &box, uint32_t now, bool multi, Submit submit)
    {
        const uint32_t drops = __atomic_load_n(&box.drops, __ATOMIC_ACQUIRE);
        const uint32_t end = __atomic_load_n(&box.head, __ATOMIC_ACQUIRE);
        uint32_t pos = __atomic_load_n(&box.tail, __ATOMIC_RELAXED);
        Sample up{};
        up.epoch = sent.epoch;
        if (drops != seenDrops) {
            landing.count = 0;
            scrolling = false;
            // Lost transitions must never splice two gestures.
            inhibit = true;
            if (!emit(up, multi, submit)) return;
            __atomic_store_n(&box.tail, end, __ATOMIC_RELEASE);
            seenDrops = drops;
            return;
        }
        if (landing.count && (int32_t)(now - landing.time) >= (int32_t)staleMs) {
            landing.count = 0;
            scrolling = false;
            inhibit = true;
        }
        if (sent.count && (int32_t)(now - sent.time) >= (int32_t)staleMs) {
            inhibit = true;
            if (!emit(up, multi, submit)) return;
        }
        // A failed report stays at the head until delivered or expired.
        while (pos != end) {
            const Sample &in = box.slots[pos % Mailbox::depth];
            Sample next{};
            next.time = in.time;
            next.epoch = in.epoch;
            if (!in.valid() || (in.count && (int32_t)(now - in.time) >= (int32_t)staleMs)) {
                landing.count = 0;
                scrolling = false;
                inhibit = true;
            } else {
                if (!in.count || in.epoch != sent.epoch) inhibit = false;
                if (scrollEnabled && !multi && !inhibit && !sent.count) {
                    Step step = gesture(in, now, submit);
                    if (step == Retry) return;
                    if (step == Consumed) {
                        __atomic_store_n(&box.tail, ++pos, __ATOMIC_RELEASE);
                        continue;
                    }
                }
                if (!inhibit && in.count) {
                    if (multi)
                        next = in;
                    else {
                        const Point *p = sent.count ? in.find(sent.p[0].id) : (in.count == 1 ? in.p : nullptr);
                        if (p && sent.count) {
                            // Same threshold as WoA nearest-neighbour tracking; a recycled
                            // slot outside this radius must not drag across the panel.
                            if (jumped(*p, sent.p[0])) p = nullptr;
                        }
                        if (p) {
                            next.p[0] = *p;
                            next.count = 1;
                        } else
                            inhibit = true;
                    }
                }
            }
            if (!emit(next, multi, submit)) return;
            __atomic_store_n(&box.tail, ++pos, __ATOMIC_RELEASE);
        }
    }
};
} // namespace violin
