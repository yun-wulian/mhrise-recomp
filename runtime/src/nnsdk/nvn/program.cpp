// SPDX-License-Identifier: GPL-3.0-or-later
// nvnProgram*: el motor usa un programa por etapa. Cada etapa trae su código (dirección de GPU =
// de CPU, dentro de un memory pool) y su sección de control. Al fijar los shaders se traducen a
// SPIR-V con el recompilador de Eden (runtime/recompiler) y se crea el VkShaderModule.
// Los que fallan se vuelcan a <datos>/shaders/ para estudiarlos con tools/shadertool.
// Las traducciones se guardan en nvn::spirv_cache (memoria y <datos>/spirv.bin): el mismo código con las mismas opciones
// no se vuelve a traducir, ni en esta partida ni en las siguientes con el mismo traductor.

#include <pthread.h>
#include <sys/resource.h>
#include <sys/stat.h>
#include <sys/uio.h>
#include <unistd.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <unordered_set>
#include <vector>

#include "nnsdk/nvn/commands.h"
#include "nnsdk/nvn/count_check.h"
#include "nnsdk/nvn/vertex_fetch.h"
#include "nnsdk/nvn/nvn.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/nvn/hunt_cache_path.h"
#include "nnsdk/nvn/objects.h"
#include "nnsdk/nvn/spirv_cache.h"
#include "nvn_shader.h"
#include "nvn_traductor_huella.h"  // NVN_TRADUCTOR_HUELLA (la genera runtime/recompiler/CMakeLists.txt)

