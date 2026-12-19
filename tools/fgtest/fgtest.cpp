// fgtest: drives the 120 FPS code (src/framegen) with a real D3D11 device the way Disgaea 5 uses it: deferred
// contexts record a moving 3D quad (its matrix in a dynamic constant buffer, mapped per draw) and a CPU-built sprite
// (clip-space vertices written with UpdateSubresource), one list also copies the frame into the back buffer, and the
// immediate context clears the target and runs the lists. Like the game, it has a pool of deferred contexts (about
// 200) and records each tick's lists on the next ones in turn; at tick 200 half the pool is released and made again.
// Every fourth tick the lists of the tick before are run again unchanged, as the game does while nothing moves. Run it
// with the mod's dxgi.dll next to it (run.ps1 does that); the mod's log then says whether in-between frames were made
// and how many draws were interpolated. Two lines of "text" are drawn too, a glyph quad per letter (the letter is
// its texture coordinates and its colour) from a pool of small vertex buffers handed out in another order every
// tick, as the game does: one line stands still, the other moves. And a battle map: six characters (two kinds, whose
// animation frames change every 5 ticks, the kinds sharing their frames), each with an identical HP bar, drawn in
// another order every tick, and a seventh of a kind of its own (a frame it shows again was last shown 15 ticks
// before), the camera panning; clip w is 2 (perspective). And a hologram as the game's (the lounge's screens): 24
// triangles drawn one per DrawIndexed, all with one transform written before each, seen by the jumping camera; now
// and then one of them gets the transform of 2 or 3 ticks before, as the game does ([Fixes] StaleTransforms puts it
// back; fgtest is run with StaleTransformsShader=0, its shader not being the game's). Before it come a pillar and a
// small display that stand still in the world (their moves tell the fix the camera's), a display that bobs by itself
// (never to be touched), and every eleventh tick two triangles of the hologram keep the transform of the tick before
// (the hub's displays). The small display is drawn in two places (one mesh, two transforms, as two of the hub's
// displays are); every eleventh tick a triangle of each keeps the transform of the tick before. Its second place
// slowly turns (one of the hub's displays does). And the hologram's last two triangles go away for 6 ticks of every
// 22; back, they are drawn right once and then keep that transform for a tick (a draw with no history left behind). With the Direct3D debug layer
// installed, its errors and warnings are counted and the first ones printed.
//
//   fgtest.exe [seconds] [contexts]

#include <windows.h>
#include <d3d11.h>
#include <d3dcompiler.h>
#include <dshow.h>

#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>

#pragma comment(lib, "d3d11.lib")
#pragma comment(lib, "d3dcompiler.lib")
#pragma comment(lib, "user32.lib")
#pragma comment(lib, "ole32.lib")
#pragma comment(lib, "strmiids.lib")

namespace {

const char* kVS3D = R"(
cbuffer constants : register(b0) { row_major float4x4 mat0; float4 col0; };
struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = mul(float4(i.pos, 1), mat0); o.col = col0 + float4(i.uv, 0, 0) * 0.001; return o; }
)";
const char* kVS2D = R"(
struct VSIn { float4 pos : POSITION; float4 col : COLOR0; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = i.pos; o.col = i.col + float4(i.uv, 0, 0) * 0.001; return o; }
)";
// The game's 3D shader's layout and convention: clip = mat0 * v (the translation in mat0's last column).
const char* kVSHolo = R"(
cbuffer constants : register(b0) { row_major float4x4 mat0; float4 col0; float4 uv_z; };
struct VSIn { float3 pos : POSITION; float2 uv : TEXCOORD0; };
struct VSOut { float4 pos : SV_Position; float4 col : COLOR0; };
VSOut main(VSIn i) { VSOut o; o.pos = mul(mat0, float4(i.pos, 1)); o.col = col0 + float4(i.uv, uv_z.y, 0) * 0.0001; return o; }
)";
const char* kPS = "float4 main(float4 p : SV_Position, float4 c : COLOR0) : SV_Target { return c; }";

ID3DBlob* Compile(const char* src, const char* target) {
  ID3DBlob* code = nullptr;
  ID3DBlob* errors = nullptr;
  if (FAILED(D3DCompile(src, strlen(src), nullptr, nullptr, nullptr, "main", target, 0, 0, &code, &errors))) {
    printf("compile %s failed: %s\n", target, errors ? static_cast<const char*>(errors->GetBufferPointer()) : "?");
    exit(3);
  }
  return code;
}

#define CHECK(x)                                                     \
  do {                                                               \
    HRESULT hr_ = (x);                                               \
    if (FAILED(hr_)) {                                               \
      printf("%s failed: 0x%08X\n", #x, static_cast<unsigned>(hr_)); \
      exit(4);                                                       \
    }                                                                \
  } while (0)

struct Sprite {
  float pos[4];
  uint32_t color;
  float uv[2];
};

}  // namespace

// With FGTEST_MF=1: asks for Media Foundation's functions the way Disgaea 5 does at its start (LoadLibrary +
// GetProcAddress) and calls them, so the mod's movie wrappers can be seen in its log.
void MediaFoundationLikeTheGame() {
  char v[8] = "";
  if (!GetEnvironmentVariableA("FGTEST_MF", v, sizeof(v)) || v[0] != '1') return;
  using Startup = HRESULT(WINAPI*)(ULONG, DWORD);
  using CreateFile_ = HRESULT(WINAPI*)(int, int, int, LPCWSTR, IUnknown**);
  using CreateSession = HRESULT(WINAPI*)(IUnknown*, IUnknown**);
  HMODULE plat = LoadLibraryA("Mfplat.dll");
  HMODULE mf = LoadLibraryA("Mf.dll");
  auto startup = reinterpret_cast<Startup>(GetProcAddress(plat, "MFStartup"));
  auto create_file = reinterpret_cast<CreateFile_>(GetProcAddress(plat, "MFCreateFile"));
  auto create_session = reinterpret_cast<CreateSession>(GetProcAddress(mf, "MFCreateMediaSession"));
  if (!startup || !create_file || !create_session) {
    printf("media foundation: functions not found\n");
    return;
  }
  printf("media foundation: MFStartup 0x%08X\n", static_cast<unsigned>(startup(0x20070, 0)));
  IUnknown* stream = nullptr;
  printf("media foundation: MFCreateFile 0x%08X\n",
         static_cast<unsigned>(create_file(1, 0, 0, L"Data/Movie/fgtest_none.wmv", &stream)));
  if (stream) stream->Release();
  IUnknown* session = nullptr;
  printf("media foundation: MFCreateMediaSession 0x%08X\n", static_cast<unsigned>(create_session(nullptr, &session)));
  if (session) session->Release();
}

