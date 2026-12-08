// movie:: (la librería de vídeo de Nintendo, subsdk0) sobre AMediaCodec y AMediaExtractor. Es un envoltorio fino
// de Stagefright: el Extractor es un NuMediaExtractor (el mismo que hay detrás de AMediaExtractor), el Decoder un
// MediaCodec, con las mismas claves de formato ("mime", "width", "csd-0"…), los mismos índices de buffer y el
// mismo flag de fin de stream (4). El juego solo importa los constructores y unas pocas funciones; el resto lo
// llama por vtable, y el orden de los métodos virtuales es el del vtable que exporta subsdk0 (tools/vtable.py),
// así el compilador genera uno idéntico.
//
// MH Rise reproduce MP4 (H.264 + AAC) que RE Engine guarda dentro de sus pak: el Extractor lee el contenedor a
// través de un movie::ClientStreamReader del juego, cada pista va a su Decoder con el formato tal cual sale del
// extractor, y el juego copia los frames NV12 a sus texturas (main+0x71315a8).

#include <media/NdkMediaCodec.h>
#include <media/NdkMediaDataSource.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>

#include <algorithm>
#include <atomic>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <deque>
#include <map>
#include <mutex>
#include <string>
#include <vector>
#include <unistd.h>

#include "nnsdk/movie_ff.h"
#include "nnsdk/nvn/flags.h"
#include "nnsdk/os.h"
#include "nnsdk/runtime.h"

namespace movie {

enum DecoderType : int {};
enum DecoderOutputFormat : int {};
enum DecoderMode : int {};
enum ContainerType : int {};

// movie::Status: lo que da NnMediaCommon::AndroidErrorToNnError (subsdk0+0x111fbc) a partir del status_t de
// Stagefright. El juego mira kEndOfStream (bit 13) tras Extractor::Read y GetTrackIndexForAvailableData para
// mandar el fin de stream a los decoders; del resto solo distingue cero de no cero.
using Status = int;
constexpr Status kOk = 0;
constexpr Status kError = 0x1000;        // UNKNOWN_ERROR y el resto; también "sin inicializar"
constexpr Status kUnsupported = 0x1006;  // ERROR_UNSUPPORTED
constexpr Status kIoError = 0x1009;      // ERROR_IO
constexpr Status kEndOfStream = 0x2000;  // ERROR_END_OF_STREAM
constexpr Status kTryAgain = 0x5003;     // -EWOULDBLOCK: MediaCodec sin buffer libre (INFO_TRY_AGAIN_LATER)
constexpr Status kMalformed = 0x5004;    // ERROR_MALFORMED

static Status from_media(media_status_t s) {
    switch (s) {
    case AMEDIA_OK: return kOk;
    case AMEDIA_ERROR_END_OF_STREAM: return kEndOfStream;
    case AMEDIA_ERROR_MALFORMED: return kMalformed;
    case AMEDIA_ERROR_UNSUPPORTED: return kUnsupported;
    case AMEDIA_ERROR_IO: return kIoError;
    case AMEDIA_ERROR_WOULD_BLOCK: return kTryAgain;
    default: return kError;
    }
}

// Layout de subsdk0 (64 bytes): offset/tamaño en +0, "es dueño" en +0x10, capacidad en +0x18,
// datos en +0x28. El juego reserva el objeto; Base()/Capacity()/SetRange se leen de aquí.
class Buffer {
public:
    Buffer();
    ~Buffer();
    void SetDataAndCapacity(void* data, size_t capacity);
    void SetRange(int offset, int size);
    void* Base() const;
    size_t Capacity() const;
    int Offset() const;
    int Size() const;

    int offset_ = 0, size_ = 0;
    uint64_t reserved0_ = 0;
    bool owned_ = false;
    size_t capacity_ = 0;
    uint64_t reserved1_ = 0;
    void* base_ = nullptr;
    uint64_t reserved2_[2] = {};
};
static_assert(sizeof(Buffer) == 0x40 && offsetof(Buffer, capacity_) == 0x18 && offsetof(Buffer, base_) == 0x28);

Buffer::Buffer() {}
Buffer::~Buffer() {}
void Buffer::SetDataAndCapacity(void* data, size_t capacity) {
    base_ = data;
    capacity_ = capacity;
}
void Buffer::SetRange(int offset, int size) {
    offset_ = offset;
    size_ = size;
}
void* Buffer::Base() const { return base_; }
size_t Buffer::Capacity() const { return capacity_; }
int Buffer::Offset() const { return offset_; }
int Buffer::Size() const { return size_; }

// En subsdk0 es un puntero a su almacén interno (un AMessage de Stagefright); el juego le reserva solo esos 8
// bytes (main+0x712de0c: la variable siguiente está en +0xc). Aquí apunta a un mapa de claves y, si viene del
// extractor, al AMediaFormat de la pista entero: el juego se lo pasa sin tocar a Decoder::Configure, y el
// decoder necesita todo lo que trae (csd-0/csd-1 con el SPS/PPS de H.264 o la config de AAC, max-input-size…).
class MediaData {
public:
    MediaData();
    ~MediaData();
    void Clear();
    bool FindInt32(const char* key, int* out) const;
    bool FindInt64(const char* key, long* out) const;
    bool FindString(const char* key, const char** out) const;
    bool FindRect(const char* key, int* left, int* top, int* right, int* bottom) const;