namespace {

struct ShaderData {
    uint64_t code;        // dirección del código
    const void* control;  // sección de control
};

struct ProgramEntry {
    nvn::Program program;
    bool referenced = false;  // a recorded bind can now read program.stages under the executor lock
};
nvn::Objects<ProgramEntry> g_programs;
std::atomic<int> g_translated{0}, g_failed{0};
// DEPURACIÓN: huellas distintas traducidas. Si son muchas menos que las traducciones, el juego crea varios programas con
// el mismo código y cada uno se traduce (2,5-4 ms en NvnSubmit) y lleva sus propias pipelines (ver translate_stage).
std::mutex g_prints_mutex;
std::unordered_set<uint64_t> g_prints;
std::atomic<int64_t> g_translate_us{0};
std::atomic<int> g_cache_hits{0};
std::atomic<int64_t> g_cache_us{0};
std::atomic<int> g_opt_done{0}, g_opt_failed{0};  // traducciones pasadas por spirv-opt y las que no pudo
std::atomic<int64_t> g_opt_us{0};
// El hilo de la precarga (prefetch_loop): sus fallos no se cuentan ni se vuelcan (el código pudo cambiar o liberarse entre
// SetShaders y la traducción; el ejecutor lo vuelve a intentar al enlazarlo).
thread_local bool t_prefetch = false;
// translate_or_queue: only from the SPIR-V cache (translate_stage gives up on a miss, saying so in t_cache_missed)
thread_local bool t_cache_only = false, t_cache_missed = false;

// Cambia si cambia lo que entra en la clave de la caché (translation_key) o cómo se usa lo traducido.
// 2: Options::optimize_stages (spirv-opt).
// 3: butterflies by 1..3 in pixel shaders become quad swaps (runtime/eden: EmitShuffleButterfly).
// 4: Options::warp_barriers.
// 5: those quad swaps also where the other subgroup operations are off (ARM's driver).
// 6: tessellation control outputs always have an invocation ID.
constexpr uint32_t kKeyVersion = 6;

// <datos>/spirv.bin: se empieza a leer con el primer programa del juego, bastante antes de su primer draw.
// <datos>/no_spirv_cache al arrancar: sin fichero (y, en vivo, sin buscar ni guardar: se traduce todo como antes).
void open_spirv_cache() {
    static std::once_flag once;
    std::call_once(once, [] {
        if (NVN_FLAG("no_spirv_cache")) return;
        nvn::spirv_cache::global().open(nvn::translated_cache_path("spirv.bin"), NVN_TRADUCTOR_HUELLA);
    });
}

// Copia hasta size bytes sin caerse si la memoria se acaba antes (devuelve lo copiado).
size_t safe_copy(void* dst, const void* src, size_t size) {
    iovec local{dst, size}, remote{const_cast<void*>(src), size};
    ssize_t n = process_vm_readv(getpid(), &local, 1, &remote, 1, 0);
    return n > 0 ? static_cast<size_t>(n) : 0;
}

void dump_code(uint64_t code, const std::string& name) {
    const char* data = getenv("NIER_DATA");
    std::string dir = std::string(data ? data : "/sdcard/NieR") + "/shaders";
    mkdir(dir.c_str(), 0775);
    std::vector<uint8_t> buf(64 * 1024);
    size_t n = safe_copy(buf.data(), reinterpret_cast<const void*>(code), buf.size());
    if (FILE* f = fopen((dir + "/" + name + ".code").c_str(), "wb")) {
        fwrite(buf.data(), 1, n, f);
        fclose(f);
    }
}

// Hasta dónde se puede leer código: el final del memory pool que lo contiene.
size_t code_bound(uint64_t address) {
    size_t bound = 0;
    nvn::g_memory_pools.find_if([&](const void*, const nvn::MemoryPool& p) {
        auto start = reinterpret_cast<uint64_t>(p.storage);
        if (address < start || address >= start + p.size) return false;
        bound = start + p.size - address;
        return true;
    });
    return bound;
}

// Dónde acaba el código: donde empiezan sus constantes, code + control[0x700]. También sin constantes (c1 vacía: en la
// sección de control 0x700 == 0x704, ensure_translated no le pone constants): en MH Rise son el 39 % de los shaders
// volcados (266 de 680, casi todos los vertex y muchos compute), que antes no tenían huella (0) ni clave de la caché de
// SPIR-V y se volvían a traducir siempre, en cada programa repetido y en cada partida (segunda partida con la caché, 4-11:
// 824 de 1700 etapas no salieron de ella). Lo que el traductor lee acaba ahí: con todo lo de detrás cambiado al azar, los
// 680 shaders volcados salen iguales (comprobado en el Mac con el traductor de este commit). 0 si no se sabe (sin sección
// de control).
size_t code_length(const nvn::ProgramStage& stage) {
    if (stage.constants > stage.code) return static_cast<size_t>(stage.constants - stage.code);
    if (!stage.control) return 0;
    uint32_t begin = 0;
    memcpy(&begin, static_cast<const uint8_t*>(stage.control) + 0x700, 4);
    return begin <= 0x100000 ? begin : 0;
}

// Huella del código de un shader (FNV-1a hasta donde empiezan sus constantes): identifica el programa entre partidas.
// bound: hasta dónde se puede leer (code_bound).
uint64_t code_print(const nvn::ProgramStage& stage, size_t bound) {
    const size_t n = code_length(stage);
    if (!n || n > bound) return 0;
    const auto* p = reinterpret_cast<const uint8_t*>(stage.code);
    uint64_t h = 0xcbf29ce484222325ULL;
    for (size_t k = 0; k < n; k++) h = (h ^ p[k]) * 0x100000001b3ULL;
    return h;
}

// ¿Está la huella en <datos>/<file>? Una huella hexadecimal por línea, o "*": todas. Cada lista se lee una vez.
bool listed_in(const char* file, uint64_t print) {
    static std::mutex m;
    static std::unordered_map<std::string, std::vector<uint64_t>> lists;
    std::lock_guard lock(m);
    auto [it, fresh] = lists.try_emplace(file);
    if (fresh) {
        const char* data = getenv("NIER_DATA");
        if (FILE* f = fopen((std::string(data ? data : ".") + "/" + file).c_str(), "r")) {
            char line[64];
            while (fgets(line, sizeof line, f)) it->second.push_back(line[0] == '*' ? ~0ULL : strtoull(line, nullptr, 16));
            fclose(f);
        }
    }
    for (uint64_t x : it->second)
        if (x == print || x == ~0ULL) return true;
    return false;
}

// Compute con switch que se traducen con sus tablas de c1 a pesar de todo: los de <datos>/with_c1.
bool c1_allowed(uint64_t print) { return listed_in("with_c1", print); }

// Fast Maxwell ISA scan for BRX (0xE25x) / JMX (0xE20x) indirect branches and stage detection
// before invoking Eden, so BRX stages hash directly to their optimized spirv_cache key and can
// be selectively prewarmed in the background without translating all ~6000 registered shaders.
bool detect_stage_and_brx(const uint8_t* code, size_t code_end, size_t bound, uint32_t magic, bool compute_hint,
                          uint32_t compute_code_offset, nvnshader::Stage* out_stage, bool* out_has_brx) {
    *out_has_brx = false;
    if (!code || !code_end || code_end > bound || bound < 4) return false;
    uint32_t start = 0;
    if (magic == nvnshader::kNvnComputeCodeMagic || (magic != nvnshader::kNvnCodeMagic && compute_hint)) {
        *out_stage = nvnshader::Stage::Compute;
        start = compute_code_offset & ~7u;
    } else if (magic == nvnshader::kNvnCodeMagic) {
        if (bound < nvnshader::kNvnHeaderSize + 0x50) return false;
        uint32_t common0 = 0;
        memcpy(&common0, code + nvnshader::kNvnHeaderSize, 4);
        const uint32_t type = (common0 >> 10) & 0xFu;
        if (type < 1 || type > 5) return false;
        *out_stage = static_cast<nvnshader::Stage>(type - 1);
        start = nvnshader::kNvnHeaderSize + 0x50;
    } else {
        return false;
    }
    for (uint32_t off = start; off + 8 <= code_end; off += 8) {
        if ((off & 31u) == 0) continue;  // Maxwell 32-byte bundle scheduling control word
        uint64_t insn = 0;
        memcpy(&insn, code + off, 8);
        const uint64_t op12 = insn & 0xFFF0'0000'0000'0000ULL;
        if (op12 == 0xE250'0000'0000'0000ULL || op12 == 0xE200'0000'0000'0000ULL) {
            *out_has_brx = true;
            break;
        }
    }
    return true;
}

void finish_translation(const nvn::spirv_cache::Key& key);
struct AsyncKeyClaim {
    std::optional<nvn::spirv_cache::Key> key;
    AsyncKeyClaim() = default;
    explicit AsyncKeyClaim(const nvn::spirv_cache::Key& k) : key(k) {}
    AsyncKeyClaim(AsyncKeyClaim&& other) noexcept : key(other.key) { other.key.reset(); }
    AsyncKeyClaim& operator=(AsyncKeyClaim&& other) noexcept {
        if (this != &other) {
            if (key) finish_translation(*key);
            key = other.key;
            other.key.reset();
        }
        return *this;
    }
    AsyncKeyClaim(const AsyncKeyClaim&) = delete;
    AsyncKeyClaim& operator=(const AsyncKeyClaim&) = delete;
    ~AsyncKeyClaim() {
        if (key) finish_translation(*key);
    }
};
AsyncKeyClaim await_inflight_translation(const nvn::spirv_cache::Key& key);

// Etapas cuyo SPIR-V pasa por el optimizador de SPIRV-Tools (nvnshader::Options::optimize_stages; recompiler/spirv_opt.cpp:
// el -O de spirv-opt sin tocar la interfaz ni los bindings). El driver de Qualcomm compila mal el flujo con banderas que
// deja Eden al deshacer un BRX (el skinning de la cara del cazador, 793657b4, tomaba el caso de los pesos a cero) y con
// -O sale bien. Los compute; con <datos>/spirv_opt_all, todas las etapas. <datos>/no_spirv_opt: ninguna, como antes.
// Se miran una vez, con el primer shader (al arrancar): van en la clave de la caché, así que cambiarlos solo retraduce.
// Mesa's drivers (Turnip, PanVK) compile Eden's flag-based flow fine: there only compute shaders with a BRX go through
// spirv-opt (the BRX rule below), not every compute. spirv-opt on a new compute shader froze the game for seconds the
// first time an attack or effect used it (4 shaders, 4.3 s on an A725 with Turnip). <data>/spirv_opt_compute: every
// compute shader again, as before.
bool mesa_driver() {
    static const bool yes = [] {
        nvn::VkContext* c = nvn::vk();
        if (!c) return false;
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        if (vkGetPhysicalDeviceProperties2) vkGetPhysicalDeviceProperties2(c->gpu, &p2);
        switch (driver.driverID) {
            case VK_DRIVER_ID_MESA_TURNIP:
            case VK_DRIVER_ID_MESA_PANVK:
            case VK_DRIVER_ID_MESA_RADV:
            case VK_DRIVER_ID_MESA_LLVMPIPE:
            case VK_DRIVER_ID_INTEL_OPEN_SOURCE_MESA:
                return true;
            default:
                return false;
        }
    }();
    return yes;
}

uint32_t spirv_opt_stages() {
    static const uint32_t stages = [] {
        uint32_t s = mesa_driver() && !NVN_FLAG("spirv_opt_compute") ? 0 : 1u << static_cast<uint32_t>(nvnshader::Stage::Compute);
        if (NVN_FLAG("no_spirv_opt")) s = 0;
        else if (NVN_FLAG("spirv_opt_all")) s = 0x3F;
        NVN_LOG("spirv-opt: %s\n", NVN_FLAG("no_spirv_opt") ? "apagado (no_spirv_opt)" : s == 0x3F ? "todas las etapas (spirv_opt_all)"
                                    : s ? "compute" : "shaders with a BRX only (Mesa driver)");
        return s;
    }();
    return stages;
}

// Lo que hizo spirv-opt con una traducción recién hecha (las de la caché no lo dicen): cuenta, y una línea por huella.
void note_spirv_opt(uint64_t print, const nvnshader::Translated& t) {
    if (!t.spirv_opt) return;
    (t.spirv_opt > 0 ? g_opt_done : g_opt_failed)++;
    g_opt_us += t.spirv_opt_us;
    if (!NVN_FLAG("verbose_log")) return;
    static std::mutex m;
    static std::unordered_set<uint64_t> seen;
    {
        std::lock_guard lock(m);
        if (!seen.insert(print).second) return;
    }
    if (t.spirv_opt > 0)
        NVN_LOG("shader %016llx (%s): spirv-opt, %u → %zu palabras en %.1f ms\n", static_cast<unsigned long long>(print),
                nvnshader::stage_name(t.stage), t.spirv_opt_from, t.spirv.size(), t.spirv_opt_us / 1000.0);
    else
        NVN_LOG("shader %016llx (%s): spirv-opt no pudo (%s, %.1f ms); queda el SPIR-V de Eden\n",
                static_cast<unsigned long long>(print), nvnshader::stage_name(t.stage), t.spirv_opt_error.c_str(),
                t.spirv_opt_us / 1000.0);
}

// Compute cuyas barreras "en flujo condicional" están en bucles uniformes (el mismo número de vueltas en todo el grupo,
// sin returns antes: Eden las marca solo por estar dentro del bucle): dejarlas es lo correcto, y sin ellas la memoria
// compartida queda en carrera entre los waves de 64 del Adreno. Se dejan siempre, sin <datos>/keep_barrier (que sigue
// valiendo para otras huellas). La traducción sin ellas se guarda en ProgramStage::stripped_module: cada una tiene su
// interruptor en vivo para volver a ella, y <datos>/no_uniform_barrier las vuelve todas.
// - 4be66a3c6a29b5be: la exposición automática (grupo de 1024, dispatch 1 1 1 tras el histograma 7 4 1 del 60x33).
//   Suma prefija Hillis-Steele de los 1024 bins en memoria compartida (paso 1, 2, 4… 512: leer el vecino, barrera,
//   escribir, barrera; la salida del bucle solo depende del paso), primer bin B con acumulado > total·c3[6], medida =
//   c3[2]·c3[3]^((B − 0,5)/1024) media con las 8 anteriores (s2: exposición + 8 medidas) y exposición = 1/media. Sin las
//   dos barreras del bucle los 16 waves suman a destiempo: en Kamura de día B salía ~704 (medida 0,827, exposición 1,21)
//   cuando el 91 % del 60x33 está bajo c3[2] = 0,15 (B = 0, exposición 6,67). El tonemap usa s0·ubo1[0] (EV de la escena
//   en el ubo1 del vertex shader: 0,574 en Kamura), así que salía 0,69 en vez de 3,83: unas 5,5 veces más oscuro. El
//   título no lo nota (rango [1, 1]: exposición 1) y la selección de personaje tampoco (no mide: usa la última
//   exposición, con EV 4).
// - acb571ff14d6945f: reducciones en árbol de 8 pasos (grupo de 256, min/max de floats en memoria compartida, una
//   barrera por vuelta, dos bucles con contador de 7 a 0). Mismo defecto; qué calcula aún sin confirmar.
struct UniformBarrierShader {
    uint64_t print;
    const char* name;  // para el log
};
constexpr UniformBarrierShader kUniformBarrierShaders[] = {
    {0x4be66a3c6a29b5beull, "exposición automática (no_exposure_barrier)"},
    {0xacb571ff14d6945full, "reducción de 256 (no_reduction_barrier)"},
};

int uniform_barrier_entry(uint64_t print) {
    for (size_t k = 0; k < std::size(kUniformBarrierShaders); k++)
        if (kUniformBarrierShaders[k].print == print) return static_cast<int>(k);
    return -1;
}

// Clave de la caché: todo lo que decide la traducción. El código hasta sus constantes (lo que hay tras ellas no es del
// programa), las constantes que se le dan (c1), las opciones (las del dispositivo y los interruptores incluidos) y las
// listas y variables de depuración que la cambian. Sin sección de control no se sabe dónde acaba el código: sin clave.
bool translation_key(const nvn::ProgramStage& stage, size_t bound, const nvnshader::Options& o, bool keep_barriers,
                     nvn::spirv_cache::Key& key) {
    const size_t n = code_length(stage);
    if (!n || n > bound) return false;
    nvn::spirv_cache::Hasher h;
    h.u32(kKeyVersion);
    h.u64(n);
    h.bytes(reinterpret_cast<const void*>(stage.code), n);
    h.u32(o.spirv_version);
    h.u32(o.texture_bound_buffer);
    h.u32(o.convert_depth_mode);
    h.u32(o.compute_code_offset);
    h.u32(o.compute_hint);
    for (uint32_t w : o.workgroup) h.u32(w);
    h.u32(o.shared_memory);
    h.u32(o.local_memory);
    h.u32(o.bindless_arrays);
    h.u32(o.nonuniform_indexing);
    h.u64(o.previous_stores);
    h.u32(static_cast<uint32_t>(o.input_topology));
    if (o.input_types) h.u32(0x54495053), h.u64(o.input_types);  // (solo con atributos enteros: las claves de siempre no cambian)
    h.u32(o.subgroup_size);
    h.u32(o.subgroup_stages);
    h.u32(o.subgroup_operations);
    h.u32(o.broken_subgroup_shuffle);
    h.u32(o.broken_unreachable);
    if (o.broken_pack_half) h.u32(0x48414C34);  // (only where it's on; 3: F2F.F16.F32 through it too; 4: the point size)
    if (o.demote_reorder) h.u32(0x44454D4F);  // (only where it's on: other GPUs keep their keys)
    if (o.warp_barriers) h.u32(0x57415250);  // (only where it's on: other GPUs keep their keys)
    if (!o.multi_viewport) h.u32(0x4D56);  // (solo sin multiViewport: las claves de siempre no cambian)
    h.u32(o.shared_to_local);
    h.u32(o.optimize_stages);
    h.u32(o.constants ? o.constants_size : ~0u);
    if (o.constants) h.bytes(o.constants, o.constants_size);
    h.u32(keep_barriers);
    const char* no_discard = getenv("NIER_SIN_DESCARTE");
    h.u32(no_discard && *no_discard);
    key = h.key();
    return true;
}

// bound: hasta dónde se puede leer el código; 0, el final de su memory pool (la precarga traduce una copia suya).
// El driver propio de Qualcomm en una Adreno de la serie 7 u 8 ("Adreno (TM) 730"; Turnip dice "Turnip Adreno (TM) …")
bool qualcomm_7xx_stock() {
    static const bool yes = [] {
        nvn::VkContext* c = nvn::vk();
        if (!c || c->props.vendorID != 0x5143) return false;
        const char* name = c->props.deviceName;
        // By the driver's id when it tells us: some Turnip builds for the A8xx keep Qualcomm's name ("Adreno (TM) 830v1"),
        // and took the stock driver's workaround, which cost every shader its fixed sampler (no shadows on the A8xx).
        VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
        VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2, &driver};
        if (vkGetPhysicalDeviceProperties2) vkGetPhysicalDeviceProperties2(c->gpu, &p2);
        const bool stock = driver.driverID ? driver.driverID == VK_DRIVER_ID_QUALCOMM_PROPRIETARY
                                           : strncmp(name, "Adreno", 6) == 0;
        const char* digits = strpbrk(name, "0123456789");
        const bool newer = digits && (digits[0] == '7' || digits[0] == '8');
        if (stock && newer)
            NVN_LOG("bindless arrays: %s on Qualcomm's driver, off by default (<datos>/bindless_arrays turns them on)\n",
                    name);
        return stock && newer;
    }();
    return yes;
}

