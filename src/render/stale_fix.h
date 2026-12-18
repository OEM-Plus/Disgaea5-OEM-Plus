#pragma once
// [Fixes] StaleTransforms: the game's own glitch, at 60 FPS too. The holographic screens (and other glowing shapes the
// game draws one triangle at a time, all with one transform) break apart while the camera moves: now and then 1 to 3 of
// their triangles get a transform 2 to 4 ticks old, left behind on the camera's path (a diagonal cut through the
// screen while the player jumps). Each such triangle had the group's transform the tick before, so a triangle whose
// transform of the tick before was the same as an earlier triangle's of its list, but whose transform now lags that
// one's along the camera's path, gets that one's transform. docs/FIXES.md has the evidence and the rule.
// Every call: the game's own, on one of its deferred contexts (the hooks check), any thread.

#include <d3d11.h>

#include <cstdint>

namespace nr::fix {

void OnVertexShader(ID3D11DeviceContext* c, ID3D11VertexShader* s);
void OnVSConstantBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b);
void OnPSConstantBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b);
// Before the game's other draws (Draw, DrawInstanced, DrawIndexedInstanced): the watch of every draw's constants.
void BeforeDraw(ID3D11DeviceContext* c, UINT count);
void OnVertexBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b, const UINT* strides,
                     const UINT* offsets);
void OnIndexBuffer(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT format, UINT offset);
void AfterMap(ID3D11DeviceContext* c, ID3D11Resource* r, D3D11_MAP type, void* data);
void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r);
// The game's UpdateSubresource of a whole buffer (the other way it uploads constants).
void OnUpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, const void* data);
// Before the game's DrawIndexed (and before the trace and 120 FPS see it): may write the bound transform again.
void BeforeDrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base);
void OnFinishCommandList(ID3D11DeviceContext* c, BOOL restore);
void OnClearState(ID3D11DeviceContext* c);
// Once per game frame (the render thread, before the real Present): the next tick's lists start.
void OnGamePresent();

// The camera's view direction in the world, as the game's own 3D draws show it: the w row of the transform most of
// the last multi-triangle draws had (models that stand unturned in the world: the level). False until enough draws
// agree. For the see-through sort fix (src/render/sort_fix.h); any thread.
bool ViewDirection(double out[3]);

// Whether the camera's move was known (it moved, and the draws agreed on by how much) in one of the last two ticks.
bool CameraMoving();

struct Stats {
  uint64_t checked = 0;   // 3D draws with a record of the tick before
  uint64_t replaced = 0;  // transforms replaced
};
Stats GetStats();

}  // namespace nr::fix
