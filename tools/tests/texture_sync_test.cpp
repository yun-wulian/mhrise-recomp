// Android offscreen regression fixture. Compile as a replacement executor translation unit
// with -fno-access-control in a test-only libnnsdk, then invoke the exported test entry.
#include "../../runtime/src/nnsdk/nvn/executor.cpp"
#include "nnsdk/types.h"

namespace nn::os {
Result SetMemoryHeapSize(size_t);
Result AllocateMemoryBlock(uintptr_t*, size_t);
void FreeMemoryBlock(uintptr_t, size_t);
}

struct TestPoolBuilder { void* device; void* storage; size_t size; int flags; };
struct TestMapping { const void* pool; int64_t physical, virt; uint64_t size; int32_t storage_class, pad; };
struct TestBufferBuilder { void* device; void* pool; int64_t offset; size_t size; };
extern "C" {
int nvnMemoryPoolInitialize(void*, const TestPoolBuilder*);
void nvnMemoryPoolFinalize(void*);
int nvnMemoryPoolMapVirtual(void*, int, const TestMapping*);
void nvnTextureBuilderSetDefaults(nvn::TextureDesc*);
int nvnTextureBuilderGetStorageClass(const nvn::TextureDesc*);
int nvnTextureBuilderGetRawStorageClass(const nvn::TextureDesc*);
uint64_t nvnTextureGetTextureAddress(const void*);
int nvnBufferInitialize(void*, const TestBufferBuilder*);
void* nvnBufferMap(const void*);
void nvnBufferFinalize(void*);
int nvnTextureInitialize(void*, const nvn::TextureDesc*);
void nvnTextureFinalize(void*);
int nvnSyncWait(const void*, uint64_t);
}

