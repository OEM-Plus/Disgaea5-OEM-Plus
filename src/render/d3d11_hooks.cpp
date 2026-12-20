#include "render/d3d11_hooks.h"

#include <windows.h>
#include <d3d11_4.h>
#include <intrin.h>

#include <atomic>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <optional>
#include <string>

#include "core/hooks.h"
#include "core/log.h"
#include "core/ptr_table.h"
#include "framegen/framegen.h"
#include "game/startup.h"
#include "main.h"
#include "render/dxgi_format.h"
#include "render/dxgi_hooks.h"
#include "render/frame_stats.h"
#include "render/frame_trace.h"
#include "render/hitch.h"
#include "render/movie_play.h"
#include "render/profiler.h"
#include "render/shader_catalog.h"
#include "render/sort_fix.h"
#include "render/stale_fix.h"
#include "render/vtables.h"

// The game's D3D11 calls, as Disgaea5-OEM-Plus's core sees them. Copied from NieR:Automata's NieR-Reforged
// (commit 8e9b89f) without its modules: a module ported to Disgaea 5 adds its calls to these hooks again.
// Each hook: the game's own call (Classify) is counted, traced and profiled; the mod's own calls (ModScope) pass.
// 120 FPS (src/framegen): every call the game makes on a followed deferred context is repeated on its twin.

namespace nr::render {
namespace {

ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;

// ---- device creation ----------------------------------------------------------

PFN_D3D11_CREATE_DEVICE o_D3D11CreateDevice = nullptr;
PFN_D3D11_CREATE_DEVICE_AND_SWAP_CHAIN o_D3D11CreateDeviceAndSwapChain = nullptr;

HRESULT WINAPI D3D11CreateDevice_Hook(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver_type, HMODULE software,
                                      UINT flags, const D3D_FEATURE_LEVEL* levels, UINT level_count,
                                      UINT sdk_version, ID3D11Device** device, D3D_FEATURE_LEVEL* level,
                                      ID3D11DeviceContext** context) {
  HRESULT hr = E_FAIL;
  if (Settings().d3d_debug_layer && device) {  // [Debug] D3DDebugLayer: falls back if the layer is not installed
    hr = o_D3D11CreateDevice(adapter, driver_type, software, flags | D3D11_CREATE_DEVICE_DEBUG, levels, level_count,
                             sdk_version, device, level, context);
    NR_INFO("D3D11CreateDevice with the debug layer -> 0x%08X", static_cast<unsigned>(hr));
  }
  if (FAILED(hr)) {
    hr = o_D3D11CreateDevice(adapter, driver_type, software, flags, levels, level_count, sdk_version, device, level,
                             context);
  }
  NR_INFO("D3D11CreateDevice(driver %d, flags 0x%X, %u levels) -> 0x%08X, device %p", driver_type, flags,
          level_count, static_cast<unsigned>(hr), device ? static_cast<void*>(*device) : nullptr);
  if (SUCCEEDED(hr) && device && *device) OnDeviceCreated(*device);
  return hr;
}

HRESULT WINAPI D3D11CreateDeviceAndSwapChain_Hook(IDXGIAdapter* adapter, D3D_DRIVER_TYPE driver_type,
                                                  HMODULE software, UINT flags, const D3D_FEATURE_LEVEL* levels,
                                                  UINT level_count, UINT sdk_version,
                                                  const DXGI_SWAP_CHAIN_DESC* desc, IDXGISwapChain** swapchain,
                                                  ID3D11Device** device, D3D_FEATURE_LEVEL* level,
                                                  ID3D11DeviceContext** context) {
  HRESULT hr = E_FAIL;
  if (Settings().d3d_debug_layer && device) {
    hr = o_D3D11CreateDeviceAndSwapChain(adapter, driver_type, software, flags | D3D11_CREATE_DEVICE_DEBUG, levels,
                                         level_count, sdk_version, desc, swapchain, device, level, context);
    NR_INFO("D3D11CreateDeviceAndSwapChain with the debug layer -> 0x%08X", static_cast<unsigned>(hr));
  }
  if (FAILED(hr)) {
    hr = o_D3D11CreateDeviceAndSwapChain(adapter, driver_type, software, flags, levels, level_count, sdk_version, desc,
                                         swapchain, device, level, context);
  }
  NR_INFO("D3D11CreateDeviceAndSwapChain(driver %d, flags 0x%X, %u levels) -> 0x%08X, device %p", driver_type,
          flags, level_count, static_cast<unsigned>(hr), device ? static_cast<void*>(*device) : nullptr);
  if (SUCCEEDED(hr) && device && *device) {
    const hooks::Batch batch;  // (the device's hooks and the swap chain's: switched on together)
    OnDeviceCreated(*device);
    if (swapchain && *swapchain) OnSwapChainCreated(*swapchain, *device);
  }
  return hr;
}

// ---- shader creation ----------------------------------------------------------

// 120 FPS reads which constants of a vertex shader are transforms.
void ShaderForFrameGen(ID3D11VertexShader* s, const void* bytecode, SIZE_T size) {
  fg::OnVertexShader(s, bytecode, size);
}
void ShaderForFrameGen(ID3D11DeviceChild*, const void*, SIZE_T) {}

#define NR_SHADER_HOOK(Method, Interface, StageValue)                                                   \
  using Method##_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T, ID3D11ClassLinkage*, \
                                                  Interface**);                                          \
  Method##_t o_##Method = nullptr;                                                                       \
  HRESULT STDMETHODCALLTYPE Method##_Hook(ID3D11Device* self, const void* bytecode, SIZE_T size,          \
                                          ID3D11ClassLinkage* linkage, Interface** out) {                \
    const hitch::Scope timed(hitch::kShaderCreate);                                                      \
    const HRESULT hr = o_##Method(self, bytecode, size, linkage, out);                                   \
    if (SUCCEEDED(hr) && out && *out && !ModCall()) {                                                    \
      shaders::OnCreated(shaders::Stage::StageValue, *out, bytecode, size);                              \
      ShaderForFrameGen(*out, bytecode, size);                                                           \
    }                                                                                                    \
    return hr;                                                                                           \
  }

NR_SHADER_HOOK(CreateVertexShader, ID3D11VertexShader, Vertex)
NR_SHADER_HOOK(CreateHullShader, ID3D11HullShader, Hull)
NR_SHADER_HOOK(CreateDomainShader, ID3D11DomainShader, Domain)
NR_SHADER_HOOK(CreateGeometryShader, ID3D11GeometryShader, Geometry)
NR_SHADER_HOOK(CreatePixelShader, ID3D11PixelShader, Pixel)
NR_SHADER_HOOK(CreateComputeShader, ID3D11ComputeShader, Compute)
#undef NR_SHADER_HOOK

using CreateGSWithSO_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const void*, SIZE_T,
                                                     const D3D11_SO_DECLARATION_ENTRY*, UINT, const UINT*, UINT,
                                                     UINT, ID3D11ClassLinkage*, ID3D11GeometryShader**);
CreateGSWithSO_t o_CreateGeometryShaderWithStreamOutput = nullptr;
HRESULT STDMETHODCALLTYPE CreateGeometryShaderWithStreamOutput_Hook(
    ID3D11Device* self, const void* bytecode, SIZE_T size, const D3D11_SO_DECLARATION_ENTRY* decl, UINT entries,
    const UINT* strides, UINT num_strides, UINT rasterized_stream, ID3D11ClassLinkage* linkage,
    ID3D11GeometryShader** out) {
  const HRESULT hr = o_CreateGeometryShaderWithStreamOutput(self, bytecode, size, decl, entries, strides,
                                                            num_strides, rasterized_stream, linkage, out);
  if (SUCCEEDED(hr) && out && *out && !ModCall()) shaders::OnCreated(shaders::Stage::Geometry, *out, bytecode, size);
  return hr;
}

// ---- the game's contexts: draws, dispatches, clears, copies -----------------------
// A context's methods are not one function each: in this d3d11.dll a deferred context's methods are different code
// from the immediate context's (only DrawInstanced is shared), and switching multithread protection on or off
// rewrites the context's vtable entries in place with yet other functions (both checked offline). So each hook
// below is a template over k, one instance per function body seen at its vtable slot, each with its own original
// (o_Name[k]); ScanContext hooks the bodies a context's vtable holds now. The core scans the game's contexts when
// they are created and at every Present.
// The game's calls on its immediate context are counted, traced, profiled and timed by the hitch recorder; its calls
// on its deferred contexts are counted and traced (the profiler and the hitch recorder follow the immediate context).

