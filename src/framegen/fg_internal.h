#pragma once

#include <windows.h>
#include <d3d11.h>

#include <atomic>
#include <cstdint>

#include "framegen/framegen.h"

namespace nr::fg {

// ---- shaders and input layouts (fg_reflect.cpp) ------------------------------------------------------
// A run of floats in a vertex shader's constant buffer that holds a transform (a float4x4 or float4x3 variable,
// found by the shader's reflection data). They are interpolated; nothing else in the buffer is.
struct MatrixRange {
  uint16_t offset = 0;  // bytes
  uint16_t floats = 0;  // 9..16 (x array elements)
};
constexpr int kMaxCbSlots = 4;
constexpr int kMaxRanges = 4;
struct ShaderInfo {
  uint64_t hash = 0;
  MatrixRange ranges[kMaxCbSlots][kMaxRanges] = {};  // per constant buffer slot
  uint8_t range_count[kMaxCbSlots] = {};
  // No constant buffer and a float4 POSITION: vertices already in clip space (CPU-built sprites and 2D).
  bool clip_space = false;
};
const ShaderInfo* InfoOf(ID3D11VertexShader* shader);  // null if unknown

struct LayoutInfo {
  int8_t pos_slot = -1;     // input slot of POSITION0
  uint16_t pos_offset = 0;  // byte offset in the vertex
  uint8_t pos_floats = 0;   // 2..4 (0: not 32-bit float)
  int8_t uv_slot = -1;      // TEXCOORD0
  uint16_t uv_offset = 0;
  uint8_t uv_floats = 0;
};
const LayoutInfo* InfoOf(ID3D11InputLayout* layout);

// ---- mirror (fg_mirror.cpp) -----------------------------------------------------------------------------
// The tick's history becomes the "tick before" of the next (render thread, at the game's Present).
void EndTickHistory(uint32_t tick);
void SettleLate(uint32_t tick);  // (before EndTickHistory)
// The tick's work on the immediate context, kept for the in-between frame (render thread). ReplayBlocker: null when
// it can all be done again, else what the tick did that cannot. Replay does it again on the immediate context (inside
// the mod's scope), each list first run this tick swapped for its twin. ReleaseRuns forgets the tick's work.
const char* ReplayBlocker();
uint32_t ReplayLists();  // lists kept this tick
void Replay();
void ReleaseRuns();
struct MirrorStats {
  uint32_t lists = 0, twins = 0, abandoned = 0;  // game lists finished / twin lists kept / given up
  uint32_t draws = 0, lerped = 0, sprites = 0, sprites_lerped = 0, unpaired = 0, shifted = 0, steps = 0,
           draws_new = 0, jumps = 0;
  uint32_t gap2 = 0, gap3 = 0;                              // 3D draws paired with a record 2 / 3+ ticks old
  uint32_t lists_same = 0, lists_next = 0, lists_later = 0;  // lists first run in the tick they were made / after
  uint32_t span1 = 0, span2 = 0, span_other = 0;  // lists begun against the tick before's history / older / other
  uint32_t repaired = 0;  // transforms written to the twin again for a later draw that shares them
  uint32_t late = 0, late_settled = 0;  // figure pieces placed at the Present (SettleLate); of those, moved this tick
  uint32_t late_paired = 0;             // of those, paired there (their image's only record left)
  uint32_t late3d = 0, late3d_placed = 0;  // 3D parts placed at the Present (QueueLate3D); transforms placed there
  uint32_t late3d_moving = 0;              // parts whose record the camera does not lead to (moving: left as were)
  const char* last_abandon = "";
};
MirrorStats TakeStats();  // since the last call

// ---- pictures (fg_dump.cpp, render thread) -------------------------------------------------------------
void RequestDump();
void DumpBetween(ID3D11Texture2D* back_buffer);                    // before the in-between frame's Present
void DumpGameFrame(ID3D11Texture2D* hold, bool tick_has_between);  // the game's frame, held aside
// With the pictures, every sprite of the two ticks and how the second tick's were paired (fg_mirror.cpp): Begin
// writes the tick before's sprites and logs the next tick's pairing, End writes it.
void SpriteLogBegin(const std::wstring& file);
void SpriteLogEnd(const std::wstring& file);
void DrawLogBegin();  // every draw and list from here (a tick before the sprite log: the game records early)
void DrawLogEnd(const std::wstring& draws_file, const std::wstring& lists_file);

// ---- shared state ------------------------------------------------------------------------------------------
struct Global {
  ID3D11Device* device = nullptr;      // the game's (weak)
  ID3D11DeviceContext* imm = nullptr;  // its immediate context (weak)
  std::atomic<uint32_t> tick{1};       // ticks so far (game Presents); stamps recordings
};
extern Global g;
extern std::atomic<uint32_t> g_epoch;  // raised whenever g_live changes

LONGLONG Qpc();
double Ms(LONGLONG qpc_delta);

}  // namespace nr::fg
