// SGSR 1 presents a sampled game or generated frame directly to the swapchain.
// Both frame producers use the present lock. The window retires the targets after draining its queue.
#include "nnsdk/nvn/present_image.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/shaders/spirv.h"
#include <unordered_map>

namespace nvn::sgsr {
namespace {
struct Target {
    VkImageView view = VK_NULL_HANDLE;
    VkFramebuffer framebuffer = VK_NULL_HANDLE;
};

class Pass {
public:
    bool record(VkCommandBuffer cmd, VkImageView src, VkExtent2D in, VkExtent2D viewport, VkImage dst,
                VkFormat format, VkExtent2D screen, VkRect2D rect) {
        if (failed_ || (!pipeline_ && !setup(format))) return false;
        VkFramebuffer fb = framebuffer(dst, format, screen);
        if (!fb) return fail("swapchain framebuffer");
        const auto& [at, out] = rect;
        VkClearValue black{};
        VkRenderPassBeginInfo rb{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
        rb.renderPass = pass_;
        rb.framebuffer = fb;
        rb.renderArea = {{0, 0}, screen};
        rb.clearValueCount = 1;
        rb.pClearValues = &black;
        vkCmdBeginRenderPass(cmd, &rb, VK_SUBPASS_CONTENTS_INLINE);
        vkCmdBindPipeline(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, pipeline_);
        const VkViewport vp{static_cast<float>(at.x), static_cast<float>(at.y), static_cast<float>(out.width),
                            static_cast<float>(out.height), 0.0f, 1.0f};
        const VkRect2D sc{at, out};
        vkCmdSetViewport(cmd, 0, 1, &vp);
        vkCmdSetScissor(cmd, 0, 1, &sc);
        VkDescriptorImageInfo info{sampler_, src, VK_IMAGE_LAYOUT_GENERAL};
        VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};
        w.dstBinding = 0;
        w.descriptorCount = 1;
        w.descriptorType = VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;
        w.pImageInfo = &info;
        push_(cmd, VK_PIPELINE_BIND_POINT_GRAPHICS, layout_, 0, 1, &w);
        const float iw = static_cast<float>(in.width), ih = static_cast<float>(in.height);
        struct {
            int32_t x, y, w, h;
            float tex[4];
            float scale[2];
        } pc{at.x, at.y, static_cast<int32_t>(out.width), static_cast<int32_t>(out.height), {1.0f / iw, 1.0f / ih, iw, ih},
             {static_cast<float>(viewport.width) / iw, static_cast<float>(viewport.height) / ih}};
        static_assert(sizeof pc == 40);
        vkCmdPushConstants(cmd, layout_, VK_SHADER_STAGE_FRAGMENT_BIT, 0, sizeof pc, &pc);
        vkCmdDraw(cmd, 3, 1, 0, 0);
        vkCmdEndRenderPass(cmd);  // (leaves the image in TRANSFER_DST_OPTIMAL, as the caller had it)
        return true;
    }

