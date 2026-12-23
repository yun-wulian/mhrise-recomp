// On-device ARM64 Vulkan functional & performance test for Photo Album + .nomedia + sampled_tex_memo.
// Compile texture_views.vert and texture_views.frag with glslc into the working directory.
#include "nnsdk/nvn/commands.h"
#include "nnsdk/types.h"

#include <algorithm>
#include <array>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <thread>
#include <vector>

using namespace nvn;
namespace nvn { void next_frame(); }

namespace nn::album {
enum ImageSize { ImageSize_1280x720 = 0 };
enum ImageOrientation {};
enum AlbumReportOption {};
Result SaveScreenshot(const void* image, size_t size, ImageSize image_size, ImageOrientation, AlbumReportOption);
}  // namespace nn::album

extern "C" {
Boolean nvnMemoryPoolInitialize(void*, const void*);
void nvnMemoryPoolFinalize(void*);
void nvnTextureBuilderSetDefaults(TextureDesc*);
size_t nvnTextureBuilderGetStorageSize(const TextureDesc*);
Boolean nvnTextureInitialize(void*, const TextureDesc*);
void nvnTextureFinalize(void*);
void nvnTextureReadTexels(const void*, const TextureViewDesc*, const CopyRegion*, void*);
void nvnTextureWriteTexels(const void*, const TextureViewDesc*, const CopyRegion*, const void*);
Boolean nvnTexturePoolInitialize(void*, void*, int64_t, int);
void nvnTexturePoolRegisterTexture(void*, int, const void*, const TextureViewDesc*);
void nvnSamplerBuilderSetDefaults(SamplerDesc*);
Boolean nvnSamplerInitialize(void*, const SamplerDesc*);
void nvnSamplerFinalize(void*);
Boolean nvnSamplerPoolInitialize(void*, void*, int64_t, int);
void nvnSamplerPoolRegisterSampler(void*, int, const void*);
}

namespace {
using Pixel = std::array<uint8_t, 4>;

TextureViewDesc view2d(int format = 0x25) {
    TextureViewDesc v{};
    v.flags = kViewLevels | kViewLayers | kViewFormat | kViewTarget;
    v.base_level = 0;
    v.base_layer = 0;
    v.levels = 1;
    v.layers = 1;
    v.format = format;
    v.target = kTarget2D;
    return v;
}

bool load_stage(Program& p, const char* path, bool vertex, VolkDeviceTable& v, VkDevice device) {
    std::ifstream f(path, std::ios::binary | std::ios::ate);
    const auto size = f.tellg();
    if (size <= 0 || size % 4) return false;
    auto& s = p.stages.emplace_back();
    s.shader.stage = vertex ? nvnshader::Stage::Vertex : nvnshader::Stage::Fragment;
    s.shader.spirv.resize(size / 4);
    if (!f.seekg(0).read(reinterpret_cast<char*>(s.shader.spirv.data()), size)) return false;
    if (!vertex) {
        s.shader.color_outputs = 1;
        s.shader.resources.push_back({nvnshader::Resource::Texture, 0, 2, 0x168, 2});
    }
    s.tried = true;
    s.print = s.spirv_id = (vertex ? 0x5048545600ull : 0x5048544600ull);
    VkShaderModuleCreateInfo ci{};
    ci.sType = VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO;
    ci.codeSize = static_cast<size_t>(size);
    ci.pCode = s.shader.spirv.data();
    return v.vkCreateShaderModule(device, &ci, nullptr, &s.module) == VK_SUCCESS;
}
}  // namespace

