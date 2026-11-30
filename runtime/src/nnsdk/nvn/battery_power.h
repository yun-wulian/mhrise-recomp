#pragma once

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <limits>

namespace nvn::hud {

struct BatteryPower {
    int32_t plugged = -1;
    float watts = std::numeric_limits<float>::quiet_NaN();

    static BatteryPower from_android(int32_t plugged, int32_t microamps, int32_t millivolts) {
        if (plugged < 0 || microamps == INT32_MIN || millivolts <= 0 || (!plugged && microamps > 0))
            return {plugged, std::numeric_limits<float>::quiet_NaN()};
        const double net = double(microamps) * millivolts / 1e9;
        return {plugged, static_cast<float>(plugged ? net : std::abs(net))};
    }

    bool format(char* text, size_t size) const {
        if (std::isfinite(watts)) {
            snprintf(text, size, plugged ? "BATT NET %+.1f W" : "DEVICE EST %.1f W", watts);
            return true;
        }
        snprintf(text, size, "%s N/A", plugged < 0 ? "POWER" : plugged ? "BATT NET" : "DEVICE EST");
        return false;
    }
};

}  // namespace nvn::hud
