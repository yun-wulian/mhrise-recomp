#pragma once
#include <atomic>
#include <cstdint>
#include <cstddef>
#include <mutex>
#include <shared_mutex>
#include <vector>
namespace ahead {
struct Range { uintptr_t start{}, end{};bool operator==(const Range&)const=default; };
struct Ticket { uint64_t map{},stamp{}; uint32_t first{},last{}; };
struct Source {
    uint64_t topology{};
    uintptr_t address{}, physical{};
    size_t size{};
    std::vector<Range> aliases;
    Ticket ticket;
};
inline std::shared_mutex publication;
inline std::atomic<uint64_t> publication_epoch{1};
struct Publication {
    std::unique_lock<std::shared_mutex> lock{publication};
    Publication(){publication_epoch.fetch_add(1,std::memory_order_release);}
    ~Publication(){publication_epoch.fetch_add(1,std::memory_order_release);}
};
bool project(uintptr_t,size_t,Source&);
const uint8_t* close_pages(Source&);
bool valid(const Ticket&);
void open_reader(int fd,size_t length);
void resize_reader(uintptr_t base,size_t length);
}

