// Host regression for the strided guest-memory inputs of the transient hash.
#include "../../runtime/src/nnsdk/nvn/memory_fingerprint.h"

#include <cstdio>
#include <vector>

template<size_t Step, size_t Tail>
static bool check(const uint8_t* data, size_t size) {
    std::vector<uint8_t> packed;
    for (size_t at = 0; at + 64 <= size; at += Step)
        packed.insert(packed.end(), data + at, data + at + 64);
    packed.insert(packed.end(), data + size - Tail, data + size);
    const uint64_t expected = XXH3_64bits(packed.data(), packed.size()) ^ (size * XXH_PRIME64_1);
    for (bool prefetch : {false, true}) {
        if (nvn::fingerprint::sampled<Step, Tail>(data, size, prefetch) != expected) {
            std::fprintf(stderr, "strided fingerprint mismatch: step=%zu tail=%zu size=%zu prefetch=%d\n",
                         Step, Tail, size, prefetch);
            return false;
        }
    }
    return true;
}

int main() {
    std::vector<uint8_t> bytes(4 * 65536 + 256);
    uint32_t state = 17;
    for (auto& b : bytes) {
        state = state * 1664525 + 1013904223;
        b = static_cast<uint8_t>(state >> 24);
    }
    // A full secret block contains 16 stripes. Vary the start, the number of
    // stripes and whether the last page sample overlaps the separate tail.
    for (size_t offset : {0u, 1u, 7u, 31u, 63u}) {
        for (size_t pages : {16u, 17u, 31u, 32u, 33u, 64u}) {
            for (size_t extra : {0u, 1u, 63u, 64u, 65u}) {
                if (!check<2048, 256>(bytes.data() + offset, pages * 2048 + extra) ||
                    !check<4096, 64>(bytes.data() + offset, pages * 4096 + extra)) return 1;
            }
        }
    }
    return 0;
}