// With FGTEST_DS=<movie file>: plays it the way Disgaea 5 does with MovieType=1 (a DirectShow filter graph, its video
// window a child of the window, IMediaControl::Run; at the end its IMediaControl released first, then the rest),
// muted, from tick 30 to tick 330, so the mod's movie drawing can be seen.
struct GameLikeMovie {
  IGraphBuilder* graph = nullptr;
  IMediaControl* control = nullptr;
  IVideoWindow* window = nullptr;
  IBasicAudio* audio = nullptr;
  void Start(HWND hwnd) {
    wchar_t file[MAX_PATH] = L"";
    if (!GetEnvironmentVariableW(L"FGTEST_DS", file, MAX_PATH) || !file[0]) return;
    CoInitialize(nullptr);
    if (FAILED(CoCreateInstance(CLSID_FilterGraph, nullptr, CLSCTX_INPROC_SERVER, IID_IGraphBuilder,
                                reinterpret_cast<void**>(&graph)))) {
      printf("directshow: no filter graph\n");
      return;
    }
    graph->QueryInterface(IID_IMediaControl, reinterpret_cast<void**>(&control));
    graph->QueryInterface(IID_IBasicAudio, reinterpret_cast<void**>(&audio));
    printf("directshow: RenderFile 0x%08X\n", static_cast<unsigned>(graph->RenderFile(file, nullptr)));
    if (audio) audio->put_Volume(-10000);
    if (SUCCEEDED(graph->QueryInterface(IID_IVideoWindow, reinterpret_cast<void**>(&window)))) {
      window->put_Owner(reinterpret_cast<OAHWND>(hwnd));
      window->put_WindowStyle(WS_CHILD | WS_CLIPSIBLINGS);
      window->SetWindowPosition(0, 0, 640, 360);
    }
    printf("directshow: Run 0x%08X\n", static_cast<unsigned>(control->Run()));
  }
  void End() {
    if (!graph) return;
    control->Release();
    if (audio) audio->Release();
    if (window) {
      window->put_Visible(OAFALSE);
      window->put_Owner(0);
      window->Release();
    }
    graph->Release();
    graph = nullptr;
    printf("directshow: released\n");
  }
};

