#pragma once

#include <d3d11.h>

namespace nr::render {

// Hooks d3d11!D3D11CreateDevice and D3D11CreateDeviceAndSwapChain.
// Returns false if d3d11.dll is not loaded yet.
bool InstallD3D11CreateHooks();

// Installs the device (shader creation) and immediate-context hooks.
void OnDeviceCreated(ID3D11Device* device);

// Hooks the function bodies the game's contexts' vtables hold now that are not hooked yet (d3d11 rewrites a
// context's vtable entries when multithread protection is switched). Called at every Present; cheap when nothing
// changed.
void ScanGameContexts();

// The device/context that own the game's swap chain (weak pointers).
void SetGameDevice(ID3D11Device* device);
ID3D11Device* GameDevice();
ID3D11DeviceContext* GameContext();

// The mod's own D3D calls on this thread (the overlay, a module's passes) are not the game's: the hooks pass them
// through without counting, tracing or handing them to a module. Every module wraps its own work on the game's
// context in a ModScope. (Automata's 120 FPS code calls this fg::InternalScope; a port maps it onto this one.)
inline thread_local int t_mod_calls = 0;
inline bool ModCall() { return t_mod_calls != 0; }
struct ModScope {
  ModScope() { ++t_mod_calls; }
  ~ModScope() { --t_mod_calls; }
  ModScope(const ModScope&) = delete;
  ModScope& operator=(const ModScope&) = delete;
};

// The original (unhooked) context methods, for our own calls that must not be
// seen by the trace. Valid once the context hooks are installed.
namespace raw {
void CopyResource(ID3D11DeviceContext* c, ID3D11Resource* dst, ID3D11Resource* src);
HRESULT Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
            D3D11_MAPPED_SUBRESOURCE* out);
void Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub);
}  // namespace raw

}  // namespace nr::render
