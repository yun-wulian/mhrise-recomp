#pragma once
#include <cstddef>
#include <cstdint>

namespace texture_diag {
inline constexpr uint8_t kBuild[32] = {0x55,0xd5,0x0c,0xa1,0x80,0x5e,0x9c,0x5b,0xba,0x50,
                                      0x8d,0x60,0x1a,0xdd,0x85,0x2f,0x25,0x5a,0x32,0xba};
struct Site { uintptr_t offset; uint32_t instruction; };
inline constexpr Site kSites[] = {
    {0x770f4c0, 0xd101c3ff}, // memory left for the pool before the 2 GiB cap
    {0x7727168, 0xeb09011f}, // compare free and requested backing blocks
    {0x7725f34, 0xf9401be8}, // ordinary allocator returning an empty pair
    {0x77273d8, 0xf9400be8}, // keyed allocation or page reservation failed
    {0x77274c4, 0xa9007edf}, // no keyed entry
    {0x7705664, 0x2a1f03e1}, // handle in x0 immediately before the clear call
};
inline constexpr size_t kSiteCount = sizeof(kSites) / sizeof(Site);
int opened(const char* path, int fd);
void record_read(int slot, uint64_t offset, size_t bytes);
}

extern "C" void rise_texture_probe(uintptr_t site, uintptr_t base, const uint64_t* regs, const uint64_t* stub);
