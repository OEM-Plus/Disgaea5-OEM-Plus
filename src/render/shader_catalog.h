#pragma once

#include <d3d11.h>

#include <cstdint>

namespace nr::shaders {

enum class Stage : uint8_t { Vertex, Hull, Domain, Geometry, Pixel, Compute, Count };
constexpr int kStageCount = static_cast<int>(Stage::Count);

const char* StageName(Stage stage);  // "vs", "hs", "ds", "gs", "ps", "cs"

// Called for every shader the game creates. Tags the shader object with its
// hash (D3D private data), records it in the catalog and optionally dumps it.
void OnCreated(Stage stage, ID3D11DeviceChild* shader, const void* bytecode, size_t size);

// Hash of a shader object created through our hooks, or 0 (null/unknown).
// The hash is the first 64 bits of the DXBC container checksum.
uint64_t HashOf(ID3D11DeviceChild* shader);

struct Stats {
  uint32_t created[kStageCount] = {};  // shader objects created
  uint32_t unique[kStageCount] = {};   // distinct bytecode hashes
  uint32_t dumped = 0;
};
Stats GetStats();

}  // namespace nr::shaders