    struct Value {
        enum Kind { kInt32, kInt64, kString, kRect } kind = kInt32;
        int64_t i = 0;
        std::string s;
        int rect[4] = {};
    };
    struct Store {
        std::map<std::string, Value> values;
        AMediaFormat* format = nullptr;  // nuestro; las claves de values mandan sobre las suyas
    };
    Store* store_;
};
static_assert(sizeof(MediaData) == 8);

MediaData::MediaData() : store_(new Store) {}
MediaData::~MediaData() {
    Clear();
    delete store_;
}
void MediaData::Clear() {
    store_->values.clear();
    if (store_->format) AMediaFormat_delete(store_->format);
    store_->format = nullptr;
}
// Como AMessage::findInt32/findInt64: cada una solo encuentra su propio tipo.
bool MediaData::FindInt32(const char* key, int* out) const {
    auto it = store_->values.find(key);
    if (it != store_->values.end()) {
        if (it->second.kind != Value::kInt32) return false;
        *out = static_cast<int>(it->second.i);
        return true;
    }
    return store_->format && AMediaFormat_getInt32(store_->format, key, out);
}
bool MediaData::FindInt64(const char* key, long* out) const {
    auto it = store_->values.find(key);
    if (it != store_->values.end()) {
        if (it->second.kind != Value::kInt64) return false;
        *out = it->second.i;
        return true;
    }
    int64_t v;
    if (!store_->format || !AMediaFormat_getInt64(store_->format, key, &v)) return false;
    *out = v;
    return true;
}
// La cadena tiene que vivir lo que el MediaData (el juego guarda el puntero): la del AMediaFormat se copia al
// mapa, que no se toca hasta el próximo Clear.
bool MediaData::FindString(const char* key, const char** out) const {
    auto it = store_->values.find(key);
    if (it == store_->values.end()) {
        const char* s;
        if (!store_->format || !AMediaFormat_getString(store_->format, key, &s)) return false;
        Value& value = store_->values[key];
        value.kind = Value::kString;
        value.s = s;
        it = store_->values.find(key);
    }
    if (it->second.kind != Value::kString) return false;
    *out = it->second.s.c_str();
    return true;
}
bool MediaData::FindRect(const char* key, int* left, int* top, int* right, int* bottom) const {
    auto it = store_->values.find(key);
    if (it == store_->values.end() || it->second.kind != Value::kRect) return false;
    *left = it->second.rect[0], *top = it->second.rect[1], *right = it->second.rect[2], *bottom = it->second.rect[3];
    return true;
}

namespace {

void set_int(MediaData* d, const char* key, int32_t v) {
    MediaData::Value& value = d->store_->values[key];
    value = {};
    value.i = v;
}
void set_string(MediaData* d, const char* key, const char* v) {
    MediaData::Value& value = d->store_->values[key];
    value = {};
    value.kind = MediaData::Value::kString;
    value.s = v;
}

// Lo que el juego lee del formato de salida (main+0xa689cc): enteros, el rectángulo "crop" y las
// claves nv12-* que añade la librería de Nintendo (posición y stride de los planos Y y UV dentro del
// buffer; sin ellas el juego copia el plano UV desde un puntero basura).
void fill_from(MediaData* d, AMediaFormat* f) {
    d->Clear();
    for (const char* key : {"width", "height", "stride", "slice-height", "color-format", "sample-rate",
                            "channel-count"}) {
        int32_t v;
        if (AMediaFormat_getInt32(f, key, &v)) set_int(d, key, v);
    }
    int32_t width = 0, height = 0, stride = 0, slice = 0;
    AMediaFormat_getInt32(f, "width", &width);
    AMediaFormat_getInt32(f, "height", &height);
    if (!AMediaFormat_getInt32(f, "stride", &stride) || stride <= 0) stride = width;
    if (!AMediaFormat_getInt32(f, "slice-height", &slice) || slice <= 0) slice = height;
    set_int(d, "nv12-y-offset", 0);
    set_int(d, "nv12-y-stride", stride);
    set_int(d, "nv12-uv-offset", stride * slice);
    set_int(d, "nv12-uv-stride", stride);
    int32_t l, t, r, b;
    if (AMediaFormat_getRect(f, "crop", &l, &t, &r, &b)) {
        MediaData::Value& value = d->store_->values["crop"];
        value = {};
        value.kind = MediaData::Value::kRect;
        value.rect[0] = l, value.rect[1] = t, value.rect[2] = r, value.rect[3] = b;
    }
}

// El MediaData como AMediaFormat para MediaCodec: el formato de la pista entero y encima lo que haya en el mapa.
AMediaFormat* to_format(const MediaData* d) {
    AMediaFormat* f = AMediaFormat_new();
    if (d->store_->format) AMediaFormat_copy(f, d->store_->format);
    for (auto& [key, value] : d->store_->values) {
        if (value.kind == MediaData::Value::kString)
            AMediaFormat_setString(f, key.c_str(), value.s.c_str());
        else if (value.kind == MediaData::Value::kInt32)
            AMediaFormat_setInt32(f, key.c_str(), static_cast<int32_t>(value.i));
        else if (value.kind == MediaData::Value::kInt64)
            AMediaFormat_setInt64(f, key.c_str(), value.i);
    }
    return f;
}

}  // namespace

bool CreateVp9DecoderConfigurationData(int width, int height, int, MediaData* out) {
    if (!out) return false;
    set_string(out, "mime", "video/x-vnd.on2.vp9");
    set_int(out, "width", width);
    set_int(out, "height", height);
    set_int(out, "max-input-size", width * height);
    return true;
}

void SetAllocator(void* (*)(size_t, size_t, void*), void (*)(void*, void*), void* (*)(void*, size_t, void*), void*) {}
void SetCoreMask(uint64_t) {}
int GetThreadPriority() { return 16; }
void SetThreadPriority(int) {}

// Eventos que el juego espera con WaitAny (main+0xa68a54). El orden sale de qué rama atiende cada
// holder en su hilo de vídeo (main+0xa68944): el 1º lleva a AcquireInputBufferIndex, el 2º a
// AcquireOutputBufferIndex, el 3º a GetOutputFormat; el 4º es el de error.
struct DecoderEvents {
    nn::os::EventType* input_available;
    nn::os::EventType* output_available;
    nn::os::EventType* format_changed;
    nn::os::EventType* error;
};

class Decoder {
public:
    Decoder(DecoderType, DecoderOutputFormat, DecoderMode, int);
    virtual ~Decoder();
    virtual Status Configure(MediaData* format);
    virtual Status RegisterClientEvents(DecoderEvents* events);
    virtual Status GetOutputFormat(MediaData* out);
    virtual Status Start();
    virtual Status Stop();
    virtual Status Reset();
    virtual Status Flush();
    virtual Status AcquireInputBufferIndex(int* index, int* remaining);
    virtual Status GetInputBuffer(int index, Buffer* out);
    virtual Status SendInputBufferForDecode(int index, int offset, int size, long time_us, unsigned flags);
    virtual Status AcquireOutputBufferIndex(int* index, long* time_us, unsigned* flags, int* remaining);
    virtual Status GetOutputBuffer(int index, Buffer* out);
    virtual Status GetOutputBufferSize(int* a, int* b);
    virtual Status ReleaseOutputBufferIndex(int index);
    virtual Status GetLastError();
    virtual Status GetOutputBuffer(int index, Buffer* out, MediaData* format);
    virtual Status GetOutputBufferFormat(int index, MediaData* format);
    // MH Rise reserva el objeto (16 bytes) con su operator new (main+0x712df2c) y lo borra por el destructor
    // virtual: la memoria vuelve a su allocator.
    static void operator delete(void* p) { nnsdk::host().game_delete(p); }

    struct Impl;  // público: lo usan los callbacks de MediaCodec

private:
    Impl* impl_;
};
static_assert(sizeof(Decoder) == 0x10);

// Cómo vienen los planos de un frame de vídeo, del último cambio de formato de salida.
struct FrameLayout {
    int32_t width = 0, height = 0, stride = 0, slice = 0, color = 0;
    int32_t crop[4] = {0, 0, -1, -1};  // izquierda, arriba, derecha, abajo (inclusivos)
};

struct Decoder::Impl {
    std::mutex m;
    AMediaCodec* codec = nullptr;
    DecoderEvents events{};
    std::deque<int> inputs;
    std::deque<std::pair<int, AMediaCodecBufferInfo>> outputs;
    std::map<int, AMediaCodecBufferInfo> given;  // índices de salida entregados y no liberados
    media_status_t error = AMEDIA_OK;
    bool video = false;
    FrameLayout layout;
    bool logged_first_frame = false;
    int decoded = 0, sent = 0, released = 0;  // DEPURACIÓN

    // Vídeo por software (FFmpeg): imita al codec asíncrono. Los índices de entrada y de salida son huecos propios.
    static constexpr int kSwIn = 4, kSwOut = 8;
    static constexpr size_t kSwInCap = 2 << 20;
    movie_ff::SwVideo* sw = nullptr;
    int sw_w = 0, sw_h = 0;
    bool sw_format_sent = false;
    std::vector<uint8_t> sw_in[kSwIn];
    std::vector<uint8_t> sw_out[kSwOut];
    bool sw_busy[kSwOut] = {};
    std::deque<movie_ff::SwFrame> sw_pending;

