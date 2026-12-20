#include "render/frame_trace.h"

#include <windows.h>
#include <d3d11_1.h>

#include <cstdarg>
#include <cstdio>
#include <fstream>
#include <mutex>
#include <set>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/pattern.h"
#include "main.h"
#include "render/d3d11_hooks.h"
#include "render/dxgi_format.h"
#include "render/dxgi_hooks.h"
#include "render/frame_stats.h"
#include "render/shader_catalog.h"

namespace nr::trace {
namespace {

std::string (*g_limiter_state)() = nullptr;  // SetLimiterState

// Idle -> Requested (hotkey) -> Recording (a frame) -> Between (our overlay, Present) -> Recording ... -> Idle
enum class State { Idle, Requested, Recording, Between };

constexpr UINT kMaxSrvSlots = 32;  // of 128; enough to see what each pass reads
constexpr UINT kMaxCbSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
constexpr UINT kMaxUavSlots = D3D11_1_UAV_SLOT_COUNT;
constexpr UINT kMaxSamplerSlots = 16;
constexpr UINT kMaxVbSlots = 8;
constexpr UINT kMaxCbDataBytes = 64 * 1024;  // constant buffers larger than this get no contents

std::atomic<State> g_state{State::Idle};
ID3D11DeviceContext* g_immediate = nullptr;

// The game records most of its frame on a deferred context, on another thread than the one that presents. Every
// entry point takes this lock (see Entry below); the Present side holds it while it closes a frame.
std::recursive_mutex g_mutex;
thread_local ID3D11DeviceContext* t_context = nullptr;  // context of the row being written
std::vector<ID3D11DeviceContext*> g_deferred_contexts;   // ctx column: D1, D2, ... in order of first use
std::unordered_map<ID3D11CommandList*, int> g_list_ids;  // command lists finished during the capture
int g_next_list = 1;
std::atomic<int64_t> g_frame_t0{0};  // QPC at the start of the frame being recorded
int64_t g_qpc_freq = 1;
uintptr_t g_exe_begin = 0, g_exe_end = 0;

struct Frame {
  std::string events;
  std::string cbdata;
  std::string timing;
  uint64_t game_frame = 0;
  uint32_t event_count = 0;
  uint32_t immediate_events = 0, deferred_events = 0;
  std::set<DWORD> immediate_threads, deferred_threads;
  int64_t present_returned_us = -1;  // the previous Present's return, relative to this frame's start
  int64_t present_called_us = -1;
  uint32_t snapshots = 0;
  double snapshot_ms = 0.0;
  std::string limiter;  // the frame limiter's state at the end of the frame
  std::string gpu;      // "# gpu" section: event -> GPU microseconds until the next timestamp
  std::string camera;   // "# camera search" section (first frame of a capture)
};

// GPU timestamps: one before every GPU event of a recorded frame, read back at the end of the frame. Each context
// has its own chain: an event's GPU time is the gap to the next timestamp on the same context (a deferred context's
// chain ends at its FinishCommandList, the immediate context's at Present). A deferred context's timestamps run
// when its list is executed; an ExecuteCommandList row's time is the whole list.
constexpr size_t kMaxTimestamps = 16384;
std::vector<ID3D11Query*> g_timestamps;
ID3D11Query* g_disjoint = nullptr;
struct StampRec {
  uint32_t event;
  uint32_t idx;
  uint32_t next = UINT32_MAX;  // the timestamp that ends the event
  bool deferred;
};
std::vector<StampRec> g_stamped;
std::unordered_map<ID3D11DeviceContext*, size_t> g_open_stamp;  // context -> its last StampRec (not yet ended)
size_t g_next_timestamp = 0;

// Raw contents of small constant-buffer versions (camera search) and the camera buffers seen at draws.
std::unordered_map<int, std::vector<uint8_t>> g_small_versions;
std::unordered_map<int, int> g_scene_counts, g_camparam_counts;  // version -> draws that bound it

// Capture state; only touched on the render thread except where noted.
std::vector<Frame> g_frames;
int g_frames_wanted = 1;
std::string g_capture_name;
std::string g_resources;  // resource table, cumulative over the capture (ids stay stable across its frames)
std::string g_states;     // pipeline state table, cumulative
std::unordered_map<ID3D11Resource*, int> g_ids;
std::unordered_map<const void*, int> g_state_ids;
std::filesystem::path g_last_path;

struct BufferInfo {
  int version = 0;        // version of the contents as of now; 0 = unknown
  uint64_t hash = 0;
  void* mapped = nullptr;  // between Map and Unmap
  UINT map_type = 0, map_flags = 0;
  std::string map_caller;
  int64_t map_us = 0;
};
std::unordered_map<ID3D11Resource*, BufferInfo> g_buffers;
int g_next_version = 1;

struct PendingSnapshot {
  ID3D11Buffer* staging;
  int version;
  int resource_id;
  UINT bytes;
};
std::vector<PendingSnapshot> g_pending;

// Timing calls (any thread), aggregated per function, call site and thread.
struct TimingAgg {
  uint32_t count = 0;
  int64_t total = 0, longest = 0;  // QPC ticks spent inside the call
  int64_t first = 0, last = 0;     // QPC of the first and last call
  uint32_t arg_min = UINT32_MAX, arg_max = 0;
};
std::mutex g_timing_mutex;
std::unordered_map<uint64_t, TimingAgg> g_timing[static_cast<int>(timing::Func::Count)];

// ---- formatting helpers --------------------------------------------------------

void Appendf(std::string& out, const char* fmt, ...) {
  char buffer[1024];
  va_list args;
  va_start(args, fmt);
  const int n = vsnprintf(buffer, sizeof(buffer), fmt, args);
  va_end(args);
  if (n > 0) out.append(buffer, static_cast<size_t>(n < static_cast<int>(sizeof(buffer)) ? n : sizeof(buffer) - 1));
}

void AppendHex(std::string& out, const void* data, size_t bytes) {
  static constexpr char kDigits[] = "0123456789abcdef";
  const auto* p = static_cast<const uint8_t*>(data);
  const size_t start = out.size();
  out.resize(start + bytes * 2);
  char* o = out.data() + start;
  for (size_t i = 0; i < bytes; ++i) {
    o[2 * i] = kDigits[p[i] >> 4];
    o[2 * i + 1] = kDigits[p[i] & 15];
  }
}

uint64_t Fnv1a(const void* data, size_t bytes) {
  const auto* p = static_cast<const uint8_t*>(data);
  uint64_t h = 0xcbf29ce484222325ull;
  for (size_t i = 0; i < bytes; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

int64_t Qpc() {
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart;
}

int64_t ToUs(int64_t qpc) { return (qpc - g_frame_t0.load(std::memory_order_relaxed)) * 1000000 / g_qpc_freq; }

void Separator(std::string& out) {
  if (!out.empty()) out += " ; ";
}

// Game exe offsets of the first few return addresses on the stack that lie in the exe: "1a2b3c<4d5e6f".
std::string Caller(int depth = 3) {
  void* frames[24];
  const USHORT n = RtlCaptureStackBackTrace(1, 24, frames, nullptr);
  std::string s;
  int found = 0;
  for (USHORT i = 0; i < n && found < depth; ++i) {
    const auto a = reinterpret_cast<uintptr_t>(frames[i]);
    if (a < g_exe_begin || a >= g_exe_end) continue;
    if (found++) s += '<';
    Appendf(s, "%llx", static_cast<unsigned long long>(a - g_exe_begin));
  }
  return s.empty() ? "-" : s;
}

const char* Pick(const char* const* names, size_t count, UINT value) {
  return value < count && names[value] ? names[value] : "?";
}
#define NR_PICK(table, v) Pick(table, sizeof(table) / sizeof(table[0]), static_cast<UINT>(v))

constexpr const char* kBlend[] = {nullptr,     "0",          "1",           "SRC",       "1-SRC",    "SRCA",
                                  "1-SRCA",    "DSTA",       "1-DSTA",      "DST",       "1-DST",    "SRCA_SAT",
                                  nullptr,     nullptr,      "FACTOR",      "1-FACTOR",  "SRC1",     "1-SRC1",
                                  "SRC1A",     "1-SRC1A"};
constexpr const char* kBlendOp[] = {nullptr, "ADD", "SUB", "REVSUB", "MIN", "MAX"};
constexpr const char* kCompare[] = {nullptr, "NEVER", "LESS", "EQUAL", "LEQUAL", "GREATER", "NOTEQUAL", "GEQUAL",
                                    "ALWAYS"};
constexpr const char* kStencilOp[] = {nullptr, "KEEP", "ZERO", "REPLACE", "INCR_SAT", "DECR_SAT", "INVERT",
                                      "INCR",  "DECR"};
constexpr const char* kCull[] = {nullptr, "NONE", "FRONT", "BACK"};
constexpr const char* kFill[] = {nullptr, nullptr, "WIRE", "SOLID"};
constexpr const char* kAddress[] = {nullptr, "WRAP", "MIRROR", "CLAMP", "BORDER", "MIRROR1"};
constexpr const char* kMap[] = {nullptr, "READ", "WRITE", "READ_WRITE", "WRITE_DISCARD", "WRITE_NO_OVERWRITE"};

std::string BindFlags(UINT flags) {
  static constexpr struct { UINT bit; const char* name; } kFlags[] = {
      {D3D11_BIND_VERTEX_BUFFER, "VB"},   {D3D11_BIND_INDEX_BUFFER, "IB"},      {D3D11_BIND_CONSTANT_BUFFER, "CB"},
      {D3D11_BIND_SHADER_RESOURCE, "SRV"}, {D3D11_BIND_STREAM_OUTPUT, "SO"},     {D3D11_BIND_RENDER_TARGET, "RTV"},
      {D3D11_BIND_DEPTH_STENCIL, "DSV"},  {D3D11_BIND_UNORDERED_ACCESS, "UAV"}};
  std::string s;
  for (const auto& f : kFlags) {
    if (!(flags & f.bit)) continue;
    if (!s.empty()) s += '|';
    s += f.name;
  }
  return s.empty() ? "-" : s;
}

const char* UsageName(D3D11_USAGE usage) {
  switch (usage) {
    case D3D11_USAGE_DEFAULT: return "default";
    case D3D11_USAGE_IMMUTABLE: return "immutable";
    case D3D11_USAGE_DYNAMIC: return "dynamic";
    case D3D11_USAGE_STAGING: return "staging";
  }
  return "?";
}

// ---- resources -----------------------------------------------------------------

struct ResourceInfo {
  D3D11_RESOURCE_DIMENSION dim = D3D11_RESOURCE_DIMENSION_UNKNOWN;
  UINT width = 0, height = 0, depth = 0, mips = 0, array = 0, samples = 0, bytes = 0, stride = 0;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  D3D11_USAGE usage = D3D11_USAGE_DEFAULT;
  UINT bind = 0, misc = 0, cpu = 0;
};

// D3D11 resources use single inheritance, so the downcasts below are safe once GetType has been checked.
ResourceInfo Query(ID3D11Resource* r) {
  ResourceInfo i;
  r->GetType(&i.dim);
  switch (i.dim) {
    case D3D11_RESOURCE_DIMENSION_BUFFER: {
      D3D11_BUFFER_DESC d;
      static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
      i.bytes = d.ByteWidth; i.stride = d.StructureByteStride;
      i.usage = d.Usage; i.bind = d.BindFlags; i.misc = d.MiscFlags; i.cpu = d.CPUAccessFlags;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE1D: {
      D3D11_TEXTURE1D_DESC d;
      static_cast<ID3D11Texture1D*>(r)->GetDesc(&d);
      i.width = d.Width; i.height = 1; i.depth = 1; i.mips = d.MipLevels; i.array = d.ArraySize; i.samples = 1;
      i.format = d.Format; i.usage = d.Usage; i.bind = d.BindFlags; i.misc = d.MiscFlags; i.cpu = d.CPUAccessFlags;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE2D: {
      D3D11_TEXTURE2D_DESC d;
      static_cast<ID3D11Texture2D*>(r)->GetDesc(&d);
      i.width = d.Width; i.height = d.Height; i.depth = 1; i.mips = d.MipLevels; i.array = d.ArraySize;
      i.samples = d.SampleDesc.Count; i.format = d.Format; i.usage = d.Usage; i.bind = d.BindFlags;
      i.misc = d.MiscFlags; i.cpu = d.CPUAccessFlags;
      break;
    }
    case D3D11_RESOURCE_DIMENSION_TEXTURE3D: {
      D3D11_TEXTURE3D_DESC d;
      static_cast<ID3D11Texture3D*>(r)->GetDesc(&d);
      i.width = d.Width; i.height = d.Height; i.depth = d.Depth; i.mips = d.MipLevels; i.array = 1; i.samples = 1;
      i.format = d.Format; i.usage = d.Usage; i.bind = d.BindFlags; i.misc = d.MiscFlags; i.cpu = d.CPUAccessFlags;
      break;
    }
    default: break;
  }
  return i;
}

// Stable id (#n) for a resource over the whole capture; the first sighting adds a row to the resource table.
int IdOf(ID3D11Resource* r, const ResourceInfo& i) {
  auto [it, inserted] = g_ids.try_emplace(r, static_cast<int>(g_ids.size()) + 1);
  if (inserted) {
    static constexpr const char* kDims[] = {"unknown", "buffer", "tex1d", "tex2d", "tex3d"};
    Appendf(g_resources, "#%d\t%s\t", it->second, kDims[i.dim <= 4 ? i.dim : 0]);
    if (i.dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
      Appendf(g_resources, "%uB\tstride=%u\t-\t-\t-", i.bytes, i.stride);
    } else {
      Appendf(g_resources, "%ux%ux%u\t%s\t%u\t%u\t%u", i.width, i.height, i.depth, render::FormatName(i.format),
              i.mips, i.array, i.samples);
    }
    Appendf(g_resources, "\t%s\t%s\t0x%X\t0x%X\n", UsageName(i.usage), BindFlags(i.bind).c_str(), i.misc, i.cpu);
  }
  return it->second;
}

int IdOf(ID3D11Resource* r) { return IdOf(r, Query(r)); }

// "#12 2560x1440 R11G11B10_FLOAT"; a view format that differs from the texture's is shown as VIEW(TEXTURE).
void AppendResource(std::string& out, ID3D11Resource* r, DXGI_FORMAT view_format = DXGI_FORMAT_UNKNOWN) {
  if (!r) {
    out += "null";
    return;
  }
  const ResourceInfo i = Query(r);
  const int id = IdOf(r, i);
  if (i.dim == D3D11_RESOURCE_DIMENSION_BUFFER) {
    Appendf(out, "#%d %uB", id, i.bytes);
    return;
  }
  Appendf(out, "#%d %ux%u", id, i.width, i.height);
  if (i.depth > 1) Appendf(out, "x%u", i.depth);
  if (view_format != DXGI_FORMAT_UNKNOWN && view_format != i.format) {
    Appendf(out, " %s(%s)", render::FormatName(view_format), render::FormatName(i.format));
  } else {
    Appendf(out, " %s", render::FormatName(i.format));
  }
  if (i.samples > 1) Appendf(out, " x%uMSAA", i.samples);
}

// Subresource details of a view, when it does not cover mip 0 / slice 0 of a plain 2D texture.
void AppendViewRange(std::string& out, const D3D11_RENDER_TARGET_VIEW_DESC& d) {
  if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice) {
    Appendf(out, " mip%u", d.Texture2D.MipSlice);
  } else if (d.ViewDimension == D3D11_RTV_DIMENSION_TEXTURE2DARRAY) {
    Appendf(out, " mip%u slice%u+%u", d.Texture2DArray.MipSlice, d.Texture2DArray.FirstArraySlice,
            d.Texture2DArray.ArraySize);
  }
}
void AppendViewRange(std::string& out, const D3D11_DEPTH_STENCIL_VIEW_DESC& d) {
  if (d.ViewDimension == D3D11_DSV_DIMENSION_TEXTURE2DARRAY) {
    Appendf(out, " slice%u+%u", d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  }
  if (d.Flags & D3D11_DSV_READ_ONLY_DEPTH) out += " ro-depth";
  if (d.Flags & D3D11_DSV_READ_ONLY_STENCIL) out += " ro-stencil";
}
void AppendViewRange(std::string& out, const D3D11_SHADER_RESOURCE_VIEW_DESC& d) {
  if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2DARRAY) {
    Appendf(out, " slice%u+%u", d.Texture2DArray.FirstArraySlice, d.Texture2DArray.ArraySize);
  } else if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURECUBE) {
    out += " cube";
  } else if (d.ViewDimension == D3D11_SRV_DIMENSION_BUFFER || d.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX) {
    Appendf(out, " elem%u+%u", d.Buffer.FirstElement, d.Buffer.NumElements);
  }
  if (d.ViewDimension == D3D11_SRV_DIMENSION_TEXTURE2D && d.Texture2D.MostDetailedMip) {
    Appendf(out, " mip%u+", d.Texture2D.MostDetailedMip);
  }
}
void AppendViewRange(std::string& out, const D3D11_UNORDERED_ACCESS_VIEW_DESC& d) {
  if (d.ViewDimension == D3D11_UAV_DIMENSION_BUFFER) {
    Appendf(out, " elem%u+%u", d.Buffer.FirstElement, d.Buffer.NumElements);
    if (d.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_APPEND) out += " append";
    if (d.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_COUNTER) out += " counter";
  } else if (d.ViewDimension == D3D11_UAV_DIMENSION_TEXTURE2D && d.Texture2D.MipSlice) {
    Appendf(out, " mip%u", d.Texture2D.MipSlice);
  }
}

template <class View, class Desc>
void AppendView(std::string& out, View* view) {
  ID3D11Resource* r = nullptr;
  view->GetResource(&r);
  Desc d{};
  view->GetDesc(&d);
  AppendResource(out, r, d.Format);
  AppendViewRange(out, d);
  if (r) r->Release();
}

// ---- pipeline state table -------------------------------------------------------

int StateId(const void* object, const char* prefix, const std::string& description) {
  auto [it, inserted] = g_state_ids.try_emplace(object, static_cast<int>(g_state_ids.size()) + 1);
  if (inserted) Appendf(g_states, "%s%d\t%s\n", prefix, it->second, description.c_str());
  return it->second;
}

std::string Describe(ID3D11BlendState* s) {
  D3D11_BLEND_DESC d;
  s->GetDesc(&d);
  std::string out;
  if (d.AlphaToCoverageEnable) out += "a2c ";
  const int targets = d.IndependentBlendEnable ? 8 : 1;
  for (int i = 0; i < targets; ++i) {
    const auto& t = d.RenderTarget[i];
    if (i && !t.BlendEnable && t.RenderTargetWriteMask == D3D11_COLOR_WRITE_ENABLE_ALL) continue;
    Appendf(out, "rt%d=", i);
    if (t.BlendEnable) {
      Appendf(out, "%s*%s %s %s*%s|A:%s*%s %s %s*%s", "src", NR_PICK(kBlend, t.SrcBlend), NR_PICK(kBlendOp, t.BlendOp),
              "dst", NR_PICK(kBlend, t.DestBlend), "src", NR_PICK(kBlend, t.SrcBlendAlpha),
              NR_PICK(kBlendOp, t.BlendOpAlpha), "dst", NR_PICK(kBlend, t.DestBlendAlpha));
    } else {
      out += "opaque";
    }
    if (t.RenderTargetWriteMask != D3D11_COLOR_WRITE_ENABLE_ALL) Appendf(out, " mask=%X", t.RenderTargetWriteMask);
    out += ' ';
  }
  if (!out.empty() && out.back() == ' ') out.pop_back();
  return out;
}

std::string Describe(ID3D11DepthStencilState* s) {
  D3D11_DEPTH_STENCIL_DESC d;
  s->GetDesc(&d);
  std::string out;
  if (d.DepthEnable) {
    Appendf(out, "depth %s%s", NR_PICK(kCompare, d.DepthFunc),
            d.DepthWriteMask == D3D11_DEPTH_WRITE_MASK_ALL ? " write" : " nowrite");
  } else {
    out += "depth off";
  }
  if (d.StencilEnable) {
    Appendf(out, " stencil r=%02X w=%02X front=%s/%s/%s/%s back=%s/%s/%s/%s", d.StencilReadMask, d.StencilWriteMask,
            NR_PICK(kCompare, d.FrontFace.StencilFunc), NR_PICK(kStencilOp, d.FrontFace.StencilPassOp),
            NR_PICK(kStencilOp, d.FrontFace.StencilFailOp), NR_PICK(kStencilOp, d.FrontFace.StencilDepthFailOp),
            NR_PICK(kCompare, d.BackFace.StencilFunc), NR_PICK(kStencilOp, d.BackFace.StencilPassOp),
            NR_PICK(kStencilOp, d.BackFace.StencilFailOp), NR_PICK(kStencilOp, d.BackFace.StencilDepthFailOp));
  }
  return out;
}

std::string Describe(ID3D11RasterizerState* s) {
  D3D11_RASTERIZER_DESC d;
  s->GetDesc(&d);
  std::string out;
  Appendf(out, "%s cull=%s%s", NR_PICK(kFill, d.FillMode), NR_PICK(kCull, d.CullMode), d.FrontCounterClockwise ? " ccw" : "");
  if (d.DepthBias || d.SlopeScaledDepthBias != 0.0f || d.DepthBiasClamp != 0.0f) {
    Appendf(out, " bias=%d/%g/%g", d.DepthBias, d.SlopeScaledDepthBias, d.DepthBiasClamp);
  }
  if (!d.DepthClipEnable) out += " noclip";
  if (d.ScissorEnable) out += " scissor";
  if (d.MultisampleEnable) out += " msaa";
  if (d.AntialiasedLineEnable) out += " aaline";
  return out;
}

std::string Describe(ID3D11SamplerState* s) {
  D3D11_SAMPLER_DESC d;
  s->GetDesc(&d);
  std::string out;
  Appendf(out, "filter=0x%X addr=%s,%s,%s", d.Filter, NR_PICK(kAddress, d.AddressU), NR_PICK(kAddress, d.AddressV),
          NR_PICK(kAddress, d.AddressW));
  if (d.MaxAnisotropy > 1) Appendf(out, " aniso=%u", d.MaxAnisotropy);
  if (d.MipLODBias != 0.0f) Appendf(out, " bias=%g", d.MipLODBias);
  if (d.ComparisonFunc != D3D11_COMPARISON_NEVER) Appendf(out, " cmp=%s", NR_PICK(kCompare, d.ComparisonFunc));
  Appendf(out, " lod=%g..%g", d.MinLOD, d.MaxLOD);
  return out;
}

template <class S>
int StateIdOf(S* s, const char* prefix) {
  const auto it = g_state_ids.find(s);
  if (it != g_state_ids.end()) return it->second;
  return StateId(s, prefix, Describe(s));
}

void AppendSamplers(std::string& out, const char* stage, ID3D11SamplerState* const* samplers) {
  int last = -1;
  for (int i = 0; i < static_cast<int>(kMaxSamplerSlots); ++i) {
    if (samplers[i]) last = i;
  }
  if (last < 0) return;
  Appendf(out, " %s.smp=", stage);
  for (int i = 0; i <= last; ++i) {
    if (i) out += ',';
    if (samplers[i]) {
      Appendf(out, "ss%d", StateIdOf(samplers[i], "ss"));
      samplers[i]->Release();
    } else {
      out += '-';
    }
  }
}

std::string PipelineState(ID3D11DeviceContext* c) {
  std::string out;
  ID3D11BlendState* bs = nullptr;
  float factor[4] = {};
  UINT mask = 0;
  c->OMGetBlendState(&bs, factor, &mask);
  if (bs) {
    Appendf(out, "bs%d", StateIdOf(bs, "bs"));
    bs->Release();
  } else {
    out += "bs-";
  }
  if (factor[0] != 1.0f || factor[1] != 1.0f || factor[2] != 1.0f || factor[3] != 1.0f) {
    Appendf(out, " bf=%g,%g,%g,%g", factor[0], factor[1], factor[2], factor[3]);
  }
  if (mask != 0xFFFFFFFF) Appendf(out, " sm=%X", mask);

  ID3D11DepthStencilState* ds = nullptr;
  UINT ref = 0;
  c->OMGetDepthStencilState(&ds, &ref);
  if (ds) {
    Appendf(out, " ds%d", StateIdOf(ds, "ds"));
    ds->Release();
  } else {
    out += " ds-";
  }
  if (ref) Appendf(out, " ref=%u", ref);

  ID3D11RasterizerState* rs = nullptr;
  c->RSGetState(&rs);
  if (rs) {
    Appendf(out, " rs%d", StateIdOf(rs, "rs"));
    rs->Release();
  } else {
    out += " rs-";
  }

  ID3D11SamplerState* samplers[kMaxSamplerSlots] = {};
  c->PSGetSamplers(0, kMaxSamplerSlots, samplers);
  AppendSamplers(out, "ps", samplers);
  c->VSGetSamplers(0, kMaxSamplerSlots, samplers);
  AppendSamplers(out, "vs", samplers);
  return out;
}

std::string InputAssembler(ID3D11DeviceContext* c) {
  std::string out;
  D3D11_PRIMITIVE_TOPOLOGY topo = D3D11_PRIMITIVE_TOPOLOGY_UNDEFINED;
  c->IAGetPrimitiveTopology(&topo);
  static constexpr const char* kTopo[] = {"undef", "points", "lines", "linestrip", "tris", "tristrip"};
  if (topo <= D3D11_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP) Appendf(out, "%s", kTopo[topo]);
  else if (topo >= D3D11_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) Appendf(out, "patch%d", topo - 32);
  else Appendf(out, "topo%d", topo);

  ID3D11Buffer* ib = nullptr;
  DXGI_FORMAT ib_format = DXGI_FORMAT_UNKNOWN;
  UINT ib_offset = 0;
  c->IAGetIndexBuffer(&ib, &ib_format, &ib_offset);
  if (ib) {
    Appendf(out, " ib=#%d %s", IdOf(ib), ib_format == DXGI_FORMAT_R32_UINT ? "u32" : "u16");
    if (ib_offset) Appendf(out, "@%u", ib_offset);
    ib->Release();
  }
  ID3D11Buffer* vbs[kMaxVbSlots] = {};
  UINT strides[kMaxVbSlots] = {}, offsets[kMaxVbSlots] = {};
  c->IAGetVertexBuffers(0, kMaxVbSlots, vbs, strides, offsets);
  for (UINT i = 0; i < kMaxVbSlots; ++i) {
    if (!vbs[i]) continue;
    Appendf(out, " vb%u=#%d s%u", i, IdOf(vbs[i]), strides[i]);
    if (offsets[i]) Appendf(out, "@%u", offsets[i]);
    vbs[i]->Release();
  }
  return out;
}

// ---- constant buffer contents --------------------------------------------------

// Records `data` as a new version of buffer `r`, unless it equals the version already known.
int RecordVersion(ID3D11Resource* r, const void* data, UINT bytes, bool* unchanged) {
  BufferInfo& b = g_buffers[r];
  const uint64_t h = Fnv1a(data, bytes);
  if (b.version && b.hash == h) {
    if (unchanged) *unchanged = true;
    return b.version;
  }
  if (unchanged) *unchanged = false;
  b.version = g_next_version++;
  b.hash = h;
  if (bytes <= 256) {
    const auto* p = static_cast<const uint8_t*>(data);
    g_small_versions[b.version].assign(p, p + bytes);
  }
  Frame& f = g_frames.back();
  Appendf(f.cbdata, "v%d\t#%d\t%u\t", b.version, IdOf(r), bytes);
  AppendHex(f.cbdata, data, bytes);
  f.cbdata += '\n';
  return b.version;
}

bool WantsContents(const ResourceInfo& i) {
  return i.dim == D3D11_RESOURCE_DIMENSION_BUFFER && (i.bind & D3D11_BIND_CONSTANT_BUFFER) &&
         i.bytes <= kMaxCbDataBytes;
}

// Version of a bound constant buffer's contents at this point of the frame. Unknown contents (the buffer
// was last written before the capture) are copied to a staging buffer now and read at the end of the frame.
int VersionForDraw(ID3D11DeviceContext* c, ID3D11Buffer* cb) {
  BufferInfo& b = g_buffers[cb];
  if (b.version) return b.version;
  if (c != g_immediate) return 0;  // (a copy on a deferred context runs when its list does: maybe after the readback)
  const ResourceInfo i = Query(cb);
  if (!WantsContents(i)) return 0;

  ID3D11Device* device = nullptr;
  c->GetDevice(&device);
  if (!device) return 0;
  D3D11_BUFFER_DESC d{};
  d.ByteWidth = i.bytes;
  d.Usage = D3D11_USAGE_STAGING;
  d.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  ID3D11Buffer* staging = nullptr;
  const HRESULT hr = device->CreateBuffer(&d, nullptr, &staging);
  device->Release();
  if (FAILED(hr) || !staging) return 0;
  render::raw::CopyResource(c, staging, cb);

  b.version = g_next_version++;
  b.hash = 0;  // contents not known on the CPU until the snapshot is read
  g_pending.push_back({staging, b.version, IdOf(cb, i), i.bytes});
  return b.version;
}

void ResolveSnapshots() {
  if (g_pending.empty()) return;
  const int64_t t0 = Qpc();
  Frame& f = g_frames.back();
  for (const PendingSnapshot& p : g_pending) {
    D3D11_MAPPED_SUBRESOURCE m{};
    if (SUCCEEDED(render::raw::Map(g_immediate, p.staging, 0, D3D11_MAP_READ, 0, &m)) && m.pData) {
      Appendf(f.cbdata, "v%d\t#%d\t%u\t", p.version, p.resource_id, p.bytes);
      AppendHex(f.cbdata, m.pData, p.bytes);
      f.cbdata += " snapshot\n";
      if (p.bytes <= 256) {
        const auto* d = static_cast<const uint8_t*>(m.pData);
        g_small_versions[p.version].assign(d, d + p.bytes);
      }
      render::raw::Unmap(g_immediate, p.staging, 0);
    }
    p.staging->Release();
  }
  f.snapshots += static_cast<uint32_t>(g_pending.size());
  f.snapshot_ms += static_cast<double>(Qpc() - t0) * 1000.0 / static_cast<double>(g_qpc_freq);
  g_pending.clear();
}

// ---- shader bindings -------------------------------------------------------------

template <class Shader>
void AppendShader(std::string& out, const char* stage, Shader* shader) {
  if (!shader) return;
  Separator(out);
  Appendf(out, "%s=%016llx", stage, static_cast<unsigned long long>(shaders::HashOf(shader)));
}

void AppendSrvs(std::string& out, const char* stage, ID3D11ShaderResourceView* const* srvs, UINT count) {
  for (UINT i = 0; i < count; ++i) {
    if (!srvs[i]) continue;
    Separator(out);
    Appendf(out, "%s.t%u=", stage, i);
    AppendView<ID3D11ShaderResourceView, D3D11_SHADER_RESOURCE_VIEW_DESC>(out, srvs[i]);
    srvs[i]->Release();
  }
}

// "vs.b1=#12 256B v34"; "@first+count" (in 16-byte constants) when bound with an offset (*SetConstantBuffers1).
void AppendCbs(std::string& out, ID3D11DeviceContext* c, const char* stage, ID3D11Buffer* const* cbs,
               const UINT* first, const UINT* num) {
  for (UINT i = 0; i < kMaxCbSlots; ++i) {
    if (!cbs[i]) continue;
    Separator(out);
    Appendf(out, "%s.b%u=", stage, i);
    AppendResource(out, cbs[i]);
    if (first && num && (first[i] != 0 || num[i] < 4096)) Appendf(out, " @%u+%u", first[i], num[i]);
    const int v = VersionForDraw(c, cbs[i]);
    if (v) Appendf(out, " v%d", v);
    // Remember the 3D camera buffers for the camera search: b0 SceneBuffer (256 B) and ps b13 CamParam (32 B).
    if (v && i == 0 && stage[0] == 'v') {
      D3D11_BUFFER_DESC d;
      cbs[i]->GetDesc(&d);
      if (d.ByteWidth == 256) ++g_scene_counts[v];
    }
    if (v && i == 13 && stage[0] == 'p') ++g_camparam_counts[v];
    cbs[i]->Release();
  }
}

enum class Stage { VS, HS, DS, GS, PS, CS };

void AppendStageCbs(std::string& out, ID3D11DeviceContext* c, Stage stage) {
  ID3D11Buffer* cbs[kMaxCbSlots] = {};
  UINT first[kMaxCbSlots] = {}, num[kMaxCbSlots] = {};
  ID3D11DeviceContext1* c1 = nullptr;
  const bool has1 = SUCCEEDED(c->QueryInterface(IID_PPV_ARGS(&c1)));
  const char* name = "";
  switch (stage) {
    case Stage::VS: name = "vs"; has1 ? c1->VSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->VSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
    case Stage::HS: name = "hs"; has1 ? c1->HSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->HSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
    case Stage::DS: name = "ds"; has1 ? c1->DSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->DSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
    case Stage::GS: name = "gs"; has1 ? c1->GSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->GSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
    case Stage::PS: name = "ps"; has1 ? c1->PSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->PSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
    case Stage::CS: name = "cs"; has1 ? c1->CSGetConstantBuffers1(0, kMaxCbSlots, cbs, first, num) : c->CSGetConstantBuffers(0, kMaxCbSlots, cbs); break;
  }
  if (c1) c1->Release();
  AppendCbs(out, c, name, cbs, has1 ? first : nullptr, has1 ? num : nullptr);
}

void AppendViewport(std::string& out, ID3D11DeviceContext* c) {
  UINT count = D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE;
  D3D11_VIEWPORT vp[D3D11_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE]{};
  c->RSGetViewports(&count, vp);
  if (!count) return;
  Appendf(out, "%gx%g@%g,%g", vp[0].Width, vp[0].Height, vp[0].TopLeftX, vp[0].TopLeftY);
  if (vp[0].MinDepth != 0.0f || vp[0].MaxDepth != 1.0f) Appendf(out, " z%g..%g", vp[0].MinDepth, vp[0].MaxDepth);
  if (count > 1) Appendf(out, " (+%u viewports)", count - 1);
}

// ---- rows ----------------------------------------------------------------------

// ctx column: I = the immediate context, D1, D2, ... = the game's deferred contexts; then ":" and the thread id.
int DeferredIndex(ID3D11DeviceContext* c) {
  for (size_t i = 0; i < g_deferred_contexts.size(); ++i) {
    if (g_deferred_contexts[i] == c) return static_cast<int>(i) + 1;
  }
  g_deferred_contexts.push_back(c);
  return static_cast<int>(g_deferred_contexts.size());
}

// Columns: event, t_us, ctx, call, caller, args, ia, shaders, state, outputs, inputs, constants, viewport
void WriteRow(const char* call, const std::string& caller, const std::string& args, const std::string& ia,
              const std::string& shaders, const std::string& state, const std::string& outputs,
              const std::string& inputs, const std::string& constants, const std::string& viewport,
              int64_t t_us = INT64_MIN) {
  Frame& f = g_frames.back();
  if (t_us == INT64_MIN) t_us = ToUs(Qpc());
  const DWORD tid = GetCurrentThreadId();
  char ctx[32];
  if (t_context && t_context != g_immediate) {
    snprintf(ctx, sizeof(ctx), "D%d:%lu", DeferredIndex(t_context), tid);
    ++f.deferred_events;
    f.deferred_threads.insert(tid);
  } else {
    snprintf(ctx, sizeof(ctx), "I:%lu", tid);
    ++f.immediate_events;
    f.immediate_threads.insert(tid);
  }
  Appendf(f.events, "%u\t%lld\t%s\t%s\t", f.event_count++, static_cast<long long>(t_us), ctx, call);
  f.events += caller + '\t' + args + '\t' + ia + '\t' + shaders + '\t' + state + '\t' + outputs + '\t' + inputs +
              '\t' + constants + '\t' + viewport + '\n';
}

// ---- GPU timing ------------------------------------------------------------------

// A timestamp before a GPU event; it also ends the context's previous event.
void Stamp(ID3D11DeviceContext* c) {
  if (g_next_timestamp >= g_timestamps.size()) return;
  const auto idx = static_cast<uint32_t>(g_next_timestamp++);
  c->End(g_timestamps[idx]);
  const auto open = g_open_stamp.find(c);
  if (open != g_open_stamp.end()) g_stamped[open->second].next = idx;
  g_open_stamp[c] = g_stamped.size();
  g_stamped.push_back({g_frames.back().event_count, idx, UINT32_MAX, c != g_immediate});
}

// The end of a context's chain: its last event ends here (a command list's end, or the frame's).
void EndChain(ID3D11DeviceContext* c) {
  const auto open = g_open_stamp.find(c);
  if (open == g_open_stamp.end()) return;
  if (g_next_timestamp < g_timestamps.size()) {
    const auto idx = static_cast<uint32_t>(g_next_timestamp++);
    c->End(g_timestamps[idx]);
    g_stamped[open->second].next = idx;
  }
  g_open_stamp.erase(open);
}

void StartGpuTiming() {
  g_stamped.clear();
  g_open_stamp.clear();
  g_next_timestamp = 0;
  if (!g_immediate) return;
  if (g_timestamps.empty()) {
    ID3D11Device* device = nullptr;
    g_immediate->GetDevice(&device);
    if (!device) return;
    D3D11_QUERY_DESC d{D3D11_QUERY_TIMESTAMP_DISJOINT, 0};
    device->CreateQuery(&d, &g_disjoint);
    d.Query = D3D11_QUERY_TIMESTAMP;
    g_timestamps.reserve(kMaxTimestamps);
    for (size_t i = 0; i < kMaxTimestamps; ++i) {
      ID3D11Query* q = nullptr;
      if (FAILED(device->CreateQuery(&d, &q))) break;
      g_timestamps.push_back(q);
    }
    device->Release();
  }
  if (g_disjoint) g_immediate->Begin(g_disjoint);
}

void EndGpuTiming(Frame& f) {
  if (!g_disjoint) return;
  ID3D11DeviceContext* c = g_immediate;
  EndChain(c);           // the end of the immediate context's last event
  g_open_stamp.clear();  // a deferred chain not ended by FinishCommandList has no time for its last event
  c->End(g_disjoint);
  c->Flush();
  if (g_stamped.empty()) return;
  // A deferred list that was not executed by now never answers: wait 1 s at most.
  const int64_t deadline = Qpc() + g_qpc_freq;
  D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj{};
  HRESULT hr;
  while ((hr = c->GetData(g_disjoint, &dj, sizeof(dj), 0)) == S_FALSE && Qpc() < deadline) SwitchToThread();
  if (hr != S_OK || dj.Disjoint || !dj.Frequency) {
    f.gpu = hr != S_OK ? "# timestamps: no answer within 1 s\n" : "# timestamps disjoint: not usable\n";
    return;
  }
  const size_t count = g_next_timestamp;
  std::vector<uint64_t> ts(count, 0);
  std::vector<char> have(count, 0);
  uint32_t missing = 0;
  for (size_t i = 0; i < count; ++i) {
    while ((hr = c->GetData(g_timestamps[i], &ts[i], sizeof(uint64_t), 0)) == S_FALSE && Qpc() < deadline) {
      SwitchToThread();
    }
    have[i] = hr == S_OK;
    if (!have[i]) ++missing;
  }
  double immediate = 0.0, deferred = 0.0;
  for (const StampRec& r : g_stamped) {
    if (r.next == UINT32_MAX || !have[r.idx] || !have[r.next] || ts[r.next] < ts[r.idx]) continue;
    const double us = static_cast<double>(ts[r.next] - ts[r.idx]) * 1e6 / static_cast<double>(dj.Frequency);
    (r.deferred ? deferred : immediate) += us;
    Appendf(f.gpu, "%u\t%.1f\n", r.event, us);
  }
  Appendf(f.gpu, "# total\t%.1f\n", immediate);
  Appendf(f.gpu, "# deferred-context events (inside the ExecuteCommandList times)\t%.1f\n", deferred);
  if (missing) Appendf(f.gpu, "# %u timestamps did not answer (lists not executed by the end of the frame)\n", missing);
}

// ---- camera search -------------------------------------------------------------

// Searches the game's writable memory for the camera values the frame used (camera position from b13,
// view matrices from b0), to locate the game's camera struct. Our own copies of the values are skipped.
void CameraSearch(Frame& f) {
  auto pick = [](const std::unordered_map<int, int>& counts) {
    int best = 0, n = 0;
    for (const auto& [v, c] : counts) {
      if (c > n) {
        n = c;
        best = v;
      }
    }
    return best;
  };
  struct Needle {
    const char* name;
    std::vector<uint8_t> bytes;
    int found = 0;
  };
  std::vector<Needle> needles;
  const auto cam = g_small_versions.find(pick(g_camparam_counts));
  if (cam != g_small_versions.end() && cam->second.size() >= 28) {
    needles.push_back({"g_CameraVec.xyz", {cam->second.begin() + 16, cam->second.begin() + 28}});
  }
  const auto scene = g_small_versions.find(pick(g_scene_counts));
  if (scene != g_small_versions.end() && scene->second.size() == 256) {
    const auto& s = scene->second;
    needles.push_back({"g_View", {s.begin(), s.begin() + 64}});
    needles.push_back({"g_View.row0", {s.begin(), s.begin() + 16}});
    needles.push_back({"g_ViewProjection", {s.begin() + 128, s.begin() + 192}});
    needles.push_back({"g_ViewInverseMatrix", {s.begin() + 192, s.end()}});
    needles.push_back({"g_ViewInverse.row3", {s.begin() + 240, s.end()}});
    needles.push_back({"g_ViewInverse.col3", {}});
    float col[4];
    for (int i = 0; i < 4; ++i) memcpy(&col[i], s.data() + 192 + (i * 4 + 3) * 4, 4);
    needles.back().bytes.assign(reinterpret_cast<uint8_t*>(col), reinterpret_cast<uint8_t*>(col) + 12);
  }
  if (needles.empty()) {
    f.camera = "# no camera constants seen\n";
    return;
  }
  for (const Needle& n : needles) {
    Appendf(f.camera, "# needle %s =", n.name);
    for (size_t i = 0; i + 4 <= n.bytes.size(); i += 4) {
      float v;
      memcpy(&v, n.bytes.data() + i, 4);
      Appendf(f.camera, " %g", v);
    }
    f.camera += '\n';
  }

  auto ours = [](const uint8_t* p) {
    for (const auto& [v, data] : g_small_versions) {
      if (p >= data.data() && p < data.data() + data.size()) return true;
    }
    return false;
  };
  const int64_t t0 = Qpc();
  constexpr size_t kChunk = 4 << 20;
  std::vector<uint8_t> buffer(kChunk + 64);
  uint64_t scanned = 0;
  MEMORY_BASIC_INFORMATION mbi{};
  for (uint8_t* p = nullptr; VirtualQuery(p, &mbi, sizeof(mbi)) == sizeof(mbi);
       p = static_cast<uint8_t*>(mbi.BaseAddress) + mbi.RegionSize) {
    const DWORD prot = mbi.Protect & 0xFF;
    const bool rw = prot == PAGE_READWRITE || prot == PAGE_EXECUTE_READWRITE || prot == PAGE_WRITECOPY;
    if (mbi.State != MEM_COMMIT || !rw || (mbi.Protect & (PAGE_GUARD | PAGE_NOCACHE | PAGE_WRITECOMBINE)) ||
        (mbi.Type != MEM_PRIVATE && mbi.Type != MEM_IMAGE)) {
      continue;
    }
    auto* base = static_cast<uint8_t*>(mbi.BaseAddress);
    for (size_t off = 0; off < mbi.RegionSize; off += kChunk) {
      const size_t len = std::min(kChunk + 64, mbi.RegionSize - off);
      if (!pattern::SafeRead(base + off, buffer.data(), len)) continue;
      scanned += len;
      for (size_t i = 0; i + 16 <= len; i += 4) {
        for (Needle& n : needles) {
          if (n.found >= 24 || i + n.bytes.size() > len) continue;
          if (memcmp(buffer.data() + i, n.bytes.data(), n.bytes.size()) != 0) continue;
          uint8_t* hit = base + off + i;
          if (ours(hit)) continue;
          ++n.found;
          const uintptr_t a = reinterpret_cast<uintptr_t>(hit);
          Appendf(f.camera, "%s\t%llx\t%s", n.name, static_cast<unsigned long long>(a),
                  mbi.Type == MEM_IMAGE ? "image" : "private");
          if (a >= g_exe_begin && a < g_exe_end) {
            Appendf(f.camera, " exe+%llx", static_cast<unsigned long long>(a - g_exe_begin));
          }
          Appendf(f.camera, "\tregion %llx+%llx\t", static_cast<unsigned long long>(
                  reinterpret_cast<uintptr_t>(mbi.AllocationBase)), static_cast<unsigned long long>(mbi.RegionSize));
          // 256 bytes before and 256 after, for the struct layout.
          uint8_t around[512];
          if (pattern::SafeRead(hit - 256, around, sizeof(around))) AppendHex(f.camera, around, sizeof(around));
          f.camera += '\n';
        }
      }
    }
  }
  Appendf(f.camera, "# scanned %.0f MB in %.0f ms\n", static_cast<double>(scanned) / 1048576.0,
          static_cast<double>(Qpc() - t0) * 1000.0 / static_cast<double>(g_qpc_freq));
}

void CloseTiming(Frame& f) {
  std::lock_guard lock(g_timing_mutex);
  for (int fn = 0; fn < static_cast<int>(timing::Func::Count); ++fn) {
    for (const auto& [key, a] : g_timing[fn]) {
      const auto rva = static_cast<uint32_t>(key >> 32);
      const auto tid = static_cast<uint32_t>(key);
      Appendf(f.timing, "%s\t%x\t%u\t%u\t%.1f\t%.1f\t%lld\t%lld", timing::FuncName(static_cast<timing::Func>(fn)), rva,
              tid, a.count, static_cast<double>(a.total) * 1e6 / static_cast<double>(g_qpc_freq),
              static_cast<double>(a.longest) * 1e6 / static_cast<double>(g_qpc_freq),
              static_cast<long long>(ToUs(a.first)), static_cast<long long>(ToUs(a.last)));
      if (a.arg_min != UINT32_MAX) Appendf(f.timing, "\t%u\t%u\n", a.arg_min, a.arg_max);
      else f.timing += "\t-\t-\n";
    }
    g_timing[fn].clear();
  }
}

void BeginFrame() {
  g_frames.emplace_back();
  g_frames.back().game_frame = stats::Get().frame_index;
  g_frame_t0.store(Qpc(), std::memory_order_relaxed);
  {
    std::lock_guard lock(g_timing_mutex);
    for (auto& m : g_timing) m.clear();
  }
  g_scene_counts.clear();
  g_camparam_counts.clear();
  StartGpuTiming();
  g_state = State::Recording;
}

void EndFrame() {
  Frame& f = g_frames.back();
  f.present_called_us = ToUs(Qpc());
  const auto& sc = render::GameSwapChain();
  std::string args;
  Appendf(args, "sync=%u flags=0x%X", sc.last_sync_interval, sc.last_present_flags);
  WriteRow("Present", Caller(6), args, "", "", "", "", "", "", "", f.present_called_us);
  g_state = State::Between;  // timing calls stop here; our snapshot reads below are not traced
  EndGpuTiming(f);
  ResolveSnapshots();
  if (g_frames.size() == 1 && Settings().trace_camera_search) CameraSearch(f);
  CloseTiming(f);
  f.limiter = g_limiter_state ? g_limiter_state() : std::string();
}

void WriteCapture() {
  const std::filesystem::path dir = GetPaths().data_dir / L"traces";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);
  const auto& sc = render::GameSwapChain();

  for (size_t k = 0; k < g_frames.size(); ++k) {
    const Frame& f = g_frames[k];
    wchar_t name[96];
    swprintf_s(name, L"frame_%hs_f%zu.tsv", g_capture_name.c_str(), k + 1);
    const std::filesystem::path path = dir / name;

    std::string header;
    Appendf(header, "# Disgaea5-OEM-Plus frame trace v3\n# game build: %s\n", Game().build_name);
    Appendf(header, "# capture %s, frame %zu of %zu, game frame %llu, swap chain %ux%u %s\n", g_capture_name.c_str(),
            k + 1, g_frames.size(), static_cast<unsigned long long>(f.game_frame), sc.width, sc.height,
            render::FormatName(sc.format));
    auto threads = [](const std::set<DWORD>& t) {
      std::string out;
      for (DWORD id : t) Appendf(out, "%s%lu", out.empty() ? "" : ",", id);
      return out.empty() ? std::string("-") : out;
    };
    Appendf(header, "# %u events: %u on the immediate context (threads %s), %u on deferred contexts (threads %s)\n",
            f.event_count, f.immediate_events, threads(f.immediate_threads).c_str(), f.deferred_events,
            threads(f.deferred_threads).c_str());
    Appendf(header, "# %u constant buffer snapshots (%.1f ms GPU readback at the end of the frame)\n", f.snapshots,
            f.snapshot_ms);
    Appendf(header,
            "# t_us: microseconds since this frame's recording began (just before the previous Present call); "
            "previous Present returned at %lld, this Present called at %lld\n",
            static_cast<long long>(f.present_returned_us), static_cast<long long>(f.present_called_us));
    Appendf(header, "# caller: game exe offsets of the call site and its callers; timing hooks: %d import slots\n",
            timing::PatchedCount());
    Appendf(header, "# frame limiter: %s\n", f.limiter.empty() ? "not found" : f.limiter.c_str());
    header += "# ctx: I = immediate context, Dn = the game's deferred context n; then the thread. A deferred "
              "context's rows run on the GPU at the ExecuteCommandList of the list its FinishCommandList made\n";
    header += "event\tt_us\tctx\tcall\tcaller\targs\tia\tshaders\tstate\toutputs\tinputs\tconstants\tviewport\n";

    std::ofstream file(path, std::ios::binary);
    file << header << f.events;
    file << "\n# states\nid\tdescription\n" << g_states;
    file << "\n# resources\nid\ttype\tsize\tformat\tmips\tarray\tsamples\tusage\tbind\tmisc\tcpu\n" << g_resources;
    file << "\n# timing\nfunc\tcaller\tthread\tcount\ttotal_us\tlongest_us\tfirst_us\tlast_us\targ_min\targ_max\n"
         << f.timing;
    file << "\n# gpu\nevent\tgpu_us\n" << f.gpu;
    if (!f.camera.empty()) file << "\n# camera search\nneedle\taddress\ttype\tregion\tbytes_around\n" << f.camera;
    file << "\n# cbdata\nversion\tresource\tbytes\thex\n" << f.cbdata;
    file.close();
    g_last_path = path;
    NR_INFO("Frame trace written: %s (%u events, %u snapshots)", log::Narrow(path.wstring()).c_str(), f.event_count,
            f.snapshots);
  }
}

void ResetCapture() {
  for (const PendingSnapshot& p : g_pending) p.staging->Release();
  g_pending.clear();
  g_frames.clear();
  g_frames.shrink_to_fit();
  g_resources.clear();
  g_states.clear();
  g_ids.clear();
  g_state_ids.clear();
  g_buffers.clear();
  g_next_version = 1;
  g_small_versions.clear();
  g_deferred_contexts.clear();
  g_list_ids.clear();
  g_next_list = 1;
}

// Every recording entry point: holds the lock and says whether a frame is being recorded (the frame may have closed
// on the presenting thread while this one waited for the lock).
class Entry {
 public:
  explicit Entry(ID3D11DeviceContext* c) : lock_(g_mutex) {
    ok_ = g_state.load(std::memory_order_relaxed) == State::Recording && !g_frames.empty();
    t_context = c;
  }
  ~Entry() { t_context = nullptr; }
  Entry(const Entry&) = delete;
  Entry& operator=(const Entry&) = delete;
  bool ok() const { return ok_; }

 private:
  std::lock_guard<std::recursive_mutex> lock_;
  bool ok_;
};

}  // namespace

void SetImmediateContext(ID3D11DeviceContext* context) {
  g_immediate = context;
  LARGE_INTEGER f;
  QueryPerformanceFrequency(&f);
  g_qpc_freq = f.QuadPart ? f.QuadPart : 1;
  g_exe_begin = reinterpret_cast<uintptr_t>(GetModuleHandleW(nullptr));
  g_exe_end = g_exe_begin + Game().image_size;
}

void Request() {
  State expected = State::Idle;
  if (g_state.compare_exchange_strong(expected, State::Requested)) NR_INFO("Frame trace requested");
}

void OnPresentBegin() {
  if (g_state.load(std::memory_order_relaxed) != State::Recording) return;
  const Entry e(nullptr);
  if (!e.ok()) return;
  EndFrame();
  if (static_cast<int>(g_frames.size()) < g_frames_wanted) return;  // the next frame starts at OnPresentEnd
  WriteCapture();
  ResetCapture();
  g_state = State::Idle;
}

void OnPresentEnd() {
  if (g_state.load(std::memory_order_relaxed) == State::Idle) return;
  const std::lock_guard lock(g_mutex);
  const State s = g_state.load(std::memory_order_relaxed);
  if (s == State::Requested) {
    ResetCapture();
    g_frames_wanted = Settings().trace_frames;
    SYSTEMTIME t;
    GetLocalTime(&t);
    char name[32];
    sprintf_s(name, "%04u%02u%02u_%02u%02u%02u", t.wYear, t.wMonth, t.wDay, t.wHour, t.wMinute, t.wSecond);
    g_capture_name = name;
    BeginFrame();
  } else if (s == State::Between) {
    BeginFrame();
  }
}

void OnPresentReturned() {
  if (g_state.load(std::memory_order_relaxed) != State::Recording) return;
  const Entry e(nullptr);
  if (e.ok()) g_frames.back().present_returned_us = ToUs(Qpc());
}

bool Recording(ID3D11DeviceContext*) { return g_state.load(std::memory_order_relaxed) == State::Recording; }

bool TimingActive() { return g_state.load(std::memory_order_relaxed) == State::Recording; }

void Draw(ID3D11DeviceContext* c, const char* call, const DrawArgs& a) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);
  const std::string caller = Caller();
  std::string args, ia, shaders, state, outputs, inputs, constants, viewport;
  if (a.indirect) {
    Appendf(args, "indirect=#%d@%u", IdOf(a.indirect), a.indirect_offset);
  } else {
    Appendf(args, "n=%u inst=%u", a.count, a.instances);
    if (a.start) Appendf(args, " first=%u", a.start);
    if (a.base_vertex) Appendf(args, " base=%d", a.base_vertex);
    if (a.start_instance) Appendf(args, " firstinst=%u", a.start_instance);
  }
  ia = InputAssembler(c);