using DrawIndexed_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, INT);
using Draw_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT);
using DrawIndexedInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, INT, UINT);
using DrawInstanced_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT, UINT);
using DrawAuto_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
using DrawIndirect_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using Dispatch_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, UINT, UINT, UINT);
using DispatchIndirect_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT);
using CopySubresourceRegion_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, UINT, UINT,
                                                         UINT, ID3D11Resource*, UINT, const D3D11_BOX*);
using CopyResource_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, ID3D11Resource*);
using ClearRTV_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11RenderTargetView*, const FLOAT[4]);
using ClearUAVUint_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const UINT[4]);
using ClearUAVFloat_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11UnorderedAccessView*, const FLOAT[4]);
using ClearDSV_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11DepthStencilView*, UINT, FLOAT, UINT8);
using ResolveSubresource_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, ID3D11Resource*,
                                                      UINT, DXGI_FORMAT);
using ExecuteCommandList_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11CommandList*, BOOL);
using FinishCommandList_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, BOOL, ID3D11CommandList**);
using Map_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, D3D11_MAP, UINT,
                                          D3D11_MAPPED_SUBRESOURCE*);
using Unmap_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT);
using UpdateSubresource_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Resource*, UINT, const D3D11_BOX*,
                                                     const void*, UINT, UINT);
using UpdateSubresource1_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, ID3D11Resource*, UINT,
                                                      const D3D11_BOX*, const void*, UINT, UINT, UINT);

// One original per function body hooked at the slot (see ScanContext).
constexpr int kVariants = 8;
DrawIndexed_t o_DrawIndexed[kVariants];
Draw_t o_Draw[kVariants];
DrawIndexedInstanced_t o_DrawIndexedInstanced[kVariants];
DrawInstanced_t o_DrawInstanced[kVariants];
DrawAuto_t o_DrawAuto[kVariants];
DrawIndirect_t o_DrawIndexedInstancedIndirect[kVariants];
DrawIndirect_t o_DrawInstancedIndirect[kVariants];
Dispatch_t o_Dispatch[kVariants];
DispatchIndirect_t o_DispatchIndirect[kVariants];
CopySubresourceRegion_t o_CopySubresourceRegion[kVariants];
CopyResource_t o_CopyResource[kVariants];
ClearRTV_t o_ClearRenderTargetView[kVariants];
ClearUAVUint_t o_ClearUnorderedAccessViewUint[kVariants];
ClearUAVFloat_t o_ClearUnorderedAccessViewFloat[kVariants];
ClearDSV_t o_ClearDepthStencilView[kVariants];
ResolveSubresource_t o_ResolveSubresource[kVariants];
ExecuteCommandList_t o_ExecuteCommandList[kVariants];
FinishCommandList_t o_FinishCommandList[kVariants];
Map_t o_Map[kVariants];
Unmap_t o_Unmap[kVariants];
UpdateSubresource_t o_UpdateSubresource[kVariants];
UpdateSubresource1_t o_UpdateSubresource1[kVariants];

// Offset of a return address inside the game exe, for log lines.
unsigned long long ExeOffset(void* address) {
  return static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) -
                                         reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr)));
}

// The deferred contexts the game created (CreateDeferredContext*, outside ModScope): Disgaea 5 makes about 200.
// A few are kept apart for the late scan of new function bodies (they all share one vtable).
PtrTable<4096> g_deferred;
std::mutex g_deferred_mutex;
uint32_t g_deferred_made = 0;  // (under g_deferred_mutex)
constexpr int kScanned = 8;
std::atomic<ID3D11DeviceContext*> g_deferred_scan[kScanned]{};

bool IsGameDeferred(ID3D11DeviceContext* c) { return g_deferred.Find(c) != nullptr; }

// Returns how many the game has made so far (0: not remembered).
uint32_t AddGameDeferred(ID3D11DeviceContext* c) {
  std::lock_guard lock(g_deferred_mutex);
  if (!g_deferred.Insert(c, c)) {
    NR_WARN("Too many deferred contexts: context %p is not followed", static_cast<void*>(c));
    return 0;
  }
  for (auto& slot : g_deferred_scan) {
    ID3D11DeviceContext* expected = nullptr;
    if (slot.compare_exchange_strong(expected, c) || expected == c) break;
  }
  return ++g_deferred_made;
}

enum class Ctx { kOther, kImmediate, kDeferred };

// Whose call: the game's on its immediate context, the game's on one of its deferred contexts, or the mod's own.
inline Ctx Classify(ID3D11DeviceContext* c) {
  if (ModCall()) return Ctx::kOther;
  if (c == g_context) return Ctx::kImmediate;
  return IsGameDeferred(c) ? Ctx::kDeferred : Ctx::kOther;
}

// The profiler's marks: the game's immediate-context work and the mod's own; not the deferred contexts'.
struct Gpu {
  Gpu(ID3D11DeviceContext* c, Ctx who) {
    if (who != Ctx::kDeferred) work.emplace(c, who == Ctx::kImmediate);
  }
  std::optional<prof::GpuWork> work;
};

// The first calls of a kind on each kind of context, for the log.
void LogFirst(const char* what, Ctx who, ID3D11DeviceContext* c, void* ret) {
  static std::atomic<int> seen[3][2]{};
  const int kind = static_cast<int>(who);
  const int slot = what[0] == 'E' ? 0 : 1;  // ExecuteCommandList / FinishCommandList
  if (seen[kind][slot].fetch_add(1, std::memory_order_relaxed) >= 3) return;
  static const char* const kNames[] = {"other (the mod's, or a context the game did not create)", "immediate",
                                       "deferred"};
  NR_INFO("%s on the %s context %p, thread %lu, from exe+0x%llX", what, kNames[kind], static_cast<void*>(c),
          GetCurrentThreadId(), ExeOffset(ret));
}

// 120 FPS: GPU work on a followed deferred context is repeated on its twin (written data first); on the immediate
// context it makes the tick's in-between frame the game's own frame.
#define NR_FG_WORK(what, call)                         \
  if (fg::Live() && who != Ctx::kOther) {              \
    if (who == Ctx::kImmediate) {                      \
      fg::ImmediateWork(what);                         \
    } else if (fg::Twin* tw = fg::BeforeWork(c)) {     \
      const ModScope fg_mod;                           \
      fg::TwinContext(tw)->call;                       \
    }                                                  \
  }
// The same for work the in-between frame can repeat on the immediate context too (clears, copies): fg records it.
#define NR_FG_OP(imm_call, call)                       \
  if (fg::Live() && who != Ctx::kOther) {              \
    if (who == Ctx::kImmediate) {                      \
      fg::imm_call;                                    \
    } else if (fg::Twin* tw = fg::BeforeWork(c)) {     \
      const ModScope fg_mod;                           \
      fg::TwinContext(tw)->call;                       \
    }                                                  \
  }
#define NR_FG_DRAW(Fn, ...)                            \
  if (fg::Live() && who != Ctx::kOther) {              \
    if (who == Ctx::kImmediate) {                      \
      fg::ImmediateWork("a draw");                     \
    } else {                                           \
      fg::Fn(c, __VA_ARGS__);                          \
    }                                                  \
  }

