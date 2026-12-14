#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>

namespace nvn::hud {

struct BatteryPower {
    enum Kind : int32_t { Pending, Unavailable, Device, BatteryNet };
    Kind kind = Pending;
    float watts = 0;

    static BatteryPower from_android(int plugged, int status, int microamps, int millivolts) {
        constexpr int discharging = 3;  // BatteryManager.BATTERY_STATUS_DISCHARGING
        if (plugged < 0 || microamps == INT32_MIN || millivolts <= 0) return {Unavailable};
        if (!plugged && (status != discharging || !microamps)) return {Unavailable};
        // OEMs disagree on current polarity. Preserve reversals within the
        // averaging window and take the magnitude only after summing.
        return {plugged ? BatteryNet : Device, static_cast<float>(double(microamps) * millivolts / 1e9)};
    }
};

// Only the presenter touches this window. A missing reading, pause or power
// source change must never carry a charging sample into the discharge average.
class PowerMeter {
public:
    static constexpr int64_t expiry = 2'500'000'000;

    void update(BatteryPower sample, int64_t now) {
        if (now - last_ > expiry) clear();
        if (sample.kind == BatteryPower::Pending) return;
        if (sample.kind != kind_) clear();
        kind_ = sample.kind;
        last_ = now;
        if (kind_ == BatteryPower::Unavailable) return;
        samples_[next_] = sample.watts;
        next_ = (next_ + 1) % 3;
        if (count_ < 3) ++count_;
    }

    bool format(char* text, size_t size) const {
        if (!count_) {
            snprintf(text, size, "POWER N/A");
            return false;
        }
        float total = 0;
        for (int i = 0; i < count_; ++i) total += samples_[i];
        snprintf(text, size, "%s %.1f W", kind_ == BatteryPower::Device ? "POWER" : "BATT NET", std::abs(total) / count_);
        return true;
    }

private:
    void clear() {
        kind_ = BatteryPower::Unavailable;
        count_ = next_ = 0;
    }
    int64_t last_ = 0;
    BatteryPower::Kind kind_ = BatteryPower::Unavailable;
    float samples_[3]{};
    int count_ = 0, next_ = 0;
};

}  // namespace nvn::hud
