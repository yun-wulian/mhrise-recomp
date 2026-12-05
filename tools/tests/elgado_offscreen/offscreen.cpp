#include "loader/run.h"
#include "nnsdk/host.h"
#include <android/hardware_buffer.h>
#include <media/NdkImageReader.h>
#include <cstdio>
#include <dlfcn.h>
#include <thread>
#include <unistd.h>
#include <vector>

namespace {
NnsdkInput pad;

bool snapshot(AImage* image) {
    AHardwareBuffer* buffer = nullptr;
    if (AImage_getHardwareBuffer(image, &buffer) != AMEDIA_OK || !buffer) return false;
    AHardwareBuffer_Desc desc{};
    AHardwareBuffer_describe(buffer, &desc);
    if (desc.format != AHARDWAREBUFFER_FORMAT_R8G8B8A8_UNORM || desc.stride < desc.width) return false;
    void* pixels = nullptr;
    if (AHardwareBuffer_lock(buffer, AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, -1, nullptr, &pixels)) return false;
    FILE* output = fopen("snapshot.tmp", "wb");
    bool ok = output && fprintf(output, "P6\n%u %u\n255\n", desc.width, desc.height) > 0;
    std::vector<unsigned char> rgb(size_t(desc.width) * 3);
    for (unsigned y = 0; ok && y < desc.height; ++y) {
        const auto* row = static_cast<const unsigned char*>(pixels) + size_t(y) * desc.stride * 4;
        for (unsigned x = 0; x < desc.width; ++x)
            for (unsigned c = 0; c < 3; ++c) rgb[3*x+c] = row[4*x+c];
        ok = fwrite(rgb.data(), 1, rgb.size(), output) == rgb.size();
    }
    if (output && fclose(output)) ok = false;
    AHardwareBuffer_unlock(buffer, nullptr);
    return ok && rename("snapshot.tmp", "snapshot.ppm") == 0;
}

void consume(void*, AImageReader* reader) {
    AImage* image = nullptr;
    if (AImageReader_acquireLatestImage(reader, &image) != AMEDIA_OK || !image) return;
    static bool presented = false;
    if (!presented) {
        if (FILE* marker = fopen("presented", "w")) { fclose(marker); presented = true; }
    }
    if (access("snapshot.request", F_OK) == 0) {
        if (!snapshot(image)) fprintf(stderr, "OFFSCREEN snapshot failed\n");
        unlink("snapshot.request");
    }
    AImage_delete(image);
}
}

int main(int argc, char** argv) {
    if (argc != 2) { fprintf(stderr, "usage: offscreen DEVICE_EXEFS_DIRECTORY\n"); return 2; }
    setvbuf(stdout, nullptr, _IOLBF, 0);
    AImageReader* reader = nullptr;
    auto status = AImageReader_newWithUsage(1280, 720, AIMAGE_FORMAT_RGBA_8888,
        AHARDWAREBUFFER_USAGE_GPU_COLOR_OUTPUT | AHARDWAREBUFFER_USAGE_CPU_READ_RARELY, 4, &reader);
    if (status != AMEDIA_OK) { fprintf(stderr, "AImageReader creation failed (%d)\n", status); return 3; }
    AImageReader_ImageListener listener{nullptr, consume};
    ANativeWindow* window = nullptr;
    if (AImageReader_setImageListener(reader, &listener) != AMEDIA_OK ||
        AImageReader_getWindow(reader, &window) != AMEDIA_OK) return 4;
    void* loader = dlopen("./libnier.so", RTLD_NOW | RTLD_LOCAL);
    auto run = loader ? reinterpret_cast<int (*)(const RunConfig&)>(dlsym(loader, "_Z8nier_runRK9RunConfig")) : nullptr;
    if (!run) { fprintf(stderr, "offscreen loader error: %s\n", dlerror()); return 5; }
    std::thread([] {
        for (;;) {
            if (FILE* input = fopen("buttons", "r")) {
                unsigned long long bits;
                if (fscanf(input, "%llx", &bits) == 1) pad.buttons.store(bits, std::memory_order_relaxed);
                fclose(input);
            }
            usleep(15000);
        }
    }).detach();
    RunConfig config;
    config.exefs = argv[1]; config.nnsdk = "./libnnsdk.so"; config.watchdog_seconds = 0;
    config.native_window = window; config.input = &pad; config.window_width = 1280; config.window_height = 720;
    return run(config);
}
