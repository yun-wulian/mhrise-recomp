// Pistas de rendimiento de Android (ADPF, Android 13 en adelante): los hilos críticos (el principal del juego, MainDraw y
// NvnSubmit, los de os.cpp) van en una sesión cuyo objetivo es lo que dura un frame (window.cpp, frame_period_ns), y en cada frame
// se le dice cuánto trabajó el más cargado. Así el sistema sube los relojes (y elige núcleos) para llegar al frame,
// en vez de bajarlos en cada espera del frame y subirlos tarde, que era lo que hacía el ritmo irregular en teléfonos
// fuera de la Flip: con Turnip en una Adreno 725, la GPU del frame en 1,4 ms y aun así frames de 40-80 ms sueltos.
// El trabajo de un hilo es su tiempo de CPU entre dos frames (lo que calculó; sus esperas no cuentan): la suma de los
// tres contaría dos veces lo que se solapa, el más cargado es el que marca el ritmo.
// Las funciones se buscan en libandroid.so al arrancar (la app empieza en Android 9: sin ellas, nada). La sesión se crea
// en un hilo aparte (son llamadas al sistema por binder; el frame solo informa, y eso el sistema lo agrupa).
// <datos>/no_adpf (en vivo): no se informa (el sistema vuelve solo a lo suyo).
#include <dlfcn.h>
#include <fcntl.h>
#include <pthread.h>
#include <sys/types.h>
#include <time.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <thread>
#include <unordered_map>
#include <vector>

#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/hint_threads.h"
#include "nnsdk/nvn/nvn.h"

