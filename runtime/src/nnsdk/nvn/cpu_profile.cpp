// In-process CPU profile of the critical threads, and the SoC's clocks, to see where their CPU time goes and at what
// frequency they run, without root or simpleperf (on the Lenovo tablet SELinux denies perf_event to the shell).
//
// <datos>/perfil_cpu (live): while it exists, each critical thread (NvnSubmit, MainDraw, the game's main thread; os.cpp)
// gets a timer on its own CPU clock (timer_create on the thread's clock, SIGEV_THREAD_ID) that sends it SIGPROF. The
// kernel checks those timers on the scheduler tick, so this samples at the tick rate and only while the thread runs:
// the samples split like its CPU time. The handler stores pc, lr and the x29 chain (inside the thread's stack) in a
// lock-free ring; a thread of its own drains it to <datos>/perfil-cpu-<t>.bin, with the loaded modules
// (dl_iterate_phdr: base, executable segments, build-id), for tools/perfil_cpu.py to symbolize on the PC. Removing the
// file closes it (and says so in the log). The handler stays installed afterwards (a late SIGPROF must not kill the
// process); without a profile it only returns.
//
// With hunt_pace or perfil_cpu, one "hunt clocks" line per second (same t_ms as "hunt pace"): current and allowed
// frequency of each CPU cluster, GPU busy (kgsl gpubusy, if readable), thermal headroom, and the CPU share and core of
// each critical thread. That is the timeline the progressive-slowdown logs lacked.
#include <dirent.h>
#include <elf.h>
#include <errno.h>
#include <link.h>
#include <pthread.h>
#include <signal.h>
#include <time.h>
#include <ucontext.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <string>
#include <thread>
#include <vector>

#include "nnsdk/ini.h"
#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/nvn.h"

namespace nvn {

namespace {

constexpr uint32_t kMaxFrames = 32;
constexpr uint64_t kSlots = 8192;  // ring capacity (a power of two): ~10 s of three threads at a 250 Hz tick
constexpr int kMaxTargets = 8;
constexpr long kTimerNs = 1'000'000;  // asked per 1 ms of the thread's CPU; the tick (4 ms at 250 Hz) is the real step
constexpr long kMaxFileBytes = 256L << 20;

int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch())
        .count();
}

// ---- the ring: many signal handlers write, the profile thread reads (bounded MPSC, a sequence number per slot) ----

struct Slot {
    std::atomic<uint64_t> seq{0};
    int32_t tid = 0;
    uint32_t count = 0;
    uint64_t frames[kMaxFrames];
};

struct Ring {
    Slot slots[kSlots];
    std::atomic<uint64_t> head{0};
    uint64_t tail = 0;  // the profile thread's
    std::atomic<uint64_t> dropped{0};
    Ring() {
        for (uint64_t i = 0; i < kSlots; i++) slots[i].seq.store(i, std::memory_order_relaxed);
    }
};

std::atomic<Ring*> g_ring{nullptr};  // made once, never freed: a late signal may still write into it
std::atomic<bool> g_active{false};

struct Target {
    std::atomic<int32_t> tid{0};
    std::atomic<uint64_t> stack_lo{0}, stack_hi{0}, first_sp{0};
    // The profile thread's
    timer_t timer{};
    bool armed = false;
    std::string name;
    int64_t last_cpu_ns = -1;
};
Target g_targets[kMaxTargets];

// Return addresses may carry a pointer-authentication code (system libraries, the driver). XPACLRI strips the one in
// x30 and is a NOP on cores without pointer authentication.
inline uint64_t strip_pac(uint64_t address) {
    register uint64_t x30 asm("x30") = address;
    asm volatile("hint #7" : "+r"(x30));
    return x30;
}

void push(Ring* ring, int32_t tid, const uint64_t* frames, uint32_t count) {
    uint64_t pos = ring->head.load(std::memory_order_relaxed);
    Slot* slot;
    for (;;) {
        slot = &ring->slots[pos & (kSlots - 1)];
        const uint64_t seq = slot->seq.load(std::memory_order_acquire);
        const int64_t diff = static_cast<int64_t>(seq - pos);
        if (diff == 0) {
            if (ring->head.compare_exchange_weak(pos, pos + 1, std::memory_order_relaxed)) break;
        } else if (diff < 0) {  // full: the profile thread is behind
            ring->dropped.fetch_add(1, std::memory_order_relaxed);
            return;
        } else {
            pos = ring->head.load(std::memory_order_relaxed);
        }
    }
    slot->tid = tid;
    slot->count = count;
    for (uint32_t i = 0; i < count; i++) slot->frames[i] = frames[i];
    slot->seq.store(pos + 1, std::memory_order_release);
}

