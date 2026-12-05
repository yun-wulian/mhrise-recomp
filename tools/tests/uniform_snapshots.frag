#version 450
layout(binding = 0, std140) uniform Driver { uvec4 words[18]; } c0;
layout(binding = 1, std140) uniform Constants { uvec4 word; } c1;
#ifdef SHORT_PREFIX
layout(binding = 2, std140) uniform Handles { uvec4 words[26]; } c2;
#else
layout(binding = 2, std140) uniform Handles { uvec4 words[112]; } c2;
#endif
layout(binding = 3, std140) uniform Guest { uvec4 word; } c3;
layout(location = 0) out uvec4 pixel;

void main() {
    uint handle = 0;
    switch (int(gl_FragCoord.x) & 3) {
    case 0: handle = c2.words[2].x; break;   // low combined slot 0
    case 1: handle = c2.words[22].z; break;  // texture slot 0
#ifdef SHORT_PREFIX
    case 2: handle = c2.words[22].z; break;
#else
    case 2: handle = c2.words[86].z; break;  // sampler slot 0
#endif
    case 3: handle = c2.words[2].y; break;   // padding
    }
    pixel = uvec4(c0.words[17].z, c1.word.x, handle, c3.word.x);
}
