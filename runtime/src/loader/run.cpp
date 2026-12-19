#include "loader/run.h"

#include <dlfcn.h>
#include <pthread.h>
#include <signal.h>
#include <unistd.h>
#include <string>

#include <algorithm>
#include <atomic>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <cmath>
#include <fstream>
#include "nnsdk/ini.h"

#include "loader/crash.h"
#include "loader/imports.h"
#include "loader/nso.h"
#include "loader/probe.h"
#include "loader/tls.h"
#include "nnsdk/host.h"

// Después de nso.h: <link.h> define STB_WEAK y STT_OBJECT como macros.
#include <link.h>

namespace {

Module g_main, g_sdk;
std::atomic<bool> g_done{false};

[[noreturn]] void die(const std::string& msg) {
    fprintf(stdout, "error: %s\n", msg.c_str());
    fflush(stdout);
    exit(1);
}

// MainThreadStackSize del main.npdm (META, offset 0x1C).
uint32_t npdm_stack_size(const std::string& path) {
    std::ifstream f(path, std::ios::binary);
    char buf[0x20] = {};
    if (!f.read(buf, sizeof buf) || memcmp(buf, "META", 4) != 0) return 0;
    uint32_t v;
    memcpy(&v, buf + 0x1C, sizeof v);
    return v;
}

template <typename Fn>
Fn game_fn(const Module& m, const char* name) {
    const ElfSym* s = m.find_export(name);
    return s ? reinterpret_cast<Fn>(m.addr(s->value)) : nullptr;
}

// Rise 16.0.1 constructs its RE Engine window with literal dimensions, and
// sends another fixed size on an operation-mode change. Both feed SceneView.
double configure_game_window(Module& main, int width, int height) {
    if (width <= 0 || height <= 0 || !nnsdk::ini::on("aspect_stretch")) return 0;
    // Android can hand us the portrait surface while the activity is rotating.
    // RE chooses its window only once, so derive its landscape aspect in either order.
    const double aspect = double(std::max(width, height)) / std::min(width, height);
    auto extent = [aspect](int w, int h) {
        // The engine allocates a 1920x1080 presentation texture in both modes.
        const double scale = std::min({std::max(w / aspect, double(h)), 1920 / aspect, 1080.0});
        return std::pair{std::max(1, int(std::lround(scale * aspect))), std::max(1, int(std::lround(scale)))};
    };
    const auto [hw, hh] = extent(1280, 720);
    const auto [dw, dh] = extent(1920, 1080);
    struct Site { unsigned offset, reg, original; int value; };
    const Site sites[] = {
        {0x6b03988, 3, 720, hh}, {0x6b0398c, 2, 1280, hw},
        {0x6b03b50, 3, 1080, dh}, {0x6b03b54, 2, 1920, dw},
        {0x6bbdefc, 22, 1280, hw}, {0x6bbdf00, 24, 720, hh},
        {0x6bbde3c, 22, 1920, dw}, {0x6bbdc8c, 25, 1080, dh},
    };
    auto mov = [](unsigned reg, unsigned value) { return 0x52800000u | (value << 5) | reg; };
    for (const auto& s : sites)
        if (main.seg_off[0] != 0 || s.offset + 4 > main.seg_size[0] ||
            *reinterpret_cast<uint32_t*>(main.addr(s.offset)) != mov(s.reg, s.original)) {
            printf("[display] unsupported game window code; using native game aspect\n");
            return 0;
        }
    for (const auto& s : sites)
        *reinterpret_cast<uint32_t*>(main.addr(s.offset)) = mov(s.reg, s.value);
    printf("[display] Android %dx%d; RE window handheld %dx%d, docked %dx%d\n", width, height, hw, hh, dw, dh);
    // GUI rectangles are drawn in the rounded RE window before Android scales the frame.
    const bool docked = nnsdk::ini::on("dock_mode");
    const int window_width = docked ? dw : hw, window_height = docked ? dh : hh;
    return window_width * 9 != window_height * 16 ? double(window_width) / window_height : 0;
}

// Rise 16.0.1's AddOnContent worker thread (main+0x6c4c9bc) wakes every frame on
// PakMgr+0x420 but throttles its DLC mount/unmount queue to once per 1000 ms.
// With 251 DLCs processed in 64-item batches (1 initial scan + 4 mount + 4 unmount),
// boot "Checking add-on content" idles ~8-9 s waiting on that timer.
// Bypass the 1 s gate only while DLC work is queued (pending mount/unmount requests or
// an active beginMount scan), and keep the exact 1.0 s tick cadence once idle.
void configure_fast_dlc_mount(Module& main) {
    struct Patch {
        unsigned offset;
        uint32_t original;
        uint32_t replacement;
    };
    const Patch patches[] = {
        // Save GetSystemTickFrequency() (1.0 s in ticks) in callee-saved x28 instead of
        // converting to float ms; x28/w26/w27/d8 are unused outside this throttle check.
        {0x6c4ca54, 0x9e620008u, 0xaa0003fcu},  // scvtf d8, x0           -> mov  x28, x0
        {0x6c4ca94, 0xd2d0901cu, 0xd503201fu},  // mov   x28, #0x8480...  -> nop
        {0x6c4ca98, 0xf2e825dcu, 0xd503201fu},  // movk  x28, #0x412e...  -> nop
        {0x6c4cab4, 0x1e681808u, 0xd503201fu},  // fdiv  d8, d0, d8       -> nop
        // In-place 12-instruction replacement at 0x6c4cae4..0x6c4cb10 (target 0x6c4cb20);
        // x21 == PakMgr + 0x1868 on every path to loop top (0x6c4cad8).
        {0x6c4cae4, 0xcb160008u, 0xb97eaaa8u},  // ldr  w8, [x21, #0x3ea8]   (PakMgr+0x5710: pending mounts)
        {0x6c4cae8, 0x9e620100u, 0xb97ebaa9u},  // ldr  w9, [x21, #0x3eb8]   (PakMgr+0x5720: pending unmounts)
        {0x6c4caec, 0x9e670381u, 0x2a090108u},  // orr  w8, w8, w9
        {0x6c4caf0, 0x1e610800u, 0x35000188u},  // cbnz w8, 0x6c4cb20
        {0x6c4caf4, 0x1e680801u, 0xb85f82a8u},  // ldur w8, [x21, #-8]       (PakMgr+0x1860: beginMount list count)
        {0x6c4caf8, 0x9e790028u, 0x394002a9u},  // ldrb w9, [x21]            (PakMgr+0x1868: Mounted flag)
        {0x6c4cafc, 0x1e270341u, 0x7100013fu},  // cmp  w9, #0               (Mounted == 0?)
        {0x6c4cb00, 0x9e230100u, 0x7a400904u},  // ccmp w8, #0, #4, eq       (and beginMount count != 0?)
        {0x6c4cb04, 0x1e210800u, 0x540000e1u},  // b.ne 0x6c4cb20
        {0x6c4cb08, 0x1e270361u, 0xcb160008u},  // sub  x8, x0, x22          (elapsed_ticks = now - last_tick)
        {0x6c4cb0c, 0x1e212000u, 0xeb1c011fu},  // cmp  x8, x28              (elapsed_ticks >= freq?)
        {0x6c4cb10, 0x54000085u, 0x54000082u},  // b.hs 0x6c4cb20
    };
    for (const auto& p : patches)
        if (main.seg_off[0] != 0 || p.offset + 4 > main.seg_size[0] ||
            *reinterpret_cast<uint32_t*>(main.addr(p.offset)) != p.original) {
            printf("[dlc] unsupported AddOnContent code; keeping stock 1s polling\n");
            return;
        }
    for (const auto& p : patches) *reinterpret_cast<uint32_t*>(main.addr(p.offset)) = p.replacement;
    printf("[dlc] fast AddOnContent queue wake enabled\n");
}

// Orden de arranque del SDK: nninitStartup (monta el heap) antes de los constructores, luego nnMain.
// Al empezar cada hilo del juego (el principal y los de nn::os).
void game_thread_start() {
    install_thread_altstack();
    tls::thread_start();
}

void* game_thread(void*) {
    game_thread_start();
    using VoidFn = void (*)();
    if (auto startup = game_fn<VoidFn>(g_main, "nninitStartup")) {
        printf("→ nninitStartup\n");
        startup();
    }
    if (g_main.init) {
        // El DT_INIT del crt0 de Nintendo recorre él mismo el .init_array
        // (cuando __nnmusl_init_dso devuelve 0): no hay que correrlo otra vez.
        printf("→ DT_INIT (constructores)\n");
        reinterpret_cast<VoidFn>(g_main.addr(g_main.init))();
    } else {
        auto* ctors = reinterpret_cast<uint64_t*>(g_main.addr(g_main.init_array));
        size_t count = g_main.init_array_size / sizeof(uint64_t);
        printf("→ %zu constructores\n", count);
        for (size_t k = 0; k < count; k++)
            if (ctors[k] && ctors[k] != ~uint64_t{0}) reinterpret_cast<VoidFn>(ctors[k])();
    }
    printf("→ nnMain\n");
    game_fn<VoidFn>(g_main, "nnMain")();
    printf("nnMain volvió\n");
    g_done = true;
    return nullptr;
}

}  // namespace

