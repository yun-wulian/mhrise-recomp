#include "nnsdk/nvn/compute_bindings.h"
#include <cassert>

int main() {
    nvn::ComputeBindings bound;
    const auto p = reinterpret_cast<VkPipeline>(1);
    const auto other = reinterpret_cast<VkPipeline>(2);
    const auto a = reinterpret_cast<VkPipelineLayout>(3);
    const auto b = reinterpret_cast<VkPipelineLayout>(4);
    const auto set = reinterpret_cast<VkDescriptorSet>(5);
    const auto changed = reinterpret_cast<VkDescriptorSet>(6);
    auto check = [](nvn::ComputeBindings::Changes result, bool pipeline, bool bindless) {
        assert(result.pipeline == pipeline && result.bindless == bindless);
    };
    check(bound.update(p, a, set), true, true);
    check(bound.update(p, a, set), false, false);
    check(bound.update(p, a, changed), false, true);
    check(bound.update(other, a, changed), true, false);
    check(bound.update(p, b, changed), true, true);
    check(bound.update(p, b, VK_NULL_HANDLE), false, false);
    check(bound.update(p, b, changed), false, true);
    bound = {};
    check(bound.update(p, b, changed), true, true);
}
