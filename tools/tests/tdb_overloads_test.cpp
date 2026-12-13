// Host test for the TDB71 method cache. No game files required.
#include "loader/tdb71.h"
#include <cassert>

int main() {
    // Base.Select(Number), Derived.Select(Number), Derived.Select(Text), Base.Select().
    // Methods 1 and 2 belong to Base, 3 and 4 belong to Derived.
    uint8_t bytes[1536]{};
    memcpy(bytes, "TDB\0G", 5);
    auto put = [&](size_t at, auto value) { memcpy(bytes + at, &value, sizeof(value)); };
    auto table = [&](size_t pointer, size_t length, uint32_t data, uint32_t count) {
        put(pointer, uint64_t{data});
        put(length, count);
    };
    table(0x60, 0x0c, 256, 5);
    table(0x68, 0x18, 624, 5);
    table(0x70, 0x10, 864, 5);
    table(0x78, 0x20, 928, 5);
    table(0xa8, 0x30, 992, 5);
    table(0xd8, 0x54, 1056, 80);
    const char names[] = "\0Select\0Base\0Derived\0Number\0Text";
    table(0xd0, 0x50, 1152, sizeof(names));
    memcpy(bytes + 1152, names, sizeof(names));
    constexpr uint32_t offsets[] = {0, 8, 13, 21, 28};
    for (uint32_t i = 1; i <= 4; ++i) {
        put(256 + 72 * i + 8, uint64_t{i} << 38);
        put(624 + 48 * i, offsets[i]);
        put(992 + 12 * i + 8, i);
        const uint32_t sig = i * 16;
        put(864 + 12 * i, (sig << 19) | (i <= 2 ? 1u : 2u));
        put(864 + 12 * i + 4, i);
        put(928 + 12 * i + 8, 1u);
        put(1056 + sig, uint16_t(i != 2));
        put(1056 + sig + 4, 1u);
        put(1056 + sig + 8, i == 4 ? 4u : 3u);
    }
    put(256 + 72 * 2, 1u << 19);
    for (unsigned id : {1u, 2u}) {
        put(256 + 72 * id + 32, uint64_t{2 * id - 1} << 22);
        put(624 + 48 * id + 24, uint16_t{2});
    }
    Module main{};
    main.base = bytes;
    main.size = main.seg_size[2] = sizeof(bytes);
    rise::Tdb db(main);
    const auto& lookup = db.resolve_method(2, "Select", 1);
    assert((lookup.candidates == std::vector<uint32_t>{3, 4}));
    assert(db.lookup_method(2, "Select") == 3);
    assert(db.lookup_method(2, "Select( Text )", 1) == 4);
    assert(db.lookup_method(2, "Select(Number)", 1) == 3);
    assert(db.lookup_method(2, "Select", 0) == 2);
    assert(db.lookup_method(1, "Select", 1) == 1);
    assert(db.lookup_method(2, "Select", 2) == 0);
    assert(&db.resolve_method(2, " Select\t", 1) == &lookup);
    try {
        db.lookup_method(2, "Select", 1);
        return 1;
    } catch (const std::runtime_error& e) {
        assert(std::string_view(e.what()) == "Ambiguous overload: Select");
    }
}
