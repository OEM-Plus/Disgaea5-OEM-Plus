#pragma once

#include <d3d11_1.h>
#include <dxgi.h>

#include <atomic>
#include <cstdint>

// Native 120 FPS for Disgaea 5 (the user's method, docs/FRAMEGEN.md): the game keeps its 60 Hz tick and each tick
// gets one real in-between frame, drawn from the tick's own draws with every transform halfway between the tick
// before and this one. It is presented one refresh before the game's frame.
//
// Disgaea 5 records its scene on up to 8 worker threads with deferred contexts; the render thread then runs the
// tick's command lists, about 35 of them, each tick. A list that has not changed is kept and run again on later
// ticks, and the immediate context does nothing but run lists. So the in-between frame is the same run of lists
// with each list recorded this tick swapped for its twin: a list recorded in step on a twin deferred context, the
// same calls with the data the game wrote (constant buffers of matrices, CPU-built sprite vertices) moved halfway
// back to the tick before. At the game's Present the twin run is executed into the game's own targets (its frame is
// held aside first), presented, and the game's frame put back and presented. Lists run again unchanged, a list the
// twin could not follow, and draws with nothing to pair with are simply the game's own: never wrong, only not
// interpolated.
namespace nr::fg {

// ---- set-up ----------------------------------------------------------------------------------------------------
void OnDevice(ID3D11Device* device, ID3D11DeviceContext* immediate);
void OnVertexShader(ID3D11VertexShader* shader, const void* bytecode, size_t size);
void OnInputLayout(ID3D11InputLayout* layout, const D3D11_INPUT_ELEMENT_DESC* elements, UINT count);
void OnGameDeferred(ID3D11DeviceContext* context);  // a deferred context the game created

// True while the game's deferred-context calls are followed (set at the game's Present).
extern std::atomic<bool> g_live;
inline bool Live() { return g_live.load(std::memory_order_relaxed); }

// ---- the game's deferred contexts ---------------------------------------------------------------------------------
struct Twin;
// The twin of a game deferred context while it follows the list being recorded (null otherwise).
Twin* TwinOf(ID3D11DeviceContext* game);
ID3D11DeviceContext* TwinContext(Twin* t);
ID3D11DeviceContext1* TwinContext1(Twin* t);  // null if the device has no ID3D11DeviceContext1

// State the draw-time work needs (called after the game's call; the hook mirrors the call itself).
void NoteVertexShader(Twin* t, ID3D11VertexShader* shader);
void NoteInputLayout(Twin* t, ID3D11InputLayout* layout);
void NoteVertexBuffers(Twin* t, UINT start, UINT n, ID3D11Buffer* const* buffers, const UINT* strides,
                       const UINT* offsets);
void NoteIndexBuffer(Twin* t, ID3D11Buffer* buffer, DXGI_FORMAT format, UINT offset);
void NoteVSConstantBuffers(Twin* t, UINT start, UINT n, ID3D11Buffer* const* buffers);
// (a buffer bound from an offset is not interpolated: the transforms' places in it are not where reflection says)
void NoteVSConstantBuffers1(Twin* t, UINT start, UINT n, ID3D11Buffer* const* buffers, const UINT* first);
void NotePSShaderResources(Twin* t, UINT start, UINT n, ID3D11ShaderResourceView* const* views);
void NoteClearState(Twin* t);
// The twin's list cannot stand for the game's (an unhandled call): the game's own list is used.
void Abandon(Twin* t, const char* why);

// Work: each mirrors the call on the twin (before the game's own call is made).
void DrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base);
void Draw(ID3D11DeviceContext* c, UINT count, UINT start);
void DrawIndexedInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, INT base, UINT first);
void DrawInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, UINT first);
// Other GPU work on a followed context (copies, clears, dispatches...): written data is flushed first. The caller
// then makes the same call on TwinContext.
Twin* BeforeWork(ID3D11DeviceContext* c);
void AfterMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
              const D3D11_MAPPED_SUBRESOURCE& mapped);
void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub);
void UpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data,
                       UINT row_pitch, UINT depth_pitch);
void DeferredExecute(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore);
// Around the game's FinishCommandList on any of its deferred contexts (not only followed ones).
void BeforeFinish(ID3D11DeviceContext* c, BOOL restore);
void AfterFinish(ID3D11DeviceContext* c, BOOL restore, HRESULT hr, ID3D11CommandList* list);

// ---- the immediate context (render thread) --------------------------------------------------------------------------
// The tick's lists, clears and copies are kept to be done again for the in-between frame, in the same order.
void ImmediateExecute(ID3D11CommandList* list, BOOL restore);
void ImmediateClear(ID3D11RenderTargetView* view, const FLOAT color[4]);
void ImmediateClear(ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil);
void ImmediateClear(ID3D11UnorderedAccessView* view, const UINT values[4]);
void ImmediateClear(ID3D11UnorderedAccessView* view, const FLOAT values[4]);
void ImmediateCopy(ID3D11Resource* dst, ID3D11Resource* src);
void ImmediateCopyRegion(ID3D11Resource* dst, UINT dst_sub, UINT x, UINT y, UINT z, ID3D11Resource* src,
                         UINT src_sub, const D3D11_BOX* box);
void ImmediateResolve(ID3D11Resource* dst, UINT dst_sub, ID3D11Resource* src, UINT src_sub, DXGI_FORMAT format);
// Data written on the immediate context. Before the tick's first list it changes nothing; after it, lists already
// run would see the new data when run again, so this tick's in-between frame is the game's own frame.
void ImmediateWrite(const char* what);
// Other work (draws, dispatches...) that cannot be done again without the context's state: this tick's in-between
// frame is the game's own frame.
void ImmediateWork(const char* what);

// ---- presentation (render thread) -------------------------------------------------------------------------------------
// Inside the game's Present, before the real Present: presents the in-between frame. May set the sync interval.
void BeforeGamePresent(IDXGISwapChain* swapchain, UINT* sync_interval, UINT flags);
void AfterGamePresent(HRESULT hr);
void OnResizeBegin();
// The game's present + frame limiter (disgaea5.exe 0x1408867d0): its 60 Hz timer wait is skipped while the mod
// paces the ticks itself.
void InstallLimiterHook();
// [Startup] FastLoading: this tick's frame is not to be presented (game/startup.h decides, once a tick, in the
// game's present function; it also says whether the tick is paced).
bool SkipsPresent();
// One line for the log / overlay.
void Status(char* out, size_t size);

}  // namespace nr::fg
