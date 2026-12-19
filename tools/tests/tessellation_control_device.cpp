// Link against eden_shader and sirit with the renderer's compiler flags.
#include "shader_recompiler/backend/spirv/spirv_emit_context.h"
#include "shader_recompiler/frontend/ir/program.h"
#include <cstdio>

static bool defines_invocation_id(Shader::Stage stage, bool explicit_read) {
    Shader::IR::Program program{};
    program.stage = stage;
    program.output_vertices = 3;
    program.info.uses_invocation_id = explicit_read;
    Shader::Profile profile{};
    Shader::RuntimeInfo runtime{};
    Shader::Backend::Bindings bindings{};
    Shader::Backend::SPIRV::EmitContext context(profile, runtime, program, bindings);
    return context.invocation_id.value != 0;
}

int main() {
    using Shader::Stage;
    // Even a write-only control shader needs an ID for OutputAccessChain.
    if (!defines_invocation_id(Stage::TessellationControl, false)) {
        puts("Missing invocation ID for implicit per-vertex output indexing");
        return 1;
    }
    if (!defines_invocation_id(Stage::TessellationControl, true)) return 2;
    if (defines_invocation_id(Stage::VertexB, false)) return 3;
    puts("Tessellation invocation inputs passed");
}
