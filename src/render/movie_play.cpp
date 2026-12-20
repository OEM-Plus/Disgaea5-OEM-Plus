// movie_play.cpp - the game's movies, drawn into the game's own swap chain.
//
// The game plays its movies (Data\Movie\dis5_<language>.wmv, at start) into its window: with DirectShow (a filter
// graph whose video window it makes a child of its own window; the run of 2026-12-16 21:40, MovieType=1) or with Media
// Foundation (a media session and its EVR). With Windows' "optimizations for windowed games" on, Windows turns the
// game's blt-model swap chain into a flip-model one, and that swap chain's frames cover the window: the movie's
// picture never shows (sound only, a black screen).
//
// The game keeps playing the movie as before (its graph or session, clock, sound, video window and skipping are left
// alone). The mod reads the same file with a source reader on a thread of its own and, while the game's movie plays,
// draws the frame due at its position into the swap chain's back buffer (letterboxed): over the game's own frame when
// the game presents, and presented by the mod on a tick the game does not present. The 120 FPS in-between frame
// repeats it (no replay while a movie plays).
#include "render/movie_play.h"

#include <windows.h>
#include <d3d11_1.h>
#include <dxgi.h>
#include <mfapi.h>
#include <mferror.h>
#include <mfidl.h>
#include <mfreadwrite.h>
#include <dshow.h>

#include <intrin.h>

#include <algorithm>
#include <atomic>
#include <cstdlib>
#include <condition_variable>
#include <deque>
#include <mutex>
#include <string>
#include <thread>
#include <vector>

#include "core/hooks.h"
#include "core/log.h"
#include "render/d3d11_hooks.h"

