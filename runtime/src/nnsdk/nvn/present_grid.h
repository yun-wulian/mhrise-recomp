#pragma once
#include <algorithm>
#include <cmath>
#include <cstdint>
#include <cstdlib>

namespace nvn {

// Presentation times in nanoseconds on CLOCK_MONOTONIC. Only pace whole multiples of the display period.
// Adapted from test-hud's GridPacer, based on gu-native's presentation timing approach.
class PresentGrid {
public:
    void refresh(int64_t period, int64_t now) {
        if (period < 2'000'000 || period > 50'000'000) period = 0;
        if (std::abs(period - reported_) <= reported_ / 100) return;
        *this = {};
        reported_ = period_ = period;
        margin_ = period * 2;
        margin_at_ = now;
    }

    void shown(uint32_t id, int64_t actual, int64_t now) {
        if (!reported_ || !(id & 0x80000000u) || !(id & 1u) || actual <= 0 || actual > now ||
            now - actual > 2'000'000'000) return;
        vsync_ = std::max(vsync_, actual);
        // Align to the latest observed refresh. Correct small errors in the nominal rate over a bounded span.
        if (!ref_ || actual < ref_) ref_ = actual;
        if (actual - ref_ >= 2'000'000'000) {
            const int64_t elapsed = actual - ref_;
            const auto cycles = (elapsed + reported_ / 2) / reported_;
            const auto measured = (elapsed + cycles / 2) / cycles;
            if (std::abs(measured - reported_) <= reported_ / 100) period_ = measured;
            ref_ = actual;
        }
        auto& sent = history_[(id >> 1) % 64];
        if (sent.id != id || !sent.slot) return;
        const int64_t delay = actual - sent.slot;
        sent = {};
        // Some displays always report one extra refresh. Measure misses relative to their own baseline.
        delays_[samples_++ % 32] = delay;
        if (samples_ < 8) return;
        const int64_t base = *std::min_element(delays_, delays_ + std::min(samples_, 32u));
        if (delay <= base + period_ / 2) return;
        if (late_at_ && now - late_at_ < 30'000'000'000 && now - margin_at_ > 10'000'000'000) {
            margin_ = std::min(margin_ + 2'000'000, 3 * period_);
            margin_at_ = now;
            late_at_ = 0;
        } else {
            late_at_ = now;
        }
    }

    // Return zero to collect timing feedback without delaying a present.
    int64_t next(uint32_t id, int64_t now, int64_t frame_ns) {
        if (!period_ || !vsync_ || now - vsync_ > 2'000'000'000 || frame_ns <= 0) {
            reset_slots();
            return 0;
        }
        const double ratio = double(frame_ns) / double(period_);
        const auto holds = std::llround(ratio);
        if (holds < 2 || std::abs(ratio - double(holds)) > 0.08) {
            reset_slots();
            return 0;
        }
        if (holds != holds_ || now - last_slot_ > 4 * frame_ns) reset_slots();
        holds_ = holds;
        const int64_t target = now + margin_;
        int64_t earliest = align(target);
        if (earliest < target) earliest += period_;
        int64_t slot = earliest;
        if (last_slot_) {
            const auto wanted = align(last_slot_) + (recover_ ? 1 : holds) * period_;
            recover_ = earliest - wanted > period_;
            if (wanted < earliest) {
                if (moved_ && now - moved_ < 10'000'000'000)
                    window_ = std::min<int64_t>(window_ * 2, 32'000'000'000);
                moved_ = early_ = 0;
            } else {
                slot = wanted;
                // If frames keep arriving early, take back just one refresh instead of jumping a full frame.
                if (wanted - earliest >= period_) {
                    if (!early_) early_ = now;
                    if (now - early_ >= window_) {
                        slot -= period_;
                        moved_ = now;
                        early_ = 0;
                    }
                } else {
                    early_ = 0;
                }
            }
        }
        last_slot_ = slot;
        history_[(id >> 1) % 64] = {id, slot};
        return slot - period_ / 2;
    }

private:
    void reset_slots() {
        last_slot_ = early_ = moved_ = 0;
        recover_ = false;
    }
    int64_t align(int64_t time) const {
        const int64_t d = time - vsync_;
        const int64_t ticks = d >= 0 ? (d + period_ / 2) / period_ : -((-d + period_ / 2) / period_);
        return vsync_ + ticks * period_;
    }
    struct Sent { uint32_t id; int64_t slot; };
    Sent history_[64]{};
    int64_t delays_[32]{};
    uint32_t samples_ = 0;
    int64_t reported_ = 0, period_ = 0, vsync_ = 0, ref_ = 0, margin_ = 0, margin_at_ = 0, late_at_ = 0;
    int64_t holds_ = 0, last_slot_ = 0, early_ = 0, moved_ = 0, window_ = 2'000'000'000;
    bool recover_ = false;
};
}  // namespace nvn
