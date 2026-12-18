#include "render/shader_catalog.h"

#include <windows.h>
#include <d3dcommon.h>

#include <condition_variable>
#include <cstdio>
#include <cstring>
#include <deque>
#include <fstream>
#include <mutex>
#include <thread>
#include <unordered_set>
#include <vector>

#include "core/log.h"
#include "main.h"

namespace nr::shaders {
namespace {

// {6F1D2C3A-8B4E-4A57-9C1E-3D2B7A9E5F10}: our tag on every shader object.
constexpr GUID kShaderTagGuid = {0x6f1d2c3a, 0x8b4e, 0x4a57, {0x9c, 0x1e, 0x3d, 0x2b, 0x7a, 0x9e, 0x5f, 0x10}};

struct ShaderTag {
  uint64_t hash;
  Stage stage;
};

std::mutex g_mutex;
std::unordered_set<uint64_t> g_seen;
Stats g_stats;

uint64_t ComputeHash(const void* bytecode, size_t size) {
  const auto* p = static_cast<const uint8_t*>(bytecode);
  if (size >= 20 && std::memcmp(p, "DXBC", 4) == 0) {
    uint64_t h;
    std::memcpy(&h, p + 4, sizeof(h));  // DXBC checksum (128-bit), first half
    return h;
  }
  uint64_t h = 0xcbf29ce484222325ull;  // FNV-1a fallback for non-DXBC blobs
  for (size_t i = 0; i < size; ++i) h = (h ^ p[i]) * 0x100000001b3ull;
  return h;
}

// ---- dumping (background thread) ---------------------------------------------

struct DumpJob {
  Stage stage;
  uint64_t hash;
  std::vector<uint8_t> bytecode;
};

std::mutex g_dump_mutex;
std::condition_variable g_dump_cv;
std::deque<DumpJob> g_dump_queue;
bool g_dump_thread_started = false;

using PFN_D3DDisassemble = HRESULT(WINAPI*)(const void*, SIZE_T, UINT, const char*, ID3DBlob**);

void DumpWorker() {
  HMODULE compiler = LoadLibraryW(L"d3dcompiler_47.dll");
  auto disassemble =
      compiler ? reinterpret_cast<PFN_D3DDisassemble>(GetProcAddress(compiler, "D3DDisassemble")) : nullptr;
  const std::filesystem::path dir = GetPaths().data_dir / L"shaders";
  std::error_code ec;
  std::filesystem::create_directories(dir, ec);

  for (;;) {
    DumpJob job;
    {
      std::unique_lock lock(g_dump_mutex);
      g_dump_cv.wait(lock, [] { return !g_dump_queue.empty(); });
      job = std::move(g_dump_queue.front());
      g_dump_queue.pop_front();
    }

    wchar_t name[64];
    swprintf_s(name, L"%hs_%016llx", StageName(job.stage), static_cast<unsigned long long>(job.hash));
    const std::filesystem::path base = dir / name;
    const std::wstring cso = base.wstring() + L".cso";
    if (std::filesystem::exists(cso, ec)) continue;  // dumped in an earlier session

    std::ofstream(cso, std::ios::binary)
        .write(reinterpret_cast<const char*>(job.bytecode.data()), static_cast<std::streamsize>(job.bytecode.size()));

    if (disassemble && Settings().disassemble_shaders) {
      ID3DBlob* text = nullptr;
      if (SUCCEEDED(disassemble(job.bytecode.data(), job.bytecode.size(), 0, nullptr, &text)) && text) {
        // The blob is NUL-terminated; don't write the terminator.
        size_t len = text->GetBufferSize();
        const char* s = static_cast<const char*>(text->GetBufferPointer());
        while (len > 0 && s[len - 1] == '\0') --len;
        std::ofstream(base.wstring() + L".asm", std::ios::binary).write(s, static_cast<std::streamsize>(len));
        text->Release();
      }
    }
    std::lock_guard lock(g_mutex);
    ++g_stats.dumped;
  }
}

void QueueDump(Stage stage, uint64_t hash, const void* bytecode, size_t size) {
  std::lock_guard lock(g_dump_mutex);
  if (!g_dump_thread_started) {
    std::thread(DumpWorker).detach();
    g_dump_thread_started = true;
  }
  const auto* p = static_cast<const uint8_t*>(bytecode);
  g_dump_queue.push_back({stage, hash, std::vector<uint8_t>(p, p + size)});
  g_dump_cv.notify_one();
}

}  // namespace

const char* StageName(Stage stage) {
  static constexpr const char* kNames[] = {"vs", "hs", "ds", "gs", "ps", "cs"};
  const auto i = static_cast<int>(stage);
  return i < kStageCount ? kNames[i] : "??";
}

void OnCreated(Stage stage, ID3D11DeviceChild* shader, const void* bytecode, size_t size) {
  const uint64_t hash = ComputeHash(bytecode, size);
  const ShaderTag tag{hash, stage};
  shader->SetPrivateData(kShaderTagGuid, sizeof(tag), &tag);

  bool first_time = false;
  {
    std::lock_guard lock(g_mutex);
    const int s = static_cast<int>(stage);
    ++g_stats.created[s];
    if (g_seen.insert(hash).second) {
      ++g_stats.unique[s];
      first_time = true;
    }
  }
  if (first_time) {
    NR_DEBUG("Shader %s_%016llx (%zu bytes)", StageName(stage), static_cast<unsigned long long>(hash), size);
    if (Settings().dump_shaders) QueueDump(stage, hash, bytecode, size);
  }
}

uint64_t HashOf(ID3D11DeviceChild* shader) {
  if (!shader) return 0;
  ShaderTag tag{};
  UINT size = sizeof(tag);
  if (FAILED(shader->GetPrivateData(kShaderTagGuid, &size, &tag)) || size != sizeof(tag)) return 0;
  return tag.hash;
}

Stats GetStats() {
  std::lock_guard lock(g_mutex);
  return g_stats;
}

}  // namespace nr::shaders