namespace nr::movie {
namespace {

template <class T>
void SafeRelease(T*& p) {
  if (p) p->Release();
  p = nullptr;
}

// ---- what the game plays ----------------------------------------------------------------------------------------
using MFCreateFile_t = HRESULT(WINAPI*)(MF_FILE_ACCESSMODE, MF_FILE_OPENMODE, MF_FILE_FLAGS, LPCWSTR, IMFByteStream**);
using MFCreateMediaSession_t = HRESULT(WINAPI*)(IMFAttributes*, IMFMediaSession**);
MFCreateFile_t o_MFCreateFile = nullptr;
MFCreateMediaSession_t o_MFCreateMediaSession = nullptr;

std::mutex g_mu;                       // g_url, g_session
std::wstring g_url;                    // the last video file the game opened
IMFMediaSession* g_session = nullptr;  // the last media session it made (a reference held)
std::atomic<uint32_t> g_presents{0};
IDXGISwapChain* g_sc = nullptr;        // the game's (weak; render thread)

bool IsVideo(LPCWSTR url) {
  const size_t n = wcslen(url);
  return n > 4 && (_wcsicmp(url + n - 4, L".wmv") == 0 || _wcsicmp(url + n - 4, L".mp4") == 0);
}

HRESULT WINAPI MFCreateFile_Hook(MF_FILE_ACCESSMODE access, MF_FILE_OPENMODE open, MF_FILE_FLAGS flags, LPCWSTR url,
                                 IMFByteStream** stream) {
  if (url && IsVideo(url)) {
    NR_INFO("Movie: the game opens %ls", url);
    const std::lock_guard lock(g_mu);
    g_url = url;
  }
  return o_MFCreateFile(access, open, flags, url, stream);
}

HRESULT WINAPI MFCreateMediaSession_Hook(IMFAttributes* config, IMFMediaSession** session) {
  const HRESULT hr = o_MFCreateMediaSession(config, session);
  if (SUCCEEDED(hr) && session && *session) {
    NR_INFO("Movie: the game made a media session");
    const std::lock_guard lock(g_mu);
    SafeRelease(g_session);
    g_session = *session;
    g_session->AddRef();
  }
  return hr;
}

// The game loads Media Foundation itself (LoadLibrary + GetProcAddress, disgaea5.exe 0x140895958) and makes the
// opening movie's session during its start, before the device exists: the two functions are handed to it wrapped
// when it asks for them (only the game's own requests).
using GetProcAddress_t = FARPROC(WINAPI*)(HMODULE, LPCSTR);
GetProcAddress_t o_GetProcAddress = nullptr;
uintptr_t g_exe_lo = 0, g_exe_hi = 0;

FARPROC WINAPI GetProcAddress_Hook(HMODULE module, LPCSTR name) {
  FARPROC f = o_GetProcAddress(module, name);
  const uintptr_t from = reinterpret_cast<uintptr_t>(_ReturnAddress());
  if (!f || reinterpret_cast<uintptr_t>(name) <= 0xFFFF || from < g_exe_lo || from >= g_exe_hi) return f;
  if (strcmp(name, "MFCreateFile") == 0) {
    o_MFCreateFile = reinterpret_cast<MFCreateFile_t>(f);
    return reinterpret_cast<FARPROC>(&MFCreateFile_Hook);
  }
  if (strcmp(name, "MFCreateMediaSession") == 0) {
    o_MFCreateMediaSession = reinterpret_cast<MFCreateMediaSession_t>(f);
    return reinterpret_cast<FARPROC>(&MFCreateMediaSession_Hook);
  }
  return f;
}

// ---- DirectShow: the game's filter graph (disgaea5.exe 0x14075fcc0 makes it, 0x14075f548 plays: RenderFile, the
// video window a child of the game's, IMediaControl::Run; 0x14075f0e5 ends it: it releases its IMediaControl first,
// then the rest, and never calls Stop) -------------------------------------------------------------------------------
using CoCreateInstance_t = HRESULT(WINAPI*)(REFCLSID, LPUNKNOWN, DWORD, REFIID, LPVOID*);
using RenderFile_t = HRESULT(STDMETHODCALLTYPE*)(IGraphBuilder*, LPCWSTR, LPCWSTR);
using Run_t = HRESULT(STDMETHODCALLTYPE*)(IMediaControl*);
using Release_t = ULONG(STDMETHODCALLTYPE*)(IMediaControl*);
CoCreateInstance_t o_CoCreateInstance = nullptr;
RenderFile_t o_RenderFile = nullptr;
Run_t o_Run = nullptr;
Release_t o_ControlRelease = nullptr;

// Under g_mu. The game's IMediaControl (weak: the game's own reference, which it gives up in ControlRelease_Hook)
// and the same graph's IMediaSeeking (a reference held until then: the mod's reference keeps nothing alive the game
// has let go, as the game releases its graph after its IMediaControl).
IMediaControl* g_ds_control = nullptr;
IMediaSeeking* g_ds_seeking = nullptr;
std::wstring g_ds_url;

bool FromExe(const void* ret) {
  const auto at = reinterpret_cast<uintptr_t>(ret);
  return at >= g_exe_lo && at < g_exe_hi;
}

HRESULT STDMETHODCALLTYPE RenderFile_Hook(IGraphBuilder* graph, LPCWSTR file, LPCWSTR playlist) {
  if (file && IsVideo(file) && FromExe(_ReturnAddress())) {
    wchar_t full[MAX_PATH];
    const DWORD n = GetFullPathNameW(file, MAX_PATH, full, nullptr);
    NR_INFO("Movie: the game opens %ls (DirectShow)", file);
    const std::lock_guard lock(g_mu);
    g_ds_url = n && n < MAX_PATH ? full : file;
  }
  return o_RenderFile(graph, file, playlist);
}

HRESULT STDMETHODCALLTYPE Run_Hook(IMediaControl* control) {
  const HRESULT hr = o_Run(control);
  if (SUCCEEDED(hr) && FromExe(_ReturnAddress())) {
    IMediaSeeking* seeking = nullptr;
    if (SUCCEEDED(control->QueryInterface(IID_PPV_ARGS(&seeking)))) {
      IMediaSeeking* old = nullptr;
      {
        const std::lock_guard lock(g_mu);
        old = g_ds_seeking;
        g_ds_control = control;
        g_ds_seeking = seeking;
      }
      SafeRelease(old);
      NR_INFO("Movie: the game runs its DirectShow graph");
    }
  }
  return hr;
}

ULONG STDMETHODCALLTYPE ControlRelease_Hook(IMediaControl* control) {
  if (FromExe(_ReturnAddress())) {
    IMediaSeeking* drop = nullptr;
    {
      const std::lock_guard lock(g_mu);
      if (control == g_ds_control) {
        g_ds_control = nullptr;
        drop = g_ds_seeking;
        g_ds_seeking = nullptr;
      }
    }
    if (drop) {
      drop->Release();
      NR_INFO("Movie: the game let its DirectShow graph go");
    }
  }
  return o_ControlRelease(control);
}

// The first filter graph the game makes: its RenderFile, Run and its IMediaControl's Release are wrapped (the
// functions are quartz.dll's, the same for every graph; only the game's own calls count).
void WatchGraph(IUnknown* graph) {
  static std::once_flag once;
  std::call_once(once, [graph] {
    const hooks::Batch batch;
    IGraphBuilder* builder = nullptr;
    IMediaControl* control = nullptr;
    bool ok = SUCCEEDED(graph->QueryInterface(IID_PPV_ARGS(&builder))) &&
              SUCCEEDED(graph->QueryInterface(IID_PPV_ARGS(&control)));
    ok = ok && hooks::InstallVtable(builder, 13, &RenderFile_Hook, &o_RenderFile, "IGraphBuilder::RenderFile");
    ok = ok && hooks::InstallVtable(control, 7, &Run_Hook, &o_Run, "IMediaControl::Run");
    ok = ok && hooks::InstallVtable(control, 2, &ControlRelease_Hook, &o_ControlRelease, "IMediaControl::Release");
    SafeRelease(builder);
    SafeRelease(control);
    if (ok) NR_INFO("Movie: the game made a DirectShow filter graph (watched)");
    else NR_WARN("Movie: the game's DirectShow filter graph could not be watched: its movies stay black");
  });
}

HRESULT WINAPI CoCreateInstance_Hook(REFCLSID clsid, LPUNKNOWN outer, DWORD context, REFIID iid, LPVOID* out) {
  const HRESULT hr = o_CoCreateInstance(clsid, outer, context, iid, out);
  if (SUCCEEDED(hr) && out && *out && !outer && IsEqualCLSID(clsid, CLSID_FilterGraph)) {
    WatchGraph(static_cast<IUnknown*>(*out));
  }
  return hr;
}

// The DirectShow movie's position (100 ns), if the game's graph is running or paused.
bool DsClock(LONGLONG* now, std::wstring* url) {
  const std::lock_guard lock(g_mu);
  if (!g_ds_control || !g_ds_seeking) return false;
  OAFilterState st = State_Stopped;
  if (FAILED(g_ds_control->GetState(0, &st)) || st == State_Stopped) return false;  // (in transition: where it goes)
  if (FAILED(g_ds_seeking->GetCurrentPosition(now))) return false;
  *url = g_ds_url;
  return true;
}

// ---- the decoder: the file's video frames, as 32-bit BGRX, on a thread of its own ----------------------------------
struct Frame {
  LONGLONG time = 0;  // 100 ns, the movie's own timeline (the session clock's)
  std::vector<uint8_t> px;
};

class Decoder {
 public:
  void Start(const std::wstring& url) {
    stop_ = false;
    ended_ = false;
    width_ = height_ = 0;
    thread_ = std::thread([this, url] { Run(url); });
  }
  void Stop() {
    {
      const std::lock_guard lock(mu_);
      stop_ = true;
    }
    cv_.notify_all();
    if (thread_.joinable()) thread_.join();
    queue_.clear();
  }
  bool Running() const { return thread_.joinable(); }
  // The newest frame due at `now` (moved into `out`); false if none came due since the last.
  bool Take(LONGLONG now, Frame* out, UINT* w, UINT* h) {
    bool got = false;
    {
      const std::lock_guard lock(mu_);
      while (!queue_.empty() && queue_.front().time <= now) {
        std::swap(*out, queue_.front());
        queue_.pop_front();
        got = true;
      }
      *w = width_;
      *h = height_;
    }
    if (got) cv_.notify_all();
    return got;
  }

