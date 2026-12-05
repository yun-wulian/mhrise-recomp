"""Inject the depth A/B bridge into a lab copy of the current NVN executor."""
from pathlib import Path
import argparse

HERE = Path(__file__).resolve().parent

def inject(source: str) -> str:
    def insert(old, new):
        nonlocal source
        if source.count(old) != 1:
            raise ValueError(f"depth experiment expected one insertion point: {old!r}")
        source = source.replace(old, new)

    insert('#include "nnsdk/nvn/astc.h"', '#include "' + (HERE / "depth_bridge.h").as_posix() +
           '"\n#include "nnsdk/nvn/astc.h"')
    insert('    vkBeginCommandBuffer(cmd_, &bi);', '''    nvn::depth_stage::controller().opening(cmd_, frame_);
    vkBeginCommandBuffer(cmd_, &bi);''')
    insert('    vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);', '''    if (n == 1 && slots[0] == -1 && depth == VK_FORMAT_D24_UNORM_S8_UINT &&
        targets[0]->vk_format == VK_FORMAT_D24_UNORM_S8_UINT &&
        samples == VK_SAMPLE_COUNT_1_BIT && nvn::depth_stage::controller().enabled()) {
        auto& stage = nvn::depth_stage::controller();
        const uint64_t gate_start = nvn::depth_stage::thread_ns();
        if (stage.select(cmd_, frame_, {width, height})) {
            const auto& actual_ops = fallback ? defaults : ops;
            nvn::depth_stage::Pass p{};
            p.frame = frame_;
            p.image = targets[0]->image;
            p.format = depth;
            p.range = target_specs[0].range;
            p.extent = {width, height};
            p.samples = samples;
            p.begin = bi;
            p.depth_load = actual_ops.depth_load; p.depth_store = actual_ops.depth_store;
            p.stencil_load = actual_ops.stencil_load; p.stencil_store = actual_ops.stencil_store;
            p.writes = (scan ? scan->ds_written : targets[0]->aspect) | clear_aspects[0];
            stage.before(*vk(), cmd_, p, gate_start);
        }
    }
    vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);
    nvn::depth_stage::controller().start(cmd_);''')
    insert('    vkCmdEndRenderPass(cmd_);', '''    auto& depth_ab = nvn::depth_stage::controller();
    depth_ab.stop(cmd_);
    vkCmdEndRenderPass(cmd_);
    if (depth_ab.finish(*vk(), cmd_)) {
        // Replay restores the recorded final graphics state. Force NVN's next
        // graphics draw to rebind as it does on a fresh command buffer as well.
        bound_graphics_ = VK_NULL_HANDLE;
        bound_set1_ = VK_NULL_HANDLE;
        bound_set1_layout_ = VK_NULL_HANDLE;
        dynamic_valid_ = false;
        memset(bound_vb_buf_, 0, sizeof bound_vb_buf_);
        bound_index_ = VK_NULL_HANDLE;
    }''')
    insert('    const auto result = vkWaitForFences(vk()->device, 1, &f.fence, VK_TRUE, UINT64_MAX);',
           '''    const auto result = vkWaitForFences(vk()->device, 1, &f.fence, VK_TRUE, UINT64_MAX);
    nvn::depth_stage::controller().retire(f.cmd, result);''')
    insert('''    if (r != VK_SUCCESS) {
        f.fence_copy = {};
        NVN_LOG("vkQueueSubmit:''', '''    if (r != VK_SUCCESS) {
        nvn::depth_stage::controller().retire(f.cmd, r, true);
        f.fence_copy = {};
        NVN_LOG("vkQueueSubmit:''')
    return source

if __name__ == "__main__":
    parser = argparse.ArgumentParser()
    parser.add_argument("source", type=Path)
    parser.add_argument("output", type=Path)
    args = parser.parse_args()
    if args.source.resolve()==args.output.resolve():
        parser.error("supply separate input and output paths")
    args.output.write_text(inject(args.source.read_text(encoding="utf-8")), encoding="utf-8", newline="\n")
