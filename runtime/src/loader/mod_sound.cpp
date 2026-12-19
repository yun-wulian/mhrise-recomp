// require("action_sound_player") for PC mods: the module the PC's ActionSoundFx.dll gives REFramework scripts (Action
// Sound FX and its voice packs), done here on Android. A Windows DLL can't load on the phone, so without this the mod
// ran but stayed silent ("audio plugin not loaded").
//
// Sounds are files under the mods' reframework/data folders (the paths are relative to it, as json.load_file's):
// WAV of any common kind read here, MP3 / M4A / OGG decoded by Android (AMediaExtractor + AMediaCodec). They play on an
// AAudio stream of their own, mixed with each other (overlap) or one at a time, at the volume the script sets. Zip
// packs extract here too (a pack with everything in one top folder is taken out of it, as the mod expects its
// rules.json at the top). Pickers and the converter are PC dialogs: they answer "nothing picked".

#include "loader/mod_sound.h"

#include <aaudio/AAudio.h>
#include <fcntl.h>
#include <media/NdkMediaCodec.h>
#include <media/NdkMediaExtractor.h>
#include <media/NdkMediaFormat.h>
#include <unistd.h>
#include <zlib.h>

#include <algorithm>
#include <atomic>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <fstream>
#include <list>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <vector>

#include <lua.hpp>

#include "loader/lua_data.h"

namespace fs = std::filesystem;

