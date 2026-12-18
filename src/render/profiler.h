#pragma once

#include <d3d11.h>

#include <cstdint>

// Profiler ([Debug] Profiler, live, off by default; not in the settings app): where the graphics card's time goes,
// pass by pass, the game's passes and the mod's side by side, averaged over 10 seconds at the settings in use. A
// table in the log every 10 s while it is on, and the same table in the developer overlay ("Profiler").
//
// How it measures: a GPU timestamp each time the work sent on the game's immediate context changes owner (a pass of
// the game, a pass of the mod), not one per draw: a mark is only written when work is about to be sent under a label
// other than the last one. Results are read several ticks later (a ring of ticks in flight, never waited for).
//   - The game's passes are told apart by the shaders that open them (the pass map in docs/RENDERER.md; the table,
//     `kAnchors` in profiler.cpp, is made by tools/trace/anchors.py from the shader dumps). A pass opens only while
//     the frame has not gone past it; a draw with a shader that opens nothing belongs to the furthest pass reached.
//     "Side" passes (SSAO, SSR, volume fog, motion blur) label only their own shaders' work, wherever it sits. The
//     prepass and the transparents are found by their targets (the frame's first draws into a depth buffer alone;
//     draws into the prepass's depth after the fog or DOF).
//   - The mod's passes are labelled where the mod does its work (Scope). The 120 FPS code's in-between frame is one
//     row (the twin stream's command lists replay all of the game's passes); DLAA, VBAO and the motion blur are split
//     into the game's frame and the in-between frame (StreamScope).
//   - Work the mod slips in between the game's draws one draw at a time (the close shadow maps' casters, DLAA's
//     object vectors and water mask, the 120 FPS code's uploads) is labelled on one tick in 8 only ("sampled"):
//     the table's times come from the other ticks, where that work counts in the game's pass it sits in, and the
//     sampled ticks only say which share of each such pass was the mod's.
//   - A row's time runs from the GPU reaching the row's first command to it reaching the next row's: when the GPU
//     had nothing to do in between (it waited for the CPU), that wait is in the row. So the table also gives the
//     OS's count of the GPU's busy time (D3DKMT, what Task Manager shows), and per row how often the GPU had caught
//     up with the CPU by the end of it ("cpu-paced": the row's time is then partly waiting).
namespace nr::prof {

enum Label : uint8_t {
  // The game's passes (labels kept from Replicant until Disgaea 5's pass map is traced). "Side" passes label only the
  // work of their own shaders and never become the pass the frame has reached; their place here is the table's row
  // order only.
  kFrameStart,      // shadow volume texture, clears; a frame without a 3D world until its first pass (menus, movies)
  kPrepass,         // depth prepass (the frame's first draws into a depth buffer alone)
  kGbuffer,         // linear depth, sky, G-buffer, decals
  kGameAo,          // side: the game's SSAO (compute at half resolution, its blurs, applied to the lit scene)
  kShadows,         // shadow maps: local lights, sun cascades
  kShadowMask,      // sun shadow mask (full screen)
  kSsr,             // side: screen-space reflections (seen in the title scenes only)
  kLighting,        // lights: tiled compute, light volumes, ambient and sun from the G-buffer
  kFog,             // fog (full screen)
  kVolumeFog,       // side: volume fog (quarter resolution) and its blur
  kDof,             // depth of field (cutscenes, where it comes before the transparents)
  kTransparent,     // transparents and effects
  kVelocity,        // the game's motion vectors (camera only)
  kGameMotionBlur,  // side: the game's motion blur (tile max, reconstruction; not seen in captures yet)
  kTaa,             // the game's TAA
  kEyeAdapt,        // eye adaptation
  kBloom,           // bloom, lens ghost, light streak
  kGrading,         // colour correction and grading
  kFxaa,            // the game's FXAA
  kTonemap,         // tonemap and output encode (HDR output too)
  kHud,             // UI and 2D
  kOutput,          // the output copy into the swap chain's back buffer (the tick's last draw)
  // The mod's passes.
  kDlaa,         // DLAA / DLSS (depth, motion vectors, DLSS, write-back)
  kDlaaVectors,  // DLAA's object motion vectors, drawn between the game's draws (sampled)
  kDlaaWater,    // DLAA's water mask, drawn between the game's draws (sampled)
  kMotionBlur,   // object motion blur (inside the DLAA pass)
  kVbao,         // VBAO and bounce light
  kClose,        // close shadows: the casters drawn again into the mod's maps (sampled)
  kTwin,         // 120 FPS: the in-between frame's replay of the game's passes (the twin stream's lists)
  kModTick,      // the mod's work outside its passes during the tick: 120 FPS uploads and copies (sampled)
  kModOther,     // the mod's work outside its passes at the limiter and between ticks: 120 FPS copies, held frames
  kOverlay,      // the developer overlay
  // Neither.
  kLimiter,      // from the game's limiter to its Present: the 120 FPS code's waits for the frames' moments (the GPU
                 // waiting meanwhile, once it is done), its own Presents; its passes there keep their own rows
  kBetween,      // from the game's Present to the next tick's first work: Present, and the GPU waiting
  kLabels,
  // For Scope only.
  kNone = 0xF0,  // no scope
  kDlaaBefore,   // DLAA's hook before a game draw: its object vectors in the velocity pass, else the DLSS pass
  kDlaaAfter,    // DLAA's hook after a game DrawIndexed: object vectors (Automata's water-mask case has no pass here)
};

enum DrawKind : uint8_t { kPlainDraw, kIndexedDraw, kDispatch };

extern bool g_on;  // [Debug] Profiler, as of the last game Present
inline bool On() { return g_on; }

void OnSetShaderImpl(int stage, ID3D11DeviceChild* shader);
void GameDrawImpl(ID3D11DeviceContext* c, DrawKind kind);
void GameCopyImpl();
void WorkImpl(ID3D11DeviceContext* c, bool game);
void AfterModWorkImpl(ID3D11DeviceContext* c);
void PushImpl(uint8_t label);
void PopImpl();
void PushStreamImpl(bool in_between);
void PopStreamImpl();

// ---- the game's calls on its immediate context -------------------------------------------------------------------
// A vertex, pixel or compute shader the game binds (the core's SetShader hooks, through the hitch recorder).
inline void OnSetShader(int stage, ID3D11DeviceChild* shader) {
  if (g_on) OnSetShaderImpl(stage, shader);
}
// A draw or dispatch of the game, before the mod's hooks act on it: which pass it belongs to.
inline void GameDraw(ID3D11DeviceContext* c, DrawKind kind) {
  if (g_on) GameDrawImpl(c, kind);
}
// A copy or resolve of the game.
inline void GameCopy() {
  if (g_on) GameCopyImpl();
}

// Around any call that gives the GPU work on the immediate context, right before the driver's function (`game`: a
// call of the game's, or the game's draw made again; else the mod's own): a mark when its label differs from the
// last mark's.
struct GpuWork {
  GpuWork(ID3D11DeviceContext* c, bool game) : mod(game ? nullptr : c) {
    if (g_on) WorkImpl(c, game);
  }
  ~GpuWork() {
    if (g_on && mod) AfterModWorkImpl(mod);
  }
  GpuWork(const GpuWork&) = delete;
  GpuWork& operator=(const GpuWork&) = delete;
  ID3D11DeviceContext* mod;  // the context of a call of the mod's own
};

// The mod's work: everything sent inside is labelled `label` (scopes nest; the innermost wins).
struct Scope {
  explicit Scope(Label label) : pushed(g_on && label != kNone) {
    if (pushed) PushImpl(label);
  }
  ~Scope() {
    if (pushed) PopImpl();
  }
  Scope(const Scope&) = delete;
  Scope& operator=(const Scope&) = delete;
  bool pushed;
};
// The mod's work for the 120 FPS in-between frame (`in_between`) or for the game's own frame.
struct StreamScope {
  explicit StreamScope(bool in_between) : pushed(g_on) {
    if (pushed) PushStreamImpl(in_between);
  }
  ~StreamScope() {
    if (pushed) PopStreamImpl();
  }
  StreamScope(const StreamScope&) = delete;
  StreamScope& operator=(const StreamScope&) = delete;
  bool pushed;
};

// ---- once per tick, as the game enters its frame limiter (the 120 FPS code's limiter hook, first thing) -----------
// The game's frame has been sent; the game's Present follows inside the limiter. Without this mark the 120 FPS code's
// wait there for the frame's moment would count in the output copy's row whenever the GPU finished first.
void OnLimiterImpl();
inline void OnLimiter() {
  if (g_on) OnLimiterImpl();
}

// ---- once per game Present (first thing in the hook): the tick ends ----------------------------------------------
void OnGamePresent(ID3D11Device* device, ID3D11DeviceContext* c);
// A Present that reaches the display (the game's, or a frame the 120 FPS code presents itself).
void CountPresent();
// The hitch recorder's sums for the tick that just ended (CPU, milliseconds).
struct CpuTick {
  double draws = 0;    // the game's draws inside the driver
  double mod = 0;      // the mod's work around the game's draws (its hooks)
  double twin = 0;     // ExecuteCommandList (the twin stream's lists)
  double map = 0;      // the game's Map calls
  double present = 0;  // the game's last Present call
  uint32_t draw_thread = 0;
};
void OnCpuTick(const CpuTick& t);

// ---- the developer overlay ---------------------------------------------------------------------------------------
void DrawOverlayPanel();  // inside the overlay's ImGui window: the last table, when the profiler is on

// The OS's count of how long the GPU has run work, for all programs together, on the engine this process uses most:
// ms since an arbitrary start, negative when it cannot be read. Works with the profiler off. A reading takes
// 0.2-0.6 ms and at times 2 ms (measured on an RTX 4090, 2026-12-06): NOT for the render thread. GpuCountAdapter
// says once, on the render thread, which adapter; GpuRunningMs is then called from one other thread.
void GpuCountAdapter(ID3D11Device* device);
double GpuRunningMs();

}  // namespace nr::prof