 private:
  void Run(const std::wstring& url) {
    const HRESULT co = CoInitializeEx(nullptr, COINIT_MULTITHREADED);
    MFStartup(MF_VERSION, MFSTARTUP_LITE);
    IMFAttributes* attr = nullptr;
    IMFSourceReader* reader = nullptr;
    IMFMediaType* type = nullptr;
    HRESULT hr = MFCreateAttributes(&attr, 1);
    if (SUCCEEDED(hr)) hr = attr->SetUINT32(MF_SOURCE_READER_ENABLE_VIDEO_PROCESSING, TRUE);
    if (SUCCEEDED(hr)) hr = MFCreateSourceReaderFromURL(url.c_str(), attr, &reader);
    if (SUCCEEDED(hr)) {
      reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_ALL_STREAMS), FALSE);
      hr = reader->SetStreamSelection(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), TRUE);
    }
    if (SUCCEEDED(hr)) hr = MFCreateMediaType(&type);
    if (SUCCEEDED(hr)) {
      type->SetGUID(MF_MT_MAJOR_TYPE, MFMediaType_Video);
      type->SetGUID(MF_MT_SUBTYPE, MFVideoFormat_RGB32);
      hr = reader->SetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), nullptr, type);
    }
    LONG stride = 0;
    if (SUCCEEDED(hr)) hr = ReadType(reader, &stride);
    if (FAILED(hr)) {
      NR_WARN("Movie: the mod cannot read %ls (0x%08X): the movie stays black", url.c_str(), static_cast<unsigned>(hr));
    } else {
      NR_INFO("Movie: drawing %ls (%ux%u) into the game's swap chain", url.c_str(), width_, height_);
    }
    while (SUCCEEDED(hr)) {
      {
        std::unique_lock lock(mu_);
        cv_.wait(lock, [this] { return stop_ || queue_.size() < kQueue; });
        if (stop_) break;
      }
      DWORD index = 0, flags = 0;
      LONGLONG time = 0;
      IMFSample* sample = nullptr;
      hr = reader->ReadSample(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), 0, &index, &flags, &time,
                              &sample);
      if (FAILED(hr) || (flags & MF_SOURCE_READERF_ENDOFSTREAM)) {
        SafeRelease(sample);
        break;
      }
      if (flags & MF_SOURCE_READERF_CURRENTMEDIATYPECHANGED) {
        if (FAILED(ReadType(reader, &stride))) {
          SafeRelease(sample);
          break;
        }
      }
      if (!sample) continue;
      Frame f;
      f.time = time;
      if (Copy(sample, stride, &f.px)) {
        const std::lock_guard lock(mu_);
        queue_.push_back(std::move(f));
      }
      sample->Release();
    }
    SafeRelease(type);
    SafeRelease(reader);
    SafeRelease(attr);
    ended_ = true;
    MFShutdown();
    if (SUCCEEDED(co)) CoUninitialize();
  }

  HRESULT ReadType(IMFSourceReader* reader, LONG* stride) {
    IMFMediaType* cur = nullptr;
    HRESULT hr = reader->GetCurrentMediaType(static_cast<DWORD>(MF_SOURCE_READER_FIRST_VIDEO_STREAM), &cur);
    UINT32 w = 0, h = 0;
    if (SUCCEEDED(hr)) hr = MFGetAttributeSize(cur, MF_MT_FRAME_SIZE, &w, &h);
    if (SUCCEEDED(hr) && (w == 0 || h == 0 || w > 8192 || h > 8192)) hr = E_FAIL;
    if (SUCCEEDED(hr)) {
      UINT32 s = 0;
      *stride = SUCCEEDED(cur->GetUINT32(MF_MT_DEFAULT_STRIDE, &s)) ? static_cast<LONG>(static_cast<INT32>(s))
                                                                      : static_cast<LONG>(w * 4);
      const std::lock_guard lock(mu_);
      width_ = w;
      height_ = h;
    }
    SafeRelease(cur);
    return hr;
  }

  // The sample's picture, top row first, rows of width * 4 bytes.
  bool Copy(IMFSample* sample, LONG stride, std::vector<uint8_t>* px) {
    UINT w, h;
    {
      const std::lock_guard lock(mu_);
      w = width_;
      h = height_;
    }
    IMFMediaBuffer* buf = nullptr;
    if (FAILED(sample->ConvertToContiguousBuffer(&buf))) return false;
    px->resize(static_cast<size_t>(w) * h * 4);
    bool ok = false;
    BYTE* p = nullptr;
    LONG pitch = 0;
    IMF2DBuffer* b2 = nullptr;
    if (SUCCEEDED(buf->QueryInterface(IID_PPV_ARGS(&b2))) && SUCCEEDED(b2->Lock2D(&p, &pitch))) {
      ok = true;  // (p: the top row; pitch negative for a picture stored bottom-up)
    } else {
      DWORD max = 0, len = 0;
      if (SUCCEEDED(buf->Lock(&p, &max, &len)) && len >= static_cast<DWORD>(std::abs(stride)) * h) {
        pitch = stride;
        if (stride < 0) p += static_cast<size_t>(-stride) * (h - 1);
        ok = true;
      }
    }
    if (ok) {
      for (UINT y = 0; y < h; ++y) memcpy(px->data() + static_cast<size_t>(y) * w * 4, p + static_cast<ptrdiff_t>(y) * pitch, w * 4);
    }
    if (b2) {
      if (ok) b2->Unlock2D();
      b2->Release();
    } else if (ok) {
      buf->Unlock();
    }
    buf->Release();
    return ok;
  }

  static constexpr size_t kQueue = 4;
  std::thread thread_;
  std::mutex mu_;
  std::condition_variable cv_;
  std::deque<Frame> queue_;
  bool stop_ = false;
  std::atomic<bool> ended_{false};
  UINT width_ = 0, height_ = 0;
};

