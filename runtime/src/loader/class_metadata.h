#pragma once
#include "loader/class_provider.h"
#include "loader/tdb71.h"
#include <bit>
#include <optional>

namespace rise {
// TDB71 uses MurmurHash3 x86_32 with seed -1 on the UTF-8 qualified name.
inline uint32_t class_name_hash(std::string_view name) {
  uint32_t h = UINT32_MAX;
  auto mix = [](uint32_t k) { return std::rotl(k * 0xcc9e2d51u, 15) * 0x1b873593u; };
  size_t i = 0;
  for (; i + 4 <= name.size(); i += 4) {
    uint32_t k;
    memcpy(&k, name.data() + i, 4);
    h = std::rotl(h ^ mix(k), 13) * 5 + 0xe6546b64u;
  }
  uint32_t tail = 0;
  memcpy(&tail, name.data() + i, name.size() - i);
  h ^= mix(tail) ^ uint32_t(name.size());
  h = (h ^ (h >> 16)) * 0x85ebca6bu;
  h = (h ^ (h >> 13)) * 0xc2b2ae35u;
  return h ^ (h >> 16);
}

struct ClassTables {
  using Buffer = std::vector<uint8_t>;
  Buffer types, impls, methods, method_impls, strings, parameters, bytes;
  uint32_t original_types, original_methods, object, object_ctor;
  std::unordered_map<uint32_t, uint32_t> added_hashes;
  std::vector<void (*)()> entries;  // null for constructors delegated to System.Object

  ClassTables(const Tdb &db, std::span<const provider::Class *const> declarations)
      : original_types(db.types.size() / 72), original_methods(db.methods.size() / 12),
        object(db.find("System.Object")), object_ctor(read<uint32_t>(db.types, object * 72ull + 32) & 0x3fffff) {
    if (!object || !object_ctor || read<uint32_t>(db.types, object * 72ull + 24) != class_name_hash("System.Object"))
      throw std::runtime_error("Unexpected TDB71 System.Object layout");
    // In particular, appending a single signature must not double the 19 MiB byte pool.
    size_t classes = declarations.size(), members = classes, args = 0, text = 0, signatures = 0;
    for (auto *c : declarations) {
      members += c->count;
      text += strlen(c->name) + 1 + sizeof(".ctor");
      for (const auto &m : std::span(c->methods, c->count)) {
        args += m.count;
        signatures += 11 + m.count * 4ull;  // header, parameter IDs and up to three alignment bytes
        text += strlen(m.name) + 1;
        for (const auto &p : std::span(m.parameters, m.count)) text += strlen(p.name) + 1;
      }
    }
    auto copy = [](Buffer &target, Bytes original, size_t extra) {
      target.reserve(original.size() + extra);
      target.insert(target.end(), original.begin(), original.end());
    };
    copy(types, db.types, classes * 72);
    copy(impls, db.type_impls, classes * 48);
    copy(methods, db.methods, members * 12);
    copy(method_impls, db.method_impls, members * 12);
    copy(strings, db.strings, text);
    copy(parameters, db.parameters, args * 12);
    copy(bytes, db.byte_pool, signatures);
    entries.reserve(members);
  }
  template<class T> static void put(uint8_t *dst, T value) { memcpy(dst, &value, sizeof(value)); }