void on_sample(int, siginfo_t*, void* context) {
    Ring* ring = g_ring.load(std::memory_order_acquire);
    if (!ring || !g_active.load(std::memory_order_relaxed)) return;
    const int saved_errno = errno;
    const mcontext_t& mc = static_cast<ucontext_t*>(context)->uc_mcontext;
    uint64_t frames[kMaxFrames];
    uint32_t n = 0;
    frames[n++] = mc.pc;
    frames[n++] = strip_pac(mc.regs[30]);  // the caller, if pc is in a leaf (the script drops it otherwise)
    const int32_t tid = gettid();
    for (Target& t : g_targets) {
        if (t.tid.load(std::memory_order_acquire) != tid) continue;
        const uint64_t hi = t.stack_hi.load(std::memory_order_acquire);
        if (!hi) {  // its stack is not known yet: the profile thread looks it up in /proc/self/maps from this sp
            uint64_t none = 0;
            t.first_sp.compare_exchange_strong(none, mc.sp, std::memory_order_relaxed);
            break;
        }
        const uint64_t lo = std::max<uint64_t>(t.stack_lo.load(std::memory_order_relaxed), mc.sp);
        uint64_t fp = mc.regs[29];
        while (n < kMaxFrames && fp >= lo && hi - fp >= 16 && (fp & 7) == 0) {
            const uint64_t* record = reinterpret_cast<const uint64_t*>(fp);
            const uint64_t ret = strip_pac(record[1]);
            if (ret < 4096) break;
            frames[n++] = ret;
            if (record[0] <= fp) break;
            fp = record[0];
        }
        break;
    }
    push(ring, tid, frames, n);
    errno = saved_errno;
}

// ---- the file: "MHRCPU01", the timer period, then records ('M' module segment, 'T' thread, 'S' sample, 'E' end) ----

struct Profile {
    FILE* file = nullptr;
    std::string path;
    int64_t started_ns = 0;
    uint64_t samples = 0;
    bool exhausted = false;  // stopped by the size limit: not again until the switch goes off
};

void put(FILE* f, const void* data, size_t size) { fwrite(data, 1, size, f); }
template <typename T>
void put(FILE* f, T value) {
    put(f, &value, sizeof value);
}

void write_modules(FILE* file) {
    dl_iterate_phdr(
        [](dl_phdr_info* info, size_t, void* data) -> int {
            FILE* f = static_cast<FILE*>(data);
            const char* path = info->dlpi_name && *info->dlpi_name ? info->dlpi_name : "[main]";
            uint8_t build_id[64];
            uint8_t id_size = 0;
            for (int i = 0; i < info->dlpi_phnum && !id_size; i++) {
                const ElfW(Phdr)& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_NOTE) continue;
                const uint8_t* p = reinterpret_cast<const uint8_t*>(info->dlpi_addr + ph.p_vaddr);
                const uint8_t* end = p + ph.p_memsz;
                while (p + sizeof(ElfW(Nhdr)) <= end) {
                    const auto* note = reinterpret_cast<const ElfW(Nhdr)*>(p);
                    const uint8_t* name = p + sizeof *note;
                    const uint8_t* desc = name + ((note->n_namesz + 3) & ~3u);
                    if (desc + note->n_descsz > end) break;
                    if (note->n_type == NT_GNU_BUILD_ID && note->n_namesz == 4 && memcmp(name, "GNU", 4) == 0 &&
                        note->n_descsz <= sizeof build_id) {
                        memcpy(build_id, desc, note->n_descsz);
                        id_size = static_cast<uint8_t>(note->n_descsz);
                        break;
                    }
                    p = desc + ((note->n_descsz + 3) & ~3u);
                }
            }
            const uint16_t path_size = static_cast<uint16_t>(std::min<size_t>(strlen(path), 4096));
            for (int i = 0; i < info->dlpi_phnum; i++) {
                const ElfW(Phdr)& ph = info->dlpi_phdr[i];
                if (ph.p_type != PT_LOAD || !(ph.p_flags & PF_X)) continue;
                put(f, 'M');
                put<uint64_t>(f, info->dlpi_addr);
                put<uint64_t>(f, info->dlpi_addr + ph.p_vaddr);
                put<uint64_t>(f, info->dlpi_addr + ph.p_vaddr + ph.p_memsz);
                put(f, id_size);
                put(f, build_id, id_size);
                put(f, path_size);
                put(f, path, path_size);
            }
            return 0;
        },
        file);
}

