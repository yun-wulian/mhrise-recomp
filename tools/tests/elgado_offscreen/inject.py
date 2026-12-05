def insert(src,needle,new):
    if src.count(needle)!=1:raise RuntimeError(needle)
    return src.replace(needle,new)
def survey2(s):
    s=survey(s)
    n='                elgado_survey::counted=true;'
    return insert(s,n,'''                if(vs->print==0xfd05188759f764deull){
                    static unsigned dumped=0;
                    if(!dumped++){
                        FILE* out=fopen("hot-source.spv","wb");
                        if(!out || fwrite(vs->shader.spirv.data(),4,vs->shader.spirv.size(),out)!=vs->shader.spirv.size() || fclose(out))abort();
                    }
                    fprintf(elgado_survey::f,"U %zx",size_t(l.pipeline));
                    for(size_t j=0;j<dynamic_offsets.size();j++){
                        const Resource& b=*survey_buffers.at(j);fprintf(elgado_survey::f," %d,%u,%u,%llx,%llu,%u",
                           int(b.kind),b.binding,b.cbuf_index,
                           (unsigned long long)contents[2*j],(unsigned long long)contents[2*j+1],dynamic_offsets[j]);}
                    fprintf(elgado_survey::f,"\\n");
                }
'''+n)
def stage(original, vk_source, variant=False,packed=False,live=False):
    import inject_stage
    if live:
        import inject_live
        s=inject_live.inject(original)
    else:s=inject_stage.inject(original)
    variant=variant or packed
    s='#include "metadata.h"\n'+(f'#include "{("packed" if packed else "variant")}.h"\n' if variant else '')+s
    s+='\nextern "C" void elgado_attach(nvn::VkContext& c){elmeta::attach(c);'+('elvariant::install(c);' if variant else '')+'}\n'
    anchor='    if (p != bound_graphics_) {'
    s=insert(s,anchor,'''    if(nvn::depth_stage::controller().recording(cmd_)){
        elmeta::metadata(p,vertex_inputs,vs->print==0xfd05188759f764deull,writes_storage);
    }
'''+anchor)
    if variant:
        anchor='    vkCmdBindDescriptorSets(cmd_, VK_PIPELINE_BIND_POINT_GRAPHICS, l.pipeline, 0,'
        if packed:
            point='    // Trozos de `chunk` bytes'
            s=insert(s,point,'''    const uint8_t* experiment_mapping(VkBuffer b) const {
        for(const auto& c:chunks_)if(c.buffer==b)return c.mapped;
        return nullptr;
    }
'''+point)
        observe=('elvariant::observe(p,set,dynamic,contents,dynamic_offsets,contents.size()>=4?staging_->experiment_mapping(reinterpret_cast<VkBuffer>(contents[2])):nullptr);'
                  if packed else 'elvariant::observe(p,set,dynamic,contents,dynamic_offsets);')
        s=insert(s,anchor,'''    if(nvn::depth_stage::controller().recording(cmd_) && vs->print==0xfd05188759f764deull)
        '''+observe+'''
'''+anchor)
    vks=vk_source
    vks=insert(vks,'    if (const char* probe = getenv("NIER_SONDA_MEMORIA");','    elgado_attach(c);\n    if (const char* probe = getenv("NIER_SONDA_MEMORIA");')
    vks=vks.replace('namespace nvn {','extern "C" void elgado_attach(nvn::VkContext&);\nnamespace nvn {',1)
    if live:s=s.replace('nvn::depth_stage::controller().recording(cmd_)','nvn::live_stage::recording(cmd_)')
    return s,vks