template <int K>
void STDMETHODCALLTYPE DrawIndexed_Hook(ID3D11DeviceContext* c, UINT count, UINT start, INT base) {
  const Ctx who = Classify(c);
  if (who == Ctx::kDeferred) fix::BeforeDrawIndexed(c, count, start, base);  // (may write the transform again)
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kIndexedDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawIndexed", {count, 1, start, base, 0});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_DRAW(DrawIndexed, count, start, base)
  o_DrawIndexed[K](c, count, start, base);
}
template <int K>
void STDMETHODCALLTYPE Draw_Hook(ID3D11DeviceContext* c, UINT count, UINT start) {
  const Ctx who = Classify(c);
  if (who == Ctx::kDeferred) fix::BeforeDraw(c, count);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kPlainDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "Draw", {count, 1, start, 0, 0});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_DRAW(Draw, count, start)
  o_Draw[K](c, count, start);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstanced_Hook(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start,
                                                 INT base, UINT start_instance) {
  const Ctx who = Classify(c);
  if (who == Ctx::kDeferred) fix::BeforeDraw(c, count);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kIndexedDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawIndexedInstanced", {count, instances, start, base, start_instance});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_DRAW(DrawIndexedInstanced, count, instances, start, base, start_instance)
  o_DrawIndexedInstanced[K](c, count, instances, start, base, start_instance);
}
template <int K>
void STDMETHODCALLTYPE DrawInstanced_Hook(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start,
                                          UINT start_instance) {
  const Ctx who = Classify(c);
  if (who == Ctx::kDeferred) fix::BeforeDraw(c, count);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kPlainDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawInstanced", {count, instances, start, 0, start_instance});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_DRAW(DrawInstanced, count, instances, start, start_instance)
  o_DrawInstanced[K](c, count, instances, start, start_instance);
}
template <int K>
void STDMETHODCALLTYPE DrawAuto_Hook(ID3D11DeviceContext* c) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kPlainDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawAuto", {});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_WORK("a draw", DrawAuto())
  o_DrawAuto[K](c);
}
template <int K>
void STDMETHODCALLTYPE DrawIndexedInstancedIndirect_Hook(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kIndexedDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawIndexedInstancedIndirect", {0, 0, 0, 0, 0, args, offset});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_WORK("a draw", DrawIndexedInstancedIndirect(args, offset))
  o_DrawIndexedInstancedIndirect[K](c, args, offset);
}
template <int K>
void STDMETHODCALLTYPE DrawInstancedIndirect_Hook(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kPlainDraw);
  if (who != Ctx::kOther) {
    stats::CountDraw();
    if (trace::Recording(c)) trace::Draw(c, "DrawInstancedIndirect", {0, 0, 0, 0, 0, args, offset});
  }
  const hitch::DrawScope timed(game);
  const Gpu gpu(c, who);
  NR_FG_WORK("a draw", DrawInstancedIndirect(args, offset))
  o_DrawInstancedIndirect[K](c, args, offset);
}
template <int K>
void STDMETHODCALLTYPE Dispatch_Hook(ID3D11DeviceContext* c, UINT x, UINT y, UINT z) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kDispatch);
  if (who != Ctx::kOther) {
    stats::CountDispatch();
    if (trace::Recording(c)) trace::Dispatch(c, "Dispatch", x, y, z, nullptr, 0);
  }
  const hitch::DrawScope timed(game, true);
  const Gpu gpu(c, who);
  NR_FG_WORK("a dispatch", Dispatch(x, y, z))
  o_Dispatch[K](c, x, y, z);
}
template <int K>
void STDMETHODCALLTYPE DispatchIndirect_Hook(ID3D11DeviceContext* c, ID3D11Buffer* args, UINT offset) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const hitch::HookScope hooked(game);
  if (game) prof::GameDraw(c, prof::kDispatch);
  if (who != Ctx::kOther) {
    stats::CountDispatch();
    if (trace::Recording(c)) trace::Dispatch(c, "DispatchIndirect", 0, 0, 0, args, offset);
  }
  const hitch::DrawScope timed(game, true);
  const Gpu gpu(c, who);
  NR_FG_WORK("a dispatch", DispatchIndirect(args, offset))
  o_DispatchIndirect[K](c, args, offset);
}
template <int K>
void STDMETHODCALLTYPE CopySubresourceRegion_Hook(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dst_sub,
                                                  UINT x, UINT y, UINT z, ID3D11Resource* src, UINT src_sub,
                                                  const D3D11_BOX* box) {
  const Ctx who = Classify(c);
  if (who == Ctx::kImmediate) prof::GameCopy();
  if (who != Ctx::kOther && trace::Recording(c)) {
    trace::Copy(c, "CopySubresourceRegion", dst, dst_sub, src, src_sub, box);
  }
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateCopyRegion(dst, dst_sub, x, y, z, src, src_sub, box),
           CopySubresourceRegion(dst, dst_sub, x, y, z, src, src_sub, box))
  o_CopySubresourceRegion[K](c, dst, dst_sub, x, y, z, src, src_sub, box);
}
template <int K>
void STDMETHODCALLTYPE CopyResource_Hook(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
  const Ctx who = Classify(c);
  if (who == Ctx::kImmediate) prof::GameCopy();
  if (who != Ctx::kOther && trace::Recording(c)) trace::Copy(c, "CopyResource", dst, 0, src, 0, nullptr);
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateCopy(dst, src), CopyResource(dst, src))
  o_CopyResource[K](c, dst, src);
}
template <int K>
void STDMETHODCALLTYPE ResolveSubresource_Hook(ID3D11DeviceContext* c, ID3D11Resource* dst, UINT dst_sub,
                                               ID3D11Resource* src, UINT src_sub, DXGI_FORMAT format) {
  const Ctx who = Classify(c);
  if (who == Ctx::kImmediate) prof::GameCopy();
  if (who != Ctx::kOther && trace::Recording(c)) {
    trace::Copy(c, "ResolveSubresource", dst, dst_sub, src, src_sub, nullptr);
  }
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateResolve(dst, dst_sub, src, src_sub, format), ResolveSubresource(dst, dst_sub, src, src_sub, format))
  o_ResolveSubresource[K](c, dst, dst_sub, src, src_sub, format);
}
template <int K>
HRESULT STDMETHODCALLTYPE Map_Hook(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
                                   D3D11_MAPPED_SUBRESOURCE* out) {
  const Ctx who = Classify(c);
  const bool game = who == Ctx::kImmediate;
  const uint64_t map_start = game ? hitch::Now() : 0;
  const HRESULT hr = o_Map[K](c, r, sub, type, flags, out);
  if (game) hitch::Add(hitch::kMap, hitch::Now() - map_start);
  if (SUCCEEDED(hr) && out && who != Ctx::kOther && trace::Recording(c)) trace::Map(c, r, sub, type, flags, *out);
  if (SUCCEEDED(hr) && out && who == Ctx::kDeferred && fg::Live()) fg::AfterMap(c, r, sub, type, flags, *out);
  if (SUCCEEDED(hr) && out && who == Ctx::kDeferred) fix::AfterMap(c, r, type, out->pData);
  if (SUCCEEDED(hr) && who == Ctx::kImmediate && type != D3D11_MAP_READ && fg::Live()) fg::ImmediateWrite("a Map");
  return hr;
}
template <int K>
void STDMETHODCALLTYPE Unmap_Hook(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::Unmap(c, r, sub);
  if (who == Ctx::kDeferred && fg::Live()) fg::BeforeUnmap(c, r, sub);
  if (who == Ctx::kDeferred) fix::BeforeUnmap(c, r);
  o_Unmap[K](c, r, sub);
}
template <int K>
void STDMETHODCALLTYPE UpdateSubresource_Hook(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub,
                                              const D3D11_BOX* box, const void* data, UINT row_pitch,
                                              UINT depth_pitch) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::Update(c, "UpdateSubresource", r, sub, box, data, 0);
  const Gpu gpu(c, who);
  if (who == Ctx::kDeferred && fg::Live()) fg::UpdateSubresource(c, r, sub, box, data, row_pitch, depth_pitch);
  if (who == Ctx::kDeferred && !box && sub == 0) fix::OnUpdateSubresource(c, r, data);
  if (who == Ctx::kImmediate && fg::Live()) fg::ImmediateWrite("an UpdateSubresource");
  o_UpdateSubresource[K](c, r, sub, box, data, row_pitch, depth_pitch);
}
template <int K>
void STDMETHODCALLTYPE UpdateSubresource1_Hook(ID3D11DeviceContext1* c, ID3D11Resource* r, UINT sub,
                                               const D3D11_BOX* box, const void* data, UINT row_pitch,
                                               UINT depth_pitch, UINT copy_flags) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) {
    trace::Update(c, "UpdateSubresource1", r, sub, box, data, copy_flags);
  }
  const Gpu gpu(c, who);
  if (who == Ctx::kDeferred && fg::Live()) fg::Abandon(fg::TwinOf(c), "UpdateSubresource1");
  if (who == Ctx::kImmediate && fg::Live()) fg::ImmediateWrite("an UpdateSubresource1");
  o_UpdateSubresource1[K](c, r, sub, box, data, row_pitch, depth_pitch, copy_flags);
}
template <int K>
void STDMETHODCALLTYPE ClearRenderTargetView_Hook(ID3D11DeviceContext* c, ID3D11RenderTargetView* rtv,
                                                  const FLOAT color[4]) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::Clear(c, "ClearRenderTargetView", rtv, color);
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateClear(rtv, color), ClearRenderTargetView(rtv, color))
  o_ClearRenderTargetView[K](c, rtv, color);
}
template <int K>
void STDMETHODCALLTYPE ClearUnorderedAccessViewUint_Hook(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* uav,
                                                         const UINT values[4]) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::Clear(c, "ClearUnorderedAccessViewUint", uav, nullptr);
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateClear(uav, values), ClearUnorderedAccessViewUint(uav, values))
  o_ClearUnorderedAccessViewUint[K](c, uav, values);
}
template <int K>
void STDMETHODCALLTYPE ClearUnorderedAccessViewFloat_Hook(ID3D11DeviceContext* c, ID3D11UnorderedAccessView* uav,
                                                          const FLOAT values[4]) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::Clear(c, "ClearUnorderedAccessViewFloat", uav, values);
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateClear(uav, values), ClearUnorderedAccessViewFloat(uav, values))
  o_ClearUnorderedAccessViewFloat[K](c, uav, values);
}
template <int K>
void STDMETHODCALLTYPE ClearDepthStencilView_Hook(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags,
                                                  FLOAT depth, UINT8 stencil) {
  const Ctx who = Classify(c);
  if (who != Ctx::kOther && trace::Recording(c)) trace::ClearDepth(c, dsv, flags, depth, stencil);
  const Gpu gpu(c, who);
  NR_FG_OP(ImmediateClear(dsv, flags, depth, stencil), ClearDepthStencilView(dsv, flags, depth, stencil))
  o_ClearDepthStencilView[K](c, dsv, flags, depth, stencil);
}
template <int K>
void STDMETHODCALLTYPE ExecuteCommandList_Hook(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
  // Every command list the game records on a deferred context comes through here to reach the GPU.
  const Ctx who = Classify(c);
  LogFirst("ExecuteCommandList", who, c, _ReturnAddress());
  if (who == Ctx::kImmediate) {
    static std::atomic<uint64_t> executed{0};
    const uint64_t n = ++executed;
    if (n == 100 || n == 10000) {
      NR_INFO("ExecuteCommandList call #%llu on the immediate context (from exe+0x%llX)",
              static_cast<unsigned long long>(n), ExeOffset(_ReturnAddress()));
    }
  }
  if (who != Ctx::kOther && trace::Recording(c)) trace::ExecuteCommandList(c, list, restore);
  if (fg::Live()) {
    if (who == Ctx::kImmediate) fg::ImmediateExecute(list, restore);
    else if (who == Ctx::kDeferred) fg::DeferredExecute(c, list, restore);
  }
  const hitch::Scope timed(hitch::kExecute);
  const Gpu gpu(c, who);
  o_ExecuteCommandList[K](c, list, restore);
}
template <int K>
HRESULT STDMETHODCALLTYPE FinishCommandList_Hook(ID3D11DeviceContext* c, BOOL restore, ID3D11CommandList** out) {
  const Ctx who = Classify(c);
  LogFirst("FinishCommandList", who, c, _ReturnAddress());
  const bool traced = who != Ctx::kOther && trace::Recording(c);
  if (traced) trace::BeforeFinishCommandList(c);
  if (who == Ctx::kDeferred) fg::BeforeFinish(c, restore);
  const HRESULT hr = o_FinishCommandList[K](c, restore, out);
  if (who == Ctx::kDeferred) fg::AfterFinish(c, restore, hr, SUCCEEDED(hr) && out ? *out : nullptr);
  if (who == Ctx::kDeferred) fix::OnFinishCommandList(c, restore);
  if (traced && SUCCEEDED(hr) && out) trace::FinishCommandList(c, *out, restore);
  return hr;
}

