// Android ARM64 standalone check using the user's Switch 16.0.1 ExeFS main
// and the unpacked Calculator mod. Runs the original relocator, TDB header
// publication and signature wrapper without starting gameplay or allocating a VM object.
#include "loader/class_injector.h"
#include <cstdio>
#include <dlfcn.h>
#include <sys/mman.h>

namespace {
void require(bool condition, const char *message) {
  if (!condition) throw std::runtime_error(message);
}
}

int check_calculator(const char *main_path, const char *framework_root) {
  Module m;
  std::string error;
  if (!load_nso(main_path, m, error)) throw std::runtime_error(error);
  rise::Tdb db(m);
  auto original = db.types.data();
  auto object = db.find("System.Object");
  auto original_count = db.builtin_types;
  auto original_methods = db.methods.size() / 12;
  require(!db.find("Example.Calculator"), "Calculator already registered");
  rise::install_class_providers(m, db, {});
  require(db.types.data() == original && !m.class_entry_bytes, "Empty registry changed the NSO");
  rise::install_class_providers(m, db, {framework_root});
  auto id = db.find("Example.Calculator");
  require(id == original_count && db.parent(id) == object && db.find("System.Object") == object,
          "IDs or parent changed");
  auto method = db.lookup_method(id, "Add(System.Int32,System.Int32)");
  require(method == original_methods + 1, "Missing appended Calculator method");
  auto sig = db.signature_offset(method);
  for (unsigned i = 1; i <= 2; ++i) {
    auto row = db.parameter_row(sig, i);
    require(db.name(rise::read<uint32_t>(db.parameters, row * 12ull + 4)) == (i == 1 ? "left" : "right"),
            "Incorrect parameter metadata");
  }
  // These two engine routines only call libc. The rest of the game stays dormant.
  if (!relocate(m, [](const ElfSym &s) { return uintptr_t(dlsym(RTLD_DEFAULT, s.name.c_str())); }, error) ||
      !protect(m, error)) throw std::runtime_error(error);
  require(!mprotect(m.patch_area, Module::kPatchAreaSize, PROT_READ | PROT_EXEC), "Cannot seal method entries");
  __builtin___clear_cache(reinterpret_cast<char *>(m.patch_area), reinterpret_cast<char *>(m.base));
  auto relocate_tdb = reinterpret_cast<unsigned (*)(void *)>(m.addr(0x6b45788));
  require(relocate_tdb(db.header) == 1, "Game TDB relocator rejected metadata");
  require(rise::read<uintptr_t>({db.header, 0xe8}, 0x60) == uintptr_t(db.types.data()), "Relocated table mismatch");
  reinterpret_cast<void (*)(void *)>(m.addr(0x6b455d4))(db.header);
  auto lookup = reinterpret_cast<const uint8_t *(*)(void *, const char *)>(m.addr(0x6b4b504));
  require(lookup(nullptr, "System.Object") == db.types.data() + object * 72ull &&
          lookup(nullptr, "Example.Calculator") == db.types.data() + id * 72ull &&
          !lookup(nullptr, "Example.Missing"), "Native name lookup failed");

  // Follow the same wrapper table as the original SetInvokeTable startup call.
  auto table = *reinterpret_cast<const uintptr_t **>(m.addr(0x12675448));
  struct Call { uintptr_t reserved[2], method, exception, pad[2], args, result, self; };
  auto wrapper = reinterpret_cast<void (*)(Call *, void *)>(table[rise::read<uint16_t>(db.byte_pool, sig + 2)]);
  for (auto [a, b] : {std::pair{19, 23}, std::pair{-20, 7}}) {
    const intptr_t args[]{a, b};
    Call call{};
    call.method = uintptr_t(db.methods.data() + method * 12ull);
    call.args = uintptr_t(args);
    wrapper(&call, nullptr);
    require(!call.exception && int32_t(call.result) == a + b, "ARM64 Calculator invocation failed");
  }
  printf("TDB71 %u -> %zu; native name lookup and Add(19,23)=42, Add(-20,7)=-13 passed\n",
         original_count, db.types.size() / 72);
  return 0;
}

int main(int argc, char **argv) {
  if (argc != 3) { fprintf(stderr, "usage: class_injector_device <exefs/main> <unpacked/reframework>\n"); return 2; }
  try { return check_calculator(argv[1], argv[2]); }
  catch (const std::exception &e) { fprintf(stderr, "%s\n", e.what()); return 1; }
}
