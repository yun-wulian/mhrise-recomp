#include "nnsdk/nvn/page_watch/io_scope.h"
// El heap de la aplicación (SetMemoryHeapSize / AllocateMemoryBlock) y QueryMemoryInfo. El nninitStartup de MH Rise
// pide toda la memoria libre como heap ((disponible - usada) redondeado a 2 MB), saca de ahí 8 MB para su malloc
// (StandardAllocator) y el motor se queda luego con todo lo que sobra del heap (total - asignado) en un bloque.
// En la Switch eso es la memoria física de la aplicación; aquí es memoria virtual reservada sin compromiso
// (MAP_NORESERVE): solo cuestan RAM las páginas que el juego toque, y al liberar un bloque se le devuelven a Linux.
//
// Como MemoryHeapManager del SDK: el heap crece y encoge por el final (encoger solo si esa cola está libre) y los
// bloques se dan con el mejor ajuste (el hueco más pequeño que quepa; a igualdad, el de dirección más baja), desde
// el principio del hueco. A diferencia del SDK, la lista de huecos vive fuera del heap para no tocar sus páginas.
//
// La reserva es un memfd mapeado MAP_SHARED (si no se puede, memoria anónima como antes): así unas páginas del heap se
// pueden ver también en otra dirección (alias_heap_pages), que es lo que hacen los memory pools virtuales de NVN
// (nvn/memory.cpp) con los trozos de pools físicos que el juego les mapea. Liberar memoria es entonces abrir un hueco
// en el memfd (MADV_DONTNEED no devuelve las páginas de memoria compartida), que también vacía los alias.

#include <fcntl.h>
#include <sys/mman.h>
#ifdef MHRISE_EXPANDED_HEAP
#include <sys/sysinfo.h>
#endif
#include <unistd.h>

#include <cerrno>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <iterator>
#include <map>
#include <mutex>
#include <string>

#include "nnsdk/os.h"
#include "nnsdk/types.h"
#include "nnsdk/watch.h"
#include "nnsdk/ini.h"
#include "nnsdk/memory_layout.h"
#include "nnsdk/nvn/flags.h"

namespace nnsdk {
bool alias_heap_pages(void* dst, const void* src, size_t size);
bool install_uma_pages(void* addr, size_t size, int dma_buf_fd);
bool restore_uma_pages(void* addr, size_t size);
}  // namespace nnsdk

namespace nn::os {

// Layout del SDK 11.4 (DebugImplByHorizon::QueryMemoryInfo).
struct MemoryInfo {
    size_t total_available_memory_size;  // svcGetInfo TotalNonSystemMemorySize
    size_t total_used_memory_size;       // svcGetInfo UsedNonSystemMemorySize
    size_t total_memory_heap_size;
    size_t allocated_memory_heap_size;
    size_t program_size;
    size_t total_thread_stack_size;
    int thread_count;
};

}  // namespace nn::os

