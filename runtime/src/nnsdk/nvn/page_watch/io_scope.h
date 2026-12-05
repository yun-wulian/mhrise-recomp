#pragma once
#include <cstddef>
#include <cstdint>
namespace nnsdk::watch {
void heap_opened(uintptr_t address,size_t size);
class BlockWrite {
public:
    BlockWrite(uintptr_t start,size_t bytes);
    ~BlockWrite();
    BlockWrite(const BlockWrite&)=delete;
    BlockWrite& operator=(const BlockWrite&)=delete;
private:
    uint32_t first_=0,count_=0;
    bool global_=false;
};
}