def survey(s):
    # Each draw path invokes push_buffer exactly when it publishes one descriptor.
    # Record the reflected resource at that call, in Vulkan dynamic-offset order.
    start=s.index("void Executor::draw(")
    end=s.index("\nvoid Executor::",start+1)
    draw=s[start:end]
    draw=insert(draw,"    auto push_buffer = [&](VkBuffer buffer,", """    std::vector<const Resource*> survey_buffers;
    auto push_buffer = [&](const Resource& resource, VkBuffer buffer,""")
    point="const Resource& resource, VkBuffer buffer, VkDeviceSize offset, VkDeviceSize size) {"
    draw=insert(draw,point,point+"\n        if (dynamic && elgado_survey::writing) survey_buffers.push_back(&resource);")
    if "push_buffer(" not in draw:
        raise ValueError("Missing draw buffer publications")
    draw=draw.replace("push_buffer(","push_buffer(r,")
    s=s[:start]+draw+s[end:]
    pos=s.index('namespace nvn {')
    s=s[:pos]+'''namespace elgado_survey {
    static FILE *f=nullptr; static uint64_t frame=~0ull,until=0;static unsigned pass=0;static bool writing=false;
    static void start(uint64_t fr,int colors,int depth,int w,int h,int sample,int ld,int store,int sld,int sstore){
        if(fr!=frame){frame=fr;pass=0;if(!f&&access("survey.arm",F_OK)==0){
           unlink("survey.arm");f=fopen("survey.tsv","w");until=fr+6;}
           if(f&&fr>=until){fclose(f);f=nullptr;} }
        ++pass;writing=f&&colors==0;
        if(writing)fprintf(f,"P %llu %u %d %d %d %d %d %d %d %d\\n",(unsigned long long)fr,pass,depth,w,h,sample,ld,store,sld,sstore);
    }
    static bool counted=false;
    }\n'''+s[pos:]
    s=insert(s,'    vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);','''    const auto &es_ops=fallback?defaults:ops;
    elgado_survey::start(frame_,rt.count,int(depth),width,height,samples,es_ops.depth_load,es_ops.depth_store,es_ops.stencil_load,es_ops.stencil_store);
    vkCmdBeginRenderPass(cmd_, &bi, VK_SUBPASS_CONTENTS_INLINE);''')
    s=insert(s,'    vkCmdEndRenderPass(cmd_);','    elgado_survey::writing=false;\n    vkCmdEndRenderPass(cmd_);')
    s=insert(s,'    // 6. Dibujar.','    elgado_survey::counted=false;\n    // 6. Dibujar.')
    a='''        if (multi && count_buf && indices)
            context.draw_indexed_indirect_count(cmd_, gpu_args, gpu_args_offset, count_buf, count_offset,
                                              static_cast<uint32_t>(d.max_draws), stride);'''
    s=insert(s,a,'''        if (multi && count_buf && indices) {
            if(elgado_survey::writing){
                uint64_t geom=uint64_t(bound_index_)^bound_index_offset_^bound_index_type_,nonubo=0,offsets=0;
                for(unsigned k=0;k<16;k++)if((vertex_inputs>>k)&1){
                    geom=geom*0x9e3779b97f4a7c15ull+uint64_t(bound_vb_buf_[k]);geom=geom*0x9e3779b97f4a7c15ull+bound_vb_off_[k];}
                for(size_t n=0;n<dynamic_offsets.size();++n){auto off=dynamic_offsets[n];offsets=offsets*0x9e3779b97f4a7c15ull+off;
                    if(survey_buffers.at(n)->kind!=Resource::UniformBuffer)nonubo=nonubo*0x9e3779b97f4a7c15ull+off;}
                const auto raster=hash_bytes(&bound_dynamic_,sizeof(bound_dynamic_),bound_vertex_input_);
                fprintf(elgado_survey::f,"D %zx %zx %zx %llx %llx %llx %llx %d %d %d %llx %llx %zu %u %zu %zu\\n",
                   size_t(p),size_t(set),size_t(bindless),(unsigned long long)geom,(unsigned long long)raster,
                   (unsigned long long)offsets,(unsigned long long)nonubo,int(dynamic),int(writes_storage),d.max_draws,
                   (unsigned long long)vs->print,(unsigned long long)(st_.stages[4]?st_.stages[4]->print:0),size_t(gpu_args),stride,size_t(count_buf),dynamic_offsets.size());
                elgado_survey::counted=true;
            }
            context.draw_indexed_indirect_count(cmd_,gpu_args,gpu_args_offset,count_buf,count_offset,static_cast<uint32_t>(d.max_draws),stride);
        }''')
    s=insert(s,'    prof_mark(5, prof_t);','    if(elgado_survey::writing&&!elgado_survey::counted)fprintf(elgado_survey::f,"X\\n");\n    prof_mark(5, prof_t);')
    return s
