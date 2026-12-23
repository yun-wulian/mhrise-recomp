// SPDX-License-Identifier: GPL-3.0-or-later
#include "nnsdk/nvn/indirect_shadow.h"

#include <cassert>
#include <utility>

int main() {
    using namespace nvn;
    constexpr size_t bytes = 10u << 20;
    constexpr size_t arg = 0x5035ac, count = 0x504cf4;
    std::vector<uint8_t> guest(bytes);
    IndirectShadow shadow(bytes);
    using Range = std::pair<size_t, size_t>;
    auto changes = [&] {
        std::vector<Range> edits;
        shadow.changes(guest.data(), [&](size_t at, size_t n, const uint8_t* words) {
            assert(at % 4 == 0 && n % 4 == 0 && n && at + n <= bytes);
            assert(std::memcmp(words, guest.data() + at, n) == 0);
            edits.emplace_back(at, n);
        });
        return edits;
    };
    shadow.observe(guest.data(), arg, 20);
    shadow.observe(guest.data(), count, 4);
    assert(changes().empty());
    guest[arg] = guest[arg + 8] = guest[arg + 12] = guest[count + 3] = 1;
    guest[arg + 20] = 2;
    shadow.observe(guest.data(), arg, 20);
    assert((changes() == std::vector<Range>{{arg, 4}, {arg + 8, 8}, {count, 4}}));
    assert(changes().empty());
    // A command patch acknowledges only its own words.
    guest[arg] = guest[arg + 4] = 3;
    shadow.acknowledge(guest.data() + arg, arg, 4);
    assert((changes() == std::vector<Range>{{arg + 4, 4}}));
    // A CPU edit after staging must remain pending for the next submit.
    const uint32_t staged = 3;
    guest[arg] = 7;
    shadow.acknowledge(reinterpret_cast<const uint8_t*>(&staged), arg, sizeof(staged));
    assert((changes() == std::vector<Range>{{arg, 4}}));
    guest[arg] = 4;
    shadow.changes(guest.data(), [&](size_t at, size_t n, const uint8_t* words) {
        guest[arg] = 5;
        assert(at == arg && n == 4 && words[0] == 4);
    });
    assert((changes() == std::vector<Range>{{arg, 4}}));
    shadow.observe(guest.data(), 2040, 84, 32, 20);
    guest[2040] = guest[2052] = guest[2064] = guest[2080] = guest[2123] = 1;
    shadow.acknowledge(guest.data() + 2040, 2040, 16);
    assert((changes() == std::vector<Range>{{2080, 4}, {2120, 4}}));
    shadow.observe(guest.data(), 4096, 256);
    guest[4096] = guest[4351] = 1;
    assert((changes() == std::vector<Range>{{4096, 4}, {4348, 4}}));
    shadow.observe(guest.data(), bytes - 12, 12);
    guest.back() = 1;
    assert((changes() == std::vector<Range>{{bytes - 4, 4}}));
    assert(!touches_range_hash(bytes, arg, 200));
    assert(touches_range_hash(bytes, 0x50779c, 400));
    assert(touches_range_hash(16384, 128, 4));
    assert(touches_range_hash(bytes, 63, 1));
    assert(!touches_range_hash(bytes, 64, 1984));
    assert(touches_range_hash(bytes, 64, 1985));
    assert(touches_range_hash(bytes, bytes - 257, 2));
}
