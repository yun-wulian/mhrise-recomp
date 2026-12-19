#include "nnsdk/nvn/hint_threads.h"
#include <cassert>

int main() {
    using Ids = std::vector<int32_t>;
    const Ids all{10, 20, 30};
    int sessions = 0, probes = 0, active = 0;
    auto create = [&](const int32_t* id, size_t n) -> int* {
        assert(n == 1 && !active);
        ++probes;
        if (*id == 20) return nullptr;
        ++active;
        return &active;
    };
    auto close = [&](int* p) { assert(p == &active && active == 1); --active; };
    auto apply = [&](const Ids& ids) {
        ++sessions;
        assert(!active && !ids.empty());
        return ids == Ids{10, 30};
    };
    assert(nvn::hint_threads(all, apply, create, close) == (Ids{10, 30}));
    assert(sessions == 2 && probes == 3 && !active);
    assert(nvn::hint_threads({20}, apply, create, close).empty());
    assert(sessions == 3 && probes == 3);
    assert(nvn::hint_threads({10, 30}, apply, create, close) == (Ids{10, 30}));
    assert(sessions == 4 && probes == 3);
    auto refuse = [](const int32_t*, size_t) -> int* { return nullptr; };
    assert(nvn::hint_threads(all, apply, refuse, close).empty());
    assert(sessions == 5);
    assert(nvn::hint_threads(all, [](const Ids&) { return false; }, create, close).empty());
    assert(!active);
}
