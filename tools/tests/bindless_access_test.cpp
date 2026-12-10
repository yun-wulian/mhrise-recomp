// Host regression for the SPIR-V reflection and same-pass snapshot reuse used by the attachment resolver.
#include "../../runtime/src/nnsdk/nvn/bindless_access.h"
#include <spirv-tools/libspirv.hpp>
#include <cstdlib>
#include <cstring>
#include <iostream>
#include <string>

namespace {
const std::string module = R"(
OpCapability Shader
OpCapability SampledImageArrayDynamicIndexing
%gl = OpExtInstImport "GLSL.std.450"
OpMemoryModel Logical GLSL450
OpEntryPoint Fragment %main "main"
OpExecutionMode %main OriginUpperLeft
OpDecorate %records ArrayStride 16
OpMemberDecorate %block 0 Offset 0
OpDecorate %block Block
OpDecorate %ubo DescriptorSet 0
OpDecorate %ubo Binding 19
OpDecorate %textures DescriptorSet 1
OpDecorate %textures Binding 37
%void = OpTypeVoid
%fn = OpTypeFunction %void
%u = OpTypeInt 32 0
%bool = OpTypeBool
%f = OpTypeFloat 32
%vec = OpTypeVector %u 4
%zero = OpConstant %u 0
%two = OpConstant %u 2
%three = OpConstant %u 3
%four = OpConstant %u 4
%five = OpConstant %u 5
%seven = OpConstant %u 7
%eight = OpConstant %u 8
%sixteen = OpConstant %u 16
%mask = OpConstant %u 65536
%records = OpTypeArray %vec %sixteen
%block = OpTypeStruct %records
%up = OpTypePointer Uniform %block
%uv = OpTypePointer Uniform %vec
%ubo = OpVariable %up Uniform
%image = OpTypeImage %f 2D 0 0 0 1 Unknown
%sam = OpTypeSampledImage %image
%texarray = OpTypeArray %sam %eight
%tp = OpTypePointer UniformConstant %texarray
%sp = OpTypePointer UniformConstant %sam
%textures = OpVariable %tp UniformConstant
%main = OpFunction %void None %fn
%entry = OpLabel
%p = OpAccessChain %uv %ubo %zero %zero
%v = OpLoad %vec %p
%idx = OpCompositeExtract %u %v 0
%base = OpShiftLeftLogical %u %idx %five
%byte = OpIAdd %u %base %four
%quad = OpShiftRightLogical %u %byte %four
%word = OpShiftRightLogical %u %byte %two
%lane = OpBitwiseAnd %u %word %three
%ptr = OpAccessChain %uv %ubo %zero %quad
%row = OpLoad %vec %ptr
%flags = OpVectorExtractDynamic %u %row %lane
%bits = OpBitwiseAnd %u %flags %mask
%cond = OpINotEqual %bool %bits %zero
%logical = OpShiftRightLogical %u %base %five
%slot = OpExtInst %u %gl UMin %logical %seven
OpSelectionMerge %end None
OpBranchConditional %cond %active %end
%active = OpLabel
%addr = OpAccessChain %sp %textures %slot
%tex = OpLoad %sam %addr
OpBranch %end
%end = OpLabel
OpReturn
OpFunctionEnd
)";