    // Con m tomado: pasa los frames pendientes a los huecos de salida libres.
    void sw_pump() {
        while (!sw_pending.empty()) {
            int slot = -1;
            for (int i = 0; i < kSwOut; i++)
                if (!sw_busy[i]) {
                    slot = i;
                    break;
                }
            if (slot < 0) return;
            movie_ff::SwFrame f = std::move(sw_pending.front());
            sw_pending.pop_front();
            AMediaCodecBufferInfo info{};
            if (f.eos) {
                sw_out[slot].clear();
                info.flags = 4;
            } else {
                sw_w = f.width;
                sw_h = f.height;
                sw_out[slot] = std::move(f.nv12);
                info.size = static_cast<int32_t>(sw_out[slot].size());
                info.presentationTimeUs = f.pts_us;
                if (!sw_format_sent) {
                    sw_format_sent = true;
                    if (NVN_FLAG("verbose_log")) printf("[movie] salida por software %dx%d\n", sw_w, sw_h);
                    signal(events.format_changed);
                }
            }
            sw_busy[slot] = true;
            outputs.emplace_back(slot, info);
            if (++decoded % 60 == 0 && NVN_FLAG("verbose_log"))
                printf("[movie] %d frames decodificados (t=%lld us), %d entradas enviadas, %d liberados\n", decoded,
                       static_cast<long long>(info.presentationTimeUs), sent, released);
            signal(events.output_available);
        }
    }
    // Con m tomado: todas las entradas libres otra vez.
    void sw_give_inputs() {
        inputs.clear();
        for (int i = 0; i < kSwIn; i++) inputs.push_back(i);
        signal(events.input_available);
    }
    void signal(nn::os::EventType* e) {
        if (e) nn::os::SignalEvent(e);
    }
    void clear(nn::os::EventType* e) {
        if (e) nn::os::ClearEvent(e);
    }
    // Los eventos de entrada y salida dicen si su cola tiene algo (se ponen y se quitan con m tomado). MH Rise espera
    // con WaitAny los cuatro y atiende el primero que esté señalado: WaitAny no consume el evento (como en el SDK), así
    // que si la entrada se quedaba puesta con la cola vacía, el juego pedía entradas para siempre y nunca recogía los
    // frames de vídeo; el decoder se llenaba y dejaba de aceptar entradas.
    void clear_queues() {
        std::lock_guard lock(m);
        inputs.clear();
        outputs.clear();
        given.clear();
        sw_pending.clear();
        for (bool& b : sw_busy) b = false;
        sw_format_sent = false;
        clear(events.input_available);
        clear(events.output_available);
    }
};

namespace {

using Impl = Decoder::Impl;

constexpr int32_t kColorYuv420Planar = 19, kColorYuv420SemiPlanar = 21;

FrameLayout layout_of(AMediaFormat* f) {
    FrameLayout l;
    AMediaFormat_getInt32(f, "width", &l.width);
    AMediaFormat_getInt32(f, "height", &l.height);
    if (!AMediaFormat_getInt32(f, "stride", &l.stride) || l.stride <= 0) l.stride = l.width;
    if (!AMediaFormat_getInt32(f, "slice-height", &l.slice) || l.slice <= 0) l.slice = l.height;
    AMediaFormat_getInt32(f, "color-format", &l.color);
    if (!AMediaFormat_getRect(f, "crop", &l.crop[0], &l.crop[1], &l.crop[2], &l.crop[3]))
        l.crop[0] = 0, l.crop[1] = 0, l.crop[2] = l.width - 1, l.crop[3] = l.height - 1;
    return l;
}

// MH Rise copia el frame a dos texturas del tamaño del vídeo (main+0x71314d4): Y de ancho·alto bytes y justo
// detrás UV entrelazado de ancho·alto/2, sin stride ni relleno (NVDEC lo entrega así). MediaCodec da los planos
// con el stride y el alto alineados del decoder (Qualcomm: 128 y 32) o, en un decoder por software, en I420: se
// recolocan en NV12 compacto del recorte visible. Devuelve los bytes escritos.
size_t pack_nv12(const FrameLayout& l, const uint8_t* src, size_t src_size, uint8_t* dst, size_t capacity) {
    int w = (l.crop[2] - l.crop[0] + 1) & ~1, h = (l.crop[3] - l.crop[1] + 1) & ~1;
    if (w <= 0 || h <= 0 || l.stride < w) return 0;
    h = std::min<int64_t>(h, capacity * 2 / 3 / w) & ~1;  // si el juego reservó menos, las filas que quepan
    size_t chroma = size_t(l.stride) * l.slice;           // inicio del plano UV (o U en I420)
    bool planar = l.color == kColorYuv420Planar;
    size_t c_stride = planar ? l.stride / 2 : l.stride, c_rows = (l.slice + 1) / 2;
    if (chroma + c_stride * c_rows * (planar ? 2 : 1) > src_size) return 0;
    const uint8_t* y = src + size_t(l.crop[1]) * l.stride + l.crop[0];
    for (int r = 0; r < h; r++) memcpy(dst + size_t(r) * w, y + size_t(r) * l.stride, w);
    uint8_t* out = dst + size_t(w) * h;
    if (planar) {
        const uint8_t* u = src + chroma + size_t(l.crop[1] / 2) * c_stride + l.crop[0] / 2;
        const uint8_t* v = u + c_stride * c_rows;
        for (int r = 0; r < h / 2; r++, out += w)
            for (int c = 0; c < w / 2; c++) {
                out[2 * c] = u[r * c_stride + c];
                out[2 * c + 1] = v[r * c_stride + c];
            }
    } else {
        const uint8_t* uv = src + chroma + size_t(l.crop[1] / 2) * c_stride + (l.crop[0] & ~1);
        for (int r = 0; r < h / 2; r++, out += w) memcpy(out, uv + size_t(r) * c_stride, w);
    }
    return out - dst;
}

void on_input(AMediaCodec*, void* user, int32_t index) {
    auto* d = static_cast<Impl*>(user);
    {
        std::lock_guard lock(d->m);
        d->inputs.push_back(index);
        if (NVN_FLAG("verbose_log")) {
            static int n = 0;
            if (++n <= 40) printf("[movie] on_input %d (índice %d, en cola %zu)\n", n, index, d->inputs.size());
        }
        d->signal(d->events.input_available);
    }
}

void on_output(AMediaCodec*, void* user, int32_t index, AMediaCodecBufferInfo* info) {
    auto* d = static_cast<Impl*>(user);
    {
        std::lock_guard lock(d->m);
        if (d->video && d->layout.width == 0 && d->codec) {  // PARCHE: sin on_format (Snapdragon 7+ Gen 2)
            AMediaFormat* pf = AMediaCodec_getOutputFormat(d->codec);
            if (pf) {
                d->layout = layout_of(pf);
                AMediaFormat_delete(pf);
                if (NVN_FLAG("verbose_log"))
                    printf("[movie] salida forzada %dx%d, stride %d, corte %d, color %d\n", d->layout.width,
                           d->layout.height, d->layout.stride, d->layout.slice, d->layout.color);
                d->signal(d->events.format_changed);
            }
        }
        d->outputs.emplace_back(index, *info);
        ++d->decoded;
        if (NVN_FLAG("verbose_log")) {
            static int n = 0;
            if (++n <= 40) printf("[movie] on_output %d (índice %d, t=%lld, flags %u)\n", n, index, static_cast<long long>(info->presentationTimeUs), info->flags);
            if (d->decoded % 60 == 0)
                printf("[movie] %d frames decodificados (t=%lld us), %d entradas enviadas, %d liberados\n", d->decoded,
                       static_cast<long long>(info->presentationTimeUs), d->sent, d->released);
            if (!d->logged_first_frame) {
                d->logged_first_frame = true;
                printf("[movie] primer frame decodificado (%d bytes, t=%lld us)\n", info->size,
                       static_cast<long long>(info->presentationTimeUs));
            }
        }
        d->signal(d->events.output_available);
    }
}

void on_format(AMediaCodec*, void* user, AMediaFormat* format) {
    auto* d = static_cast<Impl*>(user);
    if (d->video && format) {
        FrameLayout l = layout_of(format);
        if (NVN_FLAG("verbose_log"))
            printf("[movie] salida %dx%d, stride %d, corte %d, color %d, recorte (%d,%d)-(%d,%d)\n", l.width, l.height,
                   l.stride, l.slice, l.color, l.crop[0], l.crop[1], l.crop[2], l.crop[3]);
        std::lock_guard lock(d->m);
        d->layout = l;
    }
    d->signal(d->events.format_changed);
}

void on_error(AMediaCodec*, void* user, media_status_t error, int32_t, const char* detail) {
    auto* d = static_cast<Impl*>(user);
    printf("[movie] error de MediaCodec %d: %s\n", error, detail ? detail : "");
    d->error = error;
    d->signal(d->events.error);
}

}  // namespace

static void trace(const char* what, int n) {  // DEPURACIÓN
    if (NVN_FLAG("verbose_log") && (n <= 6 || n % 100 == 0)) printf("[movie] %s #%d\n", what, n);
}

Decoder::Decoder(DecoderType, DecoderOutputFormat, DecoderMode, int) : impl_(new Impl) {}

Decoder::~Decoder() {
    if (impl_->sw) movie_ff::sw_close(impl_->sw);
    if (impl_->codec) {
        AMediaCodec_stop(impl_->codec);
        AMediaCodec_delete(impl_->codec);
    }
    delete impl_;
}

Status Decoder::RegisterClientEvents(DecoderEvents* events) {
    impl_->events = *events;
    return kOk;
}

Status Decoder::Configure(MediaData* format) {
    const char* mime = nullptr;
    if (!format->FindString("mime", &mime)) return kError;
    std::string type = mime;
    // Reconfigurar (el juego lo repite si Start falla, y al reutilizar el decoder tras Stop) no puede dejar el
    // codec anterior vivo: es una sesión de vídeo por hardware con sus buffers, y sus callbacks seguían
    // metiendo índices viejos en las colas.
    if (impl_->codec) {
        AMediaCodec_stop(impl_->codec);
        AMediaCodec_delete(impl_->codec);
        impl_->codec = nullptr;
        impl_->clear_queues();
    }
    if (impl_->sw) {
        movie_ff::sw_close(impl_->sw);
        impl_->sw = nullptr;
        impl_->clear_queues();
    }
    if (type == "video/avc") {  // vídeo H.264 por software con FFmpeg (el decoder por hardware se atasca en algunos móviles)
        AMediaFormat* f0 = to_format(format);
        int32_t w = 0, h = 0;
        AMediaFormat_getInt32(f0, "width", &w);
        AMediaFormat_getInt32(f0, "height", &h);
        void *c0 = nullptr, *c1 = nullptr;
        size_t n0 = 0, n1 = 0;
        AMediaFormat_getBuffer(f0, "csd-0", &c0, &n0);
        AMediaFormat_getBuffer(f0, "csd-1", &c1, &n1);
        movie_ff::SwVideo* sw = movie_ff::sw_open(static_cast<const uint8_t*>(c0), n0, static_cast<const uint8_t*>(c1), n1);
        AMediaFormat_delete(f0);
        if (sw) {
            impl_->sw = sw;
            impl_->video = true;
            impl_->sw_w = w;
            impl_->sw_h = h;
            if (NVN_FLAG("verbose_log")) printf("[movie] decoder video/avc por software (FFmpeg) %dx%d\n", w, h);
            return kOk;
        }
        if (NVN_FLAG("verbose_log")) printf("[movie] sin decoder por software: se usa MediaCodec\n");
    }
    static int failures = 0;
    AMediaCodec* codec = AMediaCodec_createDecoderByType(type.c_str());
    if (!codec) {
        if (failures++ < 8) printf("[movie] no hay decoder para %s\n", type.c_str());
        return kError;
    }
    impl_->video = type.compare(0, 6, "video/") == 0;
    AMediaFormat* f = to_format(format);
    // Vídeo en NV12 (lo que espera MH Rise): un decoder por software daría I420. Si el decoder no acepta la
    // petición, se configura sin ella y pack_nv12 convierte lo que venga.
    int32_t color;
    bool asked_color = impl_->video && !AMediaFormat_getInt32(f, "color-format", &color);
    if (asked_color) AMediaFormat_setInt32(f, "color-format", kColorYuv420SemiPlanar);
    media_status_t r = AMediaCodec_configure(codec, f, nullptr, nullptr, 0);
    if (r != AMEDIA_OK && asked_color) {
        AMediaCodec_delete(codec);
        codec = AMediaCodec_createDecoderByType(type.c_str());
        AMediaFormat_delete(f);
        f = to_format(format);
        r = codec ? AMediaCodec_configure(codec, f, nullptr, nullptr, 0) : AMEDIA_ERROR_UNKNOWN;
    }
    AMediaFormat_delete(f);
    if (r != AMEDIA_OK) {
        if (failures++ < 8) printf("[movie] AMediaCodec_configure: %d\n", r);
        if (codec) AMediaCodec_delete(codec);
        return from_media(r);
    }
    AMediaCodecOnAsyncNotifyCallback callbacks{on_input, on_output, on_format, on_error};
    AMediaCodec_setAsyncNotifyCallback(codec, callbacks, impl_);
    impl_->codec = codec;
    if (NVN_FLAG("verbose_log")) {
        char* name = nullptr;
        AMediaCodec_getName(codec, &name);
        printf("[movie] decoder %s listo (%s)\n", type.c_str(), name ? name : "?");
        if (name) AMediaCodec_releaseName(codec, name);
    }
    return kOk;
}

Status Decoder::GetOutputFormat(MediaData* out) {
    static int calls = 0;
    trace("GetOutputFormat", ++calls);
    if (impl_->sw) {
        int w, h;
        {
            std::lock_guard lock(impl_->m);
            w = impl_->sw_w;
            h = impl_->sw_h;
        }
        AMediaFormat* sf = AMediaFormat_new();
        AMediaFormat_setInt32(sf, "width", w);
        AMediaFormat_setInt32(sf, "height", h);
        AMediaFormat_setInt32(sf, "stride", w);
        AMediaFormat_setInt32(sf, "slice-height", h);
        AMediaFormat_setInt32(sf, "color-format", kColorYuv420SemiPlanar);
        fill_from(out, sf);
        AMediaFormat_delete(sf);
        return kOk;
    }
    if (!impl_->codec) return kError;
    AMediaFormat* f = AMediaCodec_getOutputFormat(impl_->codec);
    fill_from(out, f);
    AMediaFormat_delete(f);
    return kOk;
}

Status Decoder::Start() {
    if (impl_->sw) {
        std::lock_guard lock(impl_->m);
        impl_->sw_give_inputs();
        return kOk;
    }
    media_status_t r = impl_->codec ? AMediaCodec_start(impl_->codec) : AMEDIA_ERROR_UNKNOWN;
    return from_media(r);
}

Status Decoder::Stop() {
    if (impl_->codec) AMediaCodec_stop(impl_->codec);
    impl_->clear_queues();
    return kOk;
}

Status Decoder::Reset() { return Stop(); }

// En modo asíncrono, tras flush hay que volver a llamar a start.
Status Decoder::Flush() {
    if (impl_->sw) {
        movie_ff::sw_flush(impl_->sw);
        impl_->clear_queues();
        std::lock_guard lock(impl_->m);
        impl_->sw_give_inputs();
        return kOk;
    }
    if (!impl_->codec) return kError;
    AMediaCodec_flush(impl_->codec);
    impl_->clear_queues();
    return from_media(AMediaCodec_start(impl_->codec));
}

Status Decoder::AcquireInputBufferIndex(int* index, int* remaining) {
    std::lock_guard lock(impl_->m);
    static int calls = 0, empty = 0;
    trace(impl_->inputs.empty() ? "AcquireInput vacío" : "AcquireInput", impl_->inputs.empty() ? ++empty : ++calls);
    if (impl_->inputs.empty()) {
        impl_->clear(impl_->events.input_available);
        return kTryAgain;
    }
    *index = impl_->inputs.front();
    impl_->inputs.pop_front();
    *remaining = static_cast<int>(impl_->inputs.size());
    if (impl_->inputs.empty()) impl_->clear(impl_->events.input_available);
    return kOk;
}

Status Decoder::GetInputBuffer(int index, Buffer* out) {
    if (impl_->sw) {
        if (index < 0 || index >= Impl::kSwIn) return kError;
        std::lock_guard lock(impl_->m);
        auto& v = impl_->sw_in[index];
        if (v.size() < Impl::kSwInCap) v.resize(Impl::kSwInCap);
        out->SetDataAndCapacity(v.data(), v.size());
        out->SetRange(0, 0);
        return kOk;
    }
    size_t capacity = 0;
    uint8_t* data = impl_->codec ? AMediaCodec_getInputBuffer(impl_->codec, index, &capacity) : nullptr;
    if (!data) return kError;
    out->SetDataAndCapacity(data, capacity);
    out->SetRange(0, 0);
    return kOk;
}

Status Decoder::SendInputBufferForDecode(int index, int offset, int size, long time_us, unsigned flags) {
    if (impl_->sw) {
        if (index < 0 || index >= Impl::kSwIn) return kError;
        std::lock_guard lock(impl_->m);
        if ((impl_->sent++ < 40 || (flags & 4)) && NVN_FLAG("verbose_log"))
            printf("[movie] entrada %d: %d bytes t=%ld flags 0x%x (software)\n", impl_->sent, size, time_us, flags);
        auto& v = impl_->sw_in[index];
        std::vector<movie_ff::SwFrame> frames;
        if (size > 0 && offset >= 0 && static_cast<size_t>(offset) + size <= v.size())
            movie_ff::sw_decode(impl_->sw, v.data() + offset, static_cast<size_t>(size), time_us < 0 ? 0 : time_us, &frames);
        if (flags & 4) {
            movie_ff::sw_decode(impl_->sw, nullptr, 0, 0, &frames);
            movie_ff::SwFrame e;
            e.eos = true;
            frames.push_back(std::move(e));
        }
        for (auto& f : frames) impl_->sw_pending.push_back(std::move(f));
        impl_->sw_pump();
        impl_->inputs.push_back(index);
        impl_->signal(impl_->events.input_available);
        return kOk;
    }
    if (!impl_->codec) return kError;
    if ((impl_->sent++ < 40 || (flags & 4)) && NVN_FLAG("verbose_log"))
        printf("[movie] entrada %d: %d bytes t=%ld flags 0x%x\n", impl_->sent, size, time_us, flags);
    return from_media(AMediaCodec_queueInputBuffer(impl_->codec, index, offset, size, time_us < 0 ? 0 : time_us,
                                                   flags));
}

Status Decoder::AcquireOutputBufferIndex(int* index, long* time_us, unsigned* flags, int* remaining) {
    std::lock_guard lock(impl_->m);
    static int calls = 0, empty = 0;
    trace(impl_->outputs.empty() ? "AcquireOutput vacío" : "AcquireOutput", impl_->outputs.empty() ? ++empty : ++calls);
    if (impl_->outputs.empty()) {
        impl_->clear(impl_->events.output_available);
        return kTryAgain;
    }
    auto [i, info] = impl_->outputs.front();
    impl_->outputs.pop_front();
    if (impl_->outputs.empty()) impl_->clear(impl_->events.output_available);
    impl_->given[i] = info;
    *index = i;
    *time_us = info.presentationTimeUs;
    *flags = info.flags;
    *remaining = static_cast<int>(impl_->outputs.size());
    return kOk;
}

// Como en la API de Nintendo, el frame se copia en la memoria del juego, que lo pasa ya preparado con
// SetDataAndCapacity. NieR pregunta antes el tamaño con GetOutputBufferSize (main+0xa676a0) y lee los planos
// con los offsets nv12-* del formato de salida: se le copia tal cual. MH Rise reserva justo el NV12 compacto
// del vídeo (menos que el frame con relleno) y lo lee sin preguntar: se recoloca.
Status Decoder::GetOutputBuffer(int index, Buffer* out) {
    if (impl_->sw) {
        std::lock_guard lock(impl_->m);
        if (index < 0 || index >= Impl::kSwOut || !impl_->sw_busy[index]) return kError;
        auto& v = impl_->sw_out[index];
        if (!out->Base() || !out->Capacity()) {
            out->SetDataAndCapacity(v.data(), v.size());
            out->SetRange(0, static_cast<int>(v.size()));
            return kOk;
        }
        size_t n = std::min(out->Capacity(), v.size());
        memcpy(out->Base(), v.data(), n);
        out->SetRange(0, static_cast<int>(n));
        return kOk;
    }
    size_t capacity = 0;
    uint8_t* data = impl_->codec ? AMediaCodec_getOutputBuffer(impl_->codec, index, &capacity) : nullptr;
    if (!data) return kError;
    AMediaCodecBufferInfo info;
    FrameLayout layout;
    {
        std::lock_guard lock(impl_->m);
        info = impl_->given[index];
        layout = impl_->layout;
    }
    if (!out->Base() || !out->Capacity()) {  // sin memoria del juego: se le da la del decoder
        out->SetDataAndCapacity(data + info.offset, info.size);
        out->SetRange(0, info.size);
        return kOk;
    }
    if (impl_->video && info.size > 0 && layout.width > 0 &&
        (out->Capacity() < static_cast<size_t>(info.size) || layout.color == kColorYuv420Planar)) {
        size_t n = pack_nv12(layout, data + info.offset, info.size, static_cast<uint8_t*>(out->Base()),
                             out->Capacity());
        static int logged = 0;
        if (NVN_FLAG("verbose_log") && logged++ < 2)
            printf("[movie] frame recolocado en NV12 compacto: %zu de %zu bytes (el juego da %zu)\n", n,
                   static_cast<size_t>(info.size), out->Capacity());
        out->SetRange(0, static_cast<int>(n));
        return n ? kOk : kError;
    }
    size_t n = std::min(out->Capacity(), static_cast<size_t>(info.size));
    memcpy(out->Base(), data + info.offset, n);
    out->SetRange(0, static_cast<int>(n));
    return kOk;
}

// Tamaño del buffer que el juego debe reservar para un frame: NV12 con el stride y el alto de corte
// del decoder, redondeado a 4 KB como lo entrega el de Qualcomm (1600x904 -> 2170880). En audio no hay
// dimensiones: manda el tamaño de los buffers de PCM que ya ha dado el decoder.
Status Decoder::GetOutputBufferSize(int* size, int* count) {
    if (impl_->sw) {
        std::lock_guard lock(impl_->m);
        size_t bytes = size_t(impl_->sw_w) * impl_->sw_h * 3 / 2;
        *size = static_cast<int>((bytes + 4095) & ~size_t{4095});
        *count = 1;
        return kOk;
    }
    int32_t width = 0, height = 0, stride = 0, slice = 0;
    if (impl_->codec) {
        AMediaFormat* f = AMediaCodec_getOutputFormat(impl_->codec);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_WIDTH, &width);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_HEIGHT, &height);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_STRIDE, &stride);
        AMediaFormat_getInt32(f, "slice-height", &slice);
        AMediaFormat_delete(f);
    }
    size_t bytes = size_t(std::max(stride, width)) * std::max(slice, height) * 3 / 2;
    {
        std::lock_guard lock(impl_->m);
        for (const auto& [i, info] : impl_->given) bytes = std::max(bytes, static_cast<size_t>(info.size));
        for (const auto& [i, info] : impl_->outputs) bytes = std::max(bytes, static_cast<size_t>(info.size));
    }
    *size = static_cast<int>((bytes + 4095) & ~size_t{4095});
    *count = 1;
    static int logged = 0;
    if (NVN_FLAG("verbose_log") && logged++ < 8)
        printf("[movie] tamaño de frame %d bytes (%dx%d, stride %d, corte %d)\n", *size, width, height, stride, slice);
    return kOk;
}

