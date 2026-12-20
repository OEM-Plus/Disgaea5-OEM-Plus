#include "ui/overlay.h"

#include <windows.h>
#include <d3d11.h>

#include <imgui.h>
#include <imgui_impl_dx11.h>
#include <imgui_impl_win32.h>

#include <algorithm>
#include <atomic>
#include <mutex>
#include <string>

#include "core/log.h"
#include "main.h"
#include "render/dxgi_format.h"
#include "render/dxgi_hooks.h"
#include "render/frame_stats.h"
#include "render/frame_trace.h"
#include "render/profiler.h"
#include "render/shader_catalog.h"
#include "version.h"

extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

namespace nr::overlay {
namespace {

bool g_initialized = false;
bool g_init_failed = false;
bool g_visible = false;
HWND g_hwnd = nullptr;
WNDPROC g_original_wndproc = nullptr;
ID3D11Device* g_device = nullptr;
ID3D11DeviceContext* g_context = nullptr;
ID3D11RenderTargetView* g_rtv = nullptr;
std::string g_imgui_ini;
// The window procedure can run on a different thread than Present.
std::mutex g_imgui_mutex;
std::string g_note;                       // Notify(): its text, shown until g_note_until (GetTickCount64)
std::atomic<ULONGLONG> g_note_until{0};

LRESULT CALLBACK WndProc(HWND hwnd, UINT msg, WPARAM wparam, LPARAM lparam) {
  if (g_visible) {
    std::lock_guard lock(g_imgui_mutex);
    if (ImGui_ImplWin32_WndProcHandler(hwnd, msg, wparam, lparam)) return 1;
    const ImGuiIO& io = ImGui::GetIO();
    const bool mouse = msg >= WM_MOUSEFIRST && msg <= WM_MOUSELAST;
    const bool keyboard = msg >= WM_KEYFIRST && msg <= WM_KEYLAST;
    if ((mouse && io.WantCaptureMouse) || (keyboard && io.WantCaptureKeyboard)) return 0;
  }
  return CallWindowProcW(g_original_wndproc, hwnd, msg, wparam, lparam);
}

void ApplyStyle(UINT backbuffer_height) {
  // Size the UI for the back-buffer height (1080p = 1.0), e.g. 2.67 at 5120x2880.
  const float scale = std::max(1.0f, static_cast<float>(backbuffer_height) / 1080.0f);
  ImGuiStyle& style = ImGui::GetStyle();
  style = ImGuiStyle();
  ImGui::StyleColorsDark(&style);
  style.WindowRounding = 4.0f;
  style.FrameRounding = 3.0f;
  style.ScaleAllSizes(scale);
  style.FontScaleMain = scale;
}

bool Init(IDXGISwapChain* sc) {
  DXGI_SWAP_CHAIN_DESC desc{};
  if (FAILED(sc->GetDesc(&desc)) || FAILED(sc->GetDevice(IID_PPV_ARGS(&g_device)))) return false;
  g_device->GetImmediateContext(&g_context);
  g_hwnd = desc.OutputWindow;

  IMGUI_CHECKVERSION();
  ImGui::CreateContext();
  ImGuiIO& io = ImGui::GetIO();
  g_imgui_ini = log::Narrow((GetPaths().data_dir / L"imgui.ini").wstring());
  io.IniFilename = g_imgui_ini.c_str();
  io.ConfigFlags |= ImGuiConfigFlags_NoMouseCursorChange;  // the game owns the OS cursor; we draw our own
  io.Fonts->AddFontDefaultVector();
  ApplyStyle(desc.BufferDesc.Height);

  if (!ImGui_ImplWin32_Init(g_hwnd) || !ImGui_ImplDX11_Init(g_device, g_context)) return false;
  g_original_wndproc = reinterpret_cast<WNDPROC>(
      SetWindowLongPtrW(g_hwnd, GWLP_WNDPROC, reinterpret_cast<LONG_PTR>(&WndProc)));
  NR_INFO("Overlay initialised (hwnd %p, %ux%u)", static_cast<void*>(g_hwnd), desc.BufferDesc.Width,
          desc.BufferDesc.Height);
  return true;
}

bool EnsureRenderTarget(IDXGISwapChain* sc) {
  if (g_rtv) return true;
  ID3D11Texture2D* backbuffer = nullptr;
  if (FAILED(sc->GetBuffer(0, IID_PPV_ARGS(&backbuffer)))) return false;
  const HRESULT hr = g_device->CreateRenderTargetView(backbuffer, nullptr, &g_rtv);
  backbuffer->Release();
  return SUCCEEDED(hr);
}

const char* SwapEffectName(DXGI_SWAP_EFFECT e) {
  switch (e) {
    case DXGI_SWAP_EFFECT_DISCARD: return "discard";
    case DXGI_SWAP_EFFECT_SEQUENTIAL: return "sequential";
    case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "flip-sequential";
    case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "flip-discard";
  }
  return "?";
}

void DrawWindow() {
  const Config& cfg = Settings();
  ImGui::SetNextWindowPos(ImVec2(40, 40), ImGuiCond_FirstUseEver);
  ImGui::SetNextWindowSize(ImVec2(ImGui::GetFontSize() * 34, 0), ImGuiCond_FirstUseEver);
  if (!ImGui::Begin(NR_NAME " " NR_VERSION_STRING, &g_visible)) {
    ImGui::End();
    return;
  }

  ImGui::TextDisabled("Developer overlay (%s). Player settings: Disgaea5-OEM-Plus_config.exe",
                      HotkeyName(cfg.hk_developer_overlay).c_str());
  ImGui::Text("Game: %s", Game().build_name);

  if (ImGui::CollapsingHeader("Display", ImGuiTreeNodeFlags_DefaultOpen)) {
    const auto& sc = render::GameSwapChain();
    BOOL fullscreen = FALSE;
    if (sc.swapchain) sc.swapchain->GetFullscreenState(&fullscreen, nullptr);
    ImGui::Text("Swap chain: %ux%u %s", sc.width, sc.height, render::FormatName(sc.format));
    ImGui::Text("%u buffers, %s, %s, sync interval %u", sc.buffer_count, SwapEffectName(sc.swap_effect),
                fullscreen ? "exclusive fullscreen" : "windowed", sc.last_sync_interval);

    const auto& st = stats::Get();
    ImGui::Text("Frame time %.2f ms avg (%.1f fps), %.2f ms max", st.avg_ms,
                st.avg_ms > 0 ? 1000.0f / st.avg_ms : 0.0f, st.max_ms);
    ImGui::Text("Last frame: %u draws, %u dispatches", st.draws, st.dispatches);
    // Ring buffer starting at the oldest sample.
    ImGui::PlotLines("##frametime", st.frame_ms, stats::kHistory, st.head, "frame time (ms)", 0.0f, 40.0f,
                     ImVec2(-1, ImGui::GetFontSize() * 4));
  }

  // (a "Modules" header comes back with the first ported module: one status line each, as in Automata)

  if (ImGui::CollapsingHeader("Shaders", ImGuiTreeNodeFlags_DefaultOpen)) {
    const shaders::Stats s = shaders::GetStats();
    if (ImGui::BeginTable("shaders", 3, ImGuiTableFlags_SizingFixedFit)) {
      ImGui::TableSetupColumn("stage");
      ImGui::TableSetupColumn("created");
      ImGui::TableSetupColumn("unique");
      ImGui::TableHeadersRow();
      for (int i = 0; i < shaders::kStageCount; ++i) {
        ImGui::TableNextRow();
        ImGui::TableNextColumn();
        ImGui::TextUnformatted(shaders::StageName(static_cast<shaders::Stage>(i)));
        ImGui::TableNextColumn();
        ImGui::Text("%u", s.created[i]);
        ImGui::TableNextColumn();
        ImGui::Text("%u", s.unique[i]);
      }
      ImGui::EndTable();
    }
    ImGui::Text("Dumping: %s (%u written)", cfg.dump_shaders ? "on" : "off (DumpShaders=1 in the ini)", s.dumped);
  }

  if (ImGui::CollapsingHeader("Frame trace", ImGuiTreeNodeFlags_DefaultOpen)) {
    ImGui::BeginDisabled(trace::Busy());
    if (ImGui::Button("Record next frame")) trace::Request();
    ImGui::EndDisabled();
    ImGui::SameLine();
    ImGui::TextDisabled("(%s)", HotkeyName(cfg.hk_frame_trace).c_str());
    const auto last = trace::LastTracePath();
    if (!last.empty()) ImGui::TextWrapped("Last: %s", log::Narrow(last.wstring()).c_str());
  }

  prof::DrawOverlayPanel();  // ([Debug] Profiler=1)

  if (ImGui::Button("Reload settings")) ReloadSettings();
  ImGui::End();
}

void DrawNote() {
  const float pad = ImGui::GetFontSize();
  ImGui::SetNextWindowPos(ImVec2(pad, pad));
  ImGui::SetNextWindowBgAlpha(0.65f);
  constexpr ImGuiWindowFlags kFlags = ImGuiWindowFlags_NoDecoration | ImGuiWindowFlags_AlwaysAutoResize |
                                      ImGuiWindowFlags_NoInputs | ImGuiWindowFlags_NoNav |
                                      ImGuiWindowFlags_NoSavedSettings | ImGuiWindowFlags_NoFocusOnAppearing;
  if (ImGui::Begin("##note", nullptr, kFlags)) ImGui::TextUnformatted(g_note.c_str());
  ImGui::End();
}

}  // namespace

void Notify(const std::string& text, int ms) {
  std::lock_guard lock(g_imgui_mutex);
  g_note = text;
  g_note_until = GetTickCount64() + static_cast<ULONGLONG>(ms);
}

void Toggle() {
  g_visible = !g_visible;
  NR_DEBUG("Overlay %s", g_visible ? "shown" : "hidden");
}

void Hide() { g_visible = false; }

void OnPresent(IDXGISwapChain* sc) {
  const bool note = GetTickCount64() < g_note_until.load();
  if ((!g_visible && !note) || g_init_failed) return;
  if (!g_initialized) {
    g_initialized = Init(sc);
    if (!g_initialized) {
      g_init_failed = true;
      NR_ERROR("Overlay initialisation failed");
      return;
    }
  }
  if (!EnsureRenderTarget(sc)) return;

  std::lock_guard lock(g_imgui_mutex);
  ImGui_ImplDX11_NewFrame();
  ImGui_ImplWin32_NewFrame();
  ImGui::NewFrame();
  ImGui::GetIO().MouseDrawCursor = g_visible;
  if (g_visible) DrawWindow();
  if (note) DrawNote();
  ImGui::Render();

  // Draw on top of the finished frame, then put the game's targets back.
  ID3D11RenderTargetView* saved_rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
  ID3D11DepthStencilView* saved_dsv = nullptr;
  g_context->OMGetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved_rtvs, &saved_dsv);
  g_context->OMSetRenderTargets(1, &g_rtv, nullptr);
  stats::SetPaused(true);
  ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());
  stats::SetPaused(false);
  g_context->OMSetRenderTargets(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, saved_rtvs, saved_dsv);
  for (auto* rtv : saved_rtvs) {
    if (rtv) rtv->Release();
  }
  if (saved_dsv) saved_dsv->Release();
}

void OnResizeBegin() {
  if (g_rtv) {
    g_rtv->Release();
    g_rtv = nullptr;
  }
}

void OnResizeEnd(IDXGISwapChain* sc) {
  if (!g_initialized) return;
  DXGI_SWAP_CHAIN_DESC desc{};
  if (SUCCEEDED(sc->GetDesc(&desc))) {
    std::lock_guard lock(g_imgui_mutex);
    ApplyStyle(desc.BufferDesc.Height);
  }
}

}  // namespace nr::overlay