extern "C" int bench() {
    std::setvbuf(stdout, nullptr, _IONBF, 0);
    std::puts("entered album_photo_device bench()");
    namespace fs = std::filesystem;
    const char* data_env = std::getenv("NIER_DATA");
    if (!data_env || !*data_env) {
        std::fprintf(stderr, "NIER_DATA must be set to a scratch directory\n");
        return 1;
    }
    const fs::path data_dir(data_env);
    fs::create_directories(data_dir);

    auto* ctx = vk();
    if (!ctx) {
        std::fprintf(stderr, "Failed to initialize Vulkan context\n");
        return 2;
    }
    VolkDeviceTable v;
    volkLoadDeviceTable(&v, ctx->device);

    Program shader;
    if (!load_stage(shader, "texture_views.vert.spv", true, v, ctx->device) ||
        !load_stage(shader, "texture_views.frag.spv", false, v, ctx->device)) {
        std::fprintf(stderr, "Failed to load test SPIR-V shaders\n");
        return 3;
    }

    constexpr size_t kPoolBytes = 24ull << 20;
    std::vector<uint8_t> storage(kPoolBytes, 0);
    int pool = 0, tex_pool_key = 0;
    struct {
        void* device;
        void* bytes;
        size_t size;
        int flags;
    } pool_builder{nullptr, storage.data(), storage.size(), 0};
    if (!nvnMemoryPoolInitialize(&pool, &pool_builder)) return 4;

    constexpr int kSlot = 16;
    int sampler_pool_key = 0, sampler_key = 0;
    if (!nvnTexturePoolInitialize(&tex_pool_key, &pool, 0, kSlot + 4)) return 5;
    if (!nvnSamplerPoolInitialize(&sampler_pool_key, &pool, 4096, 4)) return 5;
    SamplerDesc sdesc{};
    nvnSamplerBuilderSetDefaults(&sdesc);
    sdesc.min_filter = 2;
    sdesc.max_anisotropy = 1;
    if (!nvnSamplerInitialize(&sampler_key, &sdesc)) return 5;
    nvnSamplerPoolRegisterSampler(&sampler_pool_key, 0, &sampler_key);
    auto images = g_texture_pools.reference(&tex_pool_key);
    auto samplers = g_sampler_pools.reference(&sampler_pool_key);

    auto align_up = [](size_t x, size_t a) { return (x + a - 1) & ~(a - 1); };
    size_t cursor = 65536;

    // Small 16x16 output target for GPU sampling verification.
    int out_key = 0;
    TextureDesc out_desc{};
    nvnTextureBuilderSetDefaults(&out_desc);
    out_desc.target = kTarget2D;
    out_desc.width = 16;
    out_desc.height = 16;
    out_desc.depth = 1;
    out_desc.levels = 1;
    out_desc.format = 0x25;
    out_desc.flags = kTextureFlagCompressible;
    out_desc.pool = &pool;
    out_desc.offset = static_cast<int64_t>(cursor);
    cursor = align_up(cursor + std::max<size_t>(nvnTextureBuilderGetStorageSize(&out_desc), 65536), 65536);
    if (!nvnTextureInitialize(&out_key, &out_desc)) return 6;

    auto sample_into_out = [&](int* src_key) -> Pixel {
        auto sv = view2d();
        nvnTexturePoolRegisterTexture(&tex_pool_key, kSlot, src_key, &sv);
        cmd::SetRenderTargets rt{};
        rt.count = 1;
        rt.colors[0] = g_textures.get(&out_key);
        rt.color_views[0] = view2d();
        CommandList list;
        list.commands = {list.store_indirect(rt),
                         cmd::Viewport{0, 0, 0, 16.f, 16.f},
                         cmd::Scissor{0, 0, 0, 16, 16},
                         cmd::SetPools{images, samplers},
                         cmd::BindProgram{&shader, 3},
                         cmd::BindTexture{1, 0, kSlot, true},
                         PolygonState{0, 1, 2, 0},
                         ChannelMaskState{0xffffffff},
                         cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1},
                         list.store_indirect(cmd::SetRenderTargets{})};
        execute({&list});
        wait_idle();
        std::array<Pixel, 16 * 16> got{};
        CopyRegion reg{0, 0, 0, 16, 16, 1};
        nvnTextureReadTexels(&out_key, &rt.color_views[0], &reg, got.data());
        return got[0];
    };

    // --- TEST 1: LINEAR_RENDER_TARGET (0x40) pitch-linear layout & GPU sampling ---
    int linear_rt_key = 0;
    TextureDesc lrt_desc{};
    nvnTextureBuilderSetDefaults(&lrt_desc);
    lrt_desc.target = kTarget2D;
    lrt_desc.width = 174;
    lrt_desc.height = 174;
    lrt_desc.depth = 1;
    lrt_desc.levels = 1;
    lrt_desc.format = 0x25;
    lrt_desc.flags = kTextureFlagLinearRenderTarget;
    lrt_desc.stride = 768;  // 128-byte aligned pitch >= 174 * 4
    lrt_desc.pool = &pool;
    lrt_desc.offset = static_cast<int64_t>(cursor);
    cursor = align_up(cursor + std::max<size_t>(nvnTextureBuilderGetStorageSize(&lrt_desc), 65536), 65536);
    if (!nvnTextureInitialize(&linear_rt_key, &lrt_desc)) return 7;
    Texture* lrt_tex = g_textures.get(&linear_rt_key);
    if (!lrt_tex || !lrt_tex->layout.linear) {
        std::fprintf(stderr, "FAIL Test 1: kTextureFlagLinearRenderTarget (0x40) was not marked pitch-linear\n");
        return 8;
    }
    const Pixel kThumbColor{19, 147, 231, 255};
    for (int y = 0; y < 174; ++y)
        for (int x = 0; x < 174; ++x)
            std::memcpy(lrt_tex->storage + y * lrt_tex->layout.stride + x * 4, kThumbColor.data(), 4);
    const Pixel got_lrt = sample_into_out(&linear_rt_key);
    if (got_lrt != kThumbColor) {
        std::fprintf(stderr, "FAIL Test 1: LINEAR_RENDER_TARGET sample got (%u,%u,%u,%u)\n",
                     got_lrt[0], got_lrt[1], got_lrt[2], got_lrt[3]);
        return 9;
    }
    std::printf("PASS Test 1: LINEAR_RENDER_TARGET (0x40) 174x174 pitch-linear upload & sample\n");

    // Advance executor frame_ >= 65 so rare photo target writeback triggers (kRareGap = 60).
    for (int i = 0; i < 65; ++i) next_frame();

    // --- TEST 2: 1280x720 photo target GPU draw -> plain-row CPU writeback + SaveScreenshot + .nomedia ---
    int photo_key = 0;
    TextureDesc photo_desc{};
    nvnTextureBuilderSetDefaults(&photo_desc);
    photo_desc.target = kTarget2D;
    photo_desc.width = 1280;
    photo_desc.height = 720;
    photo_desc.depth = 1;
    photo_desc.levels = 1;
    photo_desc.format = 0x25;
    photo_desc.flags = kTextureFlagCompressible;
    photo_desc.pool = &pool;
    photo_desc.offset = static_cast<int64_t>(cursor);
    cursor = align_up(cursor + std::max<size_t>(nvnTextureBuilderGetStorageSize(&photo_desc), 65536), 65536);
    if (!nvnTextureInitialize(&photo_key, &photo_desc)) return 10;
    Texture* photo_tex = g_textures.get(&photo_key);
    if (!photo_tex || photo_tex->layout.linear) {
        std::fprintf(stderr, "FAIL Test 2: expected non-linear 1280x720 render target\n");
        return 11;
    }

    const Pixel kShotColor{212, 88, 43, 255};
    {
        cmd::SetRenderTargets rt{};
        rt.count = 1;
        rt.colors[0] = photo_tex;
        rt.color_views[0] = view2d();
        CommandList capture;
        capture.commands = {
            capture.store_indirect(rt),
            cmd::Scissor{0, 0, 0, 1280, 720},
            cmd::ClearColor{0, {kShotColor[0] / 255.f, kShotColor[1] / 255.f, kShotColor[2] / 255.f, 1.f}, 15},
            capture.store_indirect(cmd::SetRenderTargets{})};
        execute({&capture});
        wait_idle();
    }
    if (photo_tex->returned != 1 || photo_tex->rows_hash == 0) {
        std::fprintf(stderr, "FAIL Test 2: photo target did not return to guest memory (returned=%u, hash=%llu)\n",
                     photo_tex->returned, static_cast<unsigned long long>(photo_tex->rows_hash));
        return 12;
    }
    for (int idx : {0, 2 * 1280 + 2, 360 * 1280 + 640, 719 * 1280 + 1279}) {
        Pixel px{};
        std::memcpy(px.data(), photo_tex->storage + idx * 4, 4);
        if (px != kShotColor) {
            std::fprintf(stderr, "FAIL Test 2: returned guest row pixel %d mismatch (%u,%u,%u,%u)\n",
                         idx, px[0], px[1], px[2], px[3]);
            return 13;
        }
    }

    std::vector<uint8_t> black_guest(1280 * 720 * 4, 0);
    const nn::Result save1 = nn::album::SaveScreenshot(
        black_guest.data(), black_guest.size(), nn::album::ImageSize_1280x720, {}, {});
    if (save1.value != 0) {
        std::fprintf(stderr, "FAIL Test 2: SaveScreenshot failed (%u)\n", save1.value);
        return 14;
    }
    Pixel backfilled{};
    std::memcpy(backfilled.data(), black_guest.data() + (360 * 1280 + 640) * 4, 4);
    if (backfilled != kShotColor) {
        std::fprintf(stderr, "FAIL Test 2: black guest buffer was not backfilled from GPU\n");
        return 15;
    }
    const fs::path cap_dir = data_dir / "capturas";
    const fs::path nomedia = cap_dir / ".nomedia";
    if (!fs::exists(nomedia)) {
        std::fprintf(stderr, "FAIL Test 2: default .nomedia was not created in %s\n", cap_dir.c_str());
        return 16;
    }
    size_t png_count = 0;
    for (const auto& e : fs::directory_iterator(cap_dir)) {
        if (e.path().extension() == ".png") {
            ++png_count;
            std::ifstream pf(e.path(), std::ios::binary);
            uint8_t sig[8]{};
            pf.read(reinterpret_cast<char*>(sig), 8);
            const uint8_t want[8]{0x89, 'P', 'N', 'G', '\r', '\n', 0x1a, '\n'};
            if (std::memcmp(sig, want, 8) != 0 || fs::file_size(e.path()) < 512) return 17;
        }
    }
    if (png_count != 1) return 18;

    // Toggle no_album_nomedia = 1 in mhr.ini and verify live removal of .nomedia.
    {
        std::ofstream ini(data_dir / "mhr.ini", std::ios::trunc);
        ini << "no_album_nomedia = 1\n";
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(1250));
    const nn::Result save2 = nn::album::SaveScreenshot(
        black_guest.data(), black_guest.size(), nn::album::ImageSize_1280x720, {}, {});
    if (save2.value != 0 || fs::exists(nomedia)) {
        std::fprintf(stderr, "FAIL Test 2: .nomedia still exists after no_album_nomedia = 1\n");
        return 19;
    }
    std::printf("PASS Test 2: 1280x720 GPU->CPU plain rows, SaveScreenshot PNG & live .nomedia toggle\n");

    // --- TEST 3: CPU writes decoded photo into returned render target -> rows_from_cpu & memo invalidation ---
    next_frame();
    const Pixel before_cpu = sample_into_out(&photo_key);
    if (before_cpu != kShotColor) return 20;

    const Pixel kReloadedPhoto{45, 199, 118, 255};
    for (size_t i = 0; i < 1280 * 720; ++i)
        std::memcpy(photo_tex->storage + i * 4, kReloadedPhoto.data(), 4);

    next_frame();
    const Pixel after_cpu = sample_into_out(&photo_key);
    if (after_cpu != kReloadedPhoto) {
        std::fprintf(stderr, "FAIL Test 3: CPU-loaded photo rows did not reach GPU (got %u,%u,%u,%u)\n",
                     after_cpu[0], after_cpu[1], after_cpu[2], after_cpu[3]);
        return 21;
    }
    std::printf("PASS Test 3: CPU photo reload into render target (rows_from_cpu + sampled_tex_memo invalidation)\n");

    // --- TEST 4: Per-frame GPU draw after rare return immediately disarms rows_hash (zero overhead / no clobber) ---
    next_frame();  // gap since frame 65 is 3 (< kRareGap = 60): regular active per-frame render target!
    const Pixel kLiveRender{90, 30, 200, 255};
    {
        cmd::SetRenderTargets rt{};
        rt.count = 1;
        rt.colors[0] = photo_tex;
        rt.color_views[0] = view2d();
        CommandList redraw;
        redraw.commands = {
            redraw.store_indirect(rt),
            cmd::Scissor{0, 0, 0, 1280, 720},
            cmd::ClearColor{0, {kLiveRender[0] / 255.f, kLiveRender[1] / 255.f, kLiveRender[2] / 255.f, 1.f}, 15},
            redraw.store_indirect(cmd::SetRenderTargets{})};
        execute({&redraw});
        wait_idle();
    }
    if (photo_tex->rows_hash != 0) {
        std::fprintf(stderr, "FAIL Test 4: consecutive-frame GPU write did not disarm rows_hash\n");
        return 22;
    }
    // Perturb guest memory to ensure rows_from_cpu does NOT overwrite the active GPU render target.
    for (size_t i = 0; i < 1280 * 720; ++i)
        std::memcpy(photo_tex->storage + i * 4, kThumbColor.data(), 4);
    const Pixel live_sampled = sample_into_out(&photo_key);
    if (live_sampled != kLiveRender) {
        std::fprintf(stderr, "FAIL Test 4: stale guest memory clobbered live GPU render target!\n");
        return 23;
    }
    std::printf("PASS Test 4: Active per-frame 1280x720 render target disarms rows_hash cleanly\n");

    // --- TEST 5: Steady-state Draw Submission Performance Micro-benchmark on Device ---
    int ctrl_key = 0;
    TextureDesc ctrl_desc = photo_desc;
    ctrl_desc.width = 1024;
    ctrl_desc.height = 576;  // non-photo resolution control baseline
    ctrl_desc.offset = static_cast<int64_t>(cursor);
    if (!nvnTextureInitialize(&ctrl_key, &ctrl_desc)) return 24;
    {
        cmd::SetRenderTargets rt{};
        rt.count = 1;
        rt.colors[0] = g_textures.get(&ctrl_key);
        rt.color_views[0] = view2d();
        CommandList init_ctrl;
        init_ctrl.commands = {init_ctrl.store_indirect(rt), cmd::Scissor{0, 0, 0, 1024, 576},
                              cmd::ClearColor{0, {.2f, .4f, .6f, 1.f}, 15},
                              init_ctrl.store_indirect(cmd::SetRenderTargets{})};
        execute({&init_ctrl});
        wait_idle();
    }

    auto measure_draws = [&](int* sampled_key) -> double {
        auto sv = view2d();
        nvnTexturePoolRegisterTexture(&tex_pool_key, kSlot, sampled_key, &sv);
        cmd::SetRenderTargets rt{};
        rt.count = 1;
        rt.colors[0] = g_textures.get(&out_key);
        rt.color_views[0] = view2d();
        CommandList batch;
        batch.commands.reserve(110);
        batch.commands.push_back(batch.store_indirect(rt));
        batch.commands.push_back(cmd::Viewport{0, 0, 0, 16.f, 16.f});
        batch.commands.push_back(cmd::Scissor{0, 0, 0, 16, 16});
        batch.commands.push_back(cmd::SetPools{images, samplers});
        batch.commands.push_back(cmd::BindProgram{&shader, 3});
        batch.commands.push_back(cmd::BindTexture{1, 0, kSlot, true});
        batch.commands.push_back(PolygonState{0, 1, 2, 0});
        batch.commands.push_back(ChannelMaskState{0xffffffff});
        for (int d = 0; d < 100; ++d) batch.commands.push_back(cmd::Draw{4, -1, 3, 0, 0, 0, 0, 1});
        batch.commands.push_back(batch.store_indirect(cmd::SetRenderTargets{}));

        // Warm-up
        for (int w = 0; w < 3; ++w) execute({&batch});
        wait_idle();

        const auto t0 = std::chrono::steady_clock::now();
        constexpr int kSubmits = 30;  // 3,000 textured draws
        for (int s = 0; s < kSubmits; ++s) execute({&batch});
        wait_idle();
        const auto t1 = std::chrono::steady_clock::now();
        return std::chrono::duration<double, std::micro>(t1 - t0).count() / (kSubmits * 100.0);
    };

    const double ctrl_us = measure_draws(&ctrl_key);
    const double photo_rt_us = measure_draws(&photo_key);
    std::printf("BENCH 3000 textured draws on device: control(1024x576)=%.3f us/draw, active_1280x720=%.3f us/draw\n",
                ctrl_us, photo_rt_us);

    nvnTexturePoolRegisterTexture(&tex_pool_key, kSlot, nullptr, nullptr);
    nvnSamplerFinalize(&sampler_key);
    v.vkDestroyShaderModule(ctx->device, shader.stages[0].module, nullptr);
    v.vkDestroyShaderModule(ctx->device, shader.stages[1].module, nullptr);
    nvnTextureFinalize(&ctrl_key);
    nvnTextureFinalize(&photo_key);
    nvnTextureFinalize(&linear_rt_key);
    nvnTextureFinalize(&out_key);
    nvnMemoryPoolFinalize(&pool);
    return 0;
}
