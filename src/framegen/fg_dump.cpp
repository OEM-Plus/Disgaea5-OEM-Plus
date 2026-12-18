// Pictures of the 120 FPS frames, for checking the in-between frame by eye: the game's frame of a tick, the
// in-between frame shown after it and the game's next frame, saved as PNG files to Disgaea5-Reforged\framegen\
// (hotkey [Hotkeys] FrameGenDump, or [FrameGen] DumpAtTick=N). The game stalls for a moment while they are written.

#include <wincodec.h>

#include <cstdio>
#include <filesystem>
#include <string>
#include <vector>

#include "core/log.h"
#include "framegen/fg_internal.h"
#include "main.h"
#include "render/d3d11_hooks.h"

#pragma comment(lib, "windowscodecs.lib")

namespace nr::fg {
namespace {

int g_stage = 0;  // 0 none, 3 the next tick starts the draw log, 1 the next tick saves its game frame, 2 the next
                  // tick saves its in-between and game frames
wchar_t g_stamp[32] = L"";

bool SavePng(const std::filesystem::path& path, const uint8_t* bgra, UINT w, UINT h, UINT pitch) {
  const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
  IWICImagingFactory* f = nullptr;
  IWICStream* s = nullptr;
  IWICBitmapEncoder* e = nullptr;
  IWICBitmapFrameEncode* fr = nullptr;
  IPropertyBag2* props = nullptr;
  bool ok = SUCCEEDED(CoCreateInstance(CLSID_WICImagingFactory, nullptr, CLSCTX_INPROC_SERVER, IID_PPV_ARGS(&f))) &&
            SUCCEEDED(f->CreateStream(&s)) && SUCCEEDED(s->InitializeFromFilename(path.c_str(), GENERIC_WRITE)) &&
            SUCCEEDED(f->CreateEncoder(GUID_ContainerFormatPng, nullptr, &e)) &&
            SUCCEEDED(e->Initialize(s, WICBitmapEncoderNoCache)) && SUCCEEDED(e->CreateNewFrame(&fr, &props)) &&
            SUCCEEDED(fr->Initialize(props)) && SUCCEEDED(fr->SetSize(w, h));
  WICPixelFormatGUID fmt = GUID_WICPixelFormat32bppBGRA;
  ok = ok && SUCCEEDED(fr->SetPixelFormat(&fmt)) && fmt == GUID_WICPixelFormat32bppBGRA &&
       SUCCEEDED(fr->WritePixels(h, pitch, pitch * h, const_cast<BYTE*>(bgra))) && SUCCEEDED(fr->Commit()) &&
       SUCCEEDED(e->Commit());
  if (props) props->Release();
  if (fr) fr->Release();
  if (e) e->Release();
  if (s) s->Release();
  if (f) f->Release();
  if (SUCCEEDED(co)) CoUninitialize();
  return ok;
}

std::filesystem::path DumpFile(const wchar_t* name) {
  const std::filesystem::path dir = GetPaths().data_dir / L"framegen";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  return dir / (std::wstring(g_stamp) + name);
}

void Save(ID3D11Texture2D* tex, const wchar_t* name) {
  D3D11_TEXTURE2D_DESC d;
  tex->GetDesc(&d);
  const bool bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  if ((!bgra && !rgba) || d.SampleDesc.Count != 1) {
    NR_WARN("120 FPS dump: back buffer format %d x%u not saved", static_cast<int>(d.Format), d.SampleDesc.Count);
    return;
  }
  D3D11_TEXTURE2D_DESC sd = d;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  sd.MiscFlags = 0;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  ID3D11Texture2D* staging = nullptr;
  if (FAILED(g.device->CreateTexture2D(&sd, nullptr, &staging))) return;
  const render::ModScope mod;
  g.imm->CopySubresourceRegion(staging, 0, 0, 0, 0, tex, 0, nullptr);
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(g.imm->Map(staging, 0, D3D11_MAP_READ, 0, &m))) {
    std::vector<uint8_t> px(size_t(d.Width) * d.Height * 4);
    for (UINT y = 0; y < d.Height; ++y) {
      const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
      uint8_t* dst = px.data() + size_t(y) * d.Width * 4;
      for (UINT x = 0; x < d.Width; ++x) {
        dst[4 * x + 0] = src[4 * x + (bgra ? 0 : 2)];
        dst[4 * x + 1] = src[4 * x + 1];
        dst[4 * x + 2] = src[4 * x + (bgra ? 2 : 0)];
        dst[4 * x + 3] = 255;
      }
    }
    g.imm->Unmap(staging, 0);
    const std::filesystem::path dir = GetPaths().data_dir / L"framegen";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    const std::filesystem::path file = dir / (std::wstring(g_stamp) + name);
    if (SavePng(file, px.data(), d.Width, d.Height, d.Width * 4)) {
      NR_INFO("120 FPS dump: %s", log::Narrow(file.wstring()).c_str());
    } else {
      NR_WARN("120 FPS dump: could not write %s", log::Narrow(file.wstring()).c_str());
    }
  }
  staging->Release();
}

}  // namespace

void RequestDump() {
  if (g_stage) return;
  SYSTEMTIME t;
  GetLocalTime(&t);
  swprintf(g_stamp, 32, L"%04u%02u%02u_%02u%02u%02u_", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
  g_stage = 3;
}

void DumpGameFrame(ID3D11Texture2D* hold, bool tick_has_between) {
  if (g_stage == 3) {
    DrawLogBegin();
    g_stage = 1;
  } else if (g_stage == 1) {
    Save(hold, L"1_game.png");
    SpriteLogBegin(DumpFile(L"1_sprites.tsv").wstring());
    g_stage = 2;
  } else if (g_stage == 2) {
    if (!tick_has_between) NR_INFO("120 FPS dump: this tick showed its own frame twice (no in-between frame)");
    Save(hold, L"3_game.png");
    DrawLogEnd(DumpFile(L"3_draws.tsv").wstring(), DumpFile(L"3_lists.tsv").wstring());
    SpriteLogEnd(DumpFile(L"3_sprites.tsv").wstring());
    g_stage = 0;
  }
}

void DumpBetween(ID3D11Texture2D* back_buffer) {
  if (g_stage == 2) Save(back_buffer, L"2_between.png");
}

}  // namespace nr::fg
