#pragma once
#include <asm/unistd.h>
#include <linux/perf_event.h>
#include <sys/ioctl.h>
#include <sys/syscall.h>
#include <unistd.h>
#include <time.h>
#include <cstdio>
#include <cstdint>
#include <array>
#include <cerrno>
namespace acount {
inline uint64_t clock(clockid_t id){timespec ts{};clock_gettime(id,&ts);return uint64_t(ts.tv_sec)*1000000000+ts.tv_nsec;}
struct Hardware{uint64_t cycles{},enabled{},running{};};
struct Counter {
    int fd=-1;
    Counter(){
        perf_event_attr a{};a.type=PERF_TYPE_HARDWARE;a.size=sizeof(a);a.config=PERF_COUNT_HW_CPU_CYCLES;
        a.exclude_kernel=1;a.exclude_hv=1;a.read_format=PERF_FORMAT_TOTAL_TIME_ENABLED|PERF_FORMAT_TOTAL_TIME_RUNNING;
        fd=int(syscall(__NR_perf_event_open,&a,0,-1,-1,PERF_FLAG_FD_CLOEXEC));
        if(fd<0)fprintf(stderr,"LOOK_PMU errno=%d\n",errno);
    }
    ~Counter(){if(fd>=0)::close(fd);}
    Hardware sample()const{Hardware v{};if(fd>=0 && read(fd,&v,sizeof(v))!=sizeof(v))return {};return v;}
};
inline Hardware pmu(){thread_local Counter c;return c.sample();}
struct Work{
    uint64_t cpu{},wall{},cycles{},enabled{},running{};
    Work& operator+=(const Work& o){cpu+=o.cpu;wall+=o.wall;cycles+=o.cycles;enabled+=o.enabled;running+=o.running;return *this;}
};
struct Start{
    Hardware h=pmu();uint64_t c=clock(CLOCK_THREAD_CPUTIME_ID),w=clock(CLOCK_MONOTONIC);
    Work stop()const{auto now=pmu();return {clock(CLOCK_THREAD_CPUTIME_ID)-c,clock(CLOCK_MONOTONIC)-w,now.cycles-h.cycles,now.enabled-h.enabled,now.running-h.running};}
};
}