  ID3D11VertexShader* vs = nullptr;
  ID3D11HullShader* hs = nullptr;
  ID3D11DomainShader* ds = nullptr;
  ID3D11GeometryShader* gs = nullptr;
  ID3D11PixelShader* ps = nullptr;
  c->VSGetShader(&vs, nullptr, nullptr);
  c->HSGetShader(&hs, nullptr, nullptr);
  c->DSGetShader(&ds, nullptr, nullptr);
  c->GSGetShader(&gs, nullptr, nullptr);
  c->PSGetShader(&ps, nullptr, nullptr);
  AppendShader(shaders, "vs", vs);
  AppendShader(shaders, "hs", hs);
  AppendShader(shaders, "ds", ds);
  AppendShader(shaders, "gs", gs);
  AppendShader(shaders, "ps", ps);

  state = PipelineState(c);

  ID3D11RenderTargetView* rtvs[D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT] = {};
  ID3D11DepthStencilView* dsv = nullptr;
  ID3D11UnorderedAccessView* om_uavs[D3D11_PS_CS_UAV_REGISTER_COUNT] = {};
  c->OMGetRenderTargetsAndUnorderedAccessViews(D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT, rtvs, &dsv, 0,
                                               D3D11_PS_CS_UAV_REGISTER_COUNT, om_uavs);
  for (UINT i = 0; i < D3D11_SIMULTANEOUS_RENDER_TARGET_COUNT; ++i) {
    if (!rtvs[i]) continue;
    Separator(outputs);
    Appendf(outputs, "rt%u=", i);
    AppendView<ID3D11RenderTargetView, D3D11_RENDER_TARGET_VIEW_DESC>(outputs, rtvs[i]);
    rtvs[i]->Release();
  }
  if (dsv) {
    Separator(outputs);
    outputs += "ds=";
    AppendView<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>(outputs, dsv);
    dsv->Release();
  }
  for (UINT i = 0; i < D3D11_PS_CS_UAV_REGISTER_COUNT; ++i) {
    if (!om_uavs[i]) continue;
    Separator(outputs);
    Appendf(outputs, "u%u=", i);
    AppendView<ID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>(outputs, om_uavs[i]);
    om_uavs[i]->Release();
  }

