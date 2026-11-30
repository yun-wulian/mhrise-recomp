#include "nnsdk/nvn/battery_power.h"

#include <cstring>

static bool shows(int plugged, int microamps, int millivolts, const char* expected, bool available = true) {
    char line[40];
    const auto power = nvn::hud::BatteryPower::from_android(plugged, microamps, millivolts);
    return power.format(line, sizeof line) == available && std::strcmp(line, expected) == 0;
}

int main() {
    return !(shows(0, -2500000, 4000, "DEVICE EST 10.0 W") &&
             shows(1, 1500000, 4000, "BATT NET +6.0 W") &&
             shows(2, -500000, 4000, "BATT NET -2.0 W") &&
             shows(4, 0, 4000, "BATT NET +0.0 W") &&
             shows(0, 500000, 4000, "DEVICE EST N/A", false) &&
             shows(0, INT32_MIN, 4000, "DEVICE EST N/A", false) &&
             shows(2, -500000, 0, "BATT NET N/A", false) &&
             shows(-1, -500000, 4000, "POWER N/A", false));
}