// libunwind (el de nuestra libc++abi, la que lanza y captura por el juego) busca las tablas de cada pc con
// dl_iterate_phdr. main no es un ELF cargado por bionic: se le añade a la lista con su text y su .eh_frame_hdr
// (la tabla de búsqueda binaria de sus ~360k FDE), o una excepción del juego no cruzaría sus propios frames.
// Oculta: solo la ve el libunwind enlazado en este mismo binario.
extern "C" __attribute__((visibility("hidden"))) int dl_iterate_phdr(int (*cb)(dl_phdr_info*, size_t, void*),
                                                                    void* data) {
    using Fn = int (*)(int (*)(dl_phdr_info*, size_t, void*), void*);
    static const Fn real = reinterpret_cast<Fn>(dlsym(RTLD_NEXT, "dl_iterate_phdr"));
    if (int r = real(cb, data)) return r;
    if (!g_main.base || !g_main.eh_frame_hdr) return 0;
    ElfW(Phdr) ph[2] = {};
    ph[0].p_type = PT_LOAD;
    ph[0].p_vaddr = g_main.seg_off[0];
    ph[0].p_memsz = g_main.seg_size[0];
    ph[1].p_type = PT_GNU_EH_FRAME;
    ph[1].p_vaddr = g_main.eh_frame_hdr;
    ph[1].p_memsz = g_main.eh_frame_hdr_end - g_main.eh_frame_hdr;
    dl_phdr_info info{};
    info.dlpi_addr = reinterpret_cast<ElfW(Addr)>(g_main.base);
    info.dlpi_name = "main";
    info.dlpi_phdr = ph;
    info.dlpi_phnum = 2;
    return cb(&info, sizeof info, data);
}