namespace nvn {

namespace {

struct APerformanceHintManager;
struct APerformanceHintSession;

struct Adpf {
    APerformanceHintManager* (*get_manager)() = nullptr;
    APerformanceHintSession* (*create_session)(APerformanceHintManager*, const int32_t*, size_t, int64_t) = nullptr;
    void (*close_session)(APerformanceHintSession*) = nullptr;
    int (*update_target)(APerformanceHintSession*, int64_t) = nullptr;
    int (*report)(APerformanceHintSession*, int64_t) = nullptr;
    int (*set_threads)(APerformanceHintSession*, const pid_t*, size_t) = nullptr;  // (Android 14)
    bool ok = false;
};

const Adpf& adpf() {
    static const Adpf api = [] {
        Adpf a;
        void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
        if (lib) {
            a.get_manager = reinterpret_cast<decltype(a.get_manager)>(dlsym(lib, "APerformanceHint_getManager"));
            a.create_session = reinterpret_cast<decltype(a.create_session)>(dlsym(lib, "APerformanceHint_createSession"));
            a.close_session = reinterpret_cast<decltype(a.close_session)>(dlsym(lib, "APerformanceHint_closeSession"));
            a.update_target =
                reinterpret_cast<decltype(a.update_target)>(dlsym(lib, "APerformanceHint_updateTargetWorkDuration"));
            a.report = reinterpret_cast<decltype(a.report)>(dlsym(lib, "APerformanceHint_reportActualWorkDuration"));
            a.set_threads = reinterpret_cast<decltype(a.set_threads)>(dlsym(lib, "APerformanceHint_setThreads"));
        }
        a.ok = a.get_manager && a.create_session && a.close_session && a.update_target && a.report;
        NVN_LOG("performance hints (ADPF): %s\n", a.ok ? "yes" : "no (Android older than 13)");
        return a;
    }();
    return api;
}

std::atomic<APerformanceHintSession*> g_session{nullptr};
std::atomic<bool> g_busy{false};  // hay un hilo creando la sesión o cambiando sus hilos
std::atomic<bool> g_cpu_capped{false};  // OEM skin/battery thermal engine lowered scaling_max_freq
std::vector<pid_t> g_in_session;  // published by the worker when g_busy becomes false
int64_t g_target = 0;

long read_sysfs_long(const char* path) {
    const int fd = open(path, O_RDONLY | O_CLOEXEC);
    if (fd < 0) return -1;
    char buf[32];
    const ssize_t n = read(fd, buf, sizeof(buf) - 1);
    close(fd);
    if (n <= 0) return -1;
    buf[n] = '\0';
    return atol(buf);
}

// El reloj de CPU de otro hilo del proceso (el de pthread_getcpuclockid, desde su tid)
int64_t thread_cpu_ns(pid_t tid) {
    const clockid_t clock = static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6);  // CPUCLOCK_SCHED por hilo
    timespec ts{};
    if (clock_gettime(clock, &ts) != 0) return -1;
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

int64_t monotonic_ns() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

// Crea la sesión, o le cambia los hilos, desde un hilo propio
void regroup(std::vector<pid_t> tids, int64_t target) {
    g_busy = true;
    std::thread([tids = std::move(tids), target] {
        pthread_setname_np(pthread_self(), "PistasADPF");
        const Adpf& a = adpf();
        if (auto* manager = a.get_manager()) {
            auto create = [&](const int32_t* ids, size_t count) {
                return a.create_session(manager, ids, count, target);
            };
            auto* session = g_session.load();
            auto apply = [&](const std::vector<int32_t>& ids) {
                if (session) return a.set_threads(session, ids.data(), ids.size()) == 0;
                session = create(ids.data(), ids.size());
                return session != nullptr;
            };
            auto accepted = hint_threads(tids, apply, create, a.close_session);
            NVN_LOG("performance hints: accepted %zu of %zu threads, target %.1f ms\n",
                    accepted.size(), tids.size(), target / 1e6);
            if (!accepted.empty()) {
                g_in_session = std::move(accepted);
                g_session = session;
            }
        }
        g_busy = false;
    }).detach();
}

}  // namespace

void perf_hint_frame(int64_t period_ns) {
    static std::unordered_map<pid_t, int64_t> last_cpu;
    static bool given_up = false;
    if (given_up || NVN_FLAG("no_adpf") || g_busy.load()) return;
    const Adpf& a = adpf();
    if (!a.ok) {
        given_up = true;
        return;
    }
    const int64_t target = std::max<int64_t>(period_ns, 8'000'000);
    std::vector<pid_t> tids = critical_threads();
    std::sort(tids.begin(), tids.end());
    APerformanceHintSession* s = g_session.load();

    // Los hilos: la sesión se crea con los que haya; si cambian, se rehace (sin setThreads, Android 13, se queda con los
    // primeros: los tres críticos viven todo el juego)
    // Remember the full request separately so a rejected thread won't cause a retry every frame.
    static std::vector<pid_t> requested;
    if (!tids.empty() && tids != requested && (!s || a.set_threads)) {
        static int tries = 0;
        if (s || tries++ < 3) {
            requested = tids;
            if (!s) g_target = target;
            regroup(std::move(tids), target);
        }
        return;
    }
    if (!s) return;
    if (target != g_target) {
        g_target = target;
        a.update_target(s, target);
    }

    // El trabajo del frame: el tiempo de CPU del más cargado desde el frame anterior
    static int64_t last_wall = 0;
    const int64_t now_wall = monotonic_ns();
    const int64_t wall_gap = last_wall > 0 ? std::max<int64_t>(now_wall - last_wall, 1) : target;
    last_wall = now_wall;

    int64_t work = 0;
    for (pid_t tid : g_in_session) {
        const int64_t now = thread_cpu_ns(tid);
        if (now < 0) continue;  // el hilo terminó
        auto [it, fresh] = last_cpu.try_emplace(tid, now);
        if (!fresh) work = std::max(work, now - it->second);
        it->second = now;
    }
    // Ignore multi-frame loading gaps where present() did not run.
    if (work <= 0 || wall_gap > target * 3) return;
    // Detect OEM chassis/skin thermal throttling (where scaling_max_freq drops while AOSP headroom stays ~0.60)
    // and proactively release latched PowerHAL uclamp boosts instead of pushing high voltage against thermal caps.
    const float heat = thermal_headroom();
    const bool warm_or_capped = g_cpu_capped.load(std::memory_order_relaxed) || heat >= 0.58f;
    static bool boost_paused = false;
    if (warm_or_capped) {
        if (!boost_paused) {
            a.report(s, target / 2);
            boost_paused = true;
        }
        return;
    }
    boost_paused = false;
    if (wall_gap > target + target / 2) work = (work * target) / wall_gap;
    a.report(s, std::min(work, target));
}

// ---- thermal headroom ----------------------------------------------------------------------------------------------
// Android's own forecast of throttling (AThermal_getThermalHeadroom, Android 12): for the overlay's HEAT line. Android asks for no more than one reading every 10 s, so a thread of its own keeps
// the last one; the frame only reads an atomic.

namespace {
struct AThermalManager;
std::atomic<float> g_headroom{-1.0f};
}  // namespace

float thermal_headroom() {
    static const bool started = [] {
        std::thread([] {
            pthread_setname_np(pthread_self(), "Thermal");
            void* lib = dlopen("libandroid.so", RTLD_NOW | RTLD_LOCAL);
            auto acquire = lib ? reinterpret_cast<AThermalManager* (*)()>(dlsym(lib, "AThermal_acquireManager")) : nullptr;
            auto headroom = lib ? reinterpret_cast<float (*)(AThermalManager*, int)>(dlsym(lib, "AThermal_getThermalHeadroom"))
                                : nullptr;
            AThermalManager* m = acquire && headroom ? acquire() : nullptr;
            NVN_LOG("thermal headroom: %s\n", m ? "yes" : "no (Android older than 12)");
            const int ncpus = std::clamp<int>(static_cast<int>(sysconf(_SC_NPROCESSORS_CONF)), 1, 16);
            long hw_max[16] = {};
            for (int i = 0; i < ncpus; ++i) {
                char p[96];
                snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/cpuinfo_max_freq", i);
                hw_max[i] = read_sysfs_long(p);
            }
            for (uint32_t tick = 0;; ++tick) {
                if (m && (tick % 4 == 0)) {  // >= 12 s between AThermal readings
                    const float h = headroom(m, 0);
                    if (h == h) g_headroom.store(h, std::memory_order_relaxed);
                }
                bool capped = false;
                for (int i = 0; i < ncpus; ++i) {
                    if (hw_max[i] <= 0) continue;
                    char p[96];
                    snprintf(p, sizeof p, "/sys/devices/system/cpu/cpu%d/cpufreq/scaling_max_freq", i);
                    const long cur_max = read_sysfs_long(p);
                    if (cur_max > 0 && cur_max <= (hw_max[i] * 92) / 100) {
                        capped = true;
                        break;
                    }
                }
                g_cpu_capped.store(capped, std::memory_order_relaxed);
                timespec ts{3, 0};
                nanosleep(&ts, nullptr);
            }
        }).detach();
        return true;
    }();
    (void)started;
    return g_headroom.load(std::memory_order_relaxed);
}

}  // namespace nvn