// ---- drawing it (render thread) -----------------------------------------------------------------------------------
const char kShader[] = R"(
Texture2D t : register(t0);
SamplerState s : register(s0);
struct V { float4 p : SV_Position; float2 uv : TEXCOORD; };
V vs(uint id : SV_VertexID) {
  V o;
  o.uv = float2((id << 1) & 2, id & 2);
  o.p = float4(o.uv * float2(2, -2) + float2(-1, 1), 0, 1);
  return o;
}
float4 ps(V i) : SV_Target { return float4(t.Sample(s, i.uv).rgb, 1); }
float4 ps_linear(V i) : SV_Target {  // into an sRGB target: the picture's values are sRGB already
  const float3 c = t.Sample(s, i.uv).rgb;
  return float4(c <= 0.04045 ? c / 12.92 : pow((c + 0.055) / 1.055, 2.4), 1);
}
)";

struct Gpu {
  ID3D11Device1* dev = nullptr;
  ID3D11DeviceContext1* ctx = nullptr;
  ID3DDeviceContextState* state = nullptr;
  ID3D11VertexShader* vs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  ID3D11PixelShader* ps_linear = nullptr;
  ID3D11SamplerState* sampler = nullptr;
  ID3D11Texture2D* tex = nullptr;
  ID3D11ShaderResourceView* srv = nullptr;
  UINT tw = 0, th = 0;
  bool failed = false;
} g_gpu;