std::string thread_name(pid_t tid) {
    char path[64], name[32] = {};
    snprintf(path, sizeof path, "/proc/self/task/%d/comm", tid);
    if (FILE* f = fopen(path, "re")) {
        if (!fgets(name, sizeof name, f)) name[0] = 0;
        fclose(f);
    }
    name[strcspn(name, "\n")] = 0;
    return name;
}

// The mapping of /proc/self/maps that holds `address` (a thread's stack, from one of its sp)
bool mapping_of(uint64_t address, uint64_t& lo, uint64_t& hi) {
    FILE* f = fopen("/proc/self/maps", "re");
    if (!f) return false;
    char line[512];
    bool found = false;
    while (!found && fgets(line, sizeof line, f)) {
        unsigned long long start = 0, end = 0;
        if (sscanf(line, "%llx-%llx", &start, &end) == 2 && start <= address && address < end) {
            lo = start;
            hi = end;
            found = true;
        }
    }
    fclose(f);
    return found;
}

int64_t thread_cpu_ns(pid_t tid) {
    const clockid_t clock = static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6);  // CPUCLOCK_SCHED, per thread
    timespec ts{};
    if (clock_gettime(clock, &ts) != 0) return -1;
    return int64_t{ts.tv_sec} * 1'000'000'000 + ts.tv_nsec;
}

bool arm(Target& t, pid_t tid) {
    sigevent event{};
    event.sigev_notify = SIGEV_THREAD_ID;
    event.sigev_signo = SIGPROF;
    event.sigev_notify_thread_id = tid;
    const clockid_t clock = static_cast<clockid_t>((~static_cast<unsigned>(tid) << 3) | 6);
    if (timer_create(clock, &event, &t.timer) != 0) return false;
    itimerspec spec{};
    spec.it_interval.tv_nsec = kTimerNs;
    spec.it_value.tv_nsec = kTimerNs;
    if (timer_settime(t.timer, 0, &spec, nullptr) != 0) {
        timer_delete(t.timer);
        return false;
    }
    return true;
}

void disarm(Target& t) {
    if (t.armed) timer_delete(t.timer);
    t.armed = false;
    t.tid.store(0, std::memory_order_release);
}

// The targets follow the critical threads (os.cpp); with a profile open, each new one gets its timer.
void sync_targets(Profile* profile) {
    const std::vector<pid_t> tids = critical_threads();
    for (Target& t : g_targets) {
        const int32_t tid = t.tid.load(std::memory_order_relaxed);
        if (tid && std::find(tids.begin(), tids.end(), tid) == tids.end()) disarm(t);
    }
    for (pid_t tid : tids) {
        Target* slot = nullptr;
        for (Target& t : g_targets)
            if (t.tid.load(std::memory_order_relaxed) == tid) slot = &t;
        if (!slot) {
            for (Target& t : g_targets)
                if (!slot && !t.tid.load(std::memory_order_relaxed)) slot = &t;
            if (!slot) continue;
            slot->stack_lo.store(0, std::memory_order_relaxed);
            slot->stack_hi.store(0, std::memory_order_relaxed);
            slot->first_sp.store(0, std::memory_order_relaxed);
            slot->name.clear();
            slot->last_cpu_ns = -1;
            slot->tid.store(tid, std::memory_order_release);
        }
        Target& t = *slot;
        const std::string name = thread_name(tid);
        if (name != t.name) {
            t.name = name;
            if (profile) {
                put(profile->file, 'T');
                put<int32_t>(profile->file, tid);
                put(profile->file, static_cast<uint8_t>(name.size()));
                put(profile->file, name.data(), name.size());
            }
        }
        if (profile && !t.armed) {
            t.armed = arm(t, tid);
            if (!t.armed) NVN_LOG("perfil de CPU: no timer for '%s' (tid %d): %s\n", name.c_str(), tid, strerror(errno));
        }
    }
}