Status Decoder::ReleaseOutputBufferIndex(int index) {
    static int calls = 0;
    trace("ReleaseOutput", ++calls);
    if (impl_->sw) {
        std::lock_guard lock(impl_->m);
        impl_->given.erase(index);
        impl_->released++;
        if (index >= 0 && index < Impl::kSwOut) impl_->sw_busy[index] = false;
        impl_->sw_pump();
        return kOk;
    }
    {
        std::lock_guard lock(impl_->m);
        impl_->given.erase(index);
        impl_->released++;
    }
    return impl_->codec ? from_media(AMediaCodec_releaseOutputBuffer(impl_->codec, index, false)) : kError;
}

Status Decoder::GetLastError() { return impl_->error == AMEDIA_OK ? kOk : from_media(impl_->error); }

Status Decoder::GetOutputBuffer(int index, Buffer* out, MediaData* format) {
    Status s = GetOutputBuffer(index, out);
    return s == kOk ? GetOutputFormat(format) : s;
}

Status Decoder::GetOutputBufferFormat(int, MediaData* format) { return GetOutputFormat(format); }

// El origen de datos que el juego implementa para el Extractor. Los slots salen del vtable del lector de MH
// Rise (main+0x1263c078) y de cómo los llama android::FileSource de subsdk0 (+0x2c7c0c): Open guarda el handle
// si devuelve true, ReadAt devuelve los bytes leídos (0 si el handle no vale), Close al destruir la fuente.
// RE Engine sirve los bytes del vídeo desde su pak (en memoria o por su sistema de archivos) y el nombre que
// pasa ("dummy.mp4") no significa nada.
class ClientStreamReader {
public:
    virtual ~ClientStreamReader();
    virtual bool Open(const char* path, void** handle) = 0;
    virtual long ReadAt(void* handle, long offset, void* buffer, size_t size) = 0;
    virtual bool Close(void* handle) = 0;
    virtual void GetSize(void* handle, long* size) = 0;
};

