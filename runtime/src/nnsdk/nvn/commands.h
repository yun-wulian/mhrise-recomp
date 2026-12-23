#pragma once
// Comandos que graba un NVNcommandBuffer. Se guardan tal cual (con copias de los objetos de estado
// y de las vistas, que el juego puede reutilizar); el ejecutor los reproduce al enviar a la cola, con
// el estado de la cola persistiendo entre listas, como en NVN.

#include <chrono>
#include <cstdint>
#include <cstring>
#include <sys/types.h>
#include <memory>
#include <mutex>
#include <type_traits>
#include <variant>
#include <vector>

#include "nnsdk/nvn/objects.h"
#include "nnsdk/nvn/state.h"

namespace nvn {

struct BufferRange {
    uint64_t address;
    uint64_t size;
};
struct CopyRegion {
    int x, y, z, width, height, depth;
    bool operator==(const CopyRegion&) const = default;
};

// Lista corta de T guardada dentro del propio comando (antes un std::vector: ~13k reservas de memoria por
// frame, sobre todo BindUniformBuffers). Si no caben N, los elementos van a memoria de la lista de comandos
// (CommandList::spill), que vive lo mismo que el comando. Sin destructor ni reservas propias: Command es
// trivial de copiar y de destruir, y vaciar una lista no tiene que recorrerla. Copiar una SmallVector copia el
// puntero a esa memoria: la copia no debe vivir más que su lista (el ejecutor no guarda comandos de estos).
template <typename T, uint32_t N>
class SmallVector {
    static_assert(std::is_trivially_copyable_v<T>);

public:
    SmallVector() = default;
    // spill(bytes) da memoria que vive lo mismo que el comando; solo se pide si n > N.
    template <typename Spill>
    SmallVector(const T* items, size_t n, Spill&& spill) : size_(static_cast<uint32_t>(n)) {
        T* out = inline_;
        if (n > N) out = external_ = static_cast<T*>(spill(n * sizeof(T)));
        if (n) memcpy(out, items, n * sizeof(T));
    }
    static constexpr size_t inline_capacity() { return N; }
    size_t size() const { return size_; }
    bool empty() const { return size_ == 0; }
    const T* data() const { return size_ <= N ? inline_ : external_; }
    const T* begin() const { return data(); }
    const T* end() const { return data() + size_; }
    const T& operator[](size_t k) const { return data()[k]; }
private:
    uint32_t size_ = 0;
    union {
        T inline_[N];
        T* external_;
    };
};

namespace cmd {

struct SetRenderTargets {
    int count;
    ResourceRef<Texture> colors[8];
    TextureViewDesc color_views[8];
    ResourceRef<Texture> depth;
    TextureViewDesc depth_view;
};
struct ClearColor {
    int index;
    float color[4];
    int mask;
};
struct ClearDepthStencil {
    float depth;
    bool depth_mask;
    int stencil, stencil_mask;
};
struct Viewport {
    int index;
    float x, y, w, h;
};
struct Scissor {
    int index;
    int x, y, w, h;
};
struct DepthRange {
    float n, f;
};
struct BindProgram {
    Program* program;
    int stages;
};
// Capacidades dentro del comando: ajustadas para que todo Command quepa en una sola línea de caché de 64 bytes
// (los 4 comandos grandes y poco frecuentes van por puntero a CommandList::inline_data).
struct BindVertexBuffers {
    int first;
    SmallVector<BufferRange, 2> ranges;
};
struct BindUniformBuffers {
    int stage, first;
    SmallVector<BufferRange, 2> ranges;
};
struct BindStorageBuffer {
    int stage, index;
    BufferRange range;
};
struct BindTexture {  // separada o combinada (sampler en los 32 bits altos)
    int stage, index;
    uint64_t handle;
    bool combined;
};
struct BindSampler {
    int stage, index;
    uint64_t handle;
};
struct BindVertexAttribs {
    SmallVector<VertexAttribState, 12> attribs;
};
struct BindVertexStreams {
    SmallVector<VertexStreamState, 6> streams;
};
struct SetPools {
    ResourceRef<DescriptorPool> textures;
    ResourceRef<DescriptorPool> samplers;
};
struct Stencil {
    enum What { Ref, Mask, ValueMask } what;
    int faces, value;
};
// nvnCommandBufferSetPolygonOffsetClamp: depth bias, as glPolygonOffsetClamp (slope factor, constant units, clamp)
struct PolygonOffset {
    float factor, units, clamp;
};
struct Draw {
    uint64_t index_address = 0;
    uint64_t indirect = 0;  // si no es 0, los parámetros están en esta dirección (se leen al ejecutar)
    // Multi-draw (si no es 0): el número de draws está en esta dirección (hasta max_draws), con los parámetros de
    // cada uno a stride bytes del anterior desde indirect.
    uint64_t draw_count = 0;
    int count = 0, first = 0;
    int base_vertex = 0, base_instance = 0;
    int instances = 0, max_draws = 0;
    int stride = 0;
    int16_t primitive = 0;
    int16_t index_type = -1;  // -1: sin índices

