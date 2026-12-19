#pragma once
#include <cstdint>

namespace nnsdk {
struct TickSource {
    static constexpr int64_t switch_hz = 19'200'000;
    int64_t frequency;
    bool use_clock;

    static constexpr TickSource select(int64_t reported, int64_t measured, bool force_clock, bool force_counter) {
        auto matches = [](int64_t hz) {
            return hz >= switch_hz - switch_hz / 100 && hz <= switch_hz + switch_hz / 100;
        };
        if (!force_clock && reported > 0 && (force_counter || (matches(reported) && matches(measured))))
            return {reported, false};
        return {switch_hz, true};
    }

    // 19.2 MHz is 12 ticks per 625 ns. Split before multiplying for long uptimes.
    static constexpr int64_t from_ns(int64_t ns) {
        return ns / 625 * 12 + ns % 625 * 12 / 625;
    }
};
}  // namespace nnsdk