namespace {

constexpr size_t kMB = nnsdk::MemoryLayout::MiB;
constexpr size_t kHeapUnit = 2 * kMB;  // MemoryHeapUnitSize: el heap y su base van de 2 MB en 2 MB
constexpr size_t kPage = 4096;

nnsdk::MemoryLayout& layout() {
    static nnsdk::MemoryLayout selected = [] {
        auto settings = nnsdk::ini::read();
        uint64_t ram = 0;
#ifdef MHRISE_EXPANDED_HEAP
        struct sysinfo si{};
        if (sysinfo(&si) == 0) ram = uint64_t{si.totalram} * si.mem_unit;
        else perror("[nnsdk] sysinfo");
#endif
        const bool low = nnsdk::ini::on(settings, "low_memory",
                access((nnsdk::ini::data_dir() + "/low_memory").c_str(), F_OK) == 0);
        return nnsdk::MemoryLayout(ram, low, settings["memory_layout_gb"]);
    }();
    return selected;
}

// Lo que Horizon cuenta como usado antes del heap: las imágenes de main (125 MB de código, 72 MB de rodata, 98 MB de
// data y 4 MB de bss), sdk y subsdk0.
constexpr size_t kProgramSize = 320 * kMB;

constexpr uint32_t kResultBusy = 0x803;          // os, 4: la cola del heap no está libre para encoger
constexpr uint32_t kResultOutOfMemory = 0x1003;  // os, 8

size_t round_up(size_t n, size_t unit) { return (n + unit - 1) & ~(unit - 1); }

std::mutex g_m;
uintptr_t g_base = 0;   // reserva alineada a 2 MB, PROT_NONE salvo el heap
uintptr_t g_reserve_end = 0;
uintptr_t g_map = 0;    // inicio del mmap: offset 0 del memfd
int g_fd = -1;          // memfd de la reserva (-1: memoria anónima, sin alias)
size_t g_heap_size = 0;
size_t g_allocated = 0;
std::map<uintptr_t, size_t> g_free;  // huecos del heap: dirección -> tamaño, sin solapes ni contiguos

// SetMemoryAllocatorForThreadLocal: solo se apuntan.
void* (*g_tls_allocate)(size_t, size_t) = nullptr;
void (*g_tls_free)(void*, size_t) = nullptr;

bool reserve() {
    if (g_base) return true;
    const size_t budget = layout().budget;
    const size_t size = budget + kHeapUnit;
    // El memfd no ocupa nada hasta que se tocan sus páginas (como MAP_NORESERVE). <datos>/no_memfd: memoria anónima,
    // como antes (sin alias: lo que MH Rise mapea en sus pools virtuales se vería a cero).
    const bool memfd = !nnsdk::ini::on("no_memfd");
    int fd = memfd ? memfd_create("nnsdk-heap", MFD_CLOEXEC) : -1;
    void* p = MAP_FAILED;
    if (fd >= 0 && ftruncate(fd, static_cast<off_t>(size)) == 0)
        p = mmap(nullptr, size, PROT_NONE, MAP_SHARED | MAP_NORESERVE, fd, 0);
    if (p == MAP_FAILED) {
        printf("[nnsdk] heap: sin memfd (%s): memoria anónima, los pools virtuales de NVN se verán a cero\n",
               memfd ? strerror(errno) : "switch no_memfd");
        if (fd >= 0) close(fd);
        fd = -1;
        p = mmap(nullptr, size, PROT_NONE, MAP_PRIVATE | MAP_ANONYMOUS | MAP_NORESERVE, -1, 0);
        if (p == MAP_FAILED) return false;
    }
    g_fd = fd;
    g_map = reinterpret_cast<uintptr_t>(p);
    g_base = round_up(g_map, kHeapUnit);
    g_reserve_end = g_base + budget;
    if (g_fd >= 0) nnsdk::watch::init_heap(g_map, size);
    printf("[nnsdk] heap: %zu MB de memoria virtual reservados en 0x%lx%s\n", budget / kMB, g_base,
           g_fd >= 0 ? " (memfd)" : "");
    return true;
}

bool in_reservation(uintptr_t address, size_t size) {
    return address >= g_base && address < g_reserve_end && size <= g_reserve_end - address;
}

// Mete [address, address + size) en los huecos, uniéndolo con los vecinos.
void add_free(uintptr_t address, size_t size) {
    auto next = g_free.lower_bound(address);
    if (next != g_free.begin()) {
        auto prev = std::prev(next);
        if (prev->first + prev->second == address) {
            address = prev->first;
            size += prev->second;
            g_free.erase(prev);
        }
    }
    if (next != g_free.end() && address + size == next->first) {
        size += next->second;
        g_free.erase(next);
    }
    g_free[address] = size;
}

void discard(uintptr_t address, size_t size) {
    nnsdk::watch::BlockWrite inflight(uintptr_t(address),size);
    nnsdk::watch::heap_changed(address, size);  // las páginas pasan a ceros sin que nadie escriba
    if (g_fd >= 0 &&
        fallocate(g_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, static_cast<off_t>(address - g_map), static_cast<off_t>(size)) == 0)
        return;
    madvise(reinterpret_cast<void*>(address), size, MADV_DONTNEED);
}

}  // namespace