namespace mod_lua {
namespace {

constexpr int kRate = 48000;  // the mix's rate (stereo float)

// ---- decoded sounds -------------------------------------------------------------------------------------------------

struct Pcm {
  std::vector<float> samples;  // stereo, interleaved, at kRate
};

uint16_t le16(const uint8_t *p) { return static_cast<uint16_t>(p[0] | p[1] << 8); }
uint32_t le32(const uint8_t *p) { return le16(p) | static_cast<uint32_t>(le16(p + 2)) << 16; }

// Any channel count and rate to stereo at kRate (linear: these are short effects and voices)
std::shared_ptr<Pcm> to_mix(const std::vector<float> &in, int channels, int rate) {
  auto out = std::make_shared<Pcm>();
  if (channels < 1 || rate < 1 || in.empty()) return out;
  const size_t frames = in.size() / channels;
  const double step = static_cast<double>(rate) / kRate;
  const size_t n = static_cast<size_t>(frames / step);
  out->samples.resize(n * 2);
  for (size_t i = 0; i < n; i++) {
    const double pos = i * step;
    const size_t a = static_cast<size_t>(pos);
    const size_t b = std::min(a + 1, frames - 1);
    const float t = static_cast<float>(pos - a);
    for (int c = 0; c < 2; c++) {
      const int src = channels == 1 ? 0 : std::min(c, channels - 1);
      out->samples[i * 2 + c] = in[a * channels + src] * (1 - t) + in[b * channels + src] * t;
    }
  }
  return out;
}

// RIFF/WAVE: PCM 8/16/24/32-bit, float 32/64, WAVE_FORMAT_EXTENSIBLE of those
std::shared_ptr<Pcm> read_wav(const std::vector<uint8_t> &d, std::string *why) {
  if (d.size() < 12 || memcmp(d.data(), "RIFF", 4) != 0 || memcmp(d.data() + 8, "WAVE", 4) != 0) {
    *why = "not a WAV file";
    return nullptr;
  }
  int format = 0, channels = 0, rate = 0, bits = 0;
  const uint8_t *data = nullptr;
  size_t data_size = 0;
  for (size_t p = 12; p + 8 <= d.size();) {
    const uint32_t size = le32(d.data() + p + 4);
    const uint8_t *body = d.data() + p + 8;
    const size_t avail = std::min<size_t>(size, d.size() - p - 8);
    if (!memcmp(d.data() + p, "fmt ", 4) && avail >= 16) {
      format = le16(body);
      channels = le16(body + 2);
      rate = static_cast<int>(le32(body + 4));
      bits = le16(body + 14);
      if (format == 0xFFFE && avail >= 26) format = le16(body + 24);  // (the sub-format GUID's first two bytes)
    } else if (!memcmp(d.data() + p, "data", 4)) {
      data = body;
      data_size = avail;
    }
    p += size_t{8} + size + (size & 1);
  }
  if (!data || channels < 1 || rate < 1) {
    *why = "a WAV without a format or data";
    return nullptr;
  }
  const int bytes = bits / 8;
  if (bits % 8 != 0 || !((format == 1 && bytes >= 1 && bytes <= 4) ||
                          (format == 3 && (bytes == 4 || bytes == 8)))) {
    *why = "a WAV encoding not handled here (format " + std::to_string(format) + ", " + std::to_string(bits) + " bits)";
    return nullptr;
  }
  const size_t count = data_size / bytes;
  std::vector<float> s(count);
  for (size_t i = 0; i < count; i++) {
    const uint8_t *p = data + i * bytes;
    float v = 0;
    if (format == 3 && bytes == 4) {
      memcpy(&v, p, 4);
    } else if (format == 3 && bytes == 8) {
      double x;
      memcpy(&x, p, 8);
      v = static_cast<float>(x);
    } else if (bytes == 1) {
      v = (p[0] - 128) / 128.0f;
    } else if (bytes == 2) {
      v = static_cast<int16_t>(le16(p)) / 32768.0f;
    } else if (bytes == 3) {
      const int32_t x = static_cast<int32_t>(static_cast<uint32_t>(p[0]) << 8 | static_cast<uint32_t>(p[1]) << 16 |
                                             static_cast<uint32_t>(p[2]) << 24);
      v = x / 2147483648.0f;
    } else if (bytes == 4) {
      v = static_cast<int32_t>(le32(p)) / 2147483648.0f;
    }
    s[i] = v;
  }
  return to_mix(s, channels, rate);
}

// Anything Android can decode (MP3, AAC/M4A, OGG, FLAC...)
std::shared_ptr<Pcm> decode_android(const fs::path &path, std::string *why) {
  const int fd = open(path.c_str(), O_RDONLY | O_CLOEXEC);
  if (fd < 0) {
    *why = "can't open the file";
    return nullptr;
  }
  const off_t size = lseek(fd, 0, SEEK_END);
  AMediaExtractor *ex = AMediaExtractor_new();
  std::vector<float> s;
  int channels = 0, rate = 0;
  if (AMediaExtractor_setDataSourceFd(ex, fd, 0, size) != AMEDIA_OK) {
    *why = "Android can't read this audio file";
  } else {
    int track = -1;
    AMediaCodec *codec = nullptr;
    for (size_t t = 0; t < AMediaExtractor_getTrackCount(ex) && track < 0; t++) {
      AMediaFormat *f = AMediaExtractor_getTrackFormat(ex, t);
      const char *mime = nullptr;
      if (AMediaFormat_getString(f, AMEDIAFORMAT_KEY_MIME, &mime) && mime && !strncmp(mime, "audio/", 6)) {
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels);
        AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate);
        codec = AMediaCodec_createDecoderByType(mime);
        if (codec && AMediaCodec_configure(codec, f, nullptr, nullptr, 0) == AMEDIA_OK && AMediaCodec_start(codec) == AMEDIA_OK)
          track = static_cast<int>(t);
        else if (codec) {
          AMediaCodec_delete(codec);
          codec = nullptr;
        }
      }
      AMediaFormat_delete(f);
    }
    if (track < 0) {
      *why = "no audio track Android can decode";
    } else {
      AMediaExtractor_selectTrack(ex, track);
      bool in_done = false, out_done = false, is_float = false;
      for (int guard = 0; !out_done && guard < 200000; guard++) {
        if (!in_done) {
          const ssize_t i = AMediaCodec_dequeueInputBuffer(codec, 5000);
          if (i >= 0) {
            size_t cap = 0;
            uint8_t *buf = AMediaCodec_getInputBuffer(codec, i, &cap);
            const ssize_t n = AMediaExtractor_readSampleData(ex, buf, cap);
            if (n < 0) {
              AMediaCodec_queueInputBuffer(codec, i, 0, 0, 0, AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM);
              in_done = true;
            } else {
              AMediaCodec_queueInputBuffer(codec, i, 0, n, AMediaExtractor_getSampleTime(ex), 0);
              AMediaExtractor_advance(ex);
            }
          }
        }
        AMediaCodecBufferInfo info;
        const ssize_t o = AMediaCodec_dequeueOutputBuffer(codec, &info, 5000);
        if (o >= 0) {
          size_t cap = 0;
          const uint8_t *buf = AMediaCodec_getOutputBuffer(codec, o, &cap);
          if (buf && info.size > 0) {
            const uint8_t *p = buf + info.offset;
            if (is_float) {
              const size_t n = info.size / 4;
              const size_t at = s.size();
              s.resize(at + n);
              memcpy(s.data() + at, p, n * 4);
            } else {
              const size_t n = info.size / 2;
              for (size_t k = 0; k < n; k++) s.push_back(static_cast<int16_t>(le16(p + 2 * k)) / 32768.0f);
            }
          }
          AMediaCodec_releaseOutputBuffer(codec, o, false);
          if (info.flags & AMEDIACODEC_BUFFER_FLAG_END_OF_STREAM) out_done = true;
        } else if (o == AMEDIACODEC_INFO_OUTPUT_FORMAT_CHANGED) {
          AMediaFormat *f = AMediaCodec_getOutputFormat(codec);
          AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_CHANNEL_COUNT, &channels);
          AMediaFormat_getInt32(f, AMEDIAFORMAT_KEY_SAMPLE_RATE, &rate);
          int32_t enc = 0;
          if (AMediaFormat_getInt32(f, "pcm-encoding", &enc)) is_float = enc == 4;  // (AudioFormat.ENCODING_PCM_FLOAT)
          AMediaFormat_delete(f);
        } else if (in_done && o == AMEDIACODEC_INFO_TRY_AGAIN_LATER && guard > 100000) {
          break;
        }
      }
      AMediaCodec_stop(codec);
      AMediaCodec_delete(codec);
      if (s.empty()) *why = "the decoder gave no sound";
    }
  }
  AMediaExtractor_delete(ex);
  close(fd);
  if (s.empty()) return nullptr;
  return to_mix(s, channels, rate);
}

