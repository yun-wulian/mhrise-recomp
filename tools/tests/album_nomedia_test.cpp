#include "nnsdk/album_nomedia.h"

#include <cassert>
#include <cstdio>
#include <filesystem>
#include <fstream>

int main() {
    namespace fs = std::filesystem;
    const fs::path temp = fs::temp_directory_path() / "mhrise_album_nomedia_test";
    fs::remove_all(temp);
    fs::create_directories(temp);

    const fs::path sample_png = temp / "MHRise_20261223_160000.png";
    {
        std::ofstream out(sample_png, std::ios::binary);
        out << "PNG";
    }
    const fs::path marker = temp / ".nomedia";

    // Default (enabled): writes .nomedia without disturbing existing captures.
    nn::album::sync_capture_nomedia(temp.string(), true);
    assert(fs::exists(marker));
    assert(fs::exists(sample_png));

    // Idempotent when already enabled.
    nn::album::sync_capture_nomedia(temp.string(), true);
    assert(fs::exists(marker));

    // Disabled (no_album_nomedia = 1): removes .nomedia and keeps captures intact.
    nn::album::sync_capture_nomedia(temp.string(), false);
    assert(!fs::exists(marker));
    assert(fs::exists(sample_png));

    // Idempotent when already disabled, and can be re-enabled cleanly.
    nn::album::sync_capture_nomedia(temp.string(), false);
    assert(!fs::exists(marker));
    nn::album::sync_capture_nomedia(temp.string(), true);
    assert(fs::exists(marker));

    fs::remove_all(temp);
    std::puts("PASS album .nomedia default, disable, re-enable, capture preservation");
    return 0;
}
