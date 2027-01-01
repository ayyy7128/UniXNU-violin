// SPDX-License-Identifier: BSD-2-Clause-Patent
// Same packet decoder, mailbox and submission logic as the 7S Pro driver.
// The synthetic stream contains no user input.
#include "ViolinFrames.hpp"
#include "ViolinBoard.hpp"
#include <cassert>
#include <cstdio>
#ifdef NDEBUG
#error Assertions required
#endif
using namespace violin;

static void put(uint8_t *p, unsigned x)
{
    p[0] = (uint8_t)x;
    p[1] = (uint8_t)(x >> 8);
}
struct Packet {
    uint8_t data[256 + 5176] = {};
    uint8_t *p = data + 256;
    Packet(unsigned head, unsigned type = 0)
    {
        put(p + 2, head);
        p[24] = 4;
        p[48] = 60;
        p[49] = 40;
        p[56] = type;
        for (int i = 0; i < 2400; i++)
            put(p + 64 + 2 * i, 1000);
    }
    void cluster(int col, int row, int peak = 800)
    {
        int dc = col == 59 ? -1 : 1, dr = row == 39 ? -1 : 1;
        put(p + 64 + 2 * (row * 60 + col), 1000 + peak);
        put(p + 64 + 2 * (row * 60 + col + dc), 1000 + peak / 2);
        put(p + 64 + 2 * ((row + dr) * 60 + col), 1000 + peak / 2);
    }
    void seal(unsigned words = NVT36536_FINGER_PKT_LEN)
    {
        put(p + 8, words);
        for (unsigned i = 0; i < 4; i++)
            p[16 + i] = (uint8_t)~p[8 + i];
        unsigned sum = 0;
        for (unsigned i = 20; i < 20 + 4 * words; i += 2)
            sum += p[i] + 256u * p[i + 1];
        put(p + 4, 0u - sum);
        put(p + 12, ~(0u - sum));
    }
};

struct Fixture {
    Mailbox box{};
    Reports out{};
    Frames parser{};
    NVT_THP_TRACKER tracker{};
    unsigned seq = 0, press = 0, drag = 0, up = 0, hover = 0, forward = 0, back = 0;
    bool held = false, reject = false;
    uint16_t lastX = 0, lastY = 0;
    Fixture()
    {
        out.scrollEnabled = true;
        for (unsigned i = 0; i < 8; ++i)
            scan(0);
    }
    void scan(int count, int row = 20, int col = 25, int bias = 0)
    {
        Packet f(++seq);
        put(f.p + 28, seq);
        put(f.p + 50, seq * 8);
        if (count > 0) f.cluster(col, row);
        if (count > 1) f.cluster(col + 11, row);
        if (count > 2) f.cluster(col - 9, row);
        if (bias) {
            for (int i = 0; i < 2400; ++i) {
                uint8_t *cell = f.p + 64 + 2 * i;
                const int offset = bias - (i % 60 == 9 ? 180 : 0) + (i / 60 == 18 ? 200 : 0);
                put(cell, nvt36536_u16le(cell) + offset);
            }
        }
        f.seal();
        Nvt36536FrameMeta meta{};
        assert(parser.parse(f.data, sizeof f.data, meta) == Frames::Accepted);
        decode(box, seq * 8, &tracker, f.data, 4);
        tick();
    }
    void tick()
    {
        out.poll(box, seq * 8, false, [&](const uint8_t *p, size_t len) {
            if (reject) {
                reject = false;
                return false;
            }
            if (p[0] == 6) {
                assert(len == 2 && p[1] && !held);
                if (int8_t(p[1]) > 0)
                    ++forward;
                else
                    ++back;
            } else {
                assert(p[0] == 4 && len == 6 && p[1] <= 1);
                const uint16_t x = nvt36536_u16le(p + 2), y = nvt36536_u16le(p + 4);
                if (held && !p[1]) assert(x == lastX && y == lastY);
                lastX = x;
                lastY = y;
                if (p[1]) {
                    if (!held)
                        ++press;
                    else
                        ++drag;
                } else {
                    if (held)
                        ++up;
                    else
                        ++hover;
                }
                held = p[1] != 0;
            }
            return true;
        });
    }
};
static void boardAndScan()
{
    const char compatible[] = "other\0XiaoMi,Xring_o1-o81a-pad";
    assert(matches(compatible, sizeof compatible));
    assert(!matches(compatible, sizeof compatible - 1));
    assert(!matches("XiaoMi,Xring_o1-o80-pad", sizeof("XiaoMi,Xring_o1-o80-pad")));
    Options opt;
    assert(!opt.enabled());
    opt.input = opt.home = opt.hid = 1;
    assert(!opt.enabled());
    opt.touch = 1;
    assert(opt.enabled());
    opt.split = 0;
    assert(!opt.enabled());
    assert(baud(31, 2) == 2 && baud(0, 2) == 32 && !baud(64, 2) && !baud(0, 3));

    Frames frames;
    Nvt36536FrameMeta meta{};
    Packet f(3);
    for (unsigned i = 0; i < 14; ++i) {
        // The packet counter may stall while the protected scan fields wrap.
        put(f.p + 28, 65530 + i);
        put(f.p + 50, 65500 + i * 8);
        f.seal();
        assert(frames.parse(f.data, sizeof f.data, meta) == Frames::Accepted);
        assert(frames.parse(f.data, sizeof f.data, meta) == Frames::Duplicate);
        f.p[80] ^= 1;
        assert(frames.parse(f.data, sizeof f.data, meta) == Frames::Bad);
        f.p[80] ^= 1;
    }
    assert(frames.parse(f.data, 256 + 64 + 2 * 2400 - 1, meta) == Frames::Bad);
    f.seal(100);
    assert(frames.parse(f.data, sizeof f.data, meta) == Frames::Bad);
}

