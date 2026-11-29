#pragma once

#include "nnsdk/nvn/flags.h"
#include "nvn_traductor_huella.h"
#include <sys/stat.h>
#include <cstdio>

namespace nvn {
// An optional, pre-seeded directory for a profiling build with a different translator.
// Choose once: background cache writers must use the same path for the whole process.
inline std::string translated_cache_path(const char* filename) {
    static const std::string root = [] {
        const char* data = std::getenv("NIER_DATA");
        const std::string base = data ? data : "/sdcard/NieR";
        if (NVN_FLAG("hunt_pace")) {
            char suffix[48];
            std::snprintf(suffix, sizeof suffix, "/hunt-cache-%016llx", (unsigned long long)NVN_TRADUCTOR_HUELLA);
            const std::string path = base + suffix;
            struct stat st{};
            if (stat(path.c_str(), &st) == 0 && S_ISDIR(st.st_mode)) {
                NVN_LOG("hunt cache: %s\n", path.c_str());
                return path;
            }
        }
        return base;
    }();
    return root + "/" + filename;
}
} // namespace nvn
