#include <mutex>
#include "nnsdk/nvn/page_watch/io_scope.h"
#include "nnsdk/nvn/page_watch/block_watch.h"
// Vigilancia de escrituras (ver watch.h). Cada página de 4 KB del memfd del heap lleva una versión y su estado:
// vigilada (alguien la copió y la quiere ver cambiar) y abierta (vigilada pero escribible: pudo cambiar sin saltar).
// Una escritura en una página vigilada y cerrada salta aquí: se abre la página en esa dirección y sube su versión.
// collect() vuelve a cerrar las abiertas (en todas sus direcciones conocidas) antes de que el executor las copie.
// Un cerrojo de espera activa ordena el manejador de la señal y collect(); nadie lo tiene mucho rato ni espera dentro.

#include "nnsdk/watch.h"

#include <signal.h>
#include <sys/mman.h>
#include <unistd.h>

#include <time.h>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <string>
#include <unordered_map>
#include <vector>

#include "nnsdk/nvn/flags.h"
#include "nnsdk/ini.h"

namespace nnsdk::watch {
namespace {

constexpr uintptr_t kPage = 4096;
constexpr uint8_t kWatched = 1, kOpen = 2, kAliased = 4;  // kAliased: algún pool virtual la ve en otra dirección
constexpr uint8_t kHot = 16;                              // página caliente mantenida abierta (revisada por huella de 4 KB)
constexpr uint8_t kHotPromoteStreak = 3;
constexpr uint8_t kHotActiveTtl = 12;                     // ~2 frames (a ~6 envíos/frame) sin cambios antes de volver a PROT_READ
constexpr uint64_t kZeroKey = 0xFFFFFFFF00000000ull;      // página de un pool virtual sin nada mapeado

uintptr_t g_map = 0;
size_t g_size = 0;
std::atomic<uint32_t>* g_version = nullptr;
std::atomic<uint8_t>* g_state = nullptr;
uint8_t* g_hot_ttl = nullptr;
uint64_t* g_hot_digest = nullptr;

struct VirtualRange {
    uintptr_t base = 0;
    size_t size = 0;
    std::atomic<uint32_t>* pages = nullptr;  // página del heap + 1 que se ve en cada página (0: ceros)
};
std::vector<VirtualRange> g_virtual;

std::atomic_flag g_lock = ATOMIC_FLAG_INIT;
struct Lock {
    Lock() {
        while (g_lock.test_and_set(std::memory_order_acquire)) {
        }
    }
    ~Lock() { g_lock.clear(std::memory_order_release); }
};

// The pool addresses that see each heap page (under g_lock). collect() closes them along with the heap address, so a
// write through any of them is caught. Before, a heap page seen by a pool was marked for good (kAliased) and treated as
// changed at every check: as the game's streaming mapped more of the heap into its pools during a session, more and
// more of the buffers mirrored by the executor were copied whole every frame (an Adreno 725 went from 30 to 22 fps
// after 40 minutes of a hunt, with "copia a espejos" doubling; a restart put it back). Now kAliased goes when the last
// pool address that saw the page is mapped to something else.
std::unordered_map<int64_t, std::vector<uintptr_t>>* g_aliases = nullptr;

void unalias(int64_t h, uintptr_t address) {
    auto it = g_aliases->find(h);
    if (it == g_aliases->end()) return;
    std::vector<uintptr_t>& v = it->second;
    v.erase(std::remove(v.begin(), v.end(), address), v.end());
    if (v.empty()) {
        g_aliases->erase(it);
        g_state[h].store(g_state[h].load(std::memory_order_relaxed) & ~kAliased, std::memory_order_relaxed);
    }
}

std::atomic<uint64_t> g_faults{0}, g_protects{0}, g_protect_ns{0};
bool g_enabled = false;
bool complete_alias_map = true;  // under g_lock
// One timestamp per 64 physical pages, allocated on first use (8 bytes per 256 KiB).
uint64_t* block_time = nullptr;
uint32_t* block_pending = nullptr;
uint64_t block_virtual_io = 0;
constexpr uint8_t kRetired=8;
bool block_busy(int64_t h) { return block_virtual_io || (block_pending && block_pending[uint64_t(h)/64]); }
uint64_t block_clock = 1, block_map_epoch = 1;
constexpr size_t kTicketWords = 5;
constexpr uint64_t kTicketTag = 0xfffffffffffffffeULL;
bool has_ticket(const std::vector<uint64_t>& keys,size_t pages) {
    return keys.size()==pages+kTicketWords && keys.back()==kTicketTag;
}
uint64_t block_event() {
    if (block_clock != UINT64_MAX) ++block_clock;
    return block_clock;
}
void block_dirty(int64_t h) {
    if (block_time) block_time[uint64_t(h)/64]=block_event();
}
void advance_page(int64_t h) {
    g_version[h].fetch_add(1, std::memory_order_relaxed);
    block_dirty(h);
}

std::atomic<bool> g_handler{false};
std::once_flag install_once;
struct sigaction g_old_segv{};

template <typename T>
T* table(size_t count) {
    void* p = mmap(nullptr, count * sizeof(T), PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
    return p == MAP_FAILED ? nullptr : static_cast<T*>(p);
}

// La página del heap que se ve en a: >= 0, -2 si es un hueco de un pool virtual (ceros), -1 si no es del juego.
int64_t heap_page(uintptr_t a, bool* is_virtual = nullptr) {
    if (is_virtual) *is_virtual = false;
    if (a >= g_map && a < g_map + g_size) return static_cast<int64_t>((a - g_map) / kPage);
    const int n = static_cast<int>(g_virtual.size());
    for (int i = 0; i < n; i++) {
        const VirtualRange& v = g_virtual[i];
        if (a < v.base || a >= v.base + v.size) continue;
        if (is_virtual) *is_virtual = true;
        const uint32_t e = v.pages[(a - v.base) / kPage].load(std::memory_order_relaxed);
        return e ? static_cast<int64_t>(e) - 1 : -2;
    }
    return -1;
}

uintptr_t heap_address(int64_t page) { return g_map + static_cast<uintptr_t>(page) * kPage; }

// Una escritura en memoria vigilada: se abre esa página (en esa dirección) y cuenta como cambio.
bool on_fault(uintptr_t a) {
    Lock lock;
    bool through_alias=false;
    const int64_t h = heap_page(a,&through_alias);
    if (h < 0) return false;
    const uint8_t s = g_state[h].load(std::memory_order_relaxed);
    if (!(s & kWatched) || ((s & kRetired) && !through_alias)) return false;
    if (mprotect(reinterpret_cast<void*>(a & ~(kPage - 1)), kPage, PROT_READ | PROT_WRITE) != 0) return false;
    advance_page(h);
    g_state[h].store(s | kOpen, std::memory_order_relaxed);
    g_faults.fetch_add(1, std::memory_order_relaxed);
    return true;
}

void on_segv(int sig, siginfo_t* info, void* ctx) {
    // El kernel de la Flip da SEGV_MAPERR (no ACCERR) al escribir en una página compartida de solo lectura: vale
    // cualquiera de los dos si la página está vigilada.
    if (info && (info->si_code == SEGV_ACCERR || info->si_code == SEGV_MAPERR) &&
        on_fault(reinterpret_cast<uintptr_t>(info->si_addr)))
        return;
    if (g_old_segv.sa_flags & SA_SIGINFO) {
        if (g_old_segv.sa_sigaction) g_old_segv.sa_sigaction(sig, info, ctx);
    } else if (g_old_segv.sa_handler == SIG_DFL) {
        signal(sig, SIG_DFL);
        raise(sig);
    } else if (g_old_segv.sa_handler != SIG_IGN) {
        g_old_segv.sa_handler(sig);
    }
}

// La primera vez que hace falta (con el manejador de crashes del loader ya puesto, que queda detrás).
void install_handler() {
    if(g_handler.load(std::memory_order_acquire))return;
    std::call_once(install_once,[]{
    struct sigaction sa{};
    sa.sa_sigaction = on_segv;
    sa.sa_flags = SA_SIGINFO | SA_ONSTACK | SA_NODEFER;
    sigemptyset(&sa.sa_mask);
    if(sigaction(SIGSEGV,&sa,&g_old_segv))std::abort();
    g_handler.store(true,std::memory_order_release);
    });
}

// Tramos de direcciones que cerrar, juntando los seguidos.
void add_run(std::vector<std::pair<uintptr_t, size_t>>& runs, uintptr_t a, size_t len = kPage) {
    if (!runs.empty() && runs.back().first + runs.back().second == a)
        runs.back().second += len;
    else
        runs.push_back({a, len});
}

uint64_t now_ns() {
    timespec ts;
    clock_gettime(CLOCK_MONOTONIC, &ts);
    return static_cast<uint64_t>(ts.tv_sec) * 1000000000ull + static_cast<uint64_t>(ts.tv_nsec);
}

// Cierra (solo lectura) los tramos y cuenta llamadas y tiempo (perfil de cargas del executor).
void protect_runs(const std::vector<std::pair<uintptr_t, size_t>>& runs) {
    if (runs.empty()) return;
    const uint64_t t0 = now_ns();
    for (auto [a, len] : runs) {
        if (mprotect(reinterpret_cast<void*>(a), len, PROT_READ) == 0) continue;
        // A writable alias can change the contents without a fault. Retry protection
        // and advance the physical page's version on its next collection.
        for (size_t offset = 0; offset < len; offset += kPage)
            if (const int64_t h = heap_page(a + offset); h >= 0) {
                block_dirty(h);
                g_state[h].fetch_or(kOpen, std::memory_order_relaxed);
            }
    }
    g_protect_ns.fetch_add(now_ns() - t0, std::memory_order_relaxed);
    g_protects.fetch_add(runs.size(), std::memory_order_relaxed);
}

void unprotect_runs(const std::vector<std::pair<uintptr_t, size_t>>& runs) {
    for (auto [a, len] : runs) mprotect(reinterpret_cast<void*>(a), len, PROT_READ | PROT_WRITE);
}

uint64_t hash_page_4k(uintptr_t page_addr) {
    const auto* p = reinterpret_cast<const uint64_t*>(page_addr);
    uint64_t h0 = 0x9e3779b97f4a7c15ull, h1 = 0xc2b2ae3d27d4eb4full;
    uint64_t h2 = 0x165667b19e3779f9ull, h3 = 0x85ebca77c2b2ae63ull;
    for (size_t i = 0; i < kPage / sizeof(uint64_t); i += 4) {
        h0 = (h0 ^ p[i + 0]) * 0x9e3779b97f4a7c15ull;
        h1 = (h1 ^ p[i + 1]) * 0xc2b2ae3d27d4eb4full;
        h2 = (h2 ^ p[i + 2]) * 0x165667b19e3779f9ull;
        h3 = (h3 ^ p[i + 3]) * 0x85ebca77c2b2ae63ull;
    }
    uint64_t h = (h0 ^ (h0 >> 31)) + (h1 ^ (h1 >> 29)) + (h2 ^ (h2 >> 33)) + (h3 ^ (h3 >> 27));
    h ^= h >> 30;
    h *= 0xbf58476d1ce4e5b9ull;
    return h ^ (h >> 31);
}

}  // namespace

void init_heap(uintptr_t map, size_t size) {
    { Lock lock; block_time=nullptr; block_map_epoch=block_event(); }
    g_enabled = !nnsdk::ini::on("no_write_watch");
    if (!g_enabled) return;
    g_version = table<std::atomic<uint32_t>>(size / kPage);
    g_state = table<std::atomic<uint8_t>>(size / kPage);
    if (!g_version || !g_state) {
        g_enabled = false;
        return;
    }
    g_map = map;
    g_size = size;
    g_hot_ttl = table<uint8_t>(size / kPage);
    g_hot_digest = table<uint64_t>(size / kPage);
    block_pending=table<uint32_t>((size/kPage+63)/64);
    g_aliases = new std::unordered_map<int64_t, std::vector<uintptr_t>>;  // (never freed: lives as long as the heap)
}

void heap_changed(uintptr_t address, size_t size) {
    if (!g_enabled) return;
    Lock lock;
    for (uintptr_t a = address & ~(kPage - 1); a < address + size; a += kPage)
        if (const int64_t h = heap_page(a); h >= 0) {
            if (g_hot_ttl) g_hot_ttl[h] = 0;
            const uint8_t s = g_state[h].load(std::memory_order_relaxed);
            if (s & kHot) g_state[h].store((s | kOpen) & ~kHot, std::memory_order_relaxed);
            advance_page(h);
        }
}

void heap_forget(uintptr_t address, size_t size) {
    if (!g_enabled) return;
    Lock lock;
    for (uintptr_t a = address & ~(kPage - 1); a < address + size; a += kPage)
        if (const int64_t h = heap_page(a); h >= 0) {
            const auto state=g_state[h].load(std::memory_order_relaxed);
            // The canonical address becomes PROT_NONE, but previously protected aliases can still fault.
            if (g_hot_ttl) g_hot_ttl[h] = 0;
            g_state[h].store(kRetired|(state&kAliased)|((state&kAliased)?(state&kWatched):0),std::memory_order_relaxed);
            advance_page(h);
        }
}

void add_virtual_range(uintptr_t base, size_t size) {
    if (!g_enabled) return;
    Lock lock;
    block_map_epoch=block_event();
    const int n = static_cast<int>(g_virtual.size());
    auto* pages = table<std::atomic<uint32_t>>(size / kPage);
    if (!pages) { complete_alias_map = false; return; }
    for (int i = 0; i < n; ++i)
        if (base < g_virtual[i].base + g_virtual[i].size && g_virtual[i].base < base + size)
            complete_alias_map = false;
    g_virtual.push_back({base,size,pages});
}

void remove_virtual_range(uintptr_t base) {
    if (!g_enabled) return;
    Lock lock;
    for(auto it=g_virtual.begin();it!=g_virtual.end();++it) {
        if(it->base!=base)continue;
        block_map_epoch=block_event();
        for(size_t i=0;i<it->size/kPage;++i) {
            if(const auto page=it->pages[i].load(std::memory_order_relaxed))
                unalias(int64_t(page)-1,base+i*kPage);
        }
        munmap(it->pages,it->size/kPage*sizeof(*it->pages));
        g_virtual.erase(it);
        return;
    }
}

void virtual_mapped(uintptr_t address, size_t size, uintptr_t heap) {
    if (!g_enabled) return;
    Lock lock;
    block_map_epoch=block_event();
    const int n = static_cast<int>(g_virtual.size());
    for (int i = 0; i < n; i++) {
        VirtualRange& v = g_virtual[i];
        if (address < v.base || address + size > v.base + v.size) continue;
        std::vector<std::pair<uintptr_t, size_t>> close;  // las seguidas, en un solo mprotect
        for (uintptr_t off = 0; off < size; off += kPage) {
            const int64_t h = heap ? heap_page(heap + off) : -1;
            std::atomic<uint32_t>& slot = v.pages[(address + off - v.base) / kPage];
            if (const uint32_t old = slot.load(std::memory_order_relaxed)) unalias(static_cast<int64_t>(old) - 1, address + off);
            slot.store(h >= 0 ? static_cast<uint32_t>(h + 1) : 0, std::memory_order_relaxed);
            if (h < 0) {
                if (heap) complete_alias_map=false;
                continue;
            }
            (*g_aliases)[h].push_back(address + off);
            const uint8_t s = g_state[h].load(std::memory_order_relaxed);
            g_state[h].store(s | kAliased, std::memory_order_relaxed);
            // El mmap nuevo es escribible: si la página está vigilada y cerrada, aquí también se cierra.
            if ((s & kWatched) && !(s & kOpen)) add_run(close, address + off);
        }
        protect_runs(close);
        return;
    }
    complete_alias_map=false; // a remap without a registered destination cannot certify physical aliases
}

bool alias_ranges(uintptr_t address, size_t size, std::vector<std::pair<uintptr_t, size_t>>& ranges, int* fail_reason) {
    ranges.clear();
    if (!g_enabled || !size || size > UINTPTR_MAX - address) {
        if (fail_reason) *fail_reason = 1;
        return false;
    }
    std::vector<uintptr_t> pages;
    {
        Lock lock;
        if (!complete_alias_map) {
            if (fail_reason) *fail_reason = 2;
            return false;
        }
        for (uintptr_t a = address & ~(kPage - 1); a < address + size; a += kPage) {
            bool virt = false;
            const auto h = heap_page(a, &virt);
            if (h < 0 || !virt) {
                if (fail_reason) *fail_reason = 3;
                return false;
            }
            const auto it = g_aliases->find(h);
            if (it == g_aliases->end()) {
                if (fail_reason) *fail_reason = 4;
                return false;
            }
            pages.push_back(heap_address(h));
            pages.insert(pages.end(), it->second.begin(), it->second.end());
        }
    }
    std::sort(pages.begin(), pages.end());
    pages.erase(std::unique(pages.begin(), pages.end()), pages.end());
    for (auto p : pages) add_run(ranges, p);
    return true;
}

void before_kernel_write(void* p, size_t size) {
    if (!g_enabled || !g_handler || !size) return;
    const uintptr_t start = reinterpret_cast<uintptr_t>(p) & ~(kPage - 1), end = reinterpret_cast<uintptr_t>(p) + size;
    Lock lock;
    std::vector<std::pair<uintptr_t, size_t>> open_runs;
    for (uintptr_t a = start; a < end; a += kPage) {
        bool through_alias=false;
        const int64_t h = heap_page(a,&through_alias);
        if (h < 0) continue;
        const uint8_t s = g_state[h].load(std::memory_order_relaxed);
        if (!(s & kWatched) || ((s & kRetired) && !through_alias)) continue;
        if (!(s & kOpen)) add_run(open_runs, a);
        advance_page(h);
        g_state[h].store(s | kOpen, std::memory_order_relaxed);
    }
    unprotect_runs(open_runs);
}

void before_cpu_write(uintptr_t address, size_t size) {
    if (!g_enabled || !g_handler.load(std::memory_order_relaxed) || !size || size > UINTPTR_MAX - address) return;
    const uintptr_t start = address & ~(kPage - 1), end = address + size;
    // Fast lock-free pre-scan when writing inside canonical heap: skip taking g_lock if no page is watched & closed.
    if (address >= g_map && end <= g_map + g_size) {
        bool need_lock = false;
        for (uintptr_t a = start; a < end; a += kPage) {
            const uint8_t s = g_state[(a - g_map) / kPage].load(std::memory_order_relaxed);
            if ((s & kWatched) && !(s & kHot)) {
                need_lock = true;
                break;
            }
        }
        if (!need_lock) return;
    }
    Lock lock;
    std::vector<std::pair<uintptr_t, size_t>> open_runs;
    for (uintptr_t a = start; a < end; a += kPage) {
        bool through_alias = false;
        const int64_t h = heap_page(a, &through_alias);
        if (h < 0) continue;
        const uint8_t s = g_state[h].load(std::memory_order_relaxed);
        if (!(s & kWatched) || ((s & kRetired) && !through_alias)) continue;
        if (s & kHot) continue;  // Ya está abierta (PROT_RW) y collect() detectará el cambio por su huella de 4 KB.
        if (!(s & kOpen)) add_run(open_runs, a);
        advance_page(h);
        g_state[h].store(s | kOpen, std::memory_order_relaxed);
    }
    unprotect_runs(open_runs);
}

bool watchable(uintptr_t address, size_t size) {
    if (!g_enabled || !size) return false;
    if(address>=g_map && address-g_map<g_size && size<=g_size-(address-g_map))return true;
    Lock lock;
    bool v0 = false, v1 = false;
    // El rango entero en el heap o entero en un mismo pool virtual (las páginas sin mapear valen: se leen como ceros).
    if (heap_page(address, &v0) == -1 || heap_page(address + size - 1, &v1) == -1 || v0 != v1) return false;
    return !v0 || [&] {
        for (int i = 0; i < static_cast<int>(g_virtual.size()); i++)
            if (address >= g_virtual[i].base && address + size <= g_virtual[i].base + g_virtual[i].size) return true;
        return false;
    }();
}

void collect(uintptr_t address, size_t size, std::vector<uint64_t>& keys, std::vector<std::pair<size_t, size_t>>* runs,
             bool allow_hot_open) {
    install_handler();
    const size_t n = ((address & (kPage - 1)) + size + kPage - 1) / kPage;
    if (has_ticket(keys,n)) keys.resize(n);
    if (keys.size() != n) keys.assign(n, ~0ull);
    const bool per_page = NVN_FLAG("watch_per_page");
    const bool hot_enabled = allow_hot_open && g_hot_ttl && g_hot_digest && !NVN_FLAG("no_hot_watch");
    std::vector<std::pair<uintptr_t, size_t>> close, close_heap, open_all;
    {
        Lock lock;
        auto add_all_mappings = [&](int64_t h, uint8_t s, uintptr_t a, bool is_virtual,
                                    std::vector<std::pair<uintptr_t, size_t>>& primary,
                                    std::vector<std::pair<uintptr_t, size_t>>& extra) {
            add_run(primary, a);
            if (is_virtual) add_run(per_page ? primary : extra, heap_address(h));
            if (s & kAliased)
                if (auto it = g_aliases->find(h); it != g_aliases->end())
                    for (uintptr_t alias : it->second)
                        if (alias != a && heap_page(alias) == h) add_run(per_page ? primary : extra, alias);
        };

        for (size_t p = 0; p < n; p++) {
            const uintptr_t a = (address & ~(kPage - 1)) + p * kPage;
            bool is_virtual = false;
            const int64_t h = heap_page(a, &is_virtual);
            uint64_t key = kZeroKey;
            if (h >= 0) {
                const uint8_t s = g_state[h].load(std::memory_order_relaxed);
                if ((s & kRetired) || block_busy(h)) {
                    // A kernel target must stay writable throughout the syscall. Report it dirty
                    // to ordinary page consumers as well; the first collection after return closes it.
                    if (g_hot_ttl) g_hot_ttl[h] = 0;
                    g_state[h].store((s | kOpen) & ~kHot, std::memory_order_relaxed);
                    advance_page(h);
                } else if ((s & (kWatched | kOpen | kHot)) == (kWatched | kOpen | kHot)) {
                    if (!hot_enabled) {
                        g_hot_ttl[h] = 0;
                        const uint64_t digest = hash_page_4k(heap_address(h));
                        if (digest != g_hot_digest[h]) advance_page(h);
                        g_state[h].store((s | kWatched) & ~(kOpen | kHot), std::memory_order_relaxed);
                        add_all_mappings(h, s, a, is_virtual, close, close_heap);
                    } else {
                        const uint64_t digest = hash_page_4k(heap_address(h));
                        if (digest != g_hot_digest[h]) {
                            g_hot_digest[h] = digest;
                            g_hot_ttl[h] = kHotActiveTtl;
                            advance_page(h);
                        } else if (g_hot_ttl[h] > kHotPromoteStreak) {
                            --g_hot_ttl[h];
                        } else {
                            // La página lleva ~10 frames sin cambiar: vuelve a cerrarse (PROT_READ) sin marcar cambio falso.
                            g_hot_ttl[h] = 0;
                            g_state[h].store((s | kWatched) & ~(kOpen | kHot), std::memory_order_relaxed);
                            add_all_mappings(h, s, a, is_virtual, close, close_heap);
                        }
                    }
                } else if (!(s & kWatched) || (s & kOpen)) {
                    uint8_t streak = (hot_enabled && (s & kWatched)) ? static_cast<uint8_t>(g_hot_ttl[h] + 1) : 0;
                    if (hot_enabled && streak >= kHotPromoteStreak) {
                        g_hot_ttl[h] = kHotActiveTtl;
                        g_state[h].store(s | kWatched | kOpen | kHot, std::memory_order_relaxed);
                        add_all_mappings(h, s, a, is_virtual, open_all, open_all);
                        g_hot_digest[h] = hash_page_4k(heap_address(h));
                        advance_page(h);
                    } else {
                        if (g_hot_ttl) g_hot_ttl[h] = streak;
                        g_state[h].store((s | kWatched) & ~(kOpen | kHot), std::memory_order_relaxed);
                        advance_page(h);
                        add_all_mappings(h, s, a, is_virtual, close, close_heap);
                    }
                }
                key = static_cast<uint64_t>(h) << 32 | g_version[h].load(std::memory_order_relaxed);
            }
            if (keys[p] == key) continue;
            keys[p] = key;
            const size_t off = p * kPage - (address & (kPage - 1));
            if (runs) {
                const size_t begin = p ? off : 0, len = std::min<size_t>(size, off + kPage) - begin;
                if (!runs->empty() && runs->back().first + runs->back().second == begin)
                    runs->back().second += len;
                else
                    runs->push_back({begin, len});
            }
        }
        if (!open_all.empty()) {
            std::sort(open_all.begin(), open_all.end());
            std::vector<std::pair<uintptr_t, size_t>> merged_open;
            for (auto [a, len] : open_all) add_run(merged_open, a, len);
            unprotect_runs(merged_open);
        }
        if (!close_heap.empty()) {
            std::sort(close_heap.begin(), close_heap.end());
            for (auto [a, len] : close_heap) add_run(close, a, len);  // tras las del rango
        }
        protect_runs(close);
    }
}

// Kernel writes may outlive the initial notification (including short-read retries).
// Direct heap intervals only block their physical 256 KiB groups. A virtual write can
// cross a concurrent remap, so its lifetime gates all tickets until it returns.
void heap_opened(uintptr_t address,size_t size) {
    if(!g_enabled || !size)return;
    Lock lock;
    if(!g_handler && !block_time)return;
    for(uintptr_t a=address&~(kPage-1);a<address+size;a+=kPage){
        const auto h=heap_page(a);
        if(h<0)continue;
        const auto state=g_state[h].load(std::memory_order_relaxed);
        if(!(state&(kWatched|kRetired)))continue;
        if(g_hot_ttl)g_hot_ttl[h]=0;
        g_state[h].store((state&~(kRetired|kHot))|((state&kWatched)?kOpen:0),std::memory_order_relaxed);
        advance_page(h);
    }
}

BlockWrite::BlockWrite(uintptr_t start,size_t bytes) {
    if(!bytes || !g_enabled)return;
    Lock lock;
    if(!block_pending)return;
    if(start>=g_map && start-g_map<g_size && bytes<=g_size-(start-g_map)){
        first_=uint32_t((start-g_map)/kPage/64);
        uint32_t end=uint32_t((start-g_map+bytes-1)/kPage/64);
        count_=end-first_+1;
        for(uint32_t i=0;i<count_;i++){
            ++block_pending[first_+i];block_dirty(int64_t(first_+i)*64);
        }
    }else{
        auto overlaps=[&](uintptr_t base,size_t n){
            return n && (start<base ? base-start<bytes : start-base<n);
        };
        bool relevant=overlaps(g_map,g_size);
        for(int i=0;!relevant&&i<static_cast<int>(g_virtual.size());i++)
            relevant=overlaps(g_virtual[i].base,g_virtual[i].size);
        if(relevant){global_=true;++block_virtual_io;block_map_epoch=block_event();}
    }
}
BlockWrite::~BlockWrite() {
    if(!global_&&!count_)return;
    Lock lock;
    if(global_) {--block_virtual_io;block_map_epoch=block_event();}
    else for(uint32_t i=0;i<count_;i++){
        --block_pending[first_+i];block_dirty(int64_t(first_+i)*64);
    }
}

// Metadata follows the original per-page keys, only for callers opting into tickets.
// Map changes and block writes use one monotonic sequence under the same signal lock.
BlockResult collect_blocks(uintptr_t address, size_t size, std::vector<uint64_t>& keys,
                           std::vector<std::pair<size_t,size_t>>& runs) {
    if (!size || size > UINTPTR_MAX - address) return BlockResult::digest;
    const uintptr_t start = address & ~(kPage - 1);
    const size_t pages = ((address + size - 1 - start) / kPage) + 1;
    bool previous = has_ticket(keys,pages) && keys[pages] == address && keys[pages+1] == size;
    uint64_t collected_epoch;
    {
        Lock lock;
        if (!g_enabled || !complete_alias_map || !block_pending || block_virtual_io || block_clock == UINT64_MAX) return BlockResult::digest;
        if (!block_time) block_time = table<uint64_t>((g_size / kPage + 63) / 64);
        if (!block_time) return BlockResult::digest;
        collected_epoch = block_map_epoch;
        if (previous) {
            const uint64_t stamp = keys[pages+2];
            previous = block_map_epoch <= stamp;
            const uint64_t bounds = keys[pages+3];
            const uint32_t first = uint32_t(bounds >> 32), count = uint32_t(bounds);
            if (previous && count) {
                bool clean = true;
                for (uint32_t i=0; i<count; ++i) {
                    if (block_time[first+i] > stamp) { clean=false; break; }
                }
                if (clean) return BlockResult::silent;
            }
        }
    }
    // collect strips a previous footer. Reserving explicitly avoids doubling a large keys vector.
    if (keys.capacity() < pages + kTicketWords) keys.reserve(pages + kTicketWords);
    collect(address, size, keys, &runs);
    {
        Lock lock;
        if (!g_enabled || !complete_alias_map || !block_time || block_clock == UINT64_MAX ||
            block_map_epoch != collected_epoch) return BlockResult::digest;
        uint32_t low = UINT32_MAX, high = 0;
        for (size_t p=0; p<pages; ++p) {
            const int64_t h = heap_page(start + p*kPage);
            // Anonymous holes in virtual pools are writable and generate no watch fault.
            if (h < 0) return BlockResult::digest;
            const auto state = g_state[h].load(std::memory_order_relaxed);
            const uint64_t current = (uint64_t(h)<<32) | g_version[h].load(std::memory_order_relaxed);
            if (block_busy(h) || (state & (kWatched | kOpen | kRetired)) != kWatched || current != keys[p]) return BlockResult::digest;
            const auto block = uint32_t(uint64_t(h)/64);
            low = std::min(low,block); high = std::max(high,block);
        }
        uint32_t count = high-low+1;
        // Scattered physical backing still gets exact per-page checks. Save its identity
        // but do not scan an unbounded physical span for a fast hit.
        if (count > 2*((pages+63)/64)+2) count=0;
        keys.insert(keys.end(), {address, size, block_clock, (uint64_t(low)<<32)|count, kTicketTag});
    }
    // The first sample, a remap, or loss of a trustworthy previous ticket always resets the digest.
    return previous ? BlockResult::collected : BlockResult::digest;
}

uint64_t faults() { return g_faults.load(std::memory_order_relaxed); }
uint64_t protects() { return g_protects.load(std::memory_order_relaxed); }
uint64_t protect_ns() { return g_protect_ns.load(std::memory_order_relaxed); }

}  // namespace nnsdk::watch