// safe: el nivel de traducción prudente (nvn::safe_variant; 0, la de siempre). input_types: los de los atributos de un
// vertex shader (nvnshader::Options; nvn::vertex_variant)
enum class TranslationWork { Module, PopulateCache, FindMissing };
bool translate_stage(nvn::ProgramStage& out, uint64_t previous_stores = ~0ull, int input_topology = 0, size_t bound = 0,
                     int safe = 0, uint64_t input_types = 0, TranslationWork work = TranslationWork::Module) {
    if (!bound) bound = code_bound(out.code);
    if (!bound) {
        if (!t_prefetch) NVN_LOG("shader en 0x%llx fuera de cualquier memory pool\n", static_cast<unsigned long long>(out.code));
        return false;
    }
    auto start = std::chrono::steady_clock::now();
    nvnshader::Options options;
    options.convert_depth_mode = nvn::g_depth_mode == 0;
    if (out.control) {  // compute: inicio del código (+0x708), workgroup (+0x748) y memoria compartida (+0x754)
        const auto* control = static_cast<const uint8_t*>(out.control);
        memcpy(&options.compute_code_offset, control + 0x708, 4);
        memcpy(options.workgroup, control + 0x748, 12);
        memcpy(&options.shared_memory, control + 0x754, 4);
        // Más memoria compartida de la que admite la GPU (la Switch da 48 KB; las Mali, 32): recortada al máximo, como
        // Eden en las Mali y las Adreno. Sin recortar, la pipeline no es válida.
        if (nvn::VkContext* c = nvn::vk(); c && options.shared_memory > c->props.limits.maxComputeSharedMemorySize) {
            NVN_LOG("compute: %u KB of shared memory, the GPU allows %u KB: clamped\n", options.shared_memory / 1024,
                    c->props.limits.maxComputeSharedMemorySize / 1024);
            options.shared_memory = c->props.limits.maxComputeSharedMemorySize;
        }
        for (uint32_t& w : options.workgroup) w = std::max(w, 1u);
        uint32_t stage = 0;
        memcpy(&stage, control + 0x714, 4);
        options.compute_hint = stage == 5;
    }
    // c1 (constantes tras el código): Eden lee de ahí las tablas de salto de los BRX (switch del shader). En los shaders
    // gráficos sí: sin ellas los casos no se traducen y el valor del switch queda con basura (la piel mojada de 2B y 9S,
    // con el azul a 13000-64512 y un halo de bloom enorme). En compute no: el único con switch que hemos visto (huella
    // 3e672e96e2eb85c5, un evaluador de curvas de 12 casos) con sus casos colgaba la GPU (en la demo del título, al
    // cargar las Ruinas, en combate) y sus resultados salían magenta (menú, salpicaduras, objetos resaltados). Sin
    // tablas cae siempre en el mismo camino, como hasta ahora. <datos>/with_c1 añade huellas (o "*": todos).
    uint32_t magic = 0;
    memcpy(&magic, reinterpret_cast<const void*>(out.code), 4);
    // Los compute de MH Rise no llevan la cabecera y sí usan sus tablas de c1: el skinning de los personajes es un compute
    // con switch y sin tablas los cuerpos desaparecen (solo quedaba el pelo). La excepción de NieR no aplica a ellos.
    const bool compute = magic == nvnshader::kNvnComputeCodeMagic;
    const uint64_t print = code_print(out, bound);
    out.print = print;
    if (NVN_FLAG("verbose_log")) {
        std::lock_guard lock(g_prints_mutex);
        g_prints.insert(print);
    }
    if (out.constants && (!compute || c1_allowed(print))) {
        options.constants = reinterpret_cast<const uint8_t*>(out.constants);
        options.constants_size = out.constants_size;
    }
    options.previous_stores = previous_stores;
    options.input_topology = input_topology;
    options.input_types = input_types;
    if (nvn::VkContext* c = nvn::vk()) {
        options.subgroup_size = c->subgroup.subgroupSize;
        // Subgroups smaller than the Switch's warp of 32 (Mali: 16): barriers for the compute shaders of one warp that
        // count on lockstep (Options::warp_barriers). Mining and attacks hung a Dimensity 8300's GPU on a5411674ebfff7ec
        // (32 invocations, counts read back from shared memory with no barrier: the loops ran on garbage).
        // <datos>/no_warp_barriers at translation (at start-up): without them, as before.
        options.warp_barriers = c->subgroup.subgroupSize < 32 && !NVN_FLAG("no_warp_barriers");
        options.subgroup_stages = c->subgroup.supportedStages;
        options.subgroup_operations = c->subgroup.supportedOperations;
        // Subgrupos más pequeños que el warp de 32 de Maxwell (las Mali Valhall: 16): Eden solo sabe de iguales o mayores,
        // y un voto o un ballot del juego vería medio warp (un bucle que espera a que todo el warp acabe puede no salir).
        // Ahí, sin operaciones de subgrupo: Eden emula los votos como si cada invocación fuera su propio warp.
        // <datos>/short_subgroups al traducir: las del dispositivo, como antes. PanVK (Mesa) las da bien con 16: con ellas
        // la escena sale entera y sin ellas faltaba el suelo (la emulación de Eden pierde las derivadas de los quads);
        // ahí van por defecto, y <datos>/no_short_subgroups las quita. Los cortes de 700 ms eran del driver de ARM.
        static const bool panvk = [c] {
            VkPhysicalDeviceDriverProperties driver{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_DRIVER_PROPERTIES};
            VkPhysicalDeviceProperties2 p2{VK_STRUCTURE_TYPE_PHYSICAL_DEVICE_PROPERTIES_2};
            p2.pNext = &driver;
            if (vkGetPhysicalDeviceProperties2) vkGetPhysicalDeviceProperties2(c->gpu, &p2);
            return driver.driverID == VK_DRIVER_ID_MESA_PANVK;
        }();
        // El driver de ARM sin draw-indirect-count (Dimensity 720): sin ellas el culling de la GPU da cuentas malas y,
        // con exact draw counts, faltaba el suelo; con ellas salía bien. Ahí también por defecto.
        const bool old_arm = !c->draw_indexed_indirect_count && c->props.vendorID == 0x13B5;
        const bool short_ok = NVN_FLAG("short_subgroups") || ((panvk || old_arm) && !NVN_FLAG("no_short_subgroups"));
        if (options.subgroup_size < 32 && !short_ok) {
            static bool logged = false;
            if (!logged) {
                logged = true;
                NVN_LOG("subgroups of %u (under the warp of 32): no subgroup operations in shaders%s\n",
                        options.subgroup_size, NVN_FLAG("no_quad_derivatives") ? "" : " but quad swaps");
            }
            // Quad operations are the exception: a quad is 4 invocations on any GPU, so the game's hand-made
            // derivatives (SHFL.BFLY by 1 and 2 in about 80 scenery pixel shaders) still work. Without them Eden's
            // fallback returns each pixel's own value and every slope comes out zero (the same loss that left PanVK
            // without ground). <data>/no_quad_derivatives: nothing, as before.
            constexpr uint32_t kBasic = 0x1, kQuad = 0x80;
            options.subgroup_operations &= NVN_FLAG("no_quad_derivatives") ? 0u : (kBasic | kQuad);
        }
        // Como Eden con el driver propietario de Qualcomm (vendorID 0x5143): shuffle con índice dinámico emulado.
        // <datos>/no_shuffle_qualcomm al traducir (al arrancar): el OpGroupNonUniformShuffle de siempre.
        options.broken_subgroup_shuffle = c->props.vendorID == 0x5143 && !NVN_FLAG("no_shuffle_qualcomm");
        // <datos>/no_return_qualcomm al traducir (al arrancar): el OpUnreachable de siempre.
        // En las Mali (vendorID 0x13B5: el driver de ARM y PanVK) también: nunca se ejecuta, y sus compiladores son los
        // que menos hemos podido probar con el skinning de la cara (el caso que se cuelga en el 512.8xx).
        // <datos>/no_return_mali: el OpUnreachable de siempre en ellas.
        options.broken_unreachable = (c->props.vendorID == 0x5143 && !NVN_FLAG("no_return_qualcomm")) ||
                                     (c->props.vendorID == 0x13B5 && !NVN_FLAG("no_return_mali"));
        // ARM's older drivers (no draw-indirect-count, as for short subgroups): packHalf2x16 in vertex stages from integer
        // operations, and plain f32-to-f16 conversions through them. A Mali-G68's and a G57's (Vulkan 1.1.177) aborted
        // the game compiling either; the G615's newer driver compiles it fine
        // and keeps its single instruction. <data>/pack_half_fix forces it on any Mali, <data>/no_pack_half_fix turns it off.
        options.broken_pack_half = c->props.vendorID == 0x13B5 && !NVN_FLAG("no_pack_half_fix") &&
                                   (NVN_FLAG("pack_half_fix") || !c->draw_indexed_indirect_count);
        static bool pack_half_logged = false;
        if (c->props.vendorID == 0x13B5 && !pack_half_logged && (pack_half_logged = true))
            NVN_LOG("Mali f16 fix (packHalf2x16 and f32-to-f16 in vertex stages as integer operations): %s\n",
                    options.broken_pack_half ? "on" : "off");
        // Samsung's Xclipse (vendor 0x144D, AMD RDNA inside) and AMD (0x1002): discards moved to the end, as Eden does
        // for them. <data>/no_demote_reorder at translation: as before; <data>/demote_reorder forces it on any GPU.
        options.demote_reorder = NVN_FLAG("demote_reorder") ||
                                 ((c->props.vendorID == 0x144D || c->props.vendorID == 0x1002) && !NVN_FLAG("no_demote_reorder"));
        // <datos>/no_nonuniform al traducir: sin la decoración NonUniform (si el driver se lleva mal con ella).
        options.nonuniform_indexing = c->nonuniform_sampled && !NVN_FLAG("no_nonuniform");
        options.multi_viewport = c->multi_viewport;
    }
    // Bindless de los uniform buffers del juego (arrays hasta el final del cbuf, máscara y sampler fijo del handle; ver
    // nvnshader::Options). <datos>/no_bindless_arrays al traducir (al arrancar): como antes; los arrays que ya hacía Eden
    // siguen en el set 1. <datos>/no_bindless apaga la resolución en vivo.
    // Auto: sin ellos con el driver propio de Qualcomm en las Adreno 7xx y posteriores (Turnip se presenta como "Turnip
    // Adreno"): el 512.863 de una Adreno 730 rechazaba (VK_ERROR_UNKNOWN) casi todos los pixel shaders que indexan esos
    // arrays, el 94 % de los que fallaban frente al 55 % de todos, con NonUniform o sin él. En la Adreno 650 (512.746),
    // donde se hicieron, van bien. <datos>/bindless_arrays: con ellos siempre (el menú de opciones: Gráficos).
    options.bindless_arrays = !NVN_FLAG("no_bindless_arrays") && (NVN_FLAG("bindless_arrays") || !qualcomm_7xx_stock());
    // Memoria compartida privada de cada invocación (spill del compilador de NVN) a memoria local: el skinning de la cara
    // (793657b4f1e65631) salía NaN en el Adreno con esos stores a Workgroup en los casos de su switch.
    // <datos>/no_private_shared al traducir (al arrancar): se queda en Workgroup, como antes.
    options.shared_to_local = !NVN_FLAG("no_private_shared");
    // spirv-opt (spirv_opt_stages). <datos>/no_spirv_opt_prints: sin él para esas huellas (una por línea), para aislar
    // un shader que salga mal.
    options.optimize_stages = spirv_opt_stages();
    const bool opt_blocked = listed_in("no_spirv_opt_prints", print);
    if (options.optimize_stages && opt_blocked) options.optimize_stages = 0;
    if (!opt_blocked && !NVN_FLAG("no_spirv_opt") && !NVN_FLAG("no_spirv_opt_brx")) {
        nvnshader::Stage pre_stage = nvnshader::Stage::Vertex;
        bool pre_brx = false;
        if (detect_stage_and_brx(reinterpret_cast<const uint8_t*>(out.code), code_length(out), bound, magic,
                                 options.compute_hint, options.compute_code_offset, &pre_stage, &pre_brx) &&
            pre_brx) {
            options.optimize_stages |= (1u << static_cast<uint32_t>(pre_stage));
        }
    }
    // Traducción prudente (safe_variant): lo que más se ha visto que rompe los compiladores de los drivers, quitado por
    // pasos. Todo entra en la clave de la caché (cada nivel es su propia entrada).
    if (safe >= 1) options.nonuniform_indexing = false;
    if (safe >= 2) options.optimize_stages = 0x3F;
    if (safe >= 3) options.subgroup_operations = 0;
    // Barreras de grupo dentro de un if o un bucle: Eden las quita (una barrera que no todos alcanzan cuelga la GPU),
    // pero sin ellas la memoria compartida queda en carrera. Se dejan en las de kUniformBarrierShaders (bucles uniformes)
    // y en las de <datos>/keep_barrier (huellas o "*"). De las primeras también se guarda la traducción sin ellas
    // (stripped), para sus interruptores en vivo (use_stripped_module); en la caché, con su propia clave (keep = false).
    const int barrier_entry = uniform_barrier_entry(print);
    const bool keep = barrier_entry >= 0 || listed_in("keep_barrier", print);
    out.uniform_barrier_entry = static_cast<int8_t>(barrier_entry);
    open_spirv_cache();
    nvn::spirv_cache::Key key, stripped_key;
    const bool cacheable = !NVN_FLAG("no_spirv_cache") && translation_key(out, bound, options, keep, key);
    if (work == TranslationWork::FindMissing) {
        if (!cacheable || !nvn::spirv_cache::global().known_missing(key)) return false;
        out.cache_key = key;
        return true;
    }
    AsyncKeyClaim inflight_claim;
    if (cacheable && !t_prefetch && !t_cache_only && work == TranslationWork::Module)
        inflight_claim = await_inflight_translation(key);
    // La clave de la traducción sin barreras: la que se guarda de las de la lista y la que queda si con ellas no se puede.
    const bool stripped_cacheable = cacheable && keep && translation_key(out, bound, options, false, stripped_key);
    const bool cached = cacheable && nvn::spirv_cache::global().find(key, out.shader);
    if (!cached && t_cache_only) {
        // The executor needs the stage slot before a translation is available. The
        // graphics SPH encodes vertex through fragment as 1..5, in Stage order.
        if (cacheable && magic == nvnshader::kNvnCodeMagic && bound >= nvnshader::kNvnHeaderSize + 4) {
            uint32_t common0;
            memcpy(&common0, reinterpret_cast<const void*>(out.code + nvnshader::kNvnHeaderSize), sizeof common0);
            const unsigned type = (common0 >> 10) & 15;
            if (type >= 1 && type <= 5) {
                out.shader.stage = static_cast<nvnshader::Stage>(type - 1);
                out.cache_key = key;
                t_cache_missed = true;
            }
        }
        return false;
    }
    if (cached) out.cache_key = key;  // el precalentado de pipelines la apunta
    nvnshader::Translated stripped;
    bool have_stripped = false, barriers_kept = cached;
    bool ok = cached;
    if (!cached) {
        if (!t_prefetch) nvn::note_foreground_compile();
        ok = nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, options, out.shader);
        // Con qué clave queda out.shader en la caché: la de keep, salvo que con las barreras no se haya podido traducir
        // (entonces es la de sin ellas, y la de keep se vuelve a intentar en la partida siguiente).
        const nvn::spirv_cache::Key* final_key = cacheable ? &key : nullptr;
        const bool verbose = NVN_FLAG("verbose_log");
        if (ok && verbose && out.shader.shared_to_local)
            NVN_LOG("shader %016llx (%s): memoria compartida privada de cada invocación a memoria local (%d accesos)\n",
                    static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage), out.shader.shared_to_local);
        if (ok && verbose && out.shader.warp_barriers)
            NVN_LOG("shader %016llx (%s): one Switch warp on smaller subgroups, %d barriers added in its main flow\n",
                    static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage), out.shader.warp_barriers);
        if (ok && out.shader.conditional_barriers) {
            if (verbose)
                NVN_LOG("shader %016llx (%s): %d barreras en flujo condicional, %s%s%s\n", static_cast<unsigned long long>(print),
                        nvnshader::stage_name(out.shader.stage), out.shader.conditional_barriers, keep ? "se dejan" : "quitadas",
                        barrier_entry >= 0 ? ", bucle uniforme conocido: " : "",
                        barrier_entry >= 0 ? kUniformBarrierShaders[barrier_entry].name : "");
            if (NVN_FLAG("dump_barriers")) {
                char name[40];
                snprintf(name, sizeof name, "barrera_%016llx", static_cast<unsigned long long>(print));
                dump_code(out.code, name);
                if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
            }
            if (keep) {
                options.keep_conditional_barriers = true;
                nvnshader::Translated kept;
                // Las barreras no cambian los recursos (el mismo layout vale para las dos). Si con ellas no se puede
                // traducir, se queda la de siempre (antes el fallo dejaba el shader sin traducir).
                if (nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, options, kept) &&
                    kept.resources.size() == out.shader.resources.size()) {
                    if (barrier_entry >= 0) {
                        stripped = std::move(out.shader);
                        have_stripped = true;
                        if (stripped_cacheable) nvn::spirv_cache::global().insert(stripped_key, stripped);
                    }
                    out.shader = std::move(kept);
                    barriers_kept = true;
                } else {
                    NVN_LOG("shader %016llx: con las barreras no se pudo traducir (%s); se quedan quitadas\n",
                            static_cast<unsigned long long>(print), kept.error.c_str());
                    final_key = stripped_cacheable ? &stripped_key : nullptr;
                }
            }
        } else if (ok) {
            barriers_kept = true;  // no tenía: con o sin keep es la misma
        }
        if (ok && final_key) {
            nvn::spirv_cache::global().insert(*final_key, out.shader);
            out.cache_key = *final_key;
            // On the Mali drivers whose compiler aborts the game on some vertex stages, a new one is on disk before
            // its pipeline is built (the writer thread would lose it to the abort): spirv.bin then has the culprit.
            if (options.broken_pack_half && out.shader.stage != nvnshader::Stage::Fragment &&
                out.shader.stage != nvnshader::Stage::Compute)
                nvn::spirv_cache::global().wait_idle();
        }
        if (ok) note_spirv_opt(print, out.shader);
    }
    // Un BRX (switch) en un shader gráfico, también por spirv-opt: el flujo con banderas que deja Eden al deshacerlo es el
    // que el driver de Qualcomm compilaba mal en el skinning de la cara (ver spirv_opt_stages), y en la Mali-G615 de un
    // Dimensity 8300 el pase que el driver abortaba cada frame (pantalla negra) era el de un pixel shader con BRX
    // (9ba7ca38dd1316de). Se sabe después de traducir (has_brx va en la caché): con su propia clave. <datos>/no_spirv_opt_brx
    // al arrancar: como antes.
    const uint32_t stage_bit = 1u << static_cast<uint32_t>(out.shader.stage);
    // (Compute shaders too, on Mesa drivers, where they don't all go through spirv-opt.)
    if (ok && out.shader.has_brx && !(options.optimize_stages & stage_bit) && !NVN_FLAG("no_spirv_opt_brx")) {
        nvnshader::Options opt = options;
        opt.optimize_stages |= stage_bit;
        nvn::spirv_cache::Key opt_key;
        const bool opt_cacheable = cacheable && translation_key(out, bound, opt, barriers_kept && keep, opt_key);
        nvnshader::Translated optimized;
        bool got = opt_cacheable && nvn::spirv_cache::global().find(opt_key, optimized);
        if (!got) {
            got = nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, opt, optimized);
            if (got) {
                note_spirv_opt(print, optimized);
                if (opt_cacheable) nvn::spirv_cache::global().insert(opt_key, optimized);
            }
        }
        if (got && optimized.resources.size() == out.shader.resources.size()) {
            out.shader = std::move(optimized);
            out.cache_key = opt_cacheable ? opt_key : nvn::spirv_cache::Key{};
            static std::atomic<int> logged{0};
            if (NVN_FLAG("verbose_log") && logged++ < 16)
                NVN_LOG("shader %016llx (%s) with BRX: run through spirv-opt\n", static_cast<unsigned long long>(print),
                        nvnshader::stage_name(out.shader.stage));
        }
    }
    // Reemplazo: <datos>/spirv_reemplazo/<huella>.spv, el mismo SPIR-V (mismos recursos y bindings) pasado por spirv-opt
    // fuera. El driver de Qualcomm compila mal el flujo con banderas que deja Eden al deshacer un BRX en el skinning de la
    // cara del cazador (793657b4): toma el caso que pone los pesos a cero (1/0 → NaN y la cabeza no se dibuja); con el
    // switch reconstruido por spirv-opt -O sale bien (el intérprete da lo mismo bit a bit que el original). Es el mismo
    // shader para cualquier cara. Ahora lo hace spirv_opt_stages en la Flip con todos los compute (sale el mismo módulo);
    // si hay fichero, gana el fichero. <datos>/no_spirv_replace al arrancar: el traducido de siempre.
    if (ok && !NVN_FLAG("no_spirv_replace")) {
        static const bool has_replace_dir = [] {
            const char* data = getenv("NIER_DATA");
            return access((std::string(data ? data : ".") + "/spirv_reemplazo").c_str(), F_OK) == 0;
        }();
        if (has_replace_dir) {
            const char* data = getenv("NIER_DATA");
            char file[96];
            snprintf(file, sizeof file, "/spirv_reemplazo/%016llx.spv", static_cast<unsigned long long>(print));
            if (FILE* f = fopen((std::string(data ? data : ".") + file).c_str(), "rb")) {
                std::vector<uint32_t> words;
                uint32_t w;
                while (fread(&w, 4, 1, f) == 1) words.push_back(w);
                fclose(f);
                if (words.size() > 5 && words[0] == 0x07230203u) {
                    out.shader.spirv = std::move(words);
                    NVN_LOG("shader %016llx (%s): SPIR-V reemplazado por <datos>%s (%zu palabras)\n", static_cast<unsigned long long>(print),
                            nvnshader::stage_name(out.shader.stage), file, out.shader.spirv.size());
                }
            }
        }
    }
    if (cached && barrier_entry >= 0) {  // de la caché: la sin barreras, de la suya o traducida ahora (una vez por partida)
        have_stripped = stripped_cacheable && nvn::spirv_cache::global().find(stripped_key, stripped);
        if (!have_stripped) {
            nvnshader::Options plain = options;
            plain.keep_conditional_barriers = false;
            have_stripped = nvnshader::translate(reinterpret_cast<const uint8_t*>(out.code), bound, plain, stripped) &&
                            stripped.resources.size() == out.shader.resources.size();
            if (have_stripped && stripped_cacheable) nvn::spirv_cache::global().insert(stripped_key, stripped);
        }
    }
    if (ok && barrier_entry >= 0 && NVN_FLAG("verbose_log"))
        NVN_LOG("shader %016llx: %s, %s%s\n", static_cast<unsigned long long>(print), kUniformBarrierShaders[barrier_entry].name,
                barriers_kept ? "con las barreras de sus bucles" : "SIN las barreras de sus bucles (no se pudo con ellas)",
                barriers_kept && !have_stripped ? " (sin la traducción de antes para su interruptor)" : "");
    const int64_t us =
        std::chrono::duration_cast<std::chrono::microseconds>(std::chrono::steady_clock::now() - start).count();
    if (cached) {
        g_cache_hits++;
        g_cache_us += us;
    } else {
        g_translate_us += us;
        nvn::DropStats& d = nvn::g_drop_stats;
        (t_prefetch ? d.prefetched : d.translated_live).fetch_add(1, std::memory_order_relaxed);
        (t_prefetch ? d.prefetch_ns : d.translated_live_ns).fetch_add(static_cast<uint64_t>(us) * 1000, std::memory_order_relaxed);
    }
    // The graphics worker only fills the translation cache. The consuming stage builds its
    // Vulkan module once; compute prefetch still needs a module to warm its pipeline.
    if (work == TranslationWork::PopulateCache || (!ok && t_prefetch)) return ok;
    if (!ok) {
        int n = g_failed++;
        NVN_LOG("shader %d no se pudo traducir: %s\n", n, out.shader.error.c_str());
        if (n < 32) {
            dump_code(out.code, "fallo" + std::to_string(n));
            if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), "fallo" + std::to_string(n) + "_ctrl");
        }
        return false;
    }
    if (listed_in("dump_prints", print)) {  // DEPURACIÓN: el código de esas huellas, para shadertool
        char name[40];
        snprintf(name, sizeof name, "huella_%016llx", static_cast<unsigned long long>(print));
        dump_code(out.code, name);
        if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
        NVN_LOG("shader %016llx (%s) volcado\n", static_cast<unsigned long long>(print), nvnshader::stage_name(out.shader.stage));
    }
    if (out.shader.has_brx) {  // para ampliar la lista de c1_allowed sin adivinar
        if (NVN_FLAG("verbose_log"))
            NVN_LOG("shader %016llx (%s) con switch: tablas de c1 %s\n", static_cast<unsigned long long>(print),
                    nvnshader::stage_name(out.shader.stage), options.constants ? "sí" : "no");
        if (NVN_FLAG("dump_brx")) {  // DEPURACIÓN: su código y su sección de control, para estudiarlo con shadertool
            char name[40];
            snprintf(name, sizeof name, "brx_%016llx", static_cast<unsigned long long>(print));
            dump_code(out.code, name);
            if (out.control) dump_code(reinterpret_cast<uint64_t>(out.control), std::string(name) + "_ctrl");
        }
    }
    // The draw count check goes in after the cache (which keeps the plain translation, shared with the stage without it)
    if (out.count_check && out.shader.stage == nvnshader::Stage::Vertex) {
        if (!nvn::add_count_check(out.shader.spirv)) {
            NVN_LOG("vertex %016llx: the draw count check didn't go in\n", static_cast<unsigned long long>(print));
            return false;
        }
        out.shader.count_check = true;
    }
    nvn::VkContext* c = nvn::vk();
    if (VkResult r = nvn::create_shader_module(c->device, out.shader.spirv, &out.module); r != VK_SUCCESS) {
        NVN_LOG("vkCreateShaderModule: %s\n", nvn::vk_result_name(r));
        return false;
    }
    out.spirv_id = nvn::spirv_identity(out.shader);
    if (have_stripped) {  // la sin las barreras de sus bucles, para el interruptor en vivo
        if (nvn::create_shader_module(c->device, stripped.spirv, &out.stripped_module) != VK_SUCCESS)
            out.stripped_module = VK_NULL_HANDLE;
    }
    int n = ++g_translated;
    if (n % 100 == 0 && NVN_FLAG("verbose_log")) {
        size_t distinct = 0;
        {
            std::lock_guard lock(g_prints_mutex);
            distinct = g_prints.size();
        }
        NVN_LOG("%d shaders traducidos (%lld ms en total, %zu huellas distintas), %d fallidos; %d de la caché de SPIR-V "
                "(%lld ms); spirv-opt: %d, %d que no pudo (%lld ms)\n",
                n, static_cast<long long>(g_translate_us / 1000), distinct, g_failed.load(), g_cache_hits.load(),
                static_cast<long long>(g_cache_us / 1000), g_opt_done.load(), g_opt_failed.load(),
                static_cast<long long>(g_opt_us / 1000));
    }
    return true;
}

}  // namespace

