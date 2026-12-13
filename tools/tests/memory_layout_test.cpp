#include "../../runtime/src/nnsdk/memory_layout.h"

#include <cassert>
#include <cstring>
#include <initializer_list>

using nnsdk::MemoryLayout;
constexpr uint64_t GiB = 1ull << 30;

static void check_default_args(uint64_t ram, bool low_memory, size_t mib, const char* choice = "") {
    MemoryLayout layout(ram, low_memory, choice);
    assert(layout.budget == mib * MemoryLayout::MiB);
    assert(layout.argc == 1 && !std::strcmp(layout.argv[0], ""));
    assert(layout.argv[1] == nullptr);
}

int main() {
    check_default_args(0, false, 3285);
    check_default_args(7 * GiB - 1, false, 3285);
    check_default_args(7 * GiB, false, 3541);
    check_default_args(14 * GiB - 1, false, 3541);
    check_default_args(16 * GiB, true, 3285);
    check_default_args(16 * GiB, false, 3285, "4");
    check_default_args(8 * GiB, false, 3285, "4");
    check_default_args(8 * GiB, false, 3541, "6GB");
    check_default_args(0, false, 3285, "5");

    MemoryLayout six(16 * GiB, false, "6");
    assert(six.budget == 6 * GiB);
    assert(six.argc == 5 && six.argv[5] == nullptr && !std::strcmp(six.argv[0], ""));
    assert(!std::strcmp(six.argv[1], "/DefaultMemorySize:805306368"));
    assert(!std::strcmp(six.argv[2], "/PermanentMemorySize:704643072"));
    assert(!std::strcmp(six.argv[3], "/ResourceMemorySize:1879048192"));
    assert(!std::strcmp(six.argv[4], "/TempMemorySize:402653184"));

    MemoryLayout eight(0, true, "8");
    assert(eight.budget == 8 * GiB && eight.argc == 5);
    assert(!std::strcmp(eight.argv[3], "/ResourceMemorySize:2013265920"));

    for (auto ram : {14 * GiB, uint64_t{15606732} * 1024, 16 * GiB}) {
        MemoryLayout layout(ram, false);
        assert(layout.budget == 8 * GiB);
        assert(layout.argc == 5 && layout.argv[5] == nullptr);
        assert(!std::strcmp(layout.argv[0], ""));
        assert(!std::strcmp(layout.argv[1], "/DefaultMemorySize:1610612736"));
        assert(!std::strcmp(layout.argv[2], "/PermanentMemorySize:1610612736"));
        assert(!std::strcmp(layout.argv[3], "/ResourceMemorySize:2013265920"));
        assert(!std::strcmp(layout.argv[4], "/TempMemorySize:738197504"));
    }
}
