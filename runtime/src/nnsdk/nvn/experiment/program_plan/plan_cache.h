#pragma once
#include <array>
#include <cstddef>
#include <cstdint>
namespace program_plan {
// Re-create the resolver scratch on every program rebind, including a rebind of
// the same plan. Only the reflection-derived handles' locations cross bindings.
template<class Decl, class Images, class Slots>
void reset_samples(const Images& images, Slots& slots) {
    slots.clear();
    slots.reserve(images.size());
    for(const auto& image:images)
        static_cast<Decl&>(slots.emplace_back())=image.sample;
}
enum class Lookup { same, switched, rebuilt };
template<size_t Stages, class Plan>
class Cache {
public:
    struct Key {
        std::array<uintptr_t,Stages> stage{};
        std::array<uint64_t,Stages> link{};
        bool operator==(const Key&) const = default;
    };
private:
    struct Entry { Key key; Plan plan; bool valid=false; };
    struct Set { std::array<Entry,2> ways; unsigned victim=0; };
    std::array<Set,32> sets_{};
    Entry* current_=nullptr;
public:
    void clear() {
        current_=nullptr;
        for(auto& set:sets_) for(auto& e:set.ways) e.valid=false;
    }
    template<class Build>
    const Plan& select(const Key& key, Build&& build, Lookup& result) {
        if(current_ && current_->key==key){result=Lookup::same; return current_->plan;}
        uint64_t h=0;
        for(size_t i=0;i<Stages;++i)
            if(key.stage[i]) h=(h*31)^((key.stage[i]>>5)+key.link[i]);
        auto& set=sets_[(h^(h>>12))%sets_.size()];
        for(unsigned i=0;i<2;++i){
            auto& e=set.ways[i];
            if(e.valid && e.key==key){
                current_=&e; set.victim=i^1; result=Lookup::switched; return e.plan;
            }
        }
        auto& e=set.ways[set.victim];
        build(e.plan);
        e.key=key; e.valid=true; current_=&e; set.victim^=1;
        result=Lookup::rebuilt; return e.plan;
    }
};
}
