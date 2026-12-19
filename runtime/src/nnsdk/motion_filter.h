#pragma once
// The phone's gyroscope and accelerometer turned into what a Switch controller's six-axis sensor reports (nn::hid's
// SixAxisSensorState). Plain maths, no Android in it, so tools/tests/motion_filter_test.cpp can run it on a computer.
//
// Frames. Android gives the vectors in the phone's own frame (x right, y up, z out of the screen, with the phone upright
// in portrait). The game runs in landscape, so the first step is to turn them into the screen's frame (rotation 90: the
// phone's top to the left, or 270: to the right). The Switch's frame is x right, y away from the player, z up. Both
// steps are proper rotations, so they apply the same way to the acceleration and to the angular velocity.
//
// What the game reads: the angular velocity (turns per second) is what the camera aims with, so that is where the
// cleaning goes: the resting drift is subtracted, a small dead zone and a light smoothing keep the hand's tremor out, and a
// knock (a trigger pressed on a clamp-on controller, a tap on the screen) mutes it for a moment. The attitude (angle and
// direction) is integrated from the same rates and levelled with gravity; there is no compass, so it can't know where
// north is and the heading only holds as long as the rates do.

#include <algorithm>
#include <cmath>
#include <cstdint>

namespace nnsdk::motion {

constexpr float kGravity = 9.80665f;  // m/s^2 in one G
constexpr float kTurn = 6.28318531f;  // radians in a turn

struct Settings {
    float sensitivity = 1.0f;        // multiplies the angular velocity
    float dead_zone = 0.065f;        // rad/s: slower turns than this are taken as the hand holding still
    float smoothing = 0.6f;          // 0..1: how much of the last value is kept (0 follows the phone exactly)
    bool shock_filter = true;
    float shock_threshold_g = 0.40f; // how far the acceleration has to be from 1 G to count as a knock
    int64_t shock_mute_ns = 90'000'000;
    bool invert_yaw = false;
    bool invert_pitch = false;
};

// What GetSixAxisSensorState hands over, in the Switch's frame
struct Reading {
    float acceleration[3] = {0.0f, 0.0f, -1.0f};  // G; at rest, upright: gravity pulls along -z
    float angular_velocity[3] = {};                // turns per second
    float angle[3] = {};                           // turns, summed up from the angular velocity
    float direction[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};  // row i: the sensor's axis i written in world coordinates
};

// Phone frame to the Switch's. rotation: 90 or 270 (the landscape the screen is in).
inline void to_switch_frame(const float phone[3], int rotation, float out[3]) {
    const float x = rotation == 270 ? -phone[1] : phone[1];  // the screen's x
    const float y = rotation == 270 ? phone[0] : -phone[0];  // the screen's y
    const float z = phone[2];
    out[0] = x;
    out[1] = -z;
    out[2] = y;
}

class Filter {
public:
    void configure(const Settings& s) { settings_ = s; }

    // The screen's landscape, from where gravity points: with the phone's top to the left (rotation 90) the screen's
    // "up" is the phone's -x, and the accelerometer reads "up". Between the two it keeps the last one.
    void note_gravity(const float phone_accel[3]) {
        if (phone_accel[0] < -3.0f) rotation_ = 90;
        else if (phone_accel[0] > 3.0f) rotation_ = 270;
    }
    int rotation() const { return rotation_; }

    void on_accelerometer(const float phone_accel[3], int64_t now_ns) {
        note_gravity(phone_accel);
        float up[3];
        to_switch_frame(phone_accel, rotation_, up);
        for (int k = 0; k < 3; k++) accel_[k] = -up[k] / kGravity;  // the Switch's sign: gravity reads downwards
        const float magnitude = norm(accel_);
        shaken_ = std::fabs(magnitude - 1.0f) > settings_.shock_threshold_g;
        if (shaken_ && settings_.shock_filter) mute_until_ns_ = now_ns + settings_.shock_mute_ns;
        fresh_accel_ = true;
        if (!levelled_ && magnitude > 0.5f) {
            level_to(accel_);
            levelled_ = true;
        }
    }

    // dt_ns: time since the last gyroscope sample
    void on_gyroscope(const float phone_rate[3], int64_t now_ns, int64_t dt_ns) {
        float rate[3];
        to_switch_frame(phone_rate, rotation_, rate);
        const float dt = std::clamp(static_cast<float>(dt_ns) * 1e-9f, 0.0f, 0.05f);

        // The resting drift: while the phone is still, the bias follows what the gyroscope says
        float unbiased[3];
        for (int k = 0; k < 3; k++) unbiased[k] = rate[k] - bias_[k];
        const bool still = norm(unbiased) < 0.05f && !shaken_ && std::fabs(norm(accel_) - 1.0f) < 0.05f;
        if (still) {
            for (int k = 0; k < 3; k++) bias_[k] += (rate[k] - bias_[k]) * 0.002f;
            for (int k = 0; k < 3; k++) unbiased[k] = rate[k] - bias_[k];
        }

        // The attitude takes the corrected rates; the game gets the cleaned ones
        float corrected[3] = {unbiased[0], unbiased[1], unbiased[2]};
        apply_gravity_pull(corrected);
        turn(corrected, dt);

        float shaped[3];
        const float speed = norm(unbiased);
        const float kept = speed > settings_.dead_zone ? (speed - settings_.dead_zone) / speed : 0.0f;  // smooth edge
        const bool muted = settings_.shock_filter && now_ns < mute_until_ns_;
        for (int k = 0; k < 3; k++) shaped[k] = muted ? 0.0f : unbiased[k] * kept * settings_.sensitivity;
        if (settings_.invert_yaw) shaped[2] = -shaped[2];
        if (settings_.invert_pitch) shaped[0] = -shaped[0];
        const float follow = 1.0f - settings_.smoothing;
        for (int k = 0; k < 3; k++) {
            smooth_[k] += (shaped[k] - smooth_[k]) * follow;
            reading_.angular_velocity[k] = smooth_[k] / kTurn;
            reading_.angle[k] = std::fmod(reading_.angle[k] + reading_.angular_velocity[k] * dt, 1.0f);
        }
        for (int k = 0; k < 3; k++) reading_.acceleration[k] = accel_[k];
        for (int k = 0; k < 9; k++) reading_.direction[k] = direction_[k];
    }

