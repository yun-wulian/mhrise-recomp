#pragma once

#include <chrono>
#include <mutex>
#include <unistd.h>

#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/flags.h"

namespace nvn::queue_trace {

inline bool enabled() { return NVN_FLAG("trace_queue_lock"); }
inline int64_t now_us() {
    return std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now().time_since_epoch()).count();
}
constexpr int64_t kSlowUs = 2000;

// A waiter's [request, acquired] can be intersected with any owner's
// [acquired, release] on either thread. Write the record after unlocking.
class Lock {
public:
    Lock(const char* label, uint64_t id, std::defer_lock_t)
        : lock_(vk_queue_mutex(), std::defer_lock), label_(label), id_(id) {}
    explicit Lock(const char* label, uint64_t id = 0) : Lock(label, id, std::defer_lock) { lock(); }
    void lock() {
        if (enabled()) request_ = now_us();
        lock_.lock();
        if (request_) acquired_ = now_us();
    }
    ~Lock() {
        if (!acquired_) return;
        const auto release = now_us();
        lock_.unlock();
        if (release - acquired_ >= kSlowUs || acquired_ - request_ >= kSlowUs)
            NVN_LOG("queue lock op=%s id=%llu tid=%d request_us=%lld acquired_us=%lld release_us=%lld wait_us=%lld hold_us=%lld\n",
                    label_, (unsigned long long)id_, gettid(), (long long)request_, (long long)acquired_,
                    (long long)release, (long long)(acquired_ - request_), (long long)(release - acquired_));
    }
private:
    std::unique_lock<std::mutex> lock_;
    const char* label_;
    uint64_t id_;
    int64_t request_ = 0, acquired_ = 0;
};

template<class Call> VkResult wsi_call(const char* label, uint64_t present, Call call) {
    if (!enabled()) return call();
    const auto start = now_us();
    const VkResult result = call();
    const auto end = now_us();
    if (end - start >= kSlowUs)
        NVN_LOG("queue wsi op=%s present=%llu tid=%d start_us=%lld end_us=%lld result=%d\n",
                label, (unsigned long long)present, gettid(), (long long)start, (long long)end, int(result));
    return result;
}
}  // namespace nvn::queue_trace