using D3DCompile_t = HRESULT(WINAPI*)(LPCVOID, SIZE_T, LPCSTR, const void*, void*, LPCSTR, LPCSTR, UINT, UINT, ID3DBlob**,
                                      ID3DBlob**);

bool MakeGpu(IDXGISwapChain* sc) {
  if (g_gpu.dev) return true;
  if (g_gpu.failed) return false;
  g_gpu.failed = true;  // (until everything is made)
  if (FAILED(sc->GetDevice(IID_PPV_ARGS(&g_gpu.dev)))) return false;
  ID3D11DeviceContext1* ctx = nullptr;
  g_gpu.dev->GetImmediateContext1(&ctx);
  g_gpu.ctx = ctx;
  const D3D_FEATURE_LEVEL level = g_gpu.dev->GetFeatureLevel();
  if (!ctx || FAILED(g_gpu.dev->CreateDeviceContextState(0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1),
                                                         nullptr, &g_gpu.state))) {
    return false;
  }
  HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  auto compile = compiler ? reinterpret_cast<D3DCompile_t>(GetProcAddress(compiler, "D3DCompile")) : nullptr;
  if (!compile) return false;
  auto build = [&](const char* entry, const char* target, ID3DBlob** code) {
    ID3DBlob* errors = nullptr;
    const HRESULT hr = compile(kShader, sizeof(kShader) - 1, "movie", nullptr, nullptr, entry, target, 0, 0, code, &errors);
    if (errors) {
      if (FAILED(hr)) NR_WARN("Movie: shader %s: %s", entry, static_cast<const char*>(errors->GetBufferPointer()));
      errors->Release();
    }
    return SUCCEEDED(hr);
  };
  ID3DBlob *vs = nullptr, *ps = nullptr, *psl = nullptr;
  bool ok = build("vs", "vs_4_0", &vs) && build("ps", "ps_4_0", &ps) && build("ps_linear", "ps_4_0", &psl);
  ok = ok && SUCCEEDED(g_gpu.dev->CreateVertexShader(vs->GetBufferPointer(), vs->GetBufferSize(), nullptr, &g_gpu.vs));
  ok = ok && SUCCEEDED(g_gpu.dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &g_gpu.ps));
  ok = ok && SUCCEEDED(g_gpu.dev->CreatePixelShader(psl->GetBufferPointer(), psl->GetBufferSize(), nullptr, &g_gpu.ps_linear));
  SafeRelease(vs);
  SafeRelease(ps);
  SafeRelease(psl);
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  sd.MaxLOD = D3D11_FLOAT32_MAX;
  ok = ok && SUCCEEDED(g_gpu.dev->CreateSamplerState(&sd, &g_gpu.sampler));
  if (!ok) {
    NR_WARN("Movie: could not make what drawing the movie needs: it stays black");
    return false;
  }
  g_gpu.failed = false;
  return true;
}

