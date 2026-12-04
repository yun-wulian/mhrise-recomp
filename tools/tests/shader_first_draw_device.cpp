// Android offscreen fixture. Build in place of the executor TU with -fno-access-control.
// Run with a fresh NIER_DATA directory to exercise a cold bind followed by a cache hit.
#include "../../runtime/src/nnsdk/nvn/executor.cpp"

extern "C" int test_shader_first_draw() {
    using namespace nvn;
    auto& e = g_executor;
    if (!e.init()) return 1;
    e.begin();

    std::array<uint64_t, 512> code{};
    code[0] = nvnshader::kNvnCodeMagic;
    code[nvnshader::kNvnHeaderSize / 8] = 5u << 10; // fragment SPH
    code[0x88 / 8] = 0xe30000000007000fULL;          // EXIT PT after the scheduler word
    std::array<uint32_t, 0x760 / 4> control{};
    control[0x700 / 4] = control[0x704 / 4] = 0x100;
    int pool;
    auto& backing = g_memory_pools.create(&pool);
    backing.storage = reinterpret_cast<uint8_t*>(code.data());
    backing.size = sizeof(code);
    auto program = [&] {
        Program p;
        p.stages.resize(1);
        p.stages[0].code = reinterpret_cast<uintptr_t>(code.data());
        p.stages[0].control = control.data();
        return p;
    };

    Program cold = program();
    e.apply(cmd::BindProgram{&cold, 2}); // NVN fragment bit
    if (!e.st_.pending_stages || cold.stages[0].tried) return 2;
    e.apply(cmd::BindProgram{nullptr, 1}); // rebinding the vertex stage leaves the fragment pending
    if (!e.st_.pending_stages) return 3;
    e.apply(cmd::BindProgram{nullptr, 2});
    if (e.st_.pending_stages || cold.stages[0].tried) return 4;
    e.apply(cmd::BindProgram{&cold, 2});
    const auto skipped = g_drop_stats.draws_skipped.load();
    e.draw({});
    if (e.st_.pending_stages || !cold.stages[0].module || g_drop_stats.draws_skipped.load() != skipped) return 5;

    Program warm = program();
    e.apply(cmd::BindProgram{&warm, 2});
    if (e.st_.pending_stages || !warm.stages[0].module || warm.stages[0].spirv_id != cold.stages[0].spirv_id) return 6;

    // A submission hint only warms a snapshot. A changed header at the real bind
    // must use the new key even if the worker has already translated the old one.
    Program changed = program();
    code[1] = 1;
    prewarm_graphics(changed);
    if (changed.stages[0].tried || changed.stages[0].queued) return 7;
    code[1] = 0;
    e.apply(cmd::BindProgram{&changed, 2});
    if (e.st_.pending_stages || !changed.stages[0].module || !(changed.stages[0].cache_key == cold.stages[0].cache_key)) return 8;
    e.apply(cmd::BindProgram{nullptr, 2});
    e.finish(true);
    vkDestroyShaderModule(vk()->device, cold.stages[0].module, nullptr);
    vkDestroyShaderModule(vk()->device, warm.stages[0].module, nullptr);
    vkDestroyShaderModule(vk()->device, changed.stages[0].module, nullptr);
    g_memory_pools.destroy(&pool);
    return 0;
}