nvn::Program* nvn::find_program(const void* program) {
    return find_program(program, nullptr);
}

nvn::Program* nvn::find_program(const void* program, bool* first_bind) {
    Program* result = nullptr;
    g_programs.visit(program, [&](ProgramEntry& entry) {
        if (first_bind) *first_bind = !entry.referenced;
        entry.referenced = true;
        result = &entry.program;
    });
    return result;
}

namespace {

// Las constantes del propio shader (su c1), tras el código: code + control[0x700] hasta code + control[0x704].
void set_stage_constants(nvn::ProgramStage& stage) {
    if (!stage.control) return;
    const auto* control = static_cast<const uint8_t*>(stage.control);
    uint32_t begin, end;
    memcpy(&begin, control + 0x700, 4);
    memcpy(&end, control + 0x704, 4);
    if (end > begin && end - begin <= 0x10000) {
        stage.constants = stage.code + begin;
        stage.constants_size = end - begin;
    }
}

// --- Precarga ---
// Cada etapa se traducía la primera vez que se enlazaba, en NvnSubmit con el frame parado: 2,5-4 ms por shader y, los
// compute (pasan por spirv-opt), hasta segundos: los dos de ~197000 palabras de un combate del 5-11 (01ad9d0bbb9cbfc2 y
// 22bdcda404f16a3f) costaron 2,5 y 2,7 s, el juego congelado. El juego fija los shaders al cargar lo que va a usar
// (monstruo, efectos), bastante antes de dibujar con ellos: un hilo de prioridad baja los traduce entonces, a la caché de
// SPIR-V (de ahí los saca ensure_translated en una fracción de ms), y de los compute crea también la pipeline (la toma
// warm_take). Si el ejecutor llega antes, traduce él como siempre. Solo los compute: son los caros (spirv-opt) y los
// gráficos (2,5-4 ms) no valen lo que cuestan; el juego fija ~6000 shaders de los que usa ~650, y traducirlos todos llenó
// la caché de SPIR-V (128 MB, en RAM) y, con dos hilos con spirv-opt de compute de 200000 palabras a la vez (cientos de MB
// cada uno), el lowmemorykiller cerró el juego en plena partida (5-11). Un hilo en los núcleos pequeños, lo último que se
// fijó primero, y nada si quedan menos de 1,5 GB libres en el sistema. Se empieza 50 ms después de SetShaders como pronto
// (el juego podría acabar de escribir el código justo después; si aun así cambia, la huella es otra y no estorba).
// APAGADA por defecto (<datos>/shader_preload, en vivo, la enciende): aun solo con los compute, en 25 minutos llenó
// spirv.bin hasta su tope (128 MB) y dobló pipelines.bin (35 → 72 MB, las pipelines que calienta); al guardarlos la SD
// se saturaba (69 % de espera de E/S) y el juego, que lee sus datos de la misma SD, iba a 1 fps en el tablón de misiones
// (5-11). Las pipelines gráficas en segundo plano (executor.cpp) son las que quitan los tirones del combate.
struct PrefetchJob {
    uint64_t code;
    const void* control;
    std::chrono::steady_clock::time_point at;
    int tries = 0;
};

// Lo que se traduce en la precarga: una copia del código (hasta el final de sus constantes y 4 KB más, sin pasar del
// memory pool) y de la sección de control, para que el juego no la cambie a medias. El 5-11 el primer arranque con la
// precarga cayó en un abort de Sirit a los 5 s: una cabecera de tess-control (MH Rise no tiene) que el juego aún estaba
// escribiendo. Ahora se copia dos veces con 20 ms entre medias y solo se traduce si sale igual, y de los gráficos solo los
// tipos de MH Rise (vertex, geometry y pixel); los compute no llevan cabecera (su tipo va en el control, +0x714 == 5).
struct Snapshot {
    std::vector<uint8_t> code, control;
};
constexpr size_t kControlBytes = 0x760;  // lo que se lee de ella (hasta +0x754)

bool take_snapshot(uint64_t code, const void* control, Snapshot& out, bool fault_safe = false) {
    if (!code || !control) return false;
    const size_t bound = code_bound(code);
    if (!bound) return false;
    if (fault_safe) {
        out.control.resize(kControlBytes);
        if (safe_copy(out.control.data(), control, kControlBytes) != kControlBytes) return false;
    } else {
        out.control.assign(static_cast<const uint8_t*>(control), static_cast<const uint8_t*>(control) + kControlBytes);
    }
    uint32_t begin = 0, end = 0;
    memcpy(&begin, out.control.data() + 0x700, 4);
    memcpy(&end, out.control.data() + 0x704, 4);
    if (!begin || begin > 0x100000 || end > begin + 0x10000) return false;
    const size_t n = std::min<size_t>(std::max(begin, end) + 0x1000, bound);
    if (n < begin || n < sizeof(uint32_t)) return false;
    if (fault_safe) {
        out.code.resize(n);
        if (safe_copy(out.code.data(), reinterpret_cast<const void*>(code), n) != n) return false;
    } else {
        const auto* c = reinterpret_cast<const uint8_t*>(code);
        out.code.assign(c, c + n);
    }
    return true;
}

bool snapshot_needs_heavy_prewarm(const Snapshot& s) {
    if (s.control.size() < kControlBytes || s.code.size() < 4) return false;
    uint32_t magic = 0, stage = 0, code_end = 0, compute_off = 0;
    memcpy(&magic, s.code.data(), 4);
    memcpy(&code_end, s.control.data() + 0x700, 4);
    memcpy(&compute_off, s.control.data() + 0x708, 4);
    memcpy(&stage, s.control.data() + 0x714, 4);
    if (!code_end || code_end > s.code.size()) return false;
    nvnshader::Stage detected = nvnshader::Stage::Vertex;
    bool has_brx = false;
    if (!detect_stage_and_brx(s.code.data(), code_end, s.code.size(), magic, stage == 5, compute_off, &detected, &has_brx))
        return false;
    if (has_brx) return true;
    // Also prewarm very large compute shaders (>= 32 KB Maxwell binary) or all compute when spirv_opt_stages covers compute.
    if (detected == nvnshader::Stage::Compute &&
        (code_end >= 32768 || (spirv_opt_stages() & (1u << static_cast<uint32_t>(nvnshader::Stage::Compute)))))
        return true;
    return false;
}

bool compute_snapshot(const Snapshot& s) {
    uint32_t magic = 0, stage = 0;
    memcpy(&magic, s.code.data(), 4);
    memcpy(&stage, s.control.data() + 0x714, 4);
    return magic == nvnshader::kNvnComputeCodeMagic || (magic != nvnshader::kNvnCodeMagic && stage == 5);
}

long available_mb() {
    long kb = -1;
    if (FILE* f = fopen("/proc/meminfo", "r")) {
        char line[128];
        while (fgets(line, sizeof line, f))
            if (sscanf(line, "MemAvailable: %ld kB", &kb) == 1) break;
        fclose(f);
    }
    return kb < 0 ? 1 << 20 : kb / 1024;
}

bool known_stage(const Snapshot& s) {
    uint32_t magic = 0, stage = 0;
    memcpy(&magic, s.code.data(), 4);
    memcpy(&stage, s.control.data() + 0x714, 4);
    if (magic == nvnshader::kNvnComputeCodeMagic) return true;
    if (magic != nvnshader::kNvnCodeMagic) return stage == 5;  // compute de MH Rise, sin cabecera
    if (s.code.size() < nvnshader::kNvnHeaderSize + 4) return false;
    uint32_t common0 = 0;
    memcpy(&common0, s.code.data() + nvnshader::kNvnHeaderSize, 4);
    const uint32_t type = common0 >> 10 & 0xF;  // SPH: 1 vertex, 2/3 teselación, 4 geometry, 5 pixel
    return type == 1 || type == 4 || type == 5;
}
std::mutex g_prefetch_mutex;
std::condition_variable g_prefetch_cv;
std::deque<PrefetchJob> g_prefetch_queue;
std::unordered_set<uint64_t> g_prefetch_seen;  // código y sección de control ya encolados (2200 etapas, ~500 códigos)

struct AsyncShader {
    nvn::spirv_cache::Key key;
    Snapshot snapshot;
};
struct PendingTranslation {
    pid_t owner = 0;       // 0 while queued in g_async_queue
    bool low_prio = false; // true when owned by PrecargaShaders (nice +10)
};
std::mutex g_async_mutex;
std::condition_variable g_async_cv;
std::condition_variable g_async_done;
std::deque<AsyncShader> g_async_queue;
std::unordered_map<nvn::spirv_cache::Key, PendingTranslation, nvn::spirv_cache::KeyHash> g_async_pending;

int64_t steady_ns() {
    return std::chrono::duration_cast<std::chrono::nanoseconds>(
               std::chrono::steady_clock::now().time_since_epoch())
        .count();
}
std::atomic<int64_t> g_last_shader_reg_ns{0};
std::atomic<int64_t> g_last_fg_compile_ns{0};

bool try_claim_async_key(const nvn::spirv_cache::Key& key, bool low_prio = false) {
    std::lock_guard lock(g_async_mutex);
    return g_async_pending.try_emplace(key, PendingTranslation{gettid(), low_prio}).second;
}

void finish_translation(const nvn::spirv_cache::Key& key) {
    const pid_t self = gettid();
    {
        std::lock_guard lock(g_async_mutex);
        auto it = g_async_pending.find(key);
        if (it != g_async_pending.end() && (it->second.owner == self || it->second.owner == 0))
            g_async_pending.erase(it);
    }
    g_async_done.notify_all();
}

AsyncKeyClaim await_inflight_translation(const nvn::spirv_cache::Key& key) {
    const pid_t self = gettid();
    std::unique_lock lock(g_async_mutex);
    const auto pit = g_async_pending.find(key);
    // Never block a foreground render/submit thread on the nice +10 background preloader:
    // translate directly on the fast core and let spirv_cache::insert deduplicate idempotently.
    if (pit == g_async_pending.end() || pit->second.owner == self || pit->second.low_prio) return {};
    const auto it = std::find_if(g_async_queue.begin(), g_async_queue.end(),
                                 [&](const AsyncShader& job) { return job.key == key; });
    if (it != g_async_queue.end()) {
        g_async_queue.erase(it);
        pit->second = {self, false};
        return AsyncKeyClaim(key);
    }
    g_async_done.wait(lock, [&] {
        const auto cur = g_async_pending.find(key);
        return cur == g_async_pending.end() || cur->second.owner == self || cur->second.low_prio;
    });
    return {};
}

void prefetch_loop() {
    pthread_setname_np(pthread_self(), "PrecargaShaders");
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), 10);  // por debajo de los hilos del juego
    nvn::pin_background_thread();  // fuera de los núcleos Prime (el que lo crea puede ser un hilo crítico)
    t_prefetch = true;
    nvn::shader_cache_ready(5000);
    for (;;) {
        PrefetchJob job;
        {
            std::unique_lock lock(g_prefetch_mutex);
            g_prefetch_cv.wait(lock, [] { return !g_prefetch_queue.empty(); });
            job = g_prefetch_queue.back();
            g_prefetch_queue.pop_back();
        }
        const bool full_preload = NVN_FLAG("shader_preload");
        const bool brx_preload = NVN_FLAG("brx_preload") && !NVN_FLAG("no_brx_preload");
        if (NVN_FLAG("no_spirv_cache") || (!full_preload && !brx_preload)) continue;
        // Avoid competing with active scene loads, foreground shader/pipeline compilation, or high SoC temperatures.
        if (!full_preload) {
            const int64_t now = steady_ns();
            const int64_t since_reg = now - g_last_shader_reg_ns.load(std::memory_order_relaxed);
            const int64_t since_fg = now - g_last_fg_compile_ns.load(std::memory_order_relaxed);
            const float heat = nvn::thermal_headroom();
            if (since_reg < 4'000'000'000ll || since_fg < 2'500'000'000ll || heat >= 0.80f) {
                std::this_thread::sleep_for(std::chrono::milliseconds(heat >= 0.80f ? 2500 : 500));
                std::lock_guard lock(g_prefetch_mutex);
                g_prefetch_queue.push_back(job);
                continue;
            }
        } else {
            std::this_thread::sleep_until(job.at + std::chrono::milliseconds(50));
        }
        Snapshot first, second;
        if (!take_snapshot(job.code, job.control, first, true) || !known_stage(first)) continue;
        if (full_preload ? !compute_snapshot(first) : !snapshot_needs_heavy_prewarm(first)) continue;
        if (available_mb() < 1536) {  // el sistema va justo: más tarde
            std::this_thread::sleep_for(std::chrono::seconds(2));
            job.at = std::chrono::steady_clock::now();
            std::lock_guard lock(g_prefetch_mutex);
            g_prefetch_queue.push_front(job);
            continue;
        }
        std::this_thread::sleep_for(std::chrono::milliseconds(20));
        if (!take_snapshot(job.code, job.control, second, true) || first.code != second.code || first.control != second.control) {
            if (++job.tries < 4) {  // aún cambia: más tarde (al fondo de la cola, que se atiende por el final)
                job.at = std::chrono::steady_clock::now() + std::chrono::milliseconds(200);
                std::lock_guard lock(g_prefetch_mutex);
                g_prefetch_queue.push_front(job);
            }
            continue;
        }
        nvn::ProgramStage probe;
        probe.code = reinterpret_cast<uint64_t>(second.code.data());
        probe.control = second.control.data();
        set_stage_constants(probe);
        if (!full_preload && !translate_stage(probe, ~0ull, 0, second.code.size(), 0, 0, TranslationWork::FindMissing))
            continue;
        bool claimed = probe.cache_key != nvn::spirv_cache::Key{} && try_claim_async_key(probe.cache_key, true);
        if (!full_preload && !claimed) continue;
        nvn::ProgramStage stage;
        stage.code = reinterpret_cast<uint64_t>(second.code.data());
        stage.control = second.control.data();
        set_stage_constants(stage);
        // Only populate spirv_cache; never speculatively call vkCreateComputePipelines on registered shaders
        // because MH Rise registers ~1,250 unused/dead compute shaders that can crash driver backends.
        const auto t0 = std::chrono::steady_clock::now();
        const bool ok = translate_stage(stage, ~0ull, 0, second.code.size(), 0, 0, TranslationWork::PopulateCache);
        if (claimed) {
            finish_translation(probe.cache_key);
            claimed = false;
        }
        if (ok) {
            const auto ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - t0).count();
            if (NVN_FLAG("verbose_log")) {
                NVN_LOG("precarga BRX/compute: %016llx (%s, %zu palabras) lista en segundo plano en %.1f ms\n",
                        static_cast<unsigned long long>(stage.print), nvnshader::stage_name(stage.shader.stage),
                        stage.shader.spirv.size(), ms);
            }
            if (!full_preload) {
                const auto cool_ms = std::clamp<int64_t>(static_cast<int64_t>(ms * 2.0), 180, 1500);
                std::this_thread::sleep_for(std::chrono::milliseconds(cool_ms));
            }
        }
        if (stage.module || stage.stripped_module) {
            const VkDevice device = nvn::vk()->device;
            if (stage.module) vkDestroyShaderModule(device, stage.module, nullptr);
            if (stage.stripped_module) vkDestroyShaderModule(device, stage.stripped_module, nullptr);
        }
    }
}

