namespace forecast{
struct Bench{
    Work submit,cmd,bg,scan;
    uint64_t draws{},dispatch{},hits[4]{},calls[4]{},prior{},member{},hazard{},unmapped{},started{},finished{},canceled{},stale{},verified{},errors{};
    uint64_t process0{},wall0{},boot0{},reused{},compact{},fallback{};
    uint64_t frame_run{},frame_commands{},last_boundary{};
    std::vector<uint64_t> run_times,command_times,frame_times;
    int samples=16,warm=4;
    int a{},b{},mode{},step{},frame{},n{};bool active{},verify{};
    Bench(){if(const char* v=getenv("LOOK_FIXED")){mode=atoi(v);fprintf(stderr,"LOOK_FIXED mode=%d\n",mode);}}
    void add(Work run,Work commands,uint64_t d,uint64_t cs){
        auto& w=worker();
        errors+=w.ft.mismatch+w.wt.mismatch;
        if(frame<warm)return;
        submit+=run;cmd+=commands;bg+=w.work;scan+=w.planning;draws+=d;dispatch+=cs;compact+=w.plan.compact;fallback+=w.plan.original;
        frame_run+=run.wall;frame_commands+=commands.cpu;
        for(int i=0;i<4;++i){hits[i]+=w.ft.hits[i];calls[i]+=w.ft.calls[i];reused+=w.ft.reused[i];}
        prior+=w.wt.prior;member+=w.wt.member;hazard+=w.wt.hazard;unmapped+=w.wt.unmapped;started+=w.wt.started;
        finished+=w.wt.finished;canceled+=w.wt.canceled;stale+=w.ft.stale+w.wt.invalid;verified+=w.ft.tested;
    }
    void onframe(uint64_t fr){
        if(!active){
            if(fr%20!=0)return;
            if(auto* f=fopen("next.arm","r")){
                int v=0,ignored=0;if(fscanf(f,"%d%d%d%d",&a,&b,&v,&ignored)!=4)abort();
                fclose(f);unlink("next.arm");active=true;mode=a;verify=v;step=frame=0;errors=0;
                samples=ignored?std::clamp(ignored,16,300):16;warm=samples/4;
                run_times.clear();command_times.clear();frame_times.clear();
                run_times.reserve(48*samples);command_times.reserve(48*samples);frame_times.reserve(48*samples);
                last_boundary=acount::clock(CLOCK_MONOTONIC);frame_run=frame_commands=0;
                fprintf(stderr,"NEXT_BEGIN frame=%llu A=%d B=%d verify=%d\n",(unsigned long long)fr,a,b,v);
            }
            return;
        }
        const auto boundary=acount::clock(CLOCK_MONOTONIC);
        if(frame>=warm){++n;run_times.push_back(frame_run);command_times.push_back(frame_commands);frame_times.push_back(boundary-last_boundary);}
        last_boundary=boundary;frame_run=frame_commands=0;
        if(++frame==warm){process0=acount::clock(CLOCK_PROCESS_CPUTIME_ID);wall0=acount::clock(CLOCK_MONOTONIC);boot0=acount::clock(CLOCK_BOOTTIME);}
        if(frame!=warm+samples)return;
        auto ms=[&](uint64_t v){return v/(1e6*n);};auto avg=[&](uint64_t v){return double(v)/n;};
        auto print_hw=[](const char* label,const Work& w){
            fprintf(stderr," %s_cycles=%llu %s_enabled=%llu %s_running=%llu",label,(unsigned long long)w.cycles,label,(unsigned long long)w.enabled,label,(unsigned long long)w.running);
        };
        fprintf(stderr,"NEXT block=%d step=%d arm=%d n=%d critical_ms=%.6f cpu_ms=%.6f commands_ms=%.6f cmdwall_ms=%.6f worker_ms=%.6f sum_cpu_ms=%.6f scan_ms=%.6f process_ms=%.6f frame_ms=%.6f draws=%.2f dispatch=%.2f",
          step/4,step%4,mode,n,ms(submit.wall),ms(submit.cpu),ms(cmd.cpu),ms(cmd.wall),ms(bg.cpu),ms(submit.cpu+bg.cpu),ms(scan.cpu),ms(acount::clock(CLOCK_PROCESS_CPUTIME_ID)-process0),ms(acount::clock(CLOCK_MONOTONIC)-wall0),avg(draws),avg(dispatch));
        fprintf(stderr," texture_hits=%.2f vertex_hits=%.2f index_hits=%.2f texture_calls=%.2f vertex_calls=%.2f index_calls=%.2f prior=%.2f member=%.2f hazard=%.2f unmapped=%.2f started=%.2f finished=%.2f canceled=%.2f stale=%.2f checked=%llu errors=%llu",
          avg(hits[0]),avg(hits[1]),avg(hits[2]),avg(calls[0]),avg(calls[1]),avg(calls[2]),avg(prior),avg(member),avg(hazard),avg(unmapped),avg(started),avg(finished),avg(canceled),avg(stale),(unsigned long long)verified,(unsigned long long)errors);
        fprintf(stderr," boot0=%llu boot1=%llu memo_hits=%.2f compact_lists=%.2f scanned_lists=%.2f",(unsigned long long)boot0,(unsigned long long)acount::clock(CLOCK_BOOTTIME),avg(reused),avg(compact),avg(fallback));reused=compact=fallback=0;
        fprintf(stderr," full_hits=%.2f full_calls=%.2f",avg(hits[3]),avg(calls[3]));
        print_hw("submit",submit);print_hw("cmd",cmd);print_hw("worker",bg);
        for(int cluster:{0,6}){char path[128];snprintf(path,sizeof(path),"/sys/devices/system/cpu/cpu%d/cpufreq/scaling_cur_freq",cluster);if(auto* f=fopen(path,"r")){int khz=0;if(fscanf(f,"%d",&khz)==1)fprintf(stderr," cpu%d_khz=%d",cluster,khz);fclose(f);}}
        fprintf(stderr,"\n");
        n=frame=0;submit=cmd=bg=scan={};draws=dispatch=prior=member=hazard=unmapped=started=finished=canceled=stale=verified=0;
        for(int i=0;i<4;++i)hits[i]=calls[i]=0;
        if(++step==48){active=false;mode=0;
            if(a==b)for(auto [name,values]:{std::pair{"critical",&run_times},{"commands",&command_times},{"frame",&frame_times}}){
                std::sort(values->begin(),values->end());
                auto q=[&](unsigned percentile){return (*values)[(values->size()*percentile+99)/100-1]/1e6;};
                fprintf(stderr,"LOOK_TAIL kind=%s n=%zu p50_ms=%.4f p95_ms=%.4f p99_ms=%.4f over20=%zu\n",name,values->size(),q(50),q(95),q(99),
                        size_t(values->end()-std::upper_bound(values->begin(),values->end(),20000000ull)));
            }
            if(a!=b)for(auto [name,values]:{std::pair{"critical",&run_times},{"commands",&command_times},{"frame",&frame_times}})
                for(int arm:{a,b}){
                    std::vector<uint64_t> selected;
                    for(size_t i=0;i<values->size();++i){
                        unsigned phase=i/samples;
                        int actual=((phase%4==1 || phase%4==2)^bool((phase/4)&1))?b:a;
                        if(actual==arm)selected.push_back((*values)[i]);
                    }
                    std::sort(selected.begin(),selected.end());
                    auto q=[&](int pct){return selected[(selected.size()*pct+99)/100-1]/1e6;};
                    fprintf(stderr,"LOOK_ARM_TAIL arm=%d kind=%s n=%zu p50_ms=%.4f p95_ms=%.4f p99_ms=%.4f over20=%zu\n",
                        arm,name,selected.size(),q(50),q(95),q(99),size_t(selected.end()-std::upper_bound(selected.begin(),selected.end(),20000000ull)));
                }
            fprintf(stderr,"NEXT_DONE errors=%llu\n",(unsigned long long)errors);fflush(stderr);}
        else mode=(((step%4==1 || step%4==2)^bool((step/4)&1))?b:a);
    }
};
Bench bench;
}