bool Upload(const Frame& f, UINT w, UINT h) {
  if (f.px.size() != static_cast<size_t>(w) * h * 4) return false;
  if (g_gpu.tw != w || g_gpu.th != h) {
    SafeRelease(g_gpu.srv);
    SafeRelease(g_gpu.tex);
    D3D11_TEXTURE2D_DESC td = {};
    td.Width = w;
    td.Height = h;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = DXGI_FORMAT_B8G8R8X8_UNORM;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    if (FAILED(g_gpu.dev->CreateTexture2D(&td, nullptr, &g_gpu.tex)) ||
        FAILED(g_gpu.dev->CreateShaderResourceView(g_gpu.tex, nullptr, &g_gpu.srv))) {
      SafeRelease(g_gpu.tex);
      g_gpu.tw = g_gpu.th = 0;
      return false;
    }
    g_gpu.tw = w;
    g_gpu.th = h;
  }
  g_gpu.ctx->UpdateSubresource(g_gpu.tex, 0, nullptr, f.px.data(), w * 4, 0);
  return true;
}

bool IsSrgb(DXGI_FORMAT f) {
  return f == DXGI_FORMAT_R8G8B8A8_UNORM_SRGB || f == DXGI_FORMAT_B8G8R8A8_UNORM_SRGB ||
         f == DXGI_FORMAT_B8G8R8X8_UNORM_SRGB;
}

