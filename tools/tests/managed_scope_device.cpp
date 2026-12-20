// Android ARM64 regression for Rise 16.0.1. Build with C++20, runtime/src,
// Lua 5.4 headers and the Lua loader's libnier.so. Pass ExeFS main as argv[1].
// Runs in a private NSO mapping, without initializing the game or its scripts.
#include "loader/live_read.h"
#include "loader/managed_scope.h"
#include "loader/tls.h"
#include <cstdio>
#include <cstring>
#include <lua.hpp>
#include <memory>
#include <pthread.h>
#include <stdexcept>
#include <sys/mman.h>

namespace {
void check(bool ok, const char *msg) {
  if (!ok) throw std::runtime_error(msg);
}

uintptr_t resolve(const ElfSym &s) {
  if (s.name == "memset") return uintptr_t(&memset);
  if (s.name == "_ZN2nn2os9LockMutexEPNS0_9MutexTypeE") return uintptr_t(&pthread_mutex_lock);
  if (s.name == "_ZN2nn2os11UnlockMutexEPNS0_9MutexTypeE") return uintptr_t(&pthread_mutex_unlock);
  return 0;
}

struct alignas(16) State {
  uint8_t vm[0x2e00]{};
  uint8_t ctx[0x100]{};
  uint8_t page[0x7e0]{};
  uint64_t frame[6]{}, type[9]{}, info[2]{}, descriptor[12]{}, impl[6]{};
  uintptr_t thread = uintptr_t(ctx);
  uint32_t &active = *reinterpret_cast<uint32_t *>(vm + 0x458);
  uint32_t &outer = *reinterpret_cast<uint32_t *>(ctx + 0x78);
  uint32_t &inner = *reinterpret_cast<uint32_t *>(ctx + 0x7c);
  uint32_t &cleanups = *reinterpret_cast<uint32_t *>(ctx + 0xa0);
  uint16_t &keep = *reinterpret_cast<uint16_t *>(page + 0x10);
  uint16_t &cursor = *reinterpret_cast<uint16_t *>(page + 0x12);
  uintptr_t *slot = reinterpret_cast<uintptr_t *>(page + 0x448);
  uintptr_t array = uintptr_t(page + 0x200);
  pthread_mutex_t *mutex = reinterpret_cast<pthread_mutex_t *>(vm + 0x2d20);

