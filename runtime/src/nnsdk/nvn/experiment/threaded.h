#pragma once
#include "nnsdk/nvn/vk.h"
#include <cstdint>
namespace nvn::threaded {
struct Stats {
    uint64_t worker_cpu_ns{},worker_record_ns{},producer_wait_ns{},queue_full_wait_ns{},drain_wait_ns{};
    uint64_t batches{},commands{},draws{},drains{},max_queued{};
    uint64_t worker_allowed_cpus{},producer_allowed_cpus{};
    int worker_nice{};
};
// Install after device entry points are loaded, before any queue or worker starts using them.
void install(VkContext&);
// The experiment controller calls these from the serialized executor or while it is idle.
void set_mode(bool enabled);
void set_wide(bool enabled);
bool set_batch_ops(size_t count);
void adopt_command_buffer(VkCommandBuffer);
void adopt_render_pass(VkCommandBuffer);
void drain();
Stats take_stats();
class RunScope {
public:
    RunScope();
    ~RunScope();
    RunScope(const RunScope&)=delete;
    RunScope& operator=(const RunScope&)=delete;
};
}
