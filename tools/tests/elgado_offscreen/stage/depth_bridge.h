#pragma once
#include "depth_ab.h"
#include "../tape/tape.h"
#include "../compact/compact.h"
#include <cstdlib>
#include <memory>
#include <span>
#include <unistd.h>

namespace nvn::depth_stage {

// Optional variant integration. Assign hooks before the selected pass. All
// Vulkan handles returned by compact::Pass remain alive until retire().
struct VariantHooks {
    // Return true to compact the group. Set owners for a variant requiring an owner map.
    bool (*group)(size_t index,const tape::Group&,bool& owners) = nullptr;
    bool (*prepare)(VkCommandBuffer,const std::vector<compact::Output>&,std::vector<tape::BatchOutput>&) = nullptr;
    bool (*emit)(VkCommandBuffer,const std::vector<tape::BatchOutput>&) = nullptr;
    void (*retire)() = nullptr;
};
inline VariantHooks variant;
inline long setting(const char* name,long fallback) {
    const char* s=std::getenv(name);if(!s||!*s)return fallback;
    char* end=nullptr;long n=std::strtol(s,&end,10);return end && !*end?n:fallback;
}
template<class Group> bool needs_variant(const Group& g){
    if constexpr(requires{g.varies_ubo;})return g.varies_ubo;
    return false;
}
template<class Compact> bool add_group(Compact& p,std::span<const compact::Input> v,uint32_t& id,bool owners) {
    if constexpr(requires{p.add(v,id,true);})return p.add(v,id,owners);
    return !owners && p.add(v,id);
}
template<class T> uint64_t prefix_cost(const T& s){
    if constexpr(requires{s.prefix_hook_cpu_ns;})return s.prefix_hook_cpu_ns;
    return 0;
}

class Controller {
    DepthAB pair_;
    std::unique_ptr<compact::Pass> compact_;
    std::vector<tape::BatchOutput> outputs_;
    std::vector<compact::Output> native_outputs_;
    uint64_t seen_frame_=~uint64_t{}, next_frame_=0, chosen_ordinal_=0, visits_=0, passes_=0, attempted_=0, accepted_=0;
    uint64_t prior_frame_count_=0,capture_gate_ns_=0,epoch_frame_=0;
    uint64_t arm_check_=~uint64_t{},cmd_start_=0;
    VkCommandBuffer game_cmd_{};
    bool armed_=false;
    uint32_t width_=uint32_t(std::max(1L,setting("DEPTH_AB_WIDTH",1280)));
    uint32_t height_=uint32_t(std::max(1L,setting("DEPTH_AB_HEIGHT",720)));
    uint32_t min_draws_=uint32_t(std::max(1L,setting("DEPTH_AB_MIN_DRAWS",32)));
    uint64_t period_=uint64_t(std::max(1L,setting("DEPTH_AB_EVERY",60)));
    uint64_t limit_=uint64_t(std::max(1L,setting("DEPTH_AB_PAIRS",16)));
    long explicit_ordinal_=setting("DEPTH_AB_PASS",-1);
    bool variant_used_=false,discard_compact_=false;
    bool build(VkContext& ctx,VkCommandBuffer cmd) {
        const auto& groups=tape::groups();
        outputs_.assign(groups.size(),{});native_outputs_.assign(groups.size(),{});
        std::vector<std::pair<size_t,uint32_t>> added;
        bool started=false;
        for(size_t i=0;i<groups.size();++i){
            const auto& group=groups[i];bool owners=false;
            if(variant.group){if(!variant.group(i,group,owners))continue;}
            else if(needs_variant(group))continue;
            std::vector<compact::Input> inputs;
            inputs.reserve(group.inputs.size());
            for(const auto& in:group.inputs){
                auto a=tape::resolve_buffer(in.args), c=tape::resolve_buffer(in.count);
                if(!a.handle || !c.handle){inputs.clear();break;}
                inputs.push_back({{a.handle,a.size,a.usage},in.args_offset,{c.handle,c.size,c.usage},in.count_offset,in.max_draws,in.stride});
            }
            if(inputs.empty())continue;
            if(!started){
                if(compact_){
                    if(!compact_->reset()){discard_compact_=true;return false;}
                }else{
                    compact_=std::make_unique<compact::Pass>();
                    if(!compact_->init(ctx)){discard_compact_=true;return false;}
                }
                started=true;
            }
            uint32_t id=0;
            if(add_group(*compact_,inputs,id,owners))added.emplace_back(i,id);
        }
        if(!added.empty()){
            if(!compact_->seal()||!compact_->record_all(cmd)){
                discard_compact_=true;fprintf(stderr,"DEPTH_AB compact failed: %s\n",compact_->error());return false;
            }
            for(auto [i,id]:added){
                auto out=compact_->output(id);native_outputs_[i]=out;
                outputs_[i]={out.buffer,out.commands_offset,out.count_offset,out.max_draws};
            }
        }
        if(variant.prepare){variant_used_=true;if(!variant.prepare(cmd,native_outputs_,outputs_))return false;}
        return true;
    }
    void rejected(){
        if(explicit_ordinal_<0)++chosen_ordinal_;
        next_frame_=epoch_frame_+1;
    }
public:
    bool recording(VkCommandBuffer cb) const{return pair_.recording(cb);}
    void opening(VkCommandBuffer cb,uint64_t frame){
        if(arm_check_==~uint64_t{}||frame-arm_check_>=60){
            const bool armed=access("stage.arm",F_OK)==0;
            if(armed!=armed_){
                fprintf(stderr,"DEPTH_AB_ARM enabled=%d frame=%" PRIu64 "\n",int(armed),frame);
                armed_=armed;
                if(armed){seen_frame_=~uint64_t{};chosen_ordinal_=visits_=accepted_=attempted_=passes_=next_frame_=0;}
                else if(!pair_.busy())compact_.reset();
            }
            arm_check_=frame;
        }
        const bool track=armed_ && accepted_<limit_ && frame>=next_frame_ && !pair_.busy();
        tape::set_tracking(track);
        game_cmd_=track?cb:VK_NULL_HANDLE;
        cmd_start_=track?thread_ns():0;
    }
    bool enabled() const{return armed_ && accepted_<limit_;}
    bool select(VkCommandBuffer cb,uint64_t frame,VkExtent2D extent) {
        if(frame!=seen_frame_){
            prior_frame_count_=visits_;visits_=0;seen_frame_=frame;
            if(prior_frame_count_&&explicit_ordinal_<0)chosen_ordinal_%=prior_frame_count_;
        }
        if(extent.width!=width_||extent.height!=height_)return false;
        const auto ordinal=visits_++;
        return cb==game_cmd_ && !pair_.busy() && accepted_<limit_ && frame>=next_frame_ &&
               ordinal==(explicit_ordinal_<0?chosen_ordinal_:uint64_t(explicit_ordinal_));
    }
    void before(VkContext& ctx,VkCommandBuffer cb,Pass p,uint64_t gate_start){
        p.ordinal=visits_-1;epoch_frame_=p.frame;passes_++;
        capture_gate_ns_=thread_ns()-gate_start;
        if(!pair_.before(ctx,cb,p))rejected();else ++attempted_;
    }
    void start(VkCommandBuffer cb){if(recording(cb))tape::start(cb);}
    void stop(VkCommandBuffer cb){if(recording(cb))tape::stop();}
    bool finish(VkContext& ctx,VkCommandBuffer cb){
        if(!recording(cb))return false;
        auto t=thread_ns();const auto& s=tape::stats();
        if(!s.replayable || !s.no_shader_writes || s.draws<min_draws_){
            pair_.reject(cb,s.rejection?s.rejection:s.draws<min_draws_?"too few draws":"shader side effects");
            rejected();return false;
        }
        auto now=thread_ns();
        Overhead timing{capture_gate_ns_+(now-t),s.classify_cpu_ns,s.hook_cpu_ns,prefix_cost(s),
                        s.capture_cpu_ns,now-cmd_start_};
        const auto before=accepted_;
        const auto changed=pair_.after(cb,s.draws,s.groups,timing,
            [](auto c){tape::seed(c);return true;},[&](auto c){return build(ctx,c);},
            [&](auto c,bool candidate){return !candidate?tape::replay(c):
                variant.emit?variant.emit(c,outputs_):tape::replay(c,&outputs_);});
        if(changed)tape::restore_end_state(cb);
        if(pair_.valid_sample()){++accepted_;next_frame_=seen_frame_+period_;}else rejected();
        size_t used=0;for(auto x:outputs_)used+=x.buffer!=VK_NULL_HANDLE;
        fprintf(stderr,"DEPTH_AB_TAPE frame=%" PRIu64 " ordinal=%" PRIu64 " sample=%" PRIu64
                " recorded=%d candidates_seen=%" PRIu64 " attempts=%" PRIu64 " draws=%zu counted=%zu eligible=%zu groups=%zu applied=%zu "
                "merged_calls=%zu offset_only=%zu capture_thread_us=%.3f classify_thread_us=%.3f\n",
                seen_frame_,visits_-1,before+1,int(pair_.valid_sample()),passes_,attempted_,s.draws,s.counted,s.eligible,
                s.groups,used,s.merged_calls,s.offset_only_pairs,s.capture_cpu_ns/1000.,s.classify_cpu_ns/1000.);
        return changed;
    }
    void retire(VkCommandBuffer cb,VkResult fence,bool submit_failed=false){
        if(!pair_.pending(cb))return;
        pair_.complete(cb,fence,submit_failed);
        if(pair_.pending(cb))return;
        if(variant_used_&&variant.retire)variant.retire();
        if(discard_compact_||!armed_||accepted_>=limit_||fence!=VK_SUCCESS)compact_.reset();
        variant_used_=discard_compact_=false;outputs_.clear();native_outputs_.clear();
    }
};
inline Controller& controller(){static Controller c;return c;}
} // namespace nvn::depth_stage
