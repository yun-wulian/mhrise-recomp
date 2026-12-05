extern "C" __attribute__((visibility("default"))) int look_check(){
    constexpr size_t stride=256*1024,n=8192,bytes=12*stride;
    const int fd=memfd_create("resource-lookahead-test",MFD_CLOEXEC);
    if(fd<0 || ftruncate(fd,bytes))return 1;
    auto* heap=(uint8_t*)mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    auto* alias=(uint8_t*)mmap(nullptr,bytes,PROT_READ|PROT_WRITE,MAP_SHARED,fd,0);
    if(heap==MAP_FAILED || alias==MAP_FAILED)return 2;
    auto base=uintptr_t(heap),alternate=uintptr_t(alias);
    nnsdk::watch::init_heap(base,bytes);ahead::open_reader(fd,bytes);ahead::resize_reader(base,bytes);
    nnsdk::watch::add_virtual_range(alternate,bytes);nnsdk::watch::virtual_mapped(alternate,bytes,base);
    std::vector<uint64_t> keys;
    nnsdk::watch::collect(base,n,keys,nullptr);
    CommandList list;
    QueueState st{};
    BufferRange ranges[10];for(size_t i=0;i<10;++i)ranges[i]={base+i*stride,n};
    auto spill=[&](size_t size){return list.spill(size);};
    list.commands.emplace_back(cmd::BindVertexBuffers{0,decltype(cmd::BindVertexBuffers::ranges)(ranges,10,spill)});
    list.commands.emplace_back(cmd::CopyBuffer{base,alternate+stride+8,64});
    list.commands.emplace_back(cmd::UpdateBuffer{alternate+2*stride+4,16,nullptr});
    list.commands.emplace_back(cmd::BindStorageBuffer{0,0,{alternate+3*stride,64}});
    list.commands.emplace_back(cmd::Dispatch{1,1,1});
    st.bindings[0].storage[1]={alternate+4*stride,32};
    Texture rt{},image{};
    rt.serial=41;rt.storage=alias+5*stride;rt.layout.layer_size=n;
    image.serial=42;image.storage=alias+6*stride;image.layout.layer_size=n;
    cmd::SetRenderTargets targets{};targets.count=1;targets.colors[0]=&rt;list.commands.emplace_back(targets);
    DescriptorPool pool;pool.textures.resize(3);pool.register_texture(1,TexturePoolEntry{&image,{}});
    st.texture_pool=&pool;list.commands.emplace_back(cmd::BindImage{0,0,1});
    list.commands.emplace_back(cmd::ReportCounter{0,alternate+7*stride+64});
    cmd::Draw draw{};draw.index_type=1;draw.index_address=base+10*stride;draw.count=n/2;list.commands.emplace_back(draw);
    std::vector<const CommandList*> lists{&list};
    auto& f=forecast::worker();uint64_t v=0;
    auto key=[&](size_t i){return forecast::Key{base+i*stride,n,0,i==10?forecast::index:forecast::vertex};};
    f.reset(3,true);for(size_t i=0;i<=10;++i)f.use(key(i),v);
    f.reset(3,true);f.plan.inherit(st);f.plan.danger.add(alternate+8*stride,n);f.start(lists);
    {std::unique_lock lock(f.mutex);f.cv.wait(lock,[&]{return f.complete;});}
    if(f.wt.hazard!=8 || f.wt.finished!=3)return 3;
    for(size_t i=1;i<=8;++i)if(f.use(key(i),v))return 4;
    if(!f.use(key(9),v)||v!=vertex_hash(heap+9*stride,n))return 5;
    if(!f.use(key(10),v)||v!=vertex_hash(heap+10*stride,n))return 6;
    alias[0]^=0x55;if(f.use(key(0),v))return 7;
    {ahead::Publication change;}if(f.use(key(9),v))return 8;
    f.finish();
    ahead::Source source;
    if(!ahead::project(base,n,source)||!ahead::close_pages(source)||!ahead::valid(source.ticket))return 9;
    {
        nnsdk::watch::BlockWrite syscall(base,n);
        if(ahead::valid(source.ticket) || ahead::close_pages(source))return 10;
    }
    if(!ahead::close_pages(source))return 11;
    nnsdk::watch::virtual_mapped(alternate,n,base+stride);
    if(ahead::valid(source.ticket))return 12;
    Texture extra{};extra.serial=43;extra.storage=heap+11*stride;extra.layout.layer_size=131072;
    pool.register_texture(2,TexturePoolEntry{&extra,{}});
    list.commands.emplace_back(cmd::BindTexture{0,0,2,true});
    auto audit_key=forecast::Key{uintptr_t(extra.storage),extra.layout.total_size(),extra.serial,forecast::full_texture};
    const auto sampled=content_hash(extra),original=full_hash(extra.storage,audit_key.size);
    extra.storage[149]^=0xa4;
    if(content_hash(extra)!=sampled || full_hash(extra.storage,audit_key.size)==original)return 13;
    f.reset(259,true,42);f.use(audit_key,v,162);
    f.reset(259,true,162);f.plan.inherit(st);f.start(lists);
    {std::unique_lock lock(f.mutex);f.cv.wait(lock,[&]{return f.complete;});}
    if(!f.use(audit_key,v,282)||v!=full_hash(extra.storage,audit_key.size))return 14;
    f.finish();
    CommandList recorded;
    ahead_lists::enabled=true;ahead_lists::begin(&recorded);
    for(const auto& c:list.commands){
        std::visit([&](const auto& op){ahead_lists::note(recorded,op);},c);
        recorded.commands.push_back(c);
    }
    ahead_lists::end(&recorded);
    forecast::Plan standard,compressed;standard.inherit(st);compressed.inherit(st);
    compressed.use_summary=true;standard.scan(lists);compressed.scan({&recorded});
    if(compressed.compact!=1 || compressed.danger.v!=standard.danger.v || compressed.vertices.v!=standard.vertices.v ||
       compressed.indices.v!=standard.indices.v || compressed.texture_serials!=standard.texture_serials)return 15;
    ahead_lists::release(&recorded);
    printf("LOOK_SELFTEST OK hazards=8 clean=3 CPU-alias/kernel-write/remap/publication invalidated; sampled/vertex/index/full/command summary verified\n");
    return 0;
}