static bool test_virtual_page_replacement(auto& executor, const auto& read_byte) {
    using namespace nvn;
    using Prior = typename std::remove_reference_t<decltype(executor)>::PriorContents;
    constexpr size_t tile = 64 * 1024;
    uintptr_t heap = 0;
    constexpr size_t pool_size = 16 * tile;
    if (nn::os::SetMemoryHeapSize(4 << 20).value || nn::os::AllocateMemoryBlock(&heap, pool_size).value) return false;
    auto* bytes = reinterpret_cast<uint8_t*>(heap);
    memset(bytes, 17, tile);
    memset(bytes + tile, 42, tile);
    memset(bytes + 2 * tile, 73, tile);
    memset(bytes + 3 * tile, 0, 3 * tile);
    memcpy(bytes + 6 * tile, bytes + 2 * tile, 4 * tile);
    memset(bytes + 10 * tile, 0x19, 6 * tile);
    int phys, virt, handles[2];
    TestPoolBuilder backing{nullptr, bytes, pool_size, kPoolFlagPhysical | 0x82};
    TestPoolBuilder virtual_pool{nullptr, nullptr, pool_size, kPoolFlagVirtual | 0xa1};
    if (!nvnMemoryPoolInitialize(&phys, &backing) || !nvnMemoryPoolInitialize(&virt, &virtual_pool)) return false;
    TestMapping initial{&phys, 0, 0, pool_size, 0xfe};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &initial)) return false;
    TextureDesc desc;
    nvnTextureBuilderSetDefaults(&desc);
    desc.width = desc.height = 128;
    desc.format = 0x25;  // RGBA8, exactly one 64 KiB tile per texture
    desc.flags = 0x20;
    desc.pool = &virt;
    Texture* textures[2];
    for (int i = 0; i < 2; ++i) {
        desc.offset = i * tile;
        if (!nvnTextureInitialize(&handles[i], &desc)) return false;
        textures[i] = g_textures.get(&handles[i]);
        if (!executor.ensure_image(*textures[i], executor.cmd_)) return false;
        if (!executor.prepare_contents(*textures[i], Prior::Preserve)) return false;
        if (read_byte(*textures[i], VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != (i ? 42 : 17)) return false;
    }
    // Previous GPU work is complete. The next submission still belongs to the same frame.
    TestMapping replacement{&phys, 2 * tile, 0, tile, 0xfe};
    const auto other_version = textures[1]->content_version;
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &replacement) ||
        !executor.prepare_contents(*textures[0], Prior::Preserve) ||
        !executor.prepare_contents(*textures[1], Prior::Preserve) ||
        other_version != textures[1]->content_version) return false;
    const bool visible = read_byte(*textures[0], VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) == 73 &&
                         read_byte(*textures[1], VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) == 42;
    int wide_handle;
    desc.offset = 2 * tile;
    desc.width = desc.height = 256;
    if (!nvnTextureInitialize(&wide_handle, &desc)) return false;
    auto& wide = *g_textures.get(&wide_handle);
    if (wide.layout.total_size() != 4 * tile || !executor.ensure_image(wide, executor.cmd_)) return false;
    if (!executor.prepare_contents(wide, Prior::Preserve)) return false;
    if (read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 73) return false;
    TestMapping first{&phys, 2 * tile, 2 * tile, tile, 0xfe};
    TestMapping last{&phys, 5 * tile, 5 * tile, tile, 0xfe};
    TestMapping edges[]{last, first, last};
    TestMapping bridge{&phys, 3 * tile, 3 * tile, 2 * tile, 0xfe};
    auto checked = [&](const TestMapping* requests, int count, size_t expected) {
        const uint64_t before = executor.prof_full_hash_bytes_;
        const auto version = wide.content_version;
        return nvnMemoryPoolMapVirtual(&virt, count, requests) &&
               executor.prepare_contents(wide, Prior::Preserve) &&
               executor.prepare_contents(wide, Prior::Preserve) &&
               wide.content_version == version && executor.prof_full_hash_bytes_ - before == expected;
    };
    if (!checked(edges, 3, 2 * tile)) return false;
    TestMapping joined[]{last, first, bridge};
    if (!checked(joined, 3, 4 * tile)) return false;
    // Equal bytes, different residency: both dropping and restoring a zero page change the view calculation.
    TestMapping hole{nullptr, 0, 5 * tile, tile, 0xfe};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &hole) || !executor.prepare_contents(wide, Prior::Preserve) ||
        wide.residency.issues.empty() || !(wide.residency.issues[0] & MipResidency::Unmapped)) return false;
    if (read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 73 ||
        !nvnMemoryPoolMapVirtual(&virt, 1, &last) || !executor.prepare_contents(wide, Prior::Preserve) ||
        (!wide.residency.issues.empty() && (wide.residency.issues[0] & MipResidency::Unmapped))) return false;
    cmd::ClearTexture white{&wide, {}, {0, 0, 0, 256, 256, 1},
                            {0x3f800000, 0x3f800000, 0x3f800000, 0x3f800000}, 15};
    executor.clear_texture(white);
    TestMapping fresh{&phys, 6 * tile, 2 * tile, tile, 0xfe};
    if (read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 255 ||
        !nvnMemoryPoolMapVirtual(&virt, 1, &fresh)) return false;
    executor.begin();
    Staging unavailable;
    unavailable.failed_ = true;
    auto* previous = executor.staging_;
    executor.staging_ = &unavailable;
    const bool premature = executor.prepare_contents(wide, Prior::Preserve);
    executor.staging_ = previous;
    if (premature || !executor.prepare_contents(wide, Prior::Preserve) ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 73 ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 240) != 255) return false;

    // Fresh pages with exactly the guest digest from before the GPU clear.
    TestMapping whole{&phys, 6 * tile, 2 * tile, 4 * tile, 0xfe};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &whole) || !executor.prepare_contents(wide, Prior::Preserve) ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 73 ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 240) != 0) return false;
    whole.physical = 2 * tile;
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &whole) || !executor.prepare_contents(wide, Prior::Preserve) ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 255 ||
        read_byte(wide, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 240) != 255) return false;
    int array_handle;
    desc.offset = 0;
    desc.width = desc.height = 128;
    desc.depth = 2;
    desc.target = kTarget2DArray;
    if (!nvnTextureInitialize(&array_handle, &desc)) return false;
    auto& array = *g_textures.get(&array_handle);
    white.texture = &array;
    white.region = {0, 0, 0, 128, 128, 1};
    executor.clear_texture(white);
    if (read_byte(array, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 255) return false;
    TestMapping sibling{&phys, 6 * tile, tile, tile, 0xfe};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &sibling)) return false;
    executor.begin();
    if (!executor.prepare_contents(array, Prior::Preserve) ||
        read_byte(array, VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0) != 73 ||
        read_byte(array, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 0) != 255) return false;

    // Two virtual pools, disjoint layers and different mips in one guest submission.
    int second_pool, second_handle;
    virtual_pool.size = 6 * tile;
    TestMapping pages{&phys, 10 * tile, 0, 6 * tile, 0xfe};
    if (!nvnMemoryPoolInitialize(&second_pool, &virtual_pool) || !nvnMemoryPoolMapVirtual(&second_pool, 1, &pages)) return false;
    desc.pool = &second_pool;
    desc.depth = 3;
    desc.levels = 2;
    if (!nvnTextureInitialize(&second_handle, &desc)) return false;
    auto& second = *g_textures.get(&second_handle);
    std::vector<uint8_t> expected(6 * tile, 0x19);
    auto push_clear = [](CommandList& list, const cmd::ClearTexture& c) {
        auto* copy = static_cast<cmd::ClearTexture*>(list.inline_data(sizeof(cmd::ClearTexture)));
        *copy = c;
        list.commands.push_back(cmd::Indirect<cmd::ClearTexture>{copy});
    };
    CommandList commands;
    white.view.flags = kViewLayers | kViewLevels;
    white.view.layers = white.view.levels = 1;
    white.view.base_layer = 1;
    push_clear(commands, white);
    auto add = [&](uint32_t layer, uint32_t mip, unsigned channel) {
        auto clear = white;
        clear.texture = &second;
        clear.view.base_layer = layer;
        clear.view.base_level = mip;
        const auto& lv = second.layout.levels[mip];
        clear.region.width = lv.width;
        clear.region.height = lv.height;
        for (unsigned i = 0; i < 4; ++i) clear.color[i] = i == channel ? 0x3f800000 : 0;
        push_clear(commands, clear);
        const size_t offset = layer * second.layout.layer_size + lv.offset;
        if (lv.size != size_t{lv.width} * lv.height * 4 || offset + lv.size > expected.size()) return false;
        for (size_t i = 0; i < lv.size; ++i) expected[offset + i] = i % 4 == channel ? 255 : 0;
        return true;
    };
    if (!add(0, 0, 0) || !add(2, 0, 1) || !add(2, 1, 2)) return false;
    commands.commands.emplace_back(cmd::FenceSync{nullptr, 1}); // make physical pages visible to the host
    const auto before = executor.last_submit();
    executor.run({&commands}, {});
    if (executor.last_submit() - before != 1 || memcmp(bytes + 10 * tile, expected.data(), expected.size()) ||
        !std::all_of(bytes + 6 * tile, bytes + 7 * tile, [](uint8_t x) { return x == 255; })) return false;
    // The mapping stays pinned if staging cannot hold the first copy. Retrying must publish the pending GPU bytes.
    executor.begin();
    auto retry_clear = white;
    retry_clear.color[0] = 0;
    executor.clear_texture(retry_clear);
    auto& staging = executor.inflight_[executor.cur_].texel_readback;
    staging.trim(0);
    staging.failed_ = true;
    if (nvnMemoryPoolMapVirtual(&virt, 1, &sibling) || bytes[6 * tile] != 255 ||
        !nvnMemoryPoolMapVirtual(&virt, 1, &sibling) || bytes[6 * tile] != 0 || bytes[6 * tile + 1] != 255) return false;
    nvnTextureFinalize(&second_handle);
    nvnMemoryPoolFinalize(&second_pool);
    nvnTextureFinalize(&array_handle);
    nvnTextureFinalize(&wide_handle);
    for (int& handle : handles) nvnTextureFinalize(&handle);
    // Use the same allocation and shader-visible image with two distinct mapping contracts.
    nvnTextureBuilderSetDefaults(&desc);
    desc.pool = &virt;
    desc.width = desc.height = 128;
    desc.format = 0x25;
    desc.flags = kTextureFlagCompressible;
    const int native = nvnTextureBuilderGetStorageClass(&desc);
    const int raw = nvnTextureBuilderGetRawStorageClass(&desc);
    if (native == raw) return false;
    TestMapping native_page{&phys, 0, 0, tile, native};
    TestMapping raw_page{&phys, tile, 0, tile, raw};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &native_page) || !nvnTextureInitialize(&handles[0], &desc)) return false;
    cmd::ClearTexture red{g_textures.get(&handles[0]), {}, {0, 0, 0, 128, 128, 1}, {0x3f800000, 0, 0, 0x3f800000}, 15};
    CommandList fenced;
    fenced.commands = {cmd::Indirect<cmd::ClearTexture>{&red}, cmd::FenceSync{nullptr, 1}};
    if (!executor.run({&fenced}, {}) || !executor.virtual_pending_.load() ||
        !nvnMemoryPoolMapVirtual(&virt, 1, &raw_page) || bytes[0] != 255 || bytes[tile-2] != 0) return false;
    if (!executor.run({&fenced}, {}) || executor.virtual_pending_.load() || bytes[tile] != 255 || bytes[2*tile-2] != 0) return false;
    using Visibility = typename std::remove_reference_t<decltype(executor)>::Visibility;
    const auto cpu_fence = [&] { return executor.publish_virtual_pool(nullptr, nullptr, Visibility::CpuFence); };
    CommandList write;
    write.commands = {cmd::Indirect<cmd::ClearTexture>{&red}};
    if (!executor.run({&write}, {}) || !cpu_fence()) return false;
    auto green = red;
    green.color[0] = 0;
    green.color[1] = 0x3f800000;
    // Reading any physical alias in a queue-fence batch must publish every image in it.
    int preview_handle, third_handle, batch_sync;
    auto preview_desc = desc;
    preview_desc.offset = 8 * tile;
    TestMapping preview_page{&phys, 8 * tile, 8 * tile, tile, raw};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &preview_page) || !nvnTextureInitialize(&preview_handle, &preview_desc)) return false;
    auto preview_clear = red;
    preview_clear.texture = g_textures.get(&preview_handle);
    CommandList batch;
    const auto read_batch = [&](size_t images, size_t physical_tile) {
        if (!executor.run({&batch}, {})) return false;
        const auto ticket = g_submit_queue.submit({}, &batch_sync);
        g_submit_queue.drain();
        return executor.deferred_copies_.size() == images && executor.before_guest_access(heap + physical_tile * tile, 4) &&
               wait_submit(ticket, UINT64_MAX) && executor.retire_fence_copy(true);
    };
    const auto tile_is = [&](size_t index, const char* rgba) {
        for (size_t i = 0; i < tile; i += 4)
            if (memcmp(bytes + index * tile + i, rgba, 4)) return false;
        return true;
    };
    batch.commands = {cmd::Indirect<cmd::ClearTexture>{&green}, cmd::Indirect<cmd::ClearTexture>{&preview_clear}};
    if (!read_batch(2, 8) || !tile_is(1, "\0\xff\0\xff") || !tile_is(8, "\xff\0\0\xff")) return false;

    preview_desc.offset = 9 * tile;
    TestMapping third_page{&phys, 9 * tile, 9 * tile, tile, raw};
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &third_page) || !nvnTextureInitialize(&third_handle, &preview_desc)) return false;
    auto third_clear = red;
    third_clear.texture = g_textures.get(&third_handle);
    third_clear.color[0] = 0;
    third_clear.color[2] = 0x3f800000;
    std::copy_n(green.color, 4, preview_clear.color);
    batch.commands = {cmd::Indirect<cmd::ClearTexture>{&red}, cmd::Indirect<cmd::ClearTexture>{&preview_clear},
                      cmd::Indirect<cmd::ClearTexture>{&third_clear}};
    if (!read_batch(3, 9) || !tile_is(1, "\xff\0\0\xff") || !tile_is(8, "\0\xff\0\xff") ||
        !tile_is(9, "\0\0\xff\xff")) return false;
    nvnTextureFinalize(&third_handle);
    nvnTextureFinalize(&preview_handle);
    if (!executor.run({&write}, {}) || !cpu_fence()) return false;
    const auto stage = [&](const auto& clear) {
        executor.begin();
        executor.clear_texture(clear);
        const auto producer = executor.last_submit();
        executor.maybe_split();
        if (executor.last_submit() != producer + 1) return false;
        executor.finish(); // later queued work still belongs to the guest fence
        return true;
    };
    if (!stage(green) || bytes[tile + 1] != 0) return false;
    // The driver still executes the wait. Check which fence was selected even on GPUs
    // that have already completed the following submit by the time the host gets here.
    auto tail = executor.last_submit();
    VkFence producer_fence{};
    for (const auto& slot : executor.inflight_)
        if (slot.submit == tail - 1) producer_fence = slot.fence;
    static PFN_vkWaitForFences driver_wait;
    static thread_local VkFence observed;
    observed = VK_NULL_HANDLE;
    driver_wait = vkWaitForFences;
    vkWaitForFences = [](VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout) {
        if (count == 1) observed = fences[0];
        return driver_wait(device, count, fences, all, timeout);
    };
    const bool published = cpu_fence();
    vkWaitForFences = driver_wait;
    if (!published || !producer_fence || observed != producer_fence || executor.last_submit() != tail) return false;
    for (size_t i = tile; i < 2 * tile; i += 4)
        if (bytes[i] || bytes[i + 1] != 255 || bytes[i + 2] || bytes[i + 3] != 255) return false;
    // A later write supersedes a recorded copy; recycling its slot also invalidates it.
    if (!stage(green) || !executor.run({&write}, {})) return false;
    tail = executor.last_submit();
    if (!cpu_fence() || executor.last_submit() <= tail || bytes[tile] != 255 || bytes[tile + 1]) return false;
    if (!stage(green)) return false;
    for (int k = 0; k < executor.kInFlight; ++k) { executor.begin(); executor.finish(); }
    tail = executor.last_submit();
    if (!cpu_fence() || executor.last_submit() <= tail || bytes[tile] || bytes[tile + 1] != 255) return false;
    executor.begin();
    executor.clear_texture(red);
    auto& prefetch_staging = executor.inflight_[executor.cur_].texel_readback;
    prefetch_staging.trim(0);
    prefetch_staging.failed_ = true;
    tail = executor.last_submit();
    executor.maybe_split();
    if (executor.last_submit() != tail) return false;
    executor.finish();
    if (!cpu_fence() || bytes[tile] != 255 || bytes[tile + 1]) return false;
    // Delay host observation of the real fences. An independent job can record while
    // guest polling still times out; releasing the gate still requires real GPU completion.
    executor.wait_all();
    executor.begin();
    static std::atomic<bool> release;
    static PFN_vkGetFenceStatus driver_status;
    static std::mutex gate_mutex;
    static std::condition_variable gate_cv;
    release.store(false);
    driver_status = vkGetFenceStatus;
    vkGetFenceStatus = [](VkDevice device, VkFence fence) { return release.load() ? driver_status(device, fence) : VK_NOT_READY; };
    vkWaitForFences = [](VkDevice device, uint32_t count, const VkFence* fences, VkBool32 all, uint64_t timeout) {
        std::unique_lock lock(gate_mutex);
        if (!gate_cv.wait_for(lock, std::chrono::nanoseconds(std::min<uint64_t>(timeout, 1ull << 62)), [] { return release.load(); }))
            return VK_TIMEOUT;
        return driver_wait(device, count, fences, all, timeout);
    };
    bool expired = false;
    std::thread signal([&] {
        std::unique_lock lock(gate_mutex);
        expired = !gate_cv.wait_for(lock, std::chrono::seconds(2), [] { return release.load(); });
        release.store(true);
        gate_cv.notify_all();
    });
    int sync_handle;
    uint32_t unrelated = 0, copied_pixel = 0;
    Texture idle_tex{};
    idle_tex.serial = next_texture_serial();
    idle_tex.desc.target = kTarget2D;
    idle_tex.desc.format = 0x25;
    idle_tex.desc.width = idle_tex.desc.height = 4;
    idle_tex.desc.depth = idle_tex.desc.levels = 1;
    idle_tex.layout = compute_layout(4, 4, 1, 1, 1, 4, 1, 1, true, 16, false);
    std::array<uint8_t, 64> idle_bytes{};
    idle_tex.storage = idle_bytes.data();
    const CopyRegion idle_box{0, 0, 0, 1, 1, 1};
    const uint32_t idle_pixel = 0xff112233u;
    write_texels_to(idle_tex, nullptr, &idle_box, &idle_pixel, 0, 0);
    CommandList independent, raw_read;
    independent.commands = {cmd::ReportValue{135, reinterpret_cast<uintptr_t>(&unrelated)}};
    raw_read.commands = {cmd::CopyBuffer{heap + tile, reinterpret_cast<uintptr_t>(&copied_pixel), 4}};
    bool queued = stage(green);
    const auto ticket = g_submit_queue.submit({}, &sync_handle);
    g_submit_queue.drain();
    queued = queued && executor.deferred_submit_.load() && !wait_submit(ticket, 0) &&
             executor.run({&independent}, {}) && unrelated == 135 && bytes[tile] == 255 && !g_texel_writes.load();
    {
        std::lock_guard lock(gate_mutex);
        release = true;
    }
    gate_cv.notify_all();
    signal.join();
    const bool ordered = executor.run({&raw_read}, {}) && copied_pixel == 0xff00ff00 &&
                         wait_submit(ticket, UINT64_MAX) && !executor.deferred_submit_.load();
    executor.wait_all();
    vkGetFenceStatus = driver_status;
    vkWaitForFences = driver_wait;
    printf("queued texture fence: independent submit %d, physical alias and guest wait %d, watchdog %d\n", queued, ordered, expired);
    if (!queued || !ordered || expired) return false;
    // A driver error on a client poll must fail this receipt and leave the source
    // available. A remap can retry it and publish into the original physical page.
    executor.wait_all();
    vkGetFenceStatus = [](VkDevice, VkFence) { return VK_NOT_READY; };
    bool armed = executor.retire_fence_copy(true) && stage(red);
    const auto failed_ticket = g_submit_queue.submit({}, &sync_handle);
    g_submit_queue.drain();
    armed = armed && executor.deferred_submit_.load() && !wait_submit(failed_ticket, 0);
    vkGetFenceStatus = [](VkDevice, VkFence) { return VK_ERROR_OUT_OF_HOST_MEMORY; };
    const bool failed = nvnSyncWait(&sync_handle, 0) == 3 && bytes[tile + 1] == 255;
    vkGetFenceStatus = driver_status;
    if (!armed || !failed || !nvnMemoryPoolMapVirtual(&virt, 1, &raw_page) ||
        bytes[tile] != 255 || bytes[tile + 1] || nvnSyncWait(&sync_handle, 0) != 3) return false;
    // Remapping before a CPU fence still publishes into the old physical page.
    if (!stage(green) || !nvnMemoryPoolMapVirtual(&virt, 1, &native_page) ||
        bytes[tile] || bytes[tile + 1] != 255 || !executor.run({&fenced}, {}) || !executor.virtual_pending_.load()) return false;
    int raw_buffer;
    TestBufferBuilder raw_view{nullptr, &virt, 0, tile};
    if (!nvnBufferInitialize(&raw_buffer, &raw_view) || executor.virtual_pending_.load()) return false;
    const void* exposed = nvnBufferMap(&raw_buffer);
    if (!exposed || memcmp(exposed, bytes, tile) || !executor.run({&fenced}, {}) || executor.virtual_pending_.load()) return false;
    nvnBufferFinalize(&raw_buffer);
    TestMapping alias_page{&phys, 0, tile, tile, native};
    desc.offset = tile;
    if (!nvnMemoryPoolMapVirtual(&virt, 1, &alias_page) || !nvnTextureInitialize(&handles[1], &desc)) return false;
    auto blue = red;
    blue.texture = g_textures.get(&handles[1]);
    blue.color[0] = 0;
    blue.color[2] = 0x3f800000;
    for (bool red_last : {true, false}) {
        CommandList aliases;
        aliases.commands = {cmd::Indirect<cmd::ClearTexture>{red_last ? &blue : &red},
                            cmd::Indirect<cmd::ClearTexture>{red_last ? &red : &blue}, cmd::FenceSync{nullptr, 1}};
        if (!executor.run({&aliases}, {}) || !executor.virtual_pending_.load() || !publish_virtual_pool(nullptr)) return false;
        for (size_t i = 0; i < tile; i += 4)
            if (bytes[i] != (red_last ? 255 : 0) || bytes[i + 2] != (red_last ? 0 : 255)) return false;
    }
    if (!executor.run({&fenced}, {}) || !executor.virtual_pending_.load() ||
        !nvnTextureGetTextureAddress(&handles[0]) || executor.virtual_pending_.load()) return false;
    nvnTextureFinalize(&handles[1]);
    nvnTextureFinalize(&handles[0]);
    nvnMemoryPoolFinalize(&virt);
    nvnMemoryPoolFinalize(&phys);
    nn::os::FreeMemoryBlock(heap, pool_size);
    executor.begin();
    return visible;
}

