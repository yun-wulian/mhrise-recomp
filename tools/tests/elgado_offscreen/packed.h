#pragma once
#include "metadata.h"
#include "stage/depth_bridge.h"
#include <array>
#include <cstdlib>
namespace elvariant {
using namespace nvn;
struct Binary{uint64_t hash;const uint32_t* words;size_t bytes;};
#include "packed.inc"
struct Layout{std::vector<VkDescriptorSetLayout> sets;std::vector<VkPushConstantRange> push;};
struct Variant{VkPipeline pipe{};VkPipelineLayout layout{};};
inline std::mutex guard;
inline std::unordered_map<VkPipelineLayout,Layout> layouts;
inline std::unordered_map<VkPipelineLayout,VkPipelineLayout> mapped_layouts;
inline std::unordered_map<VkPipeline,Variant> translated;
inline PFN_vkCreatePipelineLayout old_create_layout;
inline PFN_vkDestroyPipelineLayout old_destroy_layout;
inline VkDescriptorSetLayout extra{},empty{};
inline VkContext* context=nullptr;
inline std::unordered_map<uint64_t,VkShaderModule> translated_modules;

inline VkResult VKAPI_CALL new_layout(VkDevice d,const VkPipelineLayoutCreateInfo* ci,const VkAllocationCallbacks* a,VkPipelineLayout* out){
    auto r=old_create_layout(d,ci,a,out);
    if(r==VK_SUCCESS&&!ci->pNext){Layout l;
        if(ci->setLayoutCount)l.sets.assign(ci->pSetLayouts,ci->pSetLayouts+ci->setLayoutCount);
        if(ci->pushConstantRangeCount)l.push.assign(ci->pPushConstantRanges,ci->pPushConstantRanges+ci->pushConstantRangeCount);
        std::lock_guard lock(guard);layouts[*out]=std::move(l);
    }return r;
}
inline void VKAPI_CALL drop_layout(VkDevice d,VkPipelineLayout l,const VkAllocationCallbacks* a){
    {std::lock_guard lock(guard);layouts.erase(l);mapped_layouts.erase(l);}
    old_destroy_layout(d,l,a);
}
inline void build(VkDevice d,VkPipelineCache cache,const VkGraphicsPipelineCreateInfo& in,VkPipeline original,const elmeta::Pipe& policy){
    if(in.stageCount!=1||!policy.vertex||policy.drawid||policy.writes||in.pStages[0].stage!=VK_SHADER_STAGE_VERTEX_BIT||in.pStages[0].pSpecializationInfo)return;
    uint64_t hash=14695981039346656037ull;for(auto w:policy.vertex->code)hash=(hash^w)*1099511628211ull;
    const Binary* b=nullptr;for(auto& bin:variants)if(bin.hash==hash)b=&bin;
    if(!b)return;
    std::lock_guard lock(guard);
    auto it=layouts.find(in.layout);if(it==layouts.end()||it->second.sets.size()>3)return;
    auto& mod=translated_modules[b->hash];
    if(!mod){VkShaderModuleCreateInfo ci{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};ci.codeSize=b->bytes;ci.pCode=b->words;
        if(elmeta::create_shader(d,&ci,nullptr,&mod)!=VK_SUCCESS)return;}
    auto& layout=mapped_layouts[in.layout];
    if(!layout){
        auto sets=it->second.sets;sets.resize(3,empty);sets.push_back(extra);
        VkPipelineLayoutCreateInfo ci{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};ci.setLayoutCount=sets.size();ci.pSetLayouts=sets.data();
        ci.pushConstantRangeCount=it->second.push.size();ci.pPushConstantRanges=it->second.push.data();
        if(old_create_layout(d,&ci,nullptr,&layout)!=VK_SUCCESS)return;
    }
    auto ci=in;auto vs=*in.pStages;vs.module=mod;ci.pStages=&vs;ci.layout=layout;ci.basePipelineHandle={};ci.basePipelineIndex=-1;
    ci.flags&=~(VK_PIPELINE_CREATE_DERIVATIVE_BIT|VK_PIPELINE_CREATE_FAIL_ON_PIPELINE_COMPILE_REQUIRED_BIT_EXT);
    VkPipeline p{};auto status=elmeta::create_graphics(d,cache,1,&ci,nullptr,&p);
    if(status==VK_SUCCESS)translated[original]={p,layout};
}
constexpr std::array<uint32_t,4> bank_bytes{64,16,16,16};
constexpr size_t row_bytes=112;
struct Source{VkBuffer buffer{};const uint8_t* mapped{};uint32_t size[4]{};};
struct Tables{std::unordered_map<VkDescriptorSet,Source> sets;std::unordered_map<VkPipeline,Variant> pipes;};
inline thread_local Tables frame;
inline void observe(VkPipeline p,VkDescriptorSet set,bool dynamic,const std::vector<uint64_t>& contents,const std::vector<uint32_t>& offsets,const uint8_t* mapped){
    if(!mapped||!dynamic||offsets.size()!=6||contents.size()<12)return;
    if(!frame.pipes.contains(p)){std::lock_guard lock(guard);auto it=translated.find(p);if(it==translated.end())return;
        frame.pipes[p]=it->second;tape::mark_ubo_pipeline(p,{1,2,3,4});}
    if(frame.sets.contains(set))return;
    Source s{reinterpret_cast<VkBuffer>(contents[2]),mapped};
    for(unsigned i=0;i<4;i++){
        if(contents[2+i*2]!=uintptr_t(s.buffer))return;
        if(contents[3+i*2]<bank_bytes[i]||contents[3+i*2]>UINT32_MAX)return;
        s.size[i]=static_cast<uint32_t>(contents[3+i*2]);
    }
    frame.sets[set]=s;
}
struct Slot{VkDescriptorSet set{};Variant variant;uint32_t off[2]{};};
inline std::vector<Slot> slots;
inline VkDevice dev(){return context->device;}
inline VkBuffer upload{};inline VkDeviceMemory memory{};inline uint8_t* ptr{};
inline VkDescriptorPool pool{};inline size_t capacity=0;inline uint32_t poolsets=0;
inline size_t align(size_t n){auto a=context->props.limits.minUniformBufferOffsetAlignment;return (n+a-1)&~(a-1);}
inline bool reserve(size_t bytes,uint32_t sets){
    if(bytes>capacity){
        if(upload){vkUnmapMemory(dev(),memory);vkDestroyBuffer(dev(),upload,nullptr);vkFreeMemory(dev(),memory,nullptr);}
        capacity=std::max<size_t>(bytes,65536);
        VkBufferCreateInfo ci{VK_STRUCTURE_TYPE_BUFFER_CREATE_INFO};ci.size=capacity;ci.usage=VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT;
        if(vkCreateBuffer(dev(),&ci,nullptr,&upload))return false;
        VkMemoryRequirements rq;vkGetBufferMemoryRequirements(dev(),upload,&rq);
        VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};ai.allocationSize=rq.size;
        for(;ai.memoryTypeIndex<context->memory.memoryTypeCount;ai.memoryTypeIndex++){
            auto flags=context->memory.memoryTypes[ai.memoryTypeIndex].propertyFlags;
            if((rq.memoryTypeBits&(1u<<ai.memoryTypeIndex))&&(flags&6)==6)break;
        }
        if(ai.memoryTypeIndex==context->memory.memoryTypeCount||vkAllocateMemory(dev(),&ai,nullptr,&memory)||vkBindBufferMemory(dev(),upload,memory,0)||vkMapMemory(dev(),memory,0,VK_WHOLE_SIZE,0,(void**)&ptr))return false;
    }
    if(sets>poolsets){
        if(pool)vkDestroyDescriptorPool(dev(),pool,nullptr);poolsets=std::max(sets,256u);
        VkDescriptorPoolSize sz[]={{VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,poolsets},{VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,poolsets}};
        VkDescriptorPoolCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};ci.maxSets=poolsets;ci.poolSizeCount=2;ci.pPoolSizes=sz;
        if(vkCreateDescriptorPool(dev(),&ci,nullptr,&pool))return false;
    }else if(pool&&vkResetDescriptorPool(dev(),pool,0))return false;
    return true;
}
inline bool group(size_t,const tape::Group& g,bool& owners){
    if(!g.varies_ubo)return true;
    if(!frame.pipes.contains(g.pipeline)||!frame.sets.contains(g.set0))return false;
    auto src=frame.sets.at(g.set0);
    auto buf=tape::resolve_buffer(src.buffer);
    if(!src.mapped||!(buf.usage&VK_BUFFER_USAGE_UNIFORM_BUFFER_BIT)||!buf.size||g.draw_offsets.empty())return false;
    if(g.draw_offsets.size()>4096/7||g.draw_offsets.size()>context->props.limits.maxUniformBufferRange/row_bytes)return false;
    for(const auto& row:g.draw_offsets){
        if(row.size()!=6)return false;
        for(int j=0;j<4;j++)if((row[j+1]&15)||uint64_t(row[j+1])+src.size[j]>buf.size)return false;
    }
    owners=true;return true;
}
inline bool prepare(VkCommandBuffer,const std::vector<compact::Output>& output,std::vector<tape::BatchOutput>& batches){
    const auto& groups=tape::groups();slots.assign(groups.size(),{});size_t bytes=0;uint32_t n=0;
    for(size_t i=0;i<groups.size();++i)if(output[i].owner_bytes){bytes=align(bytes)+groups[i].draw_offsets.size()*row_bytes;n++;}
    if(!n)return true;
    if(!reserve(bytes,n))return false;
    std::vector<VkDescriptorSetLayout> sl(n,extra);std::vector<VkDescriptorSet> allocated(n);
    VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorPool=pool;ai.descriptorSetCount=n;ai.pSetLayouts=sl.data();
    if(vkAllocateDescriptorSets(dev(),&ai,allocated.data()))return false;
    std::vector<std::array<VkDescriptorBufferInfo,2>> descriptors(n);
    std::vector<VkWriteDescriptorSet> writes;writes.reserve(n*2);uint32_t j=0;size_t at=0;
    for(size_t i=0;i<groups.size();i++){
        if(!output[i].owner_bytes)continue;
        auto& g=groups[i];auto& slot=slots[i];slot.variant=frame.pipes.at(g.pipeline);slot.set=allocated[j];
        const auto& source=frame.sets.at(g.set0);
        at=align(at);const size_t start=at;
        for(const auto& row:g.draw_offsets){
            for(unsigned k=0;k<bank_bytes.size();++k){
                memcpy(ptr+at,source.mapped+row[k+1],bank_bytes[k]);at+=bank_bytes[k];
            }
        }
        descriptors[j]={VkDescriptorBufferInfo{output[i].buffer,output[i].owners_offset,output[i].owner_bytes},
                        VkDescriptorBufferInfo{upload,start,at-start}};
        for(int k=0;k<2;k++){VkWriteDescriptorSet w{VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET};w.dstSet=slot.set;w.dstBinding=k;w.descriptorCount=1;
            w.descriptorType=k==0?VK_DESCRIPTOR_TYPE_STORAGE_BUFFER:VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER;w.pBufferInfo=&descriptors[j][k];writes.push_back(w);}
        ++j;
    }
    vkUpdateDescriptorSets(dev(),writes.size(),writes.data(),0,nullptr);
    static bool measured=false;
    if(!measured){
        measured=true;
        size_t rows=0,pairs=0,equal_pairs=0,equal_groups=0;
        for(const auto& pair:descriptors){
            const auto& block=pair[1];const auto count=block.range/row_bytes;
            const uint8_t* data=ptr+block.offset;
            size_t same=0;
            for(size_t i=1;i<count;++i)same+=memcmp(data+(i-1)*row_bytes,data+i*row_bytes,row_bytes)==0;
            rows+=count;pairs+=count-1;equal_pairs+=same;equal_groups+=same==count-1;
        }
        fprintf(stderr,"ELGADO_PACKED rows=%zu row_bytes=%zu adjacent_equal=%zu adjacent_pairs=%zu all_equal_groups=%zu groups=%zu\n",
                rows,row_bytes,equal_pairs,pairs,equal_groups,descriptors.size());
    }
    return true;
}
inline bool emit(VkCommandBuffer c,const std::vector<tape::BatchOutput>& batches){
    return tape::replay(c,&batches,[](auto cb,const auto&,size_t id){
        auto& slot=slots[id];if(!slot.set)return false;
        vkCmdBindPipeline(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,slot.variant.pipe);
        vkCmdBindDescriptorSets(cb,VK_PIPELINE_BIND_POINT_GRAPHICS,slot.variant.layout,3,1,&slot.set,0,nullptr);return true;
    },true);
}
inline void retire(){frame.sets.clear();}
inline void install(VkContext& ctx){
    context=&ctx;
    VkDescriptorSetLayoutBinding bindings[]={{0,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr},
                                             {1,VK_DESCRIPTOR_TYPE_UNIFORM_BUFFER,1,VK_SHADER_STAGE_VERTEX_BIT,nullptr}};
    VkDescriptorSetLayoutCreateInfo ci{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};
    if(vkCreateDescriptorSetLayout(dev(),&ci,nullptr,&empty))abort();ci.bindingCount=2;ci.pBindings=bindings;
    if(vkCreateDescriptorSetLayout(dev(),&ci,nullptr,&extra))abort();
    old_create_layout=vkCreatePipelineLayout;vkCreatePipelineLayout=new_layout;
    old_destroy_layout=vkDestroyPipelineLayout;vkDestroyPipelineLayout=drop_layout;elmeta::variant_build=build;
    depth_stage::variant={group,prepare,emit,retire};
}
}
