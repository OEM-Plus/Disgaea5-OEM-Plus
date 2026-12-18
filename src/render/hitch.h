#pragma once

#include <d3d11.h>
#include <intrin.h>

#include <cstdint>

// Hitch recorder (log only; lines with [Debug] HitchLog=1). Every game tick that takes much longer than the pace (over 25 ms from
// one game Present to the next) gets one log line that says where the time went: draws with a shader the game
// had never drawn before (the driver finishing a shader at its first use), other draws that stalled in the
// driver, the twin stream's command lists, Map, Present, shader / texture / buffer creation and the mod's own
// shader compiles (D3DCompile), on the frame's two threads (the game's render thread and the one that calls
// Present) or elsewhere.
namespace nr::hitch {

enum Kind : int {
  kFirstDraw,     // a game draw whose vertex or pixel shader, or the pair of them, was never drawn before
  kDraw,          // every other game draw or dispatch (time inside the driver only)
  kExecute,       // ExecuteCommandList (the twin stream's lists at 120 FPS)
  kMap,           // the game's Map calls
  kShaderCreate,  // Create*Shader (the mod's replacements and patches are made inside the game's calls)
  kCompile,       // D3DCompile (the mod's own shaders)
  kTexture,       // the game's CreateTexture2D (with the texture pack's file reads)
  kBuffer,        // the game's CreateBuffer
  kModResource,   // textures and buffers the mod creates (twins, its own targets)
  kHook,          // the whole draw / dispatch hook of a game call (driver time + the mod's work around it)
  kKinds
};

void Init();  // hooks D3DCompile; any number of calls

inline uint64_t Now() { return __rdtsc(); }
void Add(Kind kind, uint64_t ticks);  // any thread

struct Scope {
  explicit Scope(Kind k) : kind(k), t0(Now()) {}
  ~Scope() { Add(kind, Now() - t0); }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
  Kind kind;
  uint64_t t0;
};

// The game binds a shader on a context (called from the frame generation's state hooks, for the game's own
// calls). Only the vertex and pixel shaders of the immediate context are followed.
void OnSetShader(ID3D11DeviceContext* c, int stage, ID3D11DeviceChild* shader);

// Around the driver call of a game draw or dispatch on the immediate context.
Kind BeforeDraw(bool dispatch);
void AfterDraw(Kind kind, uint64_t ticks, bool dispatch);
struct DrawScope {
  DrawScope(bool game, bool is_dispatch = false) : on(game), dispatch(is_dispatch) {
    if (on) {
      kind = BeforeDraw(dispatch);
      t0 = Now();
    }
  }
  ~DrawScope() {
    if (on) AfterDraw(kind, Now() - t0, dispatch);
  }
  DrawScope(const DrawScope&) = delete;
  DrawScope& operator=(const DrawScope&) = delete;
  bool on;
  bool dispatch;
  Kind kind = kDraw;
  uint64_t t0 = 0;
};

// Around a whole draw or dispatch hook (the mod's own work on a game draw = this minus the driver's time).
void AddHook(uint64_t ticks);
struct HookScope {
  explicit HookScope(bool game) : on(game), t0(game ? Now() : 0) {}
  ~HookScope() {
    if (on) AddHook(Now() - t0);
  }
  HookScope(const HookScope&) = delete;
  HookScope& operator=(const HookScope&) = delete;
  bool on;
  uint64_t t0;
};

void OnGamePresent();          // first thing in the game's Present: closes the tick
void OnGamePresentReturned();  // the game's Present has returned (or was dropped)

}  // namespace nr::hitch
