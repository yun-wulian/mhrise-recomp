#include <dlfcn.h>
#include <cstdio>
int main(){
    void* lib=dlopen("./lookahead.so",RTLD_NOW|RTLD_GLOBAL);
    if(!lib){fprintf(stderr,"%s\n",dlerror());return 80;}
    auto test=(int(*)())dlsym(lib,"look_check");
    if(!test){fprintf(stderr,"%s\n",dlerror());return 81;}
    int rc=test();printf("selftest rc=%d\n",rc);return rc;
}

