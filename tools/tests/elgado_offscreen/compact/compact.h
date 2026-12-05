#pragma once
#include "nnsdk/nvn/vk.h"
#include <cstdint>
#include <memory>
#include <span>

namespace nvn::compact {
struct Buffer {
    VkBuffer handle{};
    VkDeviceSize size{};             // VkBufferCreateInfo::size; offset is relative to this buffer
    VkBufferUsageFlags usage{};      // actual VkBufferCreateInfo::usage
};
struct Input {
    Buffer args;
    VkDeviceSize args_offset{};
    Buffer count;
    VkDeviceSize count_offset{};
    uint32_t max_draws{}, stride{};
    uint32_t owner=UINT32_MAX;       // optional shader table row; default is the original call's group-local ordinal
};
struct Output {
    VkBuffer buffer{};
    VkDeviceSize commands_offset{}, count_offset{};
    uint32_t max_draws{};            // use stride sizeof(VkDrawIndexedIndirectCommand) == 20
    VkDeviceSize owners_offset{}, owner_bytes{}; // optional vertex SSBO; owner[gl_DrawID] indexes original calls
};
struct Stats {
    uint64_t groups{}, inputs{}, metadata_bytes{}, arena_bytes{}, allocated_bytes{};
    uint64_t pipeline_builds{}, arena_allocations{}, pool_creations{}, descriptor_updates{};
    uint64_t record_calls{}, dispatches{}, barriers{}, copy_calls{}, copied_bytes{}, record_wall_ns{};
    VkMemoryPropertyFlags arena_memory{};
};

// One instance per in-flight slot. Input bindings and buffer lifetimes stay valid until
// the recording and its GPU consumers retire. Contents may change on each replay.
// Record outside rendering, on the graphics+compute queue, after all relevant producers.
// No source/count/alias may be modified between compaction and the original draws.
// The caller verifies state, DrawIndex independence, transform feedback/query scope,
// queue ownership and any cross-queue synchronization. This replaces compute bindings.
class Pass {
public:
    Pass();
    ~Pass();
    Pass(const Pass&) = delete;
    Pass& operator=(const Pass&) = delete;
    bool init(VkContext& context);
    bool init_compute_only(VkContext& context); // oracle/readback users that issue no indirect-count draws
    bool add(std::span<const Input> inputs, uint32_t& id); // rejection leaves earlier plans intact
    bool add(std::span<const Input> inputs, uint32_t& id,bool emit_owners);
    bool seal(); // upload this plan's metadata and bind the current input windows
    // Only after every recording/consumer that refers to the old plan has retired.
    // Keeps pipeline/layout and sufficient arena/pool capacity; resets per-frame stats.
    bool reset();
    bool record_all(VkCommandBuffer command_buffer);
    bool record(VkCommandBuffer command_buffer, uint32_t id);
    Output output(uint32_t id) const;
    const Stats& stats() const;
    const char* error() const;
private:
    struct Impl;
    std::unique_ptr<Impl> impl_;
};
}