// The back buffer: black, with the movie's frame (if one came yet) letterboxed in it.
void Draw(IDXGISwapChain* sc, bool picture) {
  const render::ModScope mod;
  ID3D11Texture2D* bb = nullptr;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&bb))) || !bb) return;
  D3D11_TEXTURE2D_DESC bd;
  bb->GetDesc(&bd);
  ID3D11RenderTargetView* rtv = nullptr;
  if (SUCCEEDED(g_gpu.dev->CreateRenderTargetView(bb, nullptr, &rtv))) {
    ID3DDeviceContextState* saved = nullptr;
    g_gpu.ctx->SwapDeviceContextState(g_gpu.state, &saved);
    static const float kBlack[4] = {0, 0, 0, 1};
    g_gpu.ctx->ClearRenderTargetView(rtv, kBlack);
    if (picture && g_gpu.srv) {
      const float scale = (std::min)(static_cast<float>(bd.Width) / g_gpu.tw, static_cast<float>(bd.Height) / g_gpu.th);
      D3D11_VIEWPORT vp = {};
      vp.Width = g_gpu.tw * scale;
      vp.Height = g_gpu.th * scale;
      vp.TopLeftX = (bd.Width - vp.Width) / 2;
      vp.TopLeftY = (bd.Height - vp.Height) / 2;
      vp.MaxDepth = 1;
      g_gpu.ctx->OMSetRenderTargets(1, &rtv, nullptr);
      g_gpu.ctx->RSSetViewports(1, &vp);
      g_gpu.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      g_gpu.ctx->VSSetShader(g_gpu.vs, nullptr, 0);
      g_gpu.ctx->PSSetShader(IsSrgb(bd.Format) ? g_gpu.ps_linear : g_gpu.ps, nullptr, 0);
      g_gpu.ctx->PSSetShaderResources(0, 1, &g_gpu.srv);
      g_gpu.ctx->PSSetSamplers(0, 1, &g_gpu.sampler);
      g_gpu.ctx->Draw(3, 0);
      ID3D11ShaderResourceView* none = nullptr;
      g_gpu.ctx->PSSetShaderResources(0, 1, &none);
      g_gpu.ctx->OMSetRenderTargets(0, nullptr, nullptr);
    }
    g_gpu.ctx->SwapDeviceContextState(saved, nullptr);
    SafeRelease(saved);
    rtv->Release();
  }
  bb->Release();
}

// ---- playing ------------------------------------------------------------------------------------------------------
Decoder g_decoder;
bool g_playing = false;
std::wstring g_playing_url;
bool g_picture = false;  // a frame was uploaded
Frame g_frame;

void EndPlaying() {
  if (!g_playing) return;
  g_decoder.Stop();
  g_playing = false;
  g_picture = false;
  NR_INFO("Movie: ended");
}

// The game's movie clock, if its session plays (running or paused): its time in `now`.
bool MovieClock(LONGLONG* now) {
  IMFMediaSession* session = nullptr;
  {
    const std::lock_guard lock(g_mu);
    session = g_session;
    if (session) session->AddRef();
  }
  if (!session) return false;
  bool running = false;
  IMFClock* clock = nullptr;
  const HRESULT hr = session->GetClock(&clock);
  IMFPresentationClock* pc = nullptr;
  if (SUCCEEDED(hr) && clock && SUCCEEDED(clock->QueryInterface(IID_PPV_ARGS(&pc)))) {
    MFCLOCK_STATE st = MFCLOCK_STATE_INVALID;
    if (SUCCEEDED(pc->GetState(0, &st)) && (st == MFCLOCK_STATE_RUNNING || st == MFCLOCK_STATE_PAUSED)) {
      running = SUCCEEDED(pc->GetTime(now));
    }
  }
  SafeRelease(pc);
  SafeRelease(clock);
  session->Release();
  if (hr == MF_E_SHUTDOWN) {  // (the game is done with it)
    const std::lock_guard lock(g_mu);
    if (g_session == session) SafeRelease(g_session);
  }
  return running;
}