// ---- the mix --------------------------------------------------------------------------------------------------------

struct Voice {
  std::shared_ptr<Pcm> pcm;
  size_t at = 0;
  float volume = 1;
};

std::mutex g_mu;  // all of the below
std::list<Voice> g_voices;
std::map<std::string, std::shared_ptr<Pcm>> g_cache;  // decoded sounds, by path
size_t g_cache_bytes = 0;
float g_master = 1;
std::string g_file, g_error;
AAudioStream *g_stream = nullptr;
std::atomic<bool> g_reopen{false};

aaudio_data_callback_result_t mix(AAudioStream *, void *, void *audio, int32_t frames) {
  auto *out = static_cast<float *>(audio);
  std::fill(out, out + frames * 2, 0.0f);
  std::unique_lock lock(g_mu, std::try_to_lock);  // (never wait in the audio callback: a frame of silence instead)
  if (!lock.owns_lock()) return AAUDIO_CALLBACK_RESULT_CONTINUE;
  for (auto it = g_voices.begin(); it != g_voices.end();) {
    const auto &s = it->pcm->samples;
    const float v = it->volume * g_master;
    const size_t left = (s.size() - it->at) / 2;
    const size_t n = std::min<size_t>(left, static_cast<size_t>(frames));
    for (size_t i = 0; i < n * 2; i++) out[i] += s[it->at + i] * v;
    it->at += n * 2;
    it = it->at >= s.size() ? g_voices.erase(it) : std::next(it);
  }
  for (int i = 0; i < frames * 2; i++) out[i] = std::clamp(out[i], -1.0f, 1.0f);
  return AAUDIO_CALLBACK_RESULT_CONTINUE;
}