void prefetch(uint64_t code, const void* control) {
    g_last_shader_reg_ns.store(steady_ns(), std::memory_order_relaxed);
    // Disabled by default: only bound shaders (first_binds / prewarm_graphics) should be prewarmed automatically.
    const bool enabled = !NVN_FLAG("no_spirv_cache") &&
                         (NVN_FLAG("shader_preload") || (NVN_FLAG("brx_preload") && !NVN_FLAG("no_brx_preload")));
    if (!code || !enabled) return;
    static std::once_flag started;
    std::call_once(started, [] {
        std::thread(prefetch_loop).detach();  // vive lo que el proceso
    });
    const uint64_t id = code ^ (reinterpret_cast<uint64_t>(control) * 0x9E3779B97F4A7C15ull);
    {
        std::lock_guard lock(g_prefetch_mutex);
        if (g_prefetch_seen.size() > 100000) g_prefetch_seen.clear();
        if (!g_prefetch_seen.insert(id).second) return;
        g_prefetch_queue.push_back({code, control, std::chrono::steady_clock::now()});
    }
    g_prefetch_cv.notify_one();
}

// --- Graphics shaders translated in the background ---
// Start cold graphics translations at bind time. A later draw can consume the
// resulting cache entry even if the game binds the program only once.
void async_shader_loop() {
    pthread_setname_np(pthread_self(), "ShaderAsync");
    // Foreground top-app threads on Android often run at nice -10; keep ShaderAsync close enough
    // that NvnSubmit isn't starved 30x-87x when joining an in-flight first-use graphics shader.
    setpriority(PRIO_PROCESS, static_cast<id_t>(gettid()), -2);
    t_prefetch = true;  // (its failures aren't counted or dumped: the executor translates those itself)
    const pid_t self = gettid();
    for (;;) {
        AsyncShader job;
        {
            std::unique_lock lock(g_async_mutex);
            g_async_cv.wait(lock, [] { return !g_async_queue.empty(); });
            job = std::move(g_async_queue.front());
            g_async_queue.pop_front();
            if (auto it = g_async_pending.find(job.key); it != g_async_pending.end()) it->second = {self, false};
        }
        nvn::ProgramStage stage;
        stage.code = reinterpret_cast<uint64_t>(job.snapshot.code.data());
        stage.control = job.snapshot.control.data();
        set_stage_constants(stage);
        translate_stage(stage, ~0ull, 0, job.snapshot.code.size(), 0, 0, TranslationWork::PopulateCache);
        finish_translation(job.key);
    }
}

