#include "threaded.h"
#include <array>
#include <atomic>
#include <cassert>
#include <chrono>
#include <cstdio>
#include <cstring>
#include <thread>
#include <vector>
#include "mock_pointers.inc"

using namespace nvn::threaded;
using CB=VkCommandBuffer;
using Event=std::array<uint64_t,6>;
template<class T>T handle(uintptr_t x){return reinterpret_cast<T>(x);}
static std::thread::id producer;
static std::atomic_flag recording=ATOMIC_FLAG_INIT;
static std::atomic<unsigned> worker_calls{},resource_updates{};
static std::vector<Event> events;
static std::atomic<unsigned> version{};
static bool threaded_case=false,wide_case=false;
static void record(Event e,bool synchronous=false){
    assert(!recording.test_and_set());
    bool on_producer=std::this_thread::get_id()==producer;
    if(synchronous || !threaded_case)assert(on_producer);
    if(!on_producer)++worker_calls;
    events.push_back(e);
    if(e[0]==8 && e[1]%23==0)std::this_thread::sleep_for(std::chrono::microseconds(50));
    recording.clear();
}
static void VKAPI_CALL begin(CB,const VkRenderPassBeginInfo* info,VkSubpassContents){
    record({1,info?uintptr_t(info->framebuffer):0,info?info->clearValueCount:0,
        info && info->clearValueCount?info->pClearValues[info->clearValueCount-1].color.uint32[2]:0},
        !wide_case || !info || info->pNext);
}
static void VKAPI_CALL end(CB){record({2},!wide_case);}
static void VKAPI_CALL pipeline(CB,VkPipelineBindPoint bp,VkPipeline p){record({3,uint64_t(bp),uintptr_t(p)},!wide_case && bp==VK_PIPELINE_BIND_POINT_COMPUTE);}
static void VKAPI_CALL sets(CB,VkPipelineBindPoint,VkPipelineLayout,uint32_t,uint32_t n,const VkDescriptorSet* s,uint32_t nd,const uint32_t* o){
    record({4,n,uintptr_t(s[n-1]),nd,nd?o[nd-1]:0,version.load()});
}
static void VKAPI_CALL vertex(CB,uint32_t first,uint32_t n,const VkBuffer* b,const VkDeviceSize* off){
    record({5,first,n,uintptr_t(b[n-1]),off[n-1]});
}
static void VKAPI_CALL input(CB,uint32_t nb,const VkVertexInputBindingDescription2EXT* b,
                            uint32_t na,const VkVertexInputAttributeDescription2EXT* a){
    record({6,nb,b[0].stride,na,a[0].offset,uintptr_t(b[0].pNext)},b[0].pNext!=nullptr);
}
static void VKAPI_CALL push(CB,VkPipelineLayout,VkShaderStageFlags stages,uint32_t off,uint32_t n,const void* data){
    uint32_t value;memcpy(&value,data,4);record({7,stages,off,n,value});
}
static void VKAPI_CALL draw(CB,uint32_t n,uint32_t inst,uint32_t first,uint32_t base){record({8,n,inst,first,base});}
static void VKAPI_CALL counted(CB,VkBuffer b,VkDeviceSize off,VkBuffer c,VkDeviceSize co,uint32_t n,uint32_t stride){
    record({9,uintptr_t(b),off,uintptr_t(c),co,(uint64_t(n)<<32)|stride});
}
static void VKAPI_CALL stamp(CB,VkPipelineStageFlagBits,VkQueryPool,uint32_t id){record({10,id},!wide_case);}
static void VKAPI_CALL dispatch(CB,uint32_t x,uint32_t y,uint32_t z){record({11,x,y,z},!wide_case);}
static void VKAPI_CALL viewport(CB,uint32_t,uint32_t n,const VkViewport* vp){record({12,n,uint64_t(vp[n-1].width)});}
static VkResult VKAPI_CALL allocate(VkDevice,const VkDescriptorSetAllocateInfo*,VkDescriptorSet* out){
    assert(std::this_thread::get_id()==producer);*out=handle<VkDescriptorSet>(100);return VK_SUCCESS;
}
static void VKAPI_CALL update(VkDevice,uint32_t,const VkWriteDescriptorSet* writes,uint32_t,const VkCopyDescriptorSet*){
    assert(std::this_thread::get_id()==producer);
    if(writes->dstSet==handle<VkDescriptorSet>(21)){assert(!recording.test());++version;}
    ++resource_updates;
}
static void VKAPI_CALL barrier(CB,VkPipelineStageFlags src,VkPipelineStageFlags dst,VkDependencyFlags,uint32_t nm,const VkMemoryBarrier* m,
        uint32_t nb,const VkBufferMemoryBarrier* b,uint32_t ni,const VkImageMemoryBarrier* im){
    record({13,src,dst,nm?m[nm-1].srcAccessMask:0,nb?b[nb-1].size:0,ni?im[ni-1].subresourceRange.baseArrayLayer:0},
           !wide_case || (nm && m[0].pNext));
}
static VkResult VKAPI_CALL end_cb(CB){record({14},true);return VK_SUCCESS;}
static Stats run(nvn::VkContext& ctx,bool mode,bool wide=false){
    events.clear();worker_calls=0;version=0;set_mode(mode);set_wide(wide);threaded_case=mode;wide_case=wide;take_stats();
    CB cb=handle<CB>(1);auto p=handle<VkPipeline>(2);auto l=handle<VkPipelineLayout>(3);
    auto b=handle<VkBuffer>(4),c=handle<VkBuffer>(5);
    {
        RunScope scope;
        adopt_command_buffer(cb);
        vkCmdBeginRenderPass(cb,nullptr,VK_SUBPASS_CONTENTS_INLINE);
        for(unsigned i=0;i<600;i++){
            vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,p);
            VkDescriptorSet ds[]{handle<VkDescriptorSet>(20),handle<VkDescriptorSet>(21)};
            uint32_t offsets[]{i,32+i,64+i};
            vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,l,0,2,ds,3,offsets);
            VkDeviceSize offs[]{i*4u,i*17u};VkBuffer buffers[]{b,c};
            vkCmdBindVertexBuffers(cb,0,2,buffers,offs);
            VkViewport vp{0,0,float(i+1),8,0,1};vkCmdSetViewport(cb,0,1,&vp);
            VkVertexInputBindingDescription2EXT v{VK_STRUCTURE_TYPE_VERTEX_INPUT_BINDING_DESCRIPTION_2_EXT,nullptr,0,i,VK_VERTEX_INPUT_RATE_VERTEX,1};
            VkVertexInputAttributeDescription2EXT a{VK_STRUCTURE_TYPE_VERTEX_INPUT_ATTRIBUTE_DESCRIPTION_2_EXT,nullptr,0,0,VK_FORMAT_R8_UNORM,i+4};
            if(i==471)v.pNext=&offs;
            vkCmdSetVertexInputEXT(cb,1,&v,1,&a);
            vkCmdPushConstants(cb,l,VK_SHADER_STAGE_VERTEX_BIT,4,4,&i);
            vkCmdDraw(cb,i,3,7,4);
            ctx.draw_indexed_indirect_count(cb,b,i*128u,c,i*4u,2,20);
            if(i==297){
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w.dstSet=ds[1];
                vkUpdateDescriptorSets({},1,&w,0,nullptr);
            }
            if(i%8==2){
                VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorSetCount=1;
                VkDescriptorSet fresh;vkAllocateDescriptorSets({},&ai,&fresh);
                VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w.dstSet=fresh;
                vkUpdateDescriptorSets({},1,&w,0,nullptr);
            }
            if(i==490)vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,{},9);
        }
        vkCmdEndRenderPass(cb);
        vkCmdPipelineBarrier(cb,0,0,0,0,nullptr,0,nullptr,0,nullptr);
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,p);
        vkCmdDispatch(cb,1,2,3);vkEndCommandBuffer(cb);
    }
    return take_stats();
}
static void more_hooks(){
    vkDestroyBuffer=+[](VkDevice,VkBuffer b,const VkAllocationCallbacks*){record({29,uintptr_t(b)},true);};
    vkResetDescriptorPool=+[](VkDevice,VkDescriptorPool p,VkDescriptorPoolResetFlags f){record({30,uintptr_t(p),f},true);return VK_SUCCESS;};
    vkQueueSubmit=+[](VkQueue queue,uint32_t n,const VkSubmitInfo*,VkFence fence){record({31,uintptr_t(queue),n,uintptr_t(fence)},true);return VK_SUCCESS;};
    vkCmdCopyBuffer=+[](CB,VkBuffer b,VkBuffer d,uint32_t n,const VkBufferCopy* r){
        record({15,uintptr_t(b),uintptr_t(d),n,r[0].srcOffset,r[n-1].size},!wide_case || n>=800);};
    vkCmdCopyImage=+[](CB,VkImage s,VkImageLayout sl,VkImage d,VkImageLayout dl,uint32_t n,const VkImageCopy* r){
        record({16,uintptr_t(s),uintptr_t(d),uint64_t(sl),uint64_t(dl),r[n-1].extent.width},!wide_case);};
    vkCmdCopyBufferToImage=+[](CB,VkBuffer b,VkImage im,VkImageLayout l,uint32_t n,const VkBufferImageCopy* r){
        record({17,uintptr_t(b),uintptr_t(im),uint64_t(l),n,r[n-1].bufferOffset},!wide_case);};
    vkCmdCopyImageToBuffer=+[](CB,VkImage im,VkImageLayout l,VkBuffer b,uint32_t n,const VkBufferImageCopy* r){
        record({18,uintptr_t(b),uintptr_t(im),uint64_t(l),n,r[n-1].bufferOffset},!wide_case);};
    vkCmdBlitImage=+[](CB,VkImage s,VkImageLayout,VkImage d,VkImageLayout,uint32_t n,const VkImageBlit* r,VkFilter f){
        record({19,uintptr_t(s),uintptr_t(d),n,uint64_t(r[n-1].dstOffsets[1].x),uint64_t(f)},!wide_case);};
    vkCmdClearAttachments=+[](CB,uint32_t n,const VkClearAttachment* a,uint32_t nr,const VkClearRect* r){
        record({20,n,a[n-1].clearValue.color.uint32[0],nr,r[nr-1].baseArrayLayer},!wide_case);};
    vkCmdClearColorImage=+[](CB,VkImage im,VkImageLayout l,const VkClearColorValue* c,uint32_t n,const VkImageSubresourceRange* r){
        record({21,uintptr_t(im),uint64_t(l),c->uint32[2],n,r[n-1].layerCount},!wide_case);};
    vkCmdClearDepthStencilImage=+[](CB,VkImage im,VkImageLayout l,const VkClearDepthStencilValue* c,uint32_t n,const VkImageSubresourceRange* r){
        record({22,uintptr_t(im),uint64_t(l),c->stencil,n,r[n-1].levelCount},!wide_case);};
    vkCmdUpdateBuffer=+[](CB,VkBuffer b,VkDeviceSize o,VkDeviceSize n,const void* bytes){
        record({23,uintptr_t(b),o,n,static_cast<const unsigned char*>(bytes)[n-1]},!wide_case);};
    vkCmdFillBuffer=+[](CB,VkBuffer b,VkDeviceSize o,VkDeviceSize n,uint32_t value){
        record({24,uintptr_t(b),o,n,value},!wide_case);};
    vkCmdBeginQuery=+[](CB,VkQueryPool pool,uint32_t index,VkQueryControlFlags flags){record({25,uintptr_t(pool),index,flags},!wide_case);};
    vkCmdEndQuery=+[](CB,VkQueryPool pool,uint32_t index){record({26,uintptr_t(pool),index},!wide_case);};
    vkCmdResetQueryPool=+[](CB,VkQueryPool pool,uint32_t index,uint32_t n){record({27,uintptr_t(pool),index,n},!wide_case);};
    vkCmdDispatchIndirect=+[](CB,VkBuffer b,VkDeviceSize o){record({28,uintptr_t(b),o},!wide_case);};
}
static Stats cross_pass(bool enable,bool wide){
    events.clear();worker_calls=0;threaded_case=enable;wide_case=wide;set_mode(enable);set_wide(wide);take_stats();
    RunScope scope;auto cb=handle<CB>(128);adopt_command_buffer(cb);
    auto a=handle<VkBuffer>(4),b=handle<VkBuffer>(5);auto im=handle<VkImage>(6),src=handle<VkImage>(7);
    const auto layout=VK_IMAGE_LAYOUT_GENERAL;auto qp=handle<VkQueryPool>(9);
    VkRenderPassBeginInfo begin_info{VK_STRUCTURE_TYPE_RENDER_PASS_BEGIN_INFO};
    begin_info.framebuffer=handle<VkFramebuffer>(12);VkClearValue clears[2]{};begin_info.clearValueCount=2;begin_info.pClearValues=clears;
    for(uint32_t i=0;i<96;i++){
        VkMemoryBarrier mem{VK_STRUCTURE_TYPE_MEMORY_BARRIER};mem.srcAccessMask=i;
        VkBufferMemoryBarrier buffer{VK_STRUCTURE_TYPE_BUFFER_MEMORY_BARRIER};buffer.size=(uint64_t(i)<<32)+31;
        VkImageMemoryBarrier image{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};image.subresourceRange.baseArrayLayer=i+17;
        vkCmdPipelineBarrier(cb,i+1,i+2,0,1,&mem,1,&buffer,1,&image);
        vkCmdResetQueryPool(cb,qp,i,2);vkCmdBeginQuery(cb,qp,i,0);
        clears[1].color.uint32[2]=i+27;
        if(i==51)begin_info.pNext=&mem;
        vkCmdBeginRenderPass(cb,&begin_info,VK_SUBPASS_CONTENTS_INLINE);begin_info.pNext=nullptr;
        VkClearAttachment ca{};ca.clearValue.color.uint32[0]=i+50;VkClearRect cr{};cr.baseArrayLayer=i;
        vkCmdClearAttachments(cb,1,&ca,1,&cr);vkCmdDraw(cb,i,1,0,0);vkCmdEndRenderPass(cb);
        vkCmdEndQuery(cb,qp,i);vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,qp,i);
        VkDeviceSize big=(uint64_t(i)<<32)+8;
        VkBufferCopy copy[]{ {big,3,8},{big+4,17,i+123} };
        vkCmdCopyBuffer(cb,a,b,2,copy);
        VkBufferImageCopy region{};region.bufferOffset=big;
        vkCmdCopyBufferToImage(cb,a,im,layout,1,&region);vkCmdCopyImageToBuffer(cb,im,layout,b,1,&region);
        VkImageCopy ic{};ic.extent.width=i+100;vkCmdCopyImage(cb,src,layout,im,layout,1,&ic);
        VkImageBlit ib{};ib.dstOffsets[1].x=i+9;vkCmdBlitImage(cb,src,layout,im,layout,1,&ib,VK_FILTER_LINEAR);
        VkClearColorValue color{};color.uint32[2]=i+20;VkImageSubresourceRange range{};range.levelCount=i+1;range.layerCount=i+2;
        vkCmdClearColorImage(cb,im,layout,&color,1,&range);
        VkClearDepthStencilValue ds{.75f,i+4};vkCmdClearDepthStencilImage(cb,im,layout,&ds,1,&range);
        unsigned char data[12]{};data[11]=uint8_t(i+1);vkCmdUpdateBuffer(cb,a,big,12,data);memset(data,0,sizeof(data));
        vkCmdFillBuffer(cb,b,big,4,i);
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_COMPUTE,handle<VkPipeline>(88));
        VkDescriptorSet ss[]{handle<VkDescriptorSet>(21)};uint32_t o=i;
        vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_COMPUTE,handle<VkPipelineLayout>(4),0,1,ss,1,&o);
        vkCmdPushConstants(cb,handle<VkPipelineLayout>(4),VK_SHADER_STAGE_COMPUTE_BIT,0,4,&i);
        vkCmdDispatch(cb,i,2,1);vkCmdDispatchIndirect(cb,a,big);
        if(i==44){mem.pNext=&buffer;vkCmdPipelineBarrier(cb,0,0,0,1,&mem,0,nullptr,0,nullptr);}
    }
    std::vector<VkBufferCopy> oversized(800,{80,96,128});
    vkCmdCopyBuffer(cb,a,b,800,oversized.data());
    vkCmdFillBuffer(cb,b,0,64,99);vkDestroyBuffer({},handle<VkBuffer>(8192),nullptr);
    vkCmdFillBuffer(cb,b,0,64,100);vkResetDescriptorPool({},handle<VkDescriptorPool>(31),0);
    vkEndCommandBuffer(cb);vkQueueSubmit(handle<VkQueue>(6),0,nullptr,handle<VkFence>(11));return take_stats();
}
int main(){
    producer=std::this_thread::get_id();
    nvn::VkContext ctx{};ctx.draw_indexed_indirect_count=counted;
    vkCmdBeginRenderPass=begin;vkCmdEndRenderPass=end;vkCmdBindPipeline=pipeline;vkCmdBindDescriptorSets=sets;
    vkCmdBindVertexBuffers=vertex;vkCmdSetVertexInputEXT=input;vkCmdPushConstants=push;vkCmdDraw=draw;
    vkCmdDispatch=dispatch;vkCmdWriteTimestamp=stamp;vkCmdSetViewport=viewport;vkCmdPipelineBarrier=barrier;
    vkAllocateDescriptorSets=allocate;vkUpdateDescriptorSets=update;vkEndCommandBuffer=end_cb;
    more_hooks();install(ctx);
    const auto a=run(ctx,false);assert(!a.commands && !worker_calls);
    const auto ref=events;
    const auto b=run(ctx,true);
    assert(ref==events && b.commands==worker_calls && b.draws==1200 && b.batches>1 && b.max_queued<=4);
    const auto w=run(ctx,true,true);
    assert(ref==events && w.commands==worker_calls && w.draws==1200 && w.commands>b.commands);
    assert(b.queue_full_wait_ns+b.drain_wait_ns==b.producer_wait_ns);
    // Adopt an already-open pass as the same-frame GPU comparison does.
    set_mode(false);set_wide(false);wide_case=false;events.clear();
    {RunScope scope;CB cb=handle<CB>(8);vkCmdBeginRenderPass(cb,nullptr,VK_SUBPASS_CONTENTS_INLINE);
     set_mode(true);adopt_render_pass(cb);vkCmdDraw(cb,4,1,0,0);drain();set_mode(false);vkCmdEndRenderPass(cb);}
    assert(take_stats().draws==1 && events.size()==3);
    cross_pass(false,false);const auto expected=events;
    for(size_t n:{1,16,48,160,1024}){
        assert(set_batch_ops(n));auto narrow=cross_pass(true,false);
        assert(events==expected && narrow.draws==96 && narrow.commands==worker_calls);
        auto broad=cross_pass(true,true);
        assert(events==expected && broad.draws==96 && broad.commands==worker_calls && broad.commands>narrow.commands);
        assert(broad.commands+7==expected.size()); // two pNext fallbacks, oversized transfer, four host/lifecycle boundaries
        printf("WIDE_OK batch=%zu events=%zu worker=%llu groups=%llu\n",n,expected.size(),
               (unsigned long long)broad.commands,(unsigned long long)broad.batches);
    }
    printf("PASS %zu ordered graphics/sync commands, %llu worker commands, %llu draws, %llu batches, %llu queue high-water\n",
           ref.size(),(unsigned long long)b.commands,(unsigned long long)b.draws,(unsigned long long)b.batches,(unsigned long long)b.max_queued);
}