static bool test_watched_handle_table(auto& e, nvn::Texture& source) {
    using namespace nvn;
    constexpr size_t allocation = 65536;
    uintptr_t heap = 0;
    if (nn::os::AllocateMemoryBlock(&heap, allocation).value) return false;
    std::array<uint32_t, 64> reference{};
    if (!nnsdk::watch::watchable(heap, sizeof reference)) return false;
    auto* watched = reinterpret_cast<uint32_t*>(heap);
    for (uint32_t i = 0; i < reference.size(); ++i) reference[i] = (i << 20) | (i + 8);
    reference[8] = (1u << 20) | 3;
    reference[9] = UINT32_MAX;
    memcpy(watched, reference.data(), sizeof reference);

    ProgramStage fs{};
    fs.shader.has_bindless_set = true;
    auto& binding = fs.shader.resources.emplace_back();
    binding.kind = Resource::Texture;
    binding.texture_type = 2;
    binding.set = nvnshader::kBindlessSet;
    binding.cbuf_index = kUniformBankBase;
    binding.count = reference.size();
    binding.size_shift = 2;
    const ProgramStage* stages[kStages]{};
    constexpr int fragment = static_cast<int>(Stage::Fragment);
    stages[fragment] = &fs;
    DescriptorPool pool;
    pool.textures.resize(8);
    pool.samplers.resize(2);
    auto& uniform = e.st_.bindings[fragment].uniforms[0];
    const auto saved_uniform = uniform;
    const auto saved_textures = e.st_.texture_pool, saved_samplers = e.st_.sampler_pool;
    e.st_.texture_pool = e.st_.sampler_pool = &pool;
    auto checked_set = [&]() -> VkDescriptorSet {
        uniform = {heap, sizeof reference};
        auto set = e.bindless_set(stages);
        uniform.address = reinterpret_cast<uintptr_t>(reference.data());
        return set == e.bindless_set(stages) ? set : VK_NULL_HANDLE;
    };
    const auto empty = checked_set();
    ResourceSlots<Texture> slots;
    const auto resource = slots.insert(&source);
    pool.register_texture(3, {resource, {}});
    const auto with_image = checked_set();
    Sampler sample{};
    sample.desc.max_anisotropy = 1;
    ResourceSlots<Sampler> sampler_slots;
    auto sampler_ref = sampler_slots.insert(&sample);
    pool.register_sampler(1, sampler_ref);
    const auto both = checked_set();
    const auto hits = e.prof_bindless_memo_;
    if (both != e.bindless_set(stages) ||
        e.prof_bindless_memo_ - hits != (NVN_FLAG("no_bindless_memo") ? 0u : 1u)) return false;
    {
        Texture idle{};
        idle.serial = next_texture_serial();
        idle.desc.target = kTarget2D;
        idle.desc.format = 0x25;
        idle.desc.width = idle.desc.height = 4;
        idle.desc.depth = idle.desc.levels = 1;
        idle.layout = compute_layout(4, 4, 1, 1, 1, 4, 1, 1, true, 16, false);
        std::array<uint8_t, 64> idle_bytes{};
        idle.storage = idle_bytes.data();
        const CopyRegion idle_box{0, 0, 0, 1, 1, 1};
        const uint32_t idle_pixel = 0xff445566u;
        write_texels_to(idle, nullptr, &idle_box, &idle_pixel, 0, 0);
        if (both != e.bindless_set(stages) || g_texel_writes.load() != 0) return false;
        const auto after_drain = e.prof_bindless_memo_;
        if (both != e.bindless_set(stages) ||
            e.prof_bindless_memo_ - after_drain != (NVN_FLAG("no_bindless_memo") ? 0u : 1u)) return false;
    }
    sampler_slots.erase(sampler_ref);
    if (checked_set() != with_image) return false;
    pool.register_sampler(1, &sample);
    if (checked_set() != both) return false;
    slots.erase(resource);  // Same pool snapshot, different resource generation.
    const auto only_sampler = checked_set();
    pool.register_sampler(1, {});
    bool ok = empty && with_image && with_image != empty && both && both != with_image &&
              only_sampler && only_sampler != both && only_sampler != empty && checked_set() == empty;

    pool.register_texture(6, {&source, {}});
    pool.register_sampler(1, &sample);
    binding.handle_and_mask = 7;
    binding.shift_left = 1;
    binding.handle_or = 1u << 20;
    const auto transformed = checked_set();
    binding.shift_left = 0;
    const auto shifted = checked_set();
    // Reuse the same pages and pool with a different interpretation, then dirty one word.
    watched[9] = reference[9] = 6;
    e.copied_.clear();  // direct guest writes outside UpdateBuffer happen across submits
    const auto dirty = checked_set();
    ok &= transformed && shifted && shifted != transformed && dirty && dirty != shifted;
    e.st_.texture_pool = saved_textures;
    e.st_.sampler_pool = saved_samplers;
    uniform = saved_uniform;
    for (auto handle : {sample.vk, sample.vk_af, sample.vk_lit}) if (handle) e.retire_sampler(handle);
    nn::os::FreeMemoryBlock(heap, allocation);
    return ok;
}