// ---- device: render target creation log -----------------------------------------
// [Debug] RenderTargetLog=1: every render target, depth buffer and UAV texture, and every UAV buffer over 1 MB,
// with the game's call site: Disgaea5-OEM-Plus\rendertargets.tsv (rewritten each session). Shows what scales
// with resolution.

std::mutex g_rt_mutex;
FILE* g_rt_file = nullptr;

std::string ExeCallers() {
  void* frames[24];
  const USHORT n = RtlCaptureStackBackTrace(2, 24, frames, nullptr);
  const auto base = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  const uintptr_t end = base + Game().image_size;
  std::string s;
  int found = 0;
  for (USHORT i = 0; i < n && found < 4; ++i) {
    const auto a = reinterpret_cast<uintptr_t>(frames[i]);
    if (a < base || a >= end) continue;
    char hex[24];
    snprintf(hex, sizeof(hex), "%s%llx", found++ ? "<" : "", static_cast<unsigned long long>(a - base));
    s += hex;
  }
  return s.empty() ? "-" : s;
}

void LogCreation(const char* kind, const char* details) {
  if (!Settings().render_target_log) return;
  std::lock_guard lock(g_rt_mutex);
  if (!g_rt_file) {
    g_rt_file = _wfopen((GetPaths().data_dir / L"rendertargets.tsv").c_str(), L"w");
    if (!g_rt_file) return;
    fputs("frame\tswapchain\tkind\tdetails\tcaller\n", g_rt_file);
  }
  const auto& sc = GameSwapChain();
  fprintf(g_rt_file, "%llu\t%ux%u\t%s\t%s\t%s\n", static_cast<unsigned long long>(stats::Get().frame_index), sc.width,
          sc.height, kind, details, ExeCallers().c_str());
  fflush(g_rt_file);
}

using CreateTexture2D_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_TEXTURE2D_DESC*,
                                                      const D3D11_SUBRESOURCE_DATA*, ID3D11Texture2D**);
CreateTexture2D_t o_CreateTexture2D = nullptr;
HRESULT STDMETHODCALLTYPE CreateTexture2D_Hook(ID3D11Device* self, const D3D11_TEXTURE2D_DESC* d,
                                               const D3D11_SUBRESOURCE_DATA* init, ID3D11Texture2D** out) {
  const hitch::Scope timed(ModCall() ? hitch::kModResource : hitch::kTexture);
  const HRESULT hr = o_CreateTexture2D(self, d, init, out);
  constexpr UINT kTargets = D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_UNORDERED_ACCESS;
  if (SUCCEEDED(hr) && d && (d->BindFlags & kTargets) && !ModCall()) {
    char details[320];
    snprintf(details, sizeof(details), "%ux%u %s mips%u array%u x%u bind0x%X", d->Width, d->Height,
             FormatName(d->Format), d->MipLevels, d->ArraySize, d->SampleDesc.Count, d->BindFlags);
    LogCreation("tex2d", details);
  }
  return hr;
}

using CreateInputLayout_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_INPUT_ELEMENT_DESC*, UINT,
                                                        const void*, SIZE_T, ID3D11InputLayout**);
CreateInputLayout_t o_CreateInputLayout = nullptr;
HRESULT STDMETHODCALLTYPE CreateInputLayout_Hook(ID3D11Device* self, const D3D11_INPUT_ELEMENT_DESC* elements,
                                                 UINT count, const void* signature, SIZE_T size,
                                                 ID3D11InputLayout** out) {
  const HRESULT hr = o_CreateInputLayout(self, elements, count, signature, size, out);
  if (SUCCEEDED(hr) && out && *out && !ModCall()) fg::OnInputLayout(*out, elements, count);
  return hr;
}

using CreateBuffer_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, const D3D11_BUFFER_DESC*,
                                                   const D3D11_SUBRESOURCE_DATA*, ID3D11Buffer**);
CreateBuffer_t o_CreateBuffer = nullptr;
HRESULT STDMETHODCALLTYPE CreateBuffer_Hook(ID3D11Device* self, const D3D11_BUFFER_DESC* d,
                                            const D3D11_SUBRESOURCE_DATA* init, ID3D11Buffer** out) {
  const hitch::Scope timed(ModCall() ? hitch::kModResource : hitch::kBuffer);
  const HRESULT hr = o_CreateBuffer(self, d, init, out);
  if (SUCCEEDED(hr) && d && (d->BindFlags & D3D11_BIND_UNORDERED_ACCESS) && d->ByteWidth > (1u << 20) &&
      !ModCall()) {
    char details[160];
    snprintf(details, sizeof(details), "%u bytes stride%u bind0x%X misc0x%X", d->ByteWidth, d->StructureByteStride,
             d->BindFlags, d->MiscFlags);
    LogCreation("buffer", details);
  }
  return hr;
}

// ---- shader binds ----------------------------------------------------------------
// The hitch recorder (first draws of a shader) and the profiler (the game's passes, opened by their shaders) follow
// the vertex, pixel and compute shaders the game binds on its immediate context (hitch::OnSetShader ignores other
// contexts). In Automata these calls came from the 120 FPS code's state hooks (fg_mirror.cpp); a port of those
// takes these three slots over and keeps the hitch::OnSetShader call.

