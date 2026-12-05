static void created_graphics(const ShaderData& data){
    using namespace created_test;
    event("registered",{});
    if(!translation_ready.load(std::memory_order_acquire)){event("before_ready",{});return;}
    if(
       NVN_FLAG("no_async_shaders") || NVN_FLAG("no_spirv_cache") || !data.code || !data.control)return;
    // Preserve active-program generations; this path primes only the content-addressed cache.
    std::unique_lock submit(nvn::executor_mutex(),std::try_to_lock);
    if(!submit.owns_lock()){event("busy",{});return;}
    const uintptr_t ctrl=reinterpret_cast<uintptr_t>(data.control);
    Snapshot snap;
    snap.control.resize(kControlBytes);
    if(ctrl>UINTPTR_MAX-0x758 || !read_exact(snap.control.data()+0x700,ctrl+0x700,0x18) ||
       !read_exact(snap.control.data()+0x748,ctrl+0x748,0x10)){
        event("control_unreadable",{});return;
    }
    uint32_t begin,end;
    memcpy(&begin,snap.control.data()+0x700,4);memcpy(&end,snap.control.data()+0x704,4);
    if(begin<nvnshader::kNvnHeaderSize+4 || begin>0x100000 || end>begin+0x10000)return;
    bool copied=false;
    nvn::g_memory_pools.find_if([&](const void*,const nvn::MemoryPool& pool){
        const auto base=reinterpret_cast<uintptr_t>(pool.storage);
        if(!base || pool.reserved || (pool.flags&(nvn::kPoolFlagVirtual|nvn::kPoolFlagCpuNoAccess)) || data.code<base)return false;
        const auto offset=data.code-base;
        if(offset>=pool.size || std::max(begin,end)>pool.size-offset)return false;
        uint32_t magic{};
        if(!read_exact(&magic,data.code,sizeof(magic)) || magic!=nvnshader::kNvnCodeMagic)return true;
        const auto n=std::min<size_t>(std::max(begin,end)+0x1000,pool.size-offset);
        snap.code.resize(n);copied=read_exact(snap.code.data(),data.code,n);return true;
    });
    if(!copied || !known_stage(snap) || compute_snapshot(snap)){event("no_graphics_snapshot",{});return;}
    nvn::ProgramStage probe;probe.code=reinterpret_cast<uintptr_t>(snap.code.data());probe.control=snap.control.data();
    set_stage_constants(probe);
    if(!translate_stage(probe,~0ull,0,snap.code.size(),0,0,TranslationWork::FindMissing)){
        event("already_cached_or_cache_unavailable",{});return;
    }
    Id id{probe.cache_key.a,probe.cache_key.b};
    if(!allowed(id)){event("uncertified",id);return;}
    enqueue_translation(probe.cache_key,std::move(snap),true);
}
