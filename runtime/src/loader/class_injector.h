#pragma once
#include "loader/tdb71.h"
#include <filesystem>

namespace rise {
// Called before the first VM initialization. The game's relocator and Lua use
// the same backing storage for the lifetime of the game.
void install_class_providers(Module &, Tdb &, const std::vector<std::filesystem::path> &roots);
bool is_class_method_entry(uint32_t method, uintptr_t address);
}
