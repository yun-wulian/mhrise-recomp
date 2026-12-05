#pragma once
#include "nnsdk/nvn/commands.h"
#include <atomic>
#include <mutex>
#include <unordered_map>
namespace nvn::ahead_lists {
struct Summary {
    std::vector<BufferRange> writes, vertices, indices;
    std::vector<uint32_t> sampled, images;
    std::vector<ResourceRef<Texture>> target;
    std::vector<ResourceRef<DescriptorPool>> pools;
    void clear(){writes.clear();vertices.clear();indices.clear();sampled.clear();images.clear();target.clear();pools.clear();}
    static void range(std::vector<BufferRange>& v,uint64_t a,uint64_t n){
        if(!a || !n)return;
        if(!v.empty()){
            auto& prev=v.back();
            if(a>=prev.address && a-prev.address<=prev.size && n<=UINT64_MAX-(a-prev.address)){
                prev.size=std::max(prev.size,a-prev.address+n);return;
            }
        }
        v.push_back({a,n});
    }
    template<typename T> void add(const T& x){
        if constexpr(std::is_same_v<T,cmd::SetRenderTargets>){target.push_back(x.depth);for(int i=0;i<x.count && i<8;++i)target.push_back(x.colors[i]);}
        else if constexpr(std::is_same_v<T,cmd::CopyBuffer>)range(writes,x.dst,x.size);
        else if constexpr(std::is_same_v<T,cmd::ClearBuffer>||std::is_same_v<T,cmd::UpdateBuffer>)range(writes,x.address,x.size);
        else if constexpr(std::is_same_v<T,cmd::ReportValue>)range(writes,x.address,4);
        else if constexpr(std::is_same_v<T,cmd::ReportCounter>)range(writes,x.address,16);
        else if constexpr(std::is_same_v<T,cmd::CopyTexture>||std::is_same_v<T,cmd::CopyBufferToTexture>)target.push_back(x.dst);
        else if constexpr(std::is_same_v<T,cmd::ClearTexture>)target.push_back(x.texture);
        else if constexpr(std::is_same_v<T,cmd::BindStorageBuffer>)range(writes,x.range.address,x.range.size);
        else if constexpr(std::is_same_v<T,cmd::BindUniformBuffers>){for(auto r:x.ranges)range(writes,r.address,r.size);}
        else if constexpr(std::is_same_v<T,cmd::BindVertexBuffers>){for(auto r:x.ranges)range(vertices,r.address,r.size);}
        else if constexpr(std::is_same_v<T,cmd::SetPools>)pools.push_back(x.textures);
        else if constexpr(std::is_same_v<T,cmd::BindImage>){if(x.handle)images.push_back(handle_texture_id(x.handle));}
        else if constexpr(std::is_same_v<T,cmd::BindTexture>)sampled.push_back(handle_texture_id(x.handle));
        else if constexpr(std::is_same_v<T,cmd::Draw>){if(x.index_type>=0 && x.count>0)range(indices,x.index_address,uint64_t(x.count)*index_size(x.index_type));}
    }
};
inline std::atomic<bool> enabled{};
struct Recorder{const CommandList* list{};size_t seen{};uint64_t generation{};Summary local;};
inline thread_local Recorder recorder;
inline std::mutex guard;
inline std::unordered_map<const CommandList*,std::unique_ptr<Summary>> saved;
inline uint64_t serial{};
inline std::unordered_map<const CommandList*,uint64_t> recording;
inline std::vector<std::unique_ptr<Summary>> pool;
inline void begin(const CommandList* list){
    recorder.list=enabled.load(std::memory_order_relaxed)?list:nullptr;
    recorder.seen=0;recorder.local.clear();
    if(recorder.list){std::lock_guard lock(guard);recording[list]=recorder.generation=++serial;}
}
template<class T>void note(const CommandList& list,const T& cmd){
    auto& r=recorder;if(r.list!=&list)return;
    if(r.seen!=list.commands.size()){r.list=nullptr;return;}
    ++r.seen;r.local.add(cmd);
}
inline void release(const CommandList* list){
    std::lock_guard lock(guard);
    recording.erase(list);
    auto it=saved.find(list);if(it==saved.end())return;
    if(pool.size()<128)pool.push_back(std::move(it->second));
    saved.erase(it);
}
inline void end(const CommandList* list){
    auto& r=recorder;
    if(r.list!=list || r.seen!=list->commands.size())return;
    std::lock_guard lock(guard);
    auto pos=recording.find(list);
    if(pos==recording.end() || pos->second!=r.generation)return;
    recording.erase(pos);
    std::unique_ptr<Summary> s;
    if(pool.empty())s=std::make_unique<Summary>();else{s=std::move(pool.back());pool.pop_back();}
    std::swap(*s,r.local);saved[list]=std::move(s);r.list=nullptr;
}
// The queue owns each list until the executor and its forecast worker complete.
inline const Summary* find(const CommandList* list){
    std::lock_guard lock(guard);auto it=saved.find(list);return it==saved.end()?nullptr:it->second.get();
}
}

