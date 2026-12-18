; Pass-through export stubs. Each one tail-jumps to the matching export of the
; real system dxgi.dll; the g_real_* pointers are filled in by dxgi_proxy.cpp
; before any of these can be called (DllMain, DLL_PROCESS_ATTACH).

FWD MACRO name
    EXTERN g_real_&name:QWORD
Fwd_&name PROC
    jmp qword ptr [g_real_&name]
Fwd_&name ENDP
ENDM

.code

FWD ApplyCompatResolutionQuirking
FWD CompatString
FWD CompatValue
FWD DXGIDumpJournal
FWD PIXBeginCapture
FWD PIXEndCapture
FWD PIXGetCaptureState
FWD SetAppCompatStringPointer
FWD UpdateHMDEmulationStatus
FWD DXGID3D10CreateDevice
FWD DXGID3D10CreateLayeredDevice
FWD DXGID3D10GetLayeredDeviceSize
FWD DXGID3D10RegisterLayers
FWD DXGIDeclareAdapterRemovalSupport
FWD DXGIDisableVBlankVirtualization
FWD DXGIGetDebugInterface1
FWD DXGIReportAdapterConfiguration

END
