#include "CITypePlugin.h"

namespace {
int32_t Add(void*, void*, int32_t left, int32_t right) noexcept { return left + right; }
}
CI_REGISTER_FUNCTIONS(registration) {
    registration.Function("Calculator.Add", &Add, 1);
}