void enqueue_translation(const nvn::spirv_cache::Key& key, Snapshot snapshot) {
    {
        std::lock_guard lock(g_async_mutex);
        if (!g_async_pending.try_emplace(key, PendingTranslation{0, false}).second) return;
        static std::once_flag started;
        std::call_once(started, [] { std::thread(async_shader_loop).detach(); });
        g_async_queue.push_back({key, std::move(snapshot)});
    }
    g_async_cv.notify_one();
}

}  // namespace

void nvn::note_foreground_compile() {
    g_last_fg_compile_ns.store(steady_ns(), std::memory_order_relaxed);
}

void nvn::prewarm_graphics(const Program& program) {
    if (NVN_FLAG("no_async_shaders") || NVN_FLAG("no_spirv_cache")) return;
    for (const auto& ps : program.stages) {
        if (ps.tried || ps.queued) continue;
        Snapshot snapshot;
        if (!take_snapshot(ps.code, ps.control, snapshot) || !known_stage(snapshot) || compute_snapshot(snapshot)) continue;
        // The command stream may change the source before binding. Only prime the cache;
        // the actual bind still checks the key of the live bytes and translation options.
        ProgramStage probe;
        probe.code = reinterpret_cast<uintptr_t>(snapshot.code.data());
        probe.control = snapshot.control.data();
        set_stage_constants(probe);
        if (translate_stage(probe, ~0ull, 0, snapshot.code.size(), 0, 0, TranslationWork::FindMissing))
            enqueue_translation(probe.cache_key, std::move(snapshot));
    }
}

