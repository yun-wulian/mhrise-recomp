"""Inject single-render ABBA measurement into an experimental executor copy."""
from pathlib import Path
HERE = Path(__file__).resolve().parent

def inject(source):
    def put(needle, code):
        nonlocal source
        if source.count(needle) != 1:
            raise ValueError(needle)
        source = source.replace(needle, code)
    anchor = '#include "nnsdk/nvn/astc.h"'
    put(anchor, '#include "' + (HERE/'live_mode.h').as_posix() + '"\n' + anchor)
    anchor = '    vkBeginCommandBuffer(cmd_, &bi);'
    put(anchor, '    nvn::live_stage::controller().opening(cmd_,frame_);\n' + anchor)
    anchor = '    vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);'
    put(anchor, '''    const auto& live_ops = fallback ? defaults : ops;
    const auto& live_range = target_specs[0].range;
    const bool live_target = n==1 && slots[0]==-1 && depth==VK_FORMAT_D24_UNORM_S8_UINT &&
        targets[0]->vk_format==depth && samples==VK_SAMPLE_COUNT_1_BIT && width==1280 && height==720 &&
        live_range.layerCount==1 && live_range.levelCount==1 &&
        (live_range.aspectMask & (VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT))==(VK_IMAGE_ASPECT_DEPTH_BIT|VK_IMAGE_ASPECT_STENCIL_BIT) &&
        bi.renderArea.offset.x==0 && bi.renderArea.offset.y==0 &&
        bi.renderArea.extent.width==width && bi.renderArea.extent.height==height &&
        live_ops.depth_load==VK_ATTACHMENT_LOAD_OP_CLEAR && live_ops.stencil_load==VK_ATTACHMENT_LOAD_OP_CLEAR &&
        live_ops.depth_store==VK_ATTACHMENT_STORE_OP_STORE && live_ops.stencil_store==VK_ATTACHMENT_STORE_OP_STORE;
    if (!live_target || !nvn::live_stage::controller().begin(*vk(),cmd_,frame_,bi))
        vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);''')
    anchor = '    vkCmdEndRenderPass(cmd_);'
    put(anchor, '    if(!nvn::live_stage::controller().end(cmd_))\n    '+anchor)
    anchor = '    if (writes_storage) storage_since_barrier_ = true;'
    put(anchor,'    nvn::live_stage::controller().draw(cmd_,multi && count_buf && indices,writes_storage);\n'+anchor)
    anchor='    const auto result = vkWaitForFences(vk()->device, 1, &f.fence, VK_TRUE, UINT64_MAX);'
    put(anchor,anchor+'\n    nvn::live_stage::controller().retire(f.cmd,result);')
    anchor='    if (r != VK_SUCCESS) {\n        f.fence_copy = {};\n        NVN_LOG("vkQueueSubmit:'
    put(anchor,anchor.replace('        f.fence_copy', '        nvn::live_stage::controller().retire(f.cmd,r);\n        f.fence_copy'))
    return source
