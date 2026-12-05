// Member functions inside the isolated NVN executor. Read classification only on cold dependencies.
bool visible_wait_draw(const cmd::Draw& draw,bool before_render_pass){
    if(!visual_test::enabled() || tracing_face() || (before_render_pass && !pending_clears_.empty()) ||
       (!draw.indirect && !draw.draw_count && draw.count<=0) || !st_.render_enabled)return false;
    const auto* vs=st_.stages[static_cast<int>(Stage::Vertex)];
    const auto* fs=st_.stages[static_cast<int>(Stage::Fragment)];
    if(!vs||!fs||st_.stages[static_cast<int>(Stage::Geometry)]||st_.stages[static_cast<int>(Stage::TessControl)]||
       st_.stages[static_cast<int>(Stage::TessEval)])return false;
    uint32_t ignored=0,exports=0;
    if(!visual_test::certified(vs->cache_key.a,vs->cache_key.b,0,ignored)||
       !visual_test::certified(fs->cache_key.a,fs->cache_key.b,4,exports))return false;
    uint32_t enable=color_write_channels(st_.masks.masks,exports);
    for(int i=0;i<st_.rt.count && i<8;++i)if(st_.rt.colors[i] && ((enable>>(4*i))&15))return true;
    return false;
}
void visible_skipped(const cmd::Draw& draw,const char* reason,uint64_t key=0){
    const auto* vs=st_.stages[static_cast<int>(Stage::Vertex)];
    const auto* fs=st_.stages[static_cast<int>(Stage::Fragment)];
    fprintf(stderr,"COLD_VISIBLE_SKIP frame=%llu reason=%s pso=%016llx vs=%016llx-%016llx fs=%016llx-%016llx vs_gen=%llu fs_gen=%llu colors=%d depth=%u stencil=%u count=%d indirect=%d multi=%d\n",
        (unsigned long long)frame_,reason,(unsigned long long)key,
        (unsigned long long)vs->cache_key.a,(unsigned long long)vs->cache_key.b,(unsigned long long)fs->cache_key.a,(unsigned long long)fs->cache_key.b,
        (unsigned long long)st_.stage_generation[static_cast<int>(Stage::Vertex)],(unsigned long long)st_.stage_generation[static_cast<int>(Stage::Fragment)],
        st_.rt.count,unsigned(st_.depth_stencil.depth_write),unsigned(st_.depth_stencil.stencil_test),draw.count,int(bool(draw.indirect)),int(bool(draw.draw_count)));
}
