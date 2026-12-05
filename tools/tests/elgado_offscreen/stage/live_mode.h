#pragma once

#include "depth_bridge.h"

namespace nvn::live_stage {
using depth_stage::thread_ns;
class Live {
    VkCommandBuffer eligible_{}, active_{}, pending_{};
    VkContext* ctx_{};
    VkQueryPool queries_{};
    uint32_t bits_{};
    VkRenderPassBeginInfo begin_{};
    VkClearValue clear_{};
    compact::Pass compact_;
    bool initialized_=false, armed_=false, candidate_=false, collecting_=false, storage_=false;
    uint64_t seq_=0, frame_=0, next_=0, poll_=UINT64_MAX, open_ns_=0, begin_ns_=0, elapsed_=0, prefix_=0;
    uint64_t first_target_frame_=UINT64_MAX;
    size_t draws_=0, counted_=0, groups_=0, merged_=0, raw_=0, applied_=0;
    const char* fallback_=nullptr;
    const uint64_t limit_=std::max(1L,depth_stage::setting("DEPTH_LIVE_SAMPLES",depth_stage::setting("DEPTH_AB_PAIRS",40)));
    const uint64_t every_=std::max(1L,depth_stage::setting("DEPTH_LIVE_EVERY",depth_stage::setting("DEPTH_AB_EVERY",1)));
    const uint64_t warm_=std::max(0L,depth_stage::setting("DEPTH_LIVE_WARM",4));
    std::vector<tape::BatchOutput> outputs_;
    std::vector<compact::Output> native_;
    [[noreturn]] static void fatal(const char* why){fprintf(stderr,"LIVE_AB_FATAL %s\n",why);fflush(stderr);abort();}
    bool b_arm() const {return seq_%4==1 || seq_%4==2;}
    void query(VkContext& ctx){
        if(queries_)return;
        uint32_t n=0;vkGetPhysicalDeviceQueueFamilyProperties(ctx.gpu,&n,nullptr);
        std::vector<VkQueueFamilyProperties> families(n);
        vkGetPhysicalDeviceQueueFamilyProperties(ctx.gpu,&n,families.data());
        if(ctx.queue_family>=n || !(bits_=families[ctx.queue_family].timestampValidBits))fatal("queue timestamps unavailable");
        VkQueryPoolCreateInfo q{VK_STRUCTURE_TYPE_QUERY_POOL_CREATE_INFO};q.queryType=VK_QUERY_TYPE_TIMESTAMP;q.queryCount=2;
        if(vkCreateQueryPool(ctx.device,&q,nullptr,&queries_)!=VK_SUCCESS)fatal("create query pool");
    }
    void real_begin(VkCommandBuffer cb){vkCmdBeginRenderPass(cb,&begin_,VK_SUBPASS_CONTENTS_INLINE);}
    void build(VkCommandBuffer cb){
        const auto& groups=tape::groups();
        outputs_.assign(groups.size(),{});native_.assign(groups.size(),{});
        std::vector<std::pair<size_t,uint32_t>> ids;
        std::vector<compact::Input> inputs;
        bool started=false;
        for(size_t i=0;i<groups.size();++i){
            const auto& g=groups[i];bool owners=false;
            if(depth_stage::variant.group){if(!depth_stage::variant.group(i,g,owners))continue;}
            else if(g.varies_ubo)continue;
            inputs.clear();
            for(auto& in:g.inputs){
                auto a=tape::resolve_buffer(in.args),c=tape::resolve_buffer(in.count);
                if(!a.handle || !c.handle){inputs.clear();break;}
                inputs.push_back({{a.handle,a.size,a.usage},in.args_offset,{c.handle,c.size,c.usage},in.count_offset,in.max_draws,in.stride});
            }
            if(inputs.empty())continue;
            if(!started){
                if(initialized_?!compact_.reset():!compact_.init(*ctx_))fatal(compact_.error());
                started=initialized_=true;
            }
            uint32_t id;
            if(compact_.add(inputs,id,owners))ids.emplace_back(i,id);
        }
        if(!ids.empty()){
            if(!compact_.seal() || !compact_.record_all(cb))fatal(compact_.error());
            for(auto [i,id]:ids){
                auto o=compact_.output(id);native_[i]=o;outputs_[i]={o.buffer,o.commands_offset,o.count_offset,o.max_draws};
            }
        }
        if(depth_stage::variant.prepare && !depth_stage::variant.prepare(cb,native_,outputs_))fatal("variant prepare");
        for(auto o:outputs_)applied_+=o.buffer!=VK_NULL_HANDLE;
    }
public:
    void opening(VkCommandBuffer cb,uint64_t frame){
        if(poll_==UINT64_MAX || frame-poll_>=60){
            armed_=access("stage.arm",F_OK)==0;poll_=frame;
        }
        const bool due=armed_ && seq_<limit_ && !pending_ && !active_ && frame>=next_;
        eligible_=due?cb:VK_NULL_HANDLE;
        tape::set_hook_timing(false);
        tape::set_tracking(due && b_arm());
        open_ns_=due?thread_ns():0;
    }
    bool recording(VkCommandBuffer cb) const {return active_==cb && collecting_;}
    bool begin(VkContext& ctx,VkCommandBuffer cb,uint64_t frame,const VkRenderPassBeginInfo& bi){
        if(first_target_frame_==frame)return false;
        first_target_frame_=frame;
        if(eligible_!=cb || !bi.pClearValues || bi.pNext || bi.clearValueCount!=1)return false;
        eligible_={};active_=cb;candidate_=b_arm();ctx_=&ctx;frame_=frame;next_=frame+every_;
        clear_=bi.pClearValues[0];begin_=bi;begin_.pClearValues=&clear_;
        draws_=counted_=groups_=merged_=raw_=applied_=0;storage_=false;fallback_=nullptr;
        query(ctx);
        vkCmdResetQueryPool(cb,queries_,0,2);
        vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_TOP_OF_PIPE_BIT,queries_,0);
        begin_ns_=thread_ns();prefix_=begin_ns_-open_ns_;
        if(candidate_){
            if(!tape::start(cb) || !tape::defer_forward(cb,true,[this](auto c){real_begin(c);}))fatal("cannot defer selected command buffer");
            collecting_=true;
        }else real_begin(cb);
        return true;
    }
    void draw(VkCommandBuffer cb,bool counted,bool storage){
        if(cb==active_){++draws_;counted_+=counted;storage_|=storage;}
    }
    bool end(VkCommandBuffer cb){
        if(cb!=active_)return false;
        if(candidate_){
            collecting_=false;tape::stop();
            const auto& s=tape::stats();groups_=s.groups;merged_=s.merged_calls;raw_=s.draws;
            if(s.deferred_flushed){fallback_=s.deferred_reason;}
            else if(!s.replayable || !s.no_shader_writes || storage_){
                fallback_=s.rejection?s.rejection:"side effects";
                real_begin(cb);if(!tape::replay_original_once(cb))fatal("original replay");
            }else{
                build(cb);real_begin(cb);
                if(!(depth_stage::variant.emit?depth_stage::variant.emit(cb,outputs_):tape::replay(cb,&outputs_)))fatal("candidate replay");
            }
            tape::set_tracking(false);
        }
        vkCmdEndRenderPass(cb);
        elapsed_=thread_ns()-begin_ns_;
        vkCmdWriteTimestamp(cb,VK_PIPELINE_STAGE_BOTTOM_OF_PIPE_BIT,queries_,1);
        pending_=cb;active_={};++seq_;
        return true;
    }
    void retire(VkCommandBuffer cb,VkResult fence){
        if(!pending_ || cb!=pending_)return;
        if(fence!=VK_SUCCESS)fatal("selected command buffer failed submit/fence");
        uint64_t ts[2]{};
        if(vkGetQueryPoolResults(ctx_->device,queries_,0,2,sizeof(ts),ts,sizeof(uint64_t),VK_QUERY_RESULT_64_BIT)!=VK_SUCCESS)fatal("fence retired without query");
        const uint64_t mask=bits_==64?UINT64_MAX:(uint64_t(1)<<bits_)-1;
        const double gpu=double((ts[1]-ts[0])&mask)*ctx_->props.limits.timestampPeriod/1000.;
        fprintf(stderr,"LIVE_AB seq=%llu block=%llu step=%u frame=%llu arm=%c warmup=%d valid=%d draws=%zu counted=%zu tape_draws=%zu groups=%zu applied=%zu potential_merged=%zu thread_us=%.3f gpu_us=%.3f cb_prefix_upper_us=%.3f fallback=%s\n",
                (unsigned long long)seq_,(unsigned long long)((seq_-1)/4),unsigned((seq_-1)%4),(unsigned long long)frame_,
                candidate_?'B':'A',int(seq_<=warm_),int(!fallback_ && !storage_),draws_,counted_,raw_,groups_,applied_,merged_,
                elapsed_/1000.,gpu,prefix_/1000.,fallback_?fallback_:"none");
        if(candidate_ && depth_stage::variant.retire)depth_stage::variant.retire();
        pending_={};
        if(seq_>=limit_){vkDestroyQueryPool(ctx_->device,queries_,nullptr);queries_={};}
    }
};
inline Live& controller(){static Live* state=new Live;return *state;}
inline bool recording(VkCommandBuffer cb){return controller().recording(cb);}
} // namespace nvn::live_stage