  ID3D11ShaderResourceView* srvs[kMaxSrvSlots] = {};
  if (ps) {
    c->PSGetShaderResources(0, kMaxSrvSlots, srvs);
    AppendSrvs(inputs, "ps", srvs, kMaxSrvSlots);
  }
  c->VSGetShaderResources(0, kMaxSrvSlots, srvs);
  AppendSrvs(inputs, "vs", srvs, kMaxSrvSlots);
  if (gs) {
    c->GSGetShaderResources(0, kMaxSrvSlots, srvs);
    AppendSrvs(inputs, "gs", srvs, kMaxSrvSlots);
  }
  if (ds) {
    c->DSGetShaderResources(0, kMaxSrvSlots, srvs);
    AppendSrvs(inputs, "ds", srvs, kMaxSrvSlots);
  }

  AppendStageCbs(constants, c, Stage::VS);
  if (hs) AppendStageCbs(constants, c, Stage::HS);
  if (ds) AppendStageCbs(constants, c, Stage::DS);
  if (gs) AppendStageCbs(constants, c, Stage::GS);
  if (ps) AppendStageCbs(constants, c, Stage::PS);

  if (vs) vs->Release();
  if (hs) hs->Release();
  if (ds) ds->Release();
  if (gs) gs->Release();
  if (ps) ps->Release();