void on_error(AAudioStream *, void *, aaudio_result_t) { g_reopen = true; }  // (closed from play(), not here)

bool ensure_stream() {  // g_mu held
  if (g_reopen.exchange(false) && g_stream) {
    AAudioStream_close(g_stream);
    g_stream = nullptr;
  }
  if (g_stream) return true;
  AAudioStreamBuilder *b = nullptr;
  if (AAudio_createStreamBuilder(&b) != AAUDIO_OK) return false;
  AAudioStreamBuilder_setFormat(b, AAUDIO_FORMAT_PCM_FLOAT);
  AAudioStreamBuilder_setChannelCount(b, 2);
  AAudioStreamBuilder_setSampleRate(b, kRate);
  AAudioStreamBuilder_setPerformanceMode(b, AAUDIO_PERFORMANCE_MODE_LOW_LATENCY);
  AAudioStreamBuilder_setUsage(b, AAUDIO_USAGE_GAME);
  AAudioStreamBuilder_setDataCallback(b, mix, nullptr);
  AAudioStreamBuilder_setErrorCallback(b, on_error, nullptr);
  aaudio_result_t r = AAudioStreamBuilder_openStream(b, &g_stream);
  AAudioStreamBuilder_delete(b);
  if (r == AAUDIO_OK) r = AAudioStream_requestStart(g_stream);
  if (r != AAUDIO_OK) {
    if (g_stream) AAudioStream_close(g_stream);
    g_stream = nullptr;
    g_error = std::string("no audio output (") + AAudio_convertResultToText(r) + ")";
    printf("[mod sound] %s\n", g_error.c_str());
    return false;
  }
  printf("[mod sound] audio output open (%d Hz)\n", AAudioStream_getSampleRate(g_stream));
  return true;
}

// ---- paths ----------------------------------------------------------------------------------------------------------

// Upvalue 1 of every function: the app's reframework folder
fs::path private_root(lua_State *L) { return fs::path(lua_tostring(L, lua_upvalueindex(1))); }

bool safe_relative(const std::string &rel) {
  if (rel.empty() || rel.front() == '/' || rel.find('\0') != std::string::npos) return false;
  for (const auto &part : fs::path(rel))
    if (part == "." || part == "..") return false;
  return true;
}

bool within_data(const fs::path &root, const fs::path &relative) {
  std::error_code ec;
  auto path = root;
  if (fs::is_symlink(path, ec)) return false;
  for (const auto &part : relative) {
    path /= part;
    if (fs::is_symlink(path, ec) || (ec && ec != std::errc::no_such_file_or_directory)) return false;
  }
  return true;
}

std::string clean(std::string rel) {
  std::replace(rel.begin(), rel.end(), '\\', '/');
  while (rel.rfind("./", 0) == 0) rel.erase(0, 2);
  for (const char *prefix : {"reframework/data/", "data/"})
    if (rel.rfind(prefix, 0) == 0) rel.erase(0, strlen(prefix));
  return rel;
}

// A data file to read: the app's data folder first, then each mod's
fs::path find_data(lua_State *L, const std::string &rel) {
  std::error_code ec;
  for (const auto &root : framework_roots(private_root(L)))
    if (auto p = root / "data" / rel; within_data(root, fs::path("data") / rel) && fs::is_regular_file(p, ec)) return p;
  return {};
}

std::vector<uint8_t> read_all(const fs::path &p) {
  std::ifstream f(p, std::ios::binary);
  return std::vector<uint8_t>(std::istreambuf_iterator<char>(f), {});
}

// ---- zip --------------------------------------------------------------------------------------------------------------

