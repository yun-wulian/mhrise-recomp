// auditrun fixture. The same shader and render target are reused as the NVN vertex format changes.
// VERTEX_STATE uses vertex_fetch_loc3.vert.spv (vertex_fetch.vert with -DFETCH_LOCATION=3).
// VERTEX_OVERLAY also uses particle_storage.vert.spv and its -DWRITE_ALIAS variant, particle_alias.vert.spv.
// VERTEX_UNIFORMS=1 uses texture_views.vert.spv, vertex_overlay.comp.spv, uniform_snapshots.frag.spv and its
// -DSHORT_PREFIX variant uniform_prefix.frag.spv. Use VERTEX_UNIFORMS=shared with the no_split_tables switch.
#include "nnsdk/nvn/commands.h"
#include "nnsdk/watch.h"
#include <array>
#include <bit>
#include <chrono>
#include <cstdio>
#include <fstream>

using namespace nvn;
extern "C" {
int nvnMemoryPoolInitialize(void*, const void*);
void nvnMemoryPoolFinalize(void*);
uint64_t nvnMemoryPoolGetBufferAddress(const void*);
struct TestMapping {
    const void* physical_pool;
    int64_t physical_offset, virtual_offset;
    uint64_t size;
    int32_t storage_class, pad;
};
int nvnMemoryPoolMapVirtual(void*, int, const TestMapping*);
void nvnMemoryPoolFlushMappedRange(const void*, int64_t, size_t);
int nvnBufferInitialize(void*, const void*);
void nvnBufferFinalize(void*);
void nvnBufferFlushMappedRange(const void*, int64_t, size_t);
void nvnTextureBuilderSetDefaults(TextureDesc*);
int nvnTextureInitialize(void*, const TextureDesc*);
void nvnTextureReadTexels(const void*, const TextureViewDesc*, const CopyRegion*, void*);
void nvnTextureWriteTexels(const void*, const TextureViewDesc*, const CopyRegion*, const void*);
}
namespace {
using Words = std::array<uint32_t, 4>;
bool add_stage(Program& p, bool vertex, const char* file, bool sampled = false, bool depth_only = false,
               unsigned input_location = 4) {
    std::ifstream f(file, std::ios::binary | std::ios::ate);
    const auto size = f.tellg();
    if (size <= 0 || size % 4) return false;
    auto& s = p.stages.emplace_back();
    s.shader.spirv.resize(size / 4);
    if (!f.seekg(0).read(reinterpret_cast<char*>(s.shader.spirv.data()), size)) return false;
    s.shader.stage = vertex ? nvnshader::Stage::Vertex : nvnshader::Stage::Fragment;
    s.shader.input_generics = vertex ? 1u << input_location : 1;
    s.shader.output_generics = vertex ? 1 : 0;
    s.shader.color_outputs = vertex || depth_only ? 0 : 1;
    if (sampled) {
        nvnshader::Resource r{};
        r.kind = nvnshader::Resource::Texture;
        r.texture_type = 2;
        r.cbuf_index = 2;
        r.cbuf_offset = 0x168;
        s.shader.resources.push_back(r);
    }
    s.spirv_id = spirv_identity(s.shader);
    s.tried = true;
    return create_shader_module(vk()->device, s.shader.spirv, &s.module) == VK_SUCCESS;
}
uint32_t bits(float value) { return std::bit_cast<uint32_t>(value); }
bool pan() {
    Program pre, paint;
    if (!add_stage(pre, true, "vertex_pan.vert.spv") || !add_stage(paint, true, "vertex_pan.vert.spv") ||
        !add_stage(pre, false, "vertex_pan_z.frag.spv", true, true) ||
        !add_stage(paint, false, "vertex_pan.frag.spv", true))
        return false;
    using Pixel = std::array<uint8_t, 4>;
    std::vector<uint8_t> storage(3 * 65536);
    int pool, handles[3];
    struct {
        void* device;
        void* data;
        size_t size;
        int flags;
    } mem{nullptr, storage.data(), storage.size(), 0};
    if (!nvnMemoryPoolInitialize(&pool, &mem)) return false;
    TextureDesc d;
    nvnTextureBuilderSetDefaults(&d);
    d.pool = &pool;
    d.format = 0x25;
    for (int i = 0; i < 3; ++i) {
        d.width = d.height = i == 0 ? 64 : 16;
        d.levels = i == 0 ? 3 : 1;
        d.offset = i * 65536;
        if (i == 2) d.format = 0x35;
        if (!nvnTextureInitialize(&handles[i], &d)) return false;
    }
    const Pixel colors[] = {{128, 32, 4, 255}, {21, 153, 77, 255}, {211, 172, 49, 255}};
    for (int level = 0; level < 3; ++level) {
        int side = 64 >> level;
        std::vector<Pixel> data(side * side, colors[level]);
        for (int i = 0; i < side * side; ++i)
            data[i][3] = (i % side / 2) & 1 ? 255 : 0;
        TextureViewDesc v{};
        v.flags = kViewLevels;
        v.base_level = level;
        v.levels = 1;
        CopyRegion all{0, 0, 0, side, side, 1};
        nvnTextureWriteTexels(&handles[0], &v, &all, data.data());
    }
    DescriptorPool images, samplers;
    images.textures.resize(2);
    images.register_texture(1, {g_textures.get(&handles[0]), {}});
    Sampler s{};
    s.desc.min_filter = 2;
    s.desc.wrap[0] = s.desc.wrap[1] = 1;
    s.desc.lod_max = 2;
    s.desc.max_anisotropy = 1;
    samplers.samplers.push_back(&s);
    cmd::SetRenderTargets z{}, rt{};
    z.depth = rt.depth = g_textures.get(&handles[2]);
    rt.count = 1;
    rt.colors[0] = g_textures.get(&handles[1]);
    DepthStencilState write{}, equal{};
    write.depth_test = write.depth_write = 1;
    write.depth_func = 7;
    equal.depth_test = 1;
    equal.depth_func = 3;
    const cmd::Draw tri{4, -1, 3, 0, 0, 0, 0, 1};
    unsigned bad = 0;
    for (unsigned level = 0; level < 3; ++level)
        for (unsigned phase = 0; phase < 16; ++phase) {
            const uint32_t data[] = {phase | (level << 8), phase | (level << 8), phase | (level << 8)};
            auto no_spill = [](size_t) -> void* { std::abort(); };
            VertexAttribState attrs[5]{};
            attrs[4].format = 0x27;
            VertexStreamState stream{4, 0};
            BufferRange vb{uintptr_t(data), sizeof data};
            CommandList list;
            list.commands = {list.store_indirect(z),
                             cmd::Viewport{0, 0, 0, 16, 16},
                             cmd::Scissor{0, 0, 0, 16, 16},
                             cmd::DepthRange{0, 1},
                             cmd::ClearDepthStencil{0, true, 0, 255},
                             write,
                             cmd::BindProgram{&pre, 3},
                             cmd::SetPools{&images, &samplers},
                             cmd::BindTexture{1, 0, 1, true},
                             PolygonState{0, 1, 2, 0},
                             ColorState{0, 0, 8, 0},
                             ChannelMaskState{15},
                             cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                             cmd::BindVertexStreams{{&stream, 1, no_spill}},
                             cmd::BindVertexBuffers{0, {&vb, 1, no_spill}},
                             tri,
                             list.store_indirect(rt),
                             cmd::ClearColor{0, {0, 0, 1, 1}, 15},
                             equal,
                             cmd::BindProgram{&paint, 3},
                             tri,
                             list.store_indirect(cmd::SetRenderTargets{})};
            execute({&list});
            wait_idle();
            std::array<Pixel, 256> pixels{};
            CopyRegion all{0, 0, 0, 16, 16, 1};
            nvnTextureReadTexels(&handles[1], nullptr, &all, pixels.data());
            for (unsigned i = 0; i < pixels.size(); ++i) {
                const Pixel want = ((i % 16 + phase) / 2) & 1 ? colors[level] : Pixel{0, 0, 255, 255};
                if (pixels[i] != want && ++bad <= 2)
                    printf("pan mismatch mip=%u phase=%u x=%u got %u %u %u %u\n", level, phase, i % 16, pixels[i][0],
                           pixels[i][1], pixels[i][2], pixels[i][3]);
            }
        }
    printf("panning cutout, depth prepass + EQUAL, 3 implicit mip levels: %u / %u mismatches\n", bad, 48 * 256);
    return bad == 0;
}
// For the read-only consumer, compile vertex_overlay.comp with -DREAD_REMAP as vertex_remap.comp.spv.
bool add_compute(Program& program, const char* path, std::initializer_list<nvnshader::Resource> resources) {
    auto& cs = program.stages.emplace_back();
    std::ifstream file(path, std::ios::binary | std::ios::ate);
    const auto size = file.tellg();
    if (size <= 0 || size % 4) return false;
    cs.shader.spirv.resize(size / 4);
    if (!file.seekg(0).read(reinterpret_cast<char*>(cs.shader.spirv.data()), size)) return false;
    cs.shader.stage = nvnshader::Stage::Compute;
    cs.shader.resources = resources;
    cs.tried = true;
    cs.spirv_id = spirv_identity(cs.shader);
    return create_shader_module(vk()->device, cs.shader.spirv, &cs.module) == VK_SUCCESS;
}

// CPU edits fields of an indirect record while the GPU owns its other fields.
// Use indirect_shadow.comp.spv and offsets from the 10 MiB Rise argument buffer.
bool indirect_shadow(Program& paint, const cmd::SetRenderTargets& target, void* texture) {
    Program producer;
    nvnshader::Resource output{nvnshader::Resource::StorageBuffer, 0, 0, 0x310, 0};
    output.is_written = true;
    if (!add_compute(producer, "indirect_shadow.comp.spv", {output})) return false;
    constexpr size_t bytes = 10u << 20, arg = 0x5035ac, count = 0x504cf4;
    alignas(16384) static uint32_t guest[bytes / 4]{};
    const bool remap = getenv("INDIRECT_REMAP") != nullptr;
    uintptr_t base = uintptr_t(guest);
    if (!remap && getenv("INDIRECT_HEAP")) {
        nnsdk::watch::init_heap(base, bytes);
        if (!nnsdk::watch::watchable(base, bytes)) return false;
    }
    int pool;
    struct { void* device; void* storage; size_t size; int flags; } builder{nullptr, guest, bytes, 0};
    if (remap) builder.flags = kPoolFlagVirtual;
    if (!nvnMemoryPoolInitialize(&pool, &builder)) return false;
    if (remap) base = nvnMemoryPoolGetBufferAddress(&pool);
    const bool indexed = getenv("INDIRECT_INDEXED") != nullptr;
    int index_pool;
    alignas(256) static uint32_t indices[64]{0, 1, 2};
    auto ib = builder;
    ib.flags = 0;
    ib.storage = indices;
    ib.size = sizeof indices;
    if (indexed && !nvnMemoryPoolInitialize(&index_pool, &ib)) return false;
    CommandList init;
    init.commands = {cmd::BindProgram{&producer, 32}, cmd::BindStorageBuffer{5, 0, {base, bytes}},
                     cmd::Dispatch{235, 1, 1}, cmd::Barrier{~0}};
    execute({&init});
    wait_idle();

    constexpr Words color{11, 22, 33, 44};
    const Words vertices[]{color, color, color};
    const BufferRange vb{uintptr_t(vertices), sizeof(vertices)};
    const VertexStreamState stream{sizeof(Words), 0};
    VertexAttribState attrs[5]{};
    attrs[4].format = 0x2f;
    auto no_spill = [](size_t) -> void* { std::abort(); };
    CommandList list;
    auto prepare = [&](unsigned draws) {
        list.commands = {list.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::Scissor{0, 0, 0, 16, 8},
                         cmd::ClearColor{0, {}, 15}, PolygonState{0, 1, 2, 0}, ColorState{0, 0, 8, 0},
                         ChannelMaskState{15}, cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                         cmd::BindVertexStreams{{&stream, 1, no_spill}}, cmd::BindVertexBuffers{0, {&vb, 1, no_spill}},
                         cmd::BindProgram{&paint, 3}};
        for (unsigned i = 0; i < draws; ++i) {
            cmd::Draw d{4, -1, 0, 0, 0, 0, 0, 1, base + arg + 256 * (i % 235)};
            if (indexed) {
                d.index_type = 2;
                d.index_address = uintptr_t(indices);
            }
            d.draw_count = base + count;
            d.stride = indexed ? 20 : 16;
            d.max_draws = 1;
            list.commands.emplace_back(d);
        }
        list.commands.emplace_back(list.store_indirect(cmd::SetRenderTargets{}));
    };
    if (const char* benchmark = getenv("INDIRECT_BENCH")) {
        prepare(650);
        if (strcmp(benchmark, "patch") == 0) {
            // Replay the observed patch sizes and offsets relative to the sparse samples.
            // Use a different sector so the benchmark draws remain identical.
            alignas(256) static uint8_t src[400]{};
            list.commands.insert(list.commands.begin(), {
                cmd::CopyBuffer{uintptr_t(src), base + 0x3035ac, 200},
                cmd::CopyBuffer{uintptr_t(src), base + 0x30779c, 400},
                cmd::CopyBuffer{uintptr_t(src), base + 0x302698, 80}});
        }
        for (int i = 0; i < 10; ++i) { execute({&list}); wait_idle(); }
        auto cpu_ns = [] {
            timespec t{};
            clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
            return t.tv_sec * 1'000'000'000LL + t.tv_nsec;
        };
        const auto start = std::chrono::steady_clock::now();
        const auto cpu = cpu_ns();
        for (int i = 0; i < 100; ++i) { execute({&list}); wait_idle(); }
        const double cpu_ms = (cpu_ns() - cpu) / 1e8;
        printf("indirect 650 draws: %.3f ms/submit cpu=%.3f\n",
               std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count() / 100,
               cpu_ms);
    }
    prepare(1);
    unsigned errors = 0;
    auto check = [&](bool lit) {
        execute({&list});
        wait_idle();
        const CopyRegion all{0, 0, 0, 16, 8, 1};
        std::array<Words, 128> pixels{};
        nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
        for (auto& pixel : pixels) errors += pixel != (lit ? color : Words{});
    };
    check(true);
    if (remap || getenv("INDIRECT_REUSE")) {
        // Only the old GPU copy has nonzero arguments and a draw count.
        if (remap) {
            // Remapping a neighbouring page of the same overlay must not
            // discard the draw arguments outside the replacement.
            const TestMapping other{nullptr, 0, 0x600000, 65536, 0, 0};
            if (!nvnMemoryPoolMapVirtual(&pool, 1, &other)) return false;
            check(true);
            const TestMapping zero{nullptr, 0, 0x500000, 65536, 0, 0};
            if (!nvnMemoryPoolMapVirtual(&pool, 1, &zero)) return false;
        } else {
            nvnMemoryPoolFinalize(&pool);
            if (!nvnMemoryPoolInitialize(&pool, &builder)) return false;
        }
        check(false);
        execute({&init});
        wait_idle();
        check(true);
        if (indexed) nvnMemoryPoolFinalize(&index_pool);
        nvnMemoryPoolFinalize(&pool);
        printf("indirect pool %s: %u/%u incorrect pixels\n", remap ? "remap" : "reuse", errors, remap ? 512u : 384u);
        return errors == 0;
    }
    guest[arg / 4] = 1;  // one vertex cannot draw a triangle
    check(false);
    guest[arg / 4] = 3;
    check(true);         // instanceCount still comes from the GPU
    guest[count / 4] = 1;
    check(true);
    guest[count / 4] = 0;
    check(false);
    if (indexed) nvnMemoryPoolFinalize(&index_pool);
    nvnMemoryPoolFinalize(&pool);
    printf("indirect guest edits: %u/640 incorrect pixels\n", errors);
    return errors == 0;
}

// Both producers leave different parts of one index window current. The indirect args and
// count live on the GPU. A known count (direct draw) provides the same triangle as a control.
bool indirect_indices(Program& paint, const cmd::SetRenderTargets& target, void* texture, Program& copy,
                      uint32_t* pool, size_t pool_bytes, uint32_t prefix) {
    constexpr uint32_t first = 62, cut = 64, end = 65;
    uint32_t pool_key;
    struct { void* device; void* storage; size_t size; int flags; } builder{nullptr, pool, pool_bytes, 0};
    if (pool_bytes && !nvnMemoryPoolInitialize(&pool_key, &builder)) return false;
    alignas(256) std::array<uint32_t, end> original{};
    original[first + 1] = 1;
    original[first + 2] = 2;
    alignas(256) uint32_t args[] = {3, 1, 0, 0, 0};
    alignas(256) uint32_t gpu_args[5]{}, gpu_count{};
    constexpr Words color{11, 22, 33, 44};
    const Words vertices[]{color, color, color};
    const BufferRange vb{uintptr_t(vertices), sizeof(vertices)};
    const VertexStreamState stream{sizeof(Words), 0};
    VertexAttribState attrs[5]{};
    attrs[4].format = 0x2f;
    auto no_spill = [](size_t) -> void* { std::abort(); };
    CommandList list;
    auto write = [&](const uint32_t* from, uint32_t* to, unsigned words) {
        list.commands.emplace_back(cmd::BindProgram{&copy, 32});
        list.commands.emplace_back(cmd::BindStorageBuffer{5, 0, {uintptr_t(from), words * sizeof(uint32_t)}});
        list.commands.emplace_back(cmd::BindStorageBuffer{5, 1, {uintptr_t(to), words * sizeof(uint32_t)}});
        list.commands.emplace_back(cmd::Dispatch{int(words), 1, 1});
        list.commands.emplace_back(cmd::Barrier{~0});
    };
    write(args, gpu_args, 5);
    // The remap compute copies 22-bit values. NVN patches the full-width firstIndex
    // after that GPU write, including the test whose index data starts past 24 MiB.
    list.commands.emplace_back(cmd::ClearBuffer{uintptr_t(gpu_args + 2), sizeof(uint32_t), prefix + first});
    write(args + 1, &gpu_count, 1);
    list.commands.emplace_back(list.store_indirect(target));
    list.commands.emplace_back(cmd::Viewport{0, 0, 0, 16, 8});
    list.commands.emplace_back(cmd::Scissor{0, 0, 0, 16, 8});
    list.commands.emplace_back(cmd::ClearColor{0, {}, 15});
    list.commands.emplace_back(PolygonState{0, 1, 2, 0});
    list.commands.emplace_back(ColorState{0, 0, 8, 0});
    list.commands.emplace_back(ChannelMaskState{15});
    list.commands.emplace_back(cmd::BindVertexAttribs{{attrs, 5, no_spill}});
    list.commands.emplace_back(cmd::BindVertexStreams{{&stream, 1, no_spill}});
    list.commands.emplace_back(cmd::BindVertexBuffers{0, {&vb, 1, no_spill}});
    for (unsigned column = 0; column < 6; ++column) {
        // Use different windows so an earlier draw cannot supply the missing indices.
        auto* indices = pool + column * 256 + prefix;
        std::copy(original.begin(), original.end(), indices);
        const unsigned start = column % 2 ? cut : 0, stop = column % 2 ? end : cut;
        std::fill(indices + start, indices + stop, 0u);
        write(original.data() + start, indices + start, stop - start);
        cmd::Draw d{4, 2, 3, 0, uintptr_t(indices + first), 0, 0, 1};
        if (column >= 2) {
            d.index_address = uintptr_t(indices - prefix);
            d.count = 0;
            d.indirect = uintptr_t(gpu_args);
        }
        if (column >= 4) { d.draw_count = uintptr_t(&gpu_count); d.max_draws = 1; d.stride = 20; }
        auto draw_column = [&](unsigned x) {
            list.commands.emplace_back(cmd::BindProgram{&paint, 3});
            list.commands.emplace_back(cmd::Scissor{0, int(x), 0, 1, 8});
            list.commands.emplace_back(d);
        };
        draw_column(column);
        if (column == 5) {
            write(args + 3, &gpu_count, 1);  // zero active draws
            draw_column(6);
            write(args + 1, &gpu_count, 1);  // restore one active draw
            draw_column(7);
            // This word is guest-owned, adjacent to an index written by the GPU.
            list.commands.emplace_back(cmd::ClearBuffer{uintptr_t(indices + first + 1), 4, 0});
            draw_column(8);  // degenerate triangle
            list.commands.emplace_back(cmd::ClearBuffer{uintptr_t(indices + first + 1), 4, 1});
            draw_column(9);
        }
    }
    list.commands.emplace_back(list.store_indirect(cmd::SetRenderTargets{}));
    execute({&list});
    wait_idle();
    const CopyRegion all{0, 0, 0, 16, 8, 1};
    std::array<Words, 128> pixels{};
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    if (pool_bytes) nvnMemoryPoolFinalize(&pool_key);
    unsigned errors = 0;
    for (unsigned i = 0; i < pixels.size(); ++i)
        errors += pixels[i] != (i % 16 < 6 || i % 16 == 7 || i % 16 == 9 ? color : Words{});
    printf("partial GPU index writes, pool %zu bytes, firstIndex %u: %u incorrect pixels\n",
           pool_bytes, prefix + first, errors);
    return errors == 0;
}

bool flushed_remap(Program& reader) {
    constexpr size_t words = 1163, prefix = 64, tail = words - prefix, guard = 4;
    alignas(256) static std::array<uint32_t, prefix + words + guard> storage{};
    alignas(256) static std::array<uint32_t, tail + guard> previous{};
    alignas(256) static std::array<uint32_t, words + guard> resolved{}, readback{};
    auto* table = storage.data() + prefix;
    for (size_t i = 0; i < words; ++i) table[i] = uint32_t(i);
    for (size_t i = 0; i < previous.size(); ++i) previous[i] = uint32_t(12000 + i);
    std::array<uint32_t, words> expected_table;
    std::copy_n(table, words, expected_table.begin());
    int pool, buffer;
    struct { void* device; void* data; size_t size; int flags; } mem{nullptr, storage.data(), sizeof(storage), 0};
    struct { void* device; void* pool; int64_t offset; size_t size; } view{nullptr, &pool, prefix * 4, words * 4};
    if (!nvnMemoryPoolInitialize(&pool, &mem)) return false;
    if (!nvnBufferInitialize(&buffer, &view)) {
        nvnMemoryPoolFinalize(&pool);
        return false;
    }
    auto copy_words = [&](const uint32_t* src, uint32_t* dst, size_t count) {
        CommandList list;
        list.commands = {cmd::BindProgram{&reader, 32}, cmd::BindStorageBuffer{5, 0, {uintptr_t(src), count * 4}},
                         cmd::BindStorageBuffer{5, 1, {uintptr_t(dst), count * 4}}, cmd::Dispatch{int(count), 1, 1},
                         cmd::Barrier{~0}};
        execute({&list});
        wait_idle();
    };
    unsigned errors = 0;
    for (bool through_buffer : {true, false}) {
        // The CPU re-publishes the same table after the GPU has used these bytes for
        // another purpose. The four words beyond the flush still belong to the GPU.
        copy_words(previous.data(), table + prefix, tail + guard);
        if (through_buffer) nvnBufferFlushMappedRange(&buffer, prefix * 4, tail * 4);
        else nvnMemoryPoolFlushMappedRange(&pool, prefix * 4, (words + guard) * 4);
        copy_words(table, resolved.data(), resolved.size());
        CommandList copy, fence;
        copy.commands.emplace_back(cmd::CopyBuffer{uintptr_t(resolved.data()), uintptr_t(readback.data()), sizeof(readback)});
        execute({&copy});
        execute({&fence});  // stage the asynchronous GPU-copy readback
        wait_idle();
        for (size_t i = 0; i < readback.size(); ++i) {
            const uint32_t expected = i < words ? expected_table[i] : through_buffer ? previous[i - prefix] : 0;
            errors += readback[i] != (expected & 0x3fffffu);
        }
    }
    nvnBufferFinalize(&buffer);
    nvnMemoryPoolFinalize(&pool);
    printf("republished remap and adjacent GPU words: %u incorrect\n", errors);
    return errors == 0;
}

bool uniform_snapshots(const cmd::SetRenderTargets& target, void* texture, bool split) {
    using R = nvnshader::Resource;
    alignas(256) Words constants{}, guest{};
    alignas(256) uint32_t driver_storage[16]{};
    Program programs[2], writer;
    for (int short_prefix = 0; short_prefix < 2; ++short_prefix) {
        auto& p = programs[short_prefix];
        if (!add_stage(p, true, "texture_views.vert.spv") ||
            !add_stage(p, false, short_prefix ? "uniform_prefix.frag.spv" : "uniform_snapshots.frag.spv")) return false;
        auto& vs = p.stages[0];
        vs.shader.input_generics = vs.shader.output_generics = 0;
        vs.spirv_id = spirv_identity(vs.shader);
        auto& fs = p.stages[1];
        fs.shader.input_generics = 0;
        fs.constants = uintptr_t(&constants);
        fs.constants_size = sizeof(constants);
        const uint32_t sizes[] = {288, 16, short_prefix ? 416u : 1792u, 16};
        for (uint32_t bank = 0; bank < std::size(sizes); ++bank) {
            fs.shader.resources.push_back({R::UniformBuffer, bank, bank, 0, 0});
            fs.shader.constant_buffer_used[bank] = sizes[bank];
        }
        fs.spirv_id = spirv_identity(fs.shader);
    }
    R output{R::StorageBuffer, 0, 0, 0x310, 0};
    output.is_written = true;
    if (!add_compute(writer, "vertex_overlay.comp.spv", {output})) return false;

    uint32_t c1 = 101, c3 = 102, tex = 23, sampler = 31, low = 7, low_sampler = 11;
    uint32_t storage_size = 32;
    const uint32_t updated_constant = 201, updated_guest = 301;
    const BufferRange uniform{uintptr_t(&guest), sizeof(guest)};
    CommandList list;
    auto& commands = list.commands;
    commands = {list.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::ClearColor{0, {}, 15},
                PolygonState{0, 1, 2, 0}, ColorState{0, 0, 8, 0}, ChannelMaskState{15},
                cmd::BindUniformBuffers{1, 0, {&uniform, 1, [&](size_t n) { return list.spill(n); }}},
                cmd::ClearBuffer{uintptr_t(&constants), sizeof(constants), c1},
                cmd::ClearBuffer{uintptr_t(&guest), sizeof(guest), c3}};
    std::array<Words, 128> expected{};
    for (int i = 0; i < 8; ++i) {
        switch (i) {
        case 1: sampler = 47; break;
        case 2: tex = 29; break;
        case 3: low = 13; low_sampler = 19; break;
        case 4:
            storage_size = sizeof(driver_storage);
            c1 = updated_constant;
            commands.emplace_back(cmd::UpdateBuffer{uintptr_t(&constants), 4, &updated_constant});
            break;
        case 5:
            c3 = updated_guest;
            commands.emplace_back(cmd::UpdateBuffer{uintptr_t(&guest), 4, &updated_guest});
            break;
        case 6:
            c3 = 401;
            commands.emplace_back(cmd::ClearBuffer{uintptr_t(&guest), sizeof(guest), c3});
            break;
        case 7:
            commands.emplace_back(cmd::BindProgram{&writer, 32});
            commands.emplace_back(cmd::BindStorageBuffer{5, 0, uniform});
            commands.emplace_back(cmd::Dispatch{1, 1, 1});
            commands.emplace_back(cmd::Barrier{~0});
            c3 ^= 0x13579bdfu; // vertex_overlay.comp takes ownership of the previously copied UBO
            break;
        }
        const bool short_prefix = i == 2 || i == 3 || i == 6;
        const int x = 4 * (i % 4), y = 4 * (i / 4);
        commands.emplace_back(cmd::BindStorageBuffer{0, 0, {uintptr_t(driver_storage), storage_size}});
        commands.emplace_back(cmd::BindTexture{1, 0, tex, false});
        commands.emplace_back(cmd::BindSampler{1, 0, sampler});
        commands.emplace_back(cmd::BindTexture{1, 0, uint64_t(low) | (uint64_t(low_sampler) << 32), true});
        commands.emplace_back(cmd::BindProgram{&programs[short_prefix], 3});
        commands.emplace_back(cmd::Scissor{0, x, y, 4, 4});
        commands.emplace_back(cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1});
        const uint32_t high = split ? tex : low;
        const uint32_t handles[] = {split ? low | (low_sampler << 20) : 0u, high, short_prefix ? high : sampler, 0};
        for (int row = y; row < y + 4; ++row)
            for (int k = 0; k < 4; ++k) expected[row * 16 + x + k] = {storage_size, c1, handles[k], c3};
    }
    commands.emplace_back(list.store_indirect(cmd::SetRenderTargets{}));
    execute({&list});
    wait_idle();
    std::array<Words, 128> pixels{};
    const CopyRegion region{0, 0, 0, 16, 8, 1};
    nvnTextureReadTexels(texture, nullptr, &region, pixels.data());
    unsigned bad = 0;
    for (size_t i = 0; i < pixels.size(); ++i) {
        if (pixels[i] == expected[i]) continue;
        if (!bad) {
            const auto& e = expected[i];
            const auto& p = pixels[i];
            printf("uniform pixel (%zu,%zu): expected %u/%u/%u/%u, read %u/%u/%u/%u\n",
                   i % 16, i / 16, e[0], e[1], e[2], e[3], p[0], p[1], p[2], p[3]);
        }
        ++bad;
    }
    printf("uniform snapshots (split=%d): %u/128 pixels incorrect\n", split, bad);
    return bad == 0;
}

