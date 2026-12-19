#pragma once
#include <vulkan/vulkan_core.h>

namespace nvn {
// State belongs to one command buffer and the compute bind point. Set 0 is new on every dispatch.
struct ComputeBindings {
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    VkDescriptorSet bindless{};

    struct Changes {
        bool pipeline;
        bool bindless;
    };

    Changes update(VkPipeline next, VkPipelineLayout next_layout, VkDescriptorSet next_set) {
        const Changes changes{next != pipeline, next_set && (next_layout != layout || next_set != bindless)};
        *this = {next, next_layout, next_set};
        return changes;
    }
};
}  // namespace nvn