bool extract_zip(const fs::path &zip, const fs::path &dest, std::string *why) {
  const std::vector<uint8_t> d = read_all(zip);
  if (d.size() < 22) return *why = "not a zip", false;
  size_t eocd = std::string::npos;
  for (size_t p = d.size() - 22; p + 1 > 0 && d.size() - p < 22 + 65536; p--) {
    if (le32(d.data() + p) == 0x06054b50) {
      eocd = p;
      break;
    }
    if (p == 0) break;
  }
  if (eocd == std::string::npos) return *why = "not a zip (no directory)", false;
  const size_t count = le16(d.data() + eocd + 10);
  size_t at = le32(d.data() + eocd + 16);
  struct Entry {
    std::string name;
    size_t local, csize, size;
    uint32_t crc;
    int method;
  };
  std::vector<Entry> entries;
  for (size_t i = 0; i < count && at + 46 <= d.size(); i++) {
    const uint8_t *c = d.data() + at;
    if (le32(c) != 0x02014b50) break;
    Entry e;
    e.crc = le32(c + 16);
    e.method = le16(c + 10);
    e.csize = le32(c + 20);
    e.size = le32(c + 24);
    const size_t nlen = le16(c + 28), xlen = le16(c + 30), clen = le16(c + 32);
    e.local = le32(c + 42);
    if (at + 46 + nlen > d.size()) break;
    e.name.assign(reinterpret_cast<const char *>(c + 46), nlen);
    std::replace(e.name.begin(), e.name.end(), '\\', '/');
    if (!safe_relative(e.name)) return *why = "invalid archive path", false;
    entries.push_back(e);
    at += 46 + nlen + xlen + clen;
  }
  if (entries.size() != count) return *why = "incomplete zip directory", false;
  if (entries.empty()) return *why = "an empty zip", false;
  // Everything in one top folder ("Pack/rules.json"): taken out of it, as the mod reads rules.json at the top
  std::string strip;
  if (auto slash = entries[0].name.find('/'); slash != std::string::npos) {
    strip = entries[0].name.substr(0, slash + 1);
    for (const auto &e : entries)
      if (e.name.rfind(strip, 0) != 0 || e.name == "rules.json") {
        strip.clear();
        break;
      }
  }
  std::error_code ec;
  fs::create_directories(dest, ec);
  int written = 0;
  for (const auto &e : entries) {
    std::string name = e.name.substr(strip.size());
    if (name.empty()) continue;
    if (!safe_relative(name) || !within_data(dest, name)) return *why = "invalid output path", false;
    if (name.back() == '/') {
      if (!name.empty() && safe_relative(name)) fs::create_directories(dest / name, ec);
      continue;
    }
    if (e.local + 30 > d.size() || le32(d.data() + e.local) != 0x04034b50) return *why = "invalid entry", false;
    const size_t start = e.local + 30 + le16(d.data() + e.local + 26) + le16(d.data() + e.local + 28);
    if (start + e.csize > d.size()) return *why = "invalid sound size", false;
    const fs::path p = dest / name;
    fs::create_directories(p.parent_path(), ec);
    if (ec) return *why = ec.message(), false;
    std::string tmp = p.string() + ".XXXXXX";
    int fd = mkstemp(tmp.data());
    if (fd < 0) return *why = "cannot stage " + name, false;
    FILE *file = fdopen(fd, "wb");
    if (!file) {
      close(fd);
      unlink(tmp.c_str());
      return *why = "cannot open " + name, false;
    }
    uint32_t crc = 0;
    size_t written_bytes = 0;
    auto save = [&](const uint8_t *data, size_t bytes) {
      if (bytes > e.size - written_bytes || fwrite(data, 1, bytes, file) != bytes) return false;
      crc = crc32(crc, data, bytes);
      written_bytes += bytes;
      return true;
    };
    bool ok = false;
    if (e.method == 0) {
      ok = e.csize == e.size && save(d.data() + start, e.size);
    } else if (e.method == 8) {
      z_stream z{};
      if (inflateInit2(&z, -MAX_WBITS) == Z_OK) {
        z.next_in = const_cast<Bytef *>(d.data() + start);
        z.avail_in = static_cast<uInt>(e.csize);
        uint8_t chunk[32768];
        for (;;) {
          z.next_out = chunk;
          z.avail_out = sizeof chunk;
          int rc = inflate(&z, Z_NO_FLUSH);
          if (!save(chunk, sizeof chunk - z.avail_out)) break;
          if (rc != Z_OK) {
            ok = rc == Z_STREAM_END;
            break;
          }
        }
        inflateEnd(&z);
      }
    }
    if (fclose(file) != 0 || !ok || written_bytes != e.size || crc != e.crc || rename(tmp.c_str(), p.c_str()) != 0) {
      unlink(tmp.c_str());
      return *why = "could not extract " + name, false;
    }
    written++;
  }
  if (!written) return *why = "nothing could be extracted", false;
  printf("[mod sound] %s: %d files extracted%s\n", zip.filename().c_str(), written,
         strip.empty() ? "" : (" (out of its folder " + strip + ")").c_str());
  return true;
}

