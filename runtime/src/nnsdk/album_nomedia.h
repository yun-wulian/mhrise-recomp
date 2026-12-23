#pragma once

#include <cstdio>
#include <string>
#include <unistd.h>

namespace nn::album {

inline void sync_capture_nomedia(const std::string& dir, bool hide_from_gallery) {
    const std::string marker = dir + "/.nomedia";
    if (hide_from_gallery) {
        if (FILE* f = std::fopen(marker.c_str(), "ab")) std::fclose(f);
    } else {
        unlink(marker.c_str());
    }
}

}  // namespace nn::album
