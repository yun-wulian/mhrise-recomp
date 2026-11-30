#pragma once

#include "nvn_shader.h"

namespace nvn {

constexpr uint32_t kGraphicsStorageBase = 0x110, kGraphicsStorageStride = 0x100;

inline bool shader_writes_storage(const nvnshader::Resource& r) {
    using R = nvnshader::Resource;
    // The translator reflects no write qualifier for a storage texel buffer.
    return r.kind == R::ImageBuffer || ((r.kind == R::StorageBuffer || r.kind == R::Image) && r.is_written);
}

// Indices into the final reflection, in descriptor order. Bindings are resolved per draw.
struct DrawResources {
    struct Buffer {
        size_t index;
        int storage_slot;  // -1 for a UBO or an SSBO outside this stage's c0 table
    };
    struct Storage {
        uint32_t slot;
        bool written;
    };
    std::vector<size_t> images;
    std::vector<Buffer> buffers;
    std::vector<Storage> storage;
    bool writes_storage = false;

    explicit DrawResources(const nvnshader::Translated& shader) {
        using R = nvnshader::Resource;
        const uint32_t base = kGraphicsStorageBase + static_cast<uint32_t>(shader.stage) * kGraphicsStorageStride;
        for (size_t i = 0; i < shader.resources.size(); ++i) {
            const R& r = shader.resources[i];
            writes_storage |= shader_writes_storage(r);
            if (r.kind == R::Texture || r.kind == R::Image) {
                if (!r.set) images.push_back(i);
            } else if (r.kind == R::UniformBuffer || r.kind == R::StorageBuffer) {
                int slot = -1;
                if (r.kind == R::StorageBuffer && r.cbuf_index == 0 && r.cbuf_offset >= base &&
                    r.cbuf_offset < base + kGraphicsStorageStride) {
                    slot = static_cast<int>((r.cbuf_offset - base) / 16);
                    storage.push_back({static_cast<uint32_t>(slot), r.is_written});
                }
                buffers.push_back({i, slot});
            }
        }
    }
};

}  // namespace nvn