// The game's movie, if one plays: its file and position (100 ns).
bool GameMovie(LONGLONG* now, std::wstring* url) {
  if (DsClock(now, url)) return true;
  if (!MovieClock(now)) return false;
  const std::lock_guard lock(g_mu);
  *url = g_url;
  return true;
}

// While the game's movie plays: its frame due now, drawn into the back buffer. False (and the movie let go) otherwise.
bool DrawMovie(IDXGISwapChain* sc, bool game_presents) {
  LONGLONG now = 0;
  std::wstring url;
  if (!sc || !GameMovie(&now, &url) || url.empty() || !MakeGpu(sc)) {
    EndPlaying();
    return false;
  }
  if (g_playing && url != g_playing_url) EndPlaying();  // (another movie)
  if (!g_playing) {
    NR_INFO("Movie: %ls plays (the game %s while it plays)", url.c_str(),
            game_presents ? "presents its own frames" : "does not present");
    g_decoder.Start(url);
    g_playing = true;
    g_playing_url = url;
    g_picture = false;
  }
  UINT w = 0, h = 0;
  if (g_decoder.Take(now, &g_frame, &w, &h) && Upload(g_frame, w, h)) g_picture = true;
  Draw(sc, g_picture);
  return true;
}

}  // namespace

void Init() {
  static std::once_flag once;
  std::call_once(once, [] {
    const auto* exe = reinterpret_cast<const uint8_t*>(GetModuleHandleW(nullptr));
    const auto* nt = reinterpret_cast<const IMAGE_NT_HEADERS*>(exe + reinterpret_cast<const IMAGE_DOS_HEADER*>(exe)->e_lfanew);
    g_exe_lo = reinterpret_cast<uintptr_t>(exe);
    g_exe_hi = g_exe_lo + nt->OptionalHeader.SizeOfImage;
    const hooks::Batch batch;
    HMODULE k32 = GetModuleHandleW(L"kernel32.dll");
    void* gpa = k32 ? reinterpret_cast<void*>(GetProcAddress(k32, "GetProcAddress")) : nullptr;
    if (!gpa || !hooks::Install(gpa, &GetProcAddress_Hook, &o_GetProcAddress, "GetProcAddress")) {
      NR_WARN("Movie: GetProcAddress not hooked: Media Foundation movies stay black with windowed-game optimizations on");
    }
    // (the exe imports CoCreateInstance; ole32's export is combase's)
    HMODULE com = GetModuleHandleW(L"combase.dll");
    if (!com) com = GetModuleHandleW(L"ole32.dll");
    void* cci = com ? reinterpret_cast<void*>(GetProcAddress(com, "CoCreateInstance")) : nullptr;
    if (!cci || !hooks::Install(cci, &CoCreateInstance_Hook, &o_CoCreateInstance, "CoCreateInstance")) {
      NR_WARN("Movie: CoCreateInstance not hooked: DirectShow movies stay black with windowed-game optimizations on");
    }
  });
}

void OnGamePresent(IDXGISwapChain* sc) {
  g_sc = sc;
  g_presents.fetch_add(1, std::memory_order_relaxed);
  DrawMovie(sc, true);  // (over the game's own frame)
}

uint32_t GamePresents() { return g_presents.load(std::memory_order_relaxed); }

bool Playing() { return g_playing; }

void OnTickWithoutPresent() {
  if (!DrawMovie(g_sc, false)) {
    static bool noted = false;
    if (!noted && !g_session && !g_ds_control) {
      noted = true;
      NR_INFO("Movie: the game skipped Present with no movie seen (its MFCreateMediaSession is %s; %s)",
              o_MFCreateMediaSession ? "wrapped" : "not asked for",
              o_RenderFile ? "a DirectShow graph is watched" : "no DirectShow graph made yet");
    }
    return;
  }
  const render::ModScope mod;
  g_sc->Present(1, 0);
}

}  // namespace nr::movie