#ifdef MHRISE_LUA_DEBUG
#include "loader/tdb_lua.h"
#include <filesystem>
#endif

int nier_run(const RunConfig& cfg) {
    install_crash_handler();
    std::string err;
    if (!init_imports(cfg.nnsdk, err)) die(err);
    if (!load_nso(cfg.exefs + "/main", g_main, err)) die(err);
    [[maybe_unused]] const double adaptive_aspect = configure_game_window(g_main, cfg.window_width, cfg.window_height);
    configure_fast_dlc_mount(g_main);
#ifdef MHRISE_LUA_DEBUG
    const char* rf_base = getenv("NIER_DATA");
    if (!rf_base || !*rf_base) rf_base = getenv("NIER_INTERNO");
    if (rf_base && *rf_base) {
        const auto scripts = std::filesystem::path(rf_base) / "reframework" / "autorun";
        run_tdb_autorun(g_main, scripts, adaptive_aspect);
    }
#endif
    bool have_sdk = load_nso(cfg.exefs + "/sdk", g_sdk, err);
    if (!have_sdk) printf("[aviso] sin sdk para las constantes: %s\n", err.c_str());
    register_module(&g_main);
    printf("main en %p (%.1f MB), %zu símbolos, %zu relocaciones\n", g_main.base, g_main.size / 1048576.0,
           g_main.symbols.size(), g_main.relocs.size());

    auto resolve = [&](const ElfSym& s) { return resolve_import(s, have_sdk ? &g_sdk : nullptr); };
    size_t player_update = 0;
#ifdef MHRISE_LUA_DEBUG
    if (rf_base && *rf_base)
        player_update = prepare_player_probe(g_main, std::filesystem::path(rf_base) / "reframework");
#endif
    if (!relocate(g_main, resolve, err) || !probe::install(g_main, err, player_update) || !tls::patch(g_main, err) ||
        !protect(g_main, err))
        die(err);
    report_imports(cfg.list_stubs);

    NnsdkHost host{};
    host.game_malloc = game_fn<void* (*)(size_t)>(g_main, "malloc");
    host.game_free = game_fn<void (*)(void*)>(g_main, "free");
    host.game_new = game_fn<void* (*)(size_t)>(g_main, "_Znwm");
    host.game_delete = game_fn<void (*)(void*)>(g_main, "_ZdlPv");
    host.thread_start = game_thread_start;
    host.tls_template = tls::set_template;
    host.make_stub = make_named_stub;
    host.watch_writes = watch_writes;
    host.native_window = cfg.native_window;
    host.input = cfg.input;
    host.window_state = cfg.window_state;
    host.text_input = cfg.text_input;
    host.ask_text = cfg.ask_text;
    host.main_base = g_main.base;
    host.main_size = g_main.size;
    host.main_text_size = (size_t{g_main.seg_off[0]} + g_main.seg_size[0] + 0xFFF) & ~size_t{0xFFF};
    memcpy(host.main_build_id, g_main.build_id, sizeof host.main_build_id);
    if (!host.game_malloc || !host.game_free || !host.game_new || !host.game_delete)
        die("main no exporta malloc/free/new/delete");
    reinterpret_cast<void (*)(const NnsdkHost*)>(nnsdk_symbol("nnsdk_attach"))(&host);
    if (cfg.rumble) {
        auto attach = reinterpret_cast<void (*)(NnsdkRumble*)>(nnsdk_symbol("nnsdk_attach_rumble"));
        if (attach) attach(cfg.rumble);
        else fprintf(stderr, "[hid] controller vibration unavailable in this renderer\n");
    }

    uint32_t stack = std::max<uint32_t>(npdm_stack_size(cfg.exefs + "/main.npdm"), 1 << 20);
    printf("hilo principal con %u KB de pila\n", stack / 1024);
    pthread_attr_t attr;
    pthread_attr_init(&attr);
    pthread_attr_setstacksize(&attr, stack);
    pthread_t thread;
    if (pthread_create(&thread, &attr, game_thread, nullptr) != 0) die("pthread_create");

    // Watchdog: cada watchdog_seconds vuelca dónde está el hilo principal, sin pararlo. En la
    // segunda instantánea vuelca además todos los hilos del juego, uno detrás de otro.
    auto list_threads = reinterpret_cast<int (*)(pthread_t*, int)>(nnsdk_symbol("nnsdk_list_threads"));
    // DEPURACIÓN: con el fichero <datos>/hilos se vuelcan todos los hilos del juego en ese momento (p. ej. uno que
    // gasta un núcleo entero) y se borra el fichero.
    const char* data = getenv("NIER_DATA");
    const std::string threads_request = std::string(data ? data : ".") + "/hilos";
    for (int tenths = 1, snapshots = 0; !g_done; tenths++) {
        usleep(100'000);
#ifdef MHRISE_LUA_DEBUG
        if (tenths % 10 == 0) poll_player_request();
#endif
        if (tenths % 10 == 0 && list_threads && access(threads_request.c_str(), F_OK) == 0) {
            unlink(threads_request.c_str());
            pthread_t others[64];
            int n = list_threads(others, 64);
            for (int k = 0; k < n; k++) {
                usleep(50'000);
                pthread_kill(others[k], SIGUSR2);
            }
        }
        if (cfg.watchdog_seconds <= 0 || tenths % (cfg.watchdog_seconds * 10) != 0) continue;
        pthread_kill(thread, SIGUSR2);
        if (++snapshots != 2 || !list_threads) continue;
        pthread_t others[64];
        int n = list_threads(others, 64);
        for (int k = 0; k < n; k++) {
            usleep(50'000);
            pthread_kill(others[k], SIGUSR2);
        }
    }
    pthread_join(thread, nullptr);
    return 0;
}