#define NR_SET_SHADER_HOOK(P, ShaderType, StageValue, NOTE, FIX)                                               \
  using P##SetShader_t =                                                                                       \
      void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ShaderType*, ID3D11ClassInstance* const*, UINT);          \
  P##SetShader_t o_##P##SetShader[kVariants];                                                                  \
  template <int K>                                                                                             \
  void STDMETHODCALLTYPE P##SetShader_Hook(ID3D11DeviceContext* c, ShaderType* s,                              \
                                           ID3D11ClassInstance* const* ci, UINT n) {                           \
    o_##P##SetShader[K](c, s, ci, n);                                                                          \
    if (ModCall()) return;                                                                                     \
    FIX;                                                                                                       \
    hitch::OnSetShader(c, static_cast<int>(shaders::Stage::StageValue), s);                                    \
    if (!fg::Live()) return;                                                                                   \
    if (fg::Twin* tw = fg::TwinOf(c)) {                                                                        \
      NOTE;                                                                                                    \
      const ModScope mod;                                                                                      \
      fg::TwinContext(tw)->P##SetShader(s, ci, n);                                                             \
    }                                                                                                          \
  }
NR_SET_SHADER_HOOK(VS, ID3D11VertexShader, Vertex, fg::NoteVertexShader(tw, s),
                   if (IsGameDeferred(c)) fix::OnVertexShader(c, s))
NR_SET_SHADER_HOOK(PS, ID3D11PixelShader, Pixel, (void)0, (void)0)
NR_SET_SHADER_HOOK(CS, ID3D11ComputeShader, Compute, (void)0, (void)0)
NR_SET_SHADER_HOOK(GS, ID3D11GeometryShader, Geometry, (void)0, (void)0)
NR_SET_SHADER_HOOK(HS, ID3D11HullShader, Hull, (void)0, (void)0)
NR_SET_SHADER_HOOK(DS, ID3D11DomainShader, Domain, (void)0, (void)0)
#undef NR_SET_SHADER_HOOK

// ---- state setters: repeated on the 120 FPS twin of a followed deferred context ----------------------------------

#define NR_ARGS(...) __VA_ARGS__
// FIX: the stale transform fix's note of the state (src/render/stale_fix.h), with 120 FPS on or off.
#define NR_MIRROR_HOOK_FIX(Name, PARAMS, ARGS, NOTE, FIX)                           \
  using Name##_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, NR_ARGS PARAMS); \
  Name##_t o_##Name[kVariants];                                                    \
  template <int K>                                                                 \
  void STDMETHODCALLTYPE Name##_Hook(ID3D11DeviceContext* c, NR_ARGS PARAMS) {    \
    o_##Name[K](c, NR_ARGS ARGS);                                                  \
    if (ModCall()) return;                                                         \
    FIX;                                                                           \
    if (!fg::Live()) return;                                                       \
    if (fg::Twin* tw = fg::TwinOf(c)) {                                            \
      NOTE;                                                                        \
      const ModScope mod;                                                          \
      fg::TwinContext(tw)->Name(NR_ARGS ARGS);                                     \
    }                                                                              \
  }
#define NR_MIRROR_HOOK(Name, PARAMS, ARGS, NOTE) NR_MIRROR_HOOK_FIX(Name, PARAMS, ARGS, NOTE, (void)0)
#define NR_CB_PARAMS (UINT s, UINT n, ID3D11Buffer* const* b)
#define NR_SRV_PARAMS (UINT s, UINT n, ID3D11ShaderResourceView* const* v)
#define NR_SMP_PARAMS (UINT s, UINT n, ID3D11SamplerState* const* v)
NR_MIRROR_HOOK_FIX(VSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), fg::NoteVSConstantBuffers(tw, s, n, b),
                   if (IsGameDeferred(c)) fix::OnVSConstantBuffers(c, s, n, b))
NR_MIRROR_HOOK_FIX(PSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), (void)0,
                   if (IsGameDeferred(c)) fix::OnPSConstantBuffers(c, s, n, b))
