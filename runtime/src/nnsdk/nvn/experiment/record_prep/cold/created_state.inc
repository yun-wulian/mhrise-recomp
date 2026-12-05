#include <fcntl.h>
#include <unistd.h>
#include <atomic>
#include <set>
#include <mutex>
namespace created_test {
using Id=std::pair<uint64_t,uint64_t>;
std::mutex mu;
std::set<Id> seen,certified,issued,completed;
std::atomic<bool> translation_ready{false};
inline void event(const char* name,Id id){cold_first::created_event(name,id.first,id.second);}
bool allowed(Id key){
    static std::once_flag init;
    std::call_once(init,[]{
        FILE* f=fopen("create-graphics.keys","r");
        if(!f){fprintf(stderr,"COLD_CREATE no_certificates\n");return;}
        unsigned long long a,b;
        while(certified.size()<8192 && fscanf(f,"%llx %llx",&a,&b)==2)certified.emplace(a,b);
        fclose(f);fprintf(stderr,"COLD_CREATE certificates=%zu\n",certified.size());
    });
    return certified.contains(key);
}
void observe_module(Id key,bool hit){
    translation_ready.store(true,std::memory_order_release);
    std::lock_guard lock(mu);
    if(cold_first::certify() && seen.size()<8192 && seen.insert(key).second){
        auto* f=fopen("observed-graphics.keys","a");if(!f)abort();
        if(fprintf(f,"%016llx %016llx\n",(unsigned long long)key.first,(unsigned long long)key.second)<0 || fclose(f))abort();
    }
    if(issued.erase(key)){
        const bool done=completed.erase(key)>0;
        event(hit?(done?"demand_cache_hit_after_worker":"demand_cache_hit"):"demand_translated",key);
    }
}
bool read_exact(void* output,uintptr_t src,size_t len){
    if(!src||len>UINTPTR_MAX-src)return false;
    if(src>INT64_MAX)return false;
    static const int fd=open("/proc/self/mem",O_RDONLY|O_CLOEXEC);
    return fd>=0 && pread64(fd,output,len,off64_t(src))==ssize_t(len);
}
}
