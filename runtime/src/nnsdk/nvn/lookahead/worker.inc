namespace forecast {
using ahead::Source;using acount::Work;
struct Job {
    Key key;
    Source source;
    Source local_source;
    ahead::Ticket memo;
    uint64_t memo_value{};
    std::atomic<uint64_t> ready{},demanded{};
    uint64_t value{},last_seen{},scheduled{};
    explicit Job(Key k):key(k){}
};
struct Tallies {
    uint64_t prior{},member{},hazard{},unmapped{},started{},finished{},late{},canceled{},stale{},invalid{},tested{},mismatch{};
    uint64_t calls[4]{},hits[4]{},reused[4]{};
};
struct Worker{
    std::unordered_map<Key,Job,KeyHash> store;
    std::vector<Job*> demand,order;
    std::array<std::vector<std::pair<uint64_t,Job*>>,128> due;
    uint64_t frame_id{};
    uint64_t epoch{},topology{};
    bool prefetch{},verify{},launched{};
    unsigned mode{};
    Plan plan;
    const std::vector<const CommandList*>* lists{};
    std::thread thread;
    std::condition_variable cv;
    std::mutex mutex;
    bool wake{},complete{},quit{};
    std::atomic<bool> cancel{};
    Tallies wt{},ft{};
    Work work{},planning{};
    ~Worker(){if(thread.joinable()){{std::lock_guard l(mutex);quit=true;}cv.notify_one();thread.join();}}
    void loop(){
        pthread_setname_np(pthread_self(),"NvnResource");
        std::unique_lock lock(mutex);
        for(;;){
            cv.wait(lock,[&]{return wake||quit;});if(quit)return;wake=false;lock.unlock();
            acount::Start clock;
            {
                std::shared_lock stable(ahead::publication,std::try_to_lock);
                if(stable.owns_lock() && topology==ahead::publication_epoch.load(std::memory_order_acquire)){
                    if(verify && plan.use_summary){
                        Plan reference=plan;reference.use_summary=false;reference.scan(*lists);
                        plan.scan(*lists);
                        if(reference.danger.v!=plan.danger.v || reference.vertices.v!=plan.vertices.v ||
                           reference.indices.v!=plan.indices.v || reference.texture_serials!=plan.texture_serials)++wt.mismatch;
                    }else plan.scan(*lists);
                }else cancel.store(true,std::memory_order_relaxed);
            }
            planning=clock.stop();
            wt.prior=order.size();
            for(Job* j:order){
                if(cancel.load(std::memory_order_relaxed))break;
                if(topology!=ahead::publication_epoch.load(std::memory_order_acquire))break;
                if(j->demanded.load(std::memory_order_relaxed)==epoch){++wt.canceled;continue;}
                if(!plan.includes(j->key)){++wt.late;continue;}++wt.member;
                std::shared_lock stable(ahead::publication,std::try_to_lock);
                if(!stable.owns_lock() || topology!=ahead::publication_epoch.load(std::memory_order_acquire))break;
                if(!ahead::project(j->key.address,j->key.size,j->source)){++wt.unmapped;continue;}
                bool overlap=false;
                for(auto range:j->source.aliases)if(plan.danger.intersects(range)){overlap=true;break;}
                if(overlap){++wt.hazard;continue;}
                if(mode&8)continue;
                auto p=ahead::close_pages(j->source);
                if(!p){++wt.unmapped;continue;}
                ++wt.started;
                const bool tex=j->key.kind==texture;
                if(j->key.kind==full_texture)j->value=full_hash(p,j->key.size);
                else j->value=tex?texture_digest(p,j->key.size,prefetch):vertex_digest(p,j->key.size,prefetch);
                if(!ahead::valid(j->source.ticket)){++wt.invalid;continue;}
                ++wt.finished;j->ready.store(epoch,std::memory_order_release);
            }
            work=clock.stop();
            lock.lock();complete=true;cv.notify_one();
        }
    }
    void reset(unsigned bits,bool audit,uint64_t frame=0){
        frame_id=frame;
        ++epoch;mode=bits;verify=audit;launched=false;work={};planning={};ft={};wt={};plan.compact=plan.original=0;
        plan.use_summary=bool(bits&64);ahead_lists::enabled.store(plan.use_summary,std::memory_order_relaxed);
        if(!mode)return;
        if(store.size()>16384){demand.clear();order.clear();for(auto& slot:due)slot.clear();store.clear();}
        order.swap(demand);demand.clear();plan.reset();prefetch=prefetch_hashes();
        if(mode&256){
            auto& slot=due[frame%due.size()];
            for(auto [when,job]:slot)if(when==frame && job->scheduled==when)order.push_back(job);
            slot.clear();
        }
        topology=ahead::publication_epoch.load(std::memory_order_acquire);
        if(mode&32){order.clear();return;}
        if(mode&16){
            std::erase_if(order,[](const Job* job){return job->memo.stamp && ahead::valid(job->memo);});
            if(order.size()<8)order.clear();
        }
    }
    void start(const std::vector<const CommandList*>& ls){
        if(!mode || order.empty())return;
        lists=&ls;cancel.store(false,std::memory_order_relaxed);
        if(!thread.joinable())thread=std::thread(&Worker::loop,this);
        {std::lock_guard lock(mutex);complete=false;wake=true;launched=true;}
        cv.notify_one();
    }
    bool use(Key k,uint64_t& value,uint64_t next=0){
        const bool full=k.kind==full_texture;
        if(!(mode&(full?256:k.kind==texture?1:2)) || k.size<1024 || k.size>32u*1024*1024)return false;
        if((mode&128) && k.size<(k.kind==texture?131072u:32768u))return false;
        ++ft.calls[k.kind];
        auto [it,inserted]=store.try_emplace(k,k);auto& j=it->second;
        if(full){if(j.scheduled!=next){j.scheduled=next;due[next%due.size()].push_back({next,&j});}}
        else if(j.last_seen!=epoch){j.last_seen=epoch;demand.push_back(&j);}
        j.demanded.store(epoch,std::memory_order_relaxed);
        ahead::Ticket used{};
        bool from_worker=false;
        const auto* p=reinterpret_cast<const uint8_t*>(k.address);
        auto original=[&](){return full?full_hash(p,k.size):k.kind==texture?texture_digest(p,k.size,prefetch):vertex_digest(p,k.size,prefetch);};
        if((mode&16) && j.memo.stamp && ahead::valid(j.memo)){
            value=j.memo_value;used=j.memo;++ft.reused[k.kind];
        }else if(j.ready.load(std::memory_order_acquire)==epoch && topology==ahead::publication_epoch.load(std::memory_order_acquire) && ahead::valid(j.source.ticket)){
            value=j.value;used=j.source.ticket;from_worker=true;
            if(mode&16){j.memo=used;j.memo_value=value;}
        }else{
            if(!(mode&16))return false;
            std::shared_lock lock(ahead::publication,std::try_to_lock);
            if(!lock.owns_lock())return false;
            if(!ahead::project(k.address,k.size,j.local_source) || !ahead::close_pages(j.local_source))return false;
            value=original();
            if(ahead::valid(j.local_source.ticket)){j.memo=j.local_source.ticket;j.memo_value=value;}
            return true;
        }
        if(verify){
            auto expected=original();
            ++ft.tested;
            if(expected!=value && ahead::valid(used) && topology==ahead::publication_epoch.load(std::memory_order_acquire))++ft.mismatch;
            value=expected;
        }
        if(from_worker)++ft.hits[k.kind];return true;
    }
    void finish(){
        mode=0;
        if(!launched)return;
        cancel.store(true,std::memory_order_relaxed);
        std::unique_lock lock(mutex);cv.wait(lock,[&]{return complete;});
        launched=false;
    }
};
Worker& worker(){static Worker w;return w;}
uint64_t checked_texture(const Texture& t){
    uint64_t v;
    return !t.gpu_levels && !t.no_watch && !__atomic_load_n(&t.raw_alias,__ATOMIC_ACQUIRE) &&
           worker().use({uintptr_t(t.storage),t.layout.total_size(),t.serial,texture},v)?v:content_hash(t);
}
}

