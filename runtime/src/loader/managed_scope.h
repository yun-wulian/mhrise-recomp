#pragma once

#include "loader/nso.h"
#include <stdexcept>

namespace rise {

// Rise 16.0.1 native-to-managed transitions (main+0x6afff5c). A native
// callback can re-enter the VM and end both a method and a thread scope.
// Keep the caller's temporaries alive until Lua has copied or retained them.
class ManagedScope {
  const Module &main;
  uintptr_t ctx;

  uint32_t &thread_depth() const {
    return *reinterpret_cast<uint32_t *>(ctx + 0x78);
  }
  uint32_t &call_depth() const {
    return *reinterpret_cast<uint32_t *>(ctx + 0x7c);
  }
  void invoke(uintptr_t offset) const {
    reinterpret_cast<void (*)(uintptr_t)>(main.addr(offset))(ctx);
  }

public:
  static constexpr uintptr_t enter = 0x6b64ce0;
  static constexpr uintptr_t cleanup = 0x6b65938;
  static constexpr uintptr_t leave = 0x6b64d2c;

  static uintptr_t &checked_exception(uintptr_t context) {
    auto *frame = *reinterpret_cast<uint8_t **>(context + 0x50);
    if (!frame || *reinterpret_cast<uintptr_t *>(frame + 0x18))
      throw std::runtime_error("Game VM has a pending exception");
    return *reinterpret_cast<uintptr_t *>(frame + 0x18);
  }

  ManagedScope(const Module &module, uintptr_t context) : main(module), ctx(context) {
    if (!thread_depth()) invoke(enter);
    ++thread_depth();
    ++call_depth();
  }
  ManagedScope(const ManagedScope &) = delete;
  ManagedScope &operator=(const ManagedScope &) = delete;

  ~ManagedScope() {
    --call_depth();
    if (--thread_depth()) return;
    if (!call_depth()) invoke(cleanup);
    invoke(leave);
  }
};

} // namespace rise
