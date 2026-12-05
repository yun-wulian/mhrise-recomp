#pragma once
#include <cstddef>
#include <cstdint>
#include <utility>
#include <vector>
namespace nnsdk::watch {
void remove_virtual_range(uintptr_t base);
enum class BlockResult { digest, collected, silent };
BlockResult collect_blocks(uintptr_t address, size_t size, std::vector<uint64_t>& keys,
                           std::vector<std::pair<size_t,size_t>>& runs);
}