// Para los memory pools virtuales de NVN (nvn/memory.cpp): [dst, dst + size) pasa a ver las mismas páginas que
// [src, src + size), que tiene que estar en la reserva del heap. Todo alineado a página.
bool nnsdk::alias_heap_pages(void* dst, const void* src, size_t size) {
    static const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t s = reinterpret_cast<uintptr_t>(src), d = reinterpret_cast<uintptr_t>(dst);
    std::lock_guard lock(g_m);
    if (g_fd < 0 || !size || ((s | d | size) & (page - 1)) || !in_reservation(s, size)) return false;
    if (mmap(dst, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_fd, static_cast<off_t>(s - g_map)) == MAP_FAILED)
        return false;
    watch::virtual_mapped(d, size, s);
    return true;
}

bool nnsdk::install_uma_pages(void* addr, size_t size, int dma_buf_fd) {
    static const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    std::lock_guard lock(g_m);
    if (g_fd < 0 || dma_buf_fd < 0 || !size || ((a | size) & (page - 1)) || a < g_base || a + size > g_base + g_heap_size)
        return false;
    const off_t base_off = static_cast<off_t>(a - g_map);
    const off_t end_off = base_off + static_cast<off_t>(size);
    void* tmp = MAP_FAILED;
    bool had_data = false;
    errno = 0;
    off_t data_off = lseek(g_fd, base_off, SEEK_DATA);
    if (data_off < 0 && errno != ENXIO) {
        tmp = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, dma_buf_fd, 0);
        if (tmp == MAP_FAILED) return false;
        for (size_t off = 0; off < size; off += page) {
            const auto* words = reinterpret_cast<const uint64_t*>(a + off);
            uint64_t any = 0;
            for (size_t i = 0; i < page / sizeof(uint64_t); ++i) any |= words[i];
            if (any) {
                memcpy(static_cast<uint8_t*>(tmp) + off, words, page);
                had_data = true;
            }
        }
    } else {
        // Use SEEK_DATA / SEEK_HOLE on the memfd to copy only allocated pages into the fresh DMA-BUF
        // without faulting in tens of thousands of untouched sparse zero pages during scene loads.
        while (data_off >= 0 && data_off < end_off) {
            had_data = true;
            const off_t seg_begin = std::max(base_off, data_off & ~static_cast<off_t>(page - 1));
            off_t hole_off = lseek(g_fd, seg_begin, SEEK_HOLE);
            if (hole_off <= seg_begin || hole_off > end_off)
                hole_off = end_off;
            else
                hole_off = std::min(end_off, (hole_off + static_cast<off_t>(page - 1)) & ~static_cast<off_t>(page - 1));
            if (tmp == MAP_FAILED) {
                tmp = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, dma_buf_fd, 0);
                if (tmp == MAP_FAILED) return false;
            }
            for (size_t off = static_cast<size_t>(seg_begin - base_off), seg_end = static_cast<size_t>(hole_off - base_off);
                 off < seg_end; off += page) {
                const auto* words = reinterpret_cast<const uint64_t*>(a + off);
                uint64_t any = 0;
                for (size_t i = 0; i < page / sizeof(uint64_t); ++i) any |= words[i];
                if (any) memcpy(static_cast<uint8_t*>(tmp) + off, words, page);
            }
            if (hole_off >= end_off) break;
            errno = 0;
            data_off = lseek(g_fd, hole_off, SEEK_DATA);
        }
    }
    if (tmp != MAP_FAILED) munmap(tmp, size);
    nnsdk::watch::BlockWrite inflight(a, size);
    if (mmap(addr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, dma_buf_fd, 0) == MAP_FAILED) return false;
    if (had_data)
        fallocate(g_fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, base_off, static_cast<off_t>(size));
    nnsdk::watch::heap_opened(a, size);
    return true;
}