static void rejectLineNoise(int bias)
{
    Fixture s;
    for (int i = 0; i < 32; i++)
        s.scan(0, 20, 25, bias);
    assert(!s.press && !s.hover && !s.out.landing.count);
    s.scan(1, 20, 25, bias);
    s.scan(0, 20, 25, bias);
    assert(s.press == 1 && s.up == 1 && !s.held);
}

int main()
{
    boardAndScan();
    rejectLineNoise(140);
    rejectLineNoise(-140);
    Fixture s;
    s.scan(1, 20, 59);
    s.scan(0); // edge tap
    assert(s.press == 1 && s.up == 1 && !s.held);
    for (int i = 0; i < 240; i++)
        s.scan(1);
    assert(s.held && s.press == 2 && s.drag == 0); // full 1.92s hold
    s.scan(1, 19);
    s.scan(1, 18);
    s.scan(2, 17);
    s.scan(0);
    assert(!s.held && s.drag >= 2 && s.up == 2 && !s.forward && !s.back);
    s.scan(1);
    s.scan(2); // staggered chord
    for (int i = 0; i < 25; i++)
        s.scan(2);
    s.scan(2, 19);
    s.scan(2, 18);
    s.scan(2, 19);
    s.scan(2, 20);
    s.scan(1);
    s.scan(1);
    s.scan(0);
    assert(s.hover == 1 && s.forward && s.back && s.press == 2 && s.up == 2);
    s.scan(2);
    s.scan(3);
    s.scan(1);
    s.scan(0);
    assert(s.press == 2 && !s.held);
    s.scan(1);
    s.reject = true;
    s.scan(0);
    s.tick();
    assert(s.press == 3 && s.up == 3 && !s.held);
    s.scan(1);
    s.seq += 16;
    s.tick();
    s.scan(0);
    assert(s.press == 3 && !s.held);
    s.scan(1);
    s.scan(0);
    assert(s.press == 4 && s.up == 4 && !s.held && !s.out.inhibit && !s.box.drops);
    s.out.scrollEnabled = false;
    s.scan(1);
    assert(s.held);
    for (unsigned i = 0; i <= Mailbox::depth; ++i)
        s.box.publish(s.seq * 8, 0, nullptr, nullptr, nullptr);
    s.tick();
    assert(!s.held && s.box.drops == 1 && s.up == 5);
    s.scan(0);
    s.scan(1);
    assert(s.held);
    s.seq += 15; // no more scans for 120 ms while the button is down
    s.tick();
    assert(!s.held && s.up == 6);
    puts("Verified ID4 tap/hold/drag/up, ID6 two-finger vertical scroll both ways, lift/cancel/retry/stale "
         "and reacquisition.");
}
