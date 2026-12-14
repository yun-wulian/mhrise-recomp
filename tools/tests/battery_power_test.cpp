#include "nnsdk/nvn/battery_power.h"

#include <cassert>
#include <cstring>

using nvn::hud::BatteryPower;
using nvn::hud::PowerMeter;

int main() {
    PowerMeter meter;
    auto check = [&](int ms, BatteryPower sample, const char* expected) {
        meter.update(sample, int64_t(ms) * 1'000'000);
        char text[32];
        bool valid = meter.format(text, sizeof text);
        assert(valid == (std::strcmp(expected, "POWER N/A") != 0));
        assert(!std::strcmp(text, expected));
    };
    const auto sample = BatteryPower::from_android;
    check(0, {}, "POWER N/A");
    check(1000, sample(0, 3, -2500000, 4000), "POWER 10.0 W");
    check(1500, {}, "POWER 10.0 W");
    check(2000, sample(0, 3, -1500000, 4000), "POWER 8.0 W");
    check(3000, sample(0, 3, -2000000, 4000), "POWER 8.0 W");
    check(4000, sample(0, 3, -1000000, 4000), "POWER 6.0 W");
    // The TB323FU reports negative current while charging. Plugged current can reverse under load.
    check(5000, sample(1, 2, -250000, 4400), "BATT NET 1.1 W");
    check(6000, sample(1, 2, 750000, 4400), "BATT NET 1.1 W");
    check(7000, sample(0, 3, 2000000, 4000), "POWER 8.0 W");
    check(10000, {}, "POWER N/A");
    check(11000, sample(0, 3, -1000000, 4000), "POWER 4.0 W");
    check(12000, sample(0, 3, INT32_MIN, 4000), "POWER N/A");
    check(13000, sample(0, 3, 0, 4000), "POWER N/A");
    check(14000, sample(0, 2, -1000000, 4000), "POWER N/A");
    check(15000, sample(2, 2, 1000000, 0), "POWER N/A");
    check(16000, sample(-1, 0, 1000000, 4000), "POWER N/A");
    check(17000, sample(4, 5, 0, 4000), "BATT NET 0.0 W");
}
