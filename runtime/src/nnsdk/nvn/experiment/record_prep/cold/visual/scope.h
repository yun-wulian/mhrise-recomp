#pragma once
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <unistd.h>
#include <limits.h>
namespace visual_test {
inline bool enabled(){
    static const bool yes=[]{
        const auto* req=getenv("ELGADO_VISUAL_BUDGET");
        if(!req||strcmp(req,"1"))return false;
        char exe[PATH_MAX]{},cwd[PATH_MAX]{};
        const auto n=readlink("/proc/self/exe",exe,sizeof(exe)-1);
        const auto* root=getenv("NIER_INTERNO");const auto* data=getenv("NIER_DATA");
        if(n<=0||size_t(n)>=sizeof(exe)-1||!getcwd(cwd,sizeof(cwd))||!root||!data)return false;
        return !strncmp(cwd,"/data/local/tmp/",16)&&!strcmp(cwd,root)&&
               !strncmp(exe,root,strlen(root))&&!strcmp(exe+strlen(root),"/offscreen")&&
               !strncmp(data,root,strlen(root))&&!strcmp(data+strlen(root),"/data");
    }();
    return yes;
}
}
