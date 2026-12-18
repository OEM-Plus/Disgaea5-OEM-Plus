#pragma once

// COM vtable slots we hook. Verified against the Windows SDK's C vtable structs (d3d11.h, d3d11_1.h,
// d3d11_2.h, d3d11_3.h; SDK 10.0.26100) on 2026-12-07.

namespace nr::vt {

namespace IDXGIFactory {
constexpr int CreateSwapChain = 10;
}
namespace IDXGIFactory2 {
constexpr int CreateSwapChainForHwnd = 15;
}
namespace IDXGISwapChain {
constexpr int Present = 8;
constexpr int ResizeBuffers = 13;
}
namespace IDXGISwapChain1 {
constexpr int Present1 = 22;
}

namespace ID3D11Device {
constexpr int CreateBuffer = 3;
constexpr int CreateTexture2D = 5;
constexpr int CreateShaderResourceView = 7;
constexpr int CreateUnorderedAccessView = 8;
constexpr int CreateRenderTargetView = 9;
constexpr int CreateDepthStencilView = 10;
constexpr int CreateInputLayout = 11;
constexpr int CreateVertexShader = 12;
constexpr int CreateGeometryShader = 13;
constexpr int CreateGeometryShaderWithStreamOutput = 14;
constexpr int CreatePixelShader = 15;
constexpr int CreateHullShader = 16;
constexpr int CreateDomainShader = 17;
constexpr int CreateComputeShader = 18;
constexpr int CreateSamplerState = 23;
constexpr int CreateDeferredContext = 27;
}  // namespace ID3D11Device
namespace ID3D11Device1 {
constexpr int CreateDeferredContext1 = 44;
}
namespace ID3D11Device2 {
constexpr int CreateDeferredContext2 = 51;
}
namespace ID3D11Device3 {
constexpr int CreateDeferredContext3 = 62;
}

namespace ID3D11DeviceContext {
constexpr int VSSetConstantBuffers = 7;
constexpr int PSSetShaderResources = 8;
constexpr int PSSetShader = 9;
constexpr int PSSetSamplers = 10;
constexpr int VSSetShader = 11;
constexpr int DrawIndexed = 12;
constexpr int Draw = 13;
constexpr int Map = 14;
constexpr int Unmap = 15;
constexpr int PSSetConstantBuffers = 16;
constexpr int IASetInputLayout = 17;
constexpr int IASetVertexBuffers = 18;
constexpr int IASetIndexBuffer = 19;
constexpr int DrawIndexedInstanced = 20;
constexpr int DrawInstanced = 21;
constexpr int GSSetConstantBuffers = 22;
constexpr int GSSetShader = 23;
constexpr int IASetPrimitiveTopology = 24;
constexpr int VSSetShaderResources = 25;
constexpr int VSSetSamplers = 26;
constexpr int SetPredication = 30;
constexpr int GSSetShaderResources = 31;
constexpr int GSSetSamplers = 32;
constexpr int OMSetRenderTargets = 33;
constexpr int OMSetRenderTargetsAndUnorderedAccessViews = 34;
constexpr int OMSetBlendState = 35;
constexpr int OMSetDepthStencilState = 36;
constexpr int SOSetTargets = 37;
constexpr int DrawAuto = 38;
constexpr int DrawIndexedInstancedIndirect = 39;
constexpr int DrawInstancedIndirect = 40;
constexpr int Dispatch = 41;
constexpr int DispatchIndirect = 42;
constexpr int RSSetState = 43;
constexpr int RSSetViewports = 44;
constexpr int RSSetScissorRects = 45;
constexpr int CopySubresourceRegion = 46;
constexpr int CopyResource = 47;
constexpr int UpdateSubresource = 48;
constexpr int CopyStructureCount = 49;
constexpr int ClearRenderTargetView = 50;
constexpr int ClearUnorderedAccessViewUint = 51;
constexpr int ClearUnorderedAccessViewFloat = 52;
constexpr int ClearDepthStencilView = 53;
constexpr int GenerateMips = 54;
constexpr int SetResourceMinLOD = 55;
constexpr int ResolveSubresource = 57;
constexpr int ExecuteCommandList = 58;
constexpr int HSSetShaderResources = 59;
constexpr int HSSetShader = 60;
constexpr int HSSetSamplers = 61;
constexpr int HSSetConstantBuffers = 62;
constexpr int DSSetShaderResources = 63;
constexpr int DSSetShader = 64;
constexpr int DSSetSamplers = 65;
constexpr int DSSetConstantBuffers = 66;
constexpr int CSSetShaderResources = 67;
constexpr int CSSetUnorderedAccessViews = 68;
constexpr int CSSetShader = 69;
constexpr int CSSetSamplers = 70;
constexpr int CSSetConstantBuffers = 71;
constexpr int ClearState = 110;
constexpr int FinishCommandList = 114;
}  // namespace ID3D11DeviceContext

namespace ID3D11DeviceContext1 {
constexpr int CopySubresourceRegion1 = 115;
constexpr int UpdateSubresource1 = 116;
constexpr int DiscardResource = 117;
constexpr int DiscardView = 118;
constexpr int VSSetConstantBuffers1 = 119;
constexpr int HSSetConstantBuffers1 = 120;
constexpr int DSSetConstantBuffers1 = 121;
constexpr int GSSetConstantBuffers1 = 122;
constexpr int PSSetConstantBuffers1 = 123;
constexpr int CSSetConstantBuffers1 = 124;
constexpr int ClearView = 132;
constexpr int DiscardView1 = 133;
}

}  // namespace nr::vt
