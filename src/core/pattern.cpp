#include "core/pattern.h"

#include <windows.h>

#include <cstring>

namespace nr::pattern {
namespace {

struct Token {
  uint8_t value;
  bool any;
};

std::vector<Token> Parse(const char* signature) {
  std::vector<Token> tokens;
  for (const char* p = signature; *p;) {
    if (*p == ' ') {
      ++p;
      continue;
    }
    if (p[0] == '?') {
      tokens.push_back({0, true});
      p += (p[1] == '?') ? 2 : 1;
      continue;
    }
    char hex[3] = {p[0], p[1], 0};
    tokens.push_back({static_cast<uint8_t>(strtoul(hex, nullptr, 16)), false});
    p += p[1] ? 2 : 1;
  }
  return tokens;
}

}  // namespace

std::vector<Range> ExeCode() {
  std::vector<Range> ranges;
  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  const auto* dos = reinterpret_cast<const IMAGE_DOS_HEADER*>(base);
  const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS64*>(base + dos->e_lfanew);
  const IMAGE_SECTION_HEADER* s = IMAGE_FIRST_SECTION(nt);
  for (WORD i = 0; i < nt->FileHeader.NumberOfSections; ++i, ++s) {
    if (!(s->Characteristics & IMAGE_SCN_MEM_EXECUTE)) continue;
    const uintptr_t begin = reinterpret_cast<uintptr_t>(base) + s->VirtualAddress;
    ranges.push_back({begin, begin + s->Misc.VirtualSize});
  }
  return ranges;
}

std::vector<uintptr_t> FindAll(const std::vector<Range>& ranges, const char* signature) {
  const std::vector<Token> tokens = Parse(signature);
  std::vector<uintptr_t> hits;
  if (tokens.empty() || tokens[0].any) return hits;  // a signature starts with a fixed byte
  const size_t n = tokens.size();
  for (const Range& r : ranges) {
    const auto* p = reinterpret_cast<const uint8_t*>(r.begin);
    const auto* end = reinterpret_cast<const uint8_t*>(r.end);
    if (static_cast<size_t>(end - p) < n) continue;
    for (const uint8_t* last = end - n; p <= last; ++p) {
      p = static_cast<const uint8_t*>(std::memchr(p, tokens[0].value, static_cast<size_t>(last - p) + 1));
      if (!p) break;
      size_t i = 1;
      while (i < n && (tokens[i].any || p[i] == tokens[i].value)) ++i;
      if (i == n) hits.push_back(reinterpret_cast<uintptr_t>(p));
    }
  }
  return hits;
}

uintptr_t RipTarget(uintptr_t rel32_at, uintptr_t next_instruction) {
  int32_t rel = 0;
  std::memcpy(&rel, reinterpret_cast<const void*>(rel32_at), sizeof(rel));
  return next_instruction + static_cast<intptr_t>(rel);
}

bool SafeRead(const void* address, void* out, size_t size) {
  __try {
    std::memcpy(out, address, size);
    return true;
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    return false;
  }
}

}  // namespace nr::pattern