class Extractor {
public:
    explicit Extractor(ContainerType type);
    virtual ~Extractor();
    virtual Status SetDataSource(const char* path);
    virtual Status SetDataSource(const void* data, int size);
    virtual Status GetTrackCount(int* count);
    virtual Status GetTrackConfiguration(int index, MediaData* out);
    virtual Status SelectTrack(int index);
    virtual Status UnselectTrack(int index);
    virtual Status SeekTo(long time_us);
    virtual Status GetTrackIndexForAvailableData(size_t* index);
    virtual Status Read(Buffer* out);
    virtual Status Advance();
    virtual Status GetSampleTime(long* time_us);
    virtual Status GetSampleMetaData(MediaData* out);
    virtual Status GetBufferedRange(long* start_us, long* end_us);
    virtual Status SetDataSource(ClientStreamReader* reader, const char* path);
    // El juego reserva el objeto (16 bytes, como el de subsdk0: vtable + implementación) con su operator new
    // (main+0x7130c14) y lo borra por el destructor virtual.
    static void operator delete(void* p) { nnsdk::host().game_delete(p); }

    struct Impl;

private:
    Impl* impl_;
};
static_assert(sizeof(Extractor) == 0x10);

namespace {

// Lo que lee el AMediaExtractor: el lector del juego o un bloque de memoria. AMediaExtractor parsea en el
// proceso media.extractor y pide los bytes por binder; el driver entrega esas llamadas al hilo que está
// esperando la respuesta (el hilo de vídeo del juego, que es quien llama al extractor), así que el lector del
// juego corre en su hilo como en la Switch. El NDK no lo promete: si llegan por otro hilo, el mutex las ordena.
// Vive hasta que lo sueltan los dos dueños (el Extractor y el primer close del framework): una lectura tardía
// nunca toca memoria liberada, y sin lector (el vídeo ya se cerró) cualquier lectura es fin de stream.
struct Source {
    std::mutex m;
    ClientStreamReader* reader = nullptr;
    void* handle = nullptr;
    const uint8_t* memory = nullptr;
    std::vector<uint8_t> owned;  // el vídeo entero copiado (si memory apunta aquí)
    int64_t size = -1;
    std::atomic<int> refs{2};
    std::atomic<bool> closed{false};

