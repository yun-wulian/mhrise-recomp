#pragma once
#include <array>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <ctime>
#include <unistd.h>
namespace nnsdk::watch { bool experiment_complete(); }
namespace next_test {
inline int initial_mask(){const char* v=std::getenv("NVN_TEST_MASK");return v?std::atoi(v):0;}
inline int arm=initial_mask(),alternative=0,against=0,frames=0,phase=0;
inline bool active=false,verification=false,forced=false,finished=false;
inline uint64_t cpu=0,calls=0,dispatch=0,runs=0,hit=0,tex_tests=0,vtx_tests=0,bad=0;
inline uint64_t critical=0,worker=0,wait=0,batches=0,moved=0,sdraw_ns=0,sdraw_count=0,stream_hits=0,view_hits=0;
inline uint64_t f0=0,p0=0,proc0=0,wall0=0,g0=0;
inline bool enabled(int bit){return (arm&bit)!=0;}
inline uint64_t ns(clockid_t clock){timespec t{};clock_gettime(clock,&t);return uint64_t(t.tv_sec)*1000000000+t.tv_nsec;}
struct Samples {uint64_t cpu=0,draw=0,dispatch=0,submit=0,hit=0,textures=0,vertices=0,gpu=0,gn=0,n=0,critical=0,worker=0,wait=0,batches=0,moved=0,sdraw_ns=0,sdraw_count=0,stream_hits=0,view_hits=0;};
inline Samples sample;
struct RecorderDetail{uint64_t commands{},record{},full{},drain{},drains{};};
inline RecorderDetail detail;
inline void frame(uint64_t fr,uint64_t fault,uint64_t protect,uint64_t gpu_serial,int64_t gpu_ns){
    constexpr int warm=4,count=16,steps=4;
    if(!active && !finished && fr%20==0){
        if(FILE* f=fopen("next.arm","r")){int verify=0,force=0;
          if(fscanf(f,"%d%d%d%d",&against,&alternative,&verify,&force)!=4)abort();
          fclose(f);unlink("next.arm");active=true;verification=verify;forced=force;frames=phase=0;arm=against;
          fprintf(stderr,"NEXT_BEGIN frame=%llu A=%d B=%d verify=%d force=%d\n",(unsigned long long)fr,against,alternative,verify,force);
        }
    }else if(active){
        if(frames+1==warm){f0=fault;p0=protect;proc0=ns(CLOCK_PROCESS_CPUTIME_ID);wall0=ns(CLOCK_MONOTONIC);}
        if(frames>=warm){
            sample.n++;sample.cpu+=cpu;sample.draw+=calls;sample.dispatch+=dispatch;sample.submit+=runs;
            sample.hit+=hit;sample.textures+=tex_tests;sample.vertices+=vtx_tests;
            sample.critical+=critical;sample.worker+=worker;sample.wait+=wait;sample.batches+=batches;sample.moved+=moved;
            sample.sdraw_ns+=sdraw_ns;sample.sdraw_count+=sdraw_count;sample.stream_hits+=stream_hits;sample.view_hits+=view_hits;
            if(g0!=gpu_serial&&gpu_ns>0){sample.gpu+=gpu_ns;sample.gn++;}
        }
        if(++frames==warm+count){
            fprintf(stderr,"NEXT block=%d step=%d arm=%d n=%llu cpu_ms=%.6f process_ms=%.6f wall_ms=%.6f gpu_ms=%.6f gpu_n=%llu draws=%.2f dispatch=%.2f submits=%.2f hit=%.2f tex_tests=%.2f vb_tests=%.2f faults=%llu protects=%llu errors=%llu",phase/steps,phase%steps,arm,(unsigned long long)sample.n,
                sample.cpu/(1e6*sample.n),(ns(CLOCK_PROCESS_CPUTIME_ID)-proc0)/(1e6*sample.n),(ns(CLOCK_MONOTONIC)-wall0)/(1e6*sample.n),
                sample.gn?sample.gpu/(1e6*sample.gn):-1.,(unsigned long long)sample.gn,sample.draw/double(sample.n),sample.dispatch/double(sample.n),sample.submit/double(sample.n),sample.hit/double(sample.n),sample.textures/double(sample.n),sample.vertices/double(sample.n),(unsigned long long)(fault-f0),(unsigned long long)(protect-p0),(unsigned long long)bad);
            fprintf(stderr," commands=%.2f record_ms=%.6f full_ms=%.6f drain_ms=%.6f drains=%.2f",
                detail.commands/double(sample.n),detail.record/(1e6*sample.n),detail.full/(1e6*sample.n),detail.drain/(1e6*sample.n),detail.drains/double(sample.n));
            detail={};
            fprintf(stderr," critical_ms=%.6f worker_ms=%.6f wait_ms=%.6f sum_cpu_ms=%.6f batches=%.2f moved=%.2f draw_us=%.3f vertex_hits=%.2f view_hits=%.2f\n",
                sample.critical/(1e6*sample.n),sample.worker/(1e6*sample.n),sample.wait/(1e6*sample.n),(sample.cpu+sample.worker)/(1e6*sample.n),
                sample.batches/double(sample.n),sample.moved/double(sample.n),sample.sdraw_count?sample.sdraw_ns/(1000.*sample.sdraw_count):0.,
                sample.stream_hits/double(sample.n),sample.view_hits/double(sample.n));
            ++phase;sample={};frames=0;
            if(phase==steps*12){active=false;arm=0;verification=false;fprintf(stderr,"NEXT_DONE errors=%llu\n",(unsigned long long)bad);fflush(stderr);}
            else{const int k=phase%4;arm=forced?alternative:((k==1||k==2)^bool((phase/4)&1))?alternative:against;}
        }
    }
    g0=gpu_serial;cpu=calls=dispatch=runs=hit=tex_tests=vtx_tests=0;
    critical=worker=wait=batches=moved=sdraw_ns=sdraw_count=stream_hits=view_hits=0;
}
}