  AppendViewport(viewport, c);
  WriteRow(call, caller, args, ia, shaders, state, outputs, inputs, constants, viewport);
}

void Dispatch(ID3D11DeviceContext* c, const char* call, UINT x, UINT y, UINT z, ID3D11Buffer* indirect,
              UINT indirect_offset) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);
  const std::string caller = Caller();
  std::string args, shaders, outputs, inputs, constants;
  if (indirect) Appendf(args, "indirect=#%d@%u", IdOf(indirect), indirect_offset);
  else Appendf(args, "groups=%ux%ux%u", x, y, z);

  ID3D11ComputeShader* cs = nullptr;
  c->CSGetShader(&cs, nullptr, nullptr);
  AppendShader(shaders, "cs", cs);
  if (cs) cs->Release();

  ID3D11UnorderedAccessView* uavs[kMaxUavSlots] = {};
  c->CSGetUnorderedAccessViews(0, kMaxUavSlots, uavs);
  for (UINT i = 0; i < kMaxUavSlots; ++i) {
    if (!uavs[i]) continue;
    Separator(outputs);
    Appendf(outputs, "u%u=", i);
    AppendView<ID3D11UnorderedAccessView, D3D11_UNORDERED_ACCESS_VIEW_DESC>(outputs, uavs[i]);
    uavs[i]->Release();
  }

  ID3D11ShaderResourceView* srvs[kMaxSrvSlots] = {};
  c->CSGetShaderResources(0, kMaxSrvSlots, srvs);
  AppendSrvs(inputs, "cs", srvs, kMaxSrvSlots);

  AppendStageCbs(constants, c, Stage::CS);

  std::string state;
  ID3D11SamplerState* samplers[kMaxSamplerSlots] = {};
  c->CSGetSamplers(0, kMaxSamplerSlots, samplers);
  AppendSamplers(state, "cs", samplers);
  WriteRow(call, caller, args, "", shaders, state, outputs, inputs, constants, "");
}