    void release() {
        if (--refs == 0) delete this;
    }
};

ssize_t source_read(void* user, off64_t offset, void* buffer, size_t size) {
    auto* s = static_cast<Source*>(user);
    if (size == 0) return 0;
    std::lock_guard lock(s->m);
    if (offset < 0 || (s->size >= 0 && offset >= s->size)) return -1;
    if (s->size >= 0) size = std::min<int64_t>(size, s->size - offset);
    long n = 0;
    if (s->memory) {
        memcpy(buffer, s->memory + offset, size);
        n = static_cast<long>(size);
    } else if (s->reader) {
        n = s->reader->ReadAt(s->handle, offset, buffer, size);
    }
    // Diagnóstico: las primeras lecturas por el lector del juego (hilo, offset, tamaño, resultado).
    static std::atomic<int> logged{0};
    if (s->reader && NVN_FLAG("verbose_log") && logged++ < 24)
        printf("[movie] source_read tid %d offset %lld size %zu -> %ld\n", gettid(), (long long)offset, size, n);
    return n > 0 ? n : -1;
}

ssize_t source_size(void* user) {
    auto* s = static_cast<Source*>(user);
    std::lock_guard lock(s->m);
    return s->size;
}

void source_close(void* user) {
    auto* s = static_cast<Source*>(user);
    if (!s->closed.exchange(true)) s->release();
}

}  // namespace

