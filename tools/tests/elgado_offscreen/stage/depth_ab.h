#pragma once
#include "nnsdk/nvn/vk.h"
#include <array>
#include <algorithm>
#include <cinttypes>
#include <cstdio>
#include <cstring>
#include <time.h>
#include <vector>

namespace nvn::depth_stage {

inline uint64_t thread_ns() {
    timespec t{};
    clock_gettime(CLOCK_THREAD_CPUTIME_ID, &t);
    return uint64_t(t.tv_sec) * 1000000000 + t.tv_nsec;
}

struct Pass {
    uint64_t frame = 0, ordinal = 0;
    VkImage image{};
    VkFormat format{};
    VkImageSubresourceRange range{};
    VkExtent2D extent{};
    VkSampleCountFlagBits samples{};
    VkRenderPassBeginInfo begin{};
    VkAttachmentLoadOp depth_load{}, stencil_load{};
    VkAttachmentStoreOp depth_store{}, stencil_store{};
    VkImageAspectFlags writes{};  // conservative scan of draws and load/explicit clears
};

struct Overhead {
    uint64_t gate=0,classify=0,hooks=0,prefix_hooks=0,live_capture=0,cmd_through_capture=0;
};

// One outstanding capture at a time. The executor owns it on NvnSubmit.
// Both test arms target a private framebuffer. No replay writes the game attachment.
class DepthAB {
    enum class State { idle, recording, pending } state_ = State::idle;
    static constexpr VkImageAspectFlags aspects = VK_IMAGE_ASPECT_DEPTH_BIT | VK_IMAGE_ASPECT_STENCIL_BIT;
    VkContext* ctx_{};
    VkCommandBuffer owner_{};
    VkImage work_{};
    VkImageView view_{};
    VkFramebuffer fb_{};
    VkDeviceMemory work_mem_{}, memory_{};
    VkBuffer buffer_{};
    VkQueryPool queries_{};
    void* mapped_{};
    Pass pass_{};
    VkClearValue clear_{};
    VkDeviceSize stencil_at_{}, plane_size_{};
    uint32_t bits_{};
    bool coherent_{}, finished_{};
    uint64_t pairs_{};
    Overhead overhead_{};
    uint32_t draws_{}, groups_{};
    bool ba_{};
    struct Timings { uint64_t prep = 0, graphics = 0, total = 0, seed = 0; } cpu_[2]{};
    static constexpr int slots = 4; // initial, live final, baseline, candidate