NR_MIRROR_HOOK(GSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), (void)0)
NR_MIRROR_HOOK(HSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), (void)0)
NR_MIRROR_HOOK(DSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), (void)0)
NR_MIRROR_HOOK(CSSetConstantBuffers, NR_CB_PARAMS, (s, n, b), (void)0)
NR_MIRROR_HOOK(PSSetShaderResources, NR_SRV_PARAMS, (s, n, v), fg::NotePSShaderResources(tw, s, n, v))
NR_MIRROR_HOOK(VSSetShaderResources, NR_SRV_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(GSSetShaderResources, NR_SRV_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(HSSetShaderResources, NR_SRV_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(DSSetShaderResources, NR_SRV_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(CSSetShaderResources, NR_SRV_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(PSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(VSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(GSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(HSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(DSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(CSSetSamplers, NR_SMP_PARAMS, (s, n, v), (void)0)
NR_MIRROR_HOOK(IASetInputLayout, (ID3D11InputLayout * l), (l), fg::NoteInputLayout(tw, l))
NR_MIRROR_HOOK_FIX(IASetVertexBuffers, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* st, const UINT* of),
                   (s, n, b, st, of), fg::NoteVertexBuffers(tw, s, n, b, st, of),
                   if (IsGameDeferred(c)) fix::OnVertexBuffers(c, s, n, b, st, of))
NR_MIRROR_HOOK_FIX(IASetIndexBuffer, (ID3D11Buffer * b, DXGI_FORMAT f, UINT o), (b, f, o), fg::NoteIndexBuffer(tw, b, f, o),
                   if (IsGameDeferred(c)) fix::OnIndexBuffer(c, b, f, o))
NR_MIRROR_HOOK(IASetPrimitiveTopology, (D3D11_PRIMITIVE_TOPOLOGY t), (t), (void)0)
NR_MIRROR_HOOK(SetPredication, (ID3D11Predicate * p, BOOL v), (p, v), (void)0)
NR_MIRROR_HOOK(OMSetRenderTargets, (UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d), (n, r, d),
               (void)0)
NR_MIRROR_HOOK(OMSetRenderTargetsAndUnorderedAccessViews,
               (UINT n, ID3D11RenderTargetView* const* r, ID3D11DepthStencilView* d, UINT us, UINT un,
                ID3D11UnorderedAccessView* const* u, const UINT* ic),
               (n, r, d, us, un, u, ic), (void)0)
NR_MIRROR_HOOK(OMSetBlendState, (ID3D11BlendState * b, const FLOAT* f, UINT m), (b, f, m), (void)0)
NR_MIRROR_HOOK(OMSetDepthStencilState, (ID3D11DepthStencilState * d, UINT r), (d, r), (void)0)
NR_MIRROR_HOOK(SOSetTargets, (UINT n, ID3D11Buffer* const* b, const UINT* o), (n, b, o), (void)0)
NR_MIRROR_HOOK(RSSetState, (ID3D11RasterizerState * r), (r), (void)0)
NR_MIRROR_HOOK(RSSetViewports, (UINT n, const D3D11_VIEWPORT* v), (n, v), (void)0)
NR_MIRROR_HOOK(RSSetScissorRects, (UINT n, const D3D11_RECT* r), (n, r), (void)0)
NR_MIRROR_HOOK(SetResourceMinLOD, (ID3D11Resource * r, FLOAT m), (r, m), (void)0)
NR_MIRROR_HOOK(CSSetUnorderedAccessViews, (UINT s, UINT n, ID3D11UnorderedAccessView* const* u, const UINT* ic),
               (s, n, u, ic), (void)0)
#undef NR_CB_PARAMS
#undef NR_SRV_PARAMS
#undef NR_SMP_PARAMS
#undef NR_MIRROR_HOOK
#undef NR_MIRROR_HOOK_FIX

using ClearState_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*);
ClearState_t o_ClearState[kVariants];
template <int K>
void STDMETHODCALLTYPE ClearState_Hook(ID3D11DeviceContext* c) {
  o_ClearState[K](c);
  if (ModCall()) return;
  if (IsGameDeferred(c)) fix::OnClearState(c);
  if (!fg::Live()) return;
  if (fg::Twin* tw = fg::TwinOf(c)) {
    fg::NoteClearState(tw);
    const ModScope mod;
    fg::TwinContext(tw)->ClearState();
  }
}

// Work not hooked above.
using CopyStructureCount_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11Buffer*, UINT,
                                                      ID3D11UnorderedAccessView*);
CopyStructureCount_t o_CopyStructureCount[kVariants];
template <int K>
void STDMETHODCALLTYPE CopyStructureCount_Hook(ID3D11DeviceContext* c, ID3D11Buffer* dst, UINT offset,
                                               ID3D11UnorderedAccessView* src) {
  const Ctx who = Classify(c);
  NR_FG_WORK("a copy", CopyStructureCount(dst, offset, src))
  o_CopyStructureCount[K](c, dst, offset, src);
}
using GenerateMips_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext*, ID3D11ShaderResourceView*);
GenerateMips_t o_GenerateMips[kVariants];
template <int K>
void STDMETHODCALLTYPE GenerateMips_Hook(ID3D11DeviceContext* c, ID3D11ShaderResourceView* v) {
  const Ctx who = Classify(c);
  NR_FG_WORK("GenerateMips", GenerateMips(v))
  o_GenerateMips[K](c, v);
}

// ID3D11DeviceContext1 calls the twin does not repeat: a followed list that makes one keeps the game's own list; on
// the immediate context the work ones make the tick's in-between frame the game's frame.
// ID3D11DeviceContext1 calls: repeated on the twin's ID3D11DeviceContext1 (work: written data flushed first).
#define NR_CTX1_HOOK(Name, PARAMS, ARGS, IS_WORK, NOTE)                                        \
  using Name##_t = void(STDMETHODCALLTYPE*)(ID3D11DeviceContext1*, NR_ARGS PARAMS);           \
  Name##_t o_##Name[kVariants];                                                               \
  template <int K>                                                                            \
  void STDMETHODCALLTYPE Name##_Hook(ID3D11DeviceContext1* c, NR_ARGS PARAMS) {              \
    if (fg::Live() && !ModCall()) {                                                           \
      if (fg::Twin* tw = IS_WORK ? fg::BeforeWork(c) : fg::TwinOf(c)) {                      \
        if (ID3D11DeviceContext1* t1 = fg::TwinContext1(tw)) {                               \
          {                                                                                   \
            const ModScope fg_mod;                                                            \
            t1->Name(NR_ARGS ARGS);                                                           \
          }                                                                                   \
          NOTE;                                                                               \
        } else {                                                                              \
          fg::Abandon(tw, "ID3D11DeviceContext1::" #Name);                                    \
        }                                                                                     \
      } else if (IS_WORK && c == g_context) {                                                 \
        fg::ImmediateWork(#Name);                                                             \
      }                                                                                       \
    }                                                                                         \
    o_##Name[K](c, NR_ARGS ARGS);                                                             \
  }
NR_CTX1_HOOK(CopySubresourceRegion1,
             (ID3D11Resource * d, UINT ds, UINT x, UINT y, UINT z, ID3D11Resource* s, UINT ss, const D3D11_BOX* b,
              UINT f),
             (d, ds, x, y, z, s, ss, b, f), true, (void)0)
NR_CTX1_HOOK(DiscardResource, (ID3D11Resource * r), (r), false, (void)0)
NR_CTX1_HOOK(DiscardView, (ID3D11View * v), (v), false, (void)0)
NR_CTX1_HOOK(VSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, fg::NoteVSConstantBuffers1(tw, s, n, b, f))
NR_CTX1_HOOK(HSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, (void)0)
NR_CTX1_HOOK(DSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, (void)0)
NR_CTX1_HOOK(GSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, (void)0)
NR_CTX1_HOOK(PSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, (void)0)
NR_CTX1_HOOK(CSSetConstantBuffers1, (UINT s, UINT n, ID3D11Buffer* const* b, const UINT* f, const UINT* k),
             (s, n, b, f, k), false, (void)0)
NR_CTX1_HOOK(ClearView, (ID3D11View * v, const FLOAT* col, const D3D11_RECT* r, UINT n), (v, col, r, n), true, (void)0)
NR_CTX1_HOOK(DiscardView1, (ID3D11View * v, const D3D11_RECT* r, UINT n), (v, r, n), false, (void)0)
#undef NR_CTX1_HOOK

// ---- the hooked slots and their function bodies -----------------------------------

struct Slot {
  const char* name;
  int index;                   // in the vtable of ID3D11DeviceContext, or of ID3D11DeviceContext1 (ctx1)
  bool ctx1;
  void* const* detours;        // [kVariants]: Name_Hook<0..7>
  void** originals;            // [kVariants]: o_Name
  void* targets[kVariants]{};  // the bodies hooked so far, in order
  int used = 0;
  bool full_logged = false;
};

#define NR_DETOURS(Name)                                                                                     \
  void* const Name##_detours[kVariants] = {                                                                  \
      reinterpret_cast<void*>(&Name##_Hook<0>), reinterpret_cast<void*>(&Name##_Hook<1>),                    \
      reinterpret_cast<void*>(&Name##_Hook<2>), reinterpret_cast<void*>(&Name##_Hook<3>),                    \
      reinterpret_cast<void*>(&Name##_Hook<4>), reinterpret_cast<void*>(&Name##_Hook<5>),                    \
      reinterpret_cast<void*>(&Name##_Hook<6>), reinterpret_cast<void*>(&Name##_Hook<7>)};
NR_DETOURS(DrawIndexed)
NR_DETOURS(Draw)
NR_DETOURS(DrawIndexedInstanced)
NR_DETOURS(DrawInstanced)
NR_DETOURS(DrawAuto)
NR_DETOURS(DrawIndexedInstancedIndirect)
NR_DETOURS(DrawInstancedIndirect)
NR_DETOURS(Dispatch)
NR_DETOURS(DispatchIndirect)
NR_DETOURS(CopySubresourceRegion)
NR_DETOURS(CopyResource)
NR_DETOURS(ResolveSubresource)
NR_DETOURS(ClearRenderTargetView)
NR_DETOURS(ClearUnorderedAccessViewUint)
NR_DETOURS(ClearUnorderedAccessViewFloat)
NR_DETOURS(ClearDepthStencilView)
NR_DETOURS(ExecuteCommandList)
NR_DETOURS(FinishCommandList)
NR_DETOURS(Map)
NR_DETOURS(Unmap)
NR_DETOURS(UpdateSubresource)
NR_DETOURS(UpdateSubresource1)
NR_DETOURS(VSSetShader)
NR_DETOURS(PSSetShader)
NR_DETOURS(CSSetShader)
NR_DETOURS(GSSetShader)
NR_DETOURS(HSSetShader)
NR_DETOURS(DSSetShader)
NR_DETOURS(VSSetConstantBuffers)
NR_DETOURS(PSSetConstantBuffers)
NR_DETOURS(GSSetConstantBuffers)
NR_DETOURS(HSSetConstantBuffers)
NR_DETOURS(DSSetConstantBuffers)
NR_DETOURS(CSSetConstantBuffers)
NR_DETOURS(PSSetShaderResources)
NR_DETOURS(VSSetShaderResources)
NR_DETOURS(GSSetShaderResources)
NR_DETOURS(HSSetShaderResources)
NR_DETOURS(DSSetShaderResources)
NR_DETOURS(CSSetShaderResources)
NR_DETOURS(PSSetSamplers)
NR_DETOURS(VSSetSamplers)
NR_DETOURS(GSSetSamplers)
NR_DETOURS(HSSetSamplers)
NR_DETOURS(DSSetSamplers)
NR_DETOURS(CSSetSamplers)
NR_DETOURS(IASetInputLayout)
NR_DETOURS(IASetVertexBuffers)
NR_DETOURS(IASetIndexBuffer)
NR_DETOURS(IASetPrimitiveTopology)
NR_DETOURS(SetPredication)
NR_DETOURS(OMSetRenderTargets)
NR_DETOURS(OMSetRenderTargetsAndUnorderedAccessViews)
NR_DETOURS(OMSetBlendState)
NR_DETOURS(OMSetDepthStencilState)
NR_DETOURS(SOSetTargets)
NR_DETOURS(RSSetState)
NR_DETOURS(RSSetViewports)
NR_DETOURS(RSSetScissorRects)
NR_DETOURS(SetResourceMinLOD)
NR_DETOURS(CSSetUnorderedAccessViews)
NR_DETOURS(ClearState)
NR_DETOURS(CopyStructureCount)
NR_DETOURS(GenerateMips)
NR_DETOURS(CopySubresourceRegion1)
NR_DETOURS(DiscardResource)
NR_DETOURS(DiscardView)
NR_DETOURS(VSSetConstantBuffers1)
NR_DETOURS(HSSetConstantBuffers1)
NR_DETOURS(DSSetConstantBuffers1)
NR_DETOURS(GSSetConstantBuffers1)
NR_DETOURS(PSSetConstantBuffers1)
NR_DETOURS(CSSetConstantBuffers1)
NR_DETOURS(ClearView)
NR_DETOURS(DiscardView1)
#undef NR_DETOURS

#define NR_SLOT(Name) {#Name, vt::ID3D11DeviceContext::Name, false, Name##_detours, reinterpret_cast<void**>(o_##Name)}
#define NR_SLOT1(Name) {#Name, vt::ID3D11DeviceContext1::Name, true, Name##_detours, reinterpret_cast<void**>(o_##Name)}
Slot g_slots[] = {
    NR_SLOT(DrawIndexed),
    NR_SLOT(Draw),
    NR_SLOT(DrawIndexedInstanced),
    NR_SLOT(DrawInstanced),
    NR_SLOT(DrawAuto),
    NR_SLOT(DrawIndexedInstancedIndirect),
    NR_SLOT(DrawInstancedIndirect),
    NR_SLOT(Dispatch),
    NR_SLOT(DispatchIndirect),
    NR_SLOT(CopySubresourceRegion),
    NR_SLOT(CopyResource),
    NR_SLOT(ResolveSubresource),
    NR_SLOT(ClearRenderTargetView),
    NR_SLOT(ClearUnorderedAccessViewUint),
    NR_SLOT(ClearUnorderedAccessViewFloat),
    NR_SLOT(ClearDepthStencilView),
    NR_SLOT(ExecuteCommandList),
    NR_SLOT(FinishCommandList),
    NR_SLOT(Map),
    NR_SLOT(Unmap),
    NR_SLOT(UpdateSubresource),
    {"UpdateSubresource1", vt::ID3D11DeviceContext1::UpdateSubresource1, true, UpdateSubresource1_detours,
     reinterpret_cast<void**>(o_UpdateSubresource1)},
    NR_SLOT(VSSetShader),
    NR_SLOT(PSSetShader),
    NR_SLOT(CSSetShader),
    NR_SLOT(GSSetShader),
    NR_SLOT(HSSetShader),
    NR_SLOT(DSSetShader),
    NR_SLOT(VSSetConstantBuffers),
    NR_SLOT(PSSetConstantBuffers),
    NR_SLOT(GSSetConstantBuffers),
    NR_SLOT(HSSetConstantBuffers),
    NR_SLOT(DSSetConstantBuffers),
    NR_SLOT(CSSetConstantBuffers),
    NR_SLOT(PSSetShaderResources),
    NR_SLOT(VSSetShaderResources),
    NR_SLOT(GSSetShaderResources),
    NR_SLOT(HSSetShaderResources),
    NR_SLOT(DSSetShaderResources),
    NR_SLOT(CSSetShaderResources),
    NR_SLOT(PSSetSamplers),
    NR_SLOT(VSSetSamplers),
    NR_SLOT(GSSetSamplers),
    NR_SLOT(HSSetSamplers),
    NR_SLOT(DSSetSamplers),
    NR_SLOT(CSSetSamplers),
    NR_SLOT(IASetInputLayout),
    NR_SLOT(IASetVertexBuffers),
    NR_SLOT(IASetIndexBuffer),
    NR_SLOT(IASetPrimitiveTopology),
    NR_SLOT(SetPredication),
    NR_SLOT(OMSetRenderTargets),
    NR_SLOT(OMSetRenderTargetsAndUnorderedAccessViews),
    NR_SLOT(OMSetBlendState),
    NR_SLOT(OMSetDepthStencilState),
    NR_SLOT(SOSetTargets),
    NR_SLOT(RSSetState),
    NR_SLOT(RSSetViewports),
    NR_SLOT(RSSetScissorRects),
    NR_SLOT(SetResourceMinLOD),
    NR_SLOT(CSSetUnorderedAccessViews),
    NR_SLOT(ClearState),
    NR_SLOT(CopyStructureCount),
    NR_SLOT(GenerateMips),
    NR_SLOT1(CopySubresourceRegion1),
    NR_SLOT1(DiscardResource),
    NR_SLOT1(DiscardView),
    NR_SLOT1(VSSetConstantBuffers1),
    NR_SLOT1(HSSetConstantBuffers1),
    NR_SLOT1(DSSetConstantBuffers1),
    NR_SLOT1(GSSetConstantBuffers1),
    NR_SLOT1(PSSetConstantBuffers1),
    NR_SLOT1(CSSetConstantBuffers1),
    NR_SLOT1(ClearView),
    NR_SLOT1(DiscardView1),
};
#undef NR_SLOT
#undef NR_SLOT1
std::mutex g_slots_mutex;

Slot& SlotNamed(const char* name) {
  for (Slot& s : g_slots) {
    if (strcmp(s.name, name) == 0) return s;
  }
  return g_slots[0];
}

// The function at `slot` of `c`'s vtable, unhooked: the original of the body there now (or the body itself, if
// it is not hooked).
template <class F>
F Unhooked(ID3D11DeviceContext* c, const char* name) {
  const Slot& s = SlotNamed(name);
  void* fn = (*reinterpret_cast<void***>(c))[s.index];
  for (int k = 0; k < s.used; ++k) {
    if (s.targets[k] == fn && s.originals[k]) return reinterpret_cast<F>(s.originals[k]);
  }
  return reinterpret_cast<F>(fn);
}

// Hooks the function bodies `ctx`'s vtable holds now that are not hooked yet. Returns how many.
int ScanContext(ID3D11DeviceContext* ctx, const char* who) {
  if (!ctx) return 0;
  std::lock_guard lock(g_slots_mutex);
  void** vt0 = *reinterpret_cast<void***>(ctx);
  void** vt1 = nullptr;
  ID3D11DeviceContext1* c1 = nullptr;
  if (SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&c1)))) {
    vt1 = *reinterpret_cast<void***>(c1);
    c1->Release();
  }
  int added = 0;
  for (Slot& s : g_slots) {
    void** vt = s.ctx1 ? vt1 : vt0;
    if (!vt) continue;
    void* fn = vt[s.index];
    bool known = false;
    for (int k = 0; k < s.used && !known; ++k) known = s.targets[k] == fn;
    if (known) continue;
    if (s.used == kVariants) {
      if (!s.full_logged) NR_WARN("ID3D11DeviceContext::%s: more than %d function bodies; %p not hooked", s.name,
                                  kVariants, fn);
      s.full_logged = true;
      continue;
    }
    const int k = s.used;
    char name[112];
    snprintf(name, sizeof(name), "ID3D11DeviceContext::%s #%d (%s)", s.name, k, who);
    // (A body another slot hooked already keeps its hook; this slot's detour k is then never called.)
    hooks::Install(fn, s.detours[k], &s.originals[k], name);
    s.targets[k] = fn;
    s.used = k + 1;
    ++added;
  }
  return added;
}

// The function bodies a deferred context has, hooked before the game makes its first one. Disgaea 5 makes its
// ~190 deferred contexts as the title screen first draws; hooking their ~90 bodies there stopped the game's threads
// for 2.3 s with the title on screen (2026-12-18). A deferred context of the mod's own has the same bodies: it is
// made, scanned and let go at device creation, and again whenever d3d11 gives the immediate context other bodies
// (multithread protection, at the first frame), where a stop does not show.
void ScanDeferredBodies(ID3D11Device* device) {
  ID3D11DeviceContext* d = nullptr;
  {
    const ModScope mod;  // (not one of the game's: OnDeferredCreated passes it)
    if (FAILED(device->CreateDeferredContext(0, &d)) || !d) return;
  }
  const int n = ScanContext(d, "deferred, ahead of the game's");
  d->Release();
  if (n) NR_INFO("Deferred contexts: %d function bodies hooked ahead of the game's first one", n);
}

// ---- device: deferred contexts ------------------------------------------------
// A deferred context the game creates is remembered (its calls are the game's) and its functions are hooked, if any
// is not yet (ScanDeferredBodies has hooked them ahead).

double MsSince(const LARGE_INTEGER& t0) {
  LARGE_INTEGER t1, f;
  QueryPerformanceCounter(&t1);
  QueryPerformanceFrequency(&f);
  return (t1.QuadPart - t0.QuadPart) * 1000.0 / f.QuadPart;
}

void OnDeferredCreated(const char* how, UINT flags, HRESULT hr, ID3D11DeviceContext* ctx, void* ret,
                       const LARGE_INTEGER& asked) {
  const double create_ms = MsSince(asked);
  if (FAILED(hr) || !ctx) {
    NR_WARN("%s(flags 0x%X) failed: 0x%08X (from exe+0x%llX)", how, flags, static_cast<unsigned>(hr), ExeOffset(ret));
    return;
  }
  if (ModCall()) return;  // (the mod's own, e.g. the 120 FPS twins)
  const uint32_t n = AddGameDeferred(ctx);
  if (!n) return;
  if (n <= 8 || n % 64 == 0) {
    NR_INFO("%s(flags 0x%X): the game's deferred context #%u, %p, thread %lu (from exe+0x%llX)", how, flags, n,
            static_cast<void*>(ctx), GetCurrentThreadId(), ExeOffset(ret));
  }
  LARGE_INTEGER t0;
  QueryPerformanceCounter(&t0);
  {
    const hooks::Batch batch;
    if (const int added = ScanContext(ctx, "deferred")) {
      NR_INFO("The game's deferred context #%u: %d function bodies not hooked ahead, hooked now", n, added);
    }
  }
  const double hook_ms = MsSince(t0);
  fg::OnGameDeferred(ctx);
  const double mod_ms = MsSince(t0);
  // (The title screen's first frame makes all of them: anything slow here is a stall with the title on screen.)
  if (create_ms + mod_ms >= 5.0) {
    NR_INFO("The game's deferred context #%u took %.1f ms to create and the mod %.1f ms more (%.1f ms its hooks, "
            "%.1f ms its twin context)", n, create_ms, mod_ms, hook_ms, mod_ms - hook_ms);
  }
}

using CreateDeferredContext_t = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**);
CreateDeferredContext_t o_CreateDeferredContext = nullptr;
HRESULT STDMETHODCALLTYPE CreateDeferredContext_Hook(ID3D11Device* self, UINT flags, ID3D11DeviceContext** out) {
  LARGE_INTEGER asked;
  QueryPerformanceCounter(&asked);
  const HRESULT hr = o_CreateDeferredContext(self, flags, out);
  OnDeferredCreated("CreateDeferredContext", flags, hr, out ? *out : nullptr, _ReturnAddress(), asked);
  return hr;
}

// ID3D11Device1/2/3::CreateDeferredContext1/2/3 (ID3D11DeviceContext1/2/3 derive from ID3D11DeviceContext).
template <int Slot>
struct CreateDeferredN {
  using Fn = HRESULT(STDMETHODCALLTYPE*)(ID3D11Device*, UINT, ID3D11DeviceContext**);
  static inline Fn original = nullptr;
  static HRESULT STDMETHODCALLTYPE Hook(ID3D11Device* self, UINT flags, ID3D11DeviceContext** out) {
    LARGE_INTEGER asked;
    QueryPerformanceCounter(&asked);
    const HRESULT hr = original(self, flags, out);
    static constexpr const char* kName = Slot == vt::ID3D11Device1::CreateDeferredContext1   ? "CreateDeferredContext1"
                                         : Slot == vt::ID3D11Device2::CreateDeferredContext2 ? "CreateDeferredContext2"
                                                                                              : "CreateDeferredContext3";
    OnDeferredCreated(kName, flags, hr, out ? *out : nullptr, _ReturnAddress(), asked);
    return hr;
  }
};

template <class I, int Slot>
void HookCreateDeferredN(ID3D11Device* device, const char* name) {
  I* d = nullptr;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&d)))) return;
  hooks::InstallVtable(d, Slot, &CreateDeferredN<Slot>::Hook, &CreateDeferredN<Slot>::original, name);
  d->Release();
}

}  // namespace

bool InstallD3D11CreateHooks() {
  HMODULE d3d11 = GetModuleHandleW(L"d3d11.dll");
  if (!d3d11) return false;
  const hooks::Batch batch;
  void* create = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDevice"));
  void* create_sc = reinterpret_cast<void*>(GetProcAddress(d3d11, "D3D11CreateDeviceAndSwapChain"));
  const bool ok = hooks::Install(create, &D3D11CreateDevice_Hook, &o_D3D11CreateDevice, "D3D11CreateDevice") &&
                  hooks::Install(create_sc, &D3D11CreateDeviceAndSwapChain_Hook, &o_D3D11CreateDeviceAndSwapChain,
                                 "D3D11CreateDeviceAndSwapChain");
  if (ok) NR_INFO("D3D11 device creation hooks installed");
  return ok;
}

void OnDeviceCreated(ID3D11Device* device) {
  static ID3D11Device* last_logged = nullptr;
  if (device != last_logged) {
    last_logged = device;
    NR_INFO("D3D11 device %p created (feature level 0x%X, flags 0x%X)", static_cast<void*>(device),
            device->GetFeatureLevel(), device->GetCreationFlags());
  }

  // Every hook of device creation is switched on in one go (core/hooks.h: one by one they held the start for 2.6 s).
  const hooks::Batch batch;
  hitch::Init();  // (the hitch recorder: D3DCompile is timed)

  namespace v = vt::ID3D11Device;
#define NR_DEV(Name) hooks::InstallVtable(device, v::Name, &Name##_Hook, &o_##Name, "ID3D11Device::" #Name)
  NR_DEV(CreateVertexShader);
  NR_DEV(CreateHullShader);
  NR_DEV(CreateDomainShader);
  NR_DEV(CreateGeometryShader);
  NR_DEV(CreateGeometryShaderWithStreamOutput);
  NR_DEV(CreatePixelShader);
  NR_DEV(CreateComputeShader);
  NR_DEV(CreateDeferredContext);
  NR_DEV(CreateTexture2D);
  NR_DEV(CreateBuffer);
  NR_DEV(CreateInputLayout);
#undef NR_DEV
  HookCreateDeferredN<ID3D11Device1, vt::ID3D11Device1::CreateDeferredContext1>(
      device, "ID3D11Device1::CreateDeferredContext1");
  HookCreateDeferredN<ID3D11Device2, vt::ID3D11Device2::CreateDeferredContext2>(
      device, "ID3D11Device2::CreateDeferredContext2");
  HookCreateDeferredN<ID3D11Device3, vt::ID3D11Device3::CreateDeferredContext3>(
      device, "ID3D11Device3::CreateDeferredContext3");

  ID3D11DeviceContext* ctx = nullptr;
  device->GetImmediateContext(&ctx);
  if (ctx) {
    ScanContext(ctx, "immediate");
    ctx->Release();
  }
  ScanDeferredBodies(device);
  if (!g_device) SetGameDevice(device);
}

void ScanGameContexts() {
  if (!g_context) return;
  const auto protection = [] {
    ID3D11Multithread* mt = nullptr;
    BOOL on = FALSE;
    if (SUCCEEDED(g_context->QueryInterface(IID_PPV_ARGS(&mt)))) {
      on = mt->GetMultithreadProtected();
      mt->Release();
    }
    return on ? "on" : "off";
  };
  const hooks::Batch batch;
  if (const int n = ScanContext(g_context, "immediate")) {
    NR_INFO("Immediate context: %d new function bodies hooked (multithread protection %s, frame %llu)", n,
            protection(), static_cast<unsigned long long>(stats::Get().frame_index));
    if (g_device) ScanDeferredBodies(g_device);  // (the deferred contexts' bodies may have changed with them)
  }
  for (const auto& slot : g_deferred_scan) {
    ID3D11DeviceContext* d = slot.load(std::memory_order_relaxed);
    if (!d) break;
    if (const int n = ScanContext(d, "deferred")) {
      NR_INFO("Deferred context %p: %d new function bodies hooked (frame %llu)", static_cast<void*>(d), n,
              static_cast<unsigned long long>(stats::Get().frame_index));
    }
  }
}

void SetGameDevice(ID3D11Device* device) {
  ID3D11DeviceContext* ctx = nullptr;
  device->GetImmediateContext(&ctx);
  if (ctx) ctx->Release();  // weak: lives as long as the device
  if (device == g_device && ctx == g_context) return;
  g_device = device;
  g_context = ctx;
  trace::SetImmediateContext(g_context);
  fg::OnDevice(device, ctx);
  fg::InstallLimiterHook();
  sortfix::Install();  // ([Fixes] TranslucentSort: the game's sort keys for see-through triangles)
  startup::Install();  // ([Startup]: no logos, no opening movie)
  ID3D11Multithread* mt = nullptr;
  BOOL protected_mt = FALSE;
  if (ctx && SUCCEEDED(ctx->QueryInterface(IID_PPV_ARGS(&mt)))) {
    protected_mt = mt->GetMultithreadProtected();
    mt->Release();
  }
  NR_INFO("Game device %p, immediate context %p (multithread protected: %s)", static_cast<void*>(device),
          static_cast<void*>(ctx), protected_mt ? "yes" : "no");
}

ID3D11Device* GameDevice() { return g_device; }
ID3D11DeviceContext* GameContext() { return g_context; }

namespace raw {
void CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src) {
  Unhooked<CopyResource_t>(c, "CopyResource")(c, dst, src);
}
HRESULT Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
            D3D11_MAPPED_SUBRESOURCE* out) {
  return Unhooked<Map_t>(c, "Map")(c, r, sub, type, flags, out);
}
void Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
  Unhooked<Unmap_t>(c, "Unmap")(c, r, sub);
}
}  // namespace raw

}  // namespace nr::render