// Diagnóstico: las cajas del primer nivel del contenedor (tamaño y tipo), para saber qué clase de archivo es.
static void dump_boxes(const uint8_t* d, size_t n) {
    size_t p = 0;
    for (int i = 0; i < 12 && p + 8 <= n; i++) {
        uint64_t sz = (uint64_t(d[p]) << 24) | (uint64_t(d[p + 1]) << 16) | (uint64_t(d[p + 2]) << 8) | d[p + 3];
        char type[5] = {};
        for (int k = 0; k < 4; k++) type[k] = (d[p + 4 + k] >= 32 && d[p + 4 + k] < 127) ? char(d[p + 4 + k]) : '?';
        printf("[movie] caja @%zu: '%s' tamaño %llu\n", p, type, (unsigned long long)sz);
        if (sz == 1 && p + 16 <= n) {
            sz = 0;
            for (int k = 0; k < 8; k++) sz = (sz << 8) | d[p + 8 + k];
        }
        if (sz < 8) break;
        p += static_cast<size_t>(sz);
    }
}

struct Extractor::Impl {
    AMediaExtractor* ex = nullptr;
    AMediaDataSource* data_source = nullptr;
    Source* source = nullptr;
    movie_ff::Demuxer* ff = nullptr;  // FFmpeg en lugar de AMediaExtractor (si este no encontró pistas)

    // Una fuente nueva sustituye a la anterior (SetDataSource se puede repetir): el extractor se rehace.
    void reset() {
        if (ff) movie_ff::destroy(ff);  // (lee del bloque de source: antes de soltarlo)
        ff = nullptr;
        if (ex) AMediaExtractor_delete(ex);
        ex = nullptr;
        if (data_source) AMediaDataSource_delete(data_source);
        data_source = nullptr;
        if (source) {
            std::unique_lock lock(source->m);
            if (source->reader && source->handle) source->reader->Close(source->handle);
            source->reader = nullptr;
            source->memory = nullptr;
            source->size = -1;
            lock.unlock();
            source->release();
        }
        source = nullptr;
    }

    Status open(Source* s) {
        reset();
        source = s;
        data_source = AMediaDataSource_new();
        AMediaDataSource_setUserdata(data_source, s);
        AMediaDataSource_setReadAt(data_source, source_read);
        AMediaDataSource_setGetSize(data_source, source_size);
        AMediaDataSource_setClose(data_source, source_close);
        ex = AMediaExtractor_new();
        return report(AMediaExtractor_setDataSourceCustom(ex, data_source));
    }

    // AMediaExtractor no encontró nada: prueba con FFmpeg sobre el bloque de memoria (si hay).
    Status try_ffmpeg() {
        if (!source || !source->memory || source->size <= 0) return kUnsupported;
        ff = movie_ff::open(source->memory, static_cast<size_t>(source->size));
        if (!ff) return kUnsupported;
        if (NVN_FLAG("verbose_log")) printf("[movie] FFmpeg abre el vídeo: %d pistas\n", movie_ff::track_count(ff));
        return kOk;
    }

    Status report(media_status_t r) {
        if (r != AMEDIA_OK) {
            if (NVN_FLAG("verbose_log")) printf("[movie] el extractor no abre el vídeo: %d\n", r);
            Status st = try_ffmpeg();
            return st == kOk ? st : from_media(r);
        }
        size_t tracks = AMediaExtractor_getTrackCount(ex);
        if (NVN_FLAG("verbose_log")) printf("[movie] extractor: %zu pistas\n", tracks);
        if (tracks == 0) return try_ffmpeg();
        if (NVN_FLAG("verbose_log")) {
            for (size_t i = 0; i < tracks; i++) {
                AMediaFormat* f = AMediaExtractor_getTrackFormat(ex, i);
                printf("[movie]   pista %zu: %s\n", i, AMediaFormat_toString(f));
                AMediaFormat_delete(f);
            }
        }
        return tracks ? kOk : kUnsupported;
    }
};

// El tipo de contenedor (1-4) no hace falta: AMediaExtractor lo reconoce por el contenido.
Extractor::Extractor(ContainerType) : impl_(new Impl) {}

Extractor::~Extractor() {
    impl_->reset();
    delete impl_;
}

Status Extractor::SetDataSource(const char* path) {
    impl_->reset();
    impl_->ex = AMediaExtractor_new();
    if (NVN_FLAG("verbose_log")) printf("[movie] extractor sobre %s\n", path);
    return impl_->report(AMediaExtractor_setDataSource(impl_->ex, path));
}

Status Extractor::SetDataSource(const void* data, int size) {
    if (!data || size <= 0) return kError;
    auto* s = new Source;
    s->memory = static_cast<const uint8_t*>(data);
    s->size = size;
    if (NVN_FLAG("verbose_log")) printf("[movie] extractor sobre %d bytes en memoria\n", size);
    return impl_->open(s);
}

Status Extractor::SetDataSource(ClientStreamReader* reader, const char* path) {
    if (!reader) return kError;
    impl_->reset();  // el handle anterior se cierra antes de abrir el nuevo
    void* handle = nullptr;
    if (!reader->Open(path, &handle) || !handle) {
        printf("[movie] el lector del juego no abre %s\n", path ? path : "(sin nombre)");
        return kIoError;
    }
    long size = -1;
    reader->GetSize(handle, &size);
    auto* s = new Source;
    s->reader = reader;
    s->handle = handle;
    s->size = size;
    // Copia el vídeo entero a memoria desde ESTE hilo (el del juego) y se lo da al extractor como bloque. Así
    // AMediaExtractor nunca llama de vuelta al lector del juego por binder desde otro hilo, que según el
    // Android/ROM deja el vídeo con 0 pistas. Los vídeos de Rise son pequeños; los enormes siguen por streaming.
    constexpr long kMaxSlurp = 128L << 20;
    if (size > 0 && size <= kMaxSlurp) {
        std::vector<uint8_t> buf;
        buf.resize(static_cast<size_t>(size));
        long got = 0;
        while (got < size) {
            long want = std::min<long>(size - got, 1L << 20);
            long n = reader->ReadAt(handle, got, buf.data() + got, static_cast<size_t>(want));
            if (n <= 0) break;
            got += n;
        }
        if (got == size) {
            reader->Close(handle);
            s->owned = std::move(buf);
            s->memory = s->owned.data();
            s->reader = nullptr;
            s->handle = nullptr;
            if (NVN_FLAG("verbose_log")) {
                printf("[movie] vídeo copiado a memoria (%ld bytes)\n", size);
                dump_boxes(s->memory, static_cast<size_t>(size));
            }
            return impl_->open(s);
        }
        if (NVN_FLAG("verbose_log"))
            printf("[movie] copia a memoria incompleta (%ld de %ld bytes): se lee por streaming\n", got, size);
    }
    if (NVN_FLAG("verbose_log"))
        printf("[movie] extractor sobre el lector del juego (%s, %ld bytes)\n", path ? path : "", size);
    return impl_->open(s);
}

