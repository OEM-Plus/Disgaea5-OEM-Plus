#pragma once

#include <d3d11.h>

#include <atomic>
#include <cstdint>
#include <filesystem>
#include <string>

#include "core/timing_hooks.h"

// Capture of N consecutive frames (`[Debug] TraceFrames`) of everything the game
// does on its immediate context and its deferred contexts: draws, dispatches, clears, copies, Map/Unmap and
// UpdateSubresource, with shader hashes, render targets, shader inputs, pipeline
// state, input assembler bindings, constant buffer contents (by version), the
// game's call site of each call and a timestamp. The game's calls to Sleep, QPC
// and the wait functions are aggregated by call site (frame limiter search).
// One file per frame: Disgaea5-OEM-Plus\traces\frame_<time>_f<k>.tsv. Format: see
// docs/RENDERER.md, "Trace format".
namespace nr::trace {

void SetImmediateContext(ID3D11DeviceContext* context);

// Asks for the next frames to be recorded.
void Request();

// Present-time hooks, all on the thread that presents. Begin closes the frame
// in progress (and writes the files after the last one); End starts a frame;
// Returned marks when the real Present returned. Call End after our overlay.
void OnPresentBegin();
void OnPresentEnd();
void OnPresentReturned();

// True while a frame is being recorded. The hooks call the functions below only for the game's own contexts
// (immediate and deferred); they may be called from any thread.
bool Recording(ID3D11DeviceContext* context);

// True while a frame is being recorded (any thread; used by the timing hooks).
bool TimingActive();

struct DrawArgs {
  UINT count = 0;           // vertices or indices per instance
  UINT instances = 1;
  UINT start = 0;           // start vertex or start index
  INT base_vertex = 0;
  UINT start_instance = 0;
  ID3D11Buffer* indirect = nullptr;  // *Indirect calls
  UINT indirect_offset = 0;
};

void Draw(ID3D11DeviceContext* c, const char* call, const DrawArgs& args);
void Dispatch(ID3D11DeviceContext* c, const char* call, UINT x, UINT y, UINT z, ID3D11Buffer* indirect,
              UINT indirect_offset);
void Clear(ID3D11DeviceContext* c, const char* call, ID3D11View* view, const float* values);
void ClearDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags, float depth, UINT8 stencil);
void Copy(ID3D11DeviceContext* c, const char* call, ID3D11Resource* dst, UINT dst_sub, ID3D11Resource* src,
          UINT src_sub, const D3D11_BOX* box);
// After a successful Map, and before the matching Unmap reaches the driver.
void Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
         const D3D11_MAPPED_SUBRESOURCE& mapped);
void Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub);
void Update(ID3D11DeviceContext* c, const char* call, ID3D11Resource* r, UINT sub, const D3D11_BOX* box,
            const void* data, UINT copy_flags);
void ExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore);
// Around a deferred context's FinishCommandList: Before ends the list's GPU timing, the other writes the row.
void BeforeFinishCommandList(ID3D11DeviceContext* c);
void FinishCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore);

// From the timing hooks, any thread. t0/t1 are QPC ticks around the call.
void OnTimingCall(timing::Func func, void* caller, uint32_t arg, int64_t t0, int64_t t1);

// The frame limiter's state for each trace's header, once the game's limiter is found (a function that returns
// one line; null = "not found").
void SetLimiterState(std::string (*state)());

bool Busy();                                // requested or recording
std::filesystem::path LastTracePath();      // empty until the first trace is written

}  // namespace nr::trace
