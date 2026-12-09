#include "loader/class_injector.h"
#include "loader/class_metadata.h"
#include <android/log.h>
#include <dlfcn.h>
#include <sys/stat.h>
#include <unistd.h>
#include <cerrno>
#include <memory>

namespace rise {
namespace {
namespace fs = std::filesystem;
// Switch 16.0.1. SetInvokeTable is the last native-entry registration call
// after the first builder, before any managed startup callbacks run.
constexpr size_t find_name = 0x6b4b504, find_hash = 0x6b51a78, set_invoke_call = 0x15514c;
constexpr size_t set_invoke_table = 0x6b50978, method_base = 0x6b72d50;
constexpr size_t active_tdb = 0x12a7a698, runtime_types = 0x12a7a790;

struct LibraryClose { void operator()(void *p) const { dlclose(p); } };
using Library = std::unique_ptr<void, LibraryClose>;
struct Registry {
  Module &main;
  ClassTables tables;
  std::vector<Library> providers;
  uintptr_t first_entry{};
  Registry(Module &m, const Tdb &db, std::span<const provider::Class *const> declarations)
      : main(m), tables(db, declarations) {}
};
std::unique_ptr<Registry> registry;
struct StagedLibrary {
  std::string path;
  explicit StagedLibrary(const fs::path &directory) : path((directory / "rise-provider-XXXXXX").string()) {
    int fd = mkstemp(path.data());
    if (fd < 0) throw std::runtime_error("Cannot stage class provider: " + std::string(strerror(errno)));
    close(fd);
  }
  ~StagedLibrary() { unlink(path.c_str()); }
};
Library load_provider(const fs::path &path, const fs::path &private_dir) {
  // The selected mod directory may be on a noexec mount. Load a read-only
  // private copy and unlink it once bionic holds the mapping.
  StagedLibrary image(private_dir);
  fs::copy_file(path, image.path, fs::copy_options::overwrite_existing);
  if (chmod(image.path.c_str(), S_IRUSR) < 0)
    throw std::runtime_error("Cannot protect class provider: " + std::string(strerror(errno)));
  Library lib(dlopen(image.path.c_str(), RTLD_NOW | RTLD_LOCAL));
  if (!lib) throw std::runtime_error(path.string() + ": " + dlerror());
  return lib;
}

const uint8_t *lookup(uint32_t hash) {
  auto &r = *registry;
  auto &t = r.tables;
  // The engine exposes zero types until its first relocated header is active.
  auto **base = reinterpret_cast<uint8_t **>(r.main.addr(active_tdb + 0x60));
  if (!*base) return nullptr;
  auto id = t.by_hash(hash);
  return id ? *base + *id * 72ull : nullptr;
}
const uint8_t *lookup_name(void *, const char *name) {
  return name ? lookup(class_name_hash(name)) : nullptr;
}
void *lookup_runtime(void *, uint32_t hash) {
  auto *def = lookup(hash);
  auto **runtime = *reinterpret_cast<void ***>(registry->main.addr(runtime_types));
  return def && runtime ? runtime[read<uint32_t>({def, 72}, 0) & id_mask] : nullptr;
}

void finish_registration(void *vm, void *invoke, uint32_t count) {
  auto &r = *registry;
  reinterpret_cast<void (*)(void *, void *, uint32_t)>(r.main.addr(set_invoke_table))(vm, invoke, count);
  auto &t = r.tables;
  auto info = [&](uint32_t id) { return read<uintptr_t *>(t.types, id * 72ull + 64); };
  auto *parent = info(t.object);
  auto ctor = read<int32_t>(t.methods, t.object_ctor * 12ull + 8);
  auto impl = (read<uint64_t>(t.types, t.object * 72ull + 8) >> 38) & 0x3ffff;
  auto slots = (read<uint64_t>(t.impls, impl * 48 + 16) >> 17) & 0xffff;
  auto **runtime = *reinterpret_cast<void ***>(r.main.addr(runtime_types));
  if (!parent || !parent[-2] || !ctor || !runtime)
    __android_log_assert("System.Object", "ClassInjector", "Original runtime entries missing after VM startup");
  for (auto [hash, id] : t.added_hashes) {
    auto *own = info(id);
    if (!own || !own[-2] || own[0] != uintptr_t(t.types.data() + id * 72ull) || !runtime[id] ||
        lookup_runtime(vm, hash) != runtime[id])
      __android_log_assert("ObjectInfo", "ClassInjector", "VM failed to initialize class %u", id);
    memcpy(reinterpret_cast<void *>(own[-2]), reinterpret_cast<void *>(parent[-2]), slots * sizeof(void *));
    auto index = read<uint32_t>(t.types, id * 72ull + 32) & 0x3fffff;
    ClassTables::put(t.methods.data() + index * 12ull + 8, ctor);
  }
  __android_log_print(ANDROID_LOG_INFO, "ClassInjector", "VM registered %zu custom classes (%u -> %zu types)",
                      t.added_hashes.size(), t.original_types, t.types.size() / 72);
}

void install(Registry &r, Tdb &db) {
  auto &m = r.main;
  auto &t = r.tables;
  // Stubs grow down from the NSO base. Native Lua hook slots grow up from
  // the other end; the first 4096 bytes belong to the startup probes.
  size_t bytes = (3 + t.entries.size()) * 16;
  if (bytes > Module::kProbeAreaSize - 4096) throw std::runtime_error("Class provider entries exceed hook area");
  auto start = m.addr(0) - bytes;
  auto stub = [&](size_t i, uintptr_t target) {
    auto *code = reinterpret_cast<uint32_t *>(start + i * 16);
    code[0] = 0x58000050; // ldr x16, +8
    code[1] = 0xd61f0200; // br x16 (preserve arguments and caller's LR)
    memcpy(code + 2, &target, 8);
  };
  auto branch = [&](size_t site, size_t index, uint32_t opcode) {
    auto delta = intptr_t(start + index * 16) - intptr_t(m.addr(site));
    if (delta % 4 || delta < -(1 << 27) || delta >= (1 << 27))
      throw std::runtime_error("Class provider entry outside branch range");
    return opcode | (uint32_t(delta / 4) & 0x3ffffff);
  };
  uint32_t name_jump = branch(find_name, 0, 0x14000000), hash_jump = branch(find_hash, 1, 0x14000000);
  uint32_t bind_call = branch(set_invoke_call, 2, 0x94000000);
  stub(0, uintptr_t(&lookup_name));
  stub(1, uintptr_t(&lookup_runtime));
  stub(2, uintptr_t(&finish_registration));
  r.first_entry = start + 48;
  for (size_t i = 0; i < t.entries.size(); ++i) {
    if (!t.entries[i]) continue;
    stub(3 + i, uintptr_t(t.entries[i]));
    auto offset = int32_t(intptr_t(r.first_entry + 16 * i) - intptr_t(m.addr(method_base)));
    ClassTables::put(t.methods.data() + 12ull * (t.original_methods + i) + 8, offset);
  }
  ClassTables::put(m.base + find_name, name_jump);
  ClassTables::put(m.base + find_hash, hash_jump);
  ClassTables::put(m.base + set_invoke_call, bind_call);
  m.class_entry_bytes = bytes;
  t.publish(db);
}
}

bool is_class_method_entry(uint32_t method, uintptr_t address) {
  if (!registry || method < registry->tables.original_methods) return false;
  size_t i = method - registry->tables.original_methods;
  return i < registry->tables.entries.size() && registry->tables.entries[i] && address == registry->first_entry + 16 * i;
}
void install_class_providers(Module &m, Tdb &db, const std::vector<fs::path> &roots) {
  std::vector<fs::path> paths;
  for (const auto &root : roots) {
    auto dir = root / "classinjector";
    if (!fs::is_directory(dir)) continue;
    for (const auto &entry : fs::directory_iterator(dir))
      if (entry.is_regular_file() && entry.path().extension() == ".so") paths.push_back(entry.path());
  }
  if (paths.empty()) return;
  std::sort(paths.begin(), paths.end());
  constexpr uint8_t build[32]{0x55,0xd5,0x0c,0xa1,0x80,0x5e,0x9c,0x5b,0xba,0x50,
                              0x8d,0x60,0x1a,0xdd,0x85,0x2f,0x25,0x5a,0x32,0xba};
  Bytes text{m.base + m.seg_off[0], m.seg_size[0]};
  if (registry || memcmp(m.build_id, build, sizeof(build)) || m.seg_off[0] ||
      read<uint32_t>(text, find_name) != 0xf81e0ff3 || read<uint32_t>(text, find_hash) != 0xb005f948 ||
      read<uint32_t>(text, set_invoke_call) != 0x95a7ee0b)
    throw std::runtime_error("ClassInjector requires the original Switch 16.0.1 startup profile");
  std::vector<Library> libraries;
  std::vector<const provider::Class *> declarations;
  const char *priv = getenv("NIER_INTERNO");
  const fs::path stage_dir = (priv && *priv) ? fs::path(priv) : roots.front().parent_path();
  for (const auto &path : paths) {
    auto lib = load_provider(path, stage_dir);
    auto open = reinterpret_cast<provider::Open>(dlsym(lib.get(), "rise_class_provider_v1"));
    auto package = open ? open() : nullptr;
    if (!package || !package->count || !package->classes)
      throw std::runtime_error("Invalid or unresolved class provider: " + path.string());
    for (const auto &c : std::span(package->classes, package->count)) declarations.push_back(&c);
    libraries.push_back(std::move(lib));
  }
  auto candidate = std::make_unique<Registry>(m, db, declarations);
  candidate->providers = std::move(libraries);
  for (auto *c : declarations) candidate->tables.add(db, *c);
  install(*candidate, db);
  registry = std::move(candidate);
}
}