    void release(VkImage image) {
        auto it = targets_.find(image);
        if (it == targets_.end()) return;
        const auto device = vk()->device;
        vkDestroyFramebuffer(device, it->second.framebuffer, nullptr);
        vkDestroyImageView(device, it->second.view, nullptr);
        targets_.erase(it);
    }

private:
    bool fail(const char* why) {
        NVN_LOG("SGSR 1 unavailable (%s), using the linear blit\n", why);
        failed_ = true;
        return false;
    }
    bool setup(VkFormat format) {
        VkContext* c = vk();
        if (!c->push_descriptor) return fail("VK_KHR_push_descriptor");
        push_ = reinterpret_cast<PFN_vkCmdPushDescriptorSetKHR>(vkGetDeviceProcAddr(c->device, "vkCmdPushDescriptorSetKHR"));
        if (!push_) return fail("vkCmdPushDescriptorSetKHR");
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};
        si.magFilter = si.minFilter = VK_FILTER_LINEAR;
        si.addressModeU = si.addressModeV = si.addressModeW = VK_SAMPLER_ADDRESS_MODE_CLAMP_TO_EDGE;
        if (vkCreateSampler(c->device, &si, nullptr, &sampler_) != VK_SUCCESS) return fail("vkCreateSampler");
        const VkDescriptorSetLayoutBinding b{0, VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER, 1, VK_SHADER_STAGE_FRAGMENT_BIT,
                                             nullptr};
        VkDescriptorSetLayoutCreateInfo dl{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        dl.flags = VK_DESCRIPTOR_SET_LAYOUT_CREATE_PUSH_DESCRIPTOR_BIT_KHR;
        dl.bindingCount = 1;
        dl.pBindings = &b;
        if (vkCreateDescriptorSetLayout(c->device, &dl, nullptr, &set_layout_) != VK_SUCCESS)
            return fail("vkCreateDescriptorSetLayout");
        const VkPushConstantRange pc{VK_SHADER_STAGE_FRAGMENT_BIT, 0, 40};
        VkPipelineLayoutCreateInfo pl{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        pl.setLayoutCount = 1;
        pl.pSetLayouts = &set_layout_;
        pl.pushConstantRangeCount = 1;
        pl.pPushConstantRanges = &pc;
        if (vkCreatePipelineLayout(c->device, &pl, nullptr, &layout_) != VK_SUCCESS)
            return fail("vkCreatePipelineLayout");

        // Cleared to black (the bars), kept, and left for the caller's HUD copy and present barrier
        VkAttachmentDescription a{};
        a.format = format;
        a.samples = VK_SAMPLE_COUNT_1_BIT;
        a.loadOp = VK_ATTACHMENT_LOAD_OP_CLEAR;
        a.storeOp = VK_ATTACHMENT_STORE_OP_STORE;
        a.stencilLoadOp = VK_ATTACHMENT_LOAD_OP_DONT_CARE;
        a.stencilStoreOp = VK_ATTACHMENT_STORE_OP_DONT_CARE;
        a.initialLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        a.finalLayout = VK_IMAGE_LAYOUT_TRANSFER_DST_OPTIMAL;
        VkAttachmentReference ref{0, VK_IMAGE_LAYOUT_COLOR_ATTACHMENT_OPTIMAL};
        VkSubpassDescription sub{};
        sub.pipelineBindPoint = VK_PIPELINE_BIND_POINT_GRAPHICS;
        sub.colorAttachmentCount = 1;
        sub.pColorAttachments = &ref;
        VkSubpassDependency deps[2]{};
        deps[0].srcSubpass = VK_SUBPASS_EXTERNAL;
        deps[0].dstSubpass = 0;
        deps[0].srcStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;  // (the acquire's wait, and the caller's barrier)
        deps[0].dstStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[0].srcAccessMask = VK_ACCESS_MEMORY_WRITE_BIT;
        deps[0].dstAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        deps[1].srcSubpass = 0;
        deps[1].dstSubpass = VK_SUBPASS_EXTERNAL;
        deps[1].srcStageMask = VK_PIPELINE_STAGE_COLOR_ATTACHMENT_OUTPUT_BIT | VK_PIPELINE_STAGE_FRAGMENT_SHADER_BIT;
        deps[1].dstStageMask = VK_PIPELINE_STAGE_ALL_COMMANDS_BIT;
        deps[1].srcAccessMask = VK_ACCESS_COLOR_ATTACHMENT_WRITE_BIT | VK_ACCESS_SHADER_READ_BIT;
        deps[1].dstAccessMask = VK_ACCESS_MEMORY_READ_BIT | VK_ACCESS_MEMORY_WRITE_BIT;
        VkRenderPassCreateInfo rp{VK_STRUCTURE_TYPE_RENDER_PASS_CREATE_INFO};
        rp.attachmentCount = 1;
        rp.pAttachments = &a;
        rp.subpassCount = 1;
        rp.pSubpasses = &sub;
        rp.dependencyCount = 2;
        rp.pDependencies = deps;
        if (vkCreateRenderPass(c->device, &rp, nullptr, &pass_) != VK_SUCCESS) return fail("vkCreateRenderPass");

        VkShaderModule modules[2]{};
        const uint32_t* code[2] = {k_fsr_present_vert_spv, k_sgsr_present_frag_spv};
        const size_t size[2] = {sizeof k_fsr_present_vert_spv, sizeof k_sgsr_present_frag_spv};
        for (int k = 0; k < 2; k++) {
            VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
            mi.codeSize = size[k];
            mi.pCode = code[k];
            if (vkCreateShaderModule(c->device, &mi, nullptr, &modules[k]) != VK_SUCCESS) {
                if (modules[0]) vkDestroyShaderModule(c->device, modules[0], nullptr);
                return fail("vkCreateShaderModule");
            }
        }
        VkPipelineShaderStageCreateInfo stages[2] = {{VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO},
                                                     {VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO}};
        stages[0].stage = VK_SHADER_STAGE_VERTEX_BIT;
        stages[0].module = modules[0];
        stages[0].pName = "main";
        stages[1].stage = VK_SHADER_STAGE_FRAGMENT_BIT;
        stages[1].module = modules[1];
        stages[1].pName = "main";
        VkPipelineVertexInputStateCreateInfo vin{VK_STRUCTURE_TYPE_PIPELINE_VERTEX_INPUT_STATE_CREATE_INFO};
        VkPipelineInputAssemblyStateCreateInfo ia{VK_STRUCTURE_TYPE_PIPELINE_INPUT_ASSEMBLY_STATE_CREATE_INFO};
        ia.topology = VK_PRIMITIVE_TOPOLOGY_TRIANGLE_LIST;
        VkPipelineViewportStateCreateInfo vs{VK_STRUCTURE_TYPE_PIPELINE_VIEWPORT_STATE_CREATE_INFO};
        vs.viewportCount = vs.scissorCount = 1;
        VkPipelineRasterizationStateCreateInfo rs{VK_STRUCTURE_TYPE_PIPELINE_RASTERIZATION_STATE_CREATE_INFO};
        rs.polygonMode = VK_POLYGON_MODE_FILL;
        rs.cullMode = VK_CULL_MODE_NONE;
        rs.frontFace = VK_FRONT_FACE_COUNTER_CLOCKWISE;
        rs.lineWidth = 1.0f;
        VkPipelineMultisampleStateCreateInfo ms{VK_STRUCTURE_TYPE_PIPELINE_MULTISAMPLE_STATE_CREATE_INFO};
        ms.rasterizationSamples = VK_SAMPLE_COUNT_1_BIT;
        VkPipelineColorBlendAttachmentState blend{};
        blend.colorWriteMask = VK_COLOR_COMPONENT_R_BIT | VK_COLOR_COMPONENT_G_BIT | VK_COLOR_COMPONENT_B_BIT |
                               VK_COLOR_COMPONENT_A_BIT;
        VkPipelineColorBlendStateCreateInfo cb{VK_STRUCTURE_TYPE_PIPELINE_COLOR_BLEND_STATE_CREATE_INFO};
        cb.attachmentCount = 1;
        cb.pAttachments = &blend;
        const VkDynamicState dyn[2] = {VK_DYNAMIC_STATE_VIEWPORT, VK_DYNAMIC_STATE_SCISSOR};
        VkPipelineDynamicStateCreateInfo ds{VK_STRUCTURE_TYPE_PIPELINE_DYNAMIC_STATE_CREATE_INFO};
        ds.dynamicStateCount = 2;
        ds.pDynamicStates = dyn;
        VkGraphicsPipelineCreateInfo gi{VK_STRUCTURE_TYPE_GRAPHICS_PIPELINE_CREATE_INFO};
        gi.stageCount = 2;
        gi.pStages = stages;
        gi.pVertexInputState = &vin;
        gi.pInputAssemblyState = &ia;
        gi.pViewportState = &vs;
        gi.pRasterizationState = &rs;
        gi.pMultisampleState = &ms;
        gi.pColorBlendState = &cb;
        gi.pDynamicState = &ds;
        gi.layout = layout_;
        gi.renderPass = pass_;
        const VkResult r = vkCreateGraphicsPipelines(c->device, VK_NULL_HANDLE, 1, &gi, nullptr, &pipeline_);
        for (VkShaderModule m : modules) vkDestroyShaderModule(c->device, m, nullptr);
        if (r != VK_SUCCESS) return fail("vkCreateGraphicsPipelines");
        NVN_LOG("SGSR 1: direct swapchain pass ready\n");
        return true;
    }

    VkFramebuffer framebuffer(VkImage image, VkFormat format, VkExtent2D screen) {
        auto it = targets_.find(image);
        if (it != targets_.end()) return it->second.framebuffer;
        VkContext* c = vk();
        Target t;
        VkImageViewCreateInfo vi{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        vi.image = image;
        vi.viewType = VK_IMAGE_VIEW_TYPE_2D;
        vi.format = format;
        vi.subresourceRange = {VK_IMAGE_ASPECT_COLOR_BIT, 0, 1, 0, 1};
        if (vkCreateImageView(c->device, &vi, nullptr, &t.view) != VK_SUCCESS) return VK_NULL_HANDLE;
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass = pass_;
        fi.attachmentCount = 1;
        fi.pAttachments = &t.view;
        fi.width = screen.width;
        fi.height = screen.height;
        fi.layers = 1;
        if (vkCreateFramebuffer(c->device, &fi, nullptr, &t.framebuffer) != VK_SUCCESS) {
            vkDestroyImageView(c->device, t.view, nullptr);
            return VK_NULL_HANDLE;
        }
        targets_[image] = t;
        return t.framebuffer;
    }

    bool failed_ = false;
    VkSampler sampler_ = VK_NULL_HANDLE;
    VkDescriptorSetLayout set_layout_ = VK_NULL_HANDLE;
    VkPipelineLayout layout_ = VK_NULL_HANDLE;
    VkRenderPass pass_ = VK_NULL_HANDLE;
    VkPipeline pipeline_ = VK_NULL_HANDLE;
    PFN_vkCmdPushDescriptorSetKHR push_ = nullptr;
    std::unordered_map<VkImage, Target> targets_;
};

Pass rgba, bgra;
}  // namespace

bool record(VkCommandBuffer cmd, VkImageView src, VkExtent2D in, VkExtent2D viewport, VkImage dst,
            VkFormat format, VkExtent2D screen, VkRect2D rect) {
    if (format != VK_FORMAT_R8G8B8A8_UNORM && format != VK_FORMAT_B8G8R8A8_UNORM) return false;
    auto& pass = format == VK_FORMAT_R8G8B8A8_UNORM ? rgba : bgra;
    return pass.record(cmd, src, in, viewport, dst, format, screen, rect);
}

void release(VkImage image) {
    rgba.release(image);
    bgra.release(image);
}
}  // namespace nvn::sgsr
