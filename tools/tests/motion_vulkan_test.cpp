// Link with lsfg/motion.cpp and volk. Runs the built-in generator with no window, APK, game data or model files.
#include "nnsdk/nvn/lsfg/motion.h"
#include "nnsdk/nvn/lsfg/constants.h"
#include <algorithm>
#include <bit>
#include <cmath>
#include <cstdio>
#include <cstdlib>

namespace nvn {
static VkContext ctx;
VkContext* vk() { return &ctx; }
const char* vk_result_name(VkResult r) {
    static char text[32];
    snprintf(text, sizeof text, "VkResult %d", int(r));
    return text;
}
}

static void check(VkResult result) {
    if (result != VK_SUCCESS) {
        fprintf(stderr, "%s\n", nvn::vk_result_name(result));
        std::exit(1);
    }
}

static void barrier(VkCommandBuffer cmd) {
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    b.srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
    b.dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT, VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,
                         0, 1, &b, 0, nullptr, 0, nullptr);
}

static bool run(float quality) {
    auto& c = nvn::ctx;
    constexpr uint32_t w = 321, h = 185, pixels = w * h, bytes = pixels * 4;
    constexpr int shift = 12;
    constexpr VkDeviceSize stride = 256;
    constexpr VkDeviceSize blocks = stride * nvn::lsfg::kUboCount;
    static_assert(blocks < bytes);
    nvn::lsfg::Motion motion;
    std::string why;
    if (!motion.create({w, h}, VK_FORMAT_R8G8B8A8_UNORM, quality, &why)) {
        fprintf(stderr, "Motion::create failed: %s\n", why.c_str());
        return false;
    }
    VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
    bi.size = bytes * 5 + 4 * blocks;
    bi.usage = VK_BUFFER_USAGE_TRANSFER_SRC_BIT | VK_BUFFER_USAGE_TRANSFER_DST_BIT | VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
    VkBuffer buffer;
    check(vkCreateBuffer(c.device, &bi, nullptr, &buffer));
    VkMemoryRequirements req;
    vkGetBufferMemoryRequirements(c.device, buffer, &req);
    VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
    ai.allocationSize = req.size;
    const auto flags = VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT | VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
    while (ai.memoryTypeIndex < c.memory.memoryTypeCount) {
        const auto i = ai.memoryTypeIndex;
        if ((req.memoryTypeBits & (1u << i)) && (c.memory.memoryTypes[i].propertyFlags & flags) == flags) break;
        ++ai.memoryTypeIndex;
    }
    if (ai.memoryTypeIndex == c.memory.memoryTypeCount) std::exit(1);
    VkDeviceMemory memory;
    check(vkAllocateMemory(c.device, &ai, nullptr, &memory));
    check(vkBindBufferMemory(c.device, buffer, memory, 0));
    void* mapped;
    check(vkMapMemory(c.device, memory, 0, VK_WHOLE_SIZE, 0, &mapped));
    auto* data = static_cast<uint32_t*>(mapped) + blocks / sizeof(uint32_t);
    // Stage three LSFG updates on the same queue without a CPU wait, capturing each aligned block.
    std::fill_n(static_cast<uint32_t*>(mapped), blocks / sizeof(uint32_t), 0u);
    // A moving grayscale texture behind a fixed, narrow red HUD line.
    auto scene = [](int x, int y) {
        int v = int(128 + 60 * std::sin(x * .19 + y * .06) + 38 * std::cos(y * .17 - x * .08)
                        + 20 * std::cos(x * .041 + y * .097));
        return uint32_t(v) * 0x010101u | 0xff000000u;
    };
    constexpr uint32_t red = 0xff0000ff;
    for (uint32_t i = 0; i < pixels; ++i) {
        int x = i % w, y = i / w;
        bool hud = x == 160 && y >= 30 && y < 155;
        data[i] = hud ? red : scene(x, y);
        data[pixels + i] = hud ? red : scene(x - shift, y);
    }
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};
    pi.queueFamilyIndex = c.queue_family;
    VkCommandPool pool;
    check(vkCreateCommandPool(c.device, &pi, nullptr, &pool));
    VkCommandBufferAllocateInfo ci{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};
    ci.commandPool = pool;
    ci.commandBufferCount = 1;
    VkCommandBuffer cmd;
    check(vkAllocateCommandBuffers(c.device, &ci, &cmd));
    VkCommandBufferBeginInfo begin{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};
    check(vkBeginCommandBuffer(cmd, &begin));
    for (int k = 1; k <= 3; ++k) {
        nvn::lsfg::update_timestamps(cmd, buffer, stride, k * .25f);
        barrier(cmd);
        VkBufferCopy copy{0, 5 * bytes + k * blocks, blocks};
        vkCmdCopyBuffer(cmd, buffer, buffer, 1, &copy);
        barrier(cmd);
    }
    motion.record_init(cmd);
    VkBufferImageCopy region{};
    region.imageSubresource = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 0, 1};
    region.imageExtent = {w, h, 1};
    for (int n = 0; n < 2; ++n) {
        region.bufferOffset = blocks + n * bytes;
        vkCmdCopyBufferToImage(cmd, buffer, motion.input(n).image, VK_IMAGE_LAYOUT_GENERAL, 1, &region);
        barrier(cmd);
        motion.record_shared(cmd, n);
        barrier(cmd);
    }
    for (int k = 1; k <= 3; ++k) {
        motion.record_time(cmd, k * .25f);
        if (k == 1) motion.record_generate(cmd, 1);
        else motion.record_again(cmd, 1);
        barrier(cmd);
        region.bufferOffset = blocks + (k + 1) * bytes;
        vkCmdCopyImageToBuffer(cmd, motion.output().image, VK_IMAGE_LAYOUT_GENERAL, buffer, 1, &region);
        barrier(cmd);
    }
    VkMemoryBarrier host{VK_STRUCTURE_TYPE_MEMORY_BARRIER};
    host.srcAccessMask = VK_ACCESS_TRANSFER_WRITE_BIT;
    host.dstAccessMask = VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cmd, VK_PIPELINE_STAGE_TRANSFER_BIT, VK_PIPELINE_STAGE_HOST_BIT, 0, 1, &host, 0, nullptr, 0, nullptr);
    check(vkEndCommandBuffer(cmd));
    VkSubmitInfo submit{VK_STRUCTURE_TYPE_SUBMIT_INFO};
    submit.commandBufferCount = 1;
    submit.pCommandBuffers = &cmd;
    check(vkQueueSubmit(c.queue, 1, &submit, VK_NULL_HANDLE));
    check(vkQueueWaitIdle(c.queue));
    bool ok = true;
    for (int k = 1; k <= 3; ++k) {
        auto* saved = data + 5 * pixels + (k - 1) * blocks / 4;
        for (size_t word = 0; word < blocks / 4; ++word) {
            const bool timestamp = word * 4 >= stride && (word * 4) % stride == 28;
            if (saved[word] != (timestamp ? std::bit_cast<uint32_t>(k * .25f) : 0u)) {
                fprintf(stderr, "Wrong LSFG constants at step %d word %zu\n", k, word);
                ok = false;
            }
        }
        int moved = 0, lost = 0, leak = 0, error = 0;
        for (uint32_t i = 0; i < pixels; ++i) {
            const uint32_t rgba = data[(k + 1) * pixels + i];
            int x = i % w, y = i / w;
            if (data[i] == red) {
                if (rgba != red) ++lost;
            } else {
                if (int(rgba & 255) - int((rgba >> 8) & 255) > 32) ++leak;
                if (rgba != data[i] && rgba != data[pixels + i]) ++moved;
                error += std::abs(int(rgba & 255) - int(scene(x - k * shift / 4, y) & 255));
            }
        }
        printf("quality %.2f, t=%.2f: %d interpolated, %d HUD pixels lost, %d red ghosts, MAE %.2f\n",
               quality, k * .25, moved, lost, leak, double(error) / pixels);
        if (lost || leak || moved < int(pixels / 2) || error > int(pixels * 20)) ok = false;
    }
    vkDestroyCommandPool(c.device, pool, nullptr);
    vkUnmapMemory(c.device, memory);
    vkDestroyBuffer(c.device, buffer, nullptr);
    vkFreeMemory(c.device, memory, nullptr);
    return ok;
}