bool nnsdk::restore_uma_pages(void* addr, size_t size) {
    static const uintptr_t page = static_cast<uintptr_t>(sysconf(_SC_PAGESIZE));
    const uintptr_t a = reinterpret_cast<uintptr_t>(addr);
    int fd = -1;
    off_t base_off = 0;
    {
        std::lock_guard lock(g_m);
        if (g_fd < 0 || !size || ((a | size) & (page - 1)) || !in_reservation(a, size)) return false;
        fd = g_fd;
        base_off = static_cast<off_t>(a - g_map);
    }
    // Punch any residual backing first, then write contiguous non-zero page runs via pwrite() outside g_m.
    // This avoids temporary VMA mmap/munmap page-fault storms and cross-CPU TLB shootdowns during pool teardown.
    fallocate(fd, FALLOC_FL_PUNCH_HOLE | FALLOC_FL_KEEP_SIZE, base_off, static_cast<off_t>(size));
    auto pwrite_all = [](int out_fd, const uint8_t* buf, size_t len, off_t off) {
        size_t done = 0;
        while (done < len) {
            const ssize_t w = ::pwrite(out_fd, buf + done, len - done, off + static_cast<off_t>(done));
            if (w < 0) {
                if (errno == EINTR) continue;
                break;
            }
            if (w == 0) break;
            done += static_cast<size_t>(w);
        }
    };
    constexpr size_t kMaxChunk = 1u << 20;
    size_t run_begin = 0, run_len = 0;
    for (size_t off = 0; off < size; off += page) {
        const auto* words = reinterpret_cast<const uint64_t*>(a + off);
        uint64_t any = 0;
        for (size_t i = 0; i < page / sizeof(uint64_t); ++i) any |= words[i];
        if (any) {
            if (!run_len) run_begin = off;
            run_len += page;
            if (run_len >= kMaxChunk) {
                pwrite_all(fd, reinterpret_cast<const uint8_t*>(a + run_begin), run_len, base_off + static_cast<off_t>(run_begin));
                run_len = 0;
            }
        } else if (run_len) {
            pwrite_all(fd, reinterpret_cast<const uint8_t*>(a + run_begin), run_len, base_off + static_cast<off_t>(run_begin));
            run_len = 0;
        }
    }
    if (run_len)
        pwrite_all(fd, reinterpret_cast<const uint8_t*>(a + run_begin), run_len, base_off + static_cast<off_t>(run_begin));
    std::lock_guard lock(g_m);
    if (g_fd != fd) return false;
    nnsdk::watch::BlockWrite inflight(a, size);
    if (mmap(addr, size, PROT_READ | PROT_WRITE, MAP_SHARED | MAP_FIXED, g_fd, base_off) == MAP_FAILED)
        return false;
    nnsdk::watch::heap_opened(a, size);
    return true;
}

