#include "threaded.h"
#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstddef>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <mutex>
#include <thread>
#include <type_traits>
#include <utility>
#ifdef _WIN32
#define NOMINMAX
#include <windows.h>
#else
#include <pthread.h>
#include <sched.h>
#include <sys/resource.h>
#include <time.h>
#endif

namespace nvn::threaded {
namespace {
using CB=VkCommandBuffer;
using Byte=std::byte;
uint64_t wall(){
    return std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
#ifdef _WIN32
uint64_t thread_cpu(HANDLE h){
    FILETIME start,end,kernel,user;
    if(!GetThreadTimes(h,&start,&end,&kernel,&user))std::abort();
    auto ticks=[](FILETIME t){return uint64_t(t.dwHighDateTime)<<32|t.dwLowDateTime;};
    return 100*(ticks(kernel)+ticks(user));
}
uint64_t cpu(){return thread_cpu(GetCurrentThread());}
#else
uint64_t thread_cpu(clockid_t id){
    timespec t{};if(clock_gettime(id,&t))std::abort();
    return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;
}
uint64_t cpu(){return thread_cpu(CLOCK_THREAD_CPUTIME_ID);}
uint64_t allowed_cpus(){
    cpu_set_t allowed;CPU_ZERO(&allowed);
    if(sched_getaffinity(0,sizeof(allowed),&allowed))return 0;
    uint64_t mask=0;
    for(unsigned i=0;i<64 && i<CPU_SETSIZE;++i)if(CPU_ISSET(i,&allowed))mask|=uint64_t{1}<<i;
    return mask;
}
#endif

// Only scalar handles, integers and bit-exact floats use this list. Every pointer
// payload below has an explicit copy and fallback for unsupported extensions.
#define SCALARS(X) \
 X(vkCmdBindIndexBuffer,0) X(vkCmdSetDepthBias,0) X(vkCmdSetStencilReference,0) \
 X(vkCmdSetStencilWriteMask,0) X(vkCmdSetStencilCompareMask,0) X(vkCmdSetCullModeEXT,0) \
 X(vkCmdSetFrontFaceEXT,0) X(vkCmdSetDepthTestEnableEXT,0) X(vkCmdSetDepthWriteEnableEXT,0) \
 X(vkCmdSetDepthCompareOpEXT,0) X(vkCmdSetStencilTestEnableEXT,0) X(vkCmdSetStencilOpEXT,0) \
 X(vkCmdDraw,1) X(vkCmdDrawIndexed,1) X(vkCmdDrawIndirect,1) X(vkCmdDrawIndexedIndirect,1) \
 X(indexed_count,1) X(plain_count,1)
#define WIDE_SCALARS(X) \
 X(vkCmdDispatch,0) X(vkCmdDispatchIndirect,0) X(vkCmdWriteTimestamp,0) X(vkCmdResetQueryPool,0) \
 X(vkCmdBeginQuery,0) X(vkCmdEndQuery,0) X(vkCmdFillBuffer,0)
PFN_vkCmdDrawIndexedIndirectCountKHR indexed_count{};
PFN_vkCmdDrawIndirectCountKHR plain_count{};
enum class Op:uint16_t {
#define OP(name,draw) name,
    SCALARS(OP)
    WIDE_SCALARS(OP)
#undef OP
    Pipeline,Sets,VertexBuffers,VertexInput,Viewport,Scissor,Blend,Push,
    BeginPass,EndPass,Barrier,BufferCopy,BufferToImage,ImageToBuffer,ImageCopy,Blit,
    ClearAttachments,ClearColor,ClearDepth,UpdateBuffer
};
template<auto& P> std::remove_reference_t<decltype(P)> orig{};
template<auto& P,class F>void wrap(F fn){if(P){orig<P> = P;P=fn;}}

struct alignas(8) Header {Op op;uint16_t bytes;};
constexpr size_t block_bytes=16384, queue_slots=4;
struct Batch {
    alignas(8) std::array<Byte,block_bytes> bytes;
    CB cb{};
    size_t used=0;
    unsigned operations=0,draws=0;
    void reset(CB c){cb=c;used=operations=draws=0;}
};
void replay(const Batch&);
class Engine {
    std::array<Batch,queue_slots> ring_;
    std::mutex mutex_;
    std::condition_variable ready_,space_;
    uint64_t published_=0, write_=0;
    std::atomic<uint64_t> done_{0};
    bool stopping_=false;
    Batch* open_=nullptr;
    std::thread worker_;
    uint64_t cpu_start_=0, record_ns_=0;
    size_t target_=48;
    Stats stats_{};
#ifndef _WIN32
    clockid_t worker_clock_{};
    std::atomic<uint64_t> worker_allowed_{0};
    std::atomic<int> worker_nice_{0};
#endif
    uint64_t worker_cpu(){
#ifdef _WIN32
        return thread_cpu(worker_.native_handle());
#else
        return thread_cpu(worker_clock_);
#endif
    }
    void consume(){
#ifndef _WIN32
        pthread_setname_np(pthread_self(),"NvnRecord");
        int policy{};sched_param attrs{};
        if(!pthread_getschedparam(pthread_self(),&policy,&attrs) && (policy==SCHED_FIFO || policy==SCHED_RR)){
            sched_param normal{};
            if(pthread_setschedparam(pthread_self(),SCHED_OTHER,&normal))std::abort();
        }
        if(getpriority(PRIO_PROCESS,0)<0 && setpriority(PRIO_PROCESS,0,0))std::abort();
        worker_allowed_.store(allowed_cpus(),std::memory_order_relaxed);
        worker_nice_.store(getpriority(PRIO_PROCESS,0),std::memory_order_relaxed);
#endif
        uint64_t next=0;
        std::unique_lock lock(mutex_);
        for(;;){
            ready_.wait(lock,[&]{return stopping_ || published_!=next;});
            if(next==published_)return;
            Batch& batch=ring_[next%queue_slots];
            lock.unlock();
            const auto start=cpu();replay(batch);record_ns_+=cpu()-start;
            lock.lock();
            done_.store(++next,std::memory_order_release);
            space_.notify_one();
        }
    }
    void wait_until(uint64_t target,bool full){
        if(done_.load(std::memory_order_acquire)>=target)return;
        const auto start=wall();
        std::unique_lock lock(mutex_);
        space_.wait(lock,[&]{return done_.load(std::memory_order_acquire)>=target;});
        const auto ns=wall()-start;
        stats_.producer_wait_ns+=ns;
        (full?stats_.queue_full_wait_ns:stats_.drain_wait_ns)+=ns;
    }
    void publish(){
        if(!open_)return;
        stats_.commands+=open_->operations;stats_.draws+=open_->draws;
        ++stats_.batches;++write_;
        {std::lock_guard lock(mutex_);published_=write_;
         stats_.max_queued=std::max(stats_.max_queued,write_-done_.load(std::memory_order_acquire));}
        open_=nullptr;ready_.notify_one();
    }
public:
    Engine(){
        if(const char* value=getenv("NVN_RECORD_BATCH")){
            char* end=nullptr;long n=strtol(value,&end,10);
            if(end!=value && !*end && n>=1 && n<=1024)target_=size_t(n);
        }
        worker_=std::thread(&Engine::consume,this);
#ifndef _WIN32
        if(pthread_getcpuclockid(worker_.native_handle(),&worker_clock_))std::abort();
#endif
        cpu_start_=worker_cpu();
    }
    ~Engine(){
        drain();
        {std::lock_guard lock(mutex_);stopping_=true;}
        ready_.notify_one();worker_.join();
    }
    Byte* packet(CB cb,Op op,size_t size,bool draw){
        const size_t n=(sizeof(Header)+size+7)&~size_t(7);
        if(n>block_bytes)return nullptr;
        if(open_ && (open_->cb!=cb || open_->operations>=target_ || n>block_bytes-open_->used))publish();
        if(!open_){
            if(write_>=queue_slots)wait_until(write_-queue_slots+1,true);
            open_=&ring_[write_%queue_slots];open_->reset(cb);
        }
        Byte* dst=open_->bytes.data()+open_->used;
        const Header header{op,static_cast<uint16_t>(n)};
        memcpy(dst,&header,sizeof(header));open_->used+=n;++open_->operations;open_->draws+=draw;
        return dst+sizeof(header);
    }
    void drain(){
        publish();
        if(write_==done_.load(std::memory_order_acquire))return;
        ++stats_.drains;wait_until(write_,false);
    }
    void set_target(size_t count){if(target_!=count){drain();target_=count;}}
    Stats take(){
        drain();const uint64_t now=worker_cpu();
        stats_.worker_cpu_ns=now-cpu_start_;cpu_start_=now;
        stats_.worker_record_ns=record_ns_;record_ns_=0;
#ifndef _WIN32
        stats_.worker_allowed_cpus=worker_allowed_.load(std::memory_order_relaxed);
        stats_.producer_allowed_cpus=allowed_cpus();
        stats_.worker_nice=worker_nice_.load(std::memory_order_relaxed);
#endif
        return std::exchange(stats_,{});
    }
};
Engine& engine(){static Engine value;return value;}
// NVN submits are serialized. Only that producer accesses the writable batch.
bool enabled=false,started=false,wide=false;
#ifdef __ANDROID__
// The standalone game's loader loads this DSO before the critical submit thread is
// created. The idle recorder inherits the loader's mask without changing affinity.
__attribute__((constructor)) void start_on_loader(){(void)engine();started=true;}
#endif
thread_local unsigned scope_depth=0;
thread_local CB graphics{},primary{};
thread_local VkDescriptorSet fresh_set{};
inline bool wide_async(CB cb){return scope_depth && enabled && wide && primary==cb;}
inline bool async(CB cb){return scope_depth && enabled && (graphics==cb || (wide && primary==cb));}
inline void boundary(){if(scope_depth && enabled)engine().drain();}
template<class T>uint64_t word(T value){
    static_assert(std::is_trivially_copyable_v<T> && sizeof(T)<=8);
    uint64_t out=0;memcpy(&out,&value,sizeof(T));return out;
}
template<class T>T unpack(const Byte* v){T out;memcpy(&out,v,sizeof(T));return out;}
template<class T>void put(Byte*& p,const T& value){memcpy(p,&value,sizeof value);p+=sizeof value;}
template<class T>void array(Byte*& dst,const T* src,size_t count){
    if(count){memcpy(dst,src,count*sizeof(T));dst+=count*sizeof(T);}
}
template<class T>const T* view(const Byte*& in,size_t count){
    auto* values=reinterpret_cast<const T*>(in);in+=count*sizeof(T);return values;
}
template<auto& P,Op opcode,bool is_draw,bool wide_only=false,class F=std::remove_reference_t<decltype(P)>>struct Scalar;
template<auto& P,Op opcode,bool is_draw,bool wide_only,class... A>
struct Scalar<P,opcode,is_draw,wide_only,void(VKAPI_PTR*)(CB,A...)>{
    static void VKAPI_CALL call(CB cb,A... args){
        if(wide_only?wide_async(cb):async(cb)){
            auto* dst=engine().packet(cb,opcode,sizeof...(A)*8,is_draw);
            ((put(dst,word(args))),...);
        }else {boundary();orig<P>(cb,args...);}
    }
    template<size_t... I>static void run(CB cb,const Byte* src,std::index_sequence<I...>){
        orig<P>(cb,unpack<A>(src+8*I)...);
    }
    static void replay(CB cb,const Byte* src){run(cb,src,std::index_sequence_for<A...>{});}
};
// Direct commands on the producer acquire the command buffer after all prior packets.
template<auto& P,class F=std::remove_reference_t<decltype(P)>>struct Barrier;
template<auto& P,class R,class... A>struct Barrier<P,R(VKAPI_PTR*)(A...)>{
    static R VKAPI_CALL call(A... a){boundary();return orig<P>(a...);}
};
template<auto& P>void synchronous(){wrap<P>(Barrier<P>::call);}
struct alignas(8) Pipeline {VkPipeline pipeline;VkPipelineBindPoint bind_point;};
struct alignas(8) Sets {VkPipelineLayout layout;uint32_t first,n,offsets;VkPipelineBindPoint bind_point;};
struct alignas(8) Vertex {uint32_t first,n;};
struct alignas(8) Input {uint32_t nb,na;};
struct alignas(8) Push {VkPipelineLayout layout;VkShaderStageFlags stages;uint32_t offset,n;};

void VKAPI_CALL pipeline(CB cb,VkPipelineBindPoint bp,VkPipeline p){
    if(async(cb) && (bp==VK_PIPELINE_BIND_POINT_GRAPHICS || (bp==VK_PIPELINE_BIND_POINT_COMPUTE && wide_async(cb)))){
        auto* dst=engine().packet(cb,Op::Pipeline,sizeof(Pipeline),false);put(dst,Pipeline{p,bp});return;
    }
    boundary();orig<vkCmdBindPipeline>(cb,bp,p);
}
void VKAPI_CALL binds(CB cb,VkPipelineBindPoint bp,VkPipelineLayout l,uint32_t first,uint32_t n,
                      const VkDescriptorSet* sets,uint32_t nd,const uint32_t* offsets){
    // From now on an update can target a set that a queued bind will consume.
    fresh_set={};
    if(async(cb) && (bp==VK_PIPELINE_BIND_POINT_GRAPHICS || (bp==VK_PIPELINE_BIND_POINT_COMPUTE && wide_async(cb)))){
        const size_t size=sizeof(Sets)+size_t(n)*sizeof(*sets)+size_t(nd)*sizeof(*offsets);
        if(auto* dst=engine().packet(cb,Op::Sets,size,false)){
            put(dst,Sets{l,first,n,nd,bp});array(dst,sets,n);array(dst,offsets,nd);return;
        }
    }
    boundary();orig<vkCmdBindDescriptorSets>(cb,bp,l,first,n,sets,nd,offsets);
}
void VKAPI_CALL vertex(CB cb,uint32_t first,uint32_t n,const VkBuffer* buffers,const VkDeviceSize* offsets){
    if(async(cb)){
        const size_t size=sizeof(Vertex)+size_t(n)*(sizeof(*buffers)+sizeof(*offsets));
        if(auto* dst=engine().packet(cb,Op::VertexBuffers,size,false)){
            put(dst,Vertex{first,n});array(dst,buffers,n);array(dst,offsets,n);return;
        }
    }
    boundary();orig<vkCmdBindVertexBuffers>(cb,first,n,buffers,offsets);
}
void VKAPI_CALL inputs(CB cb,uint32_t nb,const VkVertexInputBindingDescription2EXT* b,
                       uint32_t na,const VkVertexInputAttributeDescription2EXT* a){
    if(async(cb)){
        bool extended=false;
        for(uint32_t i=0;i<nb;i++)extended|=b[i].pNext!=nullptr;
        for(uint32_t i=0;i<na;i++)extended|=a[i].pNext!=nullptr;
        if(!extended)if(auto* dst=engine().packet(cb,Op::VertexInput,sizeof(Input)+nb*sizeof(*b)+na*sizeof(*a),false)){
            put(dst,Input{nb,na});array(dst,b,nb);array(dst,a,na);return;
        }
    }
    boundary();orig<vkCmdSetVertexInputEXT>(cb,nb,b,na,a);
}
template<auto& P,Op op,class T>void VKAPI_CALL rect(CB cb,uint32_t first,uint32_t n,const T* data){
    if(async(cb))if(auto* dst=engine().packet(cb,op,sizeof(Vertex)+n*sizeof(T),false)){
        put(dst,Vertex{first,n});array(dst,data,n);return;
    }
    boundary();orig<P>(cb,first,n,data);
}
void VKAPI_CALL blend(CB cb,const float v[4]){
    if(async(cb)){auto* dst=engine().packet(cb,Op::Blend,4*sizeof(float),false);array(dst,v,4);return;}
    boundary();orig<vkCmdSetBlendConstants>(cb,v);
}
void VKAPI_CALL push(CB cb,VkPipelineLayout l,VkShaderStageFlags stages,uint32_t offset,uint32_t n,const void* p){
    if(async(cb) && (!(stages & ~VK_SHADER_STAGE_ALL_GRAPHICS) || wide_async(cb))){
        if(auto* dst=engine().packet(cb,Op::Push,sizeof(Push)+size_t(n),false)){
            put(dst,Push{l,stages,offset,n});if(n)memcpy(dst,p,n);return;
        }
    }
    boundary();orig<vkCmdPushConstants>(cb,l,stages,offset,n,p);
}
VkResult VKAPI_CALL allocate_sets(VkDevice d,const VkDescriptorSetAllocateInfo* info,VkDescriptorSet* out){
    const auto result=orig<vkAllocateDescriptorSets>(d,info,out);
    fresh_set=result==VK_SUCCESS && info->descriptorSetCount==1?out[0]:VK_NULL_HANDLE;
    return result;
}
void VKAPI_CALL update_sets(VkDevice d,uint32_t n,const VkWriteDescriptorSet* writes,uint32_t nc,const VkCopyDescriptorSet* copies){
    if(scope_depth && enabled){
        bool fresh=!nc && fresh_set;
        for(uint32_t i=0;fresh && i<n;++i)fresh=writes[i].dstSet==fresh_set;
        if(!fresh)boundary();
    }
    fresh_set={};
    orig<vkUpdateDescriptorSets>(d,n,writes,nc,copies);
}
template<auto& P>void VKAPI_CALL update_template(VkDevice d,VkDescriptorSet set,VkDescriptorUpdateTemplate layout,const void* data){
    if(set!=fresh_set)boundary();
    fresh_set={};
    orig<P>(d,set,layout,data);
}
struct alignas(8) PassBegin {
    VkRenderPass pass;VkFramebuffer framebuffer;VkRect2D area;uint32_t n;VkSubpassContents contents;
};
struct alignas(8) BarrierInfo {
    VkPipelineStageFlags src,dst;VkDependencyFlags flags;uint32_t nm,nb,ni;
};
struct alignas(8) BufferCopy {VkBuffer src,dst;uint32_t n;};
struct alignas(8) BufferImage {VkBuffer buffer;VkImage image;VkImageLayout layout;uint32_t n;};
struct alignas(8) ImagePair {VkImage src,dst;VkImageLayout sl,dl;uint32_t n;VkFilter filter;};
struct alignas(8) ClearImage {VkImage image;VkImageLayout layout;uint32_t n;VkClearValue value;};
struct alignas(8) Update {VkBuffer buffer;VkDeviceSize offset,size;};

template<Op op,class H,class T>bool append_array(CB cb,const H& h,uint32_t n,const T* values){
    static_assert(alignof(H)==8 && alignof(T)<=8);
    if(!wide_async(cb))return false;
    if(auto* dst=engine().packet(cb,op,sizeof(H)+size_t(n)*sizeof(T),false)){
        put(dst,h);array(dst,values,n);return true;
    }
    return false;
}
void VKAPI_CALL begin_pass(CB cb,const VkRenderPassBeginInfo* info,VkSubpassContents contents){
    if(!wide_async(cb) || !info || info->pNext || !append_array<Op::BeginPass>(cb,
        PassBegin{info->renderPass,info->framebuffer,info->renderArea,info->clearValueCount,contents},
        info->clearValueCount,info->pClearValues)){
        boundary();orig<vkCmdBeginRenderPass>(cb,info,contents);
    }
    if(scope_depth)graphics=contents==VK_SUBPASS_CONTENTS_INLINE?cb:VK_NULL_HANDLE;
}
void VKAPI_CALL end_pass(CB cb){
    if(wide_async(cb))engine().packet(cb,Op::EndPass,0,false);
    else{boundary();orig<vkCmdEndRenderPass>(cb);}
    if(scope_depth)graphics={};
}
template<class T>bool no_extensions(const T* values,uint32_t n){
    for(uint32_t i=0;i<n;i++)if(values[i].pNext)return false;
    return true;
}
void VKAPI_CALL barrier(CB cb,VkPipelineStageFlags src,VkPipelineStageFlags dst,VkDependencyFlags flags,
        uint32_t nm,const VkMemoryBarrier* m,uint32_t nb,const VkBufferMemoryBarrier* b,uint32_t ni,const VkImageMemoryBarrier* im){
    if(wide_async(cb) && no_extensions(m,nm) && no_extensions(b,nb) && no_extensions(im,ni)){
        const size_t size=sizeof(BarrierInfo)+size_t(nm)*sizeof(*m)+size_t(nb)*sizeof(*b)+size_t(ni)*sizeof(*im);
        if(auto* out=engine().packet(cb,Op::Barrier,size,false)){
            put(out,BarrierInfo{src,dst,flags,nm,nb,ni});array(out,m,nm);array(out,b,nb);array(out,im,ni);return;
        }
    }
    boundary();orig<vkCmdPipelineBarrier>(cb,src,dst,flags,nm,m,nb,b,ni,im);
}
void VKAPI_CALL copy_buffer(CB cb,VkBuffer src,VkBuffer dst,uint32_t n,const VkBufferCopy* r){
    if(append_array<Op::BufferCopy>(cb,BufferCopy{src,dst,n},n,r))return;
    boundary();orig<vkCmdCopyBuffer>(cb,src,dst,n,r);
}
void VKAPI_CALL to_image(CB cb,VkBuffer src,VkImage dst,VkImageLayout l,uint32_t n,const VkBufferImageCopy* r){
    if(append_array<Op::BufferToImage>(cb,BufferImage{src,dst,l,n},n,r))return;
    boundary();orig<vkCmdCopyBufferToImage>(cb,src,dst,l,n,r);
}
void VKAPI_CALL to_buffer(CB cb,VkImage src,VkImageLayout l,VkBuffer dst,uint32_t n,const VkBufferImageCopy* r){
    if(append_array<Op::ImageToBuffer>(cb,BufferImage{dst,src,l,n},n,r))return;
    boundary();orig<vkCmdCopyImageToBuffer>(cb,src,l,dst,n,r);
}
void VKAPI_CALL copy_image(CB cb,VkImage src,VkImageLayout sl,VkImage dst,VkImageLayout dl,uint32_t n,const VkImageCopy* r){
    if(append_array<Op::ImageCopy>(cb,ImagePair{src,dst,sl,dl,n,VK_FILTER_NEAREST},n,r))return;
    boundary();orig<vkCmdCopyImage>(cb,src,sl,dst,dl,n,r);
}
void VKAPI_CALL blit(CB cb,VkImage src,VkImageLayout sl,VkImage dst,VkImageLayout dl,uint32_t n,const VkImageBlit* r,VkFilter f){
    if(append_array<Op::Blit>(cb,ImagePair{src,dst,sl,dl,n,f},n,r))return;
    boundary();orig<vkCmdBlitImage>(cb,src,sl,dst,dl,n,r,f);
}
void VKAPI_CALL attachments(CB cb,uint32_t na,const VkClearAttachment* a,uint32_t nr,const VkClearRect* r){
    if(wide_async(cb)){
        const size_t size=sizeof(Vertex)+size_t(na)*sizeof(*a)+size_t(nr)*sizeof(*r);
        if(auto* out=engine().packet(cb,Op::ClearAttachments,size,false)){
            put(out,Vertex{na,nr});array(out,a,na);array(out,r,nr);return;
        }
    }
    boundary();orig<vkCmdClearAttachments>(cb,na,a,nr,r);
}
void VKAPI_CALL clear_color(CB cb,VkImage im,VkImageLayout l,const VkClearColorValue* v,uint32_t n,const VkImageSubresourceRange* r){
    if(wide_async(cb)){
        ClearImage h{im,l,n,{}};h.value.color=*v;
        if(append_array<Op::ClearColor>(cb,h,n,r))return;
    }
    boundary();orig<vkCmdClearColorImage>(cb,im,l,v,n,r);
}
void VKAPI_CALL clear_depth(CB cb,VkImage im,VkImageLayout l,const VkClearDepthStencilValue* v,uint32_t n,const VkImageSubresourceRange* r){
    if(wide_async(cb)){
        ClearImage h{im,l,n,{}};h.value.depthStencil=*v;
        if(append_array<Op::ClearDepth>(cb,h,n,r))return;
    }
    boundary();orig<vkCmdClearDepthStencilImage>(cb,im,l,v,n,r);
}
void VKAPI_CALL update_buffer(CB cb,VkBuffer buf,VkDeviceSize offset,VkDeviceSize n,const void* data){
    if(n<=block_bytes && append_array<Op::UpdateBuffer>(cb,Update{buf,offset,n},uint32_t(n),static_cast<const Byte*>(data)))return;
    boundary();orig<vkCmdUpdateBuffer>(cb,buf,offset,n,data);
}
void replay(const Batch& batch){
    CB cb=batch.cb;
    for(size_t at=0;at<batch.used;){
        auto* base=batch.bytes.data()+at;
        auto head=unpack<Header>(base);const Byte* p=base+sizeof(Header);at+=head.bytes;
        switch(head.op){
#define REPLAY(name,draw) case Op::name: Scalar<name,Op::name,draw>::replay(cb,p);break;
        SCALARS(REPLAY)
#undef REPLAY
#define REPLAY_WIDE(name,draw) case Op::name: Scalar<name,Op::name,draw,true>::replay(cb,p);break;
        WIDE_SCALARS(REPLAY_WIDE)
#undef REPLAY_WIDE
        case Op::Pipeline:{auto h=unpack<Pipeline>(p);orig<vkCmdBindPipeline>(cb,h.bind_point,h.pipeline);break;}
        case Op::Sets:{
            const auto h=unpack<Sets>(p);p+=sizeof(h);const auto* sets=view<VkDescriptorSet>(p,h.n);
            orig<vkCmdBindDescriptorSets>(cb,h.bind_point,h.layout,h.first,h.n,sets,h.offsets,
                                         view<uint32_t>(p,h.offsets));break;}
        case Op::VertexBuffers:{
            auto h=unpack<Vertex>(p);p+=sizeof(h);const auto* buffers=view<VkBuffer>(p,h.n);
            orig<vkCmdBindVertexBuffers>(cb,h.first,h.n,buffers,view<VkDeviceSize>(p,h.n));break;}
        case Op::VertexInput:{
            auto h=unpack<Input>(p);p+=sizeof(h);auto* bindings=view<VkVertexInputBindingDescription2EXT>(p,h.nb);
            orig<vkCmdSetVertexInputEXT>(cb,h.nb,bindings,h.na,view<VkVertexInputAttributeDescription2EXT>(p,h.na));break;}
        case Op::Viewport:{
            auto h=unpack<Vertex>(p);p+=sizeof(h);orig<vkCmdSetViewport>(cb,h.first,h.n,view<VkViewport>(p,h.n));break;}
        case Op::Scissor:{
            auto h=unpack<Vertex>(p);p+=sizeof(h);orig<vkCmdSetScissor>(cb,h.first,h.n,view<VkRect2D>(p,h.n));break;}
        case Op::Blend:orig<vkCmdSetBlendConstants>(cb,view<float>(p,4));break;
        case Op::Push:{
            auto h=unpack<Push>(p);p+=sizeof(h);orig<vkCmdPushConstants>(cb,h.layout,h.stages,h.offset,h.n,p);break;}
        case Op::BeginPass:{
            auto h=unpack<PassBegin>(p);p+=sizeof(h);
            VkRenderPassBeginInfo bi{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO,nullptr,h.pass,h.framebuffer,h.area,h.n,
                                      h.n?view<VkClearValue>(p,h.n):nullptr};
            orig<vkCmdBeginRenderPass>(cb,&bi,h.contents);break;}
        case Op::EndPass:orig<vkCmdEndRenderPass>(cb);break;
        case Op::Barrier:{
            auto h=unpack<BarrierInfo>(p);p+=sizeof(h);
            const auto* m=view<VkMemoryBarrier>(p,h.nm);const auto* b=view<VkBufferMemoryBarrier>(p,h.nb);
            orig<vkCmdPipelineBarrier>(cb,h.src,h.dst,h.flags,h.nm,m,h.nb,b,h.ni,view<VkImageMemoryBarrier>(p,h.ni));break;}
        case Op::BufferCopy:{
            auto h=unpack<BufferCopy>(p);p+=sizeof(h);orig<vkCmdCopyBuffer>(cb,h.src,h.dst,h.n,view<VkBufferCopy>(p,h.n));break;}
        case Op::BufferToImage:{
            auto h=unpack<BufferImage>(p);p+=sizeof(h);orig<vkCmdCopyBufferToImage>(cb,h.buffer,h.image,h.layout,h.n,view<VkBufferImageCopy>(p,h.n));break;}
        case Op::ImageToBuffer:{
            auto h=unpack<BufferImage>(p);p+=sizeof(h);orig<vkCmdCopyImageToBuffer>(cb,h.image,h.layout,h.buffer,h.n,view<VkBufferImageCopy>(p,h.n));break;}
        case Op::ImageCopy:{
            auto h=unpack<ImagePair>(p);p+=sizeof(h);orig<vkCmdCopyImage>(cb,h.src,h.sl,h.dst,h.dl,h.n,view<VkImageCopy>(p,h.n));break;}
        case Op::Blit:{
            auto h=unpack<ImagePair>(p);p+=sizeof(h);orig<vkCmdBlitImage>(cb,h.src,h.sl,h.dst,h.dl,h.n,view<VkImageBlit>(p,h.n),h.filter);break;}
        case Op::ClearAttachments:{
            auto h=unpack<Vertex>(p);p+=sizeof(h);const auto* a=view<VkClearAttachment>(p,h.first);
            orig<vkCmdClearAttachments>(cb,h.first,a,h.n,view<VkClearRect>(p,h.n));break;}
        case Op::ClearColor:{
            auto h=unpack<ClearImage>(p);p+=sizeof(h);orig<vkCmdClearColorImage>(cb,h.image,h.layout,&h.value.color,h.n,view<VkImageSubresourceRange>(p,h.n));break;}
        case Op::ClearDepth:{
            auto h=unpack<ClearImage>(p);p+=sizeof(h);orig<vkCmdClearDepthStencilImage>(cb,h.image,h.layout,&h.value.depthStencil,h.n,view<VkImageSubresourceRange>(p,h.n));break;}
        case Op::UpdateBuffer:{
            auto h=unpack<Update>(p);p+=sizeof(h);orig<vkCmdUpdateBuffer>(cb,h.buffer,h.offset,h.size,p);break;}
        }
    }
}
} // namespace

RunScope::RunScope(){++scope_depth;}
RunScope::~RunScope(){if(--scope_depth==0){if(enabled)engine().drain();graphics=primary={};}}
void set_mode(bool value){
    if(value==enabled)return;
    if(enabled)engine().drain();
    if(value && !started){(void)engine();started=true;}
    enabled=value;
}
void set_wide(bool value){if(wide!=value){drain();wide=value;}}
bool set_batch_ops(size_t count){
    if(!count)return false;
    engine().set_target(count);started=true;return true;
}
void adopt_command_buffer(CB cb){if(scope_depth && primary!=cb){boundary();primary=cb;}}
void adopt_render_pass(CB cb){drain();graphics=primary=cb;}
void drain(){if(started)engine().drain();}
Stats take_stats(){return started?engine().take():Stats{};}

void install(VkContext& v){
    static bool installed=false;if(installed)return;
    if(!vkCmdBeginRenderPass || !vkCmdEndRenderPass)std::abort();
    installed=true;
    indexed_count=v.draw_indexed_indirect_count;plain_count=v.draw_indirect_count;
#define HOOK(name,draw) wrap<name>(Scalar<name,Op::name,draw>::call);
    SCALARS(HOOK)
#undef HOOK
#define HOOK_WIDE(name,draw) wrap<name>(Scalar<name,Op::name,draw,true>::call);
    WIDE_SCALARS(HOOK_WIDE)
#undef HOOK_WIDE
    v.draw_indexed_indirect_count=indexed_count;v.draw_indirect_count=plain_count;
    wrap<vkCmdBeginRenderPass>(begin_pass);wrap<vkCmdEndRenderPass>(end_pass);
    wrap<vkCmdPipelineBarrier>(barrier);wrap<vkCmdClearAttachments>(attachments);wrap<vkCmdCopyBuffer>(copy_buffer);
    wrap<vkCmdCopyImage>(copy_image);wrap<vkCmdBlitImage>(blit);wrap<vkCmdCopyBufferToImage>(to_image);
    wrap<vkCmdCopyImageToBuffer>(to_buffer);wrap<vkCmdClearColorImage>(clear_color);wrap<vkCmdClearDepthStencilImage>(clear_depth);
    wrap<vkCmdUpdateBuffer>(update_buffer);
    wrap<vkCmdBindPipeline>(pipeline);wrap<vkCmdBindDescriptorSets>(binds);wrap<vkCmdBindVertexBuffers>(vertex);
    wrap<vkCmdSetVertexInputEXT>(inputs);wrap<vkCmdSetViewport>(rect<vkCmdSetViewport,Op::Viewport,VkViewport>);
    wrap<vkCmdSetScissor>(rect<vkCmdSetScissor,Op::Scissor,VkRect2D>);wrap<vkCmdSetBlendConstants>(blend);
    wrap<vkCmdPushConstants>(push);
    wrap<vkAllocateDescriptorSets>(allocate_sets);wrap<vkUpdateDescriptorSets>(update_sets);
    wrap<vkUpdateDescriptorSetWithTemplate>(update_template<vkUpdateDescriptorSetWithTemplate>);
    wrap<vkUpdateDescriptorSetWithTemplateKHR>(update_template<vkUpdateDescriptorSetWithTemplateKHR>);
#define SYNC(P) synchronous<P>();
    SYNC(vkCmdNextSubpass) SYNC(vkCmdExecuteCommands) SYNC(vkCmdCopyQueryPoolResults) SYNC(vkCmdSetEvent)
    SYNC(vkCmdResetEvent) SYNC(vkCmdWaitEvents)
    SYNC(vkResetCommandPool) SYNC(vkAllocateCommandBuffers) SYNC(vkFreeCommandBuffers)
    SYNC(vkDestroyCommandPool) SYNC(vkResetDescriptorPool) SYNC(vkFreeDescriptorSets) SYNC(vkDestroyDescriptorPool)
    SYNC(vkDestroyBuffer) SYNC(vkDestroyImage) SYNC(vkDestroyImageView) SYNC(vkDestroySampler)
    SYNC(vkDestroyPipeline) SYNC(vkDestroyPipelineLayout) SYNC(vkDestroyDescriptorSetLayout) SYNC(vkDestroyFramebuffer)
    SYNC(vkDestroyRenderPass) SYNC(vkDestroyQueryPool) SYNC(vkFreeMemory) SYNC(vkQueueSubmit)
    SYNC(vkDeviceWaitIdle) SYNC(vkQueueWaitIdle) SYNC(vkDestroyDevice)
#undef SYNC
    wrap<vkBeginCommandBuffer>(+[](CB cb,const VkCommandBufferBeginInfo* info){
        boundary();if(scope_depth && cb==primary)primary=graphics={};
        return orig<vkBeginCommandBuffer>(cb,info);
    });
    wrap<vkEndCommandBuffer>(+[](CB cb){
        boundary();if(scope_depth && cb==primary)primary=graphics={};
        return orig<vkEndCommandBuffer>(cb);
    });
    wrap<vkResetCommandBuffer>(+[](CB cb,VkCommandBufferResetFlags flags){
        boundary();if(scope_depth && cb==primary)primary=graphics={};
        return orig<vkResetCommandBuffer>(cb,flags);
    });
}
} // namespace nvn::threaded
