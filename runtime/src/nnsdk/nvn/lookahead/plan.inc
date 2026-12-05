// Compiled in the executor TU; all host-side registry reads happen while the submit owns its normal lifetime lock.
namespace forecast {
enum Kind {texture,vertex,index,full_texture};
struct Key {
    uintptr_t address; size_t size; uint64_t serial; Kind kind;
    bool operator==(const Key&)const=default;
};
struct KeyHash { size_t operator()(const Key& k)const {return ((k.address>>3)^(k.size*0x9e3779b185ebca87ULL)^(k.serial*131)^k.kind);} };
struct Ranges {
    std::vector<ahead::Range> v;
    void add(uintptr_t a,size_t n){if(a && n)v.push_back({a,n>UINTPTR_MAX-a?UINTPTR_MAX:a+n});}
    void add(BufferRange r){add(r.address,r.size);}
    void tex(const Texture* t){if(t)add(uintptr_t(t->storage),t->layout.total_size());}
    void pack(){
        std::sort(v.begin(),v.end(),[](auto a,auto b){return a.start<b.start;});
        size_t n=0;
        for(auto range:v){if(n && v[n-1].end>=range.start)v[n-1].end=std::max(v[n-1].end,range.end);else v[n++]=range;}
        v.resize(n);
    }
    auto first(uintptr_t a)const{return std::lower_bound(v.begin(),v.end(),a,[](auto range,auto start){return range.end<=start;});}
    bool contains(uintptr_t a,size_t n)const{auto i=first(a);return i!=v.end() && i->start<=a && n<=i->end-a;}
    bool intersects(ahead::Range r)const{auto i=first(r.start);return i!=v.end() && i->start<r.end;}
};
struct Plan {
    Ranges danger,vertices,indices;
    bool use_summary=false; unsigned compact{},original{};
    std::unordered_set<uint32_t> reads,writes;
    std::unordered_set<uint64_t> texture_serials;
    std::unordered_set<DescriptorPool*> pools;
    void reset(){
        danger.v.clear();vertices.v.clear();indices.v.clear();reads.clear();writes.clear();pools.clear();texture_serials.clear();compact=original=0;
    }
    void targets(const cmd::SetRenderTargets& rt){
        danger.tex(rt.depth);for(int i=0;i<rt.count && i<8;++i)danger.tex(rt.colors[i]);
    }
    void inherit(const QueueState& st){
        targets(st.rt);if(st.texture_pool)pools.insert(st.texture_pool);
        for(auto r:st.vertex_buffers)vertices.add(r);
        for(auto& b:st.bindings){
            for(auto r:b.storage)danger.add(r);
            for(auto r:b.uniforms)danger.add(r);
            for(auto h:b.images)if(h)writes.insert(handle_texture_id(h));
            for(auto h:b.textures)reads.insert(handle_texture_id(h));
            for(auto h:b.combined_textures)reads.insert(handle_texture_id(h));
        }
    }
    void scan(const std::vector<const CommandList*>& lists){
        for(auto* l:lists){
          if(use_summary)if(auto* summary=ahead_lists::find(l)){
            for(auto r:summary->writes)danger.add(r);for(auto r:summary->vertices)vertices.add(r);for(auto r:summary->indices)indices.add(r);
            for(auto t:summary->target)danger.tex(t);for(auto p:summary->pools)if(p)pools.insert(p);
            reads.insert(summary->sampled.begin(),summary->sampled.end());writes.insert(summary->images.begin(),summary->images.end());
            ++compact;continue;
          }
          ++original;
          for(const auto& c:l->commands){
            switch(c.index()){
#define AHEAD_CASE(T) case kCommandIndex<cmd::T>:
                AHEAD_CASE(SetRenderTargets) targets(std::get<cmd::SetRenderTargets>(c));break;
                AHEAD_CASE(CopyBuffer) {auto& x=std::get<cmd::CopyBuffer>(c);danger.add(x.dst,x.size);break;}
                AHEAD_CASE(UpdateBuffer) {auto& x=std::get<cmd::UpdateBuffer>(c);danger.add(x.address,x.size);break;}
                AHEAD_CASE(ClearBuffer) {auto& x=std::get<cmd::ClearBuffer>(c);danger.add(x.address,x.size);break;}
                AHEAD_CASE(ReportCounter) danger.add(std::get<cmd::ReportCounter>(c).address,16);break;
                AHEAD_CASE(ReportValue) danger.add(std::get<cmd::ReportValue>(c).address,4);break;
                AHEAD_CASE(CopyTexture) danger.tex(std::get<cmd::CopyTexture>(c).dst);break;
                AHEAD_CASE(CopyBufferToTexture) danger.tex(std::get<cmd::CopyBufferToTexture>(c).dst);break;
                AHEAD_CASE(ClearTexture) danger.tex(std::get<cmd::ClearTexture>(c).texture);break;
                AHEAD_CASE(BindStorageBuffer) danger.add(std::get<cmd::BindStorageBuffer>(c).range);break;
                AHEAD_CASE(BindUniformBuffers) for(auto r:std::get<cmd::BindUniformBuffers>(c).ranges)danger.add(r);break;
                AHEAD_CASE(BindVertexBuffers) for(auto r:std::get<cmd::BindVertexBuffers>(c).ranges)vertices.add(r);break;
                AHEAD_CASE(SetPools) {auto& x=std::get<cmd::SetPools>(c);if(x.textures)pools.insert(x.textures);break;}
                AHEAD_CASE(BindImage) {auto h=std::get<cmd::BindImage>(c).handle;if(h)writes.insert(handle_texture_id(h));break;}
                AHEAD_CASE(BindTexture) reads.insert(handle_texture_id(std::get<cmd::BindTexture>(c).handle));break;
                AHEAD_CASE(Draw) {auto& x=std::get<cmd::Draw>(c);if(x.index_type>=0 && x.count>0)
                    indices.add(x.index_address,uint64_t(x.count)*index_size(x.index_type));break;}
                default:break;
#undef AHEAD_CASE
            }
        }
        }
        for(auto* p:pools){
            auto entries=p->texture_snapshot();
            for(auto id:writes)if(id<entries->size())danger.tex((*entries)[id].texture);
            for(auto id:reads)if(id<entries->size()){auto t=(*entries)[id].texture;if(t)texture_serials.insert(t->serial);}
        }
        vertices.pack();indices.pack();danger.pack();
    }
    bool includes(const Key& k)const{
        if(k.kind==texture || k.kind==full_texture)return texture_serials.contains(k.serial);
        return (k.kind==vertex?vertices:indices).contains(k.address,k.size);
    }
};
}

