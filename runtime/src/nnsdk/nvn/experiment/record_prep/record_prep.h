#pragma once
#include "nnsdk/nvn/state.h"
#include "nnsdk/nvn/formats.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <bit>
#include <cstring>
#include <mutex>
namespace nvn::record_prep {
inline std::atomic<bool> active{false};
inline void set_enabled(bool b){active.store(b,std::memory_order_relaxed);}
inline bool enabled(){return active.load(std::memory_order_relaxed);}

struct Attribs {uint32_t count{}; VertexAttribState raw[16]{}; uint32_t end[16]{};};
struct Streams {uint32_t count{}; VertexStreamState raw[16]{};};
inline void finish(Attribs& a){
    for(unsigned k=0;k<16;++k){
        const auto v=a.raw[k];const auto* f=format_info(v.format);
        a.end[k]=uint32_t(v.offset)+(f && f->vk!=VK_FORMAT_UNDEFINED?f->bytes:16);
    }
}
inline void finish(Streams&){}
template<class Key,class T> const Key* intern(const T* value,int count){
    if(!enabled())return nullptr;
    const uint32_t n=value && count>0 ? uint32_t(count):0;
    if(n>16)return nullptr;
    struct Slot{std::atomic<bool> ready{};Key key;};
    static std::array<Slot,256> table{};
    static std::mutex insert_mutex;
    static thread_local const Key* last{};
    const auto same=[&](const Key* k){return k && k->count==n && (!n || !memcmp(k->raw,value,n*sizeof(T)));};
    if(same(last))return last;
    uint32_t h=n;
    for(size_t i=0;i<n*sizeof(T);i+=4){uint32_t w;memcpy(&w,reinterpret_cast<const char*>(value)+i,4);h=(h^w)*16777619u;}
    h^=h>>16;
    for(unsigned i=0;i<8;++i){
        auto& slot=table[(h+i)%table.size()];
        if(!slot.ready.load(std::memory_order_acquire)){
            std::lock_guard lock(insert_mutex);
            if(!slot.ready.load(std::memory_order_relaxed)){
                slot.key.count=n;
                if(n)memcpy(slot.key.raw,value,n*sizeof(T));
                finish(slot.key);
                slot.ready.store(true,std::memory_order_release);
                return last=&slot.key;
            }
        }
        if(same(&slot.key))return last=&slot.key;
    }
    return nullptr;
}
struct Joined {
    const Attribs* a{};const Streams* s{};uint32_t mask{};bool dynamic{};
    uint32_t n{},extent[16]{};
    VertexAttribState pipeline[16]{};
    VertexStreamState per_location[16]{};
    VkVertexInputBindingDescription2EXT binds[16]{};
    VkVertexInputAttributeDescription2EXT attrs[16]{};
    uint64_t print=0xcbf29ce484222325ull;
};
struct Cache {
    std::array<Joined,64> rows{};
    const Joined* get(const Attribs* a,const Streams* s,uint32_t mask,bool dynamic){
        auto h=(uintptr_t(a)>>3)*uint64_t(0x9e3779b97f4a7c15ull) ^ (uintptr_t(s)>>3)*uint64_t(0xd6e8feb86659fd93ull) ^ mask;
        h ^= h>>32;h ^= h>>16;
        auto& j=rows[h%rows.size()];
        if(j.a==a && j.s==s && j.mask==mask && j.dynamic==dynamic)return &j;
        j={};j.a=a;j.s=s;j.mask=mask;j.dynamic=dynamic;
        for(uint32_t bits=mask;bits;bits&=bits-1){
            const unsigned k=std::countr_zero(bits);const auto v=a->raw[k];
            if(v.stream<16)j.extent[v.stream]=std::max(j.extent[v.stream],a->end[k]);
            const auto stream=v.stream<16?s->raw[v.stream]:VertexStreamState{};
            j.per_location[k]=stream;
            if(!dynamic)continue;
            auto f=vertex_format(v.format);
            j.pipeline[k].format=pipeline_vertex_format(v.format);
            j.binds[j.n]={VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,nullptr,k,stream.stride,
                           stream.divisor?VK_VERTEX_INPUT_RATE_INSTANCE:VK_VERTEX_INPUT_RATE_VERTEX,1};
            j.attrs[j.n++]={VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,nullptr,k,k,f,0};
            for(uint64_t word:{uint64_t(k),uint64_t(stream.stride),uint64_t(bool(stream.divisor)),uint64_t(uint32_t(f))})
                j.print=(j.print^word)*0x100000001b3ull;
        }
        return &j;
    }
};
} // namespace nvn::record_prep
