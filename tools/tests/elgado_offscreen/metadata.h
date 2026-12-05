#pragma once
#include "nnsdk/nvn/vk.h"
#include "tape/tape.h"
#include <fstream>
#include <mutex>
#include <vector>
#include <unordered_map>
#include <unordered_set>
#include <unistd.h>
namespace elmeta {
struct Shader {bool drawid=false,writes=false;uint32_t sets=0;std::vector<uint32_t> code;};
struct Pipe {bool drawid=false,writes=false;uint32_t sets=0;std::shared_ptr<Shader> vertex;};
inline std::mutex mu;
inline std::unordered_map<VkShaderModule,std::shared_ptr<Shader>> modules;
inline std::unordered_map<VkPipeline,Pipe> pipes;
inline PFN_vkCreateShaderModule create_shader;
inline PFN_vkCreateGraphicsPipelines create_graphics;
inline PFN_vkDestroyShaderModule destroy_shader;
inline PFN_vkDestroyPipeline destroy_pipeline;
inline void (*variant_build)(VkDevice,VkPipelineCache,const VkGraphicsPipelineCreateInfo&,VkPipeline,const Pipe&)=nullptr;
inline std::shared_ptr<Shader> analyze(const VkShaderModuleCreateInfo& ci){
    auto s=std::make_shared<Shader>();
    const auto* w=ci.pCode;size_t size=ci.codeSize/4;s->code.assign(w,w+size);
    std::vector<uint32_t> storage(w[3],~0u), classes(w[3],~0u);
    for(size_t at=5;at<size;){
        auto *i=w+at;auto n=i[0]>>16,op=i[0]&65535u;
        if(!n||at+n>size){s->writes=true;break;}
        if(op==32&&n>=4)storage[i[1]]=i[2];
        if(n>=3&&i[1]<storage.size()&&storage[i[1]]!=~0u&&i[2]<classes.size())classes[i[2]]=storage[i[1]];
        if(op==71&&n>=4){
            if(i[2]==11&&i[3]==4426)s->drawid=true;
            if(i[2]==34&&i[3]<32)s->sets|=1u<<i[3];
            if(i[2]==36||i[2]==37)s->writes=true; // transform feedback buffer/stride
        }
        if(op==72&&n>=5&&i[3]==11&&i[4]==4426)s->drawid=true;
        if(op==62||op==63||op==64){
            auto c=i[1]<classes.size()?classes[i[1]]:~0u;
            if(c!=3&&c!=6&&c!=7)s->writes=true; // output, private, function stores have no external side effects
        }
        if(op==99||(op>=227&&op<=242)||op==318||op==319)s->writes=true;
        at+=n;
    }
    return s;
}
inline VkResult VKAPI_CALL shader(VkDevice dev,const VkShaderModuleCreateInfo* ci,const VkAllocationCallbacks* alloc,VkShaderModule* out){
    auto r=create_shader(dev,ci,alloc,out);if(r==VK_SUCCESS){auto s=analyze(*ci);std::lock_guard lock(mu);modules[*out]=std::move(s);}return r;
}
inline void VKAPI_CALL drop_shader(VkDevice d,VkShaderModule m,const VkAllocationCallbacks* a){
    {std::lock_guard lock(mu);modules.erase(m);}destroy_shader(d,m,a);
}
inline VkResult VKAPI_CALL graphics(VkDevice dev,VkPipelineCache cache,uint32_t n,const VkGraphicsPipelineCreateInfo* infos,const VkAllocationCallbacks* a,VkPipeline* out){
    auto r=create_graphics(dev,cache,n,infos,a,out);
    for(uint32_t i=0;i<n;i++)if(out[i]){
        Pipe p;
        {std::lock_guard lock(mu);
        for(uint32_t j=0;j<infos[i].stageCount;j++){
            auto& st=infos[i].pStages[j];auto it=modules.find(st.module);
            if(it==modules.end()){p.writes=p.drawid=true;continue;}
            auto sh=it->second;p.drawid|=sh->drawid;p.writes|=sh->writes;p.sets|=sh->sets;
            if(st.stage==VK_SHADER_STAGE_VERTEX_BIT)p.vertex=sh;
        }
        pipes[out[i]]=p;}
        if(variant_build)variant_build(dev,cache,infos[i],out[i],p);
    }
    return r;
}
inline void VKAPI_CALL drop_pipeline(VkDevice d,VkPipeline p,const VkAllocationCallbacks* a){
    {std::lock_guard lock(mu);pipes.erase(p);}destroy_pipeline(d,p,a);
}
inline void attach(nvn::VkContext& context){
    create_shader=vkCreateShaderModule;vkCreateShaderModule=shader;
    create_graphics=vkCreateGraphicsPipelines;vkCreateGraphicsPipelines=graphics;
    destroy_shader=vkDestroyShaderModule;vkDestroyShaderModule=drop_shader;
    destroy_pipeline=vkDestroyPipeline;vkDestroyPipeline=drop_pipeline;
    nvn::tape::install(context);
}
inline void metadata(VkPipeline p,uint32_t mask,bool hot,bool writes){
    // Metadata from the actual compiled pipeline includes specialized vertex input and skipped geometry stages.
    thread_local std::unordered_set<VkPipeline> dumped;
    std::lock_guard lock(mu);auto it=pipes.find(p);
    if(it==pipes.end()){nvn::tape::mark_pipeline(p,mask,false,false,~0u);return;}
    const auto& m=it->second;
    nvn::tape::mark_pipeline(p,mask,!m.drawid,!m.writes&&!writes,m.sets);
    if(hot && m.vertex && dumped.insert(p).second){
        uint64_t h=14695981039346656037ull;for(auto w:m.vertex->code)h=(h^w)*1099511628211ull;
        char path[120];snprintf(path,sizeof(path),"hot-%016llx.spv",(unsigned long long)h);
        if(access(path,F_OK)!=0){std::ofstream out(path,std::ios::binary);out.write((const char*)m.vertex->code.data(),m.vertex->code.size()*4);}
    }
}
}
