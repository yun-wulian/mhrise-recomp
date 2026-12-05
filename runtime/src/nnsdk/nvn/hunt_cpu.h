#pragma once
#include <algorithm>
#include <cstdint>
#include <ctime>
#include <sys/resource.h>

namespace nvn {

// Owned by the executor. Submit totals and dispatches use the worker's CPU clock.
struct HuntCpu {
    enum Phase { DrawSetup, Textures, Overlays, Geometry, Bindless, Pipeline, Buffers, Sets, Emit, TextureCheck, VertexHash, PhaseCount };

    template<unsigned Bits> struct Sampler {
        uint64_t calls = 0, samples = 0;
        uint32_t random = 1, pick = 0;
        bool take() {
            const unsigned slot = calls++ & ((1u << Bits) - 1);
            if (!slot) {
                random = random * 1664525u + 1013904223u;
                pick = random >> (32 - Bits);
            }
            if (slot != pick) return false;
            ++samples;
            return true;
        }
    };
    Sampler<6> draws;
    Sampler<4> dispatches;
    uint64_t setup = 0, commands = 0, finish = 0, submits = 0, dispatch_ns = 0;
    struct Bucket { uint64_t ns = 0, intervals = 0; };
    Bucket buckets[PhaseCount]{}, draw[PhaseCount]{};
    uint64_t clock_cost = 0, dispatch_clock_cost = 0, interrupted = 0, interrupted_ns = 0;
    rusage before{};
    Phase phase = DrawSetup;
    uint64_t last = 0, draw_cpu_start = 0;

    static uint64_t now() {
        timespec t{};
        clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }
    static uint64_t elapsed_now() {
        timespec t{};
        clock_gettime(CLOCK_MONOTONIC, &t);
        return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
    }
    void begin_draw() {
        std::fill_n(draw, PhaseCount, Bucket{});
        phase = DrawSetup;
        getrusage(RUSAGE_THREAD, &before);
        draw_cpu_start = now();
        const auto a = elapsed_now();
        last = elapsed_now();
        clock_cost += last - a;
    }
    void mark(Phase next) {
        const auto t = elapsed_now();
        draw[phase].ns += t - last;
        ++draw[phase].intervals;
        last = t;
        phase = next;
    }
    void end_draw() {
        mark(DrawSetup);
        rusage after{};
        getrusage(RUSAGE_THREAD, &after);
        if (before.ru_nvcsw != after.ru_nvcsw || before.ru_nivcsw != after.ru_nivcsw) {
            // This draw waited or was preempted. Its elapsed intervals cannot apportion CPU time.
            interrupted_ns += now() - draw_cpu_start;
            ++interrupted;
            return;
        }
        for (int i = 0; i < PhaseCount; ++i) {
            buckets[i].ns += draw[i].ns;
            buckets[i].intervals += draw[i].intervals;
        }
    }
    uint64_t begin_dispatch() {
        const auto a = now();
        const auto b = now();
        dispatch_clock_cost += b - a;
        return b;
    }
    // Content checks may be nested inside different draw phases.
    struct ScopedPhase {
        HuntCpu* cpu;
        Phase previous;
        ScopedPhase(HuntCpu* c, Phase p) : cpu(c), previous(c ? c->phase : DrawSetup) {
            if (cpu) cpu->mark(p);
        }
        ~ScopedPhase() { if (cpu) cpu->mark(previous); }
    };
    double read_cost() const { return draws.samples ? double(clock_cost) / draws.samples : 0.; }
    double draw_scale(uint64_t frames) const {
        return draws.samples ? double(draws.calls) / draws.samples / frames / 1e6 : 0.;
    }
    double draw_ms(Phase p, uint64_t frames) const {
        const auto &b = buckets[p];
        return std::max(0., double(b.ns) - read_cost() * b.intervals) * draw_scale(frames);
    }
    double dispatch_ms(uint64_t frames) const {
        if (!dispatches.samples) return 0.;
        return std::max(0., double(dispatch_ns) - dispatch_clock_cost) / dispatches.samples * dispatches.calls / frames / 1e6;
    }
};

}  // namespace nvn