int nvn::translate_or_queue(ProgramStage& stage) {
    if (stage.tried) return 0;
    if (stage.queued) return 1;
    uint32_t magic = 0, type = 0;
    if (stage.code) memcpy(&magic, reinterpret_cast<const void*>(stage.code), 4);
    if (stage.control) memcpy(&type, static_cast<const uint8_t*>(stage.control) + 0x714, 4);
    const bool compute = magic == nvnshader::kNvnComputeCodeMagic || (magic != nvnshader::kNvnCodeMagic && type == 5);
    if (compute || !stage.control || NVN_FLAG("no_async_shaders")) return ensure_translated(stage), 0;
    // From the cache if it's there (a fraction of a ms): the usual case after the first time
    set_stage_constants(stage);
    t_cache_only = true;
    t_cache_missed = false;
    const bool ok = translate_stage(stage);
    t_cache_only = false;
    if (ok) {
        stage.tried = true;
        return 0;
    }
    if (!t_cache_missed) return ensure_translated(stage), 0;
    Snapshot snapshot;
    if (!take_snapshot(stage.code, stage.control, snapshot)) return ensure_translated(stage), 0;
    enqueue_translation(stage.cache_key, std::move(snapshot));
    stage.queued = true;
    return 1;
}

bool nvn::ensure_translated(ProgramStage& stage) {
    AsyncKeyClaim claimed;
    if (stage.queued) {
        const pid_t self = gettid();
        std::unique_lock lock(g_async_mutex);
        // Translate a queued dependency here while the worker finishes its current job.
        // If it already owns this dependency, join that translation.
        const auto it = std::find_if(g_async_queue.begin(), g_async_queue.end(),
            [&](const AsyncShader& job) { return job.key == stage.cache_key; });
        if (it != g_async_queue.end()) {
            const spirv_cache::Key key = it->key;
            g_async_queue.erase(it);
            g_async_pending[key] = {self, false};
            claimed = AsyncKeyClaim(key);
        } else {
            g_async_done.wait(lock, [&] {
                const auto pit = g_async_pending.find(stage.cache_key);
                return pit == g_async_pending.end() || pit->second.owner == self || pit->second.low_prio;
            });
        }
        stage.queued = false;
    }
    if (!stage.tried) {
        stage.tried = true;
        set_stage_constants(stage);
        translate_stage(stage);
    }
    return stage.module != VK_NULL_HANDLE;
}

bool nvn::use_stripped_module(const ProgramStage& stage) {
    if (!stage.stripped_module) return false;
    if (NVN_FLAG("no_uniform_barrier")) return true;
    switch (stage.uniform_barrier_entry) {  // el orden de kUniformBarrierShaders
        case 0: return NVN_FLAG("no_exposure_barrier");
        case 1: return NVN_FLAG("no_reduction_barrier");
        default: return false;
    }
}

nvn::ProgramStage::Variant nvn::geometry_variant(ProgramStage& stage, uint64_t previous_stores, int input_topology) {
    const uint64_t key = previous_stores << 3 ^ static_cast<uint64_t>(input_topology);
    if (auto it = stage.variants.find(key); it != stage.variants.end()) return it->second;
    ProgramStage variant;
    variant.code = stage.code;
    variant.control = stage.control;
    variant.constants = stage.constants;
    variant.constants_size = stage.constants_size;
    variant.count_check = stage.count_check;
    ProgramStage::Variant v;
    if (translate_stage(variant, previous_stores, input_topology)) {
        v.module = variant.module;
        v.cache_key = variant.cache_key;
    }
    return stage.variants[key] = v;
}

int nvn::tess_domain(const ProgramStage& control) {
    // The highest outer and inner level the SPIR-V stores to: quads write four and two, triangles three and one,
    // isolines two and none (the levels are arrays indexed by constants: OpAccessChain, then OpStore)
    const std::vector<uint32_t>& w = control.shader.spirv;
    if (w.size() < 5) return 0;
    std::unordered_map<uint32_t, uint32_t> level, constant;  // variable -> 0 outer, 1 inner; id -> value
    std::unordered_map<uint32_t, std::pair<uint32_t, uint32_t>> chain;  // pointer -> (outer/inner, index)
    int outer = -1, inner = -1;
    for (size_t i = 5; i < w.size();) {
        const uint32_t n = w[i] >> 16, op = w[i] & 0xffff;
        if (!n || i + n > w.size()) return 0;
        if (op == 71 && n == 4 && w[i + 2] == 11 && (w[i + 3] == 11 || w[i + 3] == 12))  // OpDecorate BuiltIn TessLevel*
            level[w[i + 1]] = w[i + 3] - 11;
        else if (op == 43 && n == 4) constant[w[i + 2]] = w[i + 3];  // OpConstant
        else if (op == 65 && n == 5 && level.count(w[i + 3]) && constant.count(w[i + 4]))  // OpAccessChain
            chain[w[i + 2]] = {level[w[i + 3]], constant[w[i + 4]]};
        else if (op == 62 && n >= 3 && chain.count(w[i + 1])) {  // OpStore
            auto [which, index] = chain[w[i + 1]];
            int& top = which ? inner : outer;
            top = std::max(top, static_cast<int>(index));
        }
        i += n;
    }
    if (outer >= 3 || inner >= 1) return 3;
    if (outer == 2 || inner == 0) return 2;
    return outer >= 0 ? 1 : 0;
}

nvn::ProgramStage::Variant nvn::vertex_variant(ProgramStage& stage, uint64_t input_types) {
    if (auto it = stage.variants.find(input_types); it != stage.variants.end()) return it->second;
    ProgramStage::Variant v;
    static const bool translate_typed = NVN_FLAG("int_attribs") || (!NVN_FLAG("no_int_attribs") && vk()->props.vendorID != 0x5143);
    if (translate_typed && stage.code && stage.control) {
        ProgramStage variant;
        variant.code = stage.code;
        variant.control = stage.control;
        variant.constants = stage.constants;
        variant.constants_size = stage.constants_size;
        variant.count_check = stage.count_check;
        if (translate_stage(variant, ~0ull, 0, 0, 0, input_types) && variant.shader.resources.size() == stage.shader.resources.size()) {
            v = {variant.module, variant.cache_key};
        } else {
            if (variant.module) vkDestroyShaderModule(vk()->device, variant.module, nullptr);
            if (NVN_FLAG("verbose_log"))
                NVN_LOG("vertex %016llx: typed translation unavailable, specializing the base interface\n",
                        static_cast<unsigned long long>(stage.print));
        }
    }
    if (!v.module) {
        if (create_fetch_module(vk()->device, stage.shader.spirv, input_types, &v.module) != VK_SUCCESS) return {};
        // The record stores the source module; the pipeline's vertex layout specializes it on replay.
        v.cache_key = stage.cache_key;
    }
    return stage.variants[input_types] = v;
}

nvn::ProgramStage::Variant nvn::safe_variant(ProgramStage& stage, uint64_t previous_stores, int level, uint64_t input_types) {
    const auto key = std::make_tuple(previous_stores, level, input_types);
    if (auto it = stage.safe_variants.find(key); it != stage.safe_variants.end()) return it->second;
    ProgramStage variant;
    variant.code = stage.code;
    variant.control = stage.control;
    variant.constants = stage.constants;
    variant.constants_size = stage.constants_size;
    variant.count_check = stage.count_check;
    ProgramStage::Variant v;
    // (los mismos recursos que la de siempre, o el layout no valdría: si no, sin variante)
    if (translate_stage(variant, previous_stores, 0, 0, level, input_types)) {
        if (variant.shader.resources.size() == stage.shader.resources.size()) {
            v.module = variant.module;
            v.cache_key = variant.cache_key;
        } else if (variant.module) {
            vkDestroyShaderModule(nvn::vk()->device, variant.module, nullptr);
        }
    }
    return stage.safe_variants[key] = v;
}

