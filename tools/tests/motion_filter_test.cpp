// Host-side checks for runtime/src/nnsdk/motion_filter.h.  g++ -std=c++17 -I runtime/src tools/tests/motion_filter_test.cpp
#include <cstdio>
#include <cstdlib>
#include "nnsdk/motion_filter.h"

using namespace nnsdk::motion;

static int failures = 0;
static void check(bool ok, const char* what) {
    if (!ok) { std::printf("FAIL: %s\n", what); failures++; }
}

int main() {
    Settings s;
    s.smoothing = 0.0f;
    // Phone lying flat, screen up: gravity reads +9.8 along z
    const float flat[3] = {0, 0, kGravity};
    // Held upright in landscape (top to the left): the accelerometer reads +g along -x... "up" is the phone's -x
    const float landscape[3] = {-kGravity, 0, 0};

    {   // at rest, flat: Switch frame has gravity along -z? flat means z points up on both, so reading is (0,0,-1)? check magnitude
        Filter f; f.configure(s);
        f.on_accelerometer(flat, 0);
        const Reading& r = f.reading();
        check(std::fabs(std::sqrt(r.acceleration[0]*r.acceleration[0]+r.acceleration[1]*r.acceleration[1]+r.acceleration[2]*r.acceleration[2]) - 1.0f) < 1e-3f, "1 G at rest");
    }
    {   // still gyroscope with a constant bias is learned away
        Filter f; f.configure(s);
        const float bias[3] = {0.03f, -0.02f, 0.01f};
        int64_t t = 0;
        for (int i = 0; i < 4000; i++) {
            f.on_accelerometer(landscape, t);
            f.on_gyroscope(bias, t, 5'000'000);
            t += 5'000'000;
        }
        float m = 0;
        for (float c : f.reading().angular_velocity) m = std::max(m, std::fabs(c));
        check(m < 1e-3f, "bias removed");
    }
    {   // a real turn comes out at the right speed (1 rad/s around the phone's z = 1/2pi turns/s, sensitivity 1, dead zone small)
        Settings t = s; t.dead_zone = 0.0f; t.shock_filter = false;
        Filter f; f.configure(t);
        const float spin[3] = {0, 0, 1.0f};
        int64_t now = 0;
        for (int i = 0; i < 200; i++) { f.on_accelerometer(landscape, now); f.on_gyroscope(spin, now, 5'000'000); now += 5'000'000; }
        float speed = 0;
        for (float c : f.reading().angular_velocity) speed += c * c;
        speed = std::sqrt(speed) * kTurn;
        check(std::fabs(speed - 1.0f) < 0.1f, "turn speed");
    }
    {   // the dead zone swallows a slow drift
        Settings t = s; t.dead_zone = 0.1f; t.shock_filter = false;
        Filter f; f.configure(t);
        const float drift[3] = {0.04f, 0, 0};
        f.on_accelerometer(landscape, 0);
        f.on_gyroscope(drift, 0, 5'000'000);
        float m = 0;
        for (float c : f.reading().angular_velocity) m = std::max(m, std::fabs(c));
        check(m == 0.0f, "dead zone");
    }
    {   // a knock mutes the rates
        Filter f; f.configure(s);
        const float knock[3] = {-kGravity * 2.0f, 0, 0};
        const float spin[3] = {0, 0, 2.0f};
        f.on_accelerometer(knock, 1'000'000);
        f.on_gyroscope(spin, 2'000'000, 5'000'000);
        float m = 0;
        for (float c : f.reading().angular_velocity) m = std::max(m, std::fabs(c));
        check(m == 0.0f, "shock mute");
    }
    {   // the direction matrix stays orthonormal after a long turn
        Settings t = s; t.shock_filter = false;
        Filter f; f.configure(t);
        const float spin[3] = {0.7f, 0.2f, 1.1f};
        int64_t now = 0;
        for (int i = 0; i < 20000; i++) { f.on_accelerometer(landscape, now); f.on_gyroscope(spin, now, 5'000'000); now += 5'000'000; }
        const float* d = f.reading().direction;
        float dot01 = d[0]*d[3]+d[1]*d[4]+d[2]*d[5];
        float n0 = d[0]*d[0]+d[1]*d[1]+d[2]*d[2];
        check(std::fabs(dot01) < 1e-3f && std::fabs(n0 - 1.0f) < 1e-3f, "direction orthonormal");
    }
    {   // the landscape direction follows gravity
        Filter f; f.configure(s);
        const float other[3] = {kGravity, 0, 0};
        f.on_accelerometer(landscape, 0);
        check(f.rotation() == 90, "rotation 90");
        f.on_accelerometer(other, 0);
        check(f.rotation() == 270, "rotation 270");
    }
    std::printf(failures ? "%d failed\n" : "all passed\n", failures);
    return failures ? 1 : 0;
}