// ---- the module -------------------------------------------------------------------------------------------------------

int play(lua_State *L) {
  const std::string rel = clean(luaL_checkstring(L, 1));
  const float volume = static_cast<float>(luaL_optnumber(L, 2, 1.0));
  const bool overlap = lua_toboolean(L, 3);
  if (!safe_relative(rel)) {
    lua_pushboolean(L, 0);
    return 1;
  }
  std::shared_ptr<Pcm> pcm;
  {
    std::lock_guard lock(g_mu);
    if (auto it = g_cache.find(rel); it != g_cache.end()) pcm = it->second;
  }
  std::string why;
  if (!pcm) {
    const fs::path path = find_data(L, rel);
    if (path.empty()) {
      why = "not found: " + rel;
    } else {
      std::string ext = path.extension().string();
      std::transform(ext.begin(), ext.end(), ext.begin(), ::tolower);
      pcm = ext == ".wav" ? read_wav(read_all(path), &why) : nullptr;
      if (!pcm) pcm = decode_android(path, &why);  // (also a .wav of another kind, which Android may read)
    }
    std::lock_guard lock(g_mu);
    if (pcm) {
      g_cache_bytes += pcm->samples.size() * 4;
      g_cache[rel] = pcm;
      while (g_cache_bytes > (64u << 20) && !g_cache.empty()) {  // (64 MB of decoded sound at most)
        auto victim = g_cache.begin();
        if (victim->first == rel) ++victim;
        if (victim == g_cache.end()) break;
        g_cache_bytes -= victim->second->samples.size() * 4;
        g_cache.erase(victim);
      }
    } else {
      static int logged = 0;
      if (logged++ < 20) printf("[mod sound] %s: %s\n", rel.c_str(), why.c_str());
      g_error = why;
    }
  }
  bool ok = false;
  if (pcm && !pcm->samples.empty()) {
    std::lock_guard lock(g_mu);
    if (ensure_stream()) {
      if (!overlap) g_voices.clear();
      if (g_voices.size() >= 16) g_voices.pop_front();
      g_voices.push_back({pcm, 0, std::clamp(volume, 0.0f, 4.0f)});
      g_file = rel;
      g_error.clear();
      ok = true;
    }
  }
  lua_pushboolean(L, ok);
  return 1;
}

int stop(lua_State *) {
  std::lock_guard lock(g_mu);
  g_voices.clear();
  return 0;
}

int set_volume(lua_State *L) {
  std::lock_guard lock(g_mu);
  g_master = std::clamp(static_cast<float>(luaL_optnumber(L, 1, 1.0)), 0.0f, 4.0f);
  return 0;
}

int is_playing(lua_State *L) {
  std::lock_guard lock(g_mu);
  lua_pushboolean(L, !g_voices.empty());
  return 1;
}