// 8 bytes por paso y mezcla final (como hash_bytes del ejecutor): ~10 µs para el SPIR-V de un pixel shader de MH Rise.
// Funciones que nadie llama, fuera del módulo que va al driver. Eden declara la del bucle CAS de las escrituras de 8 y
// 16 bits en los storage buffers (un parámetro puntero a StorageBuffer, con VariablePointersStorageBuffer) en cuanto
// el shader escribe en uno, se use o no: en MH Rise está en ~110 pixel shaders y casi ninguno la llama. El driver propio
// de Qualcomm (512.863 en la Adreno 730/725) rechazaba con VK_ERROR_UNKNOWN todas las pipelines con esos pixel shaders
// (los de los personajes: el cazador se veía negro en la selección), con cualquier estado; Turnip no dice nada. Quitadas
// la función y, si ya no hay ningún puntero variable, la capacidad. La caché de SPIR-V no cambia (es solo al crear el
// módulo). <datos>/keep_dead_functions al arrancar: el SPIR-V de Eden tal cual.
static std::vector<uint32_t> without_dead_functions(const std::vector<uint32_t>& w) {
    if (w.size() < 5 || w[0] != 0x07230203u) return w;
    struct Fn {
        size_t begin, end;  // palabras [begin, end): de OpFunction a OpFunctionEnd incluido
        uint32_t id;
        std::vector<uint32_t> calls;
    };
    std::vector<Fn> fns;
    std::unordered_set<uint32_t> entries;
    std::unordered_map<uint32_t, uint32_t> pointer_class;  // OpTypePointer: id → storage class
    for (size_t i = 5; i < w.size();) {
        const uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
        if (!n || i + n > w.size()) return w;
        if (op == 15 && n >= 3) entries.insert(w[i + 2]);  // OpEntryPoint
        else if (op == 32 && n >= 4) pointer_class[w[i + 1]] = w[i + 2];
        else if (op == 54 && n >= 5) fns.push_back({i, 0, w[i + 2], {}});  // OpFunction
        else if (op == 57 && n >= 4 && !fns.empty()) fns.back().calls.push_back(w[i + 3]);  // OpFunctionCall
        else if (op == 56 && !fns.empty()) fns.back().end = i + n;  // OpFunctionEnd
        i += n;
    }
    // Las vivas: las de entrada y lo que llaman
    std::unordered_set<uint32_t> live(entries.begin(), entries.end());
    for (bool grew = true; grew;) {
        grew = false;
        for (const Fn& f : fns)
            if (live.count(f.id))
                for (uint32_t c : f.calls) grew |= live.insert(c).second;
    }
    std::vector<std::pair<size_t, size_t>> dead;
    std::unordered_set<uint32_t> gone;  // los ids que define lo que se quita (para sus OpName y OpDecorate)
    for (const Fn& f : fns) {
        if (live.count(f.id) || !f.end) continue;
        dead.push_back({f.begin, f.end});
        // (las que no tienen resultado: stores, saltos, barreras…; el resto lo lleva en la tercera palabra)
        static const std::unordered_set<uint32_t> no_result = {8,   56,  62,  63,  99,  218, 219, 224, 225, 228, 246,
                                                               247, 249, 250, 251, 252, 253, 254, 255, 256, 257, 317,
                                                               4416, 5380};
        for (size_t i = f.begin; i < f.end;) {
            const uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
            if (op == 248) gone.insert(w[i + 1]);  // OpLabel
            else if (n >= 3 && !no_result.count(op)) gone.insert(w[i + 2]);
            i += n;
        }
    }
    // ¿Queda algún puntero variable a StorageBuffer? (parámetros, OpPhi, OpSelect, resultados de llamadas, OpPtrAccessChain)
    bool variable_pointers = false;
    for (const Fn& f : fns) {
        if (!live.count(f.id) || !f.end) continue;
        for (size_t i = f.begin; i < f.end && !variable_pointers;) {
            const uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
            if ((op == 55 || op == 245 || op == 169 || op == 57 || op == 67) && n >= 2) {
                auto it = pointer_class.find(w[i + 1]);
                variable_pointers = it != pointer_class.end() && it->second == 12;
            }
            i += n;
        }
    }
    if (dead.empty() && variable_pointers) return w;
    std::unordered_set<uint32_t> live_types;  // los OpTypeFunction de las que quedan (el de la quitada, fuera)
    for (const Fn& f : fns)
        if (live.count(f.id)) live_types.insert(w[f.begin + 4]);
    std::vector<uint32_t> out(w.begin(), w.begin() + 5);
    out.reserve(w.size());
    size_t next_dead = 0;
    for (size_t i = 5; i < w.size();) {
        if (next_dead < dead.size() && i == dead[next_dead].first) {
            i = dead[next_dead++].second;
            continue;
        }
        const uint32_t n = w[i] >> 16, op = w[i] & 0xFFFF;
        bool keep = true;
        if (op == 17 && !variable_pointers && (w[i + 1] == 4441 || w[i + 1] == 4442)) keep = false;  // OpCapability
        if (op == 10 && !variable_pointers) {  // OpExtension "SPV_KHR_variable_pointers"
            const char* name = reinterpret_cast<const char*>(&w[i + 1]);
            keep = strncmp(name, "SPV_KHR_variable_pointers", (n - 1) * 4) != 0;
        }
        if (op == 33 && !dead.empty() && !live_types.count(w[i + 1])) keep = false;  // OpTypeFunction sin función
        if ((op == 5 || op == 6 || op == 71 || op == 72 || op == 332 || op == 5632) && n >= 2 && gone.count(w[i + 1]))
            keep = false;  // OpName, OpMemberName, OpDecorate… de lo quitado
        if (keep) out.insert(out.end(), w.begin() + i, w.begin() + i + n);
        i += n;
    }
    return out;
}

VkResult nvn::create_shader_module(VkDevice device, const std::vector<uint32_t>& spirv, VkShaderModule* module) {
    static const bool keep = NVN_FLAG("keep_dead_functions");
    const std::vector<uint32_t> tidy = keep ? std::vector<uint32_t>() : without_dead_functions(spirv);
    const std::vector<uint32_t>& code = keep ? spirv : tidy;
    VkShaderModuleCreateInfo info{VK_STRUCTURE_TYPE_SHADER_MODULE_CREATE_INFO};
    info.codeSize = code.size() * sizeof(uint32_t);
    info.pCode = code.data();
    return vkCreateShaderModule(device, &info, nullptr, module);
}

VkResult nvn::create_fetch_module(VkDevice device, const std::vector<uint32_t>& spirv, uint64_t types, VkShaderModule* module) {
    std::vector<uint32_t> specialized;
    if (!specialize_vertex_fetch(spirv, types, specialized)) {
        NVN_LOG("incompatible SPIR-V vertex interface for fetch types %016llx\n", static_cast<unsigned long long>(types));
        return VK_ERROR_INITIALIZATION_FAILED;
    }
    return create_shader_module(device, specialized.empty() ? spirv : specialized, module);
}

uint64_t nvn::spirv_identity(const nvnshader::Translated& t) {
    uint64_t h = 0x84222325cbf29ce4ULL;
    auto mix = [&h](uint64_t w) {
        h = (h ^ w) * 0x9E3779B97F4A7C15ULL;
        h ^= h >> 29;
    };
    mix(static_cast<uint64_t>(t.stage) | uint64_t{t.has_bindless_set} << 8 | uint64_t{t.spirv.size()} << 16);
    const uint32_t* w = t.spirv.data();
    size_t k = 0;
    for (; k + 2 <= t.spirv.size(); k += 2) mix(uint64_t{w[k]} | uint64_t{w[k + 1]} << 32);
    if (k < t.spirv.size()) mix(w[k]);
    mix(t.input_generics);
    mix(t.output_generics);
    mix(t.resources.size());
    for (const nvnshader::Resource& r : t.resources)
        mix(uint64_t{static_cast<uint32_t>(r.kind)} | uint64_t{r.set} << 8 | uint64_t{r.binding} << 16 | uint64_t{r.count} << 40);
    h ^= h >> 33;
    h *= 0xff51afd7ed558ccdULL;
    h ^= h >> 33;
    h *= 0xc4ceb9fe1a85ec53ULL;
    h ^= h >> 33;
    return h ? h : 1;  // 0 es "sin traducir"
}

bool nvn::shader_cache_ready(int timeout_ms) {
    if (NVN_FLAG("no_spirv_cache")) return false;
    open_spirv_cache();
    return nvn::spirv_cache::global().wait_loaded(std::chrono::milliseconds(timeout_ms));
}

bool nvn::cached_translation(const spirv_cache::Key& key, nvnshader::Translated& out) {
    return nvn::spirv_cache::global().find(key, out);
}

void nvn::dump_stage_code(const ProgramStage& stage, const std::string& name) {
    dump_code(stage.code, name);
    if (stage.control) dump_code(reinterpret_cast<uint64_t>(stage.control), name + "_ctrl");
}

static void release_program_stages(nvn::Program& program) {
    nvn::invalidate_draw_resources();
    auto release = [](VkShaderModule module) {
        if (module) vkDestroyShaderModule(nvn::vk()->device, module, nullptr);
    };
    for (const auto& stage : program.stages) {
        release(stage.module);
        release(stage.stripped_module);
        for (const auto& entry : stage.variants) release(entry.second.module);
        for (const auto& entry : stage.safe_variants) release(entry.second.module);
    }
    program.stages.clear();
}

extern "C" {

nvn::Boolean nvnProgramInitialize(void* program, void*) {
    open_spirv_cache();
    g_programs.create(program);
    return 1;
}
void nvnProgramFinalize(void* program) {
    std::lock_guard lock(nvn::executor_mutex());
    if (auto entry = g_programs.take(program)) release_program_stages(entry->program);
}

nvn::Boolean nvnProgramSetShaders(void* program, int count, const ShaderData* stages) {
    if (count < 0 || (count && !stages)) return 0;
    static std::atomic<uint64_t> serial{0};
    auto install = [&](ProgramEntry& entry) {
        entry.program.stages.resize(count);
        for (int k = 0; k < count; ++k) {
            entry.program.stages[k].code = stages[k].code;
            entry.program.stages[k].control = stages[k].control;
        }
        entry.program.generation = ++serial;
    };
    bool installed = false;
    if (!g_programs.visit(program, [&](ProgramEntry& entry) {
        if (!entry.referenced) { install(entry); installed = true; }
    })) return 0;
    if (!installed) {
        std::lock_guard lock(nvn::executor_mutex());
        auto* entry = g_programs.get(program);
        if (!entry) return 0;
        release_program_stages(entry->program);
        install(*entry);
    }
    for (int k = 0; k < count; ++k) prefetch(stages[k].code, stages[k].control);
    return 1;
}
void nvnProgramSetDebugLabel(void*, const char*) {}

}  // extern "C"

NVN_PROC(nvnProgramInitialize);
NVN_PROC(nvnProgramFinalize);
NVN_PROC(nvnProgramSetDebugLabel);
NVN_PROC(nvnProgramSetShaders);
