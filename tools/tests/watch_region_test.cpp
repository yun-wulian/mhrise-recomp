#include "nnsdk/watch.h"

#include <cstdio>
#include <cstdlib>
#include <sys/mman.h>
#include <unistd.h>

int main() {
    using namespace nnsdk::watch;
    constexpr size_t page = 4096, size = 160 * page;
    if (sysconf(_SC_PAGESIZE) != page) return 77;
    char path[] = "./watch-region-XXXXXX";
    int fd = mkstemp(path);
    if (fd < 0) return 1;
    unlink(path);
    if (ftruncate(fd, size) != 0) return 2;
    auto map = [&] {
        void* p = mmap(nullptr, size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
        if (p == MAP_FAILED) {
            std::perror("mmap");
            std::exit(3);
        }
        return reinterpret_cast<uintptr_t>(p);
    };
    const uintptr_t heap = map(), alias = map();
    close(fd);
    init_heap(heap, size);
    add_virtual_range(alias, size);
    virtual_mapped(alias, size, heap);
    std::vector<uint64_t> keys;
    RangeStamp stamp;
    const uintptr_t start = heap + 62 * page + 7;
    const size_t length = 4 * page;
    auto check = [&](size_t offset, size_t bytes) {
        std::vector<std::pair<size_t, size_t>> runs;
        collect(start, length, keys, &runs, &stamp);
        if (bytes ? runs.size() != 1 || runs[0] != std::make_pair(offset, bytes) : !runs.empty()) {
            std::fprintf(stderr, "Unexpected dirty pages, expected offset %zu and length %zu\n", offset, bytes);
            std::exit(4);
        }
    };
    check(0, length);
    check(0, 0);
    heap_changed(heap + 130 * page, page);
    check(0, 0);
    *reinterpret_cast<volatile char*>(alias + 64 * page + 113) = 7;
    check(2 * page - 7, page);
    check(0, 0);
    before_kernel_write(reinterpret_cast<void*>(start), 1);
    check(0, page - 7);
    heap_changed(start + length - 1, 1);
    check(4 * page - 7, 7);
    keys.clear();
    check(0, length);
}