static bool test_guarded_feedback(auto& e, nvn::Texture& source, const nvn::cmd::SetRenderTargets& targets) {
    using namespace nvn;
    constexpr size_t size = 65536;
    uintptr_t address = 0;
    if (nn::os::AllocateMemoryBlock(&address, size).value) return false;
    auto* words = reinterpret_cast<uint32_t*>(address);
    std::fill_n(words, size / 4, UINT32_MAX);
    auto handle = [&](unsigned record) -> uint32_t& { return words[record * 32 + 25]; };
    auto flags = [&](unsigned record) -> uint32_t& { return words[record * 32 + 12]; };
    handle(15) = handle(16) = handle(21) = 1;
    flags(15) = flags(16) = flags(21) = 0;
    ProgramStage fs{};
    fs.spirv_id = 1;
    fs.shader.has_bindless_set = true;
    auto& r = fs.shader.resources.emplace_back();
    r.kind = Resource::Texture;
    r.texture_type = 2;
    r.set = nvnshader::kBindlessSet;
    r.binding = 71;
    r.cbuf_index = 9;
    r.cbuf_offset = 100;
    r.size_shift = 7;
    r.count = 512;
    // Reflection is tested separately. Exercise the GPU binding and upload lifetime here.
    e.bindless_guards_[fs.spirv_id].guards = {{r.binding, 7, r.size_shift, 48, 0x10000}};
    auto& ubo = fs.shader.resources.emplace_back();
    ubo.kind = Resource::UniformBuffer;
    ubo.cbuf_index = 9;
    ubo.binding = 7;
    const ProgramStage* stages[kStages]{};
    constexpr int fragment = static_cast<int>(Stage::Fragment);
    stages[fragment] = &fs;
    auto& uniform = e.st_.bindings[fragment].uniforms[9 - kUniformBankBase];
    const auto previous = uniform;
    uniform = {address, size};
    auto upload = [&] {
        auto a = e.staging_->alloc(size, 256);
        if (!a.data) return false;
        memcpy(a.data, words, size);
        e.copied_.insert(address, size, a);
        return true;
    };
    auto check = [&](bool copies, bool pruned) {
        ++source.content_version;
        typename std::remove_reference_t<decltype(e)>::FeedbackUniforms proof;
        const auto set = e.bindless_set(stages, VK_NULL_HANDLE, &targets, &proof);
        return set && !proof.empty() == pruned &&
               (e.feedback_copies_[&source].version == source.content_version) == copies;
    };
    // Without staging available, an unuploaded UBO cannot prove inactivity and must fall back to a snapshot.
    Staging unavailable;
    unavailable.failed_ = true;
    auto* saved_staging = e.staging_;
    e.staging_ = &unavailable;
    bool ok = check(true, false);
    e.staging_ = saved_staging;
    // With staging available, draw 1 uploads its immutable copy and prunes immediately with zero snapshot copies.
    ok &= check(false, true);
    // The first run contains adjacent equal handles with different active flags.
    // Only the immutable upload is visible to the GPU for this draw.
    flags(16) = 0x10000;
    ok &= check(false, true) && upload();
    flags(16) = 0;
    ok &= check(true, false) && upload();
    flags(21) = 0x10000;
    ok &= upload() && check(true, true);  // same handle reused later in an active record
    flags(21) = 0;
    handle(511) = 1;
    flags(511) = 0;
    ok &= upload() && check(true, true);  // a clamped index may sample the tail slot
    handle(511) = UINT32_MAX;
    ok &= upload();
    ++fs.spirv_id;
    ok &= check(true, false);
    --fs.spirv_id;
    VkDeviceSize offset = 0;
    ok &= e.make_overlay(address, size, &offset) && check(true, false);
    if (auto it = e.overlays_.find(address); it != e.overlays_.end()) e.erase_overlay(it);
    e.copied_.invalidate(address, size);
    e.bindless_guards_.erase(fs.spirv_id);
    uniform = previous;
    nn::os::FreeMemoryBlock(address, size);
    return ok;
}

