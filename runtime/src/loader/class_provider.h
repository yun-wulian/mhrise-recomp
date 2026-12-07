#pragma once
#include <cstdint>

// Android provider ABI. All strings and arrays remain owned by the loaded DSO.
namespace rise::provider {
struct Parameter { const char *name, *type; };
struct Method {
  const char *name, *result;
  const Parameter *parameters;
  uint32_t count;
  void (*entry)();
};
struct Class {
  const char *name;
  const Method *methods;
  uint32_t count;
};
struct Package {
  const Class *classes;
  uint32_t count;
};
using Open = const Package *(*)();
}
