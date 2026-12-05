#pragma once
#include "../plan_cache.h"
#include <algorithm>
#include <memory>
#include <unordered_map>
namespace program_plan {
template<class T> struct CountingAllocator {
    using value_type=T;
    size_t* bytes;
    explicit CountingAllocator(size_t& n):bytes(&n){}
    template<class U> CountingAllocator(const CountingAllocator<U>& a):bytes(a.bytes){}
    T* allocate(size_t n){
        auto* p=std::allocator<T>{}.allocate(n); *bytes+=n*sizeof(T); return p;
    }
    void deallocate(T* p,size_t n){*bytes-=n*sizeof(T); std::allocator<T>{}.deallocate(p,n);}
    template<class U> bool operator==(const CountingAllocator<U>& a)const{return bytes==a.bytes;}
};

template<class Key,class Plan>
class Resident {
    struct Hash {
        size_t operator()(const Key& k) const noexcept {
            uint64_t h=0;
            for(size_t i=0;i<k.stage.size();++i)
                if(k.stage[i]) h=(h*0x9e3779b185ebca87ull)^((k.stage[i]>>4)+k.link[i]);
            return size_t(h^(h>>32));
        }
    };
    using Pair=std::pair<const Key,Plan>;
    using Alloc=CountingAllocator<Pair>;
    size_t allocated_=0,vectors_=0;
    std::unordered_map<Key,Plan,Hash,std::equal_to<Key>,Alloc> entries_{0,Hash{},std::equal_to<Key>{},Alloc{allocated_}};
    std::array<const Pair*,32> front_{};
    const Pair* current_=nullptr;
public:
    Resident()=default;
    Resident(const Resident&)=delete;
    size_t count()const{return entries_.size();}
    size_t bytes()const{return sizeof(*this)+allocated_+vectors_;}
    size_t peak_count=0,peak_bytes=0,retired=0;
    void forget_current(){current_=nullptr;}
    void clear(){
        current_=nullptr; front_.fill(nullptr);
        retired+=count();entries_.clear(); entries_.rehash(0); vectors_=0;
    }
    void release(uint64_t generation){
        if(!generation || entries_.empty())return;
        front_.fill(nullptr);
        current_=nullptr;
        for(auto i=entries_.begin();i!=entries_.end();){
            const auto& links=i->first.link;
            if(std::find(links.begin(),links.end(),generation)==links.end()){++i;continue;}
            vectors_-=i->second.vector_bytes(); i=entries_.erase(i); ++retired;
        }
        if(entries_.empty()) entries_.rehash(0);
    }
    template<class Build>
    const Plan& select(const Key& key,Build&& build,Lookup& result){
        if(current_ && current_->first==key){result=Lookup::same;return current_->second;}
        auto& slot=front_[Hash{}(key)%front_.size()];
        if(slot && slot->first==key){current_=slot;result=Lookup::switched;return slot->second;}
        auto [it,inserted]=entries_.try_emplace(key);
        if(inserted){
            build(it->second);
            vectors_+=it->second.vector_bytes();
            peak_count=std::max(peak_count,count()); peak_bytes=std::max(peak_bytes,bytes());
        }
        current_=slot=&*it;
        result=inserted?Lookup::rebuilt:Lookup::switched;
        return it->second;
    }
};
}