void Clear(ID3D11DeviceContext* c, const char* call, ID3D11View* view, const float* values) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);
  std::string args, outputs;
  if (values) Appendf(args, "value=(%g,%g,%g,%g)", values[0], values[1], values[2], values[3]);
  if (view) {
    ID3D11Resource* r = nullptr;
    view->GetResource(&r);
    AppendResource(outputs, r);
    if (r) r->Release();
  }
  WriteRow(call, Caller(), args, "", "", "", outputs, "", "", "");
}

void ClearDepth(ID3D11DeviceContext* c, ID3D11DepthStencilView* dsv, UINT flags, float depth, UINT8 stencil) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);
  std::string args, outputs;
  Appendf(args, "%s%s depth=%g stencil=%u", (flags & D3D11_CLEAR_DEPTH) ? "D" : "",
          (flags & D3D11_CLEAR_STENCIL) ? "S" : "", depth, stencil);
  if (dsv) AppendView<ID3D11DepthStencilView, D3D11_DEPTH_STENCIL_VIEW_DESC>(outputs, dsv);
  WriteRow("ClearDepthStencilView", Caller(), args, "", "", "", outputs, "", "", "");
}

void Copy(ID3D11DeviceContext* c, const char* call, ID3D11Resource* dst, UINT dst_sub, ID3D11Resource* src,
          UINT src_sub, const D3D11_BOX* box) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);
  std::string args, outputs, inputs;
  if (dst_sub || src_sub) Appendf(args, "dsub=%u ssub=%u", dst_sub, src_sub);
  if (box) {
    Appendf(args, "%sbox=%u,%u,%u-%u,%u,%u", args.empty() ? "" : " ", box->left, box->top, box->front, box->right,
            box->bottom, box->back);
  }
  AppendResource(outputs, dst);
  AppendResource(inputs, src);
  // A copy into a constant buffer changes its contents in a way we cannot see on the CPU.
  if (dst) {
    auto it = g_buffers.find(dst);
    if (it != g_buffers.end()) it->second.version = 0;
  }
  WriteRow(call, Caller(), args, "", "", "", outputs, inputs, "", "");
}