bool particle_storage_windows(Program& writer, const cmd::SetRenderTargets& target, void* texture) {
    auto program = [](Program& p, const char* vertex, bool writable) {
        if (!add_stage(p, true, vertex) || !add_stage(p, false, "vertex_fetch.frag.spv")) return false;
        auto& vs = p.stages.front();
        vs.shader.input_generics = 0;
        vs.shader.resources.push_back({nvnshader::Resource::StorageBuffer, 0, 0, 0x110, 0});
        if (writable) {
            vs.shader.resources.push_back({nvnshader::Resource::StorageBuffer, 1, 0, 0x120, 0});
            vs.shader.resources.back().is_written = true;
        }
        vs.spirv_id = spirv_identity(vs.shader);
        return true;
    };
    Program paint, alias;
    if (!program(paint, "particle_storage.vert.spv", false) || !program(alias, "particle_alias.vert.spv", true)) return false;

    // Frame 121827: a 5120-byte binding contains a 1120-byte particle slice and a separate update near the end.
    constexpr size_t slice = 0xd00, update = 0x1200;
    alignas(256) static std::array<Words, 352> ring{};
    const uint64_t base = reinterpret_cast<uintptr_t>(ring.data());
    constexpr uint32_t gpu = 0x13579bdfu, upload = 0xabcdef12u, command = 0x1234fedcu;
    CommandList init;
    init.commands = {cmd::BindProgram{&writer, 32}, cmd::BindStorageBuffer{5, 0, {base + slice, 1120}},
                     cmd::Dispatch{1120 / 4, 1, 1}, cmd::Barrier{~0}};
    auto draw = [&](CommandList& list, BufferRange storage, int record, int x) {
        list.commands.emplace_back(cmd::BindStorageBuffer{0, 0, storage});
        list.commands.emplace_back(cmd::Scissor{0, x, 0, 4, 8});
        list.commands.emplace_back(cmd::Draw{4, -1, 3, 0, 0, 0, record, 1});
    };
    CommandList before;
    before.commands = {before.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::ClearColor{0, {}, 15},
                       PolygonState{0, 1, 2, 0}, ColorState{0, 0, 8, 0}, ChannelMaskState{15},
                       cmd::BindProgram{&paint, 3}};
    draw(before, {base, 5120}, slice / sizeof(Words), 0);
    before.commands.emplace_back(before.store_indirect(cmd::SetRenderTargets{}));
    execute({&init, &before});
    wait_idle();

    ring[update / sizeof(Words)].fill(upload);
    CommandList after;
    after.commands = {cmd::ClearBuffer{base + update + sizeof(Words), 896 - sizeof(Words), 0}, after.store_indirect(target)};
    draw(after, {base + slice, 1120}, 0, 4);
    draw(after, {base, 5120}, update / sizeof(Words), 8);
    after.commands.emplace_back(cmd::ClearBuffer{base + update + sizeof(Words), sizeof(Words), command});
    draw(after, {base, 5120}, update / sizeof(Words) + 1, 12);
    after.commands.emplace_back(after.store_indirect(cmd::SetRenderTargets{}));
    execute({&after});
    wait_idle();
    std::array<Words, 128> pixels{};
    const CopyRegion all{0, 0, 0, 16, 8, 1};
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned bad[4]{};
    const uint32_t expected[] = {gpu, gpu, upload, command};
    for (size_t i = 0; i < pixels.size(); ++i) {
        const size_t band = i % 16 / 4;
        bad[band] += std::count(pixels[i].begin(), pixels[i].end(), expected[band]) != 4;
    }
    printf("particle SSBO pixels incorrect (first GPU, later GPU, CPU store, command): %u %u %u %u / 32 each\n",
           bad[0], bad[1], bad[2], bad[3]);
    // Reusing a mixed read across draws is safe only while the GPU slice is also unchanged.
    CommandList refresh;
    refresh.commands = {refresh.store_indirect(target)};
    draw(refresh, {base, 5120}, slice / sizeof(Words), 0);
    refresh.commands.insert(refresh.commands.end(), init.commands.begin(), init.commands.end());
    refresh.commands.emplace_back(cmd::BindProgram{&paint, 3});
    draw(refresh, {base, 5120}, slice / sizeof(Words), 4);
    refresh.commands.emplace_back(refresh.store_indirect(cmd::SetRenderTargets{}));
    execute({&refresh});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned refresh_bad = 0;
    for (size_t i = 0; i < pixels.size(); ++i) {
        const size_t x = i % 16;
        if (x < 8) refresh_bad += std::count(pixels[i].begin(), pixels[i].end(), x < 4 ? gpu : 0u) != 4;
    }
    printf("particle SSBO before/after GPU rewrite: %u/64 pixels incorrect\n", refresh_bad);

    CommandList shared;
    shared.commands = {shared.store_indirect(target), cmd::BindProgram{&alias, 3}, cmd::BindStorageBuffer{0, 1, {base + slice, 1120}}};
    draw(shared, {base, 5120}, slice / sizeof(Words), 0);
    shared.commands.emplace_back(shared.store_indirect(cmd::SetRenderTargets{}));
    execute({&init, &shared});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned alias_bad = 0;
    for (size_t i = 0; i < pixels.size(); ++i)
        if (i % 16 < 4) alias_bad += std::count(pixels[i].begin(), pixels[i].end(), 0xdeadbeefu) != 4;
    printf("in-draw writable SSBO alias: %u/32 pixels incorrect\n", alias_bad);
    return !bad[0] && !bad[1] && !bad[2] && !bad[3] && !refresh_bad && !alias_bad;
}

