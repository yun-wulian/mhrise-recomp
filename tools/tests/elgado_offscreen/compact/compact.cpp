#include "compact.h"
#include <algorithm>
#include <array>
#include <chrono>
#include <cstring>
#include <limits>
#include <string>
#include <vector>

namespace nvn::compact {
namespace {
#include "compact_spv.inc"
constexpr uint32_t direct_sources=3, work_source=3;
constexpr VkDeviceSize cmd_bytes=sizeof(VkDrawIndexedIndirectCommand);
static_assert(cmd_bytes==20);
enum class Phase { initial, collecting, sealing, ready };
struct Operand { Buffer buffer; VkDeviceSize offset,bytes; unsigned source=work_source; };
struct Window { VkBuffer buffer{}; VkDeviceSize base{},end{}; };
struct Copies { VkBuffer src{}; std::vector<VkBufferCopy> regions; };
struct Group {
    std::array<Window,direct_sources> windows{};
    std::vector<Copies> copies;
    std::vector<uint32_t> metadata;
    VkDeviceSize base{},bytes{},args{},count{},owners{},owner_bytes{},copied_bytes{};
    uint32_t maximum{};
    VkDescriptorSet set{};
};
VkDeviceSize down(VkDeviceSize v,VkDeviceSize align){return v-v%align;}
bool align_up(VkDeviceSize v,VkDeviceSize align,VkDeviceSize& result) {
    const VkDeviceSize extra=(align-v%align)%align;
    if(v>UINT64_MAX-extra)return false;
    result=v+extra;return true;
}
bool valid(const Operand& o){
    return o.buffer.handle && (o.buffer.usage&VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT) && !(o.offset%4) &&
           o.bytes && o.offset<o.buffer.size && o.bytes<=o.buffer.size-o.offset;
}
}

struct Pass::Impl {
    VkContext* ctx{};
    VolkDeviceTable v{};
    Phase phase=Phase::initial;
    VkDescriptorSetLayout sets{};
    VkPipelineLayout layout{};
    VkPipeline pipeline{};
    VkDescriptorPool pool{};
    VkBuffer arena{};
    VkDeviceMemory memory{};
    VkDeviceSize arena_capacity{},allocation_size{};
    VkMemoryPropertyFlags arena_flags{};
    uint32_t pool_capacity{};
    std::array<Window,direct_sources> common_windows{};
    bool batch{};
    VkDescriptorSet batch_set{};
    VkDeviceSize alignment=4, max_range{};
    std::vector<Group> groups;
    std::string reason;
    Stats tally{};
    bool fail(const char* what){reason=what;return false;}
    bool check(VkResult r,const char* what){
        if(r==VK_SUCCESS)return true;
        reason=std::string(what)+" VkResult="+std::to_string(int(r)); return false;
    }
    ~Impl(){
        if(!ctx)return;
        auto d=ctx->device;
        if(pool)v.vkDestroyDescriptorPool(d,pool,nullptr);
        if(pipeline)v.vkDestroyPipeline(d,pipeline,nullptr);
        if(layout)v.vkDestroyPipelineLayout(d,layout,nullptr);
        if(sets)v.vkDestroyDescriptorSetLayout(d,sets,nullptr);
        if(arena)v.vkDestroyBuffer(d,arena,nullptr);
        if(memory)v.vkFreeMemory(d,memory,nullptr);
    }
    bool make_pipeline(){
        const auto d=ctx->device;
        std::array<VkDescriptorSetLayoutBinding,4> bindings{};
        for(uint32_t i=0;i<bindings.size();++i)
            bindings[i]={i,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr};
        VkDescriptorSetLayoutCreateInfo si{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
        si.bindingCount=uint32_t(bindings.size());si.pBindings=bindings.data();
        if(!check(v.vkCreateDescriptorSetLayout(d,&si,nullptr,&sets),"create descriptor layout"))return false;
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};
        li.setLayoutCount=1;li.pSetLayouts=&sets;
        if(!check(v.vkCreatePipelineLayout(d,&li,nullptr,&layout),"create pipeline layout"))return false;
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
        mi.codeSize=sizeof(compact_spv);mi.pCode=compact_spv;
        VkShaderModule module{};
        if(!check(v.vkCreateShaderModule(d,&mi,nullptr,&module),"create compact shader"))return false;
        VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};
        pi.stage={VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO};
        pi.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT;pi.stage.module=module;pi.stage.pName="main";pi.layout=layout;
        auto result=v.vkCreateComputePipelines(d,VK_NULL_HANDLE,1,&pi,nullptr,&pipeline);
        v.vkDestroyShaderModule(d,module,nullptr);
        if(!check(result,"create compact pipeline"))return false;
        ++tally.pipeline_builds;return true;
    }
    bool direct(Group& group,Operand& o){
        auto& ws=group.windows;
        const VkDeviceSize base=down(o.offset,alignment),end=o.offset+o.bytes;
        if(end-base>max_range)return false;
        for(unsigned i=0;i<ws.size();i++){
            Window& w=ws[i];
            if(w.buffer!=o.buffer.handle)continue;
            const auto lo=std::min(w.base,base),hi=std::max(w.end,end);
            if(hi-lo<=max_range){w.base=lo;w.end=hi;o.source=i;return true;}
        }
        for(unsigned i=0;i<ws.size();i++)if(!ws[i].buffer){
            ws[i]={o.buffer.handle,base,end};o.source=i;return true;
        }
        return false;
    }
    bool plan(std::span<const Input> inputs,Group& g,bool emit_owners) {
        const uint32_t fields=emit_owners?7:6;
        if(inputs.size()<2||inputs.size()>(max_range/4-4)/fields)return fail("group span/count unsupported");
        std::vector<Operand> ops;
        ops.reserve(2*inputs.size());
        uint64_t maximum=0;
        for(const auto& in:inputs){
            if(!in.max_draws || in.stride<cmd_bytes || in.stride%4)return fail("zero maximum or invalid indexed stride");
            const uint64_t bytes=uint64_t(in.max_draws-1)*in.stride+cmd_bytes;
            ops.push_back({in.args,in.args_offset,bytes});
            ops.push_back({in.count,in.count_offset,4});
            if(!valid(ops[ops.size()-2])||!valid(ops.back()))return fail("invalid INDIRECT usage, offset, or buffer range");
            maximum+=in.max_draws;
            if(maximum>ctx->props.limits.maxDrawIndirectCount)return fail("sum exceeds maxDrawIndirectCount");
        }
        // Inputs that cannot be copied get first choice of descriptor windows.
        for(bool transfer:{false,true})for(auto& o:ops){
            if(bool(o.buffer.usage&VK_BUFFER_USAGE_TRANSFER_SRC_BIT)!=transfer)continue;
            const bool ssbo=(o.buffer.usage&VK_BUFFER_USAGE_STORAGE_BUFFER_BIT)!=0;
            if(!(ssbo&&direct(g,o))&&!transfer)return fail("input needs STORAGE window or TRANSFER_SRC");
        }
        g.maximum=uint32_t(maximum);
        g.metadata.resize(4+fields*inputs.size());
        g.args=g.metadata.size()*4;
        g.count=g.args+maximum*cmd_bytes;
        g.bytes=g.count+4;
        if(emit_owners){
            if(!align_up(g.bytes,alignment,g.owners))return fail("owner offset overflow");
            g.owner_bytes=maximum*4;
            g.bytes=g.owners+g.owner_bytes;
        }
        if(g.bytes>max_range)return fail("output exceeds maxStorageBufferRange");
        g.metadata[0]=uint32_t(inputs.size());g.metadata[1]=uint32_t(g.args/4);g.metadata[2]=uint32_t(g.count/4);
        g.metadata[3]=uint32_t(g.owners/4);
        for(size_t i=0;i<ops.size();i++){
            auto& o=ops[i];VkDeviceSize offset=0;
            if(o.source!=work_source)offset=o.offset-g.windows[o.source].base;
            else{
                auto it=std::find_if(g.copies.begin(),g.copies.end(),[&](const Copies& c){return c.src==o.buffer.handle;});
                if(it==g.copies.end())it=g.copies.insert(it,Copies{o.buffer.handle,{}});
                const auto same=std::find_if(it->regions.begin(),it->regions.end(),[&](const VkBufferCopy& x){
                    return x.srcOffset==o.offset && x.size==o.bytes;
                });
                if(same!=it->regions.end())offset=same->dstOffset;
                else{
                    if(o.bytes>max_range-g.bytes)return fail("fallback copy exceeds group storage range");
                    offset=g.bytes;g.bytes+=o.bytes;g.copied_bytes+=o.bytes;it->regions.push_back({o.offset,offset,o.bytes});
                }
            }
            const size_t row=4+(i/2)*fields;
            g.metadata[row+(i%2)*2]=o.source;
            g.metadata[row+(i%2)*2+1]=uint32_t(offset/4);
            if(i%2){
                const auto& in=inputs[i/2];
                g.metadata[row+4]=in.max_draws;g.metadata[row+5]=in.stride/4;
                if(emit_owners)g.metadata[row+6]=in.owner==UINT32_MAX?uint32_t(i/2):in.owner;
            }
        }
        return true;
    }
    void discard_arena(){
        if(arena)v.vkDestroyBuffer(ctx->device,arena,nullptr);
        if(memory)v.vkFreeMemory(ctx->device,memory,nullptr);
        arena=VK_NULL_HANDLE;memory=VK_NULL_HANDLE;arena_capacity=allocation_size=arena_flags=0;
    }
    bool grow_arena(VkDeviceSize bytes){
        auto d=ctx->device;
        VkBufferCreateInfo bi{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};
        bi.size=bytes;bi.usage=VK_BUFFER_USAGE_STORAGE_BUFFER_BIT|VK_BUFFER_USAGE_INDIRECT_BUFFER_BIT|
                               VK_BUFFER_USAGE_TRANSFER_DST_BIT|VK_BUFFER_USAGE_TRANSFER_SRC_BIT;
        bi.sharingMode=VK_SHARING_MODE_EXCLUSIVE;
        if(!check(v.vkCreateBuffer(d,&bi,nullptr,&arena),"create arena"))return false;
        VkMemoryRequirements req;v.vkGetBufferMemoryRequirements(d,arena,&req);
        uint32_t type=UINT32_MAX;int best=-1;
        for(uint32_t i=0;i<ctx->memory.memoryTypeCount;i++){
            auto flags=ctx->memory.memoryTypes[i].propertyFlags;
            if(!(req.memoryTypeBits&(1u<<i))||!(flags&VK_MEMORY_PROPERTY_HOST_VISIBLE_BIT))continue;
            int score=2*bool(flags&VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT)+bool(flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT);
            if(score>best){best=score;type=i;}
        }
        if(type==UINT32_MAX)return fail("no host-visible memory for arena metadata");
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize=req.size;ai.memoryTypeIndex=type;
        if(!check(v.vkAllocateMemory(d,&ai,nullptr,&memory),"allocate arena")||
           !check(v.vkBindBufferMemory(d,arena,memory,0),"bind arena"))return false;
        arena_capacity=bytes;allocation_size=req.size;arena_flags=ctx->memory.memoryTypes[type].propertyFlags;
        ++tally.arena_allocations;return true;
    }
    // Reuse descriptor slots across groups. Delay any edits to group metadata until
    // every original source fits; the individual-group representation remains usable on a miss.
    bool common_sources(){
        std::array<Window,direct_sources> common{};
        std::vector<std::array<unsigned,direct_sources>> remap(groups.size());
        for(size_t k=0;k<groups.size();k++)for(unsigned i=0;i<direct_sources;i++){
            const auto& w=groups[k].windows[i];
            if(!w.buffer)continue;
            unsigned target=direct_sources;
            for(unsigned j=0;j<direct_sources;j++){
                const auto& c=common[j];
                if(!c.buffer){if(target==direct_sources)target=j;continue;}
                if(c.buffer==w.buffer&&std::max(c.end,w.end)-std::min(c.base,w.base)<=max_range){target=j;break;}
            }
            if(target==direct_sources)return false;
            auto& c=common[target];if(!c.buffer)c=w;
            else {c.base=std::min(c.base,w.base);c.end=std::max(c.end,w.end);}
            remap[k][i]=target;
        }
        for(size_t k=0;k<groups.size();k++){
            auto& g=groups[k];const uint32_t fields=g.owner_bytes?7:6;
            for(size_t r=4;r<g.metadata.size();r+=fields)for(unsigned a:{0u,2u}){
                uint32_t& source=g.metadata[r+a];if(source==work_source)continue;
                const unsigned slot=remap[k][source];
                g.metadata[r+a+1]+=uint32_t((g.windows[source].base-common[slot].base)/4);
                source=slot;
            }
            g.windows=common;
        }
        common_windows=common;return true;
    }
    bool allocate_arena(VkDeviceSize bytes){
        const auto d=ctx->device;
        if(bytes>arena_capacity){
            discard_arena();
            if(!grow_arena(bytes))return false;
        }
        void* mapped{};
        if(!check(v.vkMapMemory(d,memory,0,VK_WHOLE_SIZE,0,&mapped),"map metadata"))return false;
        if(batch){
            auto* directory=static_cast<uint32_t*>(mapped);directory[0]=UINT32_MAX;
            for(size_t i=0;i<groups.size();i++)directory[1+i]=uint32_t(groups[i].base/4);
        }
        for(auto& g:groups)memcpy(static_cast<char*>(mapped)+g.base,g.metadata.data(),g.metadata.size()*4);
        VkResult flush=VK_SUCCESS;
        if(!(arena_flags&VK_MEMORY_PROPERTY_HOST_COHERENT_BIT)){
            VkMappedMemoryRange range{VK_STRUCTURE_TYPE_MAPPED_MEMORY_RANGE};
            range.memory=memory;range.size=VK_WHOLE_SIZE;
            flush=v.vkFlushMappedMemoryRanges(d,1,&range);
        }
        v.vkUnmapMemory(d,memory);
        tally.arena_bytes=bytes;tally.allocated_bytes=allocation_size;tally.arena_memory=arena_flags;
        return check(flush,"flush metadata");
    }
    bool write_set(const std::array<Window,direct_sources>& ws,VkDeviceSize base,VkDeviceSize range,VkDescriptorSet& set){
        const auto d=ctx->device;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};
        ai.descriptorPool=pool;ai.descriptorSetCount=1;ai.pSetLayouts=&sets;
        if(!check(v.vkAllocateDescriptorSets(d,&ai,&set),"allocate compact descriptor set"))return false;
        VkDescriptorBufferInfo info[4];VkWriteDescriptorSet writes[4]{};
        for(unsigned i=0;i<4;i++){
            if(i<direct_sources&&ws[i].buffer){const auto& w=ws[i];info[i]={w.buffer,w.base,w.end-w.base};}
            else info[i]={arena,base,range};
            writes[i]={VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};writes[i].dstSet=set;writes[i].dstBinding=i;
            writes[i].descriptorCount=1;writes[i].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;writes[i].pBufferInfo=&info[i];
        }
        v.vkUpdateDescriptorSets(d,4,writes,0,nullptr);++tally.descriptor_updates;
        return true;
    }
    bool descriptor_sets(){
        const uint32_t n=uint32_t(groups.size())+uint32_t(batch);auto d=ctx->device;
        if(n>pool_capacity){
            if(pool)v.vkDestroyDescriptorPool(d,pool,nullptr);
            pool=VK_NULL_HANDLE;pool_capacity=0;
            VkDescriptorPoolSize size{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,n*4};
            VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};
            ci.maxSets=n;ci.poolSizeCount=1;ci.pPoolSizes=&size;
            if(!check(v.vkCreateDescriptorPool(d,&ci,nullptr,&pool),"create descriptor pool"))return false;
            pool_capacity=n;++tally.pool_creations;
        }
        if(batch&&!write_set(common_windows,0,tally.arena_bytes,batch_set))return false;
        for(auto& g:groups){
            if(!batch&&!write_set(g.windows,g.base,g.bytes,g.set))return false;
            for(auto& c:g.copies)for(auto& r:c.regions)r.dstOffset+=g.base;
        }
        return true;
    }
    bool record_range(VkCommandBuffer cmd,size_t first,size_t n){
        if(phase!=Phase::ready||!cmd||!n||first>groups.size()||n>groups.size()-first)return fail("invalid recording range or command buffer");
        const auto t0=std::chrono::steady_clock::now();
        const bool all=batch&&first==0&&n==groups.size();
        if(!all)for(size_t i=first;i<first+n;i++){
            auto& g=groups[i];
            if(!g.set&&!write_set(g.windows,g.base,g.bytes,g.set))return false;
        }
        auto barrier=[&](VkPipelineStageFlags src,VkAccessFlags writes,VkPipelineStageFlags dst,VkAccessFlags reads){
            VkMemoryBarrier mb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};mb.srcAccessMask=writes;mb.dstAccessMask=reads;
            v.vkCmdPipelineBarrier(cmd,src,dst,0,1,&mb,0,nullptr,0,nullptr);++tally.barriers;
        };
        barrier(VK_PIPELINE_STAGE_ALL_COMMANDS_BIT|VK_PIPELINE_STAGE_HOST_BIT,VK_ACCESS_MEMORY_WRITE_BIT|VK_ACCESS_HOST_WRITE_BIT,
                VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT|VK_PIPELINE_STAGE_TRANSFER_BIT,
                VK_ACCESS_SHADER_READ_BIT|VK_ACCESS_SHADER_WRITE_BIT|VK_ACCESS_TRANSFER_READ_BIT|VK_ACCESS_TRANSFER_WRITE_BIT);
        bool copied=false,owners=false;
        for(size_t i=first;i<first+n;i++){
            const auto& g=groups[i];
            owners|=g.owner_bytes!=0;
            tally.copied_bytes+=g.copied_bytes;
            for(const auto& c:g.copies){
                v.vkCmdCopyBuffer(cmd,c.src,arena,uint32_t(c.regions.size()),c.regions.data());
                copied=true;++tally.copy_calls;
            }
        }
        if(copied)barrier(VK_PIPELINE_STAGE_TRANSFER_BIT,VK_ACCESS_TRANSFER_WRITE_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_READ_BIT);
        v.vkCmdBindPipeline(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);
        if(all){
            v.vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&batch_set,0,nullptr);
            v.vkCmdDispatch(cmd,uint32_t(n),1,1);++tally.dispatches;
        }else for(size_t i=first;i<first+n;i++){
            v.vkCmdBindDescriptorSets(cmd,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&groups[i].set,0,nullptr);
            v.vkCmdDispatch(cmd,1,1,1);++tally.dispatches;
        }
        barrier(VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_ACCESS_SHADER_WRITE_BIT,
                VK_PIPELINE_STAGE_DRAW_INDIRECT_BIT|(owners?VK_PIPELINE_STAGE_VERTEX_SHADER_BIT:0),
                VK_ACCESS_INDIRECT_COMMAND_READ_BIT|(owners?VK_ACCESS_SHADER_READ_BIT:0));
        ++tally.record_calls;
        tally.record_wall_ns+=std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now()-t0).count();
        return true;
    }
};