int get_status(lua_State *L) {
  std::lock_guard lock(g_mu);
  lua_createtable(L, 0, 4);
  lua_pushboolean(L, !g_voices.empty());
  lua_setfield(L, -2, "playing");
  lua_pushstring(L, g_file.c_str());
  lua_setfield(L, -2, "file");
  lua_pushstring(L, g_error.c_str());
  lua_setfield(L, -2, "error");
  lua_pushnumber(L, g_master);
  lua_setfield(L, -2, "volume");
  return 1;
}

int get_data_dir(lua_State *L) {
  lua_pushstring(L, (private_root(L) / "data").c_str());
  return 1;
}

// remove_path(rel): a file or folder under the app's data folder (never outside it)
int remove_path(lua_State *L) {
  const std::string rel = clean(luaL_checkstring(L, 1));
  std::error_code ec;
  bool ok = false;
  if (safe_relative(rel)) {
    const auto root = private_root(L);
    if (within_data(root, fs::path("data") / rel)) {
      const fs::path p = root / "data" / rel;
      if (fs::exists(p, ec) && fs::remove_all(p, ec) > 0 && !ec) ok = true;
    }
    std::lock_guard lock(g_mu);
    for (auto it = g_cache.begin(); it != g_cache.end();) {  // (a sound deleted and made again plays the new one)
      if (it->first.rfind(rel, 0) == 0) {
        g_cache_bytes -= it->second->samples.size() * 4;
        it = g_cache.erase(it);
      } else {
        ++it;
      }
    }
  }
  lua_pushboolean(L, ok);
  return 1;
}

// extract_zip(zip, dest): both relative to the data folder; dest in the app's own
int extract_zip_lua(lua_State *L) {
  const std::string zip = clean(luaL_checkstring(L, 1)), dest = clean(luaL_checkstring(L, 2));
  bool ok = false;
  std::string why = "bad path";
  if (safe_relative(zip) && safe_relative(dest) && within_data(private_root(L), fs::path("data") / dest)) {
    const fs::path src = find_data(L, zip);
    if (src.empty()) why = "not found: " + zip;
    else ok = extract_zip(src, private_root(L) / "data" / dest, &why);
  }
  if (ok) {
    std::lock_guard lock(g_mu);
    g_cache.clear();
    g_cache_bytes = 0;
  }
  if (!ok) printf("[mod sound] extract %s: %s\n", zip.c_str(), why.c_str());
  lua_pushboolean(L, ok);
  return 1;
}

int nothing_picked(lua_State *L) {  // (the PC's file dialogs: on the phone, files go in the mod's folders instead)
  lua_pushliteral(L, "");
  return 1;
}

int not_here(lua_State *L) {  // (zip packing and audio conversion: PC only for now)
  lua_pushboolean(L, 0);
  return 1;
}

int open_module(lua_State *L) {
  static const luaL_Reg functions[] = {
      {"play", play},
      {"stop", stop},
      {"set_volume", set_volume},
      {"is_playing", is_playing},
      {"get_status", get_status},
      {"get_data_dir", get_data_dir},
      {"remove_path", remove_path},
      {"extract_zip", extract_zip_lua},
      {"create_zip", not_here},
      {"convert_audio", not_here},
      {"pick_zip", nothing_picked},
      {"pick_audio", nothing_picked},
      {"import_folder", nothing_picked},
      {nullptr, nullptr},
  };
  lua_newtable(L);
  lua_pushvalue(L, lua_upvalueindex(1));
  luaL_setfuncs(L, functions, 1);
  lua_pushboolean(L, 1);
  lua_setfield(L, -2, "android");
  return 1;
}

}  // namespace

void add_sound_player(lua_State *L, const fs::path &private_root) {
  {
    std::lock_guard lock(g_mu);
    g_voices.clear();
    g_cache.clear();
    g_cache_bytes = 0;
    g_file.clear();
    g_error.clear();
  }
  lua_getglobal(L, "package");
  lua_getfield(L, -1, "preload");
  lua_pushstring(L, private_root.c_str());
  lua_pushcclosure(L, open_module, 1);
  lua_setfield(L, -2, "action_sound_player");
  lua_pop(L, 2);
}

}  // namespace mod_lua