  explicit State(Module &m) {
    check(!pthread_mutex_init(mutex, nullptr), "mutex init");
    *reinterpret_cast<uintptr_t *>(m.addr(0x12950358)) = uintptr_t(vm);
    *reinterpret_cast<uintptr_t *>(m.addr(0x12a7a6f8)) = uintptr_t(type);
    *reinterpret_cast<uintptr_t *>(m.addr(0x12a7a700)) = uintptr_t(impl);
    *reinterpret_cast<uintptr_t *>(vm + 0x408) = uintptr_t(&thread);
    *reinterpret_cast<uint32_t *>(vm + 0x410) = 1;
    *reinterpret_cast<uintptr_t *>(ctx + 0x50) = uintptr_t(frame);
    *reinterpret_cast<uintptr_t *>(ctx + 0x58) = uintptr_t(vm);
    for (int offset : {0x60, 0x68, 0x70})
      *reinterpret_cast<uintptr_t *>(ctx + offset) = uintptr_t(page);
    *reinterpret_cast<uint32_t *>(ctx + 0x80) = 1;
    *reinterpret_cast<uint32_t *>(ctx + 0x98) = 1;
    *reinterpret_cast<uint32_t *>(page + 8) = 1;
    keep = 0x2c0;
    cursor = 0x4a0;
    slot[0] = 0xf17e;
    slot[1] = array;
    descriptor[1] = uint64_t{0x20} << 32;
    descriptor[11] = uintptr_t(type);
    info[0] = uintptr_t(type);
    type[5] = uint64_t{1} << 58;
    type[8] = uintptr_t(info);
  }
  ~State() { pthread_mutex_destroy(mutex); }
};

void run(Module &m) {
  auto native_create = reinterpret_cast<void *(*)(void *)>(m.addr(0x6affe54));
  auto dispatch = reinterpret_cast<void (*)(void *, void *, unsigned)>(m.addr(0x6b50e70));
  auto make = reinterpret_cast<uintptr_t (*)(void *, void *, unsigned)>(m.addr(0x6b64068));
  auto make_array = reinterpret_cast<uintptr_t (*)(void *, void *, unsigned, unsigned, unsigned)>(m.addr(0x6b63cb8));
  auto retain = reinterpret_cast<void (*)(uintptr_t)>(m.addr(0x6b43e80));
  for (bool guarded : {false, true}) {
    State s(m);
    auto reproduce = [&] {
      // A descriptor without a constructor takes the same outer exit at
      // main+0x6b0010c as the effect request, without running game scripts.
      native_create(s.descriptor);
      if (guarded) {
        check(s.cursor == 0x4a0 && s.slot[1] == s.array, "outer exit reclaimed a live slot");
        uint64_t empty[6]{};
        dispatch(&s.thread, empty, 0);
        check(s.cursor == 0x4a0 && s.slot[1] == s.array, "method exit reclaimed a live slot");
      } else {
        check(s.cursor == s.keep && !s.slot[0] && !s.slot[1], "control did not reproduce the clear");
      }
      auto object = [&](unsigned size) {
        s.type[2] = (uint64_t(size) << 32) | 0x1000000;
        return make(s.ctx, s.type, 0);
      };
      // CreatedEffectContainer, two dictionaries, then List and its array.
      auto result = object(0x90);
      object(0x40);
      object(0x40);
      object(0x20);
      auto list = make_array(s.ctx, s.type, 4, 1, 0);
      if (!guarded) {
        check(list + 0x18 == uintptr_t(s.slot) && s.slot[0] == 0x400000001 && !s.slot[1],
              "control did not reproduce the array header overwrite");
      } else {
        check(s.slot[0] == 0xf17e && s.slot[1] == s.array, "live dictionary changed");
        s.type[2] = (uint64_t{0x90} << 32) | 0x1000000;
        retain(result);
      }
      return result;
    };
    if (!guarded) {
      reproduce();
      continue;
    }
    uintptr_t result;
    {
      rise::ManagedScope outer(m, s.thread);
      check(s.active == 1 && s.outer == 1 && s.inner == 1, "missing VM entry");
      result = reproduce();
      try {
        rise::ManagedScope nested(m, s.thread);
        check(s.active == 1 && s.outer == 2 && s.inner == 2, "incorrect re-entry");
        throw 1;
      } catch (int) {}
      check(s.outer == 1 && s.inner == 1 && s.active == 1 && s.cursor == 0x610, "nested cleanup");
    }
    check(!s.outer && !s.inner && !s.active && s.cleanups == 1, "unbalanced VM exit");
    check(s.keep == 0x530 && s.cursor == s.keep, "wrong temporary cleanup boundary");
    check(*reinterpret_cast<uintptr_t *>(result) == uintptr_t(s.info) &&
          *reinterpret_cast<uint32_t *>(result + 8) == 1, "retained result lost");
    try {
      rise::ManagedScope failing(m, s.thread);
      make_array(s.ctx, s.type, 4, 1, 0);
      throw 1;
    } catch (int) {}
    check(!s.outer && !s.inner && !s.active && s.cursor == s.keep && s.cleanups == 2,
          "exception cleanup");
  }
  for (auto [outer, inner] : {std::pair{1u, 0u}, {0u, 1u}, {2u, 3u}}) {
    State s(m);
    s.outer = outer;
    s.inner = inner;
    s.active = outer != 0;
    {
      rise::ManagedScope nested(m, s.thread);
      check(s.active == 1 && s.outer == outer + 1 && s.inner == inner + 1,
            "incorrect depth inside engine callback");
    }
    check(s.active == (outer != 0) && s.outer == outer && s.inner == inner &&
          !s.cleanups && s.cursor == 0x4a0 && s.slot[0] == 0xf17e && s.slot[1] == s.array,
          "engine caller's temporaries reclaimed");
  }
}

// Exercise the real Lua bridge, TDB, boxed Invoke and VM allocator. Substitute
// only the two signature wrappers so the test needs no player or effect assets.
struct Bridge {
  Module &m;
  State s;
  rise::Tdb db;
  rise::ReadFrame frame;
  std::unique_ptr<lua_State, decltype(&lua_close)> lua{luaL_newstate(), lua_close};
  uintptr_t classes[5][3]{}, player[2]{}, result{};
  std::vector<uintptr_t> wrappers;
  const uint8_t *container{};
  bool called{}, nested{}, fail{};
  static inline Bridge *current;

  bool at_depth(uint32_t depth) const {
    if (!frame.persistent) ++depth; // One-shot Lua state has its own outer scope.
    return s.inner == depth && s.outer == depth && s.active == 1;
  }