bool overlay_windows(Program& paint, const cmd::SetRenderTargets& target, void* texture) {
    Program writer, reader;
    nvnshader::Resource storage{nvnshader::Resource::StorageBuffer, 0, 0, 0x310, 0};
    storage.is_written = true;
    if (!add_compute(writer, "vertex_overlay.comp.spv", {storage})) return false;
    nvnshader::Resource output{nvnshader::Resource::StorageBuffer, 1, 0, 0x320, 0};
    output.is_written = true;
    storage.is_written = false;
    if (!add_compute(reader, "vertex_remap.comp.spv", {storage, output})) return false;

    constexpr unsigned stride = 256;
    alignas(256) std::array<uint8_t, 4096> ring{};
    std::array<Words, 16> original{};
    for (unsigned i = 0; i < original.size(); ++i) {
        original[i] = {i + 11, i + 23, i + 37, i + 51};
        memcpy(ring.data() + i * stride, original[i].data(), sizeof(Words));
    }
    const uint64_t base = reinterpret_cast<uintptr_t>(ring.data());
    const uint16_t indices[][3] = {{0, 1, 2}, {1, 2, 0}, {2, 0, 1}};
    const size_t span = 2 * stride + sizeof(Words);
    auto no_spill = [](size_t) -> void* { std::abort(); };
    VertexAttribState attrs[5]{};
    attrs[4].format = 0x2f;
    CommandList list;
    list.commands = {list.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::Scissor{0, 0, 0, 16, 8},
                     cmd::ClearColor{0, {}, 15}, PolygonState{0, 1, 2, 0}, ColorState{0, 0, 8, 0},
                     ChannelMaskState{15}, cmd::BindVertexAttribs{{attrs, 5, no_spill}}};
    std::vector<Words> expected;
    auto draw = [&](unsigned row, unsigned v, bool tight, bool instanced, bool updated) {
        const BufferRange vb{tight ? base + row * stride : base, tight ? span : ring.size()};
        const VertexStreamState stream{stride, unsigned(instanced)};
        list.commands.emplace_back(cmd::BindProgram{&paint, 3});
        list.commands.emplace_back(cmd::BindVertexStreams{{&stream, 1, no_spill}});
        list.commands.emplace_back(cmd::BindVertexBuffers{0, {&vb, 1, no_spill}});
        list.commands.emplace_back(cmd::Scissor{0, int(expected.size()), 0, 1, 8});
        list.commands.emplace_back(cmd::Draw{4, 1, 3, 0, reinterpret_cast<uintptr_t>(indices[v]),
                                            tight || instanced ? 0 : int(row), instanced ? int(row + v) : 0, 1});
        Words value = original[row + v];
        if (updated) for (auto& word : value) word ^= 0x13579bdfu;
        expected.push_back(value);
    };
    draw(2, 0, false, false, false);  // prime the CPU vertex cache
    list.commands.emplace_back(cmd::BindProgram{&writer, 32});
    auto update = [&](unsigned row, unsigned bytes) {
        list.commands.emplace_back(cmd::BindStorageBuffer{5, 0, {base + row * stride, bytes}});
        list.commands.emplace_back(cmd::Dispatch{int(bytes / 4), 1, 1});
    };
    update(2, span);
    update(8, sizeof(Words));
    update(10, sizeof(Words));
    list.commands.emplace_back(cmd::Barrier{~0});
    for (unsigned i = 0; i < 3; ++i) {
        draw(2, i, true, false, true);
        draw(2, i, false, false, true);
        draw(8, i, false, false, i != 1);
        draw(8, i, false, true, i != 1);
    }
    list.commands.emplace_back(list.store_indirect(cmd::SetRenderTargets{}));
    execute({&list});
    wait_idle();
    const CopyRegion all{0, 0, 0, 16, 8, 1};
    std::array<Words, 128> pixels{};
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned bad = 0;
    for (size_t x = 0; x < expected.size(); ++x)
        for (unsigned y = 0; y < 8; ++y) bad += pixels[y * 16 + x] != expected[x];
    printf("GPU vertex windows: %u/%zu pixels incorrect\n", bad, 8 * expected.size());

    // A compute buffer can be reused for a smaller set of particles while the CPU updates its tail.
    alignas(256) std::array<uint32_t, 1408> particles{};
    const uint64_t address = reinterpret_cast<uintptr_t>(particles.data());
    const cmd::BindStorageBuffer part{5, 0, {address, 5120}};
    CommandList initialize;
    initialize.commands = {cmd::BindProgram{&writer, 32},
                           cmd::BindStorageBuffer{5, 0, {address, sizeof(particles)}},
                           cmd::Dispatch{1408, 1, 1}, cmd::Barrier{~0},
                           part, cmd::Dispatch{1, 1, 1}, cmd::Barrier{~0}};
    execute({&initialize});
    wait_idle();
    particles[1280] = 1;
    const BufferRange vertices{address + 256, 3 * sizeof(Words)};
    const VertexStreamState stream{sizeof(Words), 0};
    CommandList sample;
    sample.commands = {cmd::BindProgram{&writer, 32}, part, cmd::Dispatch{1, 1, 1}, cmd::Barrier{~0},
                       sample.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::Scissor{0, 0, 0, 16, 8},
                       cmd::BindProgram{&paint, 3}, cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                       cmd::BindVertexStreams{{&stream, 1, no_spill}},
                       cmd::BindVertexBuffers{0, {&vertices, 1, no_spill}},
                       cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1}, sample.store_indirect(cmd::SetRenderTargets{})};
    execute({&sample});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    Words gpu_value;
    gpu_value.fill(0x13579bdfu);
    const auto mismatches = pixels.size() - std::count(pixels.begin(), pixels.end(), gpu_value);
    printf("compute subrange after neighbouring CPU write: %zu/%zu pixels incorrect\n", mismatches, pixels.size());
    bad += mismatches;

    // A remap upload starts inside a GPU-written region and extends into guest memory.
    // Reading it must not turn the guest-owned tail into part of the source overlay.
    alignas(256) std::array<uint32_t, 1163 + 64> upload;
    alignas(256) std::array<uint32_t, 1163> remap{};
    for (unsigned i = 0; i < upload.size(); ++i) upload[i] = i;
    const uint64_t upload_addr = reinterpret_cast<uintptr_t>(upload.data());
    const uint64_t remap_addr = reinterpret_cast<uintptr_t>(remap.data());
    CommandList produce, transfer;
    produce.commands = {cmd::BindProgram{&writer, 32}, cmd::BindStorageBuffer{5, 0, {upload_addr, 512}},
                        cmd::Dispatch{128, 1, 1}, cmd::Barrier{~0}};
    transfer.commands = {cmd::CopyBuffer{upload_addr + 256, remap_addr, sizeof(remap)}, transfer.store_indirect(target),
                         cmd::Viewport{0, 0, 0, 16, 8}, cmd::Scissor{0, 0, 0, 8, 8},
                         cmd::BindProgram{&paint, 3}, cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                         cmd::BindVertexStreams{{&stream, 1, no_spill}}};
    for (unsigned half = 0; half < 2; ++half) {
        const BufferRange chunk{remap_addr + half * 256, 3 * sizeof(Words)};
        transfer.commands.emplace_back(cmd::Scissor{0, int(half * 8), 0, 8, 8});
        transfer.commands.emplace_back(cmd::BindVertexBuffers{0, {&chunk, 1, no_spill}});
        transfer.commands.emplace_back(cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1});
    }
    transfer.commands.emplace_back(transfer.store_indirect(cmd::SetRenderTargets{}));
    execute({&produce, &transfer});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned copy_errors = 0;
    for (unsigned i = 0; i < pixels.size(); ++i) {
        const bool gpu = i % 16 < 8;
        for (unsigned c = 0; c < 4; ++c)
            copy_errors += pixels[i][c] != (((gpu ? 64u : 128u) + c) ^ (gpu ? 0x13579bdfu : 0u));
    }
    printf("mixed-source remap copy: %u incorrect channels\n", copy_errors);
    bad += copy_errors;

    // A later upload uses the same GPU-produced prefix, with new indices in the CPU tail.
    // Merging the source on the first copy made a CPU tail update discard that prefix.
    upload[128] = 37;
    execute({&transfer});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned repeat_bad = 0;
    for (unsigned i = 0; i < pixels.size(); ++i)
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned word = i % 16 < 8 ? ((64u + c) ^ 0x13579bdfu) : upload[128 + c];
            repeat_bad += pixels[i][c] != word;
        }
    printf("remap re-upload after CPU tail update: %u incorrect channels\n", repeat_bad);
    bad += repeat_bad;

    // Repeat through a read-only compute descriptor without copying the table first.
    // The second dispatch must see a CPU tail update and the original GPU prefix together.
    CommandList consume;
    consume.commands = {cmd::BindProgram{&reader, 32},
                        cmd::BindStorageBuffer{5, 0, {upload_addr + 256, sizeof(remap)}},
                        cmd::BindStorageBuffer{5, 1, {remap_addr, sizeof(remap)}},
                        cmd::Dispatch{int(remap.size()), 1, 1}, cmd::Barrier{~0}};
    consume.commands.insert(consume.commands.end(), transfer.commands.begin() + 1, transfer.commands.end());
    // Reinitialize both owners so the compute case does not inherit the copy case's result.
    for (unsigned i = 0; i < 128; ++i) upload[i] = 0x800000u + i;
    execute({&produce, &consume});
    wait_idle();
    upload[128] = 41;
    execute({&consume});
    wait_idle();
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned compute_bad = 0;
    for (unsigned i = 0; i < pixels.size(); ++i)
        for (unsigned c = 0; c < 4; ++c) {
            const unsigned word = i % 16 < 8 ? (upload[64 + c] ^ 0x13579bdfu) : upload[128 + c];
            compute_bad += pixels[i][c] != (word & 0x3fffffu);
        }
    printf("read-only remap after CPU tail update: %u incorrect channels\n", compute_bad);
    bad += compute_bad;

    // The destination overlay needs 256 bytes of headroom. Exercise a legal upload
    // that fits in one read snapshot but is too large for that destination slot.
    constexpr size_t large_words = ((16u << 20) - 128) / sizeof(uint32_t);
    std::vector<uint32_t> large_src(large_words + 128, 123), large_dst(large_words);
    const auto large_base = (reinterpret_cast<uintptr_t>(large_src.data()) + 255) & ~uintptr_t{255};
    CommandList large;
    large.commands = {cmd::BindProgram{&writer, 32}, cmd::BindStorageBuffer{5, 0, {large_base, 512}},
                      cmd::Dispatch{128, 1, 1}, cmd::Barrier{~0},
                      cmd::CopyBuffer{large_base + 256, reinterpret_cast<uintptr_t>(large_dst.data()),
                                      large_words * sizeof(uint32_t)}};
    execute({&large});
    wait_idle();
    unsigned large_bad = 0;
    for (size_t i = 0; i < large_dst.size(); ++i)
        large_bad += large_dst[i] != (i < 64 ? (123u ^ 0x13579bdfu) : 123u);
    printf("large mixed-source copy: %u incorrect words\n", large_bad);
    bad += large_bad;
    // Four GPU-driven draws share this bounded pool. Their combined windows exceed
    // a staging chunk and each draw observes a different mix of guest and GPU bytes.
    alignas(256) static std::array<uint32_t, (6 << 20) / 4> small{};
    alignas(256) static std::array<uint32_t, (26 << 20) / 4> large_index_pool{};
    alignas(256) static std::array<uint32_t, 2048> raw{};
    return particle_storage_windows(writer, target, texture) && flushed_remap(reader) &&
           indirect_indices(paint, target, texture, reader, small.data(), sizeof(small), 0) &&
           indirect_indices(paint, target, texture, reader, large_index_pool.data(), sizeof(large_index_pool), (25 << 20) / 4) &&
           indirect_indices(paint, target, texture, reader, raw.data(), 0, 0) && bad == 0;
}
bool vertex_state(Program& p, const cmd::SetRenderTargets& target, void* texture) {
    Program alternate;
    if (!add_stage(alternate, true, "vertex_fetch_loc3.vert.spv", false, false, 3) ||
        !add_stage(alternate, false, "vertex_fetch.frag.spv")) return false;
    auto no_spill = [](size_t) -> void* { std::abort(); };
    std::array<uint32_t, 32> a{}, b{};
    for (unsigned i = 0; i < a.size(); ++i) {
        a[i] = 0xff800500u | (1 + i);
        b[i] = 0xff800500u | (65 + i);
    }
    VertexAttribState attrs[5]{};
    attrs[3] = {0x27, 0, 8};
    attrs[4] = {0x27, 0, 0};
    VertexStreamState streams[] = {{16, 1}, {0, 0}};
    const BufferRange first[] = {{uintptr_t(a.data()), sizeof(a)}, {uintptr_t(a.data()), sizeof(a)}};
    CommandList list;
    list.commands = {list.store_indirect(target), cmd::Viewport{0, 0, 0, 16, 8}, cmd::Scissor{0, 0, 0, 16, 8},
                     cmd::ClearColor{0, {}, 15}, cmd::BindProgram{&p, 3},
                     cmd::BindVertexAttribs{{attrs, 5, no_spill}}, cmd::BindVertexStreams{{streams, 2, no_spill}},
                     cmd::BindVertexBuffers{0, {first, 2, no_spill}}};
    std::array<Words, 16> expected{};
    int column = 0;
    // Each stripe changes just one input to vertex fetch. Instance 1 makes the stride observable.
    auto stripe = [&](CommandList& commands, uint32_t red, bool signed_format = false) {
        commands.commands.emplace_back(cmd::Scissor{0, column, 0, 1, 8});
        commands.commands.emplace_back(cmd::Draw{4, -1, 3, 0, 0, 0, 1, 1});
        expected[column++] = {red, 5, signed_format ? 0xffffff80u : 128u, signed_format ? ~0u : 255u};
    };
    stripe(list, 5);
    BufferRange vb{uintptr_t(b.data()), sizeof(b)};
    list.commands.emplace_back(cmd::BindVertexBuffers{0, {&vb, 1, no_spill}});
    stripe(list, 69);
    vb = {uintptr_t(b.data() + 4), sizeof(b) - 16};
    list.commands.emplace_back(cmd::BindVertexBuffers{0, {&vb, 1, no_spill}});
    stripe(list, 73);
    attrs[4].offset = 4;
    list.commands.emplace_back(cmd::BindVertexAttribs{{attrs, 5, no_spill}});
    stripe(list, 74);
    streams[0].stride = 32;
    list.commands.emplace_back(cmd::BindVertexStreams{{streams, 2, no_spill}});
    stripe(list, 78);
    attrs[4].format = 0x28;
    list.commands.emplace_back(cmd::BindVertexAttribs{{attrs, 5, no_spill}});
    stripe(list, 78, true);
    list.commands.emplace_back(cmd::BindProgram{&alternate, 3});
    stripe(list, 79);
    list.commands.emplace_back(cmd::BindProgram{&p, 3});
    stripe(list, 78, true);
    attrs[4].stream = 1;
    list.commands.emplace_back(cmd::BindVertexAttribs{{attrs, 5, no_spill}});
    stripe(list, 2, true);
    list.commands.emplace_back(list.store_indirect(cmd::SetRenderTargets{}));
    execute({&list});
    CommandList resume;
    resume.commands.emplace_back(resume.store_indirect(target));
    stripe(resume, 2, true);  // same NVN bindings on a fresh Vulkan command buffer
    resume.commands.emplace_back(resume.store_indirect(cmd::SetRenderTargets{}));
    execute({&resume});
    wait_idle();
    const CopyRegion all{0, 0, 0, 16, 8, 1};
    std::array<Words, 128> pixels{};
    nvnTextureReadTexels(texture, nullptr, &all, pixels.data());
    unsigned errors = 0;
    for (int x = 0; x < 16; ++x) {
        unsigned bad = 0;
        for (int y = 0; y < 8; ++y) bad += pixels[y * 16 + x] != expected[x];
        if (bad) printf("vertex state column %d: %u/8 incorrect, red=%u expected=%u\n", x, bad, pixels[x][0], expected[x][0]);
        errors += bad;
    }
    printf("vertex state: %d stripes, 128 pixels checked\n", column);
    return errors == 0;
}
} // namespace
extern "C" int bench() {
    if (!vk()) return 1;
    if (getenv("VERTEX_PAN")) return pan() ? 0 : 6;
    Program p, reference;
    const char* uniforms = getenv("VERTEX_UNIFORMS");
    if (!uniforms && (!add_stage(p, true, "vertex_fetch.vert.spv") || !add_stage(p, false, "vertex_fetch.frag.spv") ||
        !add_stage(reference, true, "vertex_fetch_reference.vert.spv") ||
        !add_stage(reference, false, "vertex_fetch.frag.spv")))
        return 2;
    std::vector<uint8_t> storage(65536);
    int pool, key;
    struct {
        void* device;
        void* data;
        size_t size;
        int flags;
    } mem{nullptr, storage.data(), storage.size(), 0};
    if (!nvnMemoryPoolInitialize(&pool, &mem)) return 3;
    TextureDesc d;
    nvnTextureBuilderSetDefaults(&d);
    d.pool = &pool;
    d.width = 16;
    d.height = 8;
    d.format = 0x2f;
    if (!nvnTextureInitialize(&key, &d)) return 4;
    cmd::SetRenderTargets target{};
    target.count = 1;
    target.colors[0] = g_textures.get(&key);
    if (getenv("INDIRECT_SHADOW")) return indirect_shadow(p, target, &key) ? 0 : 9;
    if (uniforms) return uniform_snapshots(target, &key, strcmp(uniforms, "shared") != 0) ? 0 : 8;
    if (getenv("VERTEX_OVERLAY")) return overlay_windows(p, target, &key) ? 0 : 7;
    struct Case {
        uint8_t format;
        Words input, expected;
    };
    const Case cases[]{
        {0x27, {0xff800501}, {1, 5, 128, 255}},
        {0x28, {0xff800501}, {1, 5, 0xffffff80, 0xffffffff}},
        {0x55, {16777220}, {bits(16777220.f), 0, 0, bits(1)}},
        {0x56, {0xfffffff9}, {bits(-7), 0, 0, bits(1)}},
        {0x63, {0xff800501}, {bits(1), bits(5), bits(128), bits(255)}},
        {0x25, {0xff00ff00}, {0, bits(1), 0, bits(1)}},
        {0x29, {0x38003c00, 0xc0004000}, {bits(1), bits(.5f), bits(2), bits(-2)}},
        {0x03, {0x89}, {137, 0, 0, 1}},
        {0x2f, {0x7fc01234, 0x80000000, 0xffffffff, 0x01234567}, {0x7fc01234, 0x80000000, 0xffffffff, 0x01234567}},
        {0x27, {0x07050301}, {1, 3, 5, 7}},
    };
    unsigned errors = 0;
    auto no_spill = [](size_t) -> void* { std::abort(); };
    for (auto& c : cases) {
        std::array<Words, 3> vertices{c.input, c.input, c.input};
        VertexAttribState attrs[5]{};
        attrs[4].format = c.format;
        VertexStreamState stream{sizeof(Words), 0};
        BufferRange vb{uintptr_t(vertices.data()), sizeof(vertices)};
        CommandList list;
        list.commands = {list.store_indirect(target),
                         cmd::Viewport{0, 0, 0, 16, 8},
                         cmd::Scissor{0, 0, 0, 16, 8},
                         cmd::ClearColor{0, {}, 15},
                         cmd::BindProgram{&p, 3},
                         PolygonState{0, 1, 2, 0},
                         ColorState{0, 0, 8, 0},
                         ChannelMaskState{15},
                         cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                         cmd::BindVertexStreams{{&stream, 1, no_spill}},
                         cmd::BindVertexBuffers{0, {&vb, 1, no_spill}},
                         cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1},
                         list.store_indirect(cmd::SetRenderTargets{})};
        execute({&list});
        wait_idle();
        CopyRegion all{0, 0, 0, 16, 8, 1};
        std::array<Words, 128> pixels{};
        nvnTextureReadTexels(&key, nullptr, &all, pixels.data());
        const auto bad = pixels.size() - std::count(pixels.begin(), pixels.end(), c.expected);
        printf("vertex format %02x: %zu/%zu incorrect, got %08x %08x %08x %08x\n", c.format, bad, pixels.size(),
               pixels[0][0], pixels[0][1], pixels[0][2], pixels[0][3]);
        errors += bad;
        if (c.format == 0x55) {
            // 2^24+3 lies halfway between adjacent floats. Compare the specialized module
            // with an independent uint-input GLSL shader doing the specified conversion.
            for (auto& value : vertices)
                value[0] = 16777219u;
            execute({&list});
            wait_idle();
            nvnTextureReadTexels(&key, nullptr, &all, pixels.data());
            for (auto& command : list.commands)
                if (auto* bind = std::get_if<cmd::BindProgram>(&command)) bind->program = &reference;
            execute({&list});
            wait_idle();
            std::array<Words, 128> expected{};
            nvnTextureReadTexels(&key, nullptr, &all, expected.data());
            unsigned diff = 0;
            for (size_t i = 0; i < pixels.size(); ++i)
                diff += pixels[i] != expected[i] ||
                        (expected[i][0] != bits(16777218.f) && expected[i][0] != bits(16777220.f));
            printf("scaled tie: %u/%zu mismatches against typed GLSL, reference=%08x\n", diff, pixels.size(),
                   expected[0][0]);
            errors += diff;
        }
    }
    // Keep the shader and format fixed while changing only the declaration,
    // then only the bound storage. Instance 1 selects the second record.
    struct FetchCase { uint8_t stream; uint16_t offset; uint32_t stride, divisor; };
    const FetchCase layouts[] = {{0, 0, 16, 0}, {1, 4, 16, 0}, {1, 4, 32, 1}, {1, 4, 32, 1}, {0, 0, 16, 0}};
    std::array<std::array<uint8_t, 128>, 5> records{};
    for (unsigned i = 0; i < records.size(); ++i) {
        const auto layout = layouts[i];
        const uint32_t packed = 0xff030201u + i;
        records[i].fill(0xa5);
        for (unsigned v = layout.divisor ? 1 : 0; v < 3; ++v)
            memcpy(records[i].data() + v * layout.stride + layout.offset, &packed, sizeof packed);
        VertexAttribState attrs[5]{};
        attrs[4] = {0x27, layout.stream, layout.offset};
        VertexStreamState streams[2]{};
        streams[layout.stream] = {layout.stride, layout.divisor};
        BufferRange vb{uintptr_t(records[i].data()), records[i].size()};
        CommandList list;
        list.commands = {list.store_indirect(target), cmd::ClearColor{0, {}, 15}, cmd::BindProgram{&p, 3},
                         cmd::BindVertexAttribs{{attrs, 5, no_spill}},
                         cmd::BindVertexStreams{{streams, layout.stream + 1u, no_spill}},
                         cmd::BindVertexBuffers{layout.stream, {&vb, 1, no_spill}},
                         cmd::Draw{4, -1, 3, 0, 0, 0, 1, 1}, list.store_indirect(cmd::SetRenderTargets{})};
        execute({&list});
        wait_idle();
        CopyRegion all{0, 0, 0, 16, 8, 1};
        std::array<Words, 128> pixels{};
        nvnTextureReadTexels(&key, nullptr, &all, pixels.data());
        const Words expected{1 + i, 2, 3, 255};
        const auto bad = pixels.size() - std::count(pixels.begin(), pixels.end(), expected);
        printf("vertex declaration %u: %zu/%zu incorrect\n", i, bad, pixels.size());
        errors += bad;
    }
    if (getenv("VERTEX_STATE") && !vertex_state(p, target, &key)) return 8;
    return errors ? 5 : 0;
}
