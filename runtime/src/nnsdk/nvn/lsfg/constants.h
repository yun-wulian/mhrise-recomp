#pragma once
#include <cstddef>
#include "nnsdk/nvn/vk.h"

namespace nvn::lsfg {
// The four aligned blocks share the same 48-byte layout. Mipmap time stays zero.
struct Constants {
    uint32_t input_offset[2];
    uint32_t first_iter, first_iter_s, advanced_color_kind, hdr_support;
    float resolution_inv_scale, timestamp, ui_threshold;
    uint32_t padding[3];
};
static_assert(sizeof(Constants) == 48 && offsetof(Constants, timestamp) == 28);
enum Ubo { kUboMipmaps, kUboHalf, kUboFirstGamma, kUboFirstDelta, kUboCount };

inline void update_timestamps(VkCommandBuffer cmd, VkBuffer buffer, VkDeviceSize stride, float t) {
    VkBufferMemoryBarrier b{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};
    b.buffer = buffer;
    b.size = VK_WHOLE_SIZE;
    b.srcQueueFamilyIndex = b.dstQueueFamilyIndex = VK_QUEUE_FAMILY_IGNORED;
    b.srcAccessMask = VK_ACCESS_UNIFORM_READ_BIT | VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT | VK_PIPELINE_STAGE_TRANSFER_BIT,
                         VK_PIPELINE_STAGE_TRANSFER_BIT, 0, 0, nullptr, 1, &b, 0, nullptr);
    for (int v = kUboHalf; v < kUboCount; ++v)
        vkCmdUpdateBuffer(cmd, buffer, v * stride + offsetof(Constants, timestamp), sizeof(t), &t);
    b.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_UNIFORM_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,
                         0, 0, nullptr, 1, &b, 0, nullptr);
}
}  // namespace nvn::lsfg