void Map(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT flags,
         const D3D11_MAPPED_SUBRESOURCE& mapped) {
  const Entry e(c);
  if (!e.ok()) return;
  // The row is written at Unmap, with the contents; Map only remembers where and how.
  BufferInfo& b = g_buffers[r];
  b.mapped = mapped.pData;
  b.map_type = type;
  b.map_flags = flags | (sub << 16);
  b.map_caller = Caller();
  b.map_us = ToUs(Qpc());
}

void Unmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
  const Entry e(c);
  if (!e.ok()) return;
  auto it = g_buffers.find(r);
  std::string args, outputs, caller = "-";
  int64_t t_us = INT64_MIN;
  const ResourceInfo i = Query(r);
  if (it != g_buffers.end() && it->second.mapped) {
    BufferInfo& b = it->second;
    caller = b.map_caller;
    t_us = b.map_us;
    Appendf(args, "%s", NR_PICK(kMap, b.map_type));
    if (b.map_flags & 0xFFFF) Appendf(args, " flags=0x%X", b.map_flags & 0xFFFF);
    if (sub) Appendf(args, " sub=%u", sub);
    if (WantsContents(i) && (b.map_type == D3D11_MAP_WRITE_DISCARD || b.map_type == D3D11_MAP_WRITE_NO_OVERWRITE ||
                             b.map_type == D3D11_MAP_WRITE || b.map_type == D3D11_MAP_READ_WRITE)) {
      bool unchanged = false;
      const int v = RecordVersion(r, b.mapped, i.bytes, &unchanged);
      Appendf(args, " v%d%s", v, unchanged ? " unchanged" : "");
    } else if (i.dim == D3D11_RESOURCE_DIMENSION_BUFFER && (i.bind & D3D11_BIND_CONSTANT_BUFFER)) {
      b.version = 0;  // too large to copy: contents unknown
    }
    b.mapped = nullptr;
  } else {
    args = "unmap without a traced Map";
    if (it != g_buffers.end()) it->second.version = 0;
  }
  AppendResource(outputs, r);
  WriteRow("Map", caller, args, "", "", "", outputs, "", "", "", t_us);
}

