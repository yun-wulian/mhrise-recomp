#include "bindless_access.h"

#include <cstring>
#include <optional>
#include <unordered_map>
#include "source/opt/build_module.h"
#include "source/opt/ir_context.h"
#include "spirv/unified1/GLSL.std.450.h"

namespace nvn {
namespace {
using namespace spvtools::opt;
using Resource = nvnshader::Resource;
using Word = std::optional<uint32_t>;

class AccessAnalysis {
public:
    explicit AccessAnalysis(IRContext& ctx) : ctx(ctx) {}

    // Resolve by set/binding, not debug names. Duplicate variables with the
    // same binding could give the shader another way to read the descriptor.
    Instruction* variable(uint32_t set, uint32_t binding) {
        Instruction* match = nullptr;
        for (auto& var : ctx.module()->types_values()) {
            if (var.opcode() != SpvOpVariable || !decorated(var.result_id(), SpvDecorationBinding, binding) ||
                !decorated(var.result_id(), SpvDecorationDescriptorSet, set)) continue;
            if (match) return nullptr;
            match = &var;
        }
        return match;
    }

    bool packed_ubo(Instruction* var) {
        if (!var || arg(var, 0) != SpvStorageClassUniform) return false;
        auto ptr = def(var->type_id(), SpvOpTypePointer);
        auto block = def(arg(ptr, 1), SpvOpTypeStruct);
        if (!block || block->NumInOperands() != 1) return false;
        bool at_zero = false, uniform_block = false;
        for (auto dec : ctx.get_decoration_mgr()->GetDecorationsFor(block->result_id(), false)) {
            if (dec->opcode() == SpvOpDecorate && arg(dec, 1) == SpvDecorationBlock) uniform_block = true;
            if (dec->opcode() == SpvOpMemberDecorate && arg(dec, 1) == 0 &&
                arg(dec, 2) == SpvDecorationOffset && arg(dec, 3) == 0) at_zero = true;
        }
        auto array = def(arg(block, 0), SpvOpTypeArray);
        auto vec = def(arg(array, 0), SpvOpTypeVector);
        return uniform_block && at_zero && array && decorated(array->result_id(), SpvDecorationArrayStride, 16) &&
               arg(vec, 1) == 4 && uint32_type(arg(vec, 0));
    }

    std::optional<BindlessGuard> analyze(Instruction* array, Instruction* ubo, const Resource& r, uint32_t uniform_binding) {
        auto* ptr = def(array->type_id(), SpvOpTypePointer);
        auto* type = def(arg(ptr, 1), SpvOpTypeArray);
        if (arg(array, 0) != SpvStorageClassUniformConstant || !type || constant(arg(type, 1)) != r.count ||
            !def(arg(type, 0), SpvOpTypeSampledImage)) return {};
        std::optional<BindlessGuard> guard;
        bool valid = ctx.get_def_use_mgr()->WhileEachUser(array, [&](Instruction* use) {
            switch (use->opcode()) {
            case SpvOpName: case SpvOpDecorate: case SpvOpEntryPoint: return true;
            case SpvOpAccessChain: case SpvOpInBoundsAccessChain: break;
            default: return false;
            }
            if (use->NumInOperands() != 2 || arg(use, 0) != array->result_id()) return false;
            auto candidate = access_guard(use, ubo, r, uniform_binding);
            if (!candidate || (guard && (candidate->offset != guard->offset || candidate->mask != guard->mask))) return false;
            guard = candidate;
            return true;
        });
        return valid ? guard : std::nullopt;
    }

private:
    IRContext& ctx;
    static uint32_t arg(const Instruction* i, unsigned n) {
        return i && n < i->NumInOperands() ? i->GetSingleWordInOperand(n) : 0;
    }
    Instruction* def(uint32_t id, SpvOp op) {
        auto* i = id ? ctx.get_def_use_mgr()->GetDef(id) : nullptr;
        return i && i->opcode() == op ? i : nullptr;
    }
    bool uint32_type(uint32_t id) {
        auto* t = def(id, SpvOpTypeInt);
        return t && arg(t, 0) == 32 && arg(t, 1) == 0;
    }
    Word constant(uint32_t id) {
        auto* c = def(id, SpvOpConstant);
        if (!c || !uint32_type(c->type_id())) return {};
        return arg(c, 0);
    }
    bool decorated(uint32_t id, SpvDecoration kind, uint32_t value) {
        for (auto* d : ctx.get_decoration_mgr()->GetDecorationsFor(id, false))
            if (d->opcode() == SpvOpDecorate && arg(d, 1) == kind && arg(d, 2) == value) return true;
        return false;
    }
    uint32_t binary_lhs(uint32_t id, SpvOp op, uint32_t literal) {
        const auto* i = def(id, op);
        return i && uint32_type(i->type_id()) && constant(arg(i, 1)) == literal ? arg(i, 0) : 0;
    }
    // Commutative binary op with one known constant operand.
    uint32_t commutative_other(const Instruction* i, uint32_t literal) {
        if (!i) return 0;
        if (constant(arg(i, 1)) == literal) return arg(i, 0);
        if (constant(arg(i, 0)) == literal) return arg(i, 1);
        return 0;
    }

