// SPDX-License-Identifier: GPL-3.0-or-later
#pragma once

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <memory>
#include <vector>

namespace nvn {

inline constexpr size_t kFullRangeHash = 16 * 1024;
inline constexpr size_t kSampleStep = 2048, kSampleWidth = 64, kSampleTail = 256;

// A patch entirely in a gap leaves the sparse hash unchanged.
inline bool touches_range_hash(size_t bytes, size_t offset, size_t length) {
    if (bytes <= kFullRangeHash || offset + length > bytes - kSampleTail) return true;
    const size_t at = offset % kSampleStep;
    return at < kSampleWidth || length > kSampleStep - at;
}

// Large overlays use a sparse guest hash. Keep a CPU reference for the actual
// indirect words as well, never a copy of the GPU's (possibly newer) results.
class IndirectShadow {
    static constexpr size_t block_size = kSampleStep;
    struct Block {
        alignas(uint32_t) uint8_t bytes[block_size];
        uint64_t words[block_size / 256]{};
    };
    std::vector<std::unique_ptr<Block>> blocks_;
    std::vector<size_t> active_;
    size_t size_;

public:
    bool watchable = false;
    explicit IndirectShadow(size_t bytes) : blocks_((bytes + block_size - 1) / block_size), size_(bytes) {}

    void observe(const uint8_t* guest, size_t offset, size_t length, size_t stride = 0, size_t record = 0) {
        if ((offset | length) % 4 || offset >= size_ || length > size_ - offset) return;
        if (record && stride > record && length > record) {
            for (size_t at = 0; at <= length - record; at += stride)
                observe(guest, offset + at, record);
            return;
        }
        while (length) {
            const auto index = offset / block_size;
            auto& block = blocks_[index];
            if (!block) {
                block.reset(new Block);
                active_.push_back(index);
                const size_t base = index * block_size;
                std::memcpy(block->bytes, guest + base, std::min(block_size, size_ - base));
            }
            const size_t at = offset % 256, n = std::min(length, 256 - at);
            block->words[offset % block_size / 256] |= (~uint64_t{0} >> (64 - n / 4)) << (at / 4);
            offset += n;
            length -= n;
        }
    }

    // An explicit guest write has already been sent to the GPU, including
    // partial updates which cross a block boundary.
    void acknowledge(const uint8_t* patch, size_t offset, size_t length) {
        while (length && offset < size_) {
            const size_t at = offset % block_size;
            const auto n = std::min({length, block_size - at, size_ - offset});
            if (auto& block = blocks_[offset / block_size])
                std::memcpy(block->bytes + at, patch, n);
            patch += n;
            offset += n;
            length -= n;
        }
    }

    // Emit contiguous changed words only. Untouched fields (in particular
    // instanceCount from GPU culling) must retain their GPU values.
    template <class Emit>
    void changes(const uint8_t* guest, Emit emit) {
        for (size_t index : active_) {
            auto& block = *blocks_[index];
            const size_t base = index * block_size, n = std::min(block_size, size_ - base);
            if (!std::memcmp(block.bytes, guest + base, n)) continue;
            // Publish and acknowledge exactly the same bytes, even if the
            // guest is preparing a subsequent update during command recording.
            alignas(uint32_t) uint8_t snapshot[block_size];
            std::memcpy(snapshot, guest + base, n);
            size_t start = 0, end = 0;
            for (size_t k = 0; k * 256 < n; ++k) {
                for (auto mask = block.words[k]; mask; mask &= mask - 1) {
                    const size_t off = k * 256 + std::countr_zero(mask) * 4;
                    if (!std::memcmp(block.bytes + off, snapshot + off, 4)) continue;
                    if (end != off) {
                        if (end > start) emit(base + start, end - start, snapshot + start);
                        start = off;
                    }
                    end = off + 4;
                }
            }
            if (end > start) emit(base + start, end - start, snapshot + start);
            std::memcpy(block.bytes, snapshot, n);
        }
    }
};

}  // namespace nvn
