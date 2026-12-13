#include "nnsdk/nvn/texture_alloc_probe.h"
#include "nnsdk/nvn/objects.h"

#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <ctime>
#include <string>

namespace {
uint64_t milliseconds() {
    timespec ts{};
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return uint64_t(ts.tv_sec) * 1000 + ts.tv_nsec / 1000000;
}

struct Pak {
    std::atomic<uint64_t> file_size{}, bytes{};
    std::atomic_flag busy{};
    uint64_t time{}, offset{}, length{};
};
Pak paks[100];

// ARM64 frame offsets below refer to the original SP, above the probe stub's saved registers.
template <class T> T stack(const uint64_t* stub, size_t offset) {
    T value;
    memcpy(&value, reinterpret_cast<const uint8_t*>(stub + 4) + offset, sizeof value);
    return value;
}

struct Failure {
    uintptr_t site, result, caller;
    uint64_t available, required;
    const char* branch;
};
struct Request {
    uint64_t time, caller, bytes, alignment, key;
    uint32_t storage_class, path;
    nvn::TextureDesc texture;
};
struct History {
    Failure failure;
    Request requests[12];
    unsigned count;
};
thread_local History history{};

void print_request(FILE* out, const Request& r, const char* kind) {
    const auto& d = r.texture;
    fprintf(out, "[texalloc] %s t_ms=%lu caller=main+%#lx bytes=%lu align=%lu class=%#x "
            "key=%#lx path=%#x extent=%dx%dx%d levels=%d samples=%d format=%#x target=%d flags=%#x packaged=%u\n",
            kind, r.time, r.caller, r.bytes, r.alignment, r.storage_class, r.key, r.path,
            d.width, d.height, d.depth, d.levels, d.samples, d.format, d.target, d.flags, d.has_packaged_layout);
}

// Rise 16.0.1 pool manager. Read through the kernel so a bad pointer cannot mask the game crash.
struct Stats {
    uint64_t free_blocks, pool_bytes, block_bytes, key_limit, accounted_bytes, allocations;
};
bool read_stats(uintptr_t pool, Stats& stats) {
    iovec local{&stats, sizeof stats};
    iovec remote[] = {{reinterpret_cast<void*>(pool + 0x38), 8},
                      {reinterpret_cast<void*>(pool + 0x418), 32},
                      {reinterpret_cast<void*>(pool + 0x448), 8}};
    return process_vm_readv(getpid(), &local, 1, remote, std::size(remote), 0) == sizeof stats;
}

void sample_pressure(uintptr_t pool, const Request& r) {
    static std::atomic<uint64_t> lowest{UINT64_MAX};
    Stats s;
    if (!read_stats(pool, s)) return;
    auto before = lowest.load(std::memory_order_relaxed);
    // Log coarse milestones, then every new low once fewer than 16 blocks remain.
    while (s.free_blocks < before && (s.free_blocks < 16 || s.free_blocks / 8 < before / 8)) {
        if (lowest.compare_exchange_weak(before, s.free_blocks, std::memory_order_relaxed)) {
            printf("[texalloc] low t_ms=%lu pool=%#lx free_blocks=%lu block_bytes=%lu accounted_bytes=%lu "
                   "allocations=%lu caller=main+%#lx\n",
                   r.time, pool, s.free_blocks, s.block_bytes, s.accounted_bytes, s.allocations, r.caller);
            break;
        }
    }
}

void report(FILE* out, uintptr_t pool, const Request& r, const Failure& failure) {
    fprintf(out, "[texalloc] NULL epoch=%ld pid=%d tid=%d at=main+0x7705664 clear=main+0x7724054\n",
            time(nullptr), getpid(), gettid());
    print_request(out, r, "failed");
    if (failure.site) {
        fprintf(out, "[texalloc] allocator=main+%#lx from=main+%#lx branch=%s",
                failure.site, failure.caller, failure.branch);
        if (failure.required)
            fprintf(out, " free_at_check=%lu requested_blocks=%lu", failure.available, failure.required);
        fputc('\n', out);
    } else {
        fprintf(out, "[texalloc] no matching allocator exit captured\n");
    }
    Stats stats;
    if (read_stats(pool, stats))
        fprintf(out, "[texalloc] pool=%#lx free_blocks=%lu pool_bytes=%lu block_bytes=%lu key_limit=%lu "
                "accounted_bytes=%lu allocations=%lu\n", pool, stats.free_blocks, stats.pool_bytes,
                stats.block_bytes, stats.key_limit, stats.accounted_bytes, stats.allocations);
    else
        fprintf(out, "[texalloc] pool statistics unavailable\n");
    constexpr unsigned capacity = std::size(history.requests);
    const unsigned start = history.count > capacity ? history.count - capacity : 0;
    for (unsigned i = start; i < history.count; ++i)
        print_request(out, history.requests[i % capacity], "prior");
    for (size_t i = 0; i < std::size(paks); ++i) {
        auto& p = paks[i];
        if (!p.file_size.load() || p.busy.test_and_set(std::memory_order_acquire)) continue;
        const auto t = p.time, pos = p.offset, length = p.length;
        p.busy.clear(std::memory_order_release);
        fprintf(out, "[texalloc] pak=%03zu size=%lu read_bytes=%lu last_ms=%lu offset=%lu length=%lu\n",
                i, p.file_size.load(), p.bytes.load(), t, pos, length);
    }
    fprintf(out, "[texalloc] end\n");
    fflush(out);
}
} // namespace

