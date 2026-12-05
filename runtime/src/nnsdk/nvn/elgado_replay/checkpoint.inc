struct Save {
    VkImage from{},backup{};VkBuffer src{},dst{};VkDeviceSize off{},dst_off{},size{};
    std::vector<VkImageCopy> parts;
    uint64_t serial=0;
    uint8_t* before=nullptr;
    uint8_t* after=nullptr;
};
std::vector<Save> saves;
Staging save_buffers;
void transfer(VkCommandBuffer cb,const Save& s,bool restore){
    if(s.from){auto a=restore?s.backup:s.from,b=restore?s.from:s.backup;
        vkCmdCopyImage(cb,a,VK_IMAGE_LAYOUT_GENERAL,b,VK_IMAGE_LAYOUT_GENERAL,s.parts.size(),s.parts.data());
    }else{
        VkBufferCopy reg{restore?s.dst_off:s.off,restore?s.off:s.dst_off,s.size};
        vkCmdCopyBuffer(cb,restore?s.dst:s.src,restore?s.src:s.dst,1,&reg);
    }
}
void snapshot(Executor& e){
    auto* c=vk();
    std::lock_guard q(vk_queue_mutex());check(vkQueueWaitIdle(c->queue),"snapshot idle");
    auto cb=new_cb();barrier(cb);
    g_textures.for_each([&](Texture& t){
        if(!t.image || (!t.gpu_levels && !t.rt_frame && !t.gpu_write_frame) || std::max(t.rt_frame,t.gpu_write_frame)+10<frame)return;
        Save s{};s.from=t.image;s.serial=t.serial;
        VkImageCreateInfo ii{VK_STRUCTURE_TYPE_IMAGE_CREATE_INFO};auto target=t.desc.target;
        ii.imageType=target==kTarget3D?VK_IMAGE_TYPE_3D:target==kTarget1D||target==kTarget1DArray?VK_IMAGE_TYPE_1D:VK_IMAGE_TYPE_2D;
        ii.format=t.vk_format;ii.extent={uint32_t(std::max(t.desc.width,1)),uint32_t(std::max(t.desc.height,1)),target==kTarget3D?uint32_t(std::max(t.desc.depth,1)):1u};
        ii.arrayLayers=t.layers;ii.mipLevels=std::max(t.desc.levels,1);ii.samples=VkSampleCountFlagBits(std::max(t.desc.samples,1));
        ii.usage=VK_IMAGE_USAGE_TRANSFER_SRC_BIT|VK_IMAGE_USAGE_TRANSFER_DST_BIT;ii.tiling=VK_IMAGE_TILING_OPTIMAL;
        check(vkCreateImage(c->device,&ii,nullptr,&s.backup),"create snapshot");
        VkMemoryRequirements mr;vkGetImageMemoryRequirements(c->device,s.backup,&mr);VkMemoryAllocateInfo ai{VK_STRUCTURE_TYPE_MEMORY_ALLOCATE_INFO};
        ai.allocationSize=mr.size;ai.memoryTypeIndex=find_memory(mr.memoryTypeBits,VK_MEMORY_PROPERTY_DEVICE_LOCAL_BIT);
        VkDeviceMemory mem{};check(vkAllocateMemory(c->device,&ai,nullptr,&mem),"snapshot memory");check(vkBindImageMemory(c->device,s.backup,mem,0),"bind snapshot");
        VkImageMemoryBarrier b{VK_STRUCTURE_TYPE_IMAGE_MEMORY_BARRIER};b.oldLayout=VK_IMAGE_LAYOUT_UNDEFINED;b.newLayout=VK_IMAGE_LAYOUT_GENERAL;b.srcQueueFamilyIndex=b.dstQueueFamilyIndex=VK_QUEUE_FAMILY_IGNORED;b.image=s.backup;
        b.subresourceRange={t.aspect,0,ii.mipLevels,0,ii.arrayLayers};b.dstAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;
        vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,VK_PIPELINE_STAGE_TRANSFER_BIT,0,0,nullptr,0,nullptr,1,&b);
        for(uint32_t j=0;j<ii.mipLevels;++j)for(uint32_t bit=1;bit<=4;bit<<=1)if(t.aspect&bit){
            VkImageCopy p{};p.srcSubresource=p.dstSubresource={bit,j,0,ii.arrayLayers};
            p.extent={std::max(1u,ii.extent.width>>j),std::max(1u,ii.extent.height>>j),std::max(1u,ii.extent.depth>>j)};
            s.parts.push_back(p);
        }
        transfer(cb,s,false);saves.push_back(std::move(s));
    });
    size_t ni=saves.size(),nb=0;
    for(auto& [addr,o]:e.overlays_){
        Save s{};s.src=o.buffer;s.off=o.offset;s.size=(o.size+3)&~VkDeviceSize(3);s.serial=addr;
        if(!s.src || !s.size)continue;auto a=save_buffers.alloc_contiguous(s.size,16);if(!a.data)die("overlay copy alloc");s.dst=a.buffer;s.dst_off=a.offset;
        s.before=a.data;nb+=s.size;transfer(cb,s,false);saves.push_back(std::move(s));
    }
    barrier(cb);check(vkEndCommandBuffer(cb),"end snapshot");submit({cb});
    fprintf(stderr,"REPLAY_CHECKPOINT images=%zu buffers=%zu bytes=%zu\n",ni,saves.size()-ni,nb);
}
VkCommandBuffer restore(const std::vector<size_t>& which){
    auto cb=new_cb();barrier(cb);for(auto i:which)transfer(cb,saves[i],true);barrier(cb);check(vkEndCommandBuffer(cb),"restore");return cb;
}
void compact_buffer_state(){
    // Restore each changed cache line, irrespective of its effect on the final color attachment.
    // Values equal before/after the native frame are already the correct initial values.
    std::vector<Save> minimal;auto cb=new_cb();barrier(cb);
    for(auto& s:saves)if(!s.from){
        auto a=save_buffers.alloc_contiguous(s.size,16);if(!a.data)die("after buffer snapshot");s.after=a.data;
        VkBufferCopy copy{s.off,a.offset,s.size};vkCmdCopyBuffer(cb,s.src,a.buffer,1,&copy);
    }
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;b.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&b,0,nullptr,0,nullptr);
    check(vkEndCommandBuffer(cb),"finish after snapshot");submit({cb});
    uint64_t changed=0;unsigned ranges=0;
    for(const auto& s:saves){
        if(s.from){minimal.push_back(s);continue;}
        size_t start=0,stop=0;
        auto flush=[&](){if(start==stop)return;auto sub=s;sub.off+=start;sub.dst_off+=start;sub.size=stop-start;changed+=sub.size;++ranges;minimal.push_back(std::move(sub));};
        for(size_t i=0;i<s.size;i+=256){
            size_t n=std::min<size_t>(256,s.size-i);
            if(!memcmp(s.before+i,s.after+i,n))continue;
            if(i!=stop){flush();start=i;}stop=i+n;
        }
        flush();
    }
    saves.swap(minimal);fprintf(stderr,"REPLAY_DIFF buffers=%u bytes=%llu\n",ranges,(unsigned long long)changed);
}