  // Install the runtime class pointer and boxed size normally set at startup.
  const uint8_t *init(unsigned slot, uint32_t id) {
    auto *row = db.header + (db.types.data() - db.header) + id * 72ull;
    classes[slot][0] = 16;
    classes[slot][1] = uintptr_t(row);
    *reinterpret_cast<uintptr_t *>(row + 64) = uintptr_t(&classes[slot][1]);
    *reinterpret_cast<uint32_t *>(row + 20) = 16 + rise::read<uint32_t>(db.impl(id * 72ull), 8);
    return row;
  }

  static void bottle(uintptr_t *call, uintptr_t ctx) {
    auto &b = *current;
    b.nested = ctx == b.s.thread && b.at_depth(2);
    call[7] = 3;
  }
  static void effect(uintptr_t *call, uintptr_t ctx) {
    auto &b = *current;
    auto *args = reinterpret_cast<uintptr_t *>(call[6]);
    b.called = ctx == b.s.thread && call[8] == uintptr_t(b.player) &&
               uint32_t(args[0]) == 150 && uint32_t(args[1]) == 4129 &&
               b.at_depth(1);
    reinterpret_cast<void *(*)(void *)>(b.m.addr(0x6affe54))(b.s.descriptor);
    auto *L = b.lua.get();
    if (luaL_dostring(L, "return player:getBottleType()") || lua_tointeger(L, -1) != 3)
      b.called = false;
    lua_pop(L, 1);
    if (b.s.slot[0] != 0xf17e || b.s.slot[1] != b.s.array || b.s.cleanups)
      b.called = false;
    if (b.fail) {
      call[3] = uintptr_t(b.player);
      return;
    }
    auto make = reinterpret_cast<uintptr_t (*)(uintptr_t, const uint8_t *, unsigned)>(
        b.m.addr(0x6b64068));
    b.result = call[7] = make(ctx, b.container, 0);
    make(ctx, b.container, 0); // This unretained object must be reclaimed.
  }

