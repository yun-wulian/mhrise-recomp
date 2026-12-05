namespace gr {
bool active=false;
uint64_t frame=0,draw0=0,cs0=0,runs=0;
std::vector<VkCommandBuffer> recorded;
VkCommandPool pool{};
VkQueryPool stamps{},stats{},native_stamps{};
VkFence fence{};
VkCommandBuffer copy{};
Staging arena(8u<<20,true);
Staging::Alloc pixels{};
size_t img_size;
int width,height,format;
std::vector<uint8_t> reference;
double tick;
FILE* log=nullptr;
constexpr unsigned cap=64;
[[noreturn]] void die(const char* text){fprintf(stderr,"REPLAY_FAIL %s\n",text);fflush(nullptr);_Exit(71);}
void check(VkResult r,const char* text){if(r!=VK_SUCCESS){fprintf(stderr,"REPLAY_VK %d %s\n",int(r),text);die(text);}}
uint64_t clock_ns(clockid_t id){timespec t{};clock_gettime(id,&t);return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;}
VkCommandBuffer new_cb(){
    VkCommandBufferAllocateInfo ai{VK_STRUCTURE_TYPE_COMMAND_BUFFER_ALLOCATE_INFO};ai.commandPool=pool;ai.commandBufferCount=1;ai.level=VK_COMMAND_BUFFER_LEVEL_PRIMARY;
    VkCommandBuffer cb{};check(vkAllocateCommandBuffers(vk()->device,&ai,&cb),"alloc cb");
    VkCommandBufferBeginInfo bi{VK_STRUCTURE_TYPE_COMMAND_BUFFER_BEGIN_INFO};bi.flags=VK_COMMAND_BUFFER_USAGE_SIMULTANEOUS_USE_BIT;
    check(vkBeginCommandBuffer(cb,&bi),"begin helper cb");return cb;
}
void barrier(VkCommandBuffer cb){
    VkMemoryBarrier b{VK_STRUCTURE_TYPE_MEMORY_BARRIER};b.srcAccessMask=VK_ACCESS_MEMORY_WRITE_BIT;b.dstAccessMask=VK_ACCESS_MEMORY_READ_BIT|VK_ACCESS_MEMORY_WRITE_BIT;
    vkCmdPipelineBarrier(cb,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,VK_PIPELINE_STAGE_ALL_COMMANDS_BIT,0,1,&b,0,nullptr,0,nullptr);
}
void submit(const std::vector<VkCommandBuffer>& cbs){
    VkSubmitInfo si{VK_STRUCTURE_TYPE_SUBMIT_INFO};si.commandBufferCount=cbs.size();si.pCommandBuffers=cbs.data();
    check(vkResetFences(vk()->device,1,&fence),"reset fence");
    check(vkQueueSubmit(vk()->queue,1,&si,fence),"replay submit");
    check(vkWaitForFences(vk()->device,1,&fence,VK_TRUE,UINT64_MAX),"replay fence");
}
void arm(uint64_t fr,uint64_t draws,uint64_t dispatch){
    frame=fr;draw0=draws;cs0=dispatch;active=true;auto* c=vk();tick=c->props.limits.timestampPeriod;
    VkCommandPoolCreateInfo pi{VK_STRUCTURE_TYPE_COMMAND_POOL_CREATE_INFO};pi.queueFamilyIndex=c->queue_family;
    check(vkCreateCommandPool(c->device,&pi,nullptr,&pool),"create pool");
    VkFenceCreateInfo fi{VK_STRUCTURE_TYPE_FENCE_CREATE_INFO};check(vkCreateFence(c->device,&fi,nullptr,&fence),"create fence");
    VkQueryPoolCreateInfo qi{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};qi.queryType=VK_QUERY_TYPE_TIMESTAMP;qi.queryCount=cap*2;check(vkCreateQueryPool(c->device,&qi,nullptr,&stamps),"timing pool");
    check(vkCreateQueryPool(c->device,&qi,nullptr,&native_stamps),"native timing pool");
    VkPhysicalDeviceFeatures f{};vkGetPhysicalDeviceFeatures(c->gpu,&f);
    if(f.pipelineStatisticsQuery && access("audit-stats",F_OK)==0){
        qi.queryType=VK_QUERY_TYPE_PIPELINE_STATISTICS;qi.queryCount=cap;
        qi.pipelineStatistics=VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_VERTICES_BIT|VK_QUERY_PIPELINE_STATISTIC_INPUT_ASSEMBLY_PRIMITIVES_BIT|VK_QUERY_PIPELINE_STATISTIC_VERTEX_SHADER_INVOCATIONS_BIT|VK_QUERY_PIPELINE_STATISTIC_COMPUTE_SHADER_INVOCATIONS_BIT;
        check(vkCreateQueryPool(c->device,&qi,nullptr,&stats),"stats pool");
    }
    fprintf(stderr,"REPLAY_ARM frame=%llu stats_supported=%u stats_active=%d\n",(unsigned long long)fr,f.pipelineStatisticsQuery,!!stats);
}
void begin_cb(VkCommandBuffer cb){
    if(!active)return;
    if(std::find(recorded.begin(),recorded.end(),cb)!=recorded.end()||recorded.size()>=cap)die("captured slot reused");
    recorded.push_back(cb);
}
void cb_stats_begin(VkCommandBuffer cb){
    if(!active)return;
    auto slot=uint32_t(recorded.size()-1);
    vkCmdResetQueryPool(cb,native_stamps,slot*2,2);
    vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,native_stamps,slot*2);
    if(stats){vkCmdResetQueryPool(cb,stats,slot,1);vkCmdBeginQuery(cb,stats,slot,0);}
}
void cb_stats_end(VkCommandBuffer cb){
    if(!active)return;
    auto slot=uint32_t(recorded.size()-1);if(stats)vkCmdEndQuery(cb,stats,slot);
    vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,native_stamps,slot*2+1);
}
std::vector<uint64_t> counts(){
    if(!stats)return {};
    std::vector<uint64_t> c(recorded.size()*4);
    check(vkGetQueryPoolResults(vk()->device,stats,0,recorded.size(),c.size()*8,c.data(),32,VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"pipeline counters");
    return c;
}
void dump(const char* path){
    FILE* f=fopen(path,"wb");if(!f)die(path);fprintf(f,"P6\n%d %d\n255\n",width,height);
    bool bgra=format==VK_FORMAT_B8G8R8A8_UNORM || format==VK_FORMAT_B8G8R8A8_SRGB;
    std::vector<uint8_t> rgb(size_t(width)*height*3);
    for(size_t k=0;k<rgb.size()/3;++k){rgb[k*3]=pixels.data[k*4+(bgra?2:0)];rgb[k*3+1]=pixels.data[k*4+1];rgb[k*3+2]=pixels.data[k*4+(bgra?0:2)];}
    fwrite(rgb.data(),1,rgb.size(),f);fclose(f);
}
void setup_read(Texture& t){
    width=t.desc.width;height=t.desc.height;format=t.vk_format;
    if(format!=VK_FORMAT_R8G8B8A8_UNORM && format!=VK_FORMAT_B8G8R8A8_UNORM && format!=VK_FORMAT_R8G8B8A8_SRGB && format!=VK_FORMAT_B8G8R8A8_SRGB)die("unsupported compare format");
    img_size=size_t(width)*height*4;pixels=arena.alloc_contiguous(img_size,256);if(!pixels.data)die("pixel alloc");
    copy=new_cb();barrier(copy);VkBufferImageCopy bi{};bi.bufferOffset=pixels.offset;bi.imageExtent={uint32_t(width),uint32_t(height),1};bi.imageSubresource={VK_IMAGE_ASPECT_COLOR_BIT,0,0,1};
    vkCmdCopyImageToBuffer(copy,t.image,VK_IMAGE_LAYOUT_GENERAL,pixels.buffer,1,&bi);
    VkMemoryBarrier hb{VK_STRUCTURE_TYPE_MEMORY_BARRIER};hb.srcAccessMask=VK_ACCESS_TRANSFER_WRITE_BIT;hb.dstAccessMask=VK_ACCESS_HOST_READ_BIT;
    vkCmdPipelineBarrier(copy,VK_PIPELINE_STAGE_TRANSFER_BIT,VK_PIPELINE_STAGE_HOST_BIT,0,1,&hb,0,nullptr,0,nullptr);
    check(vkEndCommandBuffer(copy),"end compare");
}
unsigned difference(const char* label){
    submit({copy});
    unsigned bad=0,maxerr=0;uint64_t total=0;
    for(size_t k=0;k<img_size;k+=4){bool different=false;for(int j=0;j<4;++j){unsigned v=std::abs(int(pixels.data[k+j])-int(reference[k+j]));different|=bool(v);maxerr=std::max(maxerr,v);total+=v;}bad+=different;}
    fprintf(stderr,"REPLAY_PIXELS %s bad=%u pixels=%zu max=%u sum=%llu\n",label,bad,img_size/4,maxerr,(unsigned long long)total);
    if(bad && access("mismatch.ppm",F_OK)!=0)dump("mismatch.ppm");
    return bad;
}
void compare(const char* label){if(difference(label))die("pixel mismatch");}
#include "checkpoint.inc"
void calibrate(){
    auto* c=vk();auto get=(PFN_vkGetCalibratedTimestampsEXT)vkGetDeviceProcAddr(c->device,"vkGetCalibratedTimestampsEXT");if(!get)return;
    auto domains=(PFN_vkGetPhysicalDeviceCalibrateableTimeDomainsEXT)vkGetInstanceProcAddr(c->instance,"vkGetPhysicalDeviceCalibrateableTimeDomainsEXT");
    if(!domains)return;uint32_t n=0;check(domains(c->gpu,&n,nullptr),"domains");std::vector<VkTimeDomainEXT> ds(n);check(domains(c->gpu,&n,ds.data()),"domain list");
    for(auto d:{VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT,VK_TIME_DOMAIN_CLOCK_MONOTONIC_RAW_EXT}){
        if(std::find(ds.begin(),ds.end(),d)==ds.end())continue;
        VkCalibratedTimestampInfoEXT ci[2]={{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,nullptr,VK_TIME_DOMAIN_DEVICE_EXT},{VK_STRUCTURE_TYPE_CALIBRATED_TIMESTAMP_INFO_EXT,nullptr,d}};
        uint64_t v[2]{},dev=0,bt=clock_ns(CLOCK_BOOTTIME),host=clock_ns(d==VK_TIME_DOMAIN_CLOCK_MONOTONIC_EXT?CLOCK_MONOTONIC:CLOCK_MONOTONIC_RAW);check(get(c->device,2,ci,v,&dev),"calibration");
        fprintf(log,"CAL %llu %llu %llu\n",(unsigned long long)v[0],(unsigned long long)(v[1]+bt-host),(unsigned long long)dev);return;
    }
}
void live_frame(uint64_t frame_number,uint64_t t0,uint64_t t1){
    static FILE* live=nullptr;static int remaining=0,idx=0;
    if(!live){
        if((frame_number&15)!=0 || access("live-on",F_OK))return;
        FILE* control=fopen("live-on","r");if(!control || fscanf(control,"%d",&remaining)!=1 || remaining<1)die("live control");
        fclose(control);unlink("live-on");live=fopen("live-timing.txt","w");if(!live)die("live timing");idx=0;
        fprintf(live,"TICK %.12g\n",vk()->props.limits.timestampPeriod);
    }
    if(!(idx%64)){auto* saved=log;log=live;calibrate();log=saved;}
    fprintf(live,"L %d %llu %llu %llu %llu\n",idx++,(unsigned long long)frame_number,(unsigned long long)t0,(unsigned long long)t1,(unsigned long long)clock_ns(CLOCK_BOOTTIME));
    if(--remaining==0){auto* saved=log;log=live;calibrate();log=saved;fclose(live);live=nullptr;fprintf(stderr,"REPLAY_LIVE_DONE %d\n",idx);fflush(stderr);}
}
void run(Texture& t,const VkRect2D& crop,uint64_t draws,uint64_t cs){
    if(draws<2300 || cs<50 || recorded.empty())die("incomplete scene");
    std::lock_guard q(vk_queue_mutex());check(vkQueueWaitIdle(vk()->queue),"freeze queue");active=false;
    std::vector<uint64_t> native(recorded.size()*2);check(vkGetQueryPoolResults(vk()->device,native_stamps,0,native.size(),native.size()*8,native.data(),8,VK_QUERY_RESULT_64_BIT|VK_QUERY_RESULT_WAIT_BIT),"native query");
    auto expected=counts();setup_read(t);submit({copy});
    reference.assign(pixels.data,pixels.data+img_size);dump("native.ppm");
    fprintf(stderr,"REPLAY_NATIVE draws=%llu dispatch=%llu cbs=%zu runs=%llu image=%dx%d format=%d crop=%d,%d,%u,%u ms=%.4f statswords=%zu\n",(unsigned long long)draws,(unsigned long long)cs,recorded.size(),(unsigned long long)runs,width,height,format,crop.offset.x,crop.offset.y,crop.extent.width,crop.extent.height,(native.back()-native.front())*tick/1e6,expected.size());
    compact_buffer_state();
    std::vector<size_t> all;
    for(size_t i=0;i<saves.size();++i)all.push_back(i);
    auto full=restore(all);
    auto try_frame=[&](VkCommandBuffer reset,const char* label){
        auto seq=recorded;if(reset)seq.insert(seq.begin(),reset);
        submit(seq);auto got=counts();bool equal=true;
        // Vertex shader invocation counters can vary with post-transform cache hits, even
        // for identical assembled vertices and primitives. Compare the input work exactly.
        for(size_t i=0;i<got.size();++i) if(i%4!=2 && got[i]!=expected[i])equal=false;
        if(!equal){fprintf(stderr,"REPLAY_COUNTS %s",label);for(size_t i=0;i<got.size();++i)if(got[i]!=expected[i])fprintf(stderr," %zu:%llu/%llu",i,(unsigned long long)got[i],(unsigned long long)expected[i]);fprintf(stderr,"\n");}
        return !difference(label)&&equal;
    };
    if(!try_frame(full,"full-state"))die("full-state replay differs");
    std::vector<size_t> keep=all;
    // Drop groups only if the original GPU work counters and the entire image remain identical.
    auto images=std::count_if(saves.begin(),saves.end(),[](const auto& s){return !!s.from;});
    for(size_t span=(images+1)/2;span;span/=2){
        for(size_t at=0;at<keep.size() && saves[keep[at]].from;){
            auto trial=keep;size_t nimage=std::count_if(keep.begin(),keep.end(),[](auto i){return !!saves[i].from;});
            size_t to=std::min(at+span,nimage);trial.erase(trial.begin()+at,trial.begin()+to);
            if(try_frame(trial.empty()?VK_NULL_HANDLE:restore(trial),"subset"))keep.swap(trial);
            else {if(!try_frame(full,"recovery"))die("recovery differs");at+=span;}
        }
    }
    auto repeated_proof=[&](const std::vector<size_t>& items,unsigned times){
        if(!try_frame(full,"proof-start"))die("full reset cannot establish control");
        auto fix=items.empty()?VK_NULL_HANDLE:restore(items);
        std::vector<VkCommandBuffer> series;
        for(unsigned i=0;i<16;++i){if(fix)series.push_back(fix);series.insert(series.end(),recorded.begin(),recorded.end());}
        for(unsigned i=0;i<times;i+=16){
            submit(series);auto got=counts();
            for(size_t j=0;j<got.size();++j)if(j%4!=2&&got[j]!=expected[j])return false;
            if(difference("proof-16"))return false;
        }
        return true;
    };
    if(!repeated_proof(keep,192)){
        for(auto i:all)if(!saves[i].from && std::find(keep.begin(),keep.end(),i)==keep.end())keep.push_back(i);
        if(!repeated_proof(keep,192)){keep=all;if(!repeated_proof(keep,192))die("multi-frame full-state replay differs");}
    }
    VkCommandBuffer init=keep.empty()?VK_NULL_HANDLE:restore(keep);
    fprintf(stderr,"REPLAY_STATE retained=%zu",keep.size());for(auto i:keep)if(saves[i].from)fprintf(stderr," image:%llu",(unsigned long long)saves[i].serial);fprintf(stderr,"\n");
    if(!try_frame(init,"verified-state"))die("subset proof failed");
    log=fopen("replay-gpu.txt","w");if(!log)die("open timings");fprintf(log,"TICK %.12g\n",tick);calibrate();
    std::vector<VkCommandBuffer> start(cap),end(cap);
    for(unsigned i=0;i<cap;++i){
        start[i]=new_cb();barrier(start[i]);vkCmdResetQueryPool(start[i],stamps,i*2,2);vkCmdWriteTimestamp(start[i],VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,stamps,i*2);check(vkEndCommandBuffer(start[i]),"start marker");
        end[i]=new_cb();vkCmdWriteTimestamp(end[i],VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,stamps,i*2+1);check(vkEndCommandBuffer(end[i]),"end marker");
    }
    fprintf(stderr,"REPLAY_READY\n");fflush(nullptr);
    for(;;){
        FILE* f=fopen("replay.control","r");if(!f){usleep(30000);continue;}
        unsigned tag=0,frames=0,batch=0,pause_us=0,period_us=0;
        int args=fscanf(f,"%u %u %u %u %u",&tag,&frames,&batch,&pause_us,&period_us);fclose(f);unlink("replay.control");
        if(args<4 || batch>cap || !batch)die("control");if(!frames){fflush(nullptr);_Exit(0);}
        std::vector<VkCommandBuffer> seq;
        for(unsigned i=0;i<batch;++i){if(init)seq.push_back(init);seq.push_back(start[i]);seq.insert(seq.end(),recorded.begin(),recorded.end());seq.push_back(end[i]);}
        std::vector<uint64_t> result(batch*2);
        for(unsigned done=0;done<frames;done+=batch){
            if(!(done%(batch*16)))calibrate();
            uint64_t t0=clock_ns(CLOCK_BOOTTIME);submit(seq);uint64_t t1=clock_ns(CLOCK_BOOTTIME);
            check(vkGetQueryPoolResults(vk()->device,stamps,0,batch*2,result.size()*8,result.data(),8,VK_QUERY_RESULT_64_BIT),"batch timestamps");
            fprintf(log,"B %u %u %u %llu %llu\n",tag,done,batch,(unsigned long long)t0,(unsigned long long)t1);
            for(unsigned i=0;i<batch;++i)fprintf(log,"F %u %u %llu %llu\n",tag,done+i,(unsigned long long)result[i*2],(unsigned long long)result[i*2+1]);
            if(pause_us)usleep(pause_us);
            if(period_us){uint64_t delta=clock_ns(CLOCK_BOOTTIME)-t0;if(delta<1000ull*period_us)usleep(period_us-delta/1000);}
        }
        calibrate();fflush(log);compare("after-batch");auto got=counts();
        for(size_t i=0;i<got.size();++i)if(i%4!=2 && got[i]!=expected[i])die("draw/compute counters after batch");
        fprintf(stderr,"REPLAY_DONE %u %u\n",tag,frames);fflush(nullptr);
    }
}
}
