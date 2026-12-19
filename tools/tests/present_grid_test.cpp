#include "nnsdk/nvn/present_grid.h"
#include <cassert>

static constexpr int64_t phase = 100'000'000'000;
static constexpr uint32_t first = 0x80000001u;

static void cadence(int64_t refresh, int64_t frame, int holds) {
    nvn::PresentGrid grid;
    grid.refresh(refresh, phase);
    assert(!grid.next(first, phase, frame));
    grid.shown(1, phase, phase);
    assert(!grid.next(first, phase, frame));  // an LSFG ID must not supply the grid phase
    grid.shown(first, phase, phase);
    int64_t previous = 0;
    for (int k = 0; k < 50; ++k) {
        const int64_t now = phase + k * frame + refresh / 2 + (k % 2 ? 400'000 : -400'000);
        const int64_t desired = grid.next(first + 2 * (k + 1), now, frame);
        assert(desired > now && desired - now < 3 * refresh);
        if (previous) assert(desired - previous == holds * refresh);
        previous = desired;
    }
    // A pause must not drag the first resumed present onto a stale grid.
    assert(!grid.next(first, phase + 4'000'000'000, frame));
    grid.shown(first, phase + 4'000'000'000, phase + 4'000'000'000);
    assert(grid.next(first + 2, phase + 4'000'000'000, frame) > phase + 4'000'000'000);
}

int main() {
    cadence(16'666'667, 33'333'333, 2);
    cadence(8'333'333, 33'333'333, 4);
    cadence(8'333'333, 25'000'000, 3);
    cadence(8'333'333, 16'666'667, 2);
    nvn::PresentGrid grid;
    grid.refresh(16'666'667, phase);
    grid.shown(first, phase, phase);
    assert(!grid.next(first + 2, phase, 22'222'222));  // 45 FPS on 60 Hz
    assert(!grid.next(first + 2, phase, 16'666'667));  // native refresh
    assert(!grid.next(first + 2, phase, 8'333'333));
    assert(grid.next(first + 2, phase, 33'333'333));
    grid.refresh(8'333'333, phase);
    assert(!grid.next(first + 4, phase, 33'333'333));  // mode change requires new feedback
    grid.shown(first + 2, phase + 1, phase);  // invalid future sample
    assert(!grid.next(first + 4, phase, 33'333'333));
    grid.shown(first + 2, phase, phase);
    assert(grid.next(first + 4, phase, 33'333'333));
    grid.refresh(0, phase);
    assert(!grid.next(first + 6, phase, 33'333'333));
    // Driver reports 16.68 ms but the display actually holds each refresh for 16.667 ms.
    grid.refresh(16'680'000, phase);
    grid.shown(first, phase, phase);
    constexpr auto actual = 16'666'667;
    const auto now = phase + 120LL * actual;
    grid.shown(first + 2, now, now);
    const auto a = grid.next(first + 4, now, 33'333'333);
    const auto b = grid.next(first + 6, now + 2 * actual, 33'333'333);
    assert(b - a == 2 * actual);
}
