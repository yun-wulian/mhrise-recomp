#pragma once
#include <cstdint>
#include <vector>

namespace nvn {
// A single ineligible thread can make Android reject the entire session.
template<class Apply, class Create, class Close>
std::vector<int32_t> hint_threads(const std::vector<int32_t>& ids, Apply apply, Create create, Close close) {
    if (ids.empty()) return {};
    if (apply(ids)) return ids;
    if (ids.size() == 1) return {};
    std::vector<int32_t> accepted;
    for (int32_t tid : ids) {
        if (auto* probe = create(&tid, 1)) {
            close(probe);
            accepted.push_back(tid);
        }
    }
    if (accepted.empty() || !apply(accepted)) return {};
    return accepted;
}
}  // namespace nvn
