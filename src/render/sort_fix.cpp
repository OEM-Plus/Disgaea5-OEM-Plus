#include "render/sort_fix.h"

#include <windows.h>

#include <atomic>
#include <cmath>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <filesystem>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/hooks.h"
#include "core/hotkey.h"
#include "core/log.h"
#include "main.h"
#include "render/stale_fix.h"

namespace nr::sortfix {
namespace {

// The game (Steam build of 2019-01-28). The render manager (its pointer at exe+0x6a06d48) holds the see-through
// records of the tick: 0xd8 bytes each.
constexpr uintptr_t kKeysFnRva = 0x30b000;  // void Keys(manager): a 64-bit key per record
constexpr uintptr_t kKeysRva = 0xb9d1b0;    // the keys: depth as sortable float bits << 32 | the record's place
constexpr size_t kMgrCount = 0x150;         // int: records
constexpr size_t kMgrRecords = 0x90;        // the records
constexpr size_t kMgrView = 0x1a4;          // float[16] x 6: the camera's matrices (exe+0x30f2a0 stores view,
                                            // projection and products of them; which slot is which is found below)
constexpr int kMgrMatrices = 6;
constexpr size_t kMgrEye = 0x364;           // float[3]: the camera's position, as the game's keys use it
constexpr size_t kRecSize = 0xd8;
constexpr size_t kRecPreset = 0x0a;  // byte 1: the key is the float at kRecBias as it is
constexpr size_t kRecVerts = 0x30;   // world-space corners, 0x1c bytes each (x, y, z first)
constexpr size_t kRecCount = 0x48;   // int: corners
constexpr size_t kRecBias = 0x58;    // float added to the key
constexpr size_t kRecKind = 0x60;    // int -1: keyed by distance from the camera (the others: by clip w)
constexpr size_t kVertStride = 0x1c;

using Keys_t = void(__fastcall*)(void*, uint32_t, uint32_t, void*);
Keys_t o_Keys = nullptr;

std::atomic<bool> g_on{true};
std::atomic<bool> g_broken{false};
std::atomic<uint64_t> g_ticks{0}, g_rekeyed{0}, g_no_direction{0}, g_order_changes{0}, g_by_draws{0};

struct Tri {
  double c[3];  // the mean of its corners
  float bias;
  bool use;
};

// ---- the dump (BeginDump) -----------------------------------------------------------------------------------------
std::mutex g_dump_mutex;
FILE* g_dump = nullptr;
int g_dump_left = 0, g_dump_no = 0, g_dump_presents = 0;

void Hex(FILE* f, const void* p, size_t n) {
  static const char kDigits[] = "0123456789abcdef";
  char buf[1024];
  const auto* b = static_cast<const uint8_t*>(p);
  while (n) {
    const size_t m = n < 500 ? n : 500;
    for (size_t i = 0; i < m; ++i) buf[2 * i] = kDigits[b[i] >> 4], buf[2 * i + 1] = kDigits[b[i] & 15];
    fwrite(buf, 1, 2 * m, f);
    b += m, n -= m;
  }
}

// A readable block of n bytes at p, or false (a pointer of the record that points nowhere).
bool Readable(const void* p, size_t n) {
  MEMORY_BASIC_INFORMATION mi;
  if (!p || !VirtualQuery(p, &mi, sizeof(mi))) return false;
  if (mi.State != MEM_COMMIT || (mi.Protect & (PAGE_NOACCESS | PAGE_GUARD))) return false;
  return static_cast<const uint8_t*>(p) + n <= static_cast<const uint8_t*>(mi.BaseAddress) + mi.RegionSize;
}

// (Under g_dump_mutex, taken by the caller: a fault in here must not leave it locked.)
void DumpSort(const uint8_t* mgr) {
  if (!g_dump || g_dump_left <= 0) return;
  const int n = *reinterpret_cast<const int32_t*>(mgr + kMgrCount);
  const uint8_t* recs = *reinterpret_cast<const uint8_t* const*>(mgr + kMgrRecords);
  const auto* keys = reinterpret_cast<const uint64_t*>(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kKeysRva);
  const float* eye = reinterpret_cast<const float*>(mgr + kMgrEye);
  fprintf(g_dump, "# sort\t%d\t%d\t%.6f\t%.6f\t%.6f\t", g_dump_no++, n, eye[0], eye[1], eye[2]);
  Hex(g_dump, mgr + kMgrView, 16 * 4 * kMgrMatrices);
  fputc('\n', g_dump);
  if (n > 0 && n <= 400000 && recs) {
    for (int i = 0; i < n; ++i) {
      const uint8_t* rec = recs + static_cast<size_t>(i) * kRecSize;
      fprintf(g_dump, "%d\t%016llx\t", i, static_cast<unsigned long long>(keys[i]));
      Hex(g_dump, rec, kRecSize);
      fputc('\t', g_dump);
      const void* m = *reinterpret_cast<const void* const*>(rec + 0x70);
      if (Readable(m, 64)) Hex(g_dump, m, 64);
      fputc('\t', g_dump);
      const void* v = *reinterpret_cast<const void* const*>(rec + kRecVerts);
      if (Readable(v, 3 * kVertStride)) Hex(g_dump, v, 3 * kVertStride);
      fputc('\t', g_dump);
      const void* v2 = *reinterpret_cast<const void* const*>(rec + 0x38);
      if (Readable(v2, 3 * 0x3c)) Hex(g_dump, v2, 3 * 0x3c);
      fputc('\n', g_dump);
    }
  }
  if (--g_dump_left == 0) {
    fclose(g_dump);
    g_dump = nullptr;
    NR_INFO("Translucent sort: dump written (%d sorts)", g_dump_no);
  }
}

void GuardedDump(const uint8_t* mgr) {
  __try {
    DumpSort(mgr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_dump_left = 0;
  }
}

// The game's own encoding of a depth as the key's high half.
uint32_t Encode(float depth) {
  uint32_t bits;
  memcpy(&bits, &depth, 4);
  return (bits & 0x80000000u) ? (bits & 0x7fffffffu) : (bits | 0x80000000u);
}

void Rekey(const uint8_t* mgr) {
  const int n = *reinterpret_cast<const int32_t*>(mgr + kMgrCount);
  const uint8_t* recs = *reinterpret_cast<const uint8_t* const*>(mgr + kMgrRecords);
  if (n <= 0 || n > 400000 || !recs) return;
  auto* keys = reinterpret_cast<uint64_t*>(reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kKeysRva);
  const float* matrices = reinterpret_cast<const float*>(mgr + kMgrView);
  const float* eye_f = reinterpret_cast<const float*>(mgr + kMgrEye);
  const double eye[3] = {eye_f[0], eye_f[1], eye_f[2]};

  static std::vector<Tri> tris;  // (the game's one thread for this)
  tris.resize(static_cast<size_t>(n));
  double sum[3] = {0, 0, 0}, radial = 0;
  int used = 0;
  for (int i = 0; i < n; ++i) {
    const uint8_t* rec = recs + static_cast<size_t>(i) * kRecSize;
    Tri& t = tris[i];
    t.use = false;
    if (*reinterpret_cast<const int32_t*>(rec + kRecKind) != -1 || rec[kRecPreset] == 1) continue;
    const float* v = *reinterpret_cast<const float* const*>(rec + kRecVerts);
    const int count = *reinterpret_cast<const int32_t*>(rec + kRecCount);
    if (!v || count < 1 || count > 4096) continue;
    double c[3] = {0, 0, 0};
    for (int k = 0; k < count; ++k) {
      const float* p = reinterpret_cast<const float*>(reinterpret_cast<const uint8_t*>(v) + k * kVertStride);
      c[0] += p[0], c[1] += p[1], c[2] += p[2];
    }
    for (int a = 0; a < 3; ++a) t.c[a] = c[a] / count;
    t.bias = *reinterpret_cast<const float*>(rec + kRecBias);
    t.use = true;
    const double d[3] = {t.c[0] - eye[0], t.c[1] - eye[1], t.c[2] - eye[2]};
    for (int a = 0; a < 3; ++a) sum[a] += d[a];
    radial += std::sqrt(d[0] * d[0] + d[1] * d[1] + d[2] * d[2]);
    ++used;
  }
  g_ticks.fetch_add(1, std::memory_order_relaxed);
  if (!used) return;

  // The view direction: the unit axis of the camera's matrices (a row or a column of any of them, either sign) along
  // which the triangles lie in front of the camera, nearly as far as their distance from it. (The view matrix, its
  // inverse and the view-projection matrix all have it.)
  double dir[3] = {0, 0, 0}, best = 0;
  for (int m = 0; m < kMgrMatrices; ++m) {
    const float* view = matrices + 16 * m;
    for (int axis = 0; axis < 8; ++axis) {
      double a[3];
      for (int k = 0; k < 3; ++k) a[k] = axis < 4 ? view[4 * axis + k] : view[4 * k + (axis - 4)];
      const double len = std::sqrt(a[0] * a[0] + a[1] * a[1] + a[2] * a[2]);
      if (!(std::fabs(len - 1) <= 2e-3)) continue;
      const double along = (a[0] * sum[0] + a[1] * sum[1] + a[2] * sum[2]) / len;
      if (std::fabs(along) > best) {
        best = std::fabs(along);
        for (int k = 0; k < 3; ++k) dir[k] = (along < 0 ? -a[k] : a[k]) / len;
      }
    }
  }
  // Checked against the view direction the game's own draws of the tick before show (the w row of the level's
  // transform): an axis of the matrices that is that direction is taken (it is this tick's); else that direction
  // itself; with no draws to go by yet, the axis alone if the triangles lie well along it.
  double seen[3];
  const char* source = "the camera's matrices";
  if (fix::ViewDirection(seen)) {
    const double agree = dir[0] * seen[0] + dir[1] * seen[1] + dir[2] * seen[2];
    if (best <= 0 || agree < 0.9999) {
      for (int k = 0; k < 3; ++k) dir[k] = seen[k];
      best = dir[0] * sum[0] + dir[1] * sum[1] + dir[2] * sum[2];
      source = "the game's draws";
      g_by_draws.fetch_add(1, std::memory_order_relaxed);
    }
  } else if (best < 0.85 * radial) {
    best = 0;
  }
  if (best <= 0) {  // (no direction: the game's keys stay)
    g_no_direction.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  const double eye_depth = dir[0] * eye[0] + dir[1] * eye[1] + dir[2] * eye[2];
  uint64_t changed = 0;
  for (int i = 0; i < n; ++i) {
    const Tri& t = tris[i];
    if (!t.use) continue;
    const float depth = static_cast<float>(dir[0] * t.c[0] + dir[1] * t.c[1] + dir[2] * t.c[2] - eye_depth) + t.bias;
    const uint64_t key = (uint64_t{Encode(depth)} << 32) | (keys[i] & 0xffffffffu);
    if (key != keys[i]) ++changed;
    keys[i] = key;
  }
  g_rekeyed.fetch_add(static_cast<uint64_t>(used), std::memory_order_relaxed);
  g_order_changes.fetch_add(changed, std::memory_order_relaxed);

  static bool told = false;
  if (!told) {
    told = true;
    NR_INFO("Translucent sort: %d of %d see-through triangles keyed by depth along the view (%.3f, %.3f, %.3f, from "
            "%s); their mean depth %.1f, mean distance %.1f",
            used, n, dir[0], dir[1], dir[2], source, best / used, radial / used);
  }
}

// (A layout that is not the known build's must not take the game down.)
void Guarded(const uint8_t* mgr) {
  __try {
    Rekey(mgr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_broken.store(true);
  }
}

// ---- [Fixes] WaitForTransforms: the race itself -------------------------------------------------------------------
// Every see-through record points to its object's transform (`[rec+0x70]`: one 4x4 matrix an object, shared by all
// its triangles; the hub has about 47 for 1290 triangles), and the game writes that matrix anew every tick. The sort
// keys read it here, and the lists recorded right after read it again for every draw. Most ticks it is written by
// now. Some ticks it is not yet (the user: only at full speed, never while a capture slows the game; worse at
// 120 FPS, where the threads meet at other moments): then the keys are of the tick before, and the object's first
// triangles are drawn with the old matrix and the rest with the new one (the cut through a display).
//
// So before the game makes its keys: an object whose matrix changed in each of its last ticks, and has not changed
// now though others have, is late. The game's thread waits here until it is written (and has stood still for a
// moment: it is written in four pieces), at most kMaxWaitUs.
constexpr int64_t kMaxWaitUs = 2000;
std::atomic<bool> g_wait{true};
struct Object {
  float last[16];
  uint32_t seen = 0;     // the sort it was last seen in
  uint8_t moving = 0;    // sorts running in which its matrix changed
  uint8_t timeouts = 0;  // waits running that ended with it still unchanged
};
std::unordered_map<const void*, Object> g_objects;  // (the game's one thread for this)
uint32_t g_sort_no = 0;
std::atomic<uint64_t> g_waits{0}, g_wait_us{0}, g_wait_max_us{0}, g_wait_timeouts{0}, g_late_objects{0};

int64_t NowUs() {
  static LARGE_INTEGER freq = [] {
    LARGE_INTEGER f;
    QueryPerformanceFrequency(&f);
    return f;
  }();
  LARGE_INTEGER t;
  QueryPerformanceCounter(&t);
  return t.QuadPart * 1000000 / freq.QuadPart;
}

void WaitForTransforms(const uint8_t* mgr) {
  const int n = *reinterpret_cast<const int32_t*>(mgr + kMgrCount);
  const uint8_t* recs = *reinterpret_cast<const uint8_t* const*>(mgr + kMgrRecords);
  if (n <= 0 || n > 400000 || !recs) return;
  const uint32_t no = ++g_sort_no;
  // Only while the camera moves (the manager's own matrices or its camera position changed since the last sort, or
  // half the objects' transforms did): at rest a late transform is a display's own slow bob, a fraction of a pixel,
  // and a display whose animation pauses must not cost a wait.
  static float camera[16 * kMgrMatrices + 3];
  float camera_now[16 * kMgrMatrices + 3];
  memcpy(camera_now, mgr + kMgrView, 64 * kMgrMatrices);
  memcpy(camera_now + 16 * kMgrMatrices, mgr + kMgrEye, 12);
  bool camera_moved = memcmp(camera, camera_now, sizeof(camera)) != 0;
  memcpy(camera, camera_now, sizeof(camera));
  static std::vector<std::pair<const float*, Object*>> seen, late;
  seen.clear();
  late.clear();
  const void* before = nullptr;
  bool any_changed = false;
  size_t changed_objects = 0;
  for (int i = 0; i < n; ++i) {
    const void* m = *reinterpret_cast<const void* const*>(recs + static_cast<size_t>(i) * kRecSize + 0x70);
    if (!m || m == before) continue;  // (an object's triangles mostly come one after another)
    before = m;
    Object& o = g_objects[m];
    if (o.seen == no) continue;
    const bool known = o.seen == no - 1;
    o.seen = no;
    const auto* now = static_cast<const float*>(m);
    if (!known) {
      memcpy(o.last, now, 64);
      o.moving = o.timeouts = 0;
      continue;
    }
    seen.emplace_back(now, &o);
    if (memcmp(o.last, now, 64) != 0) any_changed = true, ++changed_objects;
    else if (o.moving >= 2 && o.timeouts < 3) late.emplace_back(now, &o);
  }
  camera_moved = camera_moved || changed_objects * 2 >= seen.size();
  if (camera_moved && any_changed && !late.empty()) {
    g_late_objects.fetch_add(late.size(), std::memory_order_relaxed);
    const int64_t t0 = NowUs();
    int64_t waited = 0;
    size_t left = late.size();
    while (left) {
      left = 0;
      for (const auto& [now, o] : late) left += memcmp(o->last, now, 64) == 0;
      if (!left) break;
      waited = NowUs() - t0;
      if (waited >= kMaxWaitUs) break;
      for (int k = 0; k < 64; ++k) YieldProcessor();
      if (waited > 200) SwitchToThread();
    }
    for (const auto& [now, o] : late) o->timeouts = memcmp(o->last, now, 64) == 0 ? o->timeouts + 1 : 0;
    if (!left) {  // (written in pieces: until two looks in a row agree)
      float twice[16];
      for (int tries = 0; tries < 8; ++tries) {
        bool still = true;
        for (const auto& [now, o] : late) {
          memcpy(twice, now, 64);
          for (int k = 0; k < 32; ++k) YieldProcessor();
          still = still && memcmp(twice, now, 64) == 0;
        }
        if (still) break;
      }
    }
    waited = NowUs() - t0;
    g_waits.fetch_add(1, std::memory_order_relaxed);
    g_wait_us.fetch_add(static_cast<uint64_t>(waited), std::memory_order_relaxed);
    if (static_cast<uint64_t>(waited) > g_wait_max_us.load(std::memory_order_relaxed)) {
      g_wait_max_us.store(static_cast<uint64_t>(waited), std::memory_order_relaxed);
    }
    if (left) g_wait_timeouts.fetch_add(1, std::memory_order_relaxed);
  }
  for (const auto& [now, o] : seen) {
    const bool changed = memcmp(o->last, now, 64) != 0;
    o->moving = changed ? static_cast<uint8_t>(o->moving < 255 ? o->moving + 1 : 255) : 0;
    if (changed) o->timeouts = 0;
    memcpy(o->last, now, 64);
  }
  if (no % 3600 == 0) {  // (objects gone a minute)
    for (auto it = g_objects.begin(); it != g_objects.end();) {
      if (no - it->second.seen > 3600) it = g_objects.erase(it);
      else ++it;
    }
  }
}

// ---- [Fixes] OwnConstants: the fault itself ----------------------------------------------------------------------
// The game builds its 3D draws in order on one thread: for each, 208 bytes of constants (transform, colour, texture
// scroll, lights) in an object of its own, flagged "to upload" (exe+0x3d3d60, +0x3d4000, +0x3d6a10). To save uploads,
// each of the three then compares its bytes with the last draw's object (one global pointer, exe+0x6a089c8) and, when
// they are the same, takes that object in place of its own. Worker threads record the draws into command lists, each
// uploading an object's bytes if it is flagged and clearing the flag (exe+0x88d08e). Two draws sharing an object are
// right in one list. In two lists (two workers) the first uploads and clears the flag, and the second draws with no
// upload at all: with whatever its own list last put in the buffer, another model's transform or another material's
// colour, or the buffer's contents of a tick before. Triangles of one display have the same bytes and are spread
// over many lists; it happens only when the workers lag behind the builder (full speed, more so at 120 FPS).
// The trace of 2026-12-17 11:08:31 has such a draw (D40, the first of its list, no Map before it).
//
// The fix: the three compare-and-take blocks are skipped (their first branch, `je` when there is no last object,
// made a `jmp`), so every draw keeps its own object and its bytes are uploaded in its own list.
struct ShareSite {
  uintptr_t rva;       // mov rax, [last]; test rax, rax; je past
  uint8_t bytes[12];
};
constexpr ShareSite kShareSites[] = {
    {0x3d3f3a, {0x48, 0x8b, 0x05, 0x87, 0x4a, 0x63, 0x06, 0x48, 0x85, 0xc0, 0x74, 0x7e}},
    {0x3d4101, {0x48, 0x8b, 0x05, 0xc0, 0x48, 0x63, 0x06, 0x48, 0x85, 0xc0, 0x74, 0x78}},
    {0x3d6b72, {0x48, 0x8b, 0x05, 0x4f, 0x1e, 0x63, 0x06, 0x48, 0x85, 0xc0, 0x74, 0x74}},
};
int g_own_constants = -1;  // -1 not looked at yet, 0 the game's own code, 1 patched, 2 not the code that was expected

void SetOwnConstants(bool on) {
  if (g_own_constants == 2 || g_own_constants == (on ? 1 : 0)) return;
  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  for (const ShareSite& site : kShareSites) {  // (all three as expected, or none is touched)
    const uint8_t* p = base + site.rva;
    if (memcmp(p, site.bytes, 10) != 0 || (p[10] != 0x74 && p[10] != 0xeb) || p[11] != site.bytes[11]) {
      g_own_constants = 2;
      NR_WARN("Own constants: the game's code at exe+0x%llX is not what it was; left as it is",
              static_cast<unsigned long long>(site.rva));
      return;
    }
  }
  for (const ShareSite& site : kShareSites) {
    uint8_t* op = base + site.rva + 10;
    DWORD old = 0;
    if (!VirtualProtect(op, 1, PAGE_EXECUTE_READWRITE, &old)) continue;
    *op = on ? 0xeb : 0x74;  // (one byte: a thread in the middle of this code sees the old or the new instruction)
    VirtualProtect(op, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), op, 1);
  }
  g_own_constants = on ? 1 : 0;
  NR_INFO("Own constants: %s", on ? "every 3D draw keeps and uploads its own constants (the game's sharing of the "
                                    "last draw's is skipped at three places)"
                                  : "the game's own code again");
}

// ---- [Fixes] ConstantsFlag: the recorder's "to upload" flag is never cleared ---------------------------------------
// The recorder (two loops over a draw's constant-buffer slots, exe+0x88d040 and exe+0x88d5c0) uploads a slot's
// object when its "to upload" flag is set: it clears the flag (exe+0x88d0b3, +0x88d604), then reads the object's
// bytes through the accessor that sets the flag again (exe+0x88d146 / +0x88d29e, +0x88d6a4 / +0x88d72d) and uploads
// them. So the flag is 1 again after every upload and every draw uploads, except in the few instructions between
// the clear and the set: a worker recording another draw with the same object at that instant finds the flag clear,
// skips the upload, and its draw runs with whatever the buffer holds when its list is executed. Any object shared by
// draws in two lists can be hit, in every shader and both stages (OwnConstants only ended the sharing of equal
// transforms).
//
// The fix: both clears store 1 instead of 0 (one byte each). Outside the race the flag's value after the block is
// the same as before (the accessor made it 1 anyway); within it no thread sees 0.
struct FlagSite {
  uintptr_t rva;  // jne (another class's clear); mov byte [rdx + rcx + 0x38], 0; mov rcx, [slot]
  uint8_t bytes[13];
};
constexpr FlagSite kFlagSites[] = {
    {0x88d0ad, {0x0f, 0x85, 0x19, 0x0b, 0x00, 0x00, 0xc6, 0x44, 0x0a, 0x38, 0x00, 0x49, 0x8b}},
    {0x88d5fe, {0x0f, 0x85, 0xbe, 0x05, 0x00, 0x00, 0xc6, 0x44, 0x0a, 0x38, 0x00, 0x49, 0x8b}},
};
struct SetSite {  // the accessor's store of 1 the fix relies on: mov e?x, [obj + 0xc]; mov byte [.. + 0x38], 1
  uintptr_t rva;
  uint8_t bytes[8];
};
constexpr SetSite kSetSites[] = {
    {0x88d143, {0x8b, 0x57, 0x0c, 0xc6, 0x44, 0x3a, 0x38, 0x01}},
    {0x88d29b, {0x8b, 0x57, 0x0c, 0xc6, 0x44, 0x3a, 0x38, 0x01}},
    {0x88d6a1, {0x8b, 0x41, 0x0c, 0xc6, 0x44, 0x08, 0x38, 0x01}},
    {0x88d72a, {0x8b, 0x41, 0x0c, 0xc6, 0x44, 0x08, 0x38, 0x01}},
};
int g_constants_flag = 0;  // 0 the game's code, 1 patched, 2 not this code (left alone)

void SetConstantsFlag(bool on) {
  if (g_constants_flag == 2 || g_constants_flag == (on ? 1 : 0)) return;
  auto* base = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr));
  bool known = true;
  uintptr_t where = 0;
  for (const FlagSite& site : kFlagSites) {  // (everything as expected, or nothing is touched)
    const uint8_t* p = base + site.rva;
    if (memcmp(p, site.bytes, 10) != 0 || p[10] > 1 || memcmp(p + 11, site.bytes + 11, 2) != 0) known = false, where = site.rva;
  }
  for (const SetSite& site : kSetSites) {
    if (memcmp(base + site.rva, site.bytes, sizeof(site.bytes)) != 0) known = false, where = site.rva;
  }
  if (!known) {
    g_constants_flag = 2;
    NR_WARN("Constants flag: the game's code at exe+0x%llX is not what it was; left as it is",
            static_cast<unsigned long long>(where));
    return;
  }
  for (const FlagSite& site : kFlagSites) {
    uint8_t* op = base + site.rva + 10;
    DWORD old = 0;
    if (!VirtualProtect(op, 1, PAGE_EXECUTE_READWRITE, &old)) continue;
    *op = on ? 1 : 0;  // (one byte: a thread in the middle of this code stores the old or the new value)
    VirtualProtect(op, 1, old, &old);
    FlushInstructionCache(GetCurrentProcess(), op, 1);
  }
  g_constants_flag = on ? 1 : 0;
  NR_INFO("Constants flag: %s", on ? "the recorder no longer clears a constants object's \"to upload\" flag (two "
                                     "places): every draw uploads its constants in its own list"
                                   : "the game's own code again");
}

void GuardedWait(const uint8_t* mgr) {
  __try {
    WaitForTransforms(mgr);
  } __except (EXCEPTION_EXECUTE_HANDLER) {
    g_broken.store(true);
  }
}

void __fastcall Keys_Hook(void* mgr, uint32_t a, uint32_t b, void* c) {
  if (mgr && g_wait.load(std::memory_order_relaxed) && !g_broken.load(std::memory_order_relaxed)) {
    GuardedWait(static_cast<const uint8_t*>(mgr));
  }
  o_Keys(mgr, a, b, c);
  if (mgr && g_dump_left > 0) {
    g_dump_mutex.lock();
    GuardedDump(static_cast<const uint8_t*>(mgr));
    g_dump_mutex.unlock();
  }
  if (mgr && g_on.load(std::memory_order_relaxed) && !g_broken.load(std::memory_order_relaxed)) {
    Guarded(static_cast<const uint8_t*>(mgr));
  }
}

}  // namespace

void Install() {
  static bool done = false;
  if (done) return;
  done = true;
  if (!Game().known_build) {
    NR_WARN("Translucent sort: unknown game build; the game's own order stays");
    return;
  }
  auto* fn = reinterpret_cast<uint8_t*>(GetModuleHandleW(nullptr)) + kKeysFnRva;
  static const uint8_t kExpect[] = {0x44, 0x89, 0x44, 0x24, 0x18, 0x89, 0x54, 0x24, 0x10, 0x57, 0x41, 0x54,
                                    0x41, 0x55, 0x48, 0x81, 0xec, 0x70, 0x01, 0x00, 0x00, 0x48, 0x8b, 0x81};
  if (memcmp(fn, kExpect, sizeof(kExpect)) != 0) {
    NR_WARN("Translucent sort: the game's sort keys are not where they were; its own order stays");
    return;
  }
  g_on.store(Settings().fix_translucent_sort);
  SetOwnConstants(Settings().fix_own_constants);
  SetConstantsFlag(Settings().fix_constants_flag);
  if (hooks::Install(fn, &Keys_Hook, &o_Keys, "see-through sort keys (exe+0x30b000)")) {
    NR_INFO("Translucent sort: the game's sort keys are hooked (%s)", g_on.load() ? "on" : "off");
  }
}

void BeginDump(const wchar_t* file, int sorts) {
  const std::lock_guard lock(g_dump_mutex);
  if (g_dump) fclose(g_dump);
  g_dump = _wfopen(file, L"wb");
  g_dump_no = g_dump_presents = 0;
  g_dump_left = g_dump ? sorts : 0;
  if (g_dump) {
    fprintf(g_dump, "# Disgaea 5 see-through sort dump: per record its place, key, record bytes, matrix, corners "
                    "(0x1c each), corners (0x3c each)\n");
  }
}

void OnGamePresent() {
  g_wait.store(Settings().fix_wait_transforms, std::memory_order_relaxed);
  if (Game().known_build) {
    static bool down = false, flipped = false;
    if (HotkeyPressed(Settings().hk_engine_fixes, down)) {  // (the key: both patches off, and back)
      flipped = !flipped;
      NR_INFO("Engine fixes: %s (the key)", flipped ? "off" : "as set");
    }
    SetOwnConstants(Settings().fix_own_constants && !flipped);
    SetConstantsFlag(Settings().fix_constants_flag && !flipped);
  }
  {
    const std::lock_guard lock(g_dump_mutex);
    if (g_dump && g_dump_left > 0) {
      fprintf(g_dump, "# present\n");
      if (++g_dump_presents > 600) {  // (no see-through sort for ten seconds: not waiting any longer)
        fclose(g_dump);
        g_dump = nullptr;
        g_dump_left = 0;
      }
    }
  }
  const bool on = Settings().fix_translucent_sort;
  if (on != g_on.load(std::memory_order_relaxed)) {
    g_on.store(on, std::memory_order_relaxed);
    NR_INFO("Translucent sort fix %s", on ? "on" : "off");
  }
  static bool told_broken = false;
  if (g_broken.load(std::memory_order_relaxed) && !told_broken) {
    told_broken = true;
    NR_WARN("Translucent sort: the game's records could not be read; switched off for this session");
  }
  static uint32_t frame = 0;
  if (++frame % 600 != 0) return;
  {
    static uint64_t w0 = 0, us0 = 0, to0 = 0, late0 = 0;
    const uint64_t w = g_waits.load(std::memory_order_relaxed), us = g_wait_us.load(std::memory_order_relaxed);
    const uint64_t to = g_wait_timeouts.load(std::memory_order_relaxed), late = g_late_objects.load(std::memory_order_relaxed);
    if (w != w0) {
      NR_INFO("Late transforms, last 600 frames: in %llu sorts %llu objects' transforms were not written yet when the "
              "game began to sort; waited %llu us a time (most %llu us this session) until they were; %llu waits "
              "ended at %lld us without",
              static_cast<unsigned long long>(w - w0), static_cast<unsigned long long>(late - late0),
              static_cast<unsigned long long>((us - us0) / (w - w0)),
              static_cast<unsigned long long>(g_wait_max_us.load(std::memory_order_relaxed)),
              static_cast<unsigned long long>(to - to0), static_cast<long long>(kMaxWaitUs));
    }
    w0 = w, us0 = us, to0 = to, late0 = late;
  }
  static uint64_t last_ticks = 0, last_rekeyed = 0, last_none = 0, last_draws = 0;
  const uint64_t ticks = g_ticks.load(std::memory_order_relaxed), rekeyed = g_rekeyed.load(std::memory_order_relaxed);
  const uint64_t none = g_no_direction.load(std::memory_order_relaxed), draws = g_by_draws.load(std::memory_order_relaxed);
  if (ticks != last_ticks && Settings().stale_transforms_log) {
    NR_INFO("Translucent sort, last 600 frames: %llu sorts, %llu triangles a sort keyed by view depth; the view "
            "direction from the game's draws in %llu sorts, none (the game's order kept) in %llu",
            static_cast<unsigned long long>(ticks - last_ticks),
            static_cast<unsigned long long>((rekeyed - last_rekeyed) / (ticks - last_ticks)),
            static_cast<unsigned long long>(draws - last_draws), static_cast<unsigned long long>(none - last_none));
  }
  last_ticks = ticks, last_rekeyed = rekeyed, last_none = none, last_draws = draws;
}

}  // namespace nr::sortfix