  // Match the engine's inclusive binary search (including its choice among original hash collisions).
  std::optional<uint32_t> by_hash(uint32_t hash) const {
    if (auto i = added_hashes.find(hash); i != added_hashes.end()) return i->second;
    int lo = 0, hi = int(original_types) - 1;
    while (lo <= hi) {
      int mid = (lo + hi) / 2;
      uint32_t found = read<uint32_t>(types, mid * 72ull + 24);
      if (hash == found) return read<uint32_t>(types, mid * 72ull) & id_mask;
      if (found < hash) lo = mid + 1;
      else hi = mid - 1;
    }
    return std::nullopt;
  }
  uint32_t add_string(std::string_view s) {
    if (strings.size() + s.size() + 1 >= (1u << 28)) throw std::runtime_error("TDB string pool full");
    uint32_t offset = strings.size();
    strings.insert(strings.end(), s.begin(), s.end());
    strings.push_back(0);
    return offset;
  }
  // Select the generated ARM64 reflection wrapper by exact managed signature.
  static uint32_t recipe(const Tdb &db, const provider::Method &m) {
    std::vector<uint32_t> ids{db.find(m.result)};
    for (uint32_t i = 0; i < m.count; ++i) ids.push_back(db.find(m.parameters[i].type));
    if (std::find(ids.begin(), ids.end(), 0) != ids.end())
      throw std::runtime_error("Unknown managed type in " + std::string(m.name));
    for (uint32_t i = 1; i < db.methods.size() / 12; ++i) {
      const auto sig = db.signature_offset(i);
      if (!sig || read<uint16_t>(db.byte_pool, sig) != m.count || !read<uint16_t>(db.byte_pool, sig + 2)) continue;
      if (read<uint16_t>(db.method_impl(i), 4) & (0x10 | 0x40 | 0x400)) continue;
      auto owner = read<uint32_t>(db.methods, i * 12ull) & id_mask;
      if (((read<uint32_t>(db.types, owner * 72ull + 44) >> 26) & 7) != 1) continue;
      bool match = true;
      for (size_t slot = 0; slot < ids.size(); ++slot) {
        auto row = db.parameter_row(sig, slot);
        if (row >= db.parameters.size() / 12 || !db.plain_parameter(sig, slot) ||
            db.parameter_type(sig, slot) != ids[slot]) { match = false; break; }
      }
      if (match) return sig;
    }
    throw std::runtime_error("No ARM64 instance invocation signature for " + std::string(m.name));
  }
  uint32_t signature(const Tdb &db, const provider::Method &m) {
    auto source = recipe(db, m);
    auto start = (bytes.size() + 3) & ~size_t(3);
    if (start + 8 + m.count * 4ull >= (1u << 26) ||
        parameters.size() / 12 + m.count > std::bit_ceil(db.parameters.size() / 12))
      throw std::runtime_error("TDB71 signature encoding limit exceeded");
    bytes.resize(start + 8 + m.count * 4ull);
    memcpy(bytes.data() + start, db.byte_pool.data() + source, 8); // wrapper and return parameter
    for (uint32_t i = 0; i < m.count; ++i) {
      auto row = db.parameter_row(source, i + 1);
      uint8_t param[12]{};
      put(param + 4, add_string(m.parameters[i].name));
      put(param + 8, read<uint32_t>(db.parameters, row * 12ull + 8) & id_mask);
      put(bytes.data() + start + 8 + i * 4ull, uint32_t(parameters.size() / 12));
      parameters.insert(parameters.end(), param, param + 12);
    }
    return start;
  }
  void add_method(uint32_t type, std::string_view name, uint32_t sig, void (*entry)()) {
    auto impl = method_impls.size() / 12;
    if (impl > id_mask || methods.size() / 12 >= (1u << 22)) throw std::runtime_error("TDB method table full");
    uint8_t def[12]{}, info[12]{};
    put(def, type | ((sig & 0x1fff) << 19));
    put(def + 4, uint32_t(impl) | ((sig >> 13) << 19));
    put(info + 2, int16_t(-1));
    put(info + 4, uint16_t(entry ? 6 : 0x1886));
    put(info + 8, add_string(name));
    methods.insert(methods.end(), def, def + 12);
    method_impls.insert(method_impls.end(), info, info + 12);
    entries.push_back(entry);
  }
  void add(const Tdb &db, const provider::Class &spec) {
    std::string_view name(spec.name);
    auto dot = name.rfind('.');
    auto hash = class_name_hash(name);
    uint32_t id = types.size() / 72, impl_id = impls.size() / 48;
    if (dot == name.npos || !dot || dot + 1 == name.size() || !hash || by_hash(hash))
      throw std::runtime_error("Invalid or colliding managed class name: " + std::string(name));
    if (id > id_mask || impl_id >= (1u << 18) || spec.count >= UINT16_MAX)
      throw std::runtime_error("TDB71 class layout limit exceeded");
    uint32_t first = methods.size() / 12;
    add_method(id, ".ctor", db.signature_offset(object_ctor), nullptr);
    for (uint32_t k = 0; k < spec.count; ++k) {
      const auto &m = spec.methods[k];
      if (!m.entry || !m.name || !*m.name || *m.name == '.') throw std::runtime_error("Invalid instance method");
      add_method(id, m.name, signature(db, m), m.entry);
    }
    auto proto = db.find("System.Diagnostics.Stopwatch");
    if (!proto) throw std::runtime_error("Missing managed class prototype");
    uint8_t def[72]{}, impl[48]{};
    // Ordinary zero-field classes inherit Object's interface list, managed slots
    // and native slot count. The raw NS relocator adjusts the latter itself.
    auto base = object * 72ull;
    put(def, uint64_t(id) | (uint64_t(object) << 19));
    put(def + 8, uint64_t(impl_id) << 38);
    put(def + 16, read<uint32_t>(db.types, proto * 72ull + 16) & ~0xd90001a0u);
    put(def + 24, hash);
    put(def + 28, hash);
    put(def + 32, uint64_t(first) | (uint64_t(first) << 22) | (uint64_t(db.fields.size() / 8) << 44));
    put(def + 44, read<uint32_t>(db.types, base + 44));
    put(def + 48, read<uint64_t>(db.types, base + 48));
    memcpy(impl, db.impl(base).data(), sizeof(impl));
    put(impl, add_string(name.substr(dot + 1)));
    put(impl + 4, add_string(name.substr(0, dot)));
    put(impl + 24, uint16_t(spec.count + 1));
    types.insert(types.end(), def, def + sizeof(def));
    impls.insert(impls.end(), impl, impl + sizeof(impl));
    added_hashes.emplace(hash, id);
  }
  void publish(Tdb &db) {
    // The NS relocator adds the header address to each nonzero 64-bit offset.
    // Stage all allocations before changing either the game header or Lua spans.
    auto table = [&](size_t pointer, size_t count, size_t stride, Buffer &storage, Bytes &view) {
      put(db.header + pointer, uintptr_t(storage.data()) - uintptr_t(db.header));
      put(db.header + count, uint32_t(storage.size() / stride));
      view = storage;
    };
    table(0x60, 0x0c, 72, types, db.types);
    table(0x68, 0x18, 48, impls, db.type_impls);
    table(0x70, 0x10, 12, methods, db.methods);
    table(0x78, 0x20, 12, method_impls, db.method_impls);
    table(0xa8, 0x30, 12, parameters, db.parameters);
    table(0xd0, 0x50, 1, strings, db.strings);
    table(0xd8, 0x54, 1, bytes, db.byte_pool);
    db.resolved_names.clear();
  }
};
}
