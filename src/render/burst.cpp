#include "render/burst.h"

#include <windows.h>
#include <d3d11.h>
#include <wincodec.h>

#include <atomic>
#include <cstdio>
#include <filesystem>
#include <memory>
#include <string>
#include <thread>
#include <vector>

#include "core/hotkey.h"
#include "core/log.h"
#include "main.h"
#include "render/d3d11_hooks.h"
#include "render/sort_fix.h"

#pragma comment(lib, "windowscodecs.lib")

namespace nr::burst {
namespace {

std::vector<ID3D11Texture2D*> g_frames;  // staging copies, in order (the render thread only)
size_t g_taken = 0;
bool g_bgra = true;
wchar_t g_stamp[32] = L"";
std::atomic<bool> g_writing{false};

}  // namespace

bool SavePng(const std::filesystem::path& path, const uint8_t* bgra, UINT w, UINT h, UINT pitch) {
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
  return ok;
}

namespace {

struct Picture {
  UINT w = 0, h = 0;
  std::vector<uint8_t> px;
};

void Release() {
  for (ID3D11Texture2D* t : g_frames) t->Release();
  g_frames.clear();
  g_taken = 0;
}

void Begin(ID3D11Texture2D* back_buffer) {
  D3D11_TEXTURE2D_DESC d;
  back_buffer->GetDesc(&d);
  g_bgra = d.Format == DXGI_FORMAT_B8G8R8A8_UNORM || d.Format == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB;
  const bool rgba = d.Format == DXGI_FORMAT_R8G8B8A8_UNORM || d.Format == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB;
  if ((!g_bgra && !rgba) || d.SampleDesc.Count != 1) {
    NR_WARN("Frame burst: back buffer format %d x%u cannot be saved", static_cast<int>(d.Format), d.SampleDesc.Count);
    return;
  }
  int n = Settings().burst_frames;
  n = n < 2 ? 2 : n > 64 ? 64 : n;
  D3D11_TEXTURE2D_DESC sd = d;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  sd.MiscFlags = 0;
  sd.MipLevels = 1;
  sd.ArraySize = 1;
  const render::ModScope mod;
  for (int i = 0; i < n; ++i) {
    ID3D11Texture2D* t = nullptr;
    if (FAILED(render::GameDevice()->CreateTexture2D(&sd, nullptr, &t))) break;
    g_frames.push_back(t);
  }
  if (g_frames.size() < 2) {
    Release();
    NR_WARN("Frame burst: no memory for the frames");
    return;
  }
  SYSTEMTIME st;
  GetLocalTime(&st);
  swprintf(g_stamp, 32, L"%04u%02u%02u_%02u%02u%02u", st.wYear, st.wMonth, st.wDay, st.wHour, st.wMinute, st.wSecond);
  g_taken = 0;
  {  // (the game's see-through sorts of the same ticks, beside the frames)
    const std::filesystem::path dir = GetPaths().data_dir / L"burst";
    std::error_code ec;
    std::filesystem::create_directories(dir, ec);
    sortfix::BeginDump((dir / (std::wstring(g_stamp) + L"_sort.tsv")).c_str(), static_cast<int>(g_frames.size()) + 3);
  }
  NR_INFO("Frame burst: the next %zu game frames (%ux%u)", g_frames.size(), d.Width, d.Height);
}

// All frames copied: read back (the game waits), then written on a thread of their own.
void Finish() {
  auto pictures = std::make_shared<std::vector<Picture>>();
  {
    const render::ModScope mod;
    ID3D11DeviceContext* c = render::GameContext();
    for (ID3D11Texture2D* t : g_frames) {
      D3D11_TEXTURE2D_DESC d;
      t->GetDesc(&d);
      D3D11_MAPPED_SUBRESOURCE m{};
      if (FAILED(c->Map(t, 0, D3D11_MAP_READ, 0, &m))) continue;
      Picture p;
      p.w = d.Width, p.h = d.Height;
      p.px.resize(size_t(d.Width) * d.Height * 4);
      for (UINT y = 0; y < d.Height; ++y) {
        const uint8_t* src = static_cast<const uint8_t*>(m.pData) + size_t(y) * m.RowPitch;
        uint8_t* dst = p.px.data() + size_t(y) * d.Width * 4;
        if (g_bgra) {
          memcpy(dst, src, size_t(d.Width) * 4);
        } else {
          for (UINT x = 0; x < d.Width; ++x) dst[4 * x] = src[4 * x + 2], dst[4 * x + 1] = src[4 * x + 1], dst[4 * x + 2] = src[4 * x];
        }
        for (UINT x = 0; x < d.Width; ++x) dst[4 * x + 3] = 255;
      }
      c->Unmap(t, 0);
      pictures->push_back(std::move(p));
    }
  }
  Release();
  const std::filesystem::path dir = GetPaths().data_dir / L"burst";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const std::wstring stamp = g_stamp;
  g_writing.store(true);
  std::thread([pictures, dir, stamp] {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    size_t saved = 0;
    for (size_t i = 0; i < pictures->size(); ++i) {
      wchar_t name[64];
      swprintf(name, 64, L"%s_%02zu.png", stamp.c_str(), i + 1);
      const Picture& p = (*pictures)[i];
      if (SavePng(dir / name, p.px.data(), p.w, p.h, p.w * 4)) ++saved;
    }
    if (SUCCEEDED(co)) CoUninitialize();
    NR_INFO("Frame burst: %zu frames written to %s\\%s_NN.png", saved, log::Narrow(dir.wstring()).c_str(),
            log::Narrow(stamp).c_str());
    g_writing.store(false);
  }).detach();
}

}  // namespace

void OnGamePresent(IDXGISwapChain* sc) {
  static bool down = false;
  static int frame = 0;
  bool pressed = HotkeyPressed(Settings().hk_frame_burst, down);
  if (Settings().burst_at_frame > 0 && ++frame == Settings().burst_at_frame) pressed = true;
  if (g_frames.empty()) {
    if (!pressed) return;
    if (g_writing.load()) {
      NR_INFO("Frame burst: the last one is still being written");
      return;
    }
    ID3D11Texture2D* bb = nullptr;
    if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
    Begin(bb);
    bb->Release();
    return;  // (the frame of the key press itself is not one of them)
  }
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
  D3D11_TEXTURE2D_DESC a, b;
  bb->GetDesc(&a);
  g_frames[g_taken]->GetDesc(&b);
  if (a.Width != b.Width || a.Height != b.Height || a.Format != b.Format) {  // (resized in between)
    bb->Release();
    Release();
    NR_WARN("Frame burst: the back buffer changed; dropped");
    return;
  }
  {
    const render::ModScope mod;
    render::GameContext()->CopyResource(g_frames[g_taken], bb);
  }
  bb->Release();
  if (++g_taken == g_frames.size()) Finish();
}

}  // namespace nr::burst