int texture_diag::opened(const char* path, int fd) {
    const char* name = strrchr(path, '/');
    int slot = 0;
    if (!name || !strstr(path, "/mods/") || sscanf(name + 1, "re_chunk_000.pak.patch_%3d", &slot) != 1 ||
        slot < 0 || size_t(slot) >= std::size(paks)) return -1;
    struct stat st{};
    if (fstat(fd, &st)) return -1;
    if (!paks[slot].file_size.exchange(st.st_size))
        printf("[texalloc] opened pak=%03d size=%ld\n", slot, static_cast<long>(st.st_size));
    return slot;
}

void texture_diag::record_read(int slot, uint64_t offset, size_t bytes) {
    auto& p = paks[slot];
    p.bytes.fetch_add(bytes, std::memory_order_relaxed);
    if (p.busy.test_and_set(std::memory_order_acquire)) return;
    p.time = milliseconds();
    p.offset = offset;
    p.length = bytes;
    p.busy.clear(std::memory_order_release);
}

extern "C" void rise_texture_probe(uintptr_t site, uintptr_t base, const uint64_t* regs, const uint64_t* stub) {
    // probe_slow.S places x19..x28 after x0..x15 and x18.
    const auto* hi = regs + 17;
    if (site == 0x770f4c0) {
        printf("[texalloc] init pool=%#lx heap_remaining=%lu from=main+%#lx\n",
               regs[0] + 0x28, regs[2], stub[2] - base);
        return;
    }
    if (site == 0x7727168) {
        // cmp x8, x9 / b.ls: one block must remain after backing the new range.
        const bool reject = regs[8] <= regs[9];
        static std::atomic_flag first{};
        if (reject || !first.test_and_set(std::memory_order_relaxed)) {
            printf("[texalloc] reserve pool=%#lx key=%#lx free_at_check=%lu requested_blocks=%lu "
                   "bytes=%u reject=%u\n", hi[7], hi[5], regs[8], regs[9], stack<uint32_t>(stub, 0x44), reject);
        }
        return;
    }
    auto& f = history.failure;
    if (site == 0x7725f34) {
        f = {site, stack<uintptr_t>(stub, 0x30), stack<uintptr_t>(stub, 0xd8) - base, 0, 0, "ordinary"};
        const auto manager = stack<uintptr_t>(stub, 0x38);
        if (!regs[8] && hi[4] == manager) {
            f.branch = "free-list-empty";
            f.required = 1;
        } else if (regs[10] == manager && hi[5] > regs[8]) {
            f.branch = "insufficient-blocks";
            f.available = regs[8];
            f.required = hi[5];
        } else if (!hi[4]) {
            f.branch = "no-contiguous-range";
        }
        return;
    }
    if (site == 0x77273d8 || site == 0x77274c4) {
        const auto result = site == 0x77273d8 ? stack<uintptr_t>(stub, 0x10) : hi[3];
        f = {site, result, stack<uintptr_t>(stub, 0x128) - base, 0, 0, "key-create"};
        if (site == 0x77273d8) {
            // x0 stays live from the suballocator through the backing-block check.
            if (!regs[0]) f.branch = "key-suballocation";
            else {
                f.branch = "key-reserve";
                f.available = regs[8];
                f.required = regs[9];
            }
        }
        return;
    }
    Request r{milliseconds(), stack<uintptr_t>(stub, 0x198) - base, stack<uint64_t>(stub, 0x10),
              hi[5], hi[4], stack<uint32_t>(stub, 0xc), uint32_t(hi[7]), stack<nvn::TextureDesc>(stub, 0xa8)};
    const uintptr_t pool = hi[3] + 0x28;
    if (regs[0]) {
        static std::atomic_flag first{};
        if (!history.count && !first.test_and_set()) {
            print_request(stdout, r, "first-ok");
            Stats s;
            if (read_stats(pool, s))
                printf("[texalloc] pool=%#lx pool_bytes=%lu block_bytes=%lu free_blocks=%lu key_limit=%lu\n",
                       pool, s.pool_bytes, s.block_bytes, s.free_blocks, s.key_limit);
        }
        // Trace the first successful assignment at each observed crash caller.
        static constexpr uint64_t callers[]{0x7768b04, 0x77da5cc, 0x75add7c, 0x75cde58, 0x77da96c};
        static std::atomic_flag seen[std::size(callers)]{};
        for (size_t i = 0; i < std::size(callers); ++i)
            if (r.caller == callers[i] && !seen[i].test_and_set(std::memory_order_relaxed))
                print_request(stdout, r, "target-ok");
        if (history.count % 64 == 0 || r.bytes >= 2 * 1024 * 1024) sample_pressure(pool, r);
        history.requests[history.count++ % std::size(history.requests)] = r;
    } else {
        // Both texture wrappers put the return pair 64 bytes below the caller's SP.
        if (f.result != reinterpret_cast<uintptr_t>(stub + 4) - 0x40) f = {};
        report(stdout, pool, r, f);
        if (const char* data = getenv("NIER_DATA")) {
            if (FILE* out = fopen((std::string(data) + "/texture_alloc.log").c_str(), "a")) {
                report(out, pool, r, f);
                fclose(out);
            } else {
                perror("[texalloc] texture_alloc.log");
            }
        }
    }
    f = {};
}
