#pragma once
#include "nvn_traductor_huella.h"
#include <cstdint>
#include <cstdio>
#include <cstdlib>
#include <map>
#include <utility>
namespace visual_test {
inline bool certified(uint64_t a,uint64_t b,unsigned stage,uint32_t& exports){
    using Map=std::map<std::pair<uint64_t,uint64_t>,std::pair<unsigned,uint32_t>>;
    static const Map keys=[]{
        Map items;auto* f=fopen("visual-readonly.keys","r");if(!f)abort();
        unsigned long long version=0,x,y;unsigned s,m;
        if(fscanf(f,"VIS1 %llx",&version)!=1 || version!=NVN_TRADUCTOR_HUELLA)abort();
        while(fscanf(f,"%llx %llx %u %x",&x,&y,&s,&m)==4){
            if((s!=0&&s!=4)||items.size()>=8192)abort();
            items[{x,y}]={s,m};
        }
        if(!feof(f)||items.empty())abort();fclose(f);
        fprintf(stderr,"COLD_VISUAL_CERT keys=%zu\n",items.size());return items;
    }();
    auto it=keys.find({a,b});if(it==keys.end()||it->second.first!=stage)return false;
    exports=it->second.second;return true;
}
}
namespace nvn {struct ProgramStage; int visual_stage_wait(ProgramStage&);}