    // Match the translator's 16-byte UBO vector load and four-byte lane selection.
    // Both must address the same byte expression relative to this element's base.
    Word load_offset(uint32_t value, uint32_t ubo, uint32_t base) {
        auto* extract = def(value, SpvOpVectorExtractDynamic);
        auto* load = def(arg(extract, 0), SpvOpLoad);
        auto* address = def(arg(load, 0), SpvOpAccessChain);
        if (!address || address->NumInOperands() != 3 || arg(address, 0) != ubo || constant(arg(address, 1)) != 0)
            return {};
        auto byte = binary_lhs(arg(address, 2), SpvOpShiftRightLogical, 4);
        auto lane = commutative_other(def(arg(extract, 1), SpvOpBitwiseAnd), 3);
        if (lane && !uint32_type(def(arg(extract, 1), SpvOpBitwiseAnd)->type_id())) lane = 0;
        if (!byte || byte != binary_lhs(lane, SpvOpShiftRightLogical, 2)) return {};
        if (byte == base) return 0;
        auto* add = def(byte, SpvOpIAdd);
        if (!add || !uint32_type(add->type_id())) return {};
        if (arg(add, 0) == base) return constant(arg(add, 1));
        if (arg(add, 1) == base) return constant(arg(add, 0));
        return {};
    }
    Word flag_offset(uint32_t id, uint32_t ubo, uint32_t base, DominatorAnalysis& dom,
                     std::unordered_map<uint32_t, Word>& memo) {
        auto [it, inserted] = memo.emplace(id, std::nullopt);
        if (!inserted) return it->second;  // a loop-carried cycle has no proof
        Word result;
        if (auto* phi = def(id, SpvOpPhi)) {
            if (!dom.Dominates(ctx.get_def_use_mgr()->GetDef(base), phi)) return {};
            for (unsigned i = 0; i < phi->NumInOperands(); i += 2) {
                auto off = flag_offset(arg(phi, i), ubo, base, dom, memo);
                if (!off || (result && result != off)) return {};
                result = off;
            }
        } else {
            result = load_offset(id, ubo, base);
        }
        return memo[id] = result;
    }
    std::optional<BindlessGuard> access_guard(Instruction* use, Instruction* ubo, const Resource& r, uint32_t uniform_binding) {
        // min(base >> shift, count-1). Low bits of base must be zero or the
        // predicate could belong to a different record than the sampled index.
        auto* clamp = def(arg(use, 1), SpvOpExtInst);
        if (!clamp || !uint32_type(clamp->type_id()) || arg(clamp, 1) != GLSLstd450UMin) return {};
        auto* lib = def(arg(clamp, 0), SpvOpExtInstImport);
        if (!lib || lib->GetInOperand(0).AsString() != "GLSL.std.450") return {};
        uint32_t clamped_arg = 0;
        if (constant(arg(clamp, 3)) == r.count - 1) clamped_arg = arg(clamp, 2);
        else if (constant(arg(clamp, 2)) == r.count - 1) clamped_arg = arg(clamp, 3);
        else return {};
        uint32_t base = binary_lhs(clamped_arg, SpvOpShiftRightLogical, r.size_shift);
        if (!binary_lhs(base, SpvOpShiftLeftLogical, r.size_shift)) return {};
        auto* block = ctx.get_instr_block(use);
        auto* dom = ctx.GetDominatorAnalysis(block->GetParent());
        // Only the edge testing a nonzero mask can enter the guarded region.
        for (auto* child = block; child; ) {
            auto* parent = dom->ImmediateDominator(child);
            if (!parent || parent == child || !parent->id()) break;
            auto* br = parent->terminator();
            if (br->opcode() == SpvOpBranchConditional && arg(br, 1) != arg(br, 2) &&
                ctx.cfg()->preds(child->id()).size() == 1) {
                Instruction* cmp = nullptr;
                if (arg(br, 1) == child->id()) cmp = def(arg(br, 0), SpvOpINotEqual);
                if (arg(br, 2) == child->id()) cmp = def(arg(br, 0), SpvOpIEqual);
                const uint32_t tested = commutative_other(cmp, 0);
                if (tested && dom->Dominates(ctx.get_def_use_mgr()->GetDef(base), cmp)) {
                    auto* bits = def(tested, SpvOpBitwiseAnd);
                    if (bits && uint32_type(bits->type_id())) {
                        Word mask = constant(arg(bits, 1));
                        uint32_t flag_id = arg(bits, 0);
                        if (!mask) {
                            mask = constant(arg(bits, 0));
                            flag_id = arg(bits, 1);
                        }
                        if (mask && *mask) {
                            std::unordered_map<uint32_t, Word> memo;
                            auto off = flag_offset(flag_id, ubo->result_id(), base, *dom, memo);
                            if (off && (*off % 4 == 0) && *off <= (1u << r.size_shift) - 4)
                                return BindlessGuard{r.binding, uniform_binding, r.size_shift, *off, *mask};
                        }
                    }
                }
            }
            child = parent;
        }
        return {};
    }
};
}  // namespace

bool BindlessGuard::inactive(const uint8_t* upload, size_t size, uint32_t first, uint32_t count,
                             uint32_t descriptors) const {
    return !blocking_record(upload, size, first, count, descriptors);
}

const char* BindlessGuard::blocking_record(const uint8_t* upload, size_t size, uint32_t first, uint32_t count,
                                          uint32_t descriptors, uint32_t* index, uint32_t* word) const {
    // An out-of-range logical record can clamp to the final descriptor while
    // reading its own flags. No statement about that descriptor follows.
    if (!upload) return "unreadable-upload";
    if (!count || first >= descriptors || count > descriptors - first) return "invalid-range";
    if (count == descriptors - first) return "clamped-tail";
    if ((uint64_t{first + count - 1} << shift) + offset + sizeof(uint32_t) > size) return "short-upload";
    for (uint32_t j = first; j < first + count; ++j) {
        uint32_t flags;
        memcpy(&flags, upload + (size_t{j} << shift) + offset, sizeof flags);
        if (flags & mask) {
            if (index) *index = j;
            if (word) *word = flags;
            return "mask-set";
        }
    }
    return nullptr;
}

std::vector<BindlessGuard> reflect_bindless_guards(const nvnshader::Translated& shader) {
    std::vector<BindlessGuard> result;
    if (!shader.has_bindless_set || shader.spirv.empty()) return result;
    auto ctx = spvtools::BuildModule(SPV_ENV_VULKAN_1_2, nullptr, shader.spirv.data(), shader.spirv.size());
    if (!ctx) return result;
    AccessAnalysis analysis(*ctx);
    for (const auto& r : shader.resources) {
        if (r.set != nvnshader::kBindlessSet || r.kind != Resource::Texture || r.count < 2 ||
            r.size_shift < 2 || r.size_shift >= 16) continue;
        auto* array = analysis.variable(r.set, r.binding);
        if (!array) continue;
        for (const auto& u : shader.resources) {
            if (u.set || u.kind != Resource::UniformBuffer || u.cbuf_index != r.cbuf_index) continue;
            auto* var = analysis.variable(u.set, u.binding);
            if (analysis.packed_ubo(var)) {
                if (auto guard = analysis.analyze(array, var, r, u.binding)) result.push_back(*guard);
            }
            break;
        }
    }
    return result;
}
}  // namespace nvn
