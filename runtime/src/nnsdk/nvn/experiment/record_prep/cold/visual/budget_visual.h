#pragma once
#include "scope.h"
#include <algorithm>
#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <cstring>
namespace cold_first {
inline bool flag(const char* key){const char* v=std::getenv(key);return v && !std::strcmp(v,"1");}
inline bool budget_on(){static const bool b=flag("ELGADO_FIRST_BUDGET") || visual_test::enabled();return b;}
inline bool observe(){static const bool b=flag("ELGADO_FIRST_OBSERVE");return b;}
inline bool measure(){return budget_on() || observe();}
inline std::atomic<unsigned long long> shaders_fg{},shaders_bg{},shader_hits{},shader_errors{},pipes{},pipe_errors{},shader_fg_us{},shader_bg_us{},pso_us{},joins_us{},synchronous_us{},deferred{};
inline void progress(uint64_t fr){
    if(fr%30==0)fprintf(stderr,"COLD_PROGRESS frame=%llu shaders_fg=%llu shaders_bg=%llu cache_hits=%llu shader_errors=%llu graphics_pipelines=%llu pipeline_errors=%llu shader_fg_us=%llu shader_bg_us=%llu pipeline_first_us=%llu required_join_us=%llu sync_compile_us=%llu deferrals=%llu\n",
       (unsigned long long)fr,shaders_fg.load(),shaders_bg.load(),shader_hits.load(),shader_errors.load(),pipes.load(),pipe_errors.load(),
       shader_fg_us.load(),shader_bg_us.load(),pso_us.load(),joins_us.load(),synchronous_us.load(),deferred.load());
}
inline bool pretranslate(){static const bool b=flag("ELGADO_CREATE_GRAPHICS");return b;}
inline bool certify(){static const bool b=flag("ELGADO_CERTIFY_GRAPHICS");return b;}
inline constexpr const char* created_names[]{"registered","before_ready","busy","control_unreadable","no_graphics_snapshot","already_cached_or_cache_unavailable","uncertified","queue_full","already_pending","queued","worker_cached","worker_failed","demand_cache_hit_after_worker","demand_cache_hit","demand_translated"};
inline std::atomic<unsigned> counts[sizeof(created_names)/sizeof(*created_names)]{};
inline std::atomic<bool> dirty{};
inline void created_event(const char* name,unsigned long long a,unsigned long long b){
    for(unsigned i=0;i<sizeof(created_names)/sizeof(*created_names);++i)if(!strcmp(name,created_names[i])){
        counts[i].fetch_add(1,std::memory_order_relaxed);dirty.store(true,std::memory_order_release);break;
    }
    static const bool trace=flag("ELGADO_CREATE_TRACE");
    if(trace)fprintf(stderr,"COLD_CREATE event=%s a=%016llx b=%016llx\n",name,a,b);
}
inline void created_report(uint64_t fr){
    if(!dirty.exchange(false,std::memory_order_acq_rel))return;
    char line[1024];size_t n=snprintf(line,sizeof(line),"COLD_GRAPHICS frame=%llu",(unsigned long long)fr);
    for(unsigned i=0;i<sizeof(created_names)/sizeof(*created_names);++i)
        n+=snprintf(line+n,sizeof(line)-n," %s=%u",created_names[i],counts[i].exchange(0,std::memory_order_relaxed));
    fprintf(stderr,"%s\n",line);
}
using Clock=std::chrono::steady_clock;
template<class Timer=Clock> struct Frame {
    using Ns=std::chrono::nanoseconds;
    static constexpr Ns cap{6000000};
    Ns used{},optional{},required{},sync{};
    unsigned opt[2]{},late[2]{},ready[2]{},must[2]{};
    template<class Probe,class Timed> bool bounded(unsigned k,Probe probe,Timed wait){
        if(probe()){++ready[k];return true;}
        const auto left=cap-std::min(cap,used);
        if(left.count()==0){++late[k];return false;}
        ++opt[k];auto start=Timer::now();
        bool ok=wait(start+left);
        auto cost=std::chrono::duration_cast<Ns>(Timer::now()-start);
        used+=cost;optional+=cost;if(!ok)++late[k];return ok;
    }
    template<class F> void mandatory(unsigned k,F operation){
        ++must[k];auto t=Timer::now();operation();
        auto cost=std::chrono::duration_cast<Ns>(Timer::now()-t);used+=cost;required+=cost;
    }
    template<class F> void synchronous(F operation){
        auto t=Timer::now();operation();
        auto cost=std::chrono::duration_cast<Ns>(Timer::now()-t);used+=cost;sync+=cost;
    }
    void finish(uint64_t fr){
        if(!(used.count()||opt[0]||opt[1]||late[0]||late[1]||ready[0]||ready[1]||must[0]||must[1]))return;
        fprintf(stderr,"COLD_FIRST frame=%llu optional_us=%.1f required_us=%.1f sync_us=%.1f exhausted=%d shader_opt=%u shader_ready=%u shader_defer=%u shader_required=%u pipe_opt=%u pipe_ready=%u pipe_defer=%u pipe_required=%u\n",
            (unsigned long long)fr,optional.count()/1000.,required.count()/1000.,sync.count()/1000.,int(used>=cap),opt[0],ready[0],late[0],must[0],opt[1],ready[1],late[1],must[1]);
        *this={};
    }
};
// Used under the same executor lock as next_frame(). No worker updates this ledger.
inline Frame<> frame;
}
namespace nvn { struct ProgramStage; bool cold_shadow_stage_ready(ProgramStage&); }