int main(int argc, char** argv) {
  const double seconds = argc > 1 ? atof(argv[1]) : 12.0;
  const int pool_size = argc > 2 ? atoi(argv[2]) : 192;
  MediaFoundationLikeTheGame();
  WNDCLASSW wc{};
  wc.lpfnWndProc = DefWindowProcW;
  wc.hInstance = GetModuleHandleW(nullptr);
  wc.lpszClassName = L"fgtest";
  RegisterClassW(&wc);
  HWND hwnd = CreateWindowW(L"fgtest", L"fgtest", WS_OVERLAPPEDWINDOW | WS_VISIBLE, 100, 100, 640, 360, nullptr,
                            nullptr, wc.hInstance, nullptr);

  DXGI_SWAP_CHAIN_DESC sd{};
  sd.BufferDesc.Width = 640;
  sd.BufferDesc.Height = 360;
  sd.BufferDesc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  sd.SampleDesc.Count = 1;
  sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  sd.BufferCount = 3;
  sd.OutputWindow = hwnd;
  sd.Windowed = TRUE;
  sd.SwapEffect = DXGI_SWAP_EFFECT_DISCARD;
  sd.Flags = DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH;
  IDXGISwapChain* sc = nullptr;
  ID3D11Device* dev = nullptr;
  ID3D11DeviceContext* imm = nullptr;
  bool debug = true;
  HRESULT hr = D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, D3D11_CREATE_DEVICE_DEBUG,
                                             nullptr, 0, D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &imm);
  if (FAILED(hr)) {
    debug = false;
    CHECK(D3D11CreateDeviceAndSwapChain(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, nullptr, 0,
                                        D3D11_SDK_VERSION, &sd, &sc, &dev, nullptr, &imm));
  }
  printf("device made (debug layer %s)\n", debug ? "on" : "not installed");

  ID3DBlob* vs3 = Compile(kVS3D, "vs_5_0");
  ID3DBlob* vs2 = Compile(kVS2D, "vs_5_0");
  ID3DBlob* ps = Compile(kPS, "ps_5_0");
  ID3DBlob* vsh = Compile(kVSHolo, "vs_5_0");
  ID3D11VertexShader *v3 = nullptr, *v2 = nullptr, *vholo = nullptr;
  ID3D11PixelShader* p = nullptr;
  CHECK(dev->CreateVertexShader(vs3->GetBufferPointer(), vs3->GetBufferSize(), nullptr, &v3));
  CHECK(dev->CreateVertexShader(vsh->GetBufferPointer(), vsh->GetBufferSize(), nullptr, &vholo));
  CHECK(dev->CreateVertexShader(vs2->GetBufferPointer(), vs2->GetBufferSize(), nullptr, &v2));
  CHECK(dev->CreatePixelShader(ps->GetBufferPointer(), ps->GetBufferSize(), nullptr, &p));
  const D3D11_INPUT_ELEMENT_DESC e3[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 12, D3D11_INPUT_PER_VERTEX_DATA, 0}};
  const D3D11_INPUT_ELEMENT_DESC e2[] = {
      {"POSITION", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"COLOR", 0, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 20, D3D11_INPUT_PER_VERTEX_DATA, 0}};
  ID3D11InputLayout *l3 = nullptr, *l2 = nullptr;
  CHECK(dev->CreateInputLayout(e3, 2, vs3->GetBufferPointer(), vs3->GetBufferSize(), &l3));
  CHECK(dev->CreateInputLayout(e2, 3, vs2->GetBufferPointer(), vs2->GetBufferSize(), &l2));
  ID3D11InputLayout* lholo = nullptr;
  CHECK(dev->CreateInputLayout(e3, 2, vsh->GetBufferPointer(), vsh->GetBufferSize(), &lholo));

  const float quad[] = {-0.2f, -0.2f, 0.5f, 0, 1, 0.2f, -0.2f, 0.5f, 1, 1, 0.2f, 0.2f, 0.5f, 1, 0, -0.2f, 0.2f, 0.5f, 0, 0};
  const uint16_t idx[] = {0, 2, 1, 0, 3, 2};  // clockwise on screen: front faces
  const uint16_t strip[] = {0, 1, 2, 3};
  auto buffer = [&](UINT bytes, UINT bind, D3D11_USAGE usage, const void* init) {
    D3D11_BUFFER_DESC d{bytes, usage, bind, usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0u, 0, 0};
    D3D11_SUBRESOURCE_DATA s{init, 0, 0};
    ID3D11Buffer* b = nullptr;
    CHECK(dev->CreateBuffer(&d, init ? &s : nullptr, &b));
    return b;
  };
  ID3D11Buffer* vb3 = buffer(sizeof(quad), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, quad);
  ID3D11Buffer* ib3 = buffer(sizeof(idx), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, idx);
  ID3D11Buffer* ib2 = buffer(sizeof(strip), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, strip);
  ID3D11Buffer* cb = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  ID3D11Buffer* cb_shared = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  ID3D11Buffer* cb_flip = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  float flip_quads[5 * 20];  // five copies of the quad: one mesh per frame of a flipbook
  for (int k = 0; k < 5; ++k) memcpy(flip_quads + 20 * k, quad, sizeof(quad));
  ID3D11Buffer* vb_flip = buffer(sizeof(flip_quads), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, flip_quads);
  // A scene seen by a jumping camera (as the lounge while Killia jumps): two pillars and a screen drawn every tick,
  // and two pieces of the screen's hologram drawn only on some ticks, each its own transform (still in the world).
  float small_quad[5 * 20];  // (a copy for each object: draws of their own, as the game's hologram pieces)
  for (int k = 0; k < 5; ++k) memcpy(small_quad + 20 * k, quad, sizeof(quad));
  for (int v = 0; v < 20; ++v) {
    small_quad[v * 5] *= 0.15f;
    small_quad[v * 5 + 1] *= 0.15f;
  }
  ID3D11Buffer* vb_small = buffer(sizeof(small_quad), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, small_quad);
  ID3D11Buffer* cb_scene[5];
  for (auto& b : cb_scene) b = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  // The hologram: 4 x 3 quads in the world (x -0.97 to -0.69, y 0.52 to 0.70), 24 triangles drawn one at a time.
  float holo_v[12 * 20];
  uint16_t holo_i[12 * 6];
  for (int q = 0; q < 12; ++q) {
    const float x0 = -0.97f + 0.07f * (q % 4), y0 = 0.52f + 0.06f * (q / 4), x1 = x0 + 0.07f, y1 = y0 + 0.06f;
    const float v[20] = {x0, y0, 0.5f, 0, 1, x1, y0, 0.5f, 1, 1, x1, y1, 0.5f, 1, 0, x0, y1, 0.5f, 0, 0};
    memcpy(holo_v + 20 * q, v, sizeof(v));
    for (int k = 0; k < 6; ++k) holo_i[6 * q + k] = static_cast<uint16_t>(4 * q + idx[k]);
  }
  ID3D11Buffer* vb_holo = buffer(sizeof(holo_v), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, holo_v);
  ID3D11Buffer* ib_holo = buffer(sizeof(holo_i), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, holo_i);
  ID3D11Buffer* cb_holo = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  unsigned holo_behind = 0, holo_first = 0;  // triangles given an old transform in ticks 0-599 (the first of the group)
  unsigned holo_held = 0;                     // ... that kept the transform of the tick before
  unsigned twin_held = 0;                     // the same for the display drawn in two places
  unsigned new_held = 0;                      // the same for triangles first drawn the tick before
  unsigned small_behind = 0;                  // triangles of the two-triangle display left behind
  // More of the hologram's kind, each 2 quads (4 triangles) with a transform of its own: a pillar (one draw), a small
  // display (a draw per triangle), and a display that bobs up and down by itself.
  float more_v[3 * 2 * 20];
  uint16_t more_i[3 * 12];
  for (int o = 0; o < 3; ++o) {
    for (int q = 0; q < 2; ++q) {
      const float x0 = (o == 0 ? -0.80f : -0.97f) + 0.04f * q, y0 = o == 2 ? 0.86f : 0.76f, x1 = x0 + 0.04f, y1 = y0 + 0.05f;
      const float v[20] = {x0, y0, 0.5f, 0, 1, x1, y0, 0.5f, 1, 1, x1, y1, 0.5f, 1, 0, x0, y1, 0.5f, 0, 0};
      memcpy(more_v + 20 * (2 * o + q), v, sizeof(v));
      for (int k = 0; k < 6; ++k) more_i[12 * o + 6 * q + k] = static_cast<uint16_t>(4 * (2 * o + q) + idx[k]);
    }
  }
  ID3D11Buffer* vb_more = buffer(sizeof(more_v), D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_IMMUTABLE, more_v);
  ID3D11Buffer* ib_more = buffer(sizeof(more_i), D3D11_BIND_INDEX_BUFFER, D3D11_USAGE_IMMUTABLE, more_i);
  ID3D11Buffer* cb_more = buffer(208, D3D11_BIND_CONSTANT_BUFFER, D3D11_USAGE_DYNAMIC, nullptr);
  ID3D11Buffer* spare_a = buffer(16, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  ID3D11Buffer* spare_b = buffer(16, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  ID3D11Buffer* vb2 = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  ID3D11Buffer* vb_fig_a = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  ID3D11Buffer* vb_fig_b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  // A figure in two pieces of one image, as the game's characters: its speed changes every tick (a pan starting and
  // stopping), the piece drawn first (in D1) shows another frame every second tick and moves with the other (in D2).
  auto figure = [](ID3D11DeviceContext* d, ID3D11Buffer* vb, unsigned t, bool first) {
    const float gx = 0.2f + 0.04f * static_cast<float>(t % 16) + 0.015f * static_cast<float>(t % 2);
    const float y0 = first ? 0.30f : 0.38f, u = first ? 0.25f * static_cast<float>((t / 2) % 3) : 0.8f;  // (a frame
    // shown two ticks: its old frame was paired, as the game's)
    const uint32_t col = first ? 0xff0a5afau : 0xfffac80au;  // (R G B: 250 90 10, then 10 200 250)
    Sprite q[4] = {{{gx - 0.05f, y0, 0.3f, 1}, col, {u, 1}},
                   {{gx - 0.05f, y0 + 0.12f, 0.3f, 1}, col, {u, 0}},
                   {{gx + 0.05f, y0, 0.3f, 1}, col, {u + 0.2f, 1}},
                   {{gx + 0.05f, y0 + 0.12f, 0.3f, 1}, col, {u + 0.2f, 0}}};
    uint8_t qd[128] = {};
    memcpy(qd, q, sizeof(q));
    d->UpdateSubresource(vb, 0, nullptr, qd, 0, 0);
  };
  // A walker: two pieces of one texture showing a new frame every tick (no piece of it ever paired, as Desco animating),
  // drawn in D1, standing on its shadow (another texture, the same image every tick) drawn in D2; its speed changes
  // every tick. All three colours (230, 30, 120), (30, 230, 120) and (90, 90, 90) must sit halfway.
  auto texture = [&](uint32_t rgba) {
    D3D11_TEXTURE2D_DESC wd{4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                            D3D11_BIND_SHADER_RESOURCE, 0, 0};
    uint32_t px[16];
    for (auto& v : px) v = rgba;
    const D3D11_SUBRESOURCE_DATA sd{px, 16, 0};
    ID3D11Texture2D* tx = nullptr;
    CHECK(dev->CreateTexture2D(&wd, &sd, &tx));
    ID3D11ShaderResourceView* v = nullptr;
    CHECK(dev->CreateShaderResourceView(tx, nullptr, &v));
    tx->Release();
    return v;
  };
  ID3D11ShaderResourceView* const tex_walker = texture(0xffffffffu);
  ID3D11ShaderResourceView* const tex_shadow = texture(0xff000000u);
  ID3D11ShaderResourceView* const tex_tail = texture(0xff0000ffu);
  ID3D11Buffer* vb_walk[4];
  for (auto& b : vb_walk) b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  // Part 3: its tail (as Desco's), the only piece of its texture, a new frame every tick, drawn between the pieces and
  // sticking out sideways (its foot on no other sprite). Its colour (250, 210, 40) must sit halfway too.
  auto walker = [&](ID3D11DeviceContext* d, unsigned t, int part) {  // 0, 1: the pieces (top, bottom); 2: the shadow
    const float wx = 0.68f + 0.018f * static_cast<float>(t % 14) + 0.008f * static_cast<float>(t % 2);
    const float hw = part == 2 ? 0.045f : 0.03f;
    const float x0 = part == 3 ? wx + 0.02f : wx - hw, x1 = part == 3 ? wx + 0.07f : wx + hw;
    const float y0 = part == 0 ? -0.82f : part == 1 ? -0.92f : part == 2 ? -0.95f : -0.80f;
    const float y1 = part == 0 ? -0.68f : part == 1 ? -0.80f : part == 2 ? -0.89f : -0.72f;
    const float u = part == 2 ? 0.5f : 0.1f * static_cast<float>(t % 7) + 0.01f * part;  // (a new frame every tick)
    const uint32_t col = part == 0 ? 0xff781ee6u : part == 1 ? 0xff78e61eu : part == 2 ? 0xff5a5a5au : 0xff28d2fau;
    Sprite q[4] = {{{x0, y0, 0.3f, 1}, col, {u, 1}},
                   {{x0, y1, 0.3f, 1}, col, {u, 0}},
                   {{x1, y0, 0.3f, 1}, col, {u + 0.05f, 1}},
                   {{x1, y1, 0.3f, 1}, col, {u + 0.05f, 0}}};
    uint8_t qd[128] = {};
    memcpy(qd, q, sizeof(q));
    d->UpdateSubresource(vb_walk[part], 0, nullptr, qd, 0, 0);
    const UINT st = 28, of = 0;
    d->IASetVertexBuffers(0, 1, &vb_walk[part], &st, &of);
    d->PSSetShaderResources(0, 1, part == 2 ? &tex_shadow : part == 3 ? &tex_tail : &tex_walker);
    d->DrawIndexed(4, 0, 0);
    ID3D11ShaderResourceView* none = nullptr;
    d->PSSetShaderResources(0, 1, &none);
  };
  // An icon over a character's head (as the "SPECIAL CONTENT" sign): a platform, the same image every tick (paired),
  // under its label, a new image every tick (no pair), both at one depth, drawn with a depth test (LEQUAL, written)
  // and moving away from the eye. The label (40, 220, 220) must show over the platform (200, 120, 40).
  ID3D11ShaderResourceView* const tex_plat = texture(0xff00ff00u);
  ID3D11ShaderResourceView* const tex_label = texture(0xffff0000u);
  ID3D11Buffer* vb_icon[2];
  for (auto& b : vb_icon) b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  D3D11_TEXTURE2D_DESC dd{640, 360, 1, 1, DXGI_FORMAT_D24_UNORM_S8_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                          D3D11_BIND_DEPTH_STENCIL, 0, 0};
  ID3D11Texture2D* depth = nullptr;
  CHECK(dev->CreateTexture2D(&dd, nullptr, &depth));
  ID3D11DepthStencilView* dsv = nullptr;
  CHECK(dev->CreateDepthStencilView(depth, nullptr, &dsv));
  D3D11_DEPTH_STENCIL_DESC dsd{};
  dsd.DepthEnable = TRUE;
  dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dsd.DepthFunc = D3D11_COMPARISON_LESS_EQUAL;
  ID3D11DepthStencilState* ds_lequal = nullptr;
  CHECK(dev->CreateDepthStencilState(&dsd, &ds_lequal));
  // A special's range grid (as the game's): 271 squares of one image at rest, dealt out to both lists in another
  // order and share every tick (the game records its lists on many threads). Each square (255, 128, 128) must stay.
  ID3D11ShaderResourceView* const tex_grid = texture(0xffff00ffu);
  constexpr int kGridVbs = 32;
  ID3D11Buffer* vb_grid[kGridVbs];
  for (auto& b : vb_grid) b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  auto grid = [&](ID3D11DeviceContext* d, unsigned t, int list) {  // list 0: D1's share; 1: D2's
    const UINT st = 28, of = 0;
    d->PSSetShaderResources(0, 1, &tex_grid);
    unsigned slot = t * 5 + 16 * list;
    for (int k = 0; k < 271; ++k) {
      const int sq = (k + static_cast<int>(t) * 37) % 271;                       // (the order turns every tick)
      if (((sq * 7 + static_cast<int>(t) * 13) % 11 < 5) != (list == 0)) continue;  // (and the share of each list)
      const int c = (sq + 9) % 20, r = (sq + 9) / 20;  // (20 x 14, the first 9 left out; 3 px squares, 4 px apart)
      const float x0 = (8 + 4 * c) / 320.f - 1, x1 = x0 + 3 / 320.f;
      const float y1 = 1 - (262 + 4 * r) / 180.f, y0 = y1 - 3 / 180.f;
      Sprite q[4] = {{{x0, y0, 0.3f, 1}, 0xff8080ffu, {0.2f, 0.8f}},
                     {{x0, y1, 0.3f, 1}, 0xff8080ffu, {0.2f, 0.6f}},
                     {{x1, y0, 0.3f, 1}, 0xff8080ffu, {0.3f, 0.8f}},
                     {{x1, y1, 0.3f, 1}, 0xff8080ffu, {0.3f, 0.6f}}};
      uint8_t qd[128] = {};
      memcpy(qd, q, sizeof(q));
      ID3D11Buffer* vb = vb_grid[slot++ % kGridVbs];
      d->UpdateSubresource(vb, 0, nullptr, qd, 0, 0);
      d->IASetVertexBuffers(0, 1, &vb, &st, &of);
      d->DrawIndexed(4, 0, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    d->PSSetShaderResources(0, 1, &none);
  };
  // The Item World's backdrop: four copies of one image around one point (604, 266), each of its own size, turned its
  // own way and turning (1.5 to 3.5 degrees a tick: its corners go about 2 pixels of a 1280-wide screen), each in its
  // own colour. The first one to three are drawn in list 1, the rest in list 0, which is recorded first; another
  // number each tick: the place of a copy in its list's order is then not its place among the four of the tick
  // before, and the list recorded first is not the one that holds the first copy (FRAMEGEN.md, "Copies of one
  // picture").
  ID3D11ShaderResourceView* const tex_back = texture(0xffffffffu);
  ID3D11Buffer* vb_back[4];
  for (auto& b : vb_back) b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);
  auto backdrop = [&](ID3D11DeviceContext* d, unsigned t, int list) {
    const UINT st = 28, of = 0;
    static const float side[4] = {48, 38, 28, 18};             // (pixels of the 640x360 target)
    static const float start[4] = {10, 130, -50, 75};          // (degrees)
    static const float turn[4] = {1.5f, -2.0f, 2.5f, -3.5f};   // (degrees a tick)
    static const uint32_t col[4] = {0xff4040ffu, 0xff40ff40u, 0xffff4040u, 0xff40ffffu};
    static const float sx[4] = {-1, -1, 1, 1}, sy[4] = {1, -1, 1, -1};  // (the grid's winding)
    static const float uv[4][2] = {{0.4f, 0.8f}, {0.4f, 0.6f}, {0.5f, 0.8f}, {0.5f, 0.6f}};
    const int in_first = 1 + static_cast<int>(t % 3);
    d->PSSetShaderResources(0, 1, &tex_back);
    for (int k = 0; k < 4; ++k) {
      if ((k >= in_first) != (list == 0)) continue;
      const float a = (start[k] + turn[k] * static_cast<float>(t)) * 3.14159265f / 180.f, h = side[k] / 2;
      const float c = cosf(a), sn = sinf(a);
      Sprite q[4];
      for (int v = 0; v < 4; ++v) {
        const float px = h * (sx[v] * c - sy[v] * sn), py = h * (sx[v] * sn + sy[v] * c);
        q[v] = {{(604 + px) / 320.f - 1, 1 - (266 + py) / 180.f, 0.30f - 0.01f * k, 1}, col[k], {uv[v][0], uv[v][1]}};
      }
      uint8_t qd[128] = {};
      memcpy(qd, q, sizeof(q));
      d->UpdateSubresource(vb_back[k], 0, nullptr, qd, 0, 0);
      d->IASetVertexBuffers(0, 1, &vb_back[k], &st, &of);
      d->DrawIndexed(4, 0, 0);
    }
    ID3D11ShaderResourceView* none = nullptr;
    d->PSSetShaderResources(0, 1, &none);
  };
  ID3D11Buffer* fan_vb = buffer(512, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);  // room for 18 vertices
  constexpr int kGlyphVbs = 64;
  ID3D11Buffer* glyph_vb[kGlyphVbs];
  for (auto& b : glyph_vb) b = buffer(128, D3D11_BIND_VERTEX_BUFFER, D3D11_USAGE_DEFAULT, nullptr);

  D3D11_TEXTURE2D_DESC td{640, 360, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                          D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, 0};
  ID3D11Texture2D* rt = nullptr;
  CHECK(dev->CreateTexture2D(&td, nullptr, &rt));
  ID3D11RenderTargetView* rtv = nullptr;
  CHECK(dev->CreateRenderTargetView(rt, nullptr, &rtv));
  ID3D11Texture2D* scratch = nullptr;
  CHECK(dev->CreateTexture2D(&td, nullptr, &scratch));
  ID3D11RenderTargetView* scratch_rtv = nullptr;
  CHECK(dev->CreateRenderTargetView(scratch, nullptr, &scratch_rtv));
  ID3D11Texture2D* bb = nullptr;
  CHECK(sc->GetBuffer(0, IID_PPV_ARGS(&bb)));

  ID3D11DeviceContext* pool[4096] = {};
  const int n_pool = pool_size < 2 ? 2 : pool_size > 4096 ? 4096 : pool_size;
  for (int i = 0; i < n_pool; ++i) CHECK(dev->CreateDeferredContext(0, &pool[i]));
  const D3D11_VIEWPORT vp{0, 0, 640, 360, 0, 1};
  const float black[4] = {0.1f, 0.1f, 0.1f, 1};

  ID3D11CommandList *l1 = nullptr, *l2l = nullptr, *static_list = nullptr;
  // A list recorded once and run every tick (like the game's post chain): a clear of a target nobody looks at.
  {
    pool[0]->ClearRenderTargetView(scratch_rtv, black);
    CHECK(pool[0]->FinishCommandList(FALSE, &static_list));
  }
  unsigned next = 1;
  LARGE_INTEGER f, t0, t;
  QueryPerformanceFrequency(&f);
  QueryPerformanceCounter(&t0);
  unsigned ticks = 0;
  GameLikeMovie movie;
  for (;; ++ticks) {
    QueryPerformanceCounter(&t);
    if (double(t.QuadPart - t0.QuadPart) / f.QuadPart > seconds) break;
    if (ticks == 30) movie.Start(hwnd);
    if (ticks == 330) movie.End();
    MSG msg;
    while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE)) DispatchMessageW(&msg);
    if (ticks == 200) {  // half the pool released and made again (the twins must follow the new ones)
      for (int i = n_pool / 2; i < n_pool; ++i) {
        pool[i]->Release();
        CHECK(dev->CreateDeferredContext(0, &pool[i]));
      }
    }
    static const bool no_repeat = GetEnvironmentVariableW(L"FGTEST_NOREPEAT", nullptr, 0) > 0;  // (every tick new)
    const bool record = no_repeat || ticks % 4 != 3 || !l1;
    if (record) {
      ID3D11DeviceContext* d1 = pool[next++ % n_pool];
      ID3D11DeviceContext* d2 = pool[next++ % n_pool];
      if (l1) l1->Release();
      if (l2l) l2l->Release();
      const float x = 0.6f * sinf(ticks * 0.05f);
      // D1: the 3D quad, its matrix mapped per draw (row-vector convention: translation in the last row).
      d1->OMSetRenderTargets(1, &rtv, nullptr);
      d1->RSSetViewports(1, &vp);
      d1->IASetInputLayout(l3);
      const UINT stride3 = 20, off = 0, stride2 = 28;
      d1->IASetVertexBuffers(0, 1, &vb3, &stride3, &off);
      d1->IASetIndexBuffer(ib3, DXGI_FORMAT_R16_UINT, 0);
      d1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      d1->VSSetShader(v3, nullptr, 0);
      d1->PSSetShader(p, nullptr, 0);
      D3D11_MAPPED_SUBRESOURCE ms;
      CHECK(d1->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
      float m[52] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, x, 0, 0, 1, 1, 0.5f, 0.2f, 1};
      memcpy(ms.pData, m, 208);
      d1->Unmap(cb, 0);
      d1->VSSetConstantBuffers(0, 1, &cb);
      d1->DrawIndexed(6, 0, 0);
      {
        // One object of two parts (its two triangles) sharing one written transform, drawn in an order that changes
        // every tick (as the game re-sorts transparent parts); every third tick a copy comes between the write and
        // the draws. Its colour (51, 255, 102) must sit halfway in the in-between frame.
        const float sx = 0.5f * sinf(ticks * 0.07f + 1.0f);
        CHECK(d1->Map(cb_shared, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
        float m2[52] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, sx, -0.5f, 0, 1, 0.2f, 1, 0.4f, 1};
        memcpy(ms.pData, m2, 208);
        d1->Unmap(cb_shared, 0);
        if (ticks % 3 == 0) d1->CopyResource(spare_a, spare_b);
        d1->VSSetConstantBuffers(0, 1, &cb_shared);
        const UINT first = ticks % 2 ? 3 : 0;
        d1->DrawIndexed(3, first, 0);
        d1->DrawIndexed(3, 3 - first, 0);
      }
      {
        // A flipbook drawn as a different mesh each tick (three of the copies in turn, as the game's cauldron flames),
        // moving with its object. Its colour (120, 60, 255) must sit halfway in the in-between frame.
        const float fx = 0.45f * sinf(ticks * 0.06f + 2.0f);
        CHECK(d1->Map(cb_flip, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
        float m3[52] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, fx, 0.5f, 0, 1, 120 / 255.0f, 60 / 255.0f, 1, 1};
        memcpy(ms.pData, m3, 208);
        d1->Unmap(cb_flip, 0);
        d1->VSSetConstantBuffers(0, 1, &cb_flip);
        d1->IASetVertexBuffers(0, 1, &vb_flip, &stride3, &off);
        d1->DrawIndexed(6, 0, 4 * (ticks % 3));  // (every third tick: a span with no repeated tick)
        d1->IASetVertexBuffers(0, 1, &vb3, &stride3, &off);
      }
      figure(d1, vb_fig_a, ticks, true);
      d1->IASetInputLayout(l2);
      d1->IASetVertexBuffers(0, 1, &vb_fig_a, &stride2, &off);
      d1->IASetIndexBuffer(ib2, DXGI_FORMAT_R16_UINT, 0);
      d1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      d1->VSSetShader(v2, nullptr, 0);
      d1->DrawIndexed(4, 0, 0);
      walker(d1, ticks, 0);
      walker(d1, ticks, 3);
      walker(d1, ticks, 1);
      grid(d1, ticks, 0);
      backdrop(d1, ticks, 0);
      {
        // The jumping camera's scene (see vb_small): a jump of 18 ticks every 30 (it leaves the ground at full speed,
        // turns at the top, stops on landing) and a slow pan. Piece 3 is drawn every third tick, piece 4 on ticks 5, 6
        // and 13 of every 30 (after 22 ticks away: no record). Each must keep its place against the pillars.
        const unsigned jp = ticks % 30;
        const float cy = jp < 18 ? 0.0035f * jp * (18 - jp) : 0.f, cx = 0.04f * sinf(ticks * 0.05f);
        static const float kObj[5][5] = {{0.74f, 0.62f, 17, 99, 211},
                                         {0.92f, 0.62f, 99, 211, 17},
                                         {0.83f, 0.74f, 211, 17, 99},
                                         {0.76f, 0.87f, 255, 200, 140},
                                         {0.90f, 0.87f, 140, 255, 200}};
        const bool drawn[5] = {true, true, true, ticks % 3 == 1, jp == 5 || jp == 6 || jp == 13};
        d1->IASetInputLayout(l3);
        d1->IASetVertexBuffers(0, 1, &vb_small, &stride3, &off);
        d1->IASetIndexBuffer(ib3, DXGI_FORMAT_R16_UINT, 0);
        d1->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d1->VSSetShader(v3, nullptr, 0);
        for (int o = 0; o < 5; ++o) {
          if (!drawn[o]) continue;
          CHECK(d1->Map(cb_scene[o], 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
          float mo[52] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, kObj[o][0] - cx, kObj[o][1] - cy, 0, 1,
                          kObj[o][2] / 255.0f, kObj[o][3] / 255.0f, kObj[o][4] / 255.0f, 1};
          memcpy(ms.pData, mo, 208);
          d1->Unmap(cb_scene[o], 0);
          d1->VSSetConstantBuffers(0, 1, &cb_scene[o]);
          d1->DrawIndexed(3, 0, 4 * o);
          d1->DrawIndexed(3, 3, 4 * o);
        }
        // The hologram, seen by the same camera. While the camera moves, every fifth tick one triangle after the
        // first few gets the transform of 3 ticks before (and its texture scroll), as the game's; every seventh the
        // group's first triangle gets the one of 2 ticks before (no triangle before it to take the right one from: it
        // stays behind, and must not pull the others back with it). Colour (40, 200, 255).
        auto holo = [](unsigned t, float* f) {
          const unsigned j = t % 30;
          const float y = j < 18 ? 0.0035f * j * (18 - j) : 0.f, x = 0.04f * sinf(t * 0.05f);
          memset(f, 0, 208);
          f[0] = f[5] = f[10] = f[15] = 1;
          f[3] = -x;
          f[7] = -y;
          f[16] = 40 / 255.0f, f[17] = 200 / 255.0f, f[18] = 1, f[19] = 1;
          f[20] = 0, f[21] = 0.01f * static_cast<float>(t % 100), f[22] = 0.5f, f[23] = 1;
        };
        const bool moving = jp >= 1 && jp <= 17;
        const int behind = moving && ticks % 5 == 2 ? 5 + static_cast<int>(ticks % 13) : -1;
        const bool first_behind = moving && ticks % 7 == 3;
        // The hub's kind: two triangles keep the transform of the tick recorded before (triangles 20 and 21; every
        // other time the group's first two).
        static unsigned last_recorded = 0;
        const bool held = moving && ticks % 11 == 6 && ticks > 0;
        const int held_at = held ? ((ticks / 11) % 2 ? 0 : 20) : -1;
        const unsigned before = last_recorded;
        last_recorded = ticks;
        static int blink = 0;  // triangles 22 and 23: 0 away, 1 drawn once since, 2 drawn more
        const bool away = ticks % 22 < 6;
        bool new_keeps = false;
        if (away) blink = 0;
        else if (blink == 0) blink = 1;
        else if (blink == 1) new_keeps = moving, blink = 2;
        if (ticks < 600 && new_keeps) new_held += 2;
        if (ticks < 600) {
          holo_behind += (behind >= 0) + first_behind, holo_first += first_behind;
          holo_held += held ? 2 : 0;
        }
        if (ticks == 600) {
          printf("hologram: %u triangles left behind in ticks 0-599 (%u of them first), %u kept the tick before's, "
                 "%u more kept it in their second tick; the display drawn twice: %u kept it; the two-triangle "
                 "display: %u left behind\n",
                 holo_behind, holo_first, holo_held, new_held, twin_held, small_behind);
        }
        const UINT stride_h = 20;
        d1->IASetInputLayout(lholo);
        d1->VSSetShader(vholo, nullptr, 0);
        // The pillar, the small display and the bobbing display.
        d1->IASetVertexBuffers(0, 1, &vb_more, &stride_h, &off);
        d1->IASetIndexBuffer(ib_more, DXGI_FORMAT_R16_UINT, 0);
        d1->VSSetConstantBuffers(0, 1, &cb_more);
        const bool twin_keeps = moving && ticks % 11 == 8 && ticks > 0;
        if (ticks < 600 && twin_keeps) twin_held += 2;
        // 4: a display of two triangles (the hub's small ones, the worst to look at when half of it is left behind).
        // Of every 17 ticks while the camera moves: three running both triangles are 2 ticks behind (the whole
        // display late), two running its second triangle is, and once its first keeps the tick before's transform.
        const unsigned phase = ticks % 17;
        const bool duo_all = moving && phase >= 3 && phase <= 5, duo_second = moving && (phase == 10 || phase == 11);
        const bool duo_first = moving && phase == 14;
        if (ticks < 600 && ticks > 2) small_behind += duo_all ? 2 : (duo_second || duo_first) ? 1 : 0;
        auto block_of = [&](int o, unsigned t, float* m) {
          holo(t, m);
          m[16] = o == 2 ? 1.0f : 0.5f, m[17] = o == 2 ? 120 / 255.0f : 0.5f, m[18] = o == 2 ? 40 / 255.0f : 0.9f;
          m[3] += 0.01f * (o + 1);  // (a transform of its own)
          if (o == 2) m[7] += 0.03f * sinf(t * 0.3f);
          if (o == 3) {
            const float turn = 0.3f * sinf(t * 0.02f);
            m[0] = m[5] = cosf(turn), m[1] = -sinf(turn), m[4] = sinf(turn);
            m[3] += 0.12f, m[7] -= 0.30f;
          }
          if (o == 4) m[3] += 0.30f, m[7] -= 0.55f;
        };
        for (int o = 0; o < 5; ++o) {  // (3: the small display again, in its second place; 4: the pillar's mesh as
          // two one-triangle draws)
          const int mesh = o == 3 ? 1 : o == 4 ? 0 : o;
          float mb[52], mb_before[52], mb_old[52];
          block_of(o, ticks, mb);
          block_of(o, before, mb_before);
          block_of(o, ticks > 2 ? ticks - 2 : 0, mb_old);
          for (int part = 0; part < (o == 0 ? 1 : o == 4 ? 2 : 4); ++part) {
            const float* use = mb;
            if (twin_keeps && mesh == 1 && part == (o == 3 ? 0 : 2)) use = mb_before;
            if (o == 4 && ticks > 2) {
              if (duo_all || (duo_second && part == 1)) use = mb_old;
              if (duo_first && part == 0) use = mb_before;
            }
            CHECK(d1->Map(cb_more, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
            memcpy(ms.pData, use, 208);
            d1->Unmap(cb_more, 0);
            if (o == 0) d1->DrawIndexed(12, 0, 0);
            else d1->DrawIndexed(3, 12 * mesh + 3 * part, 0);
          }
        }
        d1->IASetVertexBuffers(0, 1, &vb_holo, &stride_h, &off);
        d1->IASetIndexBuffer(ib_holo, DXGI_FORMAT_R16_UINT, 0);
        d1->VSSetConstantBuffers(0, 1, &cb_holo);
        for (int tri = 0; tri < 24; ++tri) {
          if (tri >= 22 && away) continue;
          float hb[52];
          holo(tri == behind ? ticks - 3 : tri == 0 && first_behind ? ticks - 2
               : (held_at >= 0 && (tri == held_at || tri == held_at + 1)) || (tri >= 22 && new_keeps) ? before : ticks, hb);
          CHECK(d1->Map(cb_holo, 0, D3D11_MAP_WRITE_DISCARD, 0, &ms));
          memcpy(ms.pData, hb, 208);
          d1->Unmap(cb_holo, 0);
          d1->DrawIndexed(3, 3 * tri, 0);
        }
      }
      CHECK(d1->FinishCommandList(FALSE, &l1));
      // D2: a sprite built on the CPU in clip space, then the frame copied into the back buffer.
      const float y = 0.6f * cosf(ticks * 0.04f);
      Sprite s[4] = {{{-0.1f, y - 0.1f, 0.4f, 1}, 0xff40c0ff, {0, 1}},
                     {{-0.1f, y + 0.1f, 0.4f, 1}, 0xff40c0ff, {0, 0}},
                     {{0.1f, y - 0.1f, 0.4f, 1}, 0xff40c0ff, {1, 1}},
                     {{0.1f, y + 0.1f, 0.4f, 1}, 0xff40c0ff, {1, 0}}};
      uint8_t data[128] = {};
      memcpy(data, s, sizeof(s));
      d2->UpdateSubresource(vb2, 0, nullptr, data, 0, 0);
      d2->OMSetRenderTargets(1, &rtv, nullptr);
      d2->RSSetViewports(1, &vp);
      d2->IASetInputLayout(l2);
      d2->IASetVertexBuffers(0, 1, &vb2, &stride2, &off);
      d2->IASetIndexBuffer(ib2, DXGI_FORMAT_R16_UINT, 0);
      d2->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      d2->VSSetShader(v2, nullptr, 0);
      d2->PSSetShader(p, nullptr, 0);
      d2->DrawIndexed(4, 0, 0);
      figure(d2, vb_fig_b, ticks, false);
      d2->IASetVertexBuffers(0, 1, &vb_fig_b, &stride2, &off);
      d2->DrawIndexed(4, 0, 0);
      walker(d2, ticks, 2);
      {
        const float k = static_cast<float>(ticks % 20);  // (it speeds up from a crawl: paired, then moving)
        const float ix = -0.92f + 0.002f * k + 0.0002f * k * k, iy = -0.88f, iz = 0.3f + 0.01f * k;
        d2->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
        d2->OMSetRenderTargets(1, &rtv, dsv);
        d2->OMSetDepthStencilState(ds_lequal, 0);
        for (int part = 0; part < 2; ++part) {
          const float hw = part ? 0.035f : 0.06f, hh = part ? 0.025f : 0.06f;
          const float u = part ? 0.001f * static_cast<float>(ticks % 997) : 0.5f;  // (the label: a new image every tick)
          const uint32_t col = part ? 0xffdcdc28u : 0xff2878c8u;
          Sprite q[4] = {{{ix - hw, iy - hh, iz, 1}, col, {u, 1}},
                         {{ix - hw, iy + hh, iz, 1}, col, {u, 0}},
                         {{ix + hw, iy - hh, iz, 1}, col, {u + 0.05f, 1}},
                         {{ix + hw, iy + hh, iz, 1}, col, {u + 0.05f, 0}}};
          uint8_t qd[128] = {};
          memcpy(qd, q, sizeof(q));
          d2->UpdateSubresource(vb_icon[part], 0, nullptr, qd, 0, 0);
          d2->IASetVertexBuffers(0, 1, &vb_icon[part], &stride2, &off);
          d2->PSSetShaderResources(0, 1, part ? &tex_label : &tex_plat);
          d2->DrawIndexed(4, 0, 0);
        }
        ID3D11ShaderResourceView* none = nullptr;
        d2->PSSetShaderResources(0, 1, &none);
        d2->OMSetRenderTargets(1, &rtv, nullptr);
        d2->OMSetDepthStencilState(nullptr, 0);
      }
      // An icon of four triangles around its centre (12 vertices, not indexed, in a buffer with room for more),
      // turning and moving, as the guides' vortex.
      {
        const float fx = 0.6f + 0.15f * sinf(ticks * 0.05f), fy = -0.3f, a = ticks * 0.1f;
        Sprite f[18] = {};
        for (int k = 0; k < 4; ++k) {
          const float a0 = a - k * 1.5707964f, a1 = a0 - 1.5707964f;  // (clockwise: front faces)
          f[k * 3] = {{fx, fy, 0.3f, 1}, 0xff10f0a0u, {0.5f, 0.5f}};
          f[k * 3 + 1] = {{fx + 0.12f * cosf(a0), fy + 0.12f * sinf(a0), 0.3f, 1}, 0xff10f0a0u,
                          {0.5f + 0.5f * cosf(k * 1.5707964f), 0.5f + 0.5f * sinf(k * 1.5707964f)}};
          f[k * 3 + 2] = {{fx + 0.12f * cosf(a1), fy + 0.12f * sinf(a1), 0.3f, 1}, 0xff10f0a0u,
                          {0.5f + 0.5f * cosf((k + 1) * 1.5707964f), 0.5f + 0.5f * sinf((k + 1) * 1.5707964f)}};
        }
        uint8_t fd[512] = {};
        memcpy(fd, f, sizeof(f));
        d2->UpdateSubresource(fan_vb, 0, nullptr, fd, 0, 0);
        d2->IASetVertexBuffers(0, 1, &fan_vb, &stride2, &off);
        d2->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        d2->Draw(12, 0);
        d2->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      }
      // A marker's word: one image drawn twice at about one place, the word first, then its outline 1.2x the size
      // (the guides' "CARN"), moving with a changing speed; as in the game, the copies take turns being a pixel to the
      // right (snapped apart), so neither moves as it did.
      {
        const float mx = -0.6f + 0.12f * sinf(ticks * 0.13f), my = -0.3f + 0.05f * sinf(ticks * 0.21f);
        for (int copy = 0; copy < 2; ++copy) {
          const float k = copy == 0 ? 1.0f : 1.2f, ox = ((ticks + copy) % 2) * 0.0021f;
          const uint32_t col = copy == 0 ? 0xffc030f0u : 0xff30f0f0u;  // (R G B: 240 48 192, then 240 240 48)
          Sprite q[4] = {{{mx + ox - 0.1f * k, my - 0.05f * k, 0.3f, 1}, col, {0.1f, 0.9f}},
                         {{mx + ox - 0.1f * k, my + 0.05f * k, 0.3f, 1}, col, {0.1f, 0.7f}},
                         {{mx + ox + 0.1f * k, my - 0.05f * k, 0.3f, 1}, col, {0.5f, 0.9f}},
                         {{mx + ox + 0.1f * k, my + 0.05f * k, 0.3f, 1}, col, {0.5f, 0.7f}}};
          uint8_t qd[128] = {};
          memcpy(qd, q, sizeof(q));
          ID3D11Buffer* qvb = glyph_vb[(ticks * 7 + 40 + copy) % kGlyphVbs];
          d2->UpdateSubresource(qvb, 0, nullptr, qd, 0, 0);
          d2->IASetVertexBuffers(0, 1, &qvb, &stride2, &off);
          d2->DrawIndexed(4, 0, 0);
        }
      }
      // The text: each glyph's quad written into the next buffer of the pool (the pool turns every tick).
      static const char* const kLines[2] = {"MAKE A SELECTION", "SPECIAL CONTENT"};
      unsigned slot = ticks * 7;
      for (int line = 0; line < 2; ++line) {
        const float ly = line == 0 ? 0.75f : -0.55f + 0.2f * sinf(ticks * 0.05f);
        for (int i = 0; kLines[line][i]; ++i) {
          const int letter = kLines[line][i] - 'A';
          if (letter < 0 || letter >= 26) continue;
          const float lx = -0.6f + 0.075f * i, u = letter / 26.0f;
          const uint32_t col = 0xff000000u | (255u << 16) | ((255u - 9u * letter) << 8) | (20u + 9u * letter);
          Sprite g[4] = {{{lx, ly - 0.04f, 0.3f, 1}, col, {u, 1}},
                         {{lx, ly + 0.04f, 0.3f, 1}, col, {u, 0}},
                         {{lx + 0.05f, ly - 0.04f, 0.3f, 1}, col, {u + 0.03f, 1}},
                         {{lx + 0.05f, ly + 0.04f, 0.3f, 1}, col, {u + 0.03f, 0}}};
          uint8_t gd[128] = {};
          memcpy(gd, g, sizeof(g));
          ID3D11Buffer* gvb = glyph_vb[slot++ % kGlyphVbs];
          d2->UpdateSubresource(gvb, 0, nullptr, gd, 0, 0);
          d2->IASetVertexBuffers(0, 1, &gvb, &stride2, &off);
          d2->DrawIndexed(4, 0, 0);
        }
      }
      // The battle map.
      {
        const float pan = 0.25f * sinf(ticks * 0.05f), w = 2;
        auto quad = [&](float x0, float y0, float x1, float y1, uint32_t col, float u0, float v0, float u1, float v1) {
          Sprite q[4] = {{{x0 * w, y0 * w, 0.3f * w, w}, col, {u0, v1}},
                         {{x0 * w, y1 * w, 0.3f * w, w}, col, {u0, v0}},
                         {{x1 * w, y0 * w, 0.3f * w, w}, col, {u1, v1}},
                         {{x1 * w, y1 * w, 0.3f * w, w}, col, {u1, v0}}};
          uint8_t qd[128] = {};
          memcpy(qd, q, sizeof(q));
          ID3D11Buffer* qvb = glyph_vb[slot++ % kGlyphVbs];
          d2->UpdateSubresource(qvb, 0, nullptr, qd, 0, 0);
          d2->IASetVertexBuffers(0, 1, &qvb, &stride2, &off);
          d2->DrawIndexed(4, 0, 0);
        };
        for (int k = 0; k < 6; ++k) {
          const int i = (k + static_cast<int>(ticks)) % 6;  // the drawing order turns every tick
          const float x = -0.7f + 0.25f * i + pan, y = 0.05f;
          const int kind = i / 3, frame = ((static_cast<int>(ticks) + i) / 5) % 4;
          quad(x, y, x + 0.06f, y + 0.12f, 0xff000000u | (200u << 16) | ((40u + 30u * i) << 8) | 40u, 0.25f * frame,
               0.5f * kind, 0.25f * frame + 0.2f, 0.5f * kind + 0.4f);
          quad(x, y + 0.16f, x + 0.06f, y + 0.18f, 0xff000000u | (60u << 16) | ((40u + 30u * i) << 8) | 200u, 0.9f,
               0.9f, 0.95f, 0.95f);
        }
        const int frame = ((static_cast<int>(ticks) + 6) / 5) % 4;
        quad(-0.4f + pan, -0.25f, -0.34f + pan, -0.13f, 0xff000000u | (200u << 16) | (220u << 8) | 40u, 0.25f * frame,
             0.45f, 0.25f * frame + 0.2f, 0.49f);
      }
      grid(d2, ticks, 1);
      backdrop(d2, ticks, 1);
      d2->CopyResource(bb, rt);
      CHECK(d2->FinishCommandList(FALSE, &l2l));
    }
    imm->ClearRenderTargetView(rtv, black);  // (the title screen's clear on the immediate context)
    imm->ExecuteCommandList(static_list, FALSE);
    imm->ExecuteCommandList(l1, FALSE);
    imm->ExecuteCommandList(l2l, FALSE);
    if (ticks == 250) {  // the back buffers resized in the middle of a tick, as the game does on its title screen
      l1->Release();
      l2l->Release();
      l1 = l2l = nullptr;
      bb->Release();
      CHECK(sc->ResizeBuffers(3, 640, 360, DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_SWAP_CHAIN_FLAG_ALLOW_MODE_SWITCH));
      CHECK(sc->GetBuffer(0, IID_PPV_ARGS(&bb)));
      printf("resized at tick 250\n");
    }
    sc->Present(1, 0);
  }
  QueryPerformanceCounter(&t);
  const double secs = double(t.QuadPart - t0.QuadPart) / f.QuadPart;
  printf("%u ticks in %.2f s: %.1f ticks a second\n", ticks, secs, ticks / secs);

  int status = 0;
  if (debug) {
    ID3D11InfoQueue* q = nullptr;
    if (SUCCEEDED(dev->QueryInterface(IID_PPV_ARGS(&q)))) {
      const UINT64 n = q->GetNumStoredMessages();
      unsigned errors = 0, warnings = 0, shown = 0;
      for (UINT64 i = 0; i < n; ++i) {
        SIZE_T len = 0;
        q->GetMessage(i, nullptr, &len);
        auto* msg = static_cast<D3D11_MESSAGE*>(malloc(len));
        q->GetMessage(i, msg, &len);
        if (msg->Severity <= D3D11_MESSAGE_SEVERITY_WARNING) {
          (msg->Severity == D3D11_MESSAGE_SEVERITY_WARNING ? warnings : errors)++;
          if (shown++ < 8) printf("  debug layer: %.*s\n", static_cast<int>(msg->DescriptionByteLength), msg->pDescription);
        }
        free(msg);
      }
      printf("debug layer: %u errors, %u warnings (of %llu messages)\n", errors, warnings, n);
      if (errors) status = 5;
      q->Release();
    }
  }
  return status;
}
