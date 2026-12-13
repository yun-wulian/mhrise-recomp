#pragma once

#include <cstddef>
#include <cstdint>
#include <cstdio>
#include <string_view>

namespace nnsdk {

// Rise 16.0.1 reads the total in nninitStartup, then parses byte counts from
// the host arguments in nnMain. Keep these two decisions together for the run.
struct MemoryLayout {
    static constexpr size_t MiB = 1024 * 1024;
    static constexpr size_t retail = 3285 * MiB;
    size_t budget = retail;
    int argc = 1;
    // argv[0] must exist even without switches (main+0x6bddcdc).
    char program[1]{};
    char arguments[4][48]{};
    char* argv[6]{program};

    MemoryLayout(uint64_t ram, bool low_memory, std::string_view choice = {}) {
        if (choice == "4") return;
        if (choice == "6") {
            budget = 6144 * MiB;
            add("DefaultMemorySize", 768);
            add("PermanentMemorySize", 672);
            add("ResourceMemorySize", 1792);
            add("TempMemorySize", 384);
            return;
        }
        // Android reports usable physical RAM, less than the advertised capacity.
        if (choice != "8") {
            if (low_memory || ram < 7ull * 1024 * MiB) return;
            if (ram < 14ull * 1024 * MiB) {
                budget += 256 * MiB;
                return;
            }
        }
        budget = 8192 * MiB;
        // The NVN pool takes the remaining heap, capped at 2 GiB by Rise.
        add("DefaultMemorySize", 1536);
        add("PermanentMemorySize", 1536);
        add("ResourceMemorySize", 1920);
        add("TempMemorySize", 704);
    }

    MemoryLayout(const MemoryLayout&) = delete;
    MemoryLayout& operator=(const MemoryLayout&) = delete;

private:
    void add(const char* name, size_t mib) {
        auto& arg = arguments[argc - 1];
        std::snprintf(arg, sizeof arg, "/%s:%zu", name, mib * MiB);
        argv[argc++] = arg;
    }
};

}  // namespace nnsdk
