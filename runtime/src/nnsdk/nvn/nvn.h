#pragma once
// Infraestructura de la capa NVN: cada archivo registra sus funciones con NVN_PROC y el juego
// las obtiene por nombre (nvnBootstrapLoader / nvnDeviceGetProcAddress).
//
// No hay cabeceras ni driver de referencia (el driver no viene en el volcado): los objetos NVN
// del juego son opacos, se asocian por dirección a objetos nuestros, y los enums y tamaños se
// deducen del uso que hace NieR. Cada valor deducido lleva un comentario con la evidencia.

#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <memory>
#include <mutex>
#include <unordered_map>

namespace nvn {

using Boolean = int;  // NVNboolean: 1 = éxito

void register_proc(const char* name, void* fn);
void* find_proc(const char* name);

struct ProcRegistrar {
    ProcRegistrar(const char* name, void* fn) { register_proc(name, fn); }
};

// Objeto del juego (por dirección) -> objeto nuestro.
template <typename T>
class Objects {
public:
    T* get(const void* key) {
        if (!key) return nullptr;
        static constexpr size_t kCacheSlots = 1024;
        struct CacheEntry {
            const void* key;
            T* ptr;
        };
        struct TlsCache {
            const Objects<T>* owner = nullptr;
            uint64_t gen = 0;
            CacheEntry entries[kCacheSlots] = {};
        };
        static thread_local TlsCache tls;
        const uint64_t gen = erase_gen_.load(std::memory_order_acquire);
        if (tls.owner != this || tls.gen != gen) {
            std::memset(tls.entries, 0, sizeof tls.entries);
            tls.owner = this;
            tls.gen = gen;
        }
        const uintptr_t h = reinterpret_cast<uintptr_t>(key);
        CacheEntry& ce = tls.entries[((h >> 4) ^ (h >> 14)) & (kCacheSlots - 1)];
        if (ce.key == key) return ce.ptr;

        T* found = nullptr;
        uint64_t gen_locked = 0;
        {
            std::lock_guard lock(m_);
            auto it = map_.find(key);
            if (it != map_.end()) found = it->second.get();
            gen_locked = erase_gen_.load(std::memory_order_relaxed);
        }
        if (found && gen_locked == tls.gen) {
            ce.key = key;
            ce.ptr = found;
        }
        return found;
    }
    template <typename Fn>
    bool visit(const void* key, Fn fn) {
        std::lock_guard lock(m_);
        auto it = map_.find(key);
        if (it == map_.end()) return false;
        fn(*it->second);
        return true;
    }
    T& create(const void* key) {
        std::lock_guard lock(m_);
        auto& slot = map_[key];
        const bool replaced = slot != nullptr;
        slot = std::make_unique<T>();
        if (replaced) erase_gen_.fetch_add(1, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
        return *slot;
    }
    void destroy(const void* key) {
        std::lock_guard lock(m_);
        if (map_.erase(key)) erase_gen_.fetch_add(1, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
    }
    // Lo quita del registro y devuelve la propiedad (para quien deba mantenerlo vivo).
    std::unique_ptr<T> take(const void* key) {
        std::lock_guard lock(m_);
        auto it = map_.find(key);
        if (it == map_.end()) return nullptr;
        std::unique_ptr<T> out = std::move(it->second);
        map_.erase(it);
        erase_gen_.fetch_add(1, std::memory_order_release);
        generation_.fetch_add(1, std::memory_order_release);
        return out;
    }
    // Sube con cada create, destroy y take: quien recuerde lo que encontró con find_if (el ejecutor, el memory pool de una
    // dirección) sabe así si sigue valiendo.
    uint64_t generation() const { return generation_.load(std::memory_order_acquire); }
    // Primer objeto que cumple pred(clave, objeto); nullptr si ninguno.
    template <typename Pred>
    T* find_if(Pred pred) {
        std::lock_guard lock(m_);
        for (auto& [key, value] : map_)
            if (pred(key, *value)) return value.get();
        return nullptr;
    }
    template <typename Fn>
    void for_each(Fn fn) {
        std::lock_guard lock(m_);
        for (auto& [key, value] : map_) fn(key, *value);
    }
    void bump_generation() {
        std::lock_guard lock(m_);
        generation_.fetch_add(1, std::memory_order_release);
    }

private:
    std::mutex m_;
    std::unordered_map<const void*, std::unique_ptr<T>> map_;
    std::atomic<uint64_t> generation_{0};
    std::atomic<uint64_t> erase_gen_{1};
};

// Modos globales del dispositivo (device.cpp). NVNwindowOriginMode: 0 LOWER_LEFT, 1 UPPER_LEFT.
// NVNdepthMode: 0 NEAR_IS_MINUS_W (estilo OpenGL), 1 NEAR_IS_ZERO.
extern int g_window_origin_mode;
extern int g_depth_mode;

}  // namespace nvn

#define NVN_PROC(fn) static ::nvn::ProcRegistrar nvn_proc_##fn(#fn, reinterpret_cast<void*>(&fn))

#define NVN_LOG(...) printf("[nvn] " __VA_ARGS__)