    constexpr Draw() = default;
    constexpr Draw(int prim, int idx_type, int cnt, int fst, uint64_t idx_addr,
                   int base_vtx, int base_inst, int inst, uint64_t ind = 0)
        : index_address(idx_addr), indirect(ind), count(cnt), first(fst),
          base_vertex(base_vtx), base_instance(base_inst), instances(inst),
          primitive(static_cast<int16_t>(prim)), index_type(static_cast<int16_t>(idx_type)) {}
};
struct Dispatch {
    int x, y, z;
    uint64_t indirect = 0;  // {x, y, z} en esta dirección
};
struct BlendColor {
    float color[4];
};
struct RenderEnable {
    bool enable;
    int mode = -1;             // condicional: NVNconditionalRenderMode (-1: no lo es)
    uint64_t counters = 0;     // condicional: dirección de los dos contadores que compara
};
struct ReportValue {
    uint32_t value;
    uint64_t address;
};
struct ClearBuffer {
    uint64_t address, size;
    uint32_t value;
};
struct FenceSync {
    void* sync;
    int flags = 0;
};
struct CopyBuffer {
    uint64_t src, dst, size;
};
struct CopyTexture {
    ResourceRef<Texture> src;
    TextureViewDesc src_view;
    CopyRegion src_region;
    ResourceRef<Texture> dst;
    TextureViewDesc dst_view;
    CopyRegion dst_region;
};
struct CopyBufferToTexture {
    uint64_t src;
    ResourceRef<Texture> dst;
    TextureViewDesc dst_view;
    CopyRegion region;
};
struct Barrier {
    int bits;
};
struct ReportCounter {
    int type;
    uint64_t address;
};
// Imagen (storage image) del handle de nvnDeviceGetImageHandle en la ranura `index` de la etapa.
struct BindImage {
    int stage, index;
    uint64_t handle;
};
// nvnCommandBufferClearTexture{,i,ui}: una región de una textura a un color (float, int o uint según el formato).
struct ClearTexture {
    ResourceRef<Texture> texture;
    TextureViewDesc view;
    CopyRegion region;
    uint32_t color[4];  // los bits tal cual: VkClearColorValue los lee como float, int o uint según el formato
    int mask;           // NVNclearColorMask: R 1, G 2, B 4, A 8
};
// nvnCommandBufferUpdateUniformBuffer: `size` bytes de `data` (copiados al grabar, en la lista) a `address` al
// reproducir, en su sitio del orden.
struct UpdateBuffer {
    uint64_t address;
    uint32_t size;
    const void* data;
};
struct PrimitiveRestart {
    bool enable;
    uint32_t index;
};
struct PatchSize {
    uint32_t size;  // control points per patch
};

template <typename T>
struct Indirect {
    static_assert(std::is_trivially_copyable_v<T> && std::is_trivially_destructible_v<T>);
    const T* ptr = nullptr;
    const T& operator*() const { return *ptr; }
    const T* operator->() const { return ptr; }
};

template <typename T>
inline constexpr bool kIsIndirectCommand =
    std::is_same_v<T, SetRenderTargets> || std::is_same_v<T, CopyTexture> ||
    std::is_same_v<T, CopyBufferToTexture> || std::is_same_v<T, ClearTexture>;

template <typename T>
inline const T& unwrap(const Indirect<T>& box) { return *box.ptr; }
template <typename T>
inline const T& unwrap(const T& v) { return v; }

}  // namespace cmd

using Command = std::variant<cmd::Indirect<cmd::SetRenderTargets>, cmd::ClearColor, cmd::ClearDepthStencil, cmd::Viewport,
                             cmd::Scissor, cmd::DepthRange, cmd::BindProgram, cmd::BindVertexBuffers,
                             cmd::BindUniformBuffers, cmd::BindStorageBuffer, cmd::BindTexture, cmd::BindSampler,
                             BlendState, ColorState, ChannelMaskState, DepthStencilState, PolygonState,
                             MultisampleState, cmd::BindVertexAttribs, cmd::BindVertexStreams, cmd::SetPools,
                             cmd::Stencil, cmd::Draw, cmd::Dispatch, cmd::CopyBuffer, cmd::Indirect<cmd::CopyTexture>,
                             cmd::Indirect<cmd::CopyBufferToTexture>, cmd::Barrier, cmd::ReportCounter, cmd::BlendColor,
                             cmd::RenderEnable, cmd::ReportValue, cmd::ClearBuffer, cmd::BindImage,
                             cmd::Indirect<cmd::ClearTexture>, cmd::UpdateBuffer, cmd::PrimitiveRestart, cmd::FenceSync,
                             cmd::PolygonOffset, cmd::PatchSize>;

// Las listas se reciclan (cmdbuf.cpp) y vaciarlas no recorre sus ~35k comandos: que siga siendo así.
// Cada comando cabe exactamente en una línea de caché de 64 bytes (antes 344 bytes = 5.4 líneas).
static_assert(std::is_trivially_destructible_v<Command> && std::is_trivially_copyable_v<Command>);
static_assert(sizeof(Command) == 64);

struct CommandList {
    std::vector<Command> commands;
    std::vector<Program*> first_binds;  // Start cold translations before replay reaches the first draw.
    std::vector<BufferRange> buffer_writes;  // CPU-replayed buffer write targets within this command list.
    std::vector<void*> fence_syncs;  // Ticket publication follows recording order, including repeated syncs.
    // Los elementos de las SmallVector que no caben en su comando: viven lo mismo que la lista.
    std::vector<std::unique_ptr<uint64_t[]>> spilled;
    void* spill(size_t bytes) { return spilled.emplace_back(new uint64_t[(bytes + 7) / 8]).get(); }
    // Datos en línea (UpdateUniformBuffer, uno o más por draw): trozos de 64 KB que se llenan seguidos (un `new` por
    // actualización eran miles por frame) y que la lista conserva al reciclarse (reset_inline); lo que no cabe en un
    // trozo, aparte (spill).
    static constexpr size_t kInlineChunk = 64 << 10;
    std::vector<std::unique_ptr<uint64_t[]>> inline_chunks;
    size_t inline_chunk = 0, inline_used = 0;
    void* inline_data(size_t bytes) {
        bytes = (bytes + 15) & ~size_t{15};
        if (bytes > kInlineChunk) return spill(bytes);
        if (inline_chunk < inline_chunks.size() && inline_used + bytes > kInlineChunk) inline_chunk++, inline_used = 0;
        if (inline_chunk == inline_chunks.size()) inline_chunks.emplace_back(new uint64_t[kInlineChunk / 8]);
        void* p = reinterpret_cast<uint8_t*>(inline_chunks[inline_chunk].get()) + inline_used;
        inline_used += bytes;
        return p;
    }
    template <typename T>
    cmd::Indirect<T> store_indirect(const T& value) {
        static_assert(cmd::kIsIndirectCommand<T>);
        auto* slot = static_cast<T*>(inline_data(sizeof(T)));
        std::memcpy(slot, &value, sizeof(T));
        return {slot};
    }
    // Para la siguiente grabación: los trozos se reutilizan (como mucho 1 MB guardado por lista).
    void reset_inline() {
        if (inline_chunks.size() > 16) inline_chunks.resize(16);
        inline_chunk = inline_used = 0;
    }
};

// Ejecuta en Vulkan las listas que el juego envía a la cola (executor.cpp).
void execute(const std::vector<const CommandList*>& lists);
// Presentar en orden con los envíos (la cola de envíos asíncrona) y soltar una lista que el juego recicla.
void queue_present(Window& window, int index);
void release_command_list(CommandList* list);
// Una lista que ya no se va a reproducir (la cola ya la soltó): vuelve al pool de cmdbuf.cpp para que la
// próxima grabación reutilice su memoria. Barato: se puede llamar con el mutex de la cola tomado (no vacía ni
// libera nada ahí; con el interruptor no_recycle la borra, como antes).
void recycle_command_list(CommandList* list);
// Afinidad (os.cpp): el hilo que llama pasa a los núcleos grandes junto con los demás hilos críticos (el
// principal del juego, MainDraw y NvnSubmit). refresh_critical_threads, una vez por frame desde el hilo que
// presenta: como mucho una vez por segundo mira el interruptor no_affinity, rehace las máscaras que se hayan
// perdido o cambiado y devuelve la completa a los hilos no críticos que heredaron la de los grandes.
void pin_critical_thread();
// Los hilos de trabajo de fondo (precarga de shaders, pipelines en segundo plano) a los núcleos pequeños: su CPU no se
// la quita a los críticos ni calienta los grandes (el SoC caliente baja la GPU). no_affinity: como estén.
void pin_background_thread();
void refresh_critical_threads();
// Los tids de los hilos críticos de ahora (los que sigan vivos)
std::vector<pid_t> critical_threads();
// Lo que dura un frame ahora (window.cpp: el límite de FPS del menú, o el intervalo que pide el juego), en ns
int64_t frame_period_ns();
// How close the phone is to thermal throttling (perf_hint.cpp: Android's thermal headroom, 0 cool .. 1 throttling hard;
// above 1 it already is), for the overlay's HEAT line; read every 10 s on its own thread; negative where Android
// doesn't give it (before 12)
float thermal_headroom();
void note_foreground_compile();
// Pistas de rendimiento de Android (perf_hint.cpp): una vez por frame del juego, desde el hilo que presenta.
void perf_hint_frame(int64_t period_ns);
// Shadow, model and texture detail settings inside the game (game_tweaks.cpp), once per present
void game_tweaks();
// Copia la textura de la ventana a la imagen del swapchain (la llama window.cpp al presentar).
// Con FSR 1 (fsr.cpp) si el formato lo permite; si no, un blit lineal.
PicturePath blit_to_swapchain(Texture& texture, const VkRect2D& crop, VkImage swapchain_image, VkFormat format, VkExtent2D extent,
                       VkCommandBuffer cmd);
// Se presentó un frame (window.cpp): las texturas que escribe la CPU se revisan una vez por frame.
void next_frame();
struct HuntPresentTimes {
    uint64_t previous_present_ns = 0, pacing_sleep_ns = 0, show_or_post_ns = 0;
    bool probe = false;
};
void record_hunt_frame(const HuntPresentTimes* times);
// Para la resolución dinámica (window.cpp): la GPU del último frame del juego que ya se leyó (sus timestamps de
// ReportCounter), con un número que sube con cada uno (true si hay uno más nuevo que `serial`), y el ejecutor del último
// frame presentado (la suma de sus envíos).
bool game_gpu_frame(uint64_t& serial, int64_t& ns);
uint64_t last_frame_run_ns();
// DEPURACIÓN: traza del frame siguiente pedida desde el código (el detector de destellos de window.cpp); full: con los
// render targets, como <datos>/trazar con "completa".
void request_trace(bool full);
// DEPURACIÓN: en ciertos frames vuelca a la SD la textura presentada y los render targets del frame.
void debug_dump_frame(Texture* presented);
void capture_loading_present(ResourceRef<Texture> presented, const VkRect2D& crop);
// Envíos asíncronos (executor.cpp): número del último envío, espera a que termine uno (false si vence
// el plazo; no espera a que acabe la reproducción de otro) y espera a que terminen todos.
uint64_t last_submit();
// Un NVNsync queda señalado al terminar ese envío (queue.cpp; FenceSync de la cola y del command buffer).
void sync_signal_at(void* sync, uint64_t submit);
void sync_fail_at(void* sync, uint64_t submit);
bool wait_submit(uint64_t submit, uint64_t timeout_ns);
void wait_idle();
bool sync_texture_storage(Texture& texture, const Texture::TexelWrite& region);
// La VkQueue no admite accesos concurrentes: todo vkQueueSubmit/vkQueuePresentKHR pasa por este mutex (solo
// la llamada: no se espera nada con él). Va después de executor_mutex() si se toman los dos.
std::mutex& vk_queue_mutex();
// Lo que el juego suelta (la imagen de una textura, un sampler) puede seguir en un envío pendiente: se
// destruye cuando la GPU termina el último envío hecho hasta ahora; con la imagen caen sus vistas y
// framebuffers. Quien toca un objeto que el ejecutor puede estar leyendo toma executor_mutex() (el mismo
// que serializa la ejecución de los comandos).
std::recursive_mutex& executor_mutex();
bool publish_virtual_pool(void* pool, Texture* only = nullptr);
bool publish_virtual_buffers(void* pool);
void flush_mapped_buffer(const uint8_t* storage, size_t capacity, int64_t offset, size_t bytes);
void before_buffer_mapping_change();
// Called under executor_mutex after the old backing has been published.
void retire_buffer_storage(const uint8_t* storage, size_t bytes);
void remap_buffer_storage(const uint8_t* storage, size_t bytes);
void queue_cpu_fence(void* sync);
bool before_guest_texture_access(const void* data, size_t size);
// Perfil de cargas: lo que un hilo del juego esperó a executor_mutex() (el ejecutor lo tiene durante todo un envío).
void note_executor_lock_wait(uint64_t ns);
// Toma executor_mutex() con `lock` (sin tomar) y, si estaba ocupado, apunta la espera.
inline void lock_executor(std::unique_lock<std::recursive_mutex>& lock) {
    if (lock.try_lock()) return;
    const auto t0 = std::chrono::steady_clock::now();
    lock.lock();
    note_executor_lock_wait(static_cast<uint64_t>(
        std::chrono::duration_cast<std::chrono::nanoseconds>(std::chrono::steady_clock::now() - t0).count()));
}
void retire_texture_gpu(Texture& t);  // deja la textura sin imagen
void retire_sampler(VkSampler sampler);
void retire_uma_pool(VkBuffer buffer, VkDeviceMemory memory, size_t bytes);

}  // namespace nvn
