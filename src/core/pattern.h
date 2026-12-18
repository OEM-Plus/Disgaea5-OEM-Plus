#pragma once

#include <cstdint>
#include <vector>

// Byte-signature scanning of the game exe's code ("48 8B ?? 89 ..", ?? = any byte).
namespace nr::pattern {

struct Range {
  uintptr_t begin = 0, end = 0;
};

// The executable sections of the game exe.
std::vector<Range> ExeCode();

// Every match of `signature` in `ranges`, in address order.
std::vector<uintptr_t> FindAll(const std::vector<Range>& ranges, const char* signature);

// Target of a rip-relative operand: `rel32_at` is the address of the 32-bit displacement and
// `next_instruction` the address of the following instruction.
uintptr_t RipTarget(uintptr_t rel32_at, uintptr_t next_instruction);

// Copies `size` bytes from `address` if it is readable; false on an access violation.
bool SafeRead(const void* address, void* out, size_t size);

}  // namespace nr::pattern