void Update(ID3D11DeviceContext* c, const char* call, ID3D11Resource* r, UINT sub, const D3D11_BOX* box,
            const void* data, UINT copy_flags) {
  const Entry e(c);
  if (!e.ok()) return;
  std::string args, outputs;
  const ResourceInfo i = Query(r);
  if (sub) Appendf(args, "sub=%u ", sub);
  if (copy_flags) Appendf(args, "flags=0x%X ", copy_flags);
  if (box) {
    Appendf(args, "box=%u,%u,%u-%u,%u,%u ", box->left, box->top, box->front, box->right, box->bottom, box->back);
  }
  if (WantsContents(i) && data) {
    if (!box || (box->left == 0 && box->right >= i.bytes)) {
      bool unchanged = false;
      const int v = RecordVersion(r, data, i.bytes, &unchanged);
      Appendf(args, "v%d%s", v, unchanged ? " unchanged" : "");
    } else {
      g_buffers[r].version = 0;  // partial update: the next draw takes a snapshot
      args += "partial";
    }
  }
  if (!args.empty() && args.back() == ' ') args.pop_back();
  AppendResource(outputs, r);
  WriteRow(call, Caller(), args, "", "", "", outputs, "", "", "");
}

void ExecuteCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
  const Entry e(c);
  if (!e.ok()) return;
  Stamp(c);  // (its GPU time is the whole list's)
  std::string args;
  const auto it = g_list_ids.find(list);
  if (it != g_list_ids.end()) Appendf(args, "list=L%d", it->second);
  else args = "list=? (finished before the capture)";
  if (restore) args += " restore";
  WriteRow("ExecuteCommandList", Caller(), args, "", "", "", "", "", "", "");
}