Pass::Pass():impl_(std::make_unique<Impl>()){}
Pass::~Pass()=default;
bool Pass::init(VkContext& ctx){
    if(!ctx.multi_draw_indirect||!ctx.draw_indexed_indirect_count)return impl_->fail("multi-draw indirect count not enabled");
    return init_compute_only(ctx);
}
bool Pass::init_compute_only(VkContext& ctx){
    auto& p=*impl_;if(p.ctx)return p.fail("already initialized");
    if(!ctx.device)return p.fail("missing logical device");
    const auto& l=ctx.props.limits;
    if(l.maxComputeWorkGroupInvocations<32||l.maxComputeWorkGroupSize[0]<32||l.maxPerStageDescriptorStorageBuffers<4||
       l.maxDescriptorSetStorageBuffers<4||l.maxPerStageResources<4||l.maxStorageBufferRange<128)return p.fail("insufficient compute/storage limits");
    p.ctx=&ctx;volkLoadDeviceTable(&p.v,ctx.device);
    p.alignment=std::max<VkDeviceSize>(4,l.minStorageBufferOffsetAlignment);p.max_range=l.maxStorageBufferRange;
    if(!p.make_pipeline())return false;
    p.phase=Phase::collecting;p.reason.clear();return true;
}
bool Pass::add(std::span<const Input> inputs,uint32_t& id){
    return add(inputs,id,false);
}
bool Pass::add(std::span<const Input> inputs,uint32_t& id,bool emit_owners){
    auto& p=*impl_;
    if(p.phase!=Phase::collecting||p.groups.size()>=UINT32_MAX/4-1)return p.fail("not collecting groups or descriptor capacity exceeded");
    Group g;if(!p.plan(inputs,g,emit_owners))return false;
    id=uint32_t(p.groups.size());p.tally.inputs+=inputs.size();p.tally.metadata_bytes+=g.metadata.size()*4;
    p.groups.push_back(std::move(g));++p.tally.groups;p.reason.clear();return true;
}
bool Pass::seal(){
    auto& p=*impl_;if(p.phase!=Phase::collecting||p.groups.empty())return p.fail("no unsealed groups");
    p.phase=Phase::sealing;VkDeviceSize used;
    auto place=[&](VkDeviceSize start){
        used=start;
        for(auto& g:p.groups){
            if(!align_up(used,p.alignment,g.base)||g.base>SIZE_MAX||g.bytes>SIZE_MAX-g.base)return false;
            used=g.base+g.bytes;
        }
        return true;
    };
    const VkDeviceSize directory=4*(p.groups.size()+1);
    p.batch=p.groups.size()>1&&p.groups.size()<=p.ctx->props.limits.maxComputeWorkGroupCount[0]&&
            place(directory)&&used<=p.max_range&&p.common_sources();
    if(p.batch)p.tally.metadata_bytes+=directory;
    else if(!place(0))return p.fail("arena size overflow");
    if(!p.allocate_arena(used)||!p.descriptor_sets())return false;
    p.phase=Phase::ready;p.reason.clear();return true;
}
bool Pass::record_all(VkCommandBuffer cmd){return impl_->record_range(cmd,0,impl_->groups.size());}
bool Pass::reset(){
    auto& p=*impl_;
    if(!p.pipeline||p.phase==Phase::initial)return p.fail("reset requires an initialized pass");
    if(p.pool&&!p.check(p.v.vkResetDescriptorPool(p.ctx->device,p.pool,0),"reset descriptor pool"))return false;
    if(!p.arena_capacity&&(p.arena||p.memory))p.discard_arena(); // incomplete previous allocation
    p.groups.clear();p.batch=false;p.batch_set=VK_NULL_HANDLE;p.phase=Phase::collecting;p.tally={};p.reason.clear();return true;
}
bool Pass::record(VkCommandBuffer cmd,uint32_t id){return impl_->record_range(cmd,id,1);}
Output Pass::output(uint32_t id)const{
    const auto& p=*impl_;if(p.phase!=Phase::ready||id>=p.groups.size())return {};
    const auto& g=p.groups[id];
    return {p.arena,g.base+g.args,g.base+g.count,g.maximum,g.owner_bytes?g.base+g.owners:0,g.owner_bytes};
}
const Stats& Pass::stats()const{return impl_->tally;}
const char* Pass::error()const{return impl_->reason.c_str();}
}
