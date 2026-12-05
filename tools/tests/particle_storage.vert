#version 450
layout(std430, binding=0) coherent readonly buffer Particles { uvec4 records[]; };
#ifdef WRITE_ALIAS
layout(std430, binding=1) coherent buffer OutputSlice { uvec4 output_records[]; };
#endif
layout(location=0) flat out uvec4 words;
void main() {
    ivec2 p = ivec2((gl_VertexIndex << 1) & 2, gl_VertexIndex & 2);
    gl_Position = vec4(vec2(p) * 2.0 - 1.0, 0, 1);
#ifdef WRITE_ALIAS
    output_records[gl_VertexIndex] = uvec4(0xdeadbeefu);
    memoryBarrierBuffer();
    words = records[gl_InstanceIndex + gl_VertexIndex];
#else
    words = records[gl_InstanceIndex];
#endif
}