    const Reading& reading() const { return reading_; }
    bool has_attitude() const { return levelled_; }

private:
    static float norm(const float v[3]) { return std::sqrt(v[0] * v[0] + v[1] * v[1] + v[2] * v[2]); }
    static void cross(const float a[3], const float b[3], float out[3]) {
        out[0] = a[1] * b[2] - a[2] * b[1];
        out[1] = a[2] * b[0] - a[0] * b[2];
        out[2] = a[0] * b[1] - a[1] * b[0];
    }
    static float dot(const float a[3], const float b[3]) { return a[0] * b[0] + a[1] * b[1] + a[2] * b[2]; }

    // The attitude that has gravity (the reading, which points down in the sensor's frame) where it was measured and the
    // heading at zero
    void level_to(const float down[3]) {
        float up[3] = {-down[0], -down[1], -down[2]};
        const float n = norm(up);
        for (float& c : up) c /= n;
        // The world's x: the sensor's x with what lies along "up" taken out (the sensor's y if x is along it)
        float world_x[3] = {1.0f, 0.0f, 0.0f};
        float along = dot(world_x, up);
        if (std::fabs(along) > 0.95f) world_x[0] = 0.0f, world_x[1] = 1.0f, along = dot(world_x, up);
        for (int k = 0; k < 3; k++) world_x[k] -= along * up[k];
        const float nx = norm(world_x);
        for (float& c : world_x) c /= nx;
        float world_y[3];
        cross(up, world_x, world_y);
        for (int i = 0; i < 3; i++) {  // row i: the sensor's axis i in world coordinates
            direction_[3 * i + 0] = world_x[i];
            direction_[3 * i + 1] = world_y[i];
            direction_[3 * i + 2] = up[i];
        }
    }

    // Adds a pull towards the measured gravity to the rates (a fresh accelerometer sample at a time, and only when it is
    // plausibly just gravity: a knock isn't)
    void apply_gravity_pull(float rate[3]) {
        if (!fresh_accel_ || !levelled_) return;
        fresh_accel_ = false;
        const float magnitude = norm(accel_);
        if (magnitude < 0.75f || magnitude > 1.25f) return;
        float measured[3] = {accel_[0] / magnitude, accel_[1] / magnitude, accel_[2] / magnitude};
        const float predicted[3] = {-direction_[2], -direction_[5], -direction_[8]};  // world's down in sensor axes
        float pull[3];
        cross(measured, predicted, pull);
        constexpr float kGain = 0.5f;
        for (int k = 0; k < 3; k++) rate[k] += kGain * pull[k];
    }

    // Turns the attitude by the rates (rad/s, sensor axes) over dt seconds
    void turn(const float rate[3], float dt) {
        if (!levelled_) return;
        float world_rate[3] = {};  // the same turn, in world coordinates: sum of rate[i] times the sensor's axis i
        for (int i = 0; i < 3; i++)
            for (int j = 0; j < 3; j++) world_rate[j] += rate[i] * direction_[3 * i + j];
        for (int i = 0; i < 3; i++) {
            float* axis = &direction_[3 * i];
            float change[3];
            cross(world_rate, axis, change);
            for (int j = 0; j < 3; j++) axis[j] += change[j] * dt;
        }
        orthonormalise();
    }

    void orthonormalise() {
        float* x = &direction_[0];
        float* y = &direction_[3];
        float* z = &direction_[6];
        const float nx = norm(x);
        for (int j = 0; j < 3; j++) x[j] /= nx;
        const float xy = dot(x, y);
        for (int j = 0; j < 3; j++) y[j] -= xy * x[j];
        const float ny = norm(y);
        for (int j = 0; j < 3; j++) y[j] /= ny;
        cross(x, y, z);
    }

    Settings settings_;
    Reading reading_;
    float accel_[3] = {0.0f, 0.0f, -1.0f};
    float bias_[3] = {};
    float smooth_[3] = {};
    float direction_[9] = {1, 0, 0, 0, 1, 0, 0, 0, 1};
    int rotation_ = 90;
    bool shaken_ = false;
    bool fresh_accel_ = false;
    bool levelled_ = false;
    int64_t mute_until_ns_ = 0;
};

}  // namespace nnsdk::motion
