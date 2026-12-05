#pragma once
#include "nnsdk/nvn/vk.h"
#include <algorithm>
#include <array>
#include <cstdint>
#include <cstring>
#include <ctime>
#include <functional>
#include <map>
#include <mutex>
#include <span>
#include <memory>
#include <tuple>
#include <type_traits>
#include <unordered_map>
#include <vector>

namespace nvn::tape {
using CB = VkCommandBuffer;
struct Input {
    VkBuffer args; VkDeviceSize args_offset; VkBuffer count; VkDeviceSize count_offset;
    uint32_t max_draws, stride;
};
struct Buffer {VkBuffer handle{}; VkDeviceSize size{}; VkBufferUsageFlags usage{};};
struct BatchOutput {VkBuffer buffer{}; VkDeviceSize commands_offset{},count_offset{}; uint32_t max_draws{};};
struct BoundSet {VkPipelineLayout layout{};VkDescriptorSet set{};std::vector<uint32_t> offsets;};
struct SetRef {VkPipelineLayout layout{};VkDescriptorSet set{};std::span<const uint32_t> offsets;};
struct Group {
    std::vector<Input> inputs;
    std::vector<size_t> events;
    VkPipeline pipeline{};
    VkPipelineLayout layout{};
    VkDescriptorSet set0{};
    std::vector<std::span<const uint32_t>> draw_offsets;
    bool varies_ubo=false;
    uint32_t used_sets=0;
    std::array<SetRef,3> original,final_sets;
    bool defer_restore=true;
};
using BindVariant=std::function<bool(CB,const Group&,size_t)>;
struct Stats {
    bool replayable=false, known_start=false, no_shader_writes=true;
    size_t draws=0,counted=0,eligible=0,groups=0,merged_calls=0,offset_only_pairs=0,unknown_pipeline=0,uses_draw_id=0;
    size_t translated_pairs=0,translated_groups=0;
    uint64_t hook_cpu_ns=0,classify_cpu_ns=0,capture_cpu_ns=0,prefix_hook_cpu_ns=0;
    const char* rejection=nullptr;
    size_t unsupported_calls=0;
    const char* deferred_reason=nullptr;
    bool deferred_flushed=false;
};
struct Policy {uint32_t mask,used_sets; bool no_draw_id,no_writes;};
// Called on the recording thread using the effective pipeline, including shader variants.
inline thread_local std::unordered_map<VkPipeline,Policy> policies;
inline thread_local std::unordered_map<VkPipeline,std::vector<uint32_t>> translated;
inline void mark_ubo_pipeline(VkPipeline p,std::vector<uint32_t> indices){
    if(indices.empty()){translated.erase(p);return;}
    std::sort(indices.begin(),indices.end());translated[p]=std::move(indices);
}
inline bool can_translate(VkPipeline p,std::span<const uint32_t> a,std::span<const uint32_t> b){
    auto it=translated.find(p);
    if(it==translated.end() || a.size()!=b.size() || it->second.back()>=a.size())return false;
    for(uint32_t i=0;i<a.size();++i)
        if(a[i]!=b[i] && !std::binary_search(it->second.begin(),it->second.end(),i))return false;
    return true;
}
inline void mark_pipeline(VkPipeline p,uint32_t mask,bool no_draw_id,bool no_writes,uint32_t used_sets=~0u){
    policies[p]={mask,used_sets,no_draw_id,no_writes};
}
inline void mark_pipeline(VkPipeline p,uint32_t mask,bool safe){mark_pipeline(p,mask,safe,safe);}
inline std::mutex buffers_mutex;
inline std::unordered_map<VkBuffer,Buffer> buffers;
inline void register_buffer(VkBuffer b,VkDeviceSize size,VkBufferUsageFlags usage){
    std::lock_guard lock(buffers_mutex);buffers[b]={b,size,usage};
}
inline Buffer resolve_buffer(VkBuffer b){
    std::lock_guard lock(buffers_mutex);auto it=buffers.find(b);return it==buffers.end()?Buffer{}:it->second;
}
inline uint64_t cpu_now(){timespec t{};clock_gettime(CLOCK_THREAD_CPUTIME_ID,&t);return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;}
using Words=std::vector<uint64_t>;
template<class T> uint64_t word(T x){
    static_assert(sizeof(T)<=8);uint64_t n=0;memcpy(&n,&x,sizeof x);return n;
}
template<class... T> Words words(T... x){return {word(x)...};}
template<class T> std::vector<T> owned(const T* p,size_t n){return n?std::vector<T>(p,p+n):std::vector<T>();}
struct Machine {
    // NVN binds each used shader input location to the same-numbered vertex binding.
    VkPipeline pipeline{};
    std::map<int,Words> values;
    std::array<std::pair<VkBuffer,VkDeviceSize>,32> vb{};
    bool changed=false,only_set0_offsets=true;
    uint32_t vertex_changed=0,sets_changed=0;
    std::array<SetRef,3> bound{};
    void state(int slot,const Words& v){
        auto& last=values[slot];
        if(last!=v){last=v;changed=true;}
    }
    void clear_flags(){changed=false;only_set0_offsets=true;vertex_changed=sets_changed=0;}
};
struct DescriptorBind {
    VkPipelineLayout layout;
    uint32_t first;
    std::vector<VkDescriptorSet> sets;
    std::vector<uint32_t> offsets;
    void apply(Machine& m) const{
        if(first>=3 || sets.size()>3-first){m.changed=true;m.only_set0_offsets=false;return;}
        bool only=first==0;
        for(unsigned j=0;j<3;j++){
            auto& dst=m.bound[j];
            if(j>=first && j-first<sets.size()){
                const VkDescriptorSet next=sets[j-first];
                if(dst.set!=next || dst.layout!=layout){m.sets_changed|=1u<<j;only=false;}
                dst={layout,next,j==0?std::span<const uint32_t>(offsets):std::span<const uint32_t>()};
            }else if(dst.layout && dst.layout!=layout){
                dst={};m.sets_changed|=1u<<j;only=false;
            }
        }
        if(first && !offsets.empty())m.changed=true;
        m.only_set0_offsets &= only;
    }
};
enum Kind{State,Draw,Count,Boundary};
struct Event {
    Kind kind{};
    std::function<void(CB)> emit;
    std::function<void(Machine&)> effect;
    Input in{};
    std::shared_ptr<const DescriptorBind> descriptors;
    void classify(Machine& m) const{if(descriptors)descriptors->apply(m);else if(effect)effect(m);}
};
struct Tracking {std::vector<Event> prefix;bool known=false;uint64_t hook_cpu_ns=0;};
struct Session {
    std::unordered_map<CB,Tracking> tracking;
    CB original{};
    bool active=false;
    std::vector<Event> seed,body;
    std::vector<Group> batches;
    // A nonzero action encodes the group, positive at its first draw and negative on the following draws.
    std::vector<int> action;
    Stats metrics{};
    uint64_t start_cpu{};
    std::function<void(CB)> open_original;
    bool deferred=false, deferred_capture=false, consumed=false;
};
inline thread_local Session s;
inline thread_local bool tracking_enabled=false;
inline thread_local bool hook_timing=true;
inline void set_hook_timing(bool enabled){hook_timing=enabled;}
inline void set_tracking(bool enabled){
    if(tracking_enabled==enabled)return;
    tracking_enabled=enabled;
    if(!enabled)s.tracking.clear();
}
inline thread_local bool replaying=false;
struct ReplayScope {
    bool old=replaying;
    ReplayScope(){replaying=true;}
    ~ReplayScope(){replaying=old;}
};
inline const Stats& stats(){return s.metrics;}
inline const std::vector<Group>& groups(){return s.batches;}
inline void reject(const char* why){if(!s.metrics.rejection)s.metrics.rejection=why;}
inline bool suppress(CB cb){return s.deferred && !replaying && s.active && cb==s.original;}
inline bool defer_forward(CB cb,bool enabled,std::function<void(CB)> open_original={}){
    if(cb!=s.original)return false;
    if(enabled && (!s.active || !s.metrics.known_start || !open_original || s.metrics.deferred_flushed || !s.body.empty()))return false;
    s.open_original=std::move(open_original);s.deferred=enabled;
    if(enabled)s.deferred_capture=true;
    return true;
}
inline void unsupported_call(CB cb,const char* why){
    if(replaying || !s.active || cb!=s.original)return;
    ++s.metrics.unsupported_calls;reject(why);
    if(!suppress(cb))return;
    s.deferred=false;s.consumed=true;
    s.metrics.deferred_flushed=true;s.metrics.deferred_reason=why;
    ReplayScope guard;
    s.open_original(cb);
    for(const auto& e:s.body)e.emit(cb);
}
inline bool replay_original_once(CB cb){
    if(s.active || cb!=s.original || !s.deferred_capture || s.consumed)return false;
    s.consumed=true;
    ReplayScope guard;
    for(const auto& e:s.body)e.emit(cb);
    return true;
}
inline bool start(CB cb){
    s.deferred=s.deferred_capture=s.consumed=false;s.open_original={};
    s.original=cb;s.active=true;s.metrics={};s.batches.clear();s.body.clear();s.action.clear();
    const auto t=cpu_now();
    auto it=s.tracking.find(cb);
    s.metrics.known_start=it!=s.tracking.end() && it->second.known;
    if(s.metrics.known_start){s.seed=it->second.prefix;s.metrics.prefix_hook_cpu_ns=it->second.hook_cpu_ns;}
    else {s.seed.clear();reject("command buffer recording began before tape installation");}
    s.start_cpu=t;s.metrics.hook_cpu_ns=cpu_now()-t;return s.metrics.known_start;
}
template<class Make> inline void capture(CB cb,Kind kind,Make make){
    if(replaying || !tracking_enabled)return;
    const bool active=s.active && cb==s.original;
    if(active){
        const auto t=hook_timing?cpu_now():0;
        s.body.push_back(make());
        if(hook_timing)s.metrics.hook_cpu_ns+=cpu_now()-t;
    }else if(kind==State){
        auto it=s.tracking.find(cb);
        if(it!=s.tracking.end()){
            const auto t=hook_timing?cpu_now():0;
            it->second.prefix.push_back(make());
            if(hook_timing)it->second.hook_cpu_ns+=cpu_now()-t;
        }
    }
}
inline void stop(){
    if(!s.active)return;
    s.active=s.deferred=false;s.open_original={};s.metrics.capture_cpu_ns=cpu_now()-s.start_cpu;
    auto t=cpu_now();
    Machine m;
    for(const auto& e:s.seed)e.classify(m);
    bool previous=false;size_t prev_i=0;
    std::array<SetRef,3> prev_bound{};
    s.action.assign(s.body.size(),0);
    for(size_t i=0;i<s.body.size();++i){
        const Event& e=s.body[i];
        if(e.kind==State){e.classify(m);continue;}
        if(e.kind==Boundary){previous=false;m.clear_flags();continue;}
        auto it=policies.find(m.pipeline);
        ++s.metrics.draws;
        if(it==policies.end()){++s.metrics.unknown_pipeline;s.metrics.no_shader_writes=false;reject("unclassified graphics pipeline");}
        else if(!it->second.no_writes){s.metrics.no_shader_writes=false;reject("shader side effects");}
        const bool counted=e.kind==Count;
        s.metrics.counted+=counted;
        bool eligible=counted && it!=policies.end() && it->second.no_draw_id && it->second.no_writes;
        if(counted && it!=policies.end() && !it->second.no_draw_id)++s.metrics.uses_draw_id;
        if(eligible){
            ++s.metrics.eligible;
            if(previous && !m.changed && !(m.vertex_changed & it->second.mask) && !(m.sets_changed & it->second.used_sets)){
                auto prev=prev_bound[0].offsets,cur=m.bound[0].offsets;
                const bool differing=(it->second.used_sets & 1) && prev.data()!=cur.data() &&
                    !std::equal(prev.begin(),prev.end(),cur.begin(),cur.end());
                bool translate=false;
                if(differing){
                    ++s.metrics.offset_only_pairs;
                    translate=(it->second.used_sets & ~7u)==0 && can_translate(m.pipeline,prev_bound[0].offsets,m.bound[0].offsets);
                    for(unsigned k=0;translate && k<3;k++)
                        if((it->second.used_sets & (1u<<k)) && (!prev_bound[k].set || prev_bound[k].layout!=prev_bound[0].layout))
                            translate=false;
                }
                if(!differing || translate){
                    if(!s.action[prev_i]){
                        s.batches.push_back({{s.body[prev_i].in},{prev_i}});
                        auto& g=s.batches.back();
                        g.pipeline=m.pipeline;g.layout=prev_bound[0].layout;g.set0=prev_bound[0].set;
                        g.original=prev_bound;g.draw_offsets.push_back(prev_bound[0].offsets);g.used_sets=it->second.used_sets;
                        s.action[prev_i]=static_cast<int>(s.batches.size());
                    }
                    auto& g=s.batches.back();g.events.push_back(i);g.inputs.push_back(e.in);g.draw_offsets.push_back(m.bound[0].offsets);
                    g.final_sets=m.bound;g.defer_restore &= m.only_set0_offsets;
                    if(translate){++s.metrics.translated_pairs;if(!g.varies_ubo)++s.metrics.translated_groups;g.varies_ubo=true;}
                    s.action[i]=-static_cast<int>(s.batches.size());
                    ++s.metrics.merged_calls;
                }
            }
        }
        previous=eligible;if(eligible)prev_bound=m.bound;prev_i=i;m.clear_flags();
    }
    s.metrics.groups=s.batches.size();
    s.metrics.replayable=s.metrics.known_start && !s.metrics.rejection;
    if(!s.metrics.replayable){s.batches.clear();s.action.assign(s.body.size(),0);s.metrics.groups=s.metrics.merged_calls=0;}
    if(auto it=s.tracking.find(s.original);it!=s.tracking.end())
        for(const auto& e:s.body)if(e.kind==State)it->second.prefix.push_back(e);
    s.metrics.classify_cpu_ns=cpu_now()-t;
}
inline void seed(CB cb){ReplayScope guard;for(const auto& e:s.seed)e.emit(cb);}
inline void restore_end_state(CB cb){ReplayScope guard;seed(cb);for(const auto& e:s.body)if(e.kind==State)e.emit(cb);}
inline PFN_vkCmdDrawIndexedIndirectCountKHR raw_count{};
inline PFN_vkCmdDrawIndirectCountKHR raw_nonindexed_count{};
template<auto& P> inline std::remove_reference_t<decltype(P)> orig{};
struct BindCounts {
    size_t source=0, skipped=0, restored=0, variant=0;
    size_t issued() const{return source-skipped+restored+variant;}
    int64_t saved() const{return int64_t(source)-int64_t(issued());}
};
inline thread_local BindCounts replay_counts[2];
inline thread_local BindCounts* variant_counts=nullptr;
inline const BindCounts& bind_counts(bool candidate){return replay_counts[candidate];}
inline void restore_group(CB cb,const Group& g,const std::array<SetRef,3>& state,bool only_set0,BindCounts& counts){
    orig<vkCmdBindPipeline>(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,g.pipeline);
    const unsigned end=only_set0?1:3;
    for(unsigned k=0;k<end;){
        const auto& b=state[k];
        if(!b.set || b.layout!=g.layout){++k;continue;}
        VkDescriptorSet sets[3]{};
        unsigned n=0,first=k;
        while(k<end && state[k].set && state[k].layout==g.layout)sets[n++]=state[k++].set;
        orig<vkCmdBindDescriptorSets>(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,b.layout,first,n,sets,
                                      uint32_t(b.offsets.size()),b.offsets.data());
        ++counts.restored;
    }
}
// Set true only for a callback that binds a compatible pipeline and writes exclusively above all original sets.
inline bool replay(CB cb,const std::vector<BatchOutput>* outputs=nullptr,const BindVariant& bind_variant={},
                   bool compatible_extra_set=false){
    if(!s.metrics.replayable || (outputs && outputs->size()!=s.batches.size()))return false;
    if(s.deferred_capture){
        if(s.active || cb!=s.original || s.consumed)return false;
        s.consumed=true;
    }
    ReplayScope guard;
    auto& counts=replay_counts[outputs!=nullptr];counts={};
    int emitted=0;
    const Group* pending=nullptr;
    for(size_t i=0;i<s.body.size();++i){
        if(s.body[i].descriptors){
            ++counts.source;
            if(pending){++counts.skipped;continue;}
        }
        const int a=s.action[i];
        if(outputs && a){
            const size_t index=size_t(a<0?-a:a)-1;
            const auto& out=(*outputs)[index];
            if(a<0 && emitted==-a){
                if(pending && i==pending->events.back()){
                    restore_group(cb,*pending,pending->final_sets,compatible_extra_set,counts);
                    pending=nullptr;
                }
                continue;
            }
            if(a>0 && out.buffer){
                const auto& g=s.batches[index];bool ready=!g.varies_ubo;
                if(g.varies_ubo && bind_variant){
                    variant_counts=&counts;ready=bind_variant(cb,g,index);variant_counts=nullptr;
                }
                if(ready)raw_count(cb,out.buffer,out.commands_offset,out.buffer,out.count_offset,out.max_draws,20);
                if(g.varies_ubo && bind_variant){
                    if(ready && g.defer_restore)pending=&g;
                    else restore_group(cb,g,g.original,ready && compatible_extra_set,counts);
                }
                if(ready){emitted=a;continue;}
            }
        }
        s.body[i].emit(cb);
    }
    return true;
}
// Value-only entry points. For dynamic stencil masks and ops the face is part of the slot.
template<int slot> int scalar_key(VkStencilFaceFlags face){
    return slot*4+(face==VK_STENCIL_FACE_FRONT_BIT?1:face==VK_STENCIL_FACE_BACK_BIT?2:3);
}
template<auto& P,int slot,int face,Kind kind,class PFN=std::remove_reference_t<decltype(P)>>struct Simple;
template<auto& P,int slot,int face,Kind kind,class... A>
struct Simple<P,slot,face,kind,void(VKAPI_PTR*)(CB,A...)>{
    static void VKAPI_CALL call(CB cb,A... a){
        capture(cb,kind,[&]{
            Event e{kind,[=](CB c){orig<P>(c,a...);},{},{}};
            if constexpr(kind==State){
                const auto w=words(a...);
                if constexpr(face){
                    auto f=static_cast<VkStencilFaceFlags>(std::get<0>(std::tuple{a...}));
                    e.effect=[=](Machine& m){
                        // The executor emits one face at a time. A combined face setter is a conservative boundary.
                        Words canonical(w.begin()+1,w.end());
                        if(f&VK_STENCIL_FACE_FRONT_BIT)m.state(scalar_key<slot>(VK_STENCIL_FACE_FRONT_BIT),canonical);
                        if(f&VK_STENCIL_FACE_BACK_BIT)m.state(scalar_key<slot>(VK_STENCIL_FACE_BACK_BIT),canonical);
                    };
                } else e.effect=[=](Machine& m){m.state(slot*4,w);};
            }
            return e;
        });
        if(!suppress(cb))orig<P>(cb,a...);
    }
};
template<auto& P,int slot=0,int face=0,Kind kind=State> void simple(){
    if(P){orig<P> = P;P=Simple<P,slot,face,kind>::call;}
}
template<auto& P,class PFN=std::remove_reference_t<decltype(P)>>struct Unsupported;
template<auto& P,class... A>struct Unsupported<P,void(VKAPI_PTR*)(CB,A...)>{
    static void VKAPI_CALL call(CB cb,A... a){
        unsupported_call(cb,name);
        orig<P>(cb,a...);
    }
    static inline const char* name=nullptr;
};
template<auto& P>void unsupported(const char* name){if(P){Unsupported<P>::name=name;orig<P> = P;P=Unsupported<P>::call;}}
template<auto& P,class F>void wrap(F f){if(P){orig<P> = P;P=f;}}
inline void VKAPI_CALL counted(CB cb,VkBuffer a,VkDeviceSize ao,VkBuffer n,VkDeviceSize no,uint32_t max,uint32_t stride){
    capture(cb,Count,[=]{return Event{Count,[=](CB c){raw_count(c,a,ao,n,no,max,stride);},{},{a,ao,n,no,max,stride}};});
    if(!suppress(cb))raw_count(cb,a,ao,n,no,max,stride);
}
inline void VKAPI_CALL unindexed(CB cb,VkBuffer a,VkDeviceSize ao,VkBuffer n,VkDeviceSize no,uint32_t max,uint32_t stride){
    capture(cb,Draw,[=]{return Event{Draw,[=](CB c){raw_nonindexed_count(c,a,ao,n,no,max,stride);},{},{}};});
    if(!suppress(cb))raw_nonindexed_count(cb,a,ao,n,no,max,stride);
}
inline void VKAPI_CALL pipeline(CB cb,VkPipelineBindPoint bp,VkPipeline p){
    if(bp==VK_PIPELINE_BIND_POINT_GRAPHICS)capture(cb,State,[=]{
        return Event{State,[=](CB c){orig<vkCmdBindPipeline>(c,bp,p);},[=](Machine& m){if(m.pipeline!=p)m.changed=true;m.pipeline=p;}};
    });
    else unsupported_call(cb,"non-graphics vkCmdBindPipeline");
    if(!suppress(cb))orig<vkCmdBindPipeline>(cb,bp,p);
}
inline void VKAPI_CALL sets(CB cb,VkPipelineBindPoint bp,VkPipelineLayout l,uint32_t first,uint32_t n,
                             const VkDescriptorSet* ptr,uint32_t nd,const uint32_t* offsets){
    if(variant_counts && bp==VK_PIPELINE_BIND_POINT_GRAPHICS)++variant_counts->variant;
    if(bp==VK_PIPELINE_BIND_POINT_GRAPHICS)capture(cb,State,[&]{
        auto d=std::make_shared<DescriptorBind>(DescriptorBind{l,first,owned(ptr,n),owned(offsets,nd)});
        Event e{State,[d=d.get()](CB c){
            orig<vkCmdBindDescriptorSets>(c,VK_PIPELINE_BIND_POINT_GRAPHICS,d->layout,d->first,
                uint32_t(d->sets.size()),d->sets.data(),uint32_t(d->offsets.size()),d->offsets.data());
        }};
        e.descriptors=std::move(d);return e;
    });
    else unsupported_call(cb,"non-graphics vkCmdBindDescriptorSets");
    if(!suppress(cb))orig<vkCmdBindDescriptorSets>(cb,bp,l,first,n,ptr,nd,offsets);
}
inline void VKAPI_CALL vertex(CB cb,uint32_t first,uint32_t n,const VkBuffer* b,const VkDeviceSize* o){
    capture(cb,State,[&]{
        const auto buf=owned(b,n);const auto off=owned(o,n);
        return Event{State,[=](CB c){orig<vkCmdBindVertexBuffers>(c,first,n,buf.data(),off.data());},
            [=](Machine& m){for(uint32_t j=0;j<n;j++){uint32_t k=first+j;if(k>=32){m.changed=true;continue;}
                auto v=std::pair{buf[j],off[j]};if(v!=m.vb[k])m.vertex_changed|=1u<<k;m.vb[k]=v;}}};
    });
    if(!suppress(cb))orig<vkCmdBindVertexBuffers>(cb,first,n,b,o);
}
template<auto& P,class T,int slot>void VKAPI_CALL rect(CB cb,uint32_t first,uint32_t n,const T* raw){
    capture(cb,State,[&]{
        auto vals=owned(raw,n);return Event{State,[=](CB c){orig<P>(c,first,n,vals.data());},
            [=](Machine& m){for(uint32_t i=0;i<n;i++){
                Words v((sizeof(T)+7)/8,0);memcpy(v.data(),&vals[i],sizeof(T));m.state(slot+first+i,v);}}};
    });if(!suppress(cb))orig<P>(cb,first,n,raw);
}
inline void VKAPI_CALL blend(CB cb,const float raw[4]){
    capture(cb,State,[&]{std::array<float,4> v;memcpy(v.data(),raw,sizeof(v));
        return Event{State,[=](CB c){orig<vkCmdSetBlendConstants>(c,v.data());},[=](Machine& m){m.state(900,words(v[0],v[1],v[2],v[3]));}};});
    if(!suppress(cb))orig<vkCmdSetBlendConstants>(cb,raw);
}
inline void VKAPI_CALL vertex_input(CB cb,uint32_t nb,const VkVertexInputBindingDescription2EXT* b,
                                   uint32_t na,const VkVertexInputAttributeDescription2EXT* a){
    if(suppress(cb)){
        for(uint32_t i=0;i<nb;i++)if(b[i].pNext){unsupported_call(cb,"vertex binding pNext");break;}
        for(uint32_t i=0;i<na;i++)if(a[i].pNext){unsupported_call(cb,"vertex attribute pNext");break;}
    }
    capture(cb,State,[&]{
        auto bs=owned(b,nb);auto as=owned(a,na);Words w{nb,na};
        for(auto& x:bs){if(x.pNext){if(s.active)reject("vertex input pNext");else s.tracking[cb].known=false;}x.pNext=nullptr;
            w.insert(w.end(),{x.binding,x.stride,uint32_t(x.inputRate),x.divisor});}
        for(auto& x:as){if(x.pNext){if(s.active)reject("vertex attribute pNext");else s.tracking[cb].known=false;}x.pNext=nullptr;
            w.insert(w.end(),{x.location,x.binding,uint32_t(x.format),x.offset});}
        return Event{State,[=](CB c){orig<vkCmdSetVertexInputEXT>(c,nb,bs.data(),na,as.data());},[=](Machine& m){m.state(901,w);}};
    });if(!suppress(cb))orig<vkCmdSetVertexInputEXT>(cb,nb,b,na,a);
}
inline void VKAPI_CALL push(CB cb,VkPipelineLayout l,VkShaderStageFlags stages,uint32_t off,uint32_t n,const void* raw){
    // A graphics replay does not touch any compute-only push constant during prepass preparation.
    if(stages & VK_SHADER_STAGE_ALL_GRAPHICS)capture(cb,State,[&]{
        auto v=owned(static_cast<const uint8_t*>(raw),n);
        return Event{State,[=](CB c){orig<vkCmdPushConstants>(c,l,stages,off,n,v.data());},
            [=](Machine& m){m.changed=true;}}; // overlapping byte ranges/stages are a conservative grouping boundary
    });
    else unsupported_call(cb,"non-graphics vkCmdPushConstants");
    if(!suppress(cb))orig<vkCmdPushConstants>(cb,l,stages,off,n,raw);
}
inline void VKAPI_CALL clears(CB cb,uint32_t n,const VkClearAttachment* a,uint32_t nr,const VkClearRect* r){
    capture(cb,Boundary,[&]{auto av=owned(a,n);auto rv=owned(r,nr);
        return Event{Boundary,[=](CB c){orig<vkCmdClearAttachments>(c,n,av.data(),nr,rv.data());},{}};});
    if(!suppress(cb))orig<vkCmdClearAttachments>(cb,n,a,nr,r);
}
inline bool install(VkContext& context){
    static bool installed=false;if(installed)return true;
    auto* ctx=&context;if(!vkBeginCommandBuffer||!vkCmdBindPipeline)return false;
    raw_count=ctx->draw_indexed_indirect_count;raw_nonindexed_count=ctx->draw_indirect_count;
    if(raw_count)ctx->draw_indexed_indirect_count=counted;
    if(raw_nonindexed_count)ctx->draw_indirect_count=unindexed;
    wrap<vkBeginCommandBuffer>(+[](CB cb,const VkCommandBufferBeginInfo* b)->VkResult{
        auto v=orig<vkBeginCommandBuffer>(cb,b);if(v==VK_SUCCESS && tracking_enabled)s.tracking[cb]={{},true};return v;});
    wrap<vkEndCommandBuffer>(+[](CB cb)->VkResult{auto v=orig<vkEndCommandBuffer>(cb);if(tracking_enabled)s.tracking.erase(cb);return v;});
    wrap<vkCreateBuffer>(+[](VkDevice d,const VkBufferCreateInfo* ci,const VkAllocationCallbacks* a,VkBuffer* out)->VkResult{
        auto v=orig<vkCreateBuffer>(d,ci,a,out);if(v==VK_SUCCESS)register_buffer(*out,ci->size,ci->usage);return v;});
    wrap<vkDestroyBuffer>(+[](VkDevice d,VkBuffer b,const VkAllocationCallbacks* a){
        {std::lock_guard lock(buffers_mutex);buffers.erase(b);}orig<vkDestroyBuffer>(d,b,a);});
    wrap<vkCmdBindPipeline>(pipeline);wrap<vkCmdBindDescriptorSets>(sets);wrap<vkCmdBindVertexBuffers>(vertex);
    wrap<vkCmdSetViewport>(rect<vkCmdSetViewport,VkViewport,200>);wrap<vkCmdSetScissor>(rect<vkCmdSetScissor,VkRect2D,400>);
    wrap<vkCmdSetBlendConstants>(blend);wrap<vkCmdSetVertexInputEXT>(vertex_input);
    wrap<vkCmdPushConstants>(push);wrap<vkCmdClearAttachments>(clears);
    simple<vkCmdBindIndexBuffer,1>();simple<vkCmdSetDepthBias,2>();
    simple<vkCmdSetStencilReference,3,1>();simple<vkCmdSetStencilCompareMask,4,1>();simple<vkCmdSetStencilWriteMask,5,1>();
    simple<vkCmdSetStencilOpEXT,6,1>();simple<vkCmdSetCullModeEXT,7>();simple<vkCmdSetFrontFaceEXT,8>();
    simple<vkCmdSetDepthTestEnableEXT,9>();simple<vkCmdSetDepthWriteEnableEXT,10>();
    simple<vkCmdSetDepthCompareOpEXT,11>();simple<vkCmdSetStencilTestEnableEXT,12>();
    simple<vkCmdDraw,0,0,Draw>();simple<vkCmdDrawIndexed,0,0,Draw>();
    simple<vkCmdDrawIndirect,0,0,Draw>();simple<vkCmdDrawIndexedIndirect,0,0,Draw>();
    unsupported<vkCmdPipelineBarrier>("vkCmdPipelineBarrier");unsupported<vkCmdWriteTimestamp>("vkCmdWriteTimestamp");unsupported<vkCmdResetQueryPool>("vkCmdResetQueryPool");
    unsupported<vkCmdBeginQuery>("vkCmdBeginQuery");unsupported<vkCmdEndQuery>("vkCmdEndQuery");unsupported<vkCmdFillBuffer>("vkCmdFillBuffer");unsupported<vkCmdCopyBuffer>("vkCmdCopyBuffer");
    unsupported<vkCmdClearColorImage>("vkCmdClearColorImage");unsupported<vkCmdClearDepthStencilImage>("vkCmdClearDepthStencilImage");unsupported<vkCmdCopyImage>("vkCmdCopyImage");
    unsupported<vkCmdCopyBufferToImage>("vkCmdCopyBufferToImage");unsupported<vkCmdCopyImageToBuffer>("vkCmdCopyImageToBuffer");unsupported<vkCmdBlitImage>("vkCmdBlitImage");
    unsupported<vkCmdDispatch>("vkCmdDispatch");unsupported<vkCmdDispatchIndirect>("vkCmdDispatchIndirect");
    unsupported<vkCmdNextSubpass>("vkCmdNextSubpass");unsupported<vkCmdBeginRenderPass>("vkCmdBeginRenderPass");unsupported<vkCmdEndRenderPass>("vkCmdEndRenderPass");
    wrap<vkCmdExecuteCommands>(+[](CB cb,uint32_t n,const VkCommandBuffer* secondary){
        unsupported_call(cb,"vkCmdExecuteCommands");
        if(auto it=s.tracking.find(cb);it!=s.tracking.end())it->second.known=false;
        orig<vkCmdExecuteCommands>(cb,n,secondary);});
    installed=true;return true;
}
inline bool install(){auto* context=nvn::vk();return context && install(*context);}
} // namespace nvn::tape
