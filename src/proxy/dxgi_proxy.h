#pragma once

namespace nr::proxy {

// Loads System32\dxgi.dll and resolves every export we forward.
// Called from DllMain; must succeed before the game calls into us.
bool LoadRealDxgi();

}  // namespace nr::proxy