// A target's first sample leaves its sp; its stack is the mapping that holds it (until then, samples are pc and lr)
void resolve_stacks() {
    for (Target& t : g_targets) {
        uint64_t sp = t.first_sp.load(std::memory_order_relaxed), lo = 0, hi = 0;
        if (sp && t.tid.load(std::memory_order_relaxed) && !t.stack_hi.load(std::memory_order_relaxed) &&
            mapping_of(sp, lo, hi)) {
            t.stack_lo.store(lo, std::memory_order_relaxed);
            t.stack_hi.store(hi, std::memory_order_release);
        }
    }
}

void drain(Profile& p) {
    Ring* ring = g_ring.load(std::memory_order_relaxed);
    if (!ring || !p.file) return;
    for (;;) {
        Slot& slot = ring->slots[ring->tail & (kSlots - 1)];
        if (slot.seq.load(std::memory_order_acquire) != ring->tail + 1) break;
        put(p.file, 'S');
        put<int32_t>(p.file, slot.tid);
        put(p.file, static_cast<uint8_t>(slot.count));
        put(p.file, slot.frames, slot.count * sizeof(uint64_t));
        slot.seq.store(ring->tail + kSlots, std::memory_order_release);
        ring->tail++;
        p.samples++;
    }
}

bool start(Profile& p) {
    if (!g_ring.load()) {
        g_ring.store(new Ring, std::memory_order_release);
        struct sigaction action{};
        action.sa_sigaction = on_sample;
        action.sa_flags = SA_SIGINFO | SA_RESTART;
        sigemptyset(&action.sa_mask);
        sigaction(SIGPROF, &action, nullptr);
    }
    char name[64];
    snprintf(name, sizeof name, "/perfil-cpu-%lld.bin", static_cast<long long>(time(nullptr)));
    p.path = nnsdk::ini::data_dir() + name;
    p.file = fopen(p.path.c_str(), "wbe");
    if (!p.file) {
        NVN_LOG("perfil de CPU: can't create %s (%s)\n", p.path.c_str(), strerror(errno));
        return false;
    }
    setvbuf(p.file, nullptr, _IOFBF, 1 << 20);
    put(p.file, "MHRCPU01", 8);
    put<uint64_t>(p.file, kTimerNs);
    write_modules(p.file);
    p.started_ns = steady_ns();
    p.samples = 0;
    Ring* ring = g_ring.load();
    ring->dropped.store(0);
    for (Target& t : g_targets) t.name.clear();  // their 'T' records go into this file
    g_active.store(true);
    sync_targets(&p);
    NVN_LOG("perfil de CPU: recording %s\n", p.path.c_str());
    return true;
}

void stop(Profile& p, const char* why) {
    for (Target& t : g_targets) {
        if (t.armed) timer_delete(t.timer);
        t.armed = false;
    }
    g_active.store(false);
    drain(p);
    write_modules(p.file);  // (again: libraries loaded meanwhile)
    const uint64_t dropped = g_ring.load()->dropped.load();
    put(p.file, 'E');
    put<uint64_t>(p.file, dropped);
    put<uint64_t>(p.file, static_cast<uint64_t>(steady_ns() - p.started_ns));
    put<uint64_t>(p.file, p.samples);
    const long size = ftell(p.file);
    fclose(p.file);
    p.file = nullptr;
    NVN_LOG("perfil de CPU: %s closed (%s): %.0f s, %llu samples, %llu dropped, %.1f MB\n", p.path.c_str(), why,
            (steady_ns() - p.started_ns) / 1e9, static_cast<unsigned long long>(p.samples),
            static_cast<unsigned long long>(dropped), size / 1e6);
}

// ---- clocks ----

struct Clocks {
    std::vector<std::string> policies;  // /sys/devices/system/cpu/cpufreq/policyN
    bool gpu_busy_readable = true;

    Clocks() {
        if (DIR* dir = opendir("/sys/devices/system/cpu/cpufreq")) {
            while (dirent* e = readdir(dir))
                if (strncmp(e->d_name, "policy", 6) == 0) policies.push_back(e->d_name);
            closedir(dir);
        }
        std::sort(policies.begin(), policies.end(),
                  [](const std::string& a, const std::string& b) { return atoi(a.c_str() + 6) < atoi(b.c_str() + 6); });
    }
};

