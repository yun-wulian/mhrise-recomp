#pragma once
#include <cstdint>

// Source-level provider registration used by the Rise/TDB71 Calculator example.
namespace ci {
struct Registration {
  void (*add)(const char *, void (*)(), uint32_t);
  template<class F> Registration &Function(const char *name, F fn, uint32_t version) {
    add(name, reinterpret_cast<void (*)()>(fn), version);
    return *this;
  }
};
}
#define CI_REGISTER_FUNCTIONS(name) void rise_register_functions(ci::Registration &name)
