extern "C" void nvnTextureWriteTexels(const void*,const nvn::TextureViewDesc*,const nvn::CopyRegion*,const void*);
struct PixelOracle {
    VkDevice device=nvn::vk()->device;
    VkDescriptorSetLayout set_layout{};
    VkPipelineLayout layout{};
    VkShaderModule module{};
    VkPipeline pipeline{};
    VkDescriptorPool pool{};
    VkDescriptorSet set{};
    VkSampler sampler{};
    bool init(){
        static const uint32_t code[]={
#include "read_pixels.inc"
        };
        VkShaderModuleCreateInfo mi{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};mi.codeSize=sizeof(code);mi.pCode=code;
        VkDescriptorSetLayoutBinding bindings[]={{0,VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr},{1,VK_DESCRIPTOR_TYPE_STORAGE_BUFFER,1,VK_SHADER_STAGE_COMPUTE_BIT,nullptr}};
        VkDescriptorSetLayoutCreateInfo di{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_LAYOUT_CREATE_INFO};di.bindingCount=2;di.pBindings=bindings;
        if(vkCreateShaderModule(device,&mi,nullptr,&module) || vkCreateDescriptorSetLayout(device,&di,nullptr,&set_layout))return false;
        VkPipelineLayoutCreateInfo li{VK_STRUCTURE_TYPE_PIPELINE_LAYOUT_CREATE_INFO};li.setLayoutCount=1;li.pSetLayouts=&set_layout;
        if(vkCreatePipelineLayout(device,&li,nullptr,&layout))return false;
        VkComputePipelineCreateInfo pi{VK_STRUCTURE_TYPE_COMPUTE_PIPELINE_CREATE_INFO};pi.layout=layout;pi.stage.sType=VK_STRUCTURE_TYPE_PIPELINE_SHADER_STAGE_CREATE_INFO;pi.stage.stage=VK_SHADER_STAGE_COMPUTE_BIT;pi.stage.module=module;pi.stage.pName="main";
        VkDescriptorPoolSize sizes[]={{bindings[0].descriptorType,1},{bindings[1].descriptorType,1}};
        VkDescriptorPoolCreateInfo pooli{VK_STRUCTURE_TYPE_DESCRIPTOR_POOL_CREATE_INFO};pooli.maxSets=1;pooli.poolSizeCount=2;pooli.pPoolSizes=sizes;
        VkDescriptorSetAllocateInfo ai{VK_STRUCTURE_TYPE_DESCRIPTOR_SET_ALLOCATE_INFO};ai.descriptorSetCount=1;ai.pSetLayouts=&set_layout;
        if(vkCreateComputePipelines(device,VK_NULL_HANDLE,1,&pi,nullptr,&pipeline)||vkCreateDescriptorPool(device,&pooli,nullptr,&pool))return false;
        ai.descriptorPool=pool;if(vkAllocateDescriptorSets(device,&ai,&set))return false;
        VkSamplerCreateInfo si{VK_STRUCTURE_TYPE_SAMPLER_CREATE_INFO};si.maxLod=8;
        return vkCreateSampler(device,&si,nullptr,&sampler)==VK_SUCCESS;
    }
    ~PixelOracle(){vkDestroySampler(device,sampler,nullptr);vkDestroyDescriptorPool(device,pool,nullptr);vkDestroyPipeline(device,pipeline,nullptr);vkDestroyPipelineLayout(device,layout,nullptr);vkDestroyDescriptorSetLayout(device,set_layout,nullptr);vkDestroyShaderModule(device,module,nullptr);}
    bool check(auto& e,nvn::Texture& t,int level,const std::vector<uint32_t>& expected,const char* label){
        using namespace nvn;
        TextureViewDesc desc{};desc.flags=kViewLevels;desc.base_level=level;desc.levels=1;
        if(!e.prepare_shader_view(t,desc,ViewUse::Sampled))return false;
        VkImageView view=e.view(t,desc,ViewUse::Sampled);if(!view)return false;
        auto al=e.staging_->alloc(expected.size()*4,std::max<VkDeviceSize>(16,vk()->props.limits.minStorageBufferOffsetAlignment));if(!al.data)return false;
        VkDescriptorImageInfo ii{sampler,view,VK_IMAGE_LAYOUT_GENERAL};VkDescriptorBufferInfo bi{al.buffer,al.offset,expected.size()*4};
        VkWriteDescriptorSet writes[2]{};for(auto& x:writes){x.sType=VK_STRUCTURE_TYPE_WRITE_DESCRIPTOR_SET;x.dstSet=set;x.descriptorCount=1;}
        writes[0].descriptorType=VK_DESCRIPTOR_TYPE_COMBINED_IMAGE_SAMPLER;writes[0].pImageInfo=&ii;
        writes[1].dstBinding=1;writes[1].descriptorType=VK_DESCRIPTOR_TYPE_STORAGE_BUFFER;writes[1].pBufferInfo=&bi;
        vkUpdateDescriptorSets(device,2,writes,0,nullptr);
        VkMemoryBarrier barrier{VK_STRUCTURE_TYPE_MEMORY_BARRIER};barrier.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_SHADER_READ_BIT;
        vkCmdPipelineBarrier(e.cmd_,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,0,1,&barrier,0,nullptr,0,nullptr);
        vkCmdBindPipeline(e.cmd_,VK_PIPELINE_BIND_POINT_COMPUTE,pipeline);vkCmdBindDescriptorSets(e.cmd_,VK_PIPELINE_BIND_POINT_COMPUTE,layout,0,1,&set,0,nullptr);
        const auto& lv=t.layout.levels[level];vkCmdDispatch(e.cmd_,(lv.width+7)/8,(lv.height+7)/8,1);
        barrier.srcAccessMask=VK_ACCESS_SHADER_WRITE_BIT;barrier.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
        vkCmdPipelineBarrier(e.cmd_,VK_PIPELINE_STAGE_COMPUTE_SHADER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&barrier,0,nullptr,0,nullptr);
        e.note_gpu_work();e.finish(true);
        size_t bad=0;auto* actual=reinterpret_cast<uint32_t*>(al.data);for(size_t k=0;k<expected.size();++k)bad+=actual[k]!=expected[k];
        printf("PAGE_PIXEL format=%x level=%d case=%s pixels=%zu bad=%zu watched=%d\n",t.desc.format,level,label,expected.size(),bad,t.watched);
        e.begin();return !bad;
    }
};
static int verify_page_textures(auto& e){
    using namespace nvn;constexpr size_t space=4u<<20;
    uintptr_t address=0;if(nn::os::SetMemoryHeapSize(16u<<20).value || nn::os::AllocateMemoryBlock(&address,space).value)return 50;
    int physical,aliaspool;TestPoolBuilder phys{nullptr,reinterpret_cast<void*>(address),space,kPoolFlagPhysical|0x82},virt{nullptr,nullptr,space,kPoolFlagVirtual|0xa1};
    if(!nvnMemoryPoolInitialize(&physical,&phys)||!nvnMemoryPoolInitialize(&aliaspool,&virt))return 51;
    TestMapping mapping{&physical,0,0,space,0xfe};if(!nvnMemoryPoolMapVirtual(&aliaspool,1,&mapping))return 52;
    auto* alias=nvn::g_memory_pools.get(&aliaspool)->storage;
    PixelOracle oracle;if(!oracle.init())return 53;
    bool before=e.watch_textures_;e.watch_textures_=true;
    for(int format:{0x25,0x42,0x79}){
        if(const char* component=getenv("MHR_PAGE_COMPONENT");component&&!strcmp(component,"vertex"))break;
        int handle;
        TextureDesc desc;nvnTextureBuilderSetDefaults(&desc);desc.width=desc.height=512;desc.depth=1;desc.levels=2;desc.format=format;desc.pool=&physical;
        if(!nvnTextureInitialize(&handle,&desc))return 54;auto& t=*g_textures.get(&handle);
        const auto& l=t.layout;const unsigned b=l.bytes_per_block,bw=l.block_w,bh=l.block_h;
        auto block=[&](int channel){
            std::array<uint8_t,16> x{};
            if(format==0x25){x[channel]=255;x[3]=255;}
            else if(format==0x42){uint16_t c=channel==0?0xf800:channel==1?0x07e0:0x001f;memcpy(x.data(),&c,2);}
            else {x[0]=0xfc;x[1]=0xfd;memset(x.data()+2,255,6);x[8+2*channel]=x[9+2*channel]=x[14]=x[15]=255;}
            return x;
        };
        auto red=block(0),green=block(1),blue=block(2);
        std::vector<uint32_t> expected[2];
        for(unsigned level=0;level<2;++level){
            auto& lv=l.levels[level];auto value=level?blue:red;
            for(size_t i=0;i<lv.size;i+=b)memcpy(t.storage+lv.offset+i,value.data(),b);
            expected[level].assign(lv.width*lv.height,level?0xffff0000:0xff0000ff);
        }
        auto check=[&](const char* tag){++e.frame_;++e.submit_index_;return oracle.check(e,t,0,expected[0],tag)&&oracle.check(e,t,1,expected[1],tag);};
        if(!check("initial")||!check("arm")||!t.watched)return 55;
        const auto clean=page_stats.tex_clean;const auto version=t.content_version;
        if(!check("clean"))return 56;
        printf("PAGE_STATE clean=%llu previous_clean=%llu dirty=%llu unknown=%llu version=%llu previous_version=%llu\n",(unsigned long long)page_stats.tex_clean,(unsigned long long)clean,(unsigned long long)page_stats.tex_dirty,(unsigned long long)page_stats.tex_unknown,(unsigned long long)t.content_version,(unsigned long long)version);
        if(t.content_version!=version||page_stats.tex_clean<=clean)return 56;
        const auto& lv=l.levels[0];const unsigned x=11,y=13;
        BlockBox box{x,y,0,1,1,1};
        auto draw_color=[&](unsigned level,unsigned bx,unsigned by,uint32_t color){
            const auto& m=l.levels[level];for(unsigned j=0;j<bh;++j)for(unsigned i=0;i<bw;++i)expected[level][(by*bh+j)*m.width+bx*bw+i]=color;
        };
        auto sample=content_hash(t);
        swizzle_region(lv,b,box,green.data(),b,b,alias+lv.offset);
        if(content_hash(t)!=sample)return 57;
        draw_color(0,x,y,0xff00ff00);
        if(!check("alias-write-outside-sample")||t.content_version==version)return 58;
        auto updated=t.content_version;swizzle_region(lv,b,box,green.data(),b,b,t.storage+lv.offset);
        if(!check("same-byte-rewrite")||t.content_version!=updated)return 59;
        TextureViewDesc m1{};m1.flags=kViewLevels;m1.base_level=1;m1.levels=1;
        CopyRegion rg{int(3*bw),int(5*bh),0,int(bw),int(bh),1};
        nvnTextureWriteTexels(&handle,&m1,&rg,green.data());draw_color(1,3,5,0xff00ff00);
        if(!check("WriteTexels-mip1")||!t.no_watch)return 60;
        nvnTextureFinalize(&handle);
    }
    auto& buffers=e.buffer_cache_;const bool was_watching=buffers.watch;buffers.watch=true;
    for(int type:{-1,0,1}) {
        if(const char* component=getenv("MHR_PAGE_COMPONENT");component&&!strcmp(component,"texture"))break;
        constexpr size_t bytes=96u<<10, at=137;
        const size_t offset=(2u<<20)+(type+1)*bytes;
        auto* src=reinterpret_cast<uint8_t*>(address+offset);
        auto* synonym=alias+offset;
        memset(src,1,bytes);
        auto get=[&](){return buffers.get(address+offset,bytes,type,++e.submit_index_);};
        for(int i=0;i<6;++i)if(!get())return 61;
        auto previous=page_stats.vertex_clean;
        auto* old=get();if(!old||!old->watched||page_stats.vertex_clean<=previous)return 62;
        const auto old_buffer=old->buffer;const auto old_offset=old->offset;auto hash=vertex_hash(src,bytes);
        synonym[at]=9;
        if(vertex_hash(src,bytes)!=hash)return 63;
        auto* changed=get();
        if(!changed||(changed->buffer==old_buffer&&changed->offset==old_offset))return 64;
        bool same=type==0?std::equal(src,src+bytes,reinterpret_cast<const uint16_t*>(changed->uploaded_bytes)):!memcmp(src,changed->uploaded_bytes,bytes);
        if(!same)return 65;
        for(int i=0;i<6;++i)if(!get())return 66;
        previous=page_stats.vertex_same;synonym[at]=9;
        auto* stable=get();if(!stable||!stable->watched||page_stats.vertex_same<=previous)return 67;
        printf("PAGE_BUFFER index_type=%d bytes=%zu alias_write=ok identical_write=ok\n",type,bytes);
    }
    buffers.watch=was_watching;
    e.watch_textures_=before;nvnMemoryPoolFinalize(&aliaspool);nvnMemoryPoolFinalize(&physical);nn::os::FreeMemoryBlock(address,space);
    return 0;
}