  explicit Bridge(Module &module, bool persistent)
      : m(module), s(m), db(m), frame{m, db, s.thread, 0, 0, persistent} {
    current = this;
    auto *L = lua.get();
    check(L && rise::current_vm_context(m) == s.thread, "Lua or VM thread unavailable");
    auto bind = [&](unsigned method, auto callback) {
      auto sig = db.signature_offset(method);
      auto slot = rise::read<uint16_t>(db.byte_pool, sig + 2);
      if (slot >= wrappers.size()) wrappers.resize(slot + 1);
      wrappers[slot] = uintptr_t(callback);
      return sig;
    };
    auto set = bind(581015, effect); // PlayerBase.setEffect(EffectContainerID, UInt32)
    auto get = bind(374023, bottle); // SlashAxe.getBottleType()
    auto type = db.find("snow.player.SlashAxe");
    init(0, type);
    player[0] = uintptr_t(&classes[0][1]);
    container = init(1, db.parameter_type(set, 0));
    init(2, db.parameter_type(set, 1));
    init(3, db.parameter_type(set, 2));
    init(4, db.parameter_type(get, 0));
    auto table = [&](uintptr_t offset, const void *data) {
      *reinterpret_cast<uintptr_t *>(m.addr(offset)) = uintptr_t(data);
    };
    table(0x12a7a6f8, db.types.data());
    table(0x12a7a700, db.type_impls.data());
    table(0x12a7a710, db.method_impls.data());
    table(0x12a7a740, db.parameters.data());
    table(0x12a7a768, db.strings.data());
    table(0x12a7a770, db.byte_pool.data());
    table(0x12a7a798, wrappers.data());
    rise::open_live_read(L, frame);
    rise::push_live_object(L, uintptr_t(player), type);
    lua_setglobal(L, "player");
  }
};

void bridge_test(Module &m) {
  constexpr auto effect = "return player:setEffect(150, 4129)";
  {
    Bridge b(m, true);
    auto *L = b.lua.get();
    auto &s = b.s;
    if (luaL_dostring(L, effect)) throw std::runtime_error(lua_tostring(L, -1));
    check(b.called && b.nested, "wrong depth or arguments in Lua re-entry");
    check(!s.outer && !s.inner && !s.active && s.cleanups == 1 && s.keep == s.cursor,
          "Lua managed call cleanup");
    check(b.result && rise::live_object_address(L, -1) == b.result &&
          *reinterpret_cast<uintptr_t *>(b.result) == uintptr_t(&b.classes[1][1]) &&
          *reinterpret_cast<uint32_t *>(b.result + 8) == 1, "Lua lost its returned object");
    check(luaL_dostring(L, "return player:getBottleType()") == LUA_OK &&
          lua_tointeger(L, -1) == 3 && s.keep == s.cursor, "scalar lost during cleanup");
  }
  {
    Bridge b(m, true);
    auto *L = b.lua.get();
    auto &s = b.s;
    b.fail = true;
    check(luaL_dostring(L, effect) && strstr(lua_tostring(L, -1), "Managed exception") &&
          b.called && b.nested && !s.frame[3], "managed exception not reported or cleared");
    check(luaL_dostring(L, "return player:setEffect(150, {})") &&
          strstr(lua_tostring(L, -1), "Integer argument required"), "bad argument accepted");
    check(!s.outer && !s.inner && !s.active && s.cleanups == 2 && s.keep == s.cursor,
          "Lua error leaked scope or argument boxes");
    s.frame[3] = uintptr_t(b.player);
    check(luaL_dostring(L, effect) && strstr(lua_tostring(L, -1), "pending exception") &&
          s.frame[3] == uintptr_t(b.player) && s.cleanups == 2, "consumed pending exception");
    s.frame[3] = 0;
    check(!luaL_dostring(L, "return player:getBottleType()") && lua_tointeger(L, -1) == 3 &&
          s.cleanups == 3, "VM did not recover");
  }
  {
    Bridge b(m, false);
    auto *L = b.lua.get();
    {
      rise::ManagedScope probe(m, b.s.thread);
      check(!luaL_dostring(L, effect) && b.called && b.nested && b.result && !b.s.cleanups &&
            *reinterpret_cast<uintptr_t *>(b.result), "borrowed object cleared in probe");
      b.lua.reset();
    }
    check(b.s.cleanups == 1 && !*reinterpret_cast<uintptr_t *>(b.result),
          "borrowed object survived probe");
  }
  {
    Bridge b(m, true);
    auto *L = b.lua.get();
    // Lua is compiled as C. A failed userdata allocation during push_obj
    // exits via longjmp, bypassing C++ destructors inside the protected call.
    struct Allocator {
      void *data;
      lua_Alloc original;
    } alloc;
    alloc.original = lua_getallocf(L, &alloc.data);
    lua_setallocf(L, [](void *opaque, void *p, size_t old, size_t size) -> void * {
      auto &a = *static_cast<Allocator *>(opaque);
      if (!p && old == LUA_TUSERDATA && Bridge::current->result) return nullptr;
      return a.original(a.data, p, old, size);
    }, &alloc);
    int error = luaL_dostring(L, effect);
    lua_setallocf(L, alloc.original, alloc.data);
    check(error && b.result && strstr(lua_tostring(L, -1), "memory"), "Lua allocation did not fail");
    check(!b.s.outer && !b.s.inner && !b.s.active && b.s.cleanups == 1 &&
          b.s.cursor == b.s.keep, "Lua allocation error leaked VM scope");
  }
}
} // namespace

int main(int argc, char **argv) {
  try {
    Module m;
    std::string error;
    check(argc == 2, "expected path to Rise 16.0.1 main");
    if (!load_nso(argv[1], m, error)) throw std::runtime_error(error);
    constexpr uint8_t id[32] = {0x55,0xd5,0x0c,0xa1,0x80,0x5e,0x9c,0x5b,0xba,0x50,
                                0x8d,0x60,0x1a,0xdd,0x85,0x2f,0x25,0x5a,0x32,0xba};
    check(!memcmp(id, m.build_id, sizeof(id)), "unsupported main");
    if (!relocate(m, resolve, error) || !tls::patch(m, error) || !protect(m, error))
      throw std::runtime_error(error);
    check(!mprotect(m.patch_area, Module::kPatchAreaSize, PROT_READ | PROT_EXEC), "seal TLS stubs");
    __builtin___clear_cache(reinterpret_cast<char *>(m.patch_area), reinterpret_cast<char *>(m.base));
    // Thread index zero at TP+0x20, without running main's initializers.
    alignas(16) static const uint8_t tls_image[64]{};
    tls::set_template(tls_image, sizeof tls_image, sizeof tls_image, 16);
    tls::thread_start();
    run(m);
    puts("PASS control overwrite, both VM depths, nested calls, retention, cleanup and exception exit");
    bridge_test(m);
    puts("PASS Lua boxed Invoke, nested re-entry, retained and borrowed results, errors and recovery");
  } catch (const std::exception &e) {
    fprintf(stderr, "%s\n", e.what());
    return 1;
  }
}