Status Extractor::GetTrackCount(int* count) {
    if (impl_->ff) {
        *count = movie_ff::track_count(impl_->ff);
        return kOk;
    }
    if (!impl_->ex) return kError;
    *count = static_cast<int>(AMediaExtractor_getTrackCount(impl_->ex));
    return kOk;
}

Status Extractor::GetTrackConfiguration(int index, MediaData* out) {
    if (impl_->ff) {
        AMediaFormat* f = movie_ff::track_format(impl_->ff, index);
        if (!f) return kError;
        out->Clear();
        out->store_->format = f;
        return kOk;
    }
    if (!impl_->ex) return kError;
    AMediaFormat* f = AMediaExtractor_getTrackFormat(impl_->ex, index);
    if (!f) return kError;
    out->Clear();
    out->store_->format = f;
    return kOk;
}

Status Extractor::SelectTrack(int index) {
    if (impl_->ff) return movie_ff::select_track(impl_->ff, index, true) ? kOk : kError;
    return impl_->ex ? from_media(AMediaExtractor_selectTrack(impl_->ex, index)) : kError;
}

Status Extractor::UnselectTrack(int index) {
    if (impl_->ff) return movie_ff::select_track(impl_->ff, index, false) ? kOk : kError;
    return impl_->ex ? from_media(AMediaExtractor_unselectTrack(impl_->ex, index)) : kError;
}

// Como NnExtractor::SeekTo (subsdk0+0x1028e8): hacia delante al siguiente fotograma clave, hacia atrás al
// anterior.
Status Extractor::SeekTo(long time_us) {
    if (impl_->ff) {
        int64_t now = movie_ff::sample_time(impl_->ff);
        return movie_ff::seek(impl_->ff, time_us, now < time_us) ? kOk : kError;
    }
    if (!impl_->ex) return kError;
    SeekMode mode = AMediaExtractor_getSampleTime(impl_->ex) < time_us ? AMEDIAEXTRACTOR_SEEK_NEXT_SYNC
                                                                        : AMEDIAEXTRACTOR_SEEK_PREVIOUS_SYNC;
    return from_media(AMediaExtractor_seekTo(impl_->ex, time_us, mode));
}

// La pista de la próxima muestra; al acabarse todas, fin de stream (el juego lo manda entonces a los
// decoders). AMediaExtractor da -1 tanto al final como si falla la lectura: las dos cierran el vídeo.
Status Extractor::GetTrackIndexForAvailableData(size_t* index) {
    if (impl_->ff) {
        int track = movie_ff::next_track(impl_->ff);
        if (track < 0) return kEndOfStream;
        *index = track;
        return kOk;
    }
    if (!impl_->ex) return kError;
    int track = AMediaExtractor_getSampleTrackIndex(impl_->ex);
    if (track < 0) return kEndOfStream;
    *index = track;
    return kOk;
}

// La muestra actual al principio del buffer (NuMediaExtractor::readSampleData deja el rango en [0, tamaño]).
Status Extractor::Read(Buffer* out) {
    if (impl_->ff) {
        ssize_t need = movie_ff::sample_size(impl_->ff);
        if (need < 0) return kEndOfStream;
        if (!out->Base() || need > static_cast<ssize_t>(out->Capacity())) {
            printf("[movie] la muestra no cabe: %zd bytes en %zu\n", need, out->Capacity());
            return kError;
        }
        ssize_t n = movie_ff::read_sample(impl_->ff, static_cast<uint8_t*>(out->Base()), out->Capacity());
        if (n < 0) return kEndOfStream;
        out->SetRange(0, static_cast<int>(n));
        return kOk;
    }
    if (!impl_->ex) return kError;
    if (AMediaExtractor_getSampleTrackIndex(impl_->ex) < 0) return kEndOfStream;
    ssize_t need = AMediaExtractor_getSampleSize(impl_->ex);
    if (!out->Base() || need > static_cast<ssize_t>(out->Capacity())) {
        printf("[movie] la muestra no cabe: %zd bytes en %zu\n", need, out->Capacity());
        return kError;
    }
    ssize_t n = AMediaExtractor_readSampleData(impl_->ex, static_cast<uint8_t*>(out->Base()), out->Capacity());
    if (n < 0) return kEndOfStream;
    out->SetRange(0, static_cast<int>(n));
    return kOk;
}

Status Extractor::Advance() {
    if (impl_->ff) return movie_ff::advance(impl_->ff) ? kOk : kEndOfStream;
    if (!impl_->ex) return kError;
    return AMediaExtractor_advance(impl_->ex) ? kOk : kEndOfStream;
}

Status Extractor::GetSampleTime(long* time_us) {
    if (impl_->ff) {
        int64_t t = movie_ff::sample_time(impl_->ff);
        if (t < 0) return kEndOfStream;
        *time_us = t;
        return kOk;
    }
    if (!impl_->ex) return kError;
    int64_t t = AMediaExtractor_getSampleTime(impl_->ex);
    if (t < 0) return kEndOfStream;
    *time_us = t;
    return kOk;
}

Status Extractor::GetSampleMetaData(MediaData* out) {
    if (impl_->ff) {
        AMediaFormat* f = AMediaFormat_new();
        AMediaFormat_setInt32(f, "is-sync-frame", movie_ff::sample_sync(impl_->ff) ? 1 : 0);
        out->Clear();
        out->store_->format = f;
        return kOk;
    }
    if (!impl_->ex) return kError;
    AMediaFormat* f = AMediaFormat_new();
    media_status_t r = AMediaExtractor_getSampleFormat(impl_->ex, f);
    if (r != AMEDIA_OK) {
        AMediaFormat_delete(f);
        return from_media(r);
    }
    out->Clear();
    out->store_->format = f;
    return kOk;
}

// Todo está ya "en caché": los datos son locales. El final es la duración más larga de las pistas.
Status Extractor::GetBufferedRange(long* start_us, long* end_us) {
    if (impl_->ff) {
        *start_us = 0;
        *end_us = movie_ff::duration_us(impl_->ff);
        return kOk;
    }
    if (!impl_->ex) return kError;
    int64_t end = 0;
    for (size_t i = 0, n = AMediaExtractor_getTrackCount(impl_->ex); i < n; i++) {
        AMediaFormat* f = AMediaExtractor_getTrackFormat(impl_->ex, i);
        int64_t duration;
        if (AMediaFormat_getInt64(f, AMEDIAFORMAT_KEY_DURATION, &duration)) end = std::max(end, duration);
        AMediaFormat_delete(f);
    }
    *start_us = 0;
    *end_us = end;
    return kOk;
}

}  // namespace movie
