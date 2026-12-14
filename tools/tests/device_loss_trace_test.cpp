// SPDX-License-Identifier: GPL-3.0-or-later
#include "nnsdk/nvn/device_loss_trace.h"

#include <cassert>
#include <string>

using namespace nvn::fault;
static History<12> history;
static Submission overflow;

static std::string dump(const Submission& trace) {
    FILE* file = tmpfile();
    assert(file);
    trace.dump(file);
    assert(!ferror(file));
    long length = ftell(file);
    assert(length >= 0);
    rewind(file);
    std::string text(length, '\0');
    assert(fread(text.data(), 1, length, file) == size_t(length));
    fclose(file);
    return text;
}

int main() {
    // The failing Elgado session had nine outstanding submissions. A busy
    // compute batch in slot 7 must not displace the earlier readback.
    const unsigned counts[] = {13, 1, 40, 3, 172, 13, 1, 40, 3};
    for (unsigned i = 0; i < 12; ++i) {
        history.begin(228109 + i, i < 7 ? 52294 : 52295);
        auto& t = history.current();
        if (i == 4) {
            t.record('R', 42, 3, 99, 16384, 1, 0, 1, 1);
        } else if (i >= 3) {
            for (unsigned j = 0; j < counts[i - 3]; ++j)
                t.record('C', j, 0, 0, 0, 1, 4, 8);
        }
        history.seal(i, 100 + i, 0, t.count, 0);
    }
    history.begin(228121, 52295);
    history.current().record('P', 1280, 802, 4, 8, 1920, 1080, 1);
    history.current().bind('A', 0, 55, 63);
    history.current().record('D', 0xff, 0xaa, 0x1000);
    history.current().bind('V', 0, 0x2000, 128);
    history.seal(0, 999, 1, 0, 4096);
    // The reporter may race recording. Never inspect the mutable slot.
    history.begin(228122, 52295);
    auto result = history.take(228111);
    assert(result.count == 10);
    unsigned ops = 0;
    for (unsigned i = 0; i < 9; ++i) {
        auto& s = *result.items[i].data;
        assert(s.id == 228112 + i && s.count == counts[i]);
        ops += s.count;
    }
    assert(ops == 286);
    auto& attempted = *result.items[9].data;
    assert(attempted.id == 228121 && attempted.fence == 999 && attempted.draws == 1);
    std::string text = dump(attempted);
    assert(text.find("PASS 1920x1080 area=1280x802+4+8") != std::string::npos);
    assert(text.find("A0.0=0x37/63\n  [1] DRAW vs=00000000000000ff") != std::string::npos);
    assert(text.find("V0.0=0x2000/128") != std::string::npos);
    history.seal(1, 1, 0, 0, 0);
    history.begin(228123, 52296);
    history.current().record('B', 1, 2, 3);
    history.seal(4, 2, 0, 0, 0);
    assert(dump(*result.items[1].data).find("READBACK tex=42 version=3 order=99") != std::string::npos);

    overflow.begin(123, 77);
    for (uint32_t i = 0; i < Submission::max_ops + 3; ++i) {
        overflow.record('D', i);
        for (unsigned j = 0; j < 9; ++j) overflow.bind('T', j, i, 37);
    }
    text = dump(overflow);
    assert(text.find("overwritten_ops=3 overwritten_bindings=4123") != std::string::npos);
    assert(text.find("refs_truncated") != std::string::npos);
    assert(text.find("[2] DRAW") == std::string::npos);
    assert(text.find("[4098] DRAW") != std::string::npos);
    assert(text.find("T0.8=0x1002/37") != std::string::npos);
    overflow.begin(124, 78);
    assert(overflow.count == 0 && overflow.bindings == 0);

    static History<2> drained;
    drained.begin(40, 12);
    drained.seal(0, 0, 1, 0, 0);
    drained.begin(41, 13);
    drained.seal(1, 0, 1, 0, 0);
    auto context = drained.take(41);
    assert(context.count == 1 && context.items[0].data->id == 41);

    static History<12> recycled;
    for (unsigned i = 0; i < 12; ++i) {
        recycled.begin(3095 + i, 1701 + i / 4);
        auto& t = recycled.current();
        if (!i) {
            t.record('R', 52, 1, 77, 4106240, 0, 0, 1, 1);
            t.bind('R', 1, (uint64_t{1280} << 32) | 802, 37);
        } else if (i == 10) {
            t.record('U', 75, 37, 3, 1, 16, 2, 1);
            t.bind('s', 1, 0x3000, 32768, 5);
            t.record('K', 76, 44, 0, 0, 4, 8, 1);
        }
        recycled.seal(i, 42 + i, 0, i == 10 ? 2 : 0, 0);
    }
    recycled.begin(3107, 1704);
    recycled.current().record('B', 1, 2, 3);
    auto waited = recycled.take(3104, 3095);
    recycled.seal(0, 42, 0, 0, 0);
    assert(waited.count == 3);
    assert(waited.items[0].data->id == 3095 && waited.items[0].data->fence == 42);
    text = dump(*waited.items[0].data);
    assert(text.find("READBACK tex=52") != std::string::npos);
    assert(text.find("fence_copy=1 extent=1280x802x1 fmt=37") != std::string::npos);
    assert(waited.items[1].data->id == 3105 && waited.items[2].data->id == 3106);
    text = dump(*waited.items[1].data);
    assert(text.find("UNSWIZZLE tex=75 fmt=37 mip=3 layer=1 groups=16x2x1 s5.1=0x3000/32768") != std::string::npos);
    assert(text.find("BC_DECODE tex=76 fmt=44 mip=0 layer=0 groups=4x8x1") != std::string::npos);
}
