// See motion.h. The sensor thread feeds motion_filter.h; read() hands out its latest result.

#include "nnsdk/motion.h"

#include <android/looper.h>
#include <android/sensor.h>
#include <time.h>

#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <mutex>
#include <string>
#include <thread>

#include "nnsdk/ini.h"

namespace nnsdk::motion {
namespace {

constexpr int kSampleRateHz = 200;
constexpr int64_t kIdleStopNs = 2'000'000'000;  // the game hasn't asked for this long: let the sensors go
constexpr int64_t kSettingsCheckNs = 1'000'000'000;

int64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

std::mutex g_lock;
Filter g_filter;
Reading g_latest;
int64_t g_delta_ns = 5'000'000;
bool g_have_samples = false;
bool g_enabled = false;
std::atomic<bool> g_running{false};
std::atomic<int64_t> g_last_read_ns{0};

float percent(const ini::Values& values, const char* name, float fallback) {
    const auto it = values.find(name);
    return it == values.end() ? fallback : std::strtof(it->second.c_str(), nullptr);
}

// mhr.ini: gyro (on/off), gyro_sensitivity (%), gyro_deadzone (%), gyro_smoothing (%), gyro_shock, gyro_invert_yaw,
// gyro_invert_pitch. The dead zone's 100 % is 0.5 rad/s.
Settings load_settings(bool* enabled) {
    const ini::Values values = ini::read();
    *enabled = ini::on(values, "gyro", false);
    Settings s;
    s.sensitivity = percent(values, "gyro_sensitivity", 100.0f) / 100.0f;
    s.dead_zone = percent(values, "gyro_deadzone", 13.0f) / 100.0f * 0.5f;
    s.smoothing = std::min(0.95f, std::max(0.0f, percent(values, "gyro_smoothing", 60.0f) / 100.0f));
    s.shock_filter = ini::on(values, "gyro_shock", true);
    s.invert_yaw = ini::on(values, "gyro_invert_yaw", false);
    s.invert_pitch = ini::on(values, "gyro_invert_pitch", false);
    return s;
}

void sensor_thread() {
    ALooper* looper = ALooper_prepare(ALOOPER_PREPARE_ALLOW_NON_CALLBACKS);
    ASensorManager* manager = ASensorManager_getInstance();
    const ASensor* gyroscope = manager ? ASensorManager_getDefaultSensor(manager, ASENSOR_TYPE_GYROSCOPE) : nullptr;
    const ASensor* accelerometer = manager ? ASensorManager_getDefaultSensor(manager, ASENSOR_TYPE_ACCELEROMETER) : nullptr;
    ASensorEventQueue* queue = (gyroscope && accelerometer) ? ASensorManager_createEventQueue(manager, looper, 1, nullptr, nullptr) : nullptr;
    if (!queue) {
        printf("[motion] no gyroscope and accelerometer to use\n");
        std::lock_guard<std::mutex> lock(g_lock);
        g_enabled = false;
        g_running = false;
        return;
    }
    const int period_us = 1'000'000 / kSampleRateHz;
    if (ASensorEventQueue_registerSensor(queue, gyroscope, period_us, 0) < 0 ||
        ASensorEventQueue_registerSensor(queue, accelerometer, period_us, 0) < 0) {
        fprintf(stderr, "[motion] could not start the motion sensors\n");
        ASensorManager_destroyEventQueue(manager, queue);
        g_running = false;
        return;
    }
    printf("[motion] sensors on at %d Hz\n", kSampleRateHz);

    int64_t last_gyro_ns = 0;
    int64_t last_check_ns = 0;
    while (now_ns() - g_last_read_ns.load() < kIdleStopNs) {
        ALooper_pollOnce(100, nullptr, nullptr, nullptr);
        ASensorEvent events[32];
        const ssize_t count = ASensorEventQueue_getEvents(queue, events, 32);
        std::lock_guard<std::mutex> lock(g_lock);
        for (ssize_t i = 0; i < count; i++) {
            const ASensorEvent& e = events[i];
            if (e.type == ASENSOR_TYPE_ACCELEROMETER) {
                const float v[3] = {e.acceleration.x, e.acceleration.y, e.acceleration.z};
                g_filter.on_accelerometer(v, e.timestamp);
            } else if (e.type == ASENSOR_TYPE_GYROSCOPE) {
                const float v[3] = {e.vector.x, e.vector.y, e.vector.z};
                const int64_t dt = last_gyro_ns ? e.timestamp - last_gyro_ns : period_us * 1000;
                last_gyro_ns = e.timestamp;
                g_filter.on_gyroscope(v, e.timestamp, dt);
                g_latest = g_filter.reading();
                g_delta_ns = dt;
                g_have_samples = true;
            }
        }
        if (const int64_t now = now_ns(); now - last_check_ns > kSettingsCheckNs) {
            last_check_ns = now;
            bool enabled = false;
            const Settings s = load_settings(&enabled);
            g_filter.configure(s);
            if (!enabled) {
                g_enabled = false;
                break;
            }
        }
    }
    ASensorEventQueue_disableSensor(queue, gyroscope);
    ASensorEventQueue_disableSensor(queue, accelerometer);
    ASensorManager_destroyEventQueue(manager, queue);
    printf("[motion] sensors off\n");
    std::lock_guard<std::mutex> lock(g_lock);
    g_have_samples = false;
    g_running = false;
}

}  // namespace

bool read(Reading* out, int64_t* delta_time_ns) {
    g_last_read_ns = now_ns();
    if (!g_running.load()) {
        // At most one check of the file per start attempt; the thread keeps checking once it runs
        static std::atomic<int64_t> last_try_ns{0};
        int64_t last = last_try_ns.load();
        const int64_t now = now_ns();
        if (now - last < kSettingsCheckNs || !last_try_ns.compare_exchange_strong(last, now)) return false;
        bool enabled = false;
        const Settings s = load_settings(&enabled);
        if (!enabled || g_running.exchange(true)) return false;
        {
            std::lock_guard<std::mutex> lock(g_lock);
            g_filter = Filter();
            g_filter.configure(s);
            g_enabled = true;
        }
        std::thread(sensor_thread).detach();
        return false;
    }
    std::lock_guard<std::mutex> lock(g_lock);
    if (!g_enabled || !g_have_samples) return false;
    *out = g_latest;
    *delta_time_ns = g_delta_ns;
    return true;
}

}  // namespace nnsdk::motion