extern "C" int test_mixed_draw_snapshot() {
    using namespace nvn;
    constexpr size_t size = 64 << 10, start = size / 4, overlay_size = 4096;
    uintptr_t heap = 0;
    if (nn::os::SetMemoryHeapSize(4 << 20).value || nn::os::AllocateMemoryBlock(&heap, size).value) return 1;
    auto guest = reinterpret_cast<uint8_t*>(heap);
    memset(guest, 0x11, size);
    auto& e = g_executor;
    if (!e.init()) return 2;
    e.begin();
    VkDeviceSize at = 0;
    const auto* overlay = e.make_overlay(heap + start, overlay_size, &at);
    if (!overlay) return 3;
    auto fill = [&](uint32_t value) {
        e.full_barrier();
        vkCmdFillBuffer(e.cmd_, overlay->buffer, at, overlay_size, value);
        e.note_overlay_written(heap + start, e.kWrittenByCompute);
        e.full_barrier();
    };
    using Slice = std::pair<VkBuffer, VkDeviceSize>;
    auto read = [&] {
        Slice slice{};
        bool gpu = false;
        if (!e.read_vertex_stream({heap, size}, false, slice.first, slice.second, gpu, true) || !gpu) return Slice{};
        return slice;
    };
    fill(0x22222222);
    const auto a = read();
    if (!a.first || read() != a) return 4;
    guest[size - 1] = 0x31;
    auto* saved = e.staging_;
    Staging unavailable;
    unavailable.failed_ = true;
    e.staging_ = &unavailable;
    const auto failed = read();
    e.staging_ = saved;
    if (failed.first) return 5;
    const auto b = read();
    fill(0x44444444);
    const auto c = read();
    if (!b.first || !c.first || a == b || b == c || read() != c) return 6;
    const Slice inputs[]{a, b, c};
    Staging::Alloc result = e.staging_->alloc_contiguous(3 * size, 16);
    if (!result.data) return 7;
    for (unsigned i = 0; i < 3; ++i) {
        VkBufferCopy region{inputs[i].second, result.offset + i * size, size};
        vkCmdCopyBuffer(e.cmd_, inputs[i].first, result.buffer, 1, &region);
    }
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(e.cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
    e.finish(true);
    for (unsigned i = 0; i < 3; ++i) {
        for (size_t j = 0; j < size; ++j) {
            uint8_t expected = 0x11;
            if (j >= start && j < start + overlay_size) expected = i == 2 ? 0x44 : 0x22;
            if (j == size - 1 && i) expected = 0x31;
            if (result.data[i * size + j] != expected) return 8;
        }
    }
    e.begin();
    if (!e.mixed_reads_.empty()) return 9;
    e.erase_overlay(e.overlays_.find(heap + start));
    nn::os::FreeMemoryBlock(heap, size);
    return 0;
}

#include "page_watch/texture_case.inc"

static bool test_hdr_format_list(nvn::Executor& e) {
    using namespace nvn;
    if (!vk()->image_format_list) return true;
    Texture textures[3]{};
    const int base[]{0x3f, 0x29, 0x01}, integer[]{0x0b, 0x2c, 0x03}, extra[]{0x0a, 0x2a, 0x02};
    std::vector<uint8_t> bytes[3];
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {1280, 720, 1};
    for (int i = 0; i < 3; ++i) {
        Texture& t = textures[i];
        t.serial = next_texture_serial();
        t.desc.target = kTarget2D;
        t.desc.format = base[i];
        t.desc.width = 1280;
        t.desc.height = 720;
        t.desc.depth = t.desc.levels = 1;
        if (!e.ensure_image(t, e.cmd_) || t.hdr_listed) return false;
        bytes[i].resize(1280 * 720 * (i == 0 ? 4 : i == 1 ? 8 : 1));
        for (size_t j = 0; j < bytes[i].size(); ++j) bytes[i][j] = uint8_t(j * 41 + j / 251 + i);
        auto src = e.staging_->alloc_contiguous(bytes[i].size(), 256);
        if (!src.data || !e.view(t, {}, ViewUse::Sampled)) return false;
        memcpy(src.data, bytes[i].data(), bytes[i].size());
        region.bufferOffset = src.offset;
        vkCmdCopyBufferToImage(e.cmd_, src.buffer, t.image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
    }
    cmd::SetRenderTargets rt{};
    rt.count = 2;
    rt.colors[0] = &textures[0];
    for (int i : {1, 2}) {
        rt.colors[1] = &textures[i];
        e.observe_hdr_targets(rt);
    }
    auto equal = [&](int i) {
        auto dst = e.staging_->alloc_contiguous(bytes[i].size(), 256);
        if (!dst.data) return false;
        region.bufferOffset = dst.offset;
        vkCmdCopyImageToBuffer(e.cmd_, textures[i].image, VK_IMAGE_LAYOUT_GENERAL, dst.buffer, 1, &region);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(e.cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
        e.finish(true);
        const bool same = memcmp(dst.data, bytes[i].data(), bytes[i].size()) == 0;
        e.begin();
        return same;
    };
    for (int i = 0; i < 3; ++i) {
        Texture& t = textures[i];
        TextureViewDesc view{};
        view.flags = kViewFormat;
        view.format = integer[i];
        auto listed = t.image;
        declare_texture_view_format(t, view);
        if (!t.hdr_listed || t.image != listed || !e.view(t, view, ViewUse::Sampled) || !equal(i)) return false;
        view.format = extra[i];
        e.finish();
        declare_texture_view_format(t, view);  // registration between submissions
        e.begin();
        if (t.hdr_listed || t.image == listed || !e.view(t, view, ViewUse::Sampled) || !equal(i)) return false;
        if (!e.view(t, {}, ViewUse::Sampled)) return false;
        e.retire_texture(t);
    }
    fprintf(stderr, "HDR format list: integers, late views and texels verified\n");
    return true;
}

extern "C" int test_texture_sync() {
    using namespace nvn;
    auto& e = g_executor;
    if (!e.init()) return 1;
    e.begin();
    e.read_flags();
    const bool watch_textures = e.watch_textures_;
    e.watch_textures_ = false;
    Texture source{};
    source.serial = next_texture_serial();
    source.desc.target = kTarget2D;
    source.desc.format = 0x25;
    source.desc.width = source.desc.height = 256;
    source.desc.depth = source.desc.levels = 1;
    source.layout = compute_layout(256, 256, 1, 1, 1, 4, 1, 1, true, 1024, false);
    std::vector<uint8_t> bytes(source.layout.total_size(), 32);
    source.storage = bytes.data();
    if (!e.ensure_image(source, e.cmd_)) return 2;
    e.upload(source);

    auto read_byte = [&](Texture& t, VkImageAspectFlags aspect, uint32_t level, uint32_t layer, int x) {
        auto staging = e.staging_->alloc(16, 16);
        VkBufferImageCopy r{};
        r.bufferOffset = staging.offset;
        r.imageSubresource = {aspect, level, layer, 1};
        r.imageOffset.x = x;
        r.imageExtent = {1, 1, 1};
        vkCmdCopyImageToBuffer(e.cmd_, t.image, VK_IMAGE_LAYOUT_GENERAL, staging.buffer, 1, &r);
        VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
        host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
        host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(e.cmd_, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0,
                             1, &host, 0, nullptr, 0, nullptr);
        e.finish(true);
        int value = staging.data[0];
        e.begin();
        return value;
    };

    if (!test_hdr_format_list(e)) return 80;
    if (!test_virtual_page_replacement(e, read_byte)) return 20;
    e.watch_textures_ = watch_textures;
    if (int rc = verify_page_textures(e)) return rc;
    e.watch_textures_ = false;

    cmd::SetRenderTargets targets{};
    if (e.sample_source(source, {}, ViewUse::Sampled, targets) != &source) return 3;
    targets.count = 2;
    targets.colors[1] = &source;
    Texture* snap = e.sample_source(source, {}, ViewUse::Sampled, targets);
    if (!snap || snap->image == source.image || read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 32) return 4;
    bytes[256] = 91;  // between the first 64 bytes of each 4 KiB page
    if (content_hash(source) != source.content_hash) return 5;
    e.frame_ = source.next_full_check;
    if (!e.cpu_texture_changed(source)) return 6;
    e.upload(source);
    if (read_byte(source, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 91 ||
        read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 32) return 7;
    if (e.sample_source(source, {}, ViewUse::Sampled, targets) != snap || read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 91) return 8;
    bytes[256] = 23;
    ++e.frame_;
    if (!e.cpu_texture_changed(source)) return 9;
    e.upload(source);
    ++e.frame_;
    if (e.cpu_texture_changed(source)) return 10;
    // Failed uploads must not publish a new digest or prevent a retry.
    bytes[256] = 44;
    Staging unavailable;
    unavailable.failed_ = true;
    auto* previous = e.staging_;
    e.staging_ = &unavailable;
    e.upload(source);
    e.staging_ = previous;
    if (source.uploaded || !e.cpu_texture_changed(source)) return 14;
    e.upload(source);
    if (read_byte(source, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 44) return 15;

    // Read from an attachment after a real render-pass clear.
    e.st_.rt = targets;
    e.opt_.clear_diferido = false;
    e.clear_color({1, {1, 0, 0, 1}, 15});
    snap = e.sample_source(source, {}, ViewUse::Sampled, targets);
    if (!snap || read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 255) return 16;

    ProgramStage fragment{};
    fragment.shader.has_bindless_set = true;
    Resource binding{};
    binding.kind = Resource::Texture;
    binding.texture_type = 2;
    binding.set = nvnshader::kBindlessSet;
    binding.cbuf_index = kUniformBankBase;
    binding.count = 2;
    fragment.shader.resources.push_back(binding);
    const ProgramStage* stages[kStages]{};
    const int fs = static_cast<int>(Stage::Fragment);
    stages[fs] = &fragment;
    DescriptorPool pool{};
    pool.textures.resize(2);
    pool.textures[1].texture = &source;
    e.st_.texture_pool = &pool;
    uint32_t words[] = {1, 0, 1, 0};
    e.st_.bindings[fs].uniforms[0] = {reinterpret_cast<uint64_t>(words), sizeof words};
    if (!e.ensure_image(e.sampled_defaults_.two_d, e.cmd_)) return 17;
    auto normal = e.bindless_set(stages);
    auto feedback = e.bindless_set(stages, VK_NULL_HANDLE, &targets);
    if (!normal || !feedback || normal == feedback || e.bindless_set(stages, VK_NULL_HANDLE, &targets) != feedback) return 18;
    // Reuse the same command storage. The sampled texture moves out of, then
    // back into, the active color slots without changing the texture pool.
    targets.count = 1;
    if (e.bindless_set(stages, VK_NULL_HANDLE, &targets) != normal) return 22;
    targets.count = 2;
    if (e.bindless_set(stages, VK_NULL_HANDLE, &targets) != feedback) return 23;
    // Write a known pixel value inside the pass. Use the same write bookkeeping as a
    // fragment export so we can check both the sampled image and the visibility boundary,
    // including interleaved draws that do not bind the bindless set themselves.
    e.st_.stages[fs] = &fragment;
    fragment.shader.color_outputs = 1u << 1;
    e.st_.masks.masks = 0xf0;
    VkClearAttachment color{};
    color.aspectMask = VK_IMAGE_ASPECT_COLOR_BIT;
    color.colorAttachment = 1;
    VkClearRect rect{{{0, 0}, {256, 256}}, 0, 1};
    for (unsigned i = 0; i < 128; ++i) {
        ++e.draws_;
        if (i == 0 || (i % 2 == 0)) {
            if (!e.bindless_set(stages, VK_NULL_HANDLE, &targets)) return 25;
            if (i && (!e.in_render_pass_ || e.feedback_copies_.at(&source).version == source.content_version)) return 26;
        }
        if (!e.ensure_render_pass(false, &targets)) return 25;
        vkCmdClearAttachments(e.cmd_, 1, &color, 1, &rect);
        e.note_pass_writes();
    }
    e.nvn_barrier(0x12);
    if (!e.bindless_set(stages, VK_NULL_HANDLE, &targets) || e.feedback_copies_.at(&source).version != source.content_version ||
        read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 0) return 27;
    ++e.draws_;
    if (!e.bindless_set(stages, VK_NULL_HANDLE, &targets) || !e.ensure_render_pass(false, &targets)) return 28;
    color.clearValue.color.float32[0] = 1.0f;
    vkCmdClearAttachments(e.cmd_, 1, &color, 1, &rect);
    e.note_pass_writes();
    if (e.sample_source(source, {}, ViewUse::Sampled, targets) != snap ||
        read_byte(*snap, VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 64) != 255) return 29;
    // An explicit in-pass clear_attachment must invalidate same-pass snapshot reuse.
    e.end_render_pass();
    if (!e.bindless_set(stages, VK_NULL_HANDLE, &targets) || !e.ensure_render_pass(false, &targets)) return 30;
    color.clearValue.color.float32[0] = 0.0f;
    e.clear_attachment(1, color, {{0, 0}, {256, 256}});
    if (!e.bindless_set(stages, VK_NULL_HANDLE, &targets) || e.feedback_copies_.at(&source).version != source.content_version)
        return 31;
    // merge_targets must not merge a future color target that overlaps a directly sampled texture.
    {
        Texture other{};
        other.serial = next_texture_serial();
        other.desc = source.desc;
        if (!e.ensure_image(other, e.cmd_)) return 32;
        other.gpu_levels = 1;
        source.gpu_levels = 1;
        cmd::SetRenderTargets only_other{};
        only_other.count = 1;
        only_other.colors[0] = &other;
        cmd::SetRenderTargets both_rt = only_other;
        both_rt.count = 2;
        both_rt.colors[1] = &source;
        CommandList list{};
        list.commands.push_back(cmd::Indirect<cmd::SetRenderTargets>{&both_rt});
        const std::vector<const CommandList*> lists{&list};
        e.run_lists_ = &lists;
        e.cur_list_ = 0;
        e.cur_index_ = 0;
        e.st_.rt = only_other;
        cmd::SetRenderTargets merged{};
        if (!e.merge_targets(&merged) || merged.count != 2 || merged.colors[1] != &source) return 33;
        Resource sample_r{};
        sample_r.kind = Resource::Texture;
        std::vector<Executor::BoundImage> avoid;
        Executor::BoundImage b{&sample_r, Stage::Fragment};
        b.tex = &source;
        avoid.push_back(b);
        cmd::SetRenderTargets filtered{};
        if (e.merge_targets(&filtered, &avoid)) return 34;
        e.run_lists_ = nullptr;
        e.st_.rt = targets;
        e.retire_texture(other);
    }
    e.st_.stages[fs] = nullptr;
    words[2] = UINT32_MAX;
    auto changed = e.bindless_set(stages, VK_NULL_HANDLE, &targets);
    if (!changed || changed == feedback) return 19;
    if (!test_watched_handle_table(e, source)) return 21;
    if (!test_guarded_feedback(e, source, targets)) return 24;

    Texture depth{};
    depth.serial = next_texture_serial();
    depth.desc.target = kTarget2DArray;
    depth.desc.format = 0x35;
    depth.desc.width = depth.desc.height = 32;
    depth.desc.depth = depth.desc.levels = 2;
    if (!e.ensure_image(depth, e.cmd_)) return 11;
    VkImageSubresourceRange sub{depth.aspect, 1, 1, 1, 1};
    VkClearDepthStencilValue value{0.25f, 73};
    vkCmdClearDepthStencilImage(e.cmd_, depth.image, VK_IMAGE_LAYOUT_GENERAL, &value, 1, &sub);
    targets.depth = &depth;
    targets.depth_view.flags = kViewLayers | kViewLevels;
    targets.depth_view.base_level = targets.depth_view.base_layer = 1;
    snap = e.sample_source(depth, {}, ViewUse::Sampled, targets);
    if (!snap || read_byte(*snap, VK_IMAGE_ASPECT_STENCIL_BIT, 1, 1, 0) != 73) return 12;
    e.retire_texture(source);
    e.retire_texture(depth);
    return e.feedback_copies_.empty() ? 0 : 13;
}