int main() {
    auto& c = nvn::ctx;
    check(volkInitialize());
    VkApplicationInfo app{VK_STRUCTURE_TYPE_APPLICATION_INFO};
    app.apiVersion = VK_API_VERSION_1_1;
    VkInstanceCreateInfo ic{VK_STRUCTURE_TYPE_INSTANCE_CREATE_INFO};
    ic.pApplicationInfo = &app;
    check(vkCreateInstance(&ic, nullptr, &c.instance));
    volkLoadInstance(c.instance);
    uint32_t count = 0;
    check(vkEnumeratePhysicalDevices(c.instance, &count, nullptr));
    std::vector<VkPhysicalDevice> gpus(count);
    check(vkEnumeratePhysicalDevices(c.instance, &count, gpus.data()));
    bool passed = true;
    int tested = 0;
    for (auto gpu : gpus) {
        c.gpu = gpu;
        vkGetPhysicalDeviceProperties(gpu, &c.props);
        vkGetPhysicalDeviceMemoryProperties(gpu, &c.memory);
        if (c.props.apiVersion < VK_API_VERSION_1_1) continue;
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(gpu, &count, families.data());
        c.queue_family = 0;
        while (c.queue_family < count && !(families[c.queue_family].queueFlags & VK_QUEUE_COMPUTE_BIT)) ++c.queue_family;
        if (c.queue_family == count) continue;
        printf("%s\n", c.props.deviceName);
        float priority = 1;
        VkDeviceQueueCreateInfo q{VK_STRUCTURE_TYPE_DEVICE_QUEUE_CREATE_INFO};
        q.queueFamilyIndex = c.queue_family;
        q.queueCount = 1;
        q.pQueuePriorities = &priority;
        VkDeviceCreateInfo dc{VK_STRUCTURE_TYPE_DEVICE_CREATE_INFO};
        dc.queueCreateInfoCount = 1;
        dc.pQueueCreateInfos = &q;
        check(vkCreateDevice(gpu, &dc, nullptr, &c.device));
        vkGetDeviceQueue(c.device, c.queue_family, 0, &c.queue);
        for (float scale : {.25f, .5f, 1.f}) if (!run(scale)) passed = false;
        ++tested;
        vkDestroyDevice(c.device, nullptr);
    }
    vkDestroyInstance(c.instance, nullptr);
    return tested && passed ? 0 : 1;
}