namespace nn::os {

int GetHostArgc() { return layout().argc; }
char** GetHostArgv() { return layout().argv; }

void QueryMemoryInfo(MemoryInfo* info) {
    size_t stacks = 0;
    int threads = 0;
    nnsdk::thread_totals(&stacks, &threads);
    std::lock_guard lock(g_m);
    info->total_available_memory_size = layout().budget;
    info->total_used_memory_size = kProgramSize + g_heap_size + stacks;
    info->total_memory_heap_size = g_heap_size;
    info->allocated_memory_heap_size = g_allocated;
    info->program_size = kProgramSize;
    info->total_thread_stack_size = stacks;
    info->thread_count = threads + 1;  // más el principal, que no crea nn::os
}

Result SetMemoryHeapSize(size_t size) {
    size = round_up(size, kHeapUnit);
    std::lock_guard lock(g_m);
    if (size > layout().budget || !reserve()) return Result{kResultOutOfMemory};
    const uintptr_t old_end = g_base + g_heap_size, new_end = g_base + size;
    if (size > g_heap_size) {
        nnsdk::watch::BlockWrite opening(old_end,size-g_heap_size);
        if (mprotect(reinterpret_cast<void*>(old_end), size - g_heap_size, PROT_READ | PROT_WRITE) != 0)
            return Result{kResultOutOfMemory};
        nnsdk::watch::heap_opened(old_end,size-g_heap_size);
        add_free(old_end, size - g_heap_size);
    } else if (size < g_heap_size) {
        // Solo si el último hueco cubre toda la cola que se quita.
        if (g_free.empty()) return Result{kResultBusy};
        auto last = std::prev(g_free.end());
        if (last->first + last->second != old_end || last->first > new_end) return Result{kResultBusy};
        const uintptr_t start = last->first;
        g_free.erase(last);
        if (start < new_end) g_free[start] = new_end - start;
        discard(new_end, old_end - new_end);
        nnsdk::watch::heap_forget(new_end, old_end - new_end);
        mprotect(reinterpret_cast<void*>(new_end), old_end - new_end, PROT_NONE);
    }
    if (NVN_FLAG("verbose_log"))
        printf("[nnsdk] SetMemoryHeapSize %zu MB (antes %zu MB)\n", size / kMB, g_heap_size / kMB);
    g_heap_size = size;
    return ResultSuccess;
}

Result AllocateMemoryBlock(uintptr_t* out, size_t size) {
    const size_t want = round_up(size ? size : 1, kPage);
    std::lock_guard lock(g_m);
    auto best = g_free.end();
    for (auto it = g_free.begin(); it != g_free.end(); ++it)
        if (it->second >= want && (best == g_free.end() || it->second < best->second)) best = it;
    if (best == g_free.end()) {
        printf("[nnsdk] AllocateMemoryBlock %zu KB: no cabe (heap %zu MB, asignado %zu MB)\n", size / 1024,
               g_heap_size / kMB, g_allocated / kMB);
        return Result{kResultOutOfMemory};
    }
    const uintptr_t address = best->first;
    const size_t left = best->second - want;
    g_free.erase(best);
    if (left) g_free[address + want] = left;
    g_allocated += want;
    *out = address;
    if ((want >= 64 * kMB && layout().argc > 1) || NVN_FLAG("verbose_log"))
        printf("[nnsdk] AllocateMemoryBlock 0x%lx +%zu KB\n", address, size / 1024);
    return ResultSuccess;
}

void FreeMemoryBlock(uintptr_t address, size_t size) {
    const size_t len = round_up(size ? size : 1, kPage);
    std::lock_guard lock(g_m);
    if (address < g_base || address + len > g_base + g_heap_size) {
        // El SDK aborta: no es memoria del heap.
        printf("[nnsdk] FreeMemoryBlock 0x%lx +%zu KB: fuera del heap, se ignora\n", address, size / 1024);
        return;
    }
    discard(address, len);
    add_free(address, len);
    g_allocated = g_allocated > len ? g_allocated - len : 0;
    if (NVN_FLAG("verbose_log"))
        printf("[nnsdk] FreeMemoryBlock 0x%lx +%zu KB\n", address, size / 1024);
}

// El thread_local ELF del juego lo monta el loader (loader/tls.cpp) sin pedir memoria al juego; solo se apunta.
void SetMemoryAllocatorForThreadLocal(void* (*allocate)(size_t, size_t), void (*deallocate)(void*, size_t)) {
    g_tls_allocate = allocate;
    g_tls_free = deallocate;
}

// La región donde el proceso deja su mensaje al morir (para el informe de error de Horizon): no hay quien la lea.
void SetDyingMessageRegion(uintptr_t, size_t) {}

}  // namespace nn::os

namespace nnsdk {
// Where the game's heap is now (for the cheats' heap-relative addresses): its start and its current size
void heap_range(uintptr_t* base, size_t* size) {
    std::lock_guard lock(g_m);
    *base = g_base;
    *size = g_heap_size;
}
}  // namespace nnsdk