    VkDevice device() const { return ctx_->device; }
    void destroy() {
        if (ctx_) {
            if (mapped_) vkUnmapMemory(device(), memory_);
            if (queries_) vkDestroyQueryPool(device(), queries_, nullptr);
            if (fb_) vkDestroyFramebuffer(device(), fb_, nullptr);
            if (view_) vkDestroyImageView(device(), view_, nullptr);
            if (work_) vkDestroyImage(device(), work_, nullptr);
            if (work_mem_) vkFreeMemory(device(), work_mem_, nullptr);
            if (buffer_) vkDestroyBuffer(device(), buffer_, nullptr);
            if (memory_) vkFreeMemory(device(), memory_, nullptr);
        }
        mapped_=nullptr;queries_={};fb_={};view_={};work_={};work_mem_={};buffer_={};memory_={};
        owner_={};finished_=false;state_=State::idle;
    }
    uint32_t type(uint32_t mask, VkMemoryPropertyFlags need, VkMemoryPropertyFlags prefer) const {
        auto& mem=ctx_->memory;
        for(auto flags:{need|prefer,need})
            for(uint32_t i=0;i<mem.memoryTypeCount;++i)
                if ((mask & (1u<<i)) && (mem.memoryTypes[i].propertyFlags & flags)==flags) return i;
        return UINT32_MAX;
    }
    bool allocate() {
        uint32_t count=0;
        vkGetPhysicalDeviceQueueFamilyProperties(ctx_->gpu,&count,nullptr);
        std::vector<VkQueueFamilyProperties> families(count);
        vkGetPhysicalDeviceQueueFamilyProperties(ctx_->gpu,&count,families.data());
        if(ctx_->queue_family>=count || !(bits_=families[ctx_->queue_family].timestampValidBits)) return false;
        auto alloc=[&](const VkMemoryRequirements& r,uint32_t mt,VkDeviceMemory& mem){
            if(mt==UINT32_MAX)return false;
            VkMemoryAllocateInfo a{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
            a.allocationSize=r.size;a.memoryTypeIndex=mt;
            return vkAllocateMemory(device(),&a,nullptr,&mem)==VK_SUCCESS;
        };
        VkImageCreateInfo im{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};
        im.imageType=VK_IMAGE_TYPE_2D;im.format=pass_.format;im.extent={pass_.extent.width,pass_.extent.height,1};
        im.mipLevels=im.arrayLayers=1;im.samples=VK_SAMPLE_COUNT_1_BIT;im.tiling=VK_IMAGE_TILING_OPTIMAL;
        im.usage=VK_IMAGE_USAGE_DEPTH_STENCIL_ATTACHMENT_BIT|VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;
        im.initialLayout=VK_IMAGE_LAYOUT_UNDEFINED;
        if(vkCreateImage(device(),&im,nullptr,&work_)!=VK_SUCCESS)return false;
        VkMemoryRequirements r;vkGetImageMemoryRequirements(device(),work_,&r);
        if(!alloc(r,type(r.memoryTypeBits,0,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT),work_mem_) ||
           vkBindImageMemory(device(),work_,work_mem_,0)!=VK_SUCCESS)return false;
        VkImageViewCreateInfo iv{VK_STRUCTURE_TYPE_IMAGE_VIEW_CREATE_INFO};
        iv.image=work_;iv.viewType=VK_IMAGE_VIEW_TYPE_2D;iv.format=pass_.format;iv.subresourceRange={aspects,0,1,0,1};
        if(vkCreateImageView(device(),&iv,nullptr,&view_)!=VK_SUCCESS)return false;
        VkFramebufferCreateInfo fi{VK_STRUCTURE_TYPE_FRAMEBUFFER_CREATE_INFO};
        fi.renderPass=pass_.begin.renderPass;fi.attachmentCount=1;fi.pAttachments=&view_;
        fi.width=pass_.extent.width;fi.height=pass_.extent.height;fi.layers=1;
        if(vkCreateFramebuffer(device(),&fi,nullptr,&fb_)!=VK_SUCCESS)return false;
        VkDeviceSize pixels=VkDeviceSize(pass_.extent.width)*pass_.extent.height;
        const auto alignment=std::max<VkDeviceSize>(4,ctx_->props.limits.optimalBufferCopyOffsetAlignment);
        auto align=[&](VkDeviceSize n){return (n+alignment-1)/alignment*alignment;};
        stencil_at_=align(4*pixels);plane_size_=align(stencil_at_+pixels);
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};bi.size=slots*plane_size_;
        bi.usage=VK_BUFFER_USAGE_TRANSFER_SRC_BIT|VK_BUFFER_USAGE_TRANSFER_DST_BIT;
        if(vkCreateBuffer(device(),&bi,nullptr,&buffer_)!=VK_SUCCESS)return false;
        vkGetBufferMemoryRequirements(device(),buffer_,&r);
        uint32_t mt=type(r.memoryTypeBits,VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT,VK_MEMORY_PROPERTY_HOST_CACHED_BIT|VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
        if(!alloc(r,mt,memory_) || vkBindBufferMemory(device(),buffer_,memory_,0)!=VK_SUCCESS ||
           vkMapMemory(device(),memory_,0,VK_WHOLE_SIZE,0,&mapped_)!=VK_SUCCESS)return false;
        coherent_=ctx_->memory.memoryTypes[mt].propertyFlags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT;
        VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};
        q.queryType=VK_QUERY_TYPE_TIMESTAMP;q.queryCount=6;
        return vkCreateQueryPool(device(),&q,nullptr,&queries_)==VK_SUCCESS;
    }
    void sync(VkPipelineStageFlags from,VkAccessFlags src,VkPipelineStageFlags to,VkAccessFlags dst) const {
        VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};b.srcAccessMask=src;b.dstAccessMask=dst;
        vkCmdPipelineBarrier(owner_,from,to,0,1,&b,0,nullptr,0,nullptr);
    }
    void full_sync() const {
        sync(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_ACCESS_MEMORY_WRITE_BIT,
             VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT);
    }
    void copy(int slot,bool from_image,bool live) const {
        const VkImage img=live?pass_.image:work_;
        const uint32_t mip=live?pass_.range.baseMipLevel:0, layer=live?pass_.range.baseArrayLayer:0;
        VkBufferImageCopy r[2]{};
        for(unsigned i=0;i<2;++i){
            r[i].bufferOffset=slot*plane_size_+(i?stencil_at_:0);
            r[i].imageSubresource={VkImageAspectFlags(i?VK_IMAGE_ASPECT_STENCIL_BIT:VK_IMAGE_ASPECT_DEPTH_BIT),mip,layer,1};
            r[i].imageExtent={pass_.extent.width,pass_.extent.height,1};
        }
        if(from_image)vkCmdCopyImageToBuffer(owner_,img,VK_IMAGE_LAYOUT_GENERAL,buffer_,2,r);
        else vkCmdCopyBufferToImage(owner_,buffer_,img,VK_IMAGE_LAYOUT_GENERAL,2,r);
    }
    static bool defined_aspect(VkAttachmentLoadOp l,VkAttachmentStoreOp s,bool writes) {
        if(s==VK_ATTACHMENT_STORE_OP_STORE)return l==VK_ATTACHMENT_LOAD_OP_LOAD || l==VK_ATTACHMENT_LOAD_OP_CLEAR;
        return s==VK_ATTACHMENT_STORE_OP_NONE_QCOM && !writes && l!=VK_ATTACHMENT_LOAD_OP_CLEAR;
    }
public:
    bool recording(VkCommandBuffer cmd) const {return state_==State::recording && cmd==owner_;}
    bool pending(VkCommandBuffer cmd) const {return state_==State::pending && cmd==owner_;}
    bool valid_sample() const {return finished_;}
    bool busy() const {return state_!=State::idle;}
    bool before(VkContext& ctx,VkCommandBuffer cmd,const Pass& p) {
        if(busy() || !p.image || p.format!=VK_FORMAT_D24_UNORM_S8_UINT || p.samples!=VK_SAMPLE_COUNT_1_BIT ||
           !p.extent.width || !p.extent.height || p.range.aspectMask!=aspects ||
           p.range.levelCount!=1 || p.range.layerCount!=1 || p.begin.pNext || p.begin.clearValueCount>1 ||
           p.begin.renderArea.offset.x!=0 || p.begin.renderArea.offset.y!=0 ||
           p.begin.renderArea.extent.width!=p.extent.width || p.begin.renderArea.extent.height!=p.extent.height ||
           !defined_aspect(p.depth_load,p.depth_store,p.writes&VK_IMAGE_ASPECT_DEPTH_BIT) ||
           !defined_aspect(p.stencil_load,p.stencil_store,p.writes&VK_IMAGE_ASPECT_STENCIL_BIT))return false;
        ctx_=&ctx;owner_=cmd;pass_=p;
        if(p.begin.clearValueCount){clear_=p.begin.pClearValues[0];pass_.begin.pClearValues=&clear_;}
        else pass_.begin.pClearValues=nullptr;
        if(!allocate()){fprintf(stderr,"DEPTH_AB reject allocation/timestamps frame=%" PRIu64 "\n",p.frame);destroy();return false;}
        state_=State::recording;
        // The live image stays GENERAL; protect preceding writes and the following game pass from this transfer read.
        full_sync();copy(0,true,true);full_sync();
        vkCmdResetQueryPool(cmd,queries_,0,6);
        VkImageMemoryBarrier ib{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};
        ib.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;ib.newLayout=VK_IMAGE_LAYOUT_GENERAL;
        ib.srcQueueFamilyIndex=ib.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;
        ib.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;ib.image=work_;ib.subresourceRange={aspects,0,1,0,1};
        vkCmdPipelineBarrier(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&ib);
        return true;
    }
    void reject(VkCommandBuffer cmd,const char* reason) {
        if(!recording(cmd))return;
        fprintf(stderr,"DEPTH_AB reject frame=%" PRIu64 " pass=%" PRIu64 " reason=%s\n",pass_.frame,pass_.ordinal,reason);
        state_=State::pending; // the initial copy is already in this command buffer
    }
    // Seed only restores binding/dynamic state. prepare_b stages private input
    // metadata and dispatches compaction. emit replays draw commands and returns
    // false on an unsupported/incomplete record. All callbacks run on NvnSubmit.
    template<class Seed,class PrepareB,class Emit>
    bool after(VkCommandBuffer cmd,uint32_t draws,uint32_t groups,Overhead overhead,
               Seed seed,PrepareB prepare_b,Emit emit) {
        if(!recording(cmd))return false;
        overhead_=overhead;draws_=draws;groups_=groups;
        ba_=pairs_%2;cpu_[0]={};cpu_[1]={};state_=State::pending;
        full_sync();copy(1,true,true);full_sync();
        VkRenderPassBeginInfo bi=pass_.begin;bi.framebuffer=fb_;
        for(unsigned i=0;i<2;++i){
            unsigned b=unsigned(ba_)^i;
            full_sync();copy(0,false,false);full_sync();
            const auto seed_start=thread_ns();
            if(!seed(cmd)){fprintf(stderr,"DEPTH_AB invalid state seed\n");return true;}
            const auto seed_ns=thread_ns()-seed_start;
            full_sync();
            uint32_t q=3*b;
            vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queries_,q);
            uint64_t start=thread_ns();
            if(b && !prepare_b(cmd)){fprintf(stderr,"DEPTH_AB candidate preparation failed\n");return true;}
            uint64_t prepared=thread_ns();
            vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries_,q+1);
            vkCmdBeginRenderPass(cmd,&bi,VK_SUBPASS_CONTENTS_INLINE);
            bool ok=emit(cmd,bool(b));
            vkCmdEndRenderPass(cmd);
            vkCmdWriteTimestamp(cmd,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries_,q+2);
            auto end=thread_ns();cpu_[b]={prepared-start,end-prepared,end-start,seed_ns};
            if(!ok){fprintf(stderr,"DEPTH_AB invalid command replay arm=%u\n",b);return true;}
            full_sync();copy(2+b,true,false);
        }
        sync(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_HOST_READ_BIT);
        finished_=true;++pairs_;
        return true; // caller invalidates its graphics command-state memo
    }
    // Only call on the owner slot's successful fence (or a failed submission /
    // device loss after which these resources cannot be reused by the queue).
    void complete(VkCommandBuffer cmd,VkResult fence_status,bool submission_failed=false) {
        if(state_!=State::pending || cmd!=owner_)return;
        if(fence_status!=VK_SUCCESS && fence_status!=VK_ERROR_DEVICE_LOST && !submission_failed){
            fprintf(stderr,"DEPTH_AB fence not retired result=%d; retaining resources\n",int(fence_status));return;
        }
        if(!finished_ || fence_status!=VK_SUCCESS){
            if(fence_status!=VK_SUCCESS)fprintf(stderr,"DEPTH_AB fence failed result=%d\n",int(fence_status));
            destroy();return;
        }
        if(!coherent_){
            VkMappedMemoryRange r{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};r.memory=memory_;r.size=VK_WHOLE_SIZE;
            if(vkInvalidateMappedMemoryRanges(device(),1,&r)!=VK_SUCCESS){fprintf(stderr,"DEPTH_AB readback invalidation failed\n");destroy();return;}
        }
        uint64_t q[6]{};
        VkResult result=vkGetQueryPoolResults(device(),queries_,0,6,sizeof(q),q,sizeof(uint64_t),VK_QUERY_RESULT_64_BIT);
        if(result!=VK_SUCCESS){fprintf(stderr,"DEPTH_AB timestamps unavailable result=%d\n",int(result));destroy();return;}
        const uint64_t mask=bits_==64?~uint64_t{0}:(uint64_t{1}<<bits_)-1;
        auto gpu_us=[&](unsigned i,unsigned j){return double((q[j]-q[i])&mask)*ctx_->props.limits.timestampPeriod/1000.;};
        auto words=[&](int slot){return reinterpret_cast<const uint32_t*>(static_cast<const uint8_t*>(mapped_)+slot*plane_size_);};
        auto stencil=[&](int slot){return static_cast<const uint8_t*>(mapped_)+slot*plane_size_+stencil_at_;};
        uint64_t ds[3]{},ss[3]{},changed_d=0,changed_s=0;
        uint32_t zmin=0xffffff,zmax=0,smin=255,smax=0;
        constexpr int left[]={1,1,2},right[]={2,3,3};
        const size_t n=size_t(pass_.extent.width)*pass_.extent.height;
        if(unlink("save-oracle")==0){
            const char* paths[]={"live.d24s8","reference.d24s8","candidate.d24s8"};
            std::vector<uint32_t> packed(n);
            for(int slot=1;slot<=3;slot++){
                for(size_t k=0;k<n;k++)packed[k]=(words(slot)[k]&0xffffffu)|(uint32_t(stencil(slot)[k])<<24);
                FILE* f=fopen(paths[slot-1],"wb");if(!f||fwrite(packed.data(),sizeof(uint32_t),n,f)!=n)abort();
                fclose(f);
            }
        }
        size_t first=n;
        for(size_t k=0;k<n;++k){
            const auto z=words(1)[k]&0xffffffu,st=uint32_t(stencil(1)[k]);
            zmin=std::min(zmin,z);zmax=std::max(zmax,z);smin=std::min(smin,st);smax=std::max(smax,st);
            changed_d+=((words(0)[k]^words(1)[k])&0xffffffu)!=0;
            changed_s+=stencil(0)[k]!=stencil(1)[k];
            for(unsigned j=0;j<3;++j){
                bool d=((words(left[j])[k]^words(right[j])[k])&0xffffffu)!=0;
                bool s=stencil(left[j])[k]!=stencil(right[j])[k];
                ds[j]+=d;ss[j]+=s;if((d||s)&&first==n)first=k;
            }
        }
        fprintf(stderr,"DEPTH_AB frame=%" PRIu64 " pass=%" PRIu64 " order=%s draws=%u groups=%u pixels=%zu "
                "live_changed_ds=%" PRIu64 "/%" PRIu64 " live_depth_minmax=%06x/%06x live_stencil_minmax=%u/%u original_A_ds=%" PRIu64 "/%" PRIu64 " original_B_ds=%" PRIu64 "/%" PRIu64
                " A_B_ds=%" PRIu64 "/%" PRIu64 " equal=%d first_bad=%" PRId64 " gate_cpu_us=%.3f classify_cpu_us=%.3f tape_cpu_us=%.3f "
                "prefix_hook_cpu_us=%.3f live_capture_cpu_us=%.3f cmd_through_capture_cpu_us=%.3f A_cpu_us=%.3f B_cpu_us=%.3f "
                "A_replay_cpu_us=%.3f B_replay_cpu_us=%.3f A_seed_cpu_us=%.3f B_seed_cpu_us=%.3f B_prepare_cpu_us=%.3f "
                "B_cpu_plus_tape_gate_us=%.3f B_cpu_buffered_upper_us=%.3f A_gpu_us=%.3f B_gpu_us=%.3f B_prepare_gpu_us=%.3f\n",
                pass_.frame,pass_.ordinal,ba_?"BA":"AB",draws_,groups_,n,changed_d,changed_s,zmin,zmax,smin,smax,ds[0],ss[0],ds[1],ss[1],ds[2],ss[2],
                int(first==n),first==n?int64_t(-1):int64_t(first),overhead_.gate/1000.,overhead_.classify/1000.,
                overhead_.hooks/1000.,overhead_.prefix_hooks/1000.,overhead_.live_capture/1000.,overhead_.cmd_through_capture/1000.,
                cpu_[0].total/1000.,cpu_[1].total/1000.,cpu_[0].graphics/1000.,cpu_[1].graphics/1000.,
                cpu_[0].seed/1000.,cpu_[1].seed/1000.,cpu_[1].prep/1000.,
                (cpu_[1].total+overhead_.gate+overhead_.classify+overhead_.hooks+overhead_.prefix_hooks)/1000.,
                (cpu_[1].total+cpu_[1].seed+overhead_.cmd_through_capture)/1000.,gpu_us(0,2),gpu_us(3,5),gpu_us(3,4));
        destroy();
    }
};
} // namespace nvn::depth_stage
