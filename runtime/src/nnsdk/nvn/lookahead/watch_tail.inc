namespace ahead {
using namespace nnsdk::watch;
namespace {
const uint8_t* ro_heap=nullptr;
uintptr_t active_begin{},active_end{};
bool good(const Ticket& t){
    if(!t.stamp || !complete_alias_map || block_virtual_io || block_map_epoch!=t.map || block_clock==UINT64_MAX) return false;
    for(unsigned i=t.first;i<=t.last;++i)
        if(block_time[i]>t.stamp || block_pending[i])return false;
    return true;
}
}
void open_reader(int fd,size_t len){
    auto p=mmap(nullptr,len,PROT_READ,MAP_SHARED | MAP_NORESERVE,fd,0);
    if(p!=MAP_FAILED)ro_heap=static_cast<const uint8_t*>(p);
}
void resize_reader(uintptr_t base,size_t len){
    Lock lock;active_begin=base;active_end=base+len;
    block_map_epoch=block_event();
}
bool project(uintptr_t a,size_t n,Source& s){
    if(!n || n>UINTPTR_MAX-a)return false;
    Lock lock;
    if(!ro_heap || !g_enabled || !g_handler || !complete_alias_map || !block_pending || !active_end)return false;
    if(s.topology==block_map_epoch && s.address==a && s.size==n)return !s.aliases.empty();
    s.topology=block_map_epoch;s.address=a;s.size=n;s.aliases.clear();s.ticket={};
    const uintptr_t pg=a&~(kPage-1);auto h=heap_page(pg);
    if(h<0)return false;
    uintptr_t physical=heap_address(h)+(a-pg);
    if(physical<active_begin || physical>=active_end || n>active_end-physical)return false;
    const size_t pages=(a-pg+n+kPage-1)/kPage;
    // At most eight virtual pools. A coarse span per pool can only exclude extra candidates.
    Range aliases[kMaxVirtual]{};
    for(size_t i=0;i<pages;++i){
        const auto h1=heap_page(pg+i*kPage);
        if(h1!=h+int64_t(i))return false;
        if(!(g_state[h1].load(std::memory_order_relaxed)&kAliased))continue;
        const auto it=g_aliases->find(h1);
        if(it==g_aliases->end())return false;
        for(uintptr_t p:it->second){
            if(heap_page(p)!=h1)continue;
            auto count=g_virtual_count.load(std::memory_order_relaxed);
            int v=0;
            for(;v<count;++v)if(p>=g_virtual[v].base && p-g_virtual[v].base<g_virtual[v].size)break;
            if(v==count)return false;
            auto& range=aliases[v];
            range.start=range.start?std::min(range.start,p):p;range.end=std::max(range.end,p+kPage);
        }
    }
    s.physical=physical;s.aliases.push_back({physical,physical+n});
    for(const auto& range:aliases)if(range.end)s.aliases.push_back(range);
    return true;
}
bool valid(const Ticket& t){Lock lock;return good(t);}
const uint8_t* close_pages(Source& s){
    {
        Lock lock;
        if(s.topology!=block_map_epoch || s.aliases.empty() || !complete_alias_map || block_virtual_io)return nullptr;
        if(!block_time)block_time=table<uint64_t>((g_size/kPage+63)/64);
        if(!block_time)return nullptr;
        if(good(s.ticket))return ro_heap+(s.physical-g_map);
    }
    thread_local std::vector<uint64_t> keys;
    collect(s.address,s.size,keys,nullptr);
    Lock lock;
    if(s.topology!=block_map_epoch || !complete_alias_map || block_virtual_io)return nullptr;
    const size_t first=(s.physical-g_map)/kPage,last=(s.physical+s.size-1-g_map)/kPage;
    for(size_t h=first;h<=last;++h){
        auto state=g_state[h].load(std::memory_order_relaxed);
        if((state&(kWatched|kOpen|kRetired))!=kWatched || block_busy(h))return nullptr;
    }
    s.ticket={block_map_epoch,block_clock,uint32_t(first/64),uint32_t(last/64)};
    return ro_heap+(s.physical-g_map);
}
}