void BeforeFinishCommandList(ID3D11DeviceContext* c) {
  const Entry e(c);
  if (e.ok()) EndChain(c);  // the list's last event ends here
}

void FinishCommandList(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
  const Entry e(c);
  if (!e.ok() || !list) return;
  const int id = g_next_list++;
  g_list_ids[list] = id;
  std::string args;
  Appendf(args, "list=L%d", id);
  if (restore) args += " restore";
  WriteRow("FinishCommandList", Caller(), args, "", "", "", "", "", "", "");
}

void OnTimingCall(timing::Func func, void* caller, uint32_t arg, int64_t t0, int64_t t1) {
  if (g_state.load(std::memory_order_relaxed) != State::Recording) return;
  const auto a = reinterpret_cast<uintptr_t>(caller);
  const uint32_t rva = (a >= g_exe_begin && a < g_exe_end) ? static_cast<uint32_t>(a - g_exe_begin) : 0xFFFFFFFF;
  const uint64_t key = (static_cast<uint64_t>(rva) << 32) | GetCurrentThreadId();
  const bool has_arg = func == timing::Func::Sleep || func == timing::Func::SleepEx ||
                       func == timing::Func::WaitForSingleObject || func == timing::Func::WaitForSingleObjectEx ||
                       func == timing::Func::WaitForMultipleObjects;
  std::lock_guard lock(g_timing_mutex);
  TimingAgg& agg = g_timing[static_cast<int>(func)][key];
  if (!agg.count) agg.first = t0;
  ++agg.count;
  agg.last = t0;
  const int64_t d = t1 - t0;
  agg.total += d;
  if (d > agg.longest) agg.longest = d;
  if (has_arg) {
    if (arg < agg.arg_min) agg.arg_min = arg;
    if (arg > agg.arg_max) agg.arg_max = arg;
  }
}

bool Busy() { return g_state.load(std::memory_order_relaxed) != State::Idle; }

void SetLimiterState(std::string (*state)()) { g_limiter_state = state; }

std::filesystem::path LastTracePath() { return g_last_path; }

}  // namespace nr::trace