std::string change(const std::string& from, const std::string& to) {
    auto s = module;
    s.replace(s.find(from), from.size(), to);
    return s;
}
void check(const std::string& s, bool expect, uint32_t bank = 5, uint32_t shift = 5) {
    spvtools::SpirvTools tools(SPV_ENV_VULKAN_1_1);
    tools.SetMessageConsumer([](auto, auto, const auto&, const char* message) { std::cerr << message << '\n'; });
    nvnshader::Translated shader;
    shader.has_bindless_set = true;
    if (!tools.Assemble(s, &shader.spirv) || !tools.Validate(shader.spirv)) std::abort();
    nvnshader::Resource u{};
    u.kind = u.UniformBuffer; u.binding = 19; u.cbuf_index = bank;
    auto r = u;
    r.kind = r.Texture; r.set = 1; r.binding = 37; r.cbuf_index = 5; r.count = 8; r.size_shift = shift;
    shader.resources = {u, r};
    const auto g = nvn::reflect_bindless_guards(shader);
    if (expect ? (g.size() != 1 || g[0].offset != 4 || g[0].mask != 65536 || g[0].binding != 37 ||
                  g[0].uniform_binding != 19 || g[0].shift != 5) : !g.empty()) std::abort();
    if (!expect) return;
    uint8_t data[256]{};
    const uint32_t enabled = 65536;
    memcpy(data + 2 * 32 + 4, &enabled, 4);
    if (!g[0].inactive(data, sizeof data, 0, 2, 8) || g[0].inactive(data, sizeof data, 1, 2, 8) ||
        g[0].inactive(data, sizeof data, 7, 1, 8) || g[0].inactive(data, 39, 1, 1, 8) ||
        !g[0].inactive(data, 40, 1, 1, 8) || g[0].inactive(data, sizeof data, ~0u, 2, 8)) std::abort();
    uint32_t index = ~0u, word = 0;
    if (std::string(g[0].blocking_record(data, sizeof data, 1, 3, 8, &index, &word)) != "mask-set" ||
        index != 2 || word != enabled ||
        std::string(g[0].blocking_record(data, sizeof data, 6, 2, 8)) != "clamped-tail" ||
        std::string(g[0].blocking_record(data, 39, 1, 1, 8)) != "short-upload") std::abort();
}
}  // namespace

int main() {
    nvn::BindlessSnapshotUse use{};
    if (use.matches(0, 0)) std::abort();
    use = {7, 100};
    for (uint64_t draw = 1; draw <= 128; ++draw) {
        const auto before = 99 + draw;
        if (!use.matches(7, before)) std::abort();
        // Raster writes in the same barrier-free epoch advance the tracked version,
        // including draws that did not bind this snapshot themselves.
        use.raster_write(7, before, before + 1);
    }
    if (!use.matches(7, 228) || use.matches(8, 228)) std::abort();
    use.raster_write(8, 228, 229);  // a visibility boundary intervened
    use.raster_write(7, 229, 230);  // a clear, storage write, or upload skipped version 228 -> 229
    if (use.matches(7, 229) || use.matches(7, 230) || use.matches(8, 229)) std::abort();
    check(module, true);
    // Commutative operand orderings for UMin, BitwiseAnd, INotEqual.
    check(change("%logical %seven", "%seven %logical"), true);
    check(change("%flags %mask", "%mask %flags"), true);
    check(change("%bits %zero", "%zero %bits"), true);
    check(change("OpINotEqual", "OpIEqual"), false);
    check(change("OpReturn", "%unguarded = OpAccessChain %sp %textures %slot\nOpReturn"), false);
    check(change("%byte %two", "%base %two"), false);
    check(change("%base %four\n%quad", "%base %mask\n%quad"), false);
    check(change("%logical %seven", "%idx %seven"), false);
    check(change("%logical %seven", "%logical %three"), false);
    check(change("ArrayStride 16", "ArrayStride 32"), false);
    check(change("%block Block", "%block BufferBlock"), false);
    check(change("%addr = OpAccessChain", "%extra = OpAccessChain %sp %textures %slot\n%addr = OpAccessChain"), true);
    const std::string merge =
        "%choice = OpIEqual %bool %idx %zero\nOpSelectionMerge %join None\nOpBranchConditional %choice %left %right\n"
        "%left = OpLabel\nOpBranch %join\n%right = OpLabel\nOpBranch %join\n%join = OpLabel\n"
        "%merged = OpPhi %u %flags %left ";
    check(change("%bits = OpBitwiseAnd %u %flags", merge + "%flags %right\n%bits = OpBitwiseAnd %u %merged"), true);
    check(change("%bits = OpBitwiseAnd %u %flags", merge + "%idx %right\n%bits = OpBitwiseAnd %u %merged"), false);
    check(module, false, 6);
    check(module, false, 5, 6);
    std::cout << "bindless access tests passed\n";
}