long read_long(const char* path) {
    FILE* f = fopen(path, "re");
    if (!f) return -1;
    long value = -1;
    if (fscanf(f, "%ld", &value) != 1) value = -1;
    fclose(f);
    return value;
}

int thread_core(pid_t tid) {  // field 39 of /proc/<tid>/stat: the CPU it last ran on
    char path[64], line[1024];
    snprintf(path, sizeof path, "/proc/self/task/%d/stat", tid);
    FILE* f = fopen(path, "re");
    if (!f) return -1;
    const bool ok = fgets(line, sizeof line, f) != nullptr;
    fclose(f);
    const char* p = ok ? strrchr(line, ')') : nullptr;
    if (!p) return -1;
    p++;
    for (int field = 2; field < 38 && p; field++) p = strchr(p + 1, ' ');
    return p ? atoi(p + 1) : -1;
}

void log_clocks(Clocks& clocks, int64_t elapsed_ns) {
    std::string line;
    char part[160];
    for (const std::string& policy : clocks.policies) {
        const std::string base = "/sys/devices/system/cpu/cpufreq/" + policy;
        const long cur = read_long((base + "/scaling_cur_freq").c_str());
        const long max = read_long((base + "/scaling_max_freq").c_str());
        snprintf(part, sizeof part, " cpu%s=%ld/%ld", policy.c_str() + 6, cur / 1000, max / 1000);
        line += part;
    }
    int gpu_busy = -1;
    if (clocks.gpu_busy_readable) {
        if (FILE* f = fopen("/sys/class/kgsl/kgsl-3d0/gpubusy", "re")) {
            long long busy = 0, total = 0;
            if (fscanf(f, "%lld %lld", &busy, &total) == 2 && total > 0) gpu_busy = static_cast<int>(busy * 100 / total);
            fclose(f);
        } else {
            clocks.gpu_busy_readable = false;
        }
    }
    snprintf(part, sizeof part, " gpu_busy=%d headroom=%.2f", gpu_busy, thermal_headroom());
    line += part;
    for (Target& t : g_targets) {
        const int32_t tid = t.tid.load(std::memory_order_relaxed);
        if (!tid) continue;
        const int64_t cpu = thread_cpu_ns(tid);
        const int share = t.last_cpu_ns >= 0 && cpu >= 0 && elapsed_ns > 0
                              ? static_cast<int>((cpu - t.last_cpu_ns) * 100 / elapsed_ns)
                              : -1;
        t.last_cpu_ns = cpu;
        snprintf(part, sizeof part, " %s=%d%%@%d", t.name.empty() ? "?" : t.name.c_str(), share, thread_core(tid));
        line += part;
    }
    NVN_LOG("hunt clocks t_ms=%llu (MHz cur/max per cluster)%s\n",
            static_cast<unsigned long long>(steady_ns() / 1'000'000), line.c_str());
}

void run() {
    pthread_setname_np(pthread_self(), "PerfilCPU");
    pin_background_thread();
    Profile profile;
    Clocks clocks;
    int64_t last_sync = 0, last_clocks = 0;
    for (;;) {
        const bool wanted = NVN_FLAG("perfil_cpu");
        const bool clocks_wanted = wanted || NVN_FLAG("hunt_pace");
        if (!wanted) profile.exhausted = false;
        if (wanted && !profile.file && !profile.exhausted && !start(profile)) profile.exhausted = true;
        if (!wanted && profile.file) stop(profile, "switch off");
        const int64_t now = steady_ns();
        if (now - last_sync >= 1'000'000'000) {
            sync_targets(profile.file ? &profile : nullptr);
            last_sync = now;
            if (clocks_wanted) {  // (the threads' share: over the last line's second, if there was one)
                log_clocks(clocks, now - last_clocks < 1'500'000'000 ? now - last_clocks : 0);
                last_clocks = now;
            }
        }
        if (profile.file) {
            resolve_stacks();
            drain(profile);
            if (ftell(profile.file) > kMaxFileBytes) {
                stop(profile, "size limit");
                profile.exhausted = true;
            }
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(profile.file ? 50 : 1000));
    }
}

}  // namespace

void cpu_profile_frame() {
    static const bool started = [] {
        std::thread(run).detach();
        return true;
    }();
    (void)started;
}

}  // namespace nvn
