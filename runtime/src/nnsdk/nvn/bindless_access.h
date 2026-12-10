#pragma once

#include "nvn_shader.h"

namespace nvn {

// A sampled snapshot can span only raster writes within the same barrier-free
// render-pass epoch. Barriers, target changes, clears, storage writes and uploads
// change the epoch or content version without extending this record.
struct BindlessSnapshotUse {
    uint64_t epoch{}, version{};
    bool matches(uint64_t current_epoch, uint64_t content) const {
        return epoch && epoch == current_epoch && version == content;
    }
    void raster_write(uint64_t current_epoch, uint64_t before, uint64_t after) {
        if (matches(current_epoch, before)) version = after;
    }
};

// Necessary condition for sampling an unclamped descriptor element:
// (ubo[element * stride + offset] & mask) != 0. The UBO and stride come
// from the reflected resource. Offset is in bytes and names a 32-bit word.
struct BindlessGuard {
    uint32_t binding, uniform_binding, shift, offset, mask;
    // Null means every tested record is inactive. For a set bit, return the first matching record and word.
    const char* blocking_record(const uint8_t* upload, size_t size, uint32_t first, uint32_t count,
                                uint32_t descriptors, uint32_t* index = nullptr, uint32_t* word = nullptr) const;
    bool inactive(const uint8_t* upload, size_t size, uint32_t first, uint32_t count, uint32_t descriptors) const;
};
std::vector<BindlessGuard> reflect_bindless_guards(const nvnshader::Translated& shader);

}  // namespace nvn
