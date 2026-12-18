#include "render/stale_fix.h"

#include <windows.h>
#include <intrin.h>

#include <atomic>
#include <cmath>
#include <cstring>
#include <map>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/ptr_table.h"
#include "main.h"
#include "render/shader_catalog.h"

// The evidence (docs/FIXES.md): in 9 of the user's 2-frame traces, 1 to 3 triangles of the hologram's ~584 (one
// texture, one transform for all, drawn one triangle per DrawIndexed) carried a whole constant block 1.6 to 3.8 ticks
// old: its 3x3 part the group's, its translation behind the group's along the camera's recent path, its texture
// scroll 1-2 ticks old. The tick before, each of them had the group's block. The rule below, run over all 39 trace
// pairs (12,486 3D draws), replaced exactly the 5 that had a tick before in their trace, and nothing else.
//
// A 3D draw K whose key (buffers and ranges) was drawn once in the tick before, with block R, and whose block now B_K
// is not R: among the draws before it in its list whose block in the tick before was also R (byte for byte), take the
// block B_J most of them drew now. If B_K is not one of those, its 3x3 part is B_J's, and its translation lies behind
// B_J's along the way B_J moved since R (cos >= 0.7, 0.3 to 8 times as far), K is drawn with B_J. Only blocks whose
// own move did not turn back on the move of the tick before are taken (a left-behind triangle drawn before the rest
// of its group must not pull the rest back to it).
//
// The hub's displays (2026-12-17, found by the watch below): 24 to 42 triangles spread over 4 to 7 lists; every 518
// ticks 8 of them keep the block of the tick before for one tick, some of them first of their group in their list.
// The rule above has nothing to go by there, so a second one goes by the camera. While the camera only shifts, the
// translation of every draw that stands still in the world changes by the same amount each tick (in all 45 trace pairs
// to within 0.11 of 4 to 100 units; the only draws off it were the left-behind triangles). That amount is voted on by
// every 3D draw of the tick, on all lists. A one-triangle draw that moved with the camera in its tick before, and now
// lies behind where the camera's move puts it (cos >= 0.7, 0.3 to 8 times the move), is drawn there: with its
// group's block if a draw before it in its list has it, else with its own block and that translation.
//
// Limits (both rules): one-triangle draws only (no trace shows any other draw left behind); never the same draw two
// ticks running, so a draw wrongly taken for left behind is off by one tick's move for one tick.

namespace nr::fix {
namespace {

constexpr UINT kBlockBytes = 208;                   // its constant buffer
constexpr int kFloats = kBlockBytes / 4;
constexpr uint32_t kNoLabel = UINT32_MAX;
constexpr uint32_t kMaxAge = 4;  // a record older than this many ticks is no tick before
constexpr int kWritten = 16;

struct Block {
  float f[kFloats];
};
struct Vec {
  float v[4];
};

Vec Col3(const Block& b) { return {{b.f[3], b.f[7], b.f[11], b.f[15]}}; }  // mat0's translation (clip = M v)
Vec Sub(const Vec& a, const Vec& b) { return {{a.v[0] - b.v[0], a.v[1] - b.v[1], a.v[2] - b.v[2], a.v[3] - b.v[3]}}; }
double Dot(const Vec& a, const Vec& b) {
  double s = 0;
  for (int i = 0; i < 4; ++i) s += static_cast<double>(a.v[i]) * b.v[i];
  return s;
}
double Len(const Vec& a) { return std::sqrt(Dot(a, a)); }
Vec Add(const Vec& a, const Vec& b) { return {{a.v[0] + b.v[0], a.v[1] + b.v[1], a.v[2] + b.v[2], a.v[3] + b.v[3]}}; }

uint64_t Mix(uint64_t h, uint64_t x) {
  h ^= x + 0x9E3779B97F4A7C15ULL + (h << 6) + (h >> 2);
  h *= 0xff51afd7ed558ccdULL;
  return h ^ (h >> 32);
}

uint64_t HashBlock(const Block& b) {
  uint64_t w[kBlockBytes / 8];
  memcpy(w, b.f, sizeof(w));
  uint64_t h = 0x243F6A8885A308D3ULL;
  for (uint64_t x : w) h = Mix(h, x);
  return h;
}

// mat0's first three columns (all four rows) equal within 1e-4 of the larger.
bool Same3x3(const Block& a, const Block& b) {
  static constexpr int kAt[] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14};
  float diff = 0, big = 1;
  for (int i : kAt) {
    diff = (std::max)(diff, std::fabs(a.f[i] - b.f[i]));
    big = (std::max)(big, std::fabs(b.f[i]));
  }
  return diff <= 1e-4f * big;
}

// K's translation behind J's, along J's move since the tick before (r_t: J's translation then).
bool LeftBehind(const Block& k, const Block& j, const Vec& r_t) {
  const Vec d = Sub(Col3(j), r_t), o = Sub(Col3(k), Col3(j));
  const double nd = Len(d), no = Len(o);
  if (nd < 1e-6 || no < 1e-6) return false;
  const double cos = -Dot(o, d) / (no * nd), ratio = no / nd;
  return cos >= 0.7 && ratio >= 0.3 && ratio <= 8.0;
}

// o (how far a draw is from where a move d puts it): behind along d.
bool Behind(const Vec& o, const Vec& d) {
  const double nd = Len(d), no = Len(o);
  if (nd < 1e-9 || no < 1e-9) return false;
  const double cos = -Dot(o, d) / (no * nd), ratio = no / nd;
  return cos >= 0.7 && ratio >= 0.3 && ratio <= 8.0;
}

constexpr int kRot[] = {0, 1, 2, 4, 5, 6, 8, 9, 10, 12, 13, 14};  // mat0 without its translation
bool SameRot(const Block& a, const float* m) {
  float diff = 0, big = 1;
  for (int i = 0; i < 12; ++i) {
    diff = (std::max)(diff, std::fabs(a.f[kRot[i]] - m[i]));
    big = (std::max)(big, std::fabs(m[i]));
  }
  return diff <= 1e-4f * big;
}

// The same place of a mesh drawn in several places, turned a little at most (a display that slowly rotates).
bool NearRot(const Block& a, const float* m) {
  float diff = 0, big = 1;
  for (int i = 0; i < 12; ++i) {
    diff = (std::max)(diff, std::fabs(a.f[kRot[i]] - m[i]));
    big = (std::max)(big, std::fabs(m[i]));
  }
  return diff <= 5e-2f * big;
}

// How close two moves of translation t are when they are one move (float rounding at the game's 1e4 units: 0.11).
double TolAbs(const Vec& t) { return 1.5e-5 * Len(t) + 1e-9; }
double Tol(const Vec& move, const Vec& t) { return (std::max)(0.02 * Len(move), TolAbs(t)); }

// A move this tick (now - r) that does not turn back on the move of the tick before (r - rr).
bool Steady(const Vec& now, const Vec& r, const Vec& rr) {
  const Vec d = Sub(now, r), p = Sub(r, rr);
  if (Len(p) < 1e-6 || Len(d) < 1e-6) return true;
  return Dot(d, p) >= 0;
}

// ---- every 3D draw key's newest tick (all threads) ----------------------------------------------------------------
// A key's draw in its newest tick. A mesh the game draws in several places each tick (the hub has two displays of one
// model) has one of these per place.
struct Inst {
  uint32_t label = kNoLabel;  // the tick of its newest draw
  uint64_t hash = 0;          // the block drawn then
  Vec t{};                    // its translation
  uint32_t prev_label = kNoLabel;
  Vec prev_t{};  // the translation of the tick before that one
  float m[12]{};          // mat0 without its translation, in the newest tick
  bool same_rot = false;  // ... the same as in the tick before
  bool fixed = false;     // the fix wrote its block in the newest tick
  uint8_t run = 0;        // ... and in this many ticks running
};
constexpr size_t kMaxPlaces = 32;
struct Record {
  std::vector<Inst> places;
};
constexpr int kShards = 64;
struct Shard {
  SRWLOCK lock = SRWLOCK_INIT;
  std::unordered_map<uint64_t, Record> map;
};
Shard g_shards[kShards];

// ---- the camera's move, voted by the 3D draws of all lists -----------------------------------------------------------
// One vote table per pair of ticks (a draw's tick and the tick of its record before): up to four moves, each with its
// votes and whether draws of more than one translation voted for it (one object moving by itself is no camera).
struct CamMove {
  Vec d{}, t0{};
  uint32_t votes = 0;
  bool spread = false;
};
struct CamSlot {
  uint64_t pair = UINT64_MAX;
  CamMove moves[4];
  uint32_t stills = 0;  // draws that did not move (a camera at rest; else the few left where they were)
};
constexpr uint32_t kCamTicks = 8;
CamSlot g_cam[kCamTicks * kMaxAge];
SRWLOCK g_cam_lock = SRWLOCK_INIT;

CamSlot* SlotOf(uint32_t label, uint32_t before) {
  const uint32_t gap = label - before;
  if (before == kNoLabel || gap < 1 || gap > kMaxAge) return nullptr;
  return &g_cam[(label % kCamTicks) * kMaxAge + gap - 1];
}

// The move most draws made between the two ticks, once three agree; `settled`: voting can stop.
bool ReadCam(uint32_t label, uint32_t before, Vec* move, bool* settled = nullptr) {
  CamSlot* slot = SlotOf(label, before);
  if (!slot) return false;
  const uint64_t pair = (uint64_t{label} << 32) | before;
  bool known = false;
  AcquireSRWLockShared(&g_cam_lock);
  if (slot->pair == pair) {
    const CamMove* top = nullptr;
    uint32_t second = 0;
    for (const CamMove& m : slot->moves) {
      if (!m.spread) continue;  // (one translation's draws only: an object moving by itself)
      if (!top || m.votes > top->votes) {
        if (top) second = (std::max)(second, top->votes);
        top = &m;
      } else {
        second = (std::max)(second, m.votes);
      }
    }
    // (More draws at rest than moving: the camera is at rest and something else moves.)
    if (top && top->votes >= 3 && second * 3 <= top->votes && slot->stills <= top->votes) {
      *move = top->d;
      known = true;
    }
    if (settled) *settled = (top && top->votes >= 32 && slot->stills < 16) || slot->stills >= 64;
  }
  ReleaseSRWLockShared(&g_cam_lock);
  return known;
}

void VoteCam(uint32_t label, uint32_t before, const Vec& d, const Vec& r_t) {
  CamSlot* slot = SlotOf(label, before);
  if (!slot) return;
  const double tol_abs = TolAbs(r_t);
  Vec known{};
  bool settled = false;
  ReadCam(label, before, &known, &settled);
  if (settled) return;
  const uint64_t pair = (uint64_t{label} << 32) | before;
  AcquireSRWLockExclusive(&g_cam_lock);
  if (slot->pair != pair) {
    *slot = {};
    slot->pair = pair;
  }
  if (Len(d) <= 4 * tol_abs) {  // (at rest: no vote on the move)
    ++slot->stills;
    ReleaseSRWLockExclusive(&g_cam_lock);
    return;
  }
  CamMove* free_one = nullptr;
  bool voted = false;
  for (CamMove& m : slot->moves) {
    if (!m.votes) {
      if (!free_one) free_one = &m;
      continue;
    }
    if (Len(Sub(d, m.d)) > (std::max)(0.02 * Len(m.d), tol_abs)) continue;
    ++m.votes;
    if (Len(Sub(r_t, m.t0)) > 1e-3 * Len(r_t)) m.spread = true;
    voted = true;
    break;
  }
  if (!voted && free_one) *free_one = {d, r_t, 1, false};
  ReleaseSRWLockExclusive(&g_cam_lock);
}

// ---- each group's block of this tick, for the draws of its other lists ----------------------------------------------
// A group: the draws that shared one block in their tick before (ref). The first one-triangle draw of a group whose
// translation makes the camera's move files its block here: the block a draw of the group that kept its old one, or
// lies behind, is drawn with (the group's lists are recorded on several threads).
struct Mate {
  uint32_t label;
  Block block;
};
SRWLOCK g_mates_lock = SRWLOCK_INIT;
std::unordered_map<uint64_t, Mate> g_mates;

bool FindMate(uint64_t ref, Block* out) {
  bool found = false;
  AcquireSRWLockShared(&g_mates_lock);
  const auto it = g_mates.find(ref);
  if (it != g_mates.end()) {
    if (out) *out = it->second.block;
    found = true;
  }
  ReleaseSRWLockShared(&g_mates_lock);
  return found;
}

void AddMate(uint64_t ref, uint32_t label, const Block& b) {
  if (FindMate(ref, nullptr)) return;
  AcquireSRWLockExclusive(&g_mates_lock);
  g_mates.try_emplace(ref, Mate{label, b});
  ReleaseSRWLockExclusive(&g_mates_lock);
}

// ---- each deferred context's state and its list's references (one thread at a time) --------------------------------
struct Cand {
  uint64_t ref;   // the block of the tick before shared by its draws (hash and tick)
  uint64_t hash;  // the block they drew now
  Block block;
  uint32_t steady = 0;  // its draws whose move did not turn back
  int32_t next = -1;    // the next block of the same ref
  // For the watch ([Debug] StaleTransformsLog):
  Vec r_t{};            // the translation of the tick before
  uint32_t votes = 0;   // its draws
  uint32_t fixed = 0;   // draws given this block by the fix
  uint32_t by_cam = 0;  // ... of them by the camera's move
  uint32_t pos = 0;     // the ref's draws in this list before its first
  bool tri = false;     // one-triangle draws
  uint64_t r_hash = 0;  // the block of the tick before
  uint32_t why = 0;     // why a draw off the camera's move was not put right (kWhy...)
  uint32_t cam = 0, with_cam = 0;  // its draws with the camera's move known, and of them those that made it
};
struct Ref {
  int32_t first;   // its first block
  uint32_t draws;  // its draws in this list
};
// The watch of every draw's constants (every shader, both stages; it changes nothing). The game's recorder uploads
// each constant buffer of a draw in the draw's own list; a draw with a bound buffer its list never wrote runs with
// whatever that buffer holds when the list is executed ([Fixes] ConstantsFlag, render/sort_fix.cpp).
constexpr int kStages = 2;  // vertex, pixel
constexpr int kCbSlots = D3D11_COMMONSHADER_CONSTANT_BUFFER_API_SLOT_COUNT;
struct Unwritten {
  ID3D11Buffer* b;
  uint8_t stage, slot;
  bool vs3d;             // under the 3D vertex shader
  uint32_t bytes;        // the buffer's size
  uint32_t draws;        // the list's draws with it
  uint32_t first_draw;   // the first one's number in its list
  uint32_t first_count;  // ... and its indices
  uint32_t label;        // the tick its list was finished in
};
constexpr size_t kMaxUnwritten = 48;

struct State {
  ID3D11Buffer* cbs[kStages][kCbSlots]{};
  uint32_t cb_mask[kStages]{};   // the slots with a buffer
  std::vector<uintptr_t> wrote;  // the resources this list has written (open addressing, 0 = free)
  uint32_t wrote_n = 0;
  uint32_t list_draws = 0;
  std::vector<Unwritten> unwritten;
  ID3D11VertexShader* vs = nullptr;
  bool vs3d = false;
  ID3D11Buffer* cb0 = nullptr;
  ID3D11Buffer* vb = nullptr;
  UINT vb_stride = 0, vb_offset = 0;
  ID3D11Buffer* ib = nullptr;
  DXGI_FORMAT ib_format = DXGI_FORMAT_UNKNOWN;
  UINT ib_offset = 0;
  ID3D11Resource* open = nullptr;  // a 208-byte constant buffer the game has mapped
  const void* open_data = nullptr;
  ID3D11Resource* written_r[kWritten]{};
  Block written[kWritten];
  int next_written = 0;
  uint32_t label = kNoLabel;  // the tick of the list being recorded (at its first 3D draw)
  std::unordered_map<uint64_t, Ref> refs;
  std::vector<Cand> cands;
};

PtrTable<4096> g_states;
std::mutex g_states_mutex;

std::atomic<bool> g_on{true};
std::atomic<bool> g_watch{false};

// The w rows of the last multi-triangle draws' transforms (ViewDirection).
constexpr int kViewRing = 32;
SRWLOCK g_view_lock = SRWLOCK_INIT;
float g_view_ring[kViewRing][3];
uint32_t g_view_at = 0, g_view_filled = 0;

// ---- the watch ([Debug] StaleTransformsLog): every tick's one-triangle groups over all its lists ---------------------
// A group: the one-triangle draws that shared one block in the tick before. Its blocks now, each with its draws, lists,
// and how it stood in them; a block left behind the group's (the rule above) is logged with why it was or was not
// put right. Runs with the fix on or off.
enum : uint32_t {
  kWhyNoCamera = 1,    // the camera's move was not known yet (too few draws had voted)
  kWhyJustFixed = 2,   // put right too many ticks running (kRunOwn, kRunMate)
  kWhyAgrees = 4,      // a draw before it in its list has its block
  kWhyNoMate = 8,      // no draw of its group had made the camera's move yet, in any list
  kWhyNoHistory = 16,  // ... and it did not make the camera's move in its tick before
  kWhyNotBehind = 32,  // off the camera's move, but not behind it
};
struct Var {
  uint32_t cam = 0, with_cam = 0, fixed = 0, by_cam = 0;
  uint32_t why = 0;
  uint64_t hash = 0;
  Block block{};
  uint32_t votes = 0, lists = 0;
  uint32_t alone = 0;  // lists where the group drew only this block
  uint32_t first = 0;  // lists where it came first, the group's block after it
  uint32_t later = 0;  // lists where it came after the group's block
};
struct Group {
  uint64_t r_hash = 0;
  Vec r_t{};
  uint32_t lists = 0, fixed = 0, by_cam = 0;
  std::vector<Var> vars;
};
std::mutex g_watch_mutex;
std::map<uint32_t, std::unordered_map<uint64_t, Group>> g_watched;  // by tick
struct WatchCounts {
  uint64_t behind = 0, fixed = 0, first = 0, alone = 0, other = 0, groups = 0;
};
WatchCounts g_wc;
std::atomic<uint32_t> g_epoch{0};
std::atomic<uint64_t> g_checked{0}, g_replaced{0};
std::atomic<uint32_t> g_cam_seen{0};  // the newest tick in which a draw found the camera's move known (+1; 0: none)
std::atomic<uint64_t> g_draws3d{0}, g_no_own{0};  // 3D draws, and those with no constants written in their own list
// Draws off the camera's move while it moves (every kind of 3D draw; nothing is changed by this): [0] one-triangle
// draws, [1] the others. `kept`: with the very block of their tick before; `behind`: behind the camera's move of this
// tick or the one before; `others`: with a block another draw had a moment ago.
struct OffCounts {
  std::atomic<uint64_t> seen{0}, off{0}, kept{0}, behind{0}, others{0};
};
OffCounts g_off[2];
constexpr size_t kRecent = 4096;
std::atomic<uint64_t> g_recent_hash[kRecent], g_recent_key[kRecent];  // the blocks drawn a moment ago, and by what
std::atomic<int> g_off_lines{0};
std::atomic<uint64_t> g_unpaired{0};  // one-triangle draws of a mesh drawn in several places, with no clear place

State* Get(ID3D11DeviceContext* c) {
  if (void* p = g_states.Find(c)) return static_cast<State*>(p);
  std::lock_guard lock(g_states_mutex);
  if (void* p = g_states.Find(c)) return static_cast<State*>(p);
  auto* st = new State;
  st->refs.reserve(256);
  if (!g_states.Insert(c, st)) {
    delete st;
    return nullptr;
  }
  return st;
}

void ResetBindings(State* st) {
  memset(st->cbs, 0, sizeof(st->cbs));
  st->cb_mask[0] = st->cb_mask[1] = 0;
  st->vs = nullptr;
  st->vs3d = false;
  st->cb0 = st->vb = st->ib = nullptr;
  st->vb_stride = st->vb_offset = st->ib_offset = 0;
  st->ib_format = DXGI_FORMAT_UNKNOWN;
}

// ---- the watch of every draw's constants ----------------------------------------------------------------------------
inline size_t HashPtr(uintptr_t p) { return static_cast<size_t>(((p >> 4) * 0x9E3779B97F4A7C15ull) >> 20); }

// Every resource a deferred list wrote, and the tick it was last written in (any thread; a lost entry only makes
// one draw count as "no list uploads it").
constexpr size_t kTickTab = 1 << 17;
struct TickSlot {
  std::atomic<uintptr_t> p{0};
  std::atomic<uint32_t> tick{0};
};
TickSlot g_tick_tab[kTickTab];

void NoteTick(uintptr_t p, uint32_t tick) {
  const size_t h = HashPtr(p);
  for (size_t i = 0; i < 8; ++i) {
    TickSlot& s = g_tick_tab[(h + i) & (kTickTab - 1)];
    uintptr_t cur = s.p.load(std::memory_order_relaxed);
    if (cur == 0 && s.p.compare_exchange_strong(cur, p, std::memory_order_relaxed)) cur = p;
    if (cur == p) {
      s.tick.store(tick, std::memory_order_relaxed);
      return;
    }
  }
  TickSlot& s = g_tick_tab[h & (kTickTab - 1)];
  s.p.store(p, std::memory_order_relaxed);
  s.tick.store(tick, std::memory_order_relaxed);
}

bool WrittenLately(uintptr_t p, uint32_t epoch) {
  const size_t h = HashPtr(p);
  for (size_t i = 0; i < 8; ++i) {
    const TickSlot& s = g_tick_tab[(h + i) & (kTickTab - 1)];
    const uintptr_t cur = s.p.load(std::memory_order_relaxed);
    if (cur == p) return epoch - s.tick.load(std::memory_order_relaxed) <= 4;
    if (cur == 0) return false;
  }
  return false;
}

void InsertWrote(State* st, uintptr_t p) {
  const size_t mask = st->wrote.size() - 1;
  for (size_t i = HashPtr(p) & mask;; i = (i + 1) & mask) {
    if (st->wrote[i] == p) return;
    if (st->wrote[i] == 0) {
      st->wrote[i] = p;
      ++st->wrote_n;
      return;
    }
  }
}

bool Wrote(const State* st, uintptr_t p) {
  if (st->wrote_n == 0) return false;
  const size_t mask = st->wrote.size() - 1;
  for (size_t i = HashPtr(p) & mask;; i = (i + 1) & mask) {
    if (st->wrote[i] == p) return true;
    if (st->wrote[i] == 0) return false;
  }
}

void NoteWrite(State* st, const ID3D11Resource* r) {
  if (st->wrote.empty()) st->wrote.assign(1024, 0);
  if ((st->wrote_n + 1) * 2 > st->wrote.size()) {
    std::vector<uintptr_t> old(st->wrote.size() * 2, 0);
    old.swap(st->wrote);
    st->wrote_n = 0;
    for (const uintptr_t p : old) {
      if (p) InsertWrote(st, p);
    }
  }
  InsertWrote(st, reinterpret_cast<uintptr_t>(r));
  NoteTick(reinterpret_cast<uintptr_t>(r), g_epoch.load(std::memory_order_relaxed));
}

std::atomic<uint64_t> g_cw_draws{0}, g_cw_dropped{0};
std::mutex g_unwritten_mutex;
std::vector<Unwritten> g_unwritten;  // of lists finished, until two ticks have passed

void CheckConstants(State* st, UINT count) {
  const uint32_t no = st->list_draws++;
  g_cw_draws.fetch_add(1, std::memory_order_relaxed);
  for (int stage = 0; stage < kStages; ++stage) {
    for (uint32_t m = st->cb_mask[stage]; m; m &= m - 1) {
      unsigned long slot = 0;
      _BitScanForward(&slot, m);
      ID3D11Buffer* b = st->cbs[stage][slot];
      if (Wrote(st, reinterpret_cast<uintptr_t>(b))) continue;
      Unwritten* u = nullptr;
      for (Unwritten& x : st->unwritten) {
        if (x.b == b && x.stage == stage && x.slot == slot) u = &x;
      }
      if (!u) {
        if (st->unwritten.size() >= kMaxUnwritten) {
          g_cw_dropped.fetch_add(1, std::memory_order_relaxed);
          continue;
        }
        D3D11_BUFFER_DESC d{};
        b->GetDesc(&d);
        st->unwritten.push_back({b, static_cast<uint8_t>(stage), static_cast<uint8_t>(slot), st->vs3d, d.ByteWidth, 0,
                                 no, count, 0});
        u = &st->unwritten.back();
      }
      ++u->draws;
    }
  }
}

void SetCbs(State* st, int stage, UINT slot, UINT n, ID3D11Buffer* const* b) {
  for (UINT i = 0; i < n && slot + i < static_cast<UINT>(kCbSlots); ++i) {
    ID3D11Buffer* x = b ? b[i] : nullptr;
    st->cbs[stage][slot + i] = x;
    if (x) st->cb_mask[stage] |= 1u << (slot + i);
    else st->cb_mask[stage] &= ~(1u << (slot + i));
  }
}

// Once per tick: the finished lists' draws without constants of their own, told apart by whether any list wrote
// the buffer lately (the fault) or none did (data that never changes); a line every 600 ticks.
void WatchConstants(uint32_t epoch) {
  static uint64_t racy[kStages], racy_3d = 0, racy_lists = 0, fixed_data = 0, draws_before = 0;
  static int lines = 0;
  std::vector<Unwritten> due;
  {
    std::lock_guard lock(g_unwritten_mutex);
    size_t keep = 0;
    for (size_t i = 0; i < g_unwritten.size(); ++i) {
      if (epoch - g_unwritten[i].label >= 2) due.push_back(g_unwritten[i]);
      else g_unwritten[keep++] = g_unwritten[i];
    }
    g_unwritten.resize(keep);
  }
  for (const Unwritten& u : due) {
    if (!WrittenLately(reinterpret_cast<uintptr_t>(u.b), epoch)) {
      fixed_data += u.draws;
      continue;
    }
    racy[u.stage] += u.draws;
    if (u.vs3d) racy_3d += u.draws;
    ++racy_lists;
    if (lines++ < 8) {
      NR_INFO("Constants not uploaded: tick %u, %s slot %u (%u bytes), %u draw(s) of a list from its draw %u on (%u "
              "indices)%s; another list uploaded that buffer",
              u.label, u.stage == 0 ? "vertex" : "pixel", u.slot, u.bytes, u.draws, u.first_draw, u.first_count,
              u.vs3d ? ", the 3D shader" : "");
    }
  }
  if (epoch % 600 != 0) return;
  const uint64_t draws = g_cw_draws.load(std::memory_order_relaxed);
  if (draws != draws_before) {
    NR_INFO("Constants watch, last 600 ticks: of %llu draws, %llu ran without their constants uploaded in their own "
            "list while another list uploaded them (vertex %llu, pixel %llu; under the 3D shader %llu; %llu lists); "
            "%llu with constants no list uploads; %llu not counted",
            static_cast<unsigned long long>(draws - draws_before), static_cast<unsigned long long>(racy[0] + racy[1]),
            static_cast<unsigned long long>(racy[0]), static_cast<unsigned long long>(racy[1]),
            static_cast<unsigned long long>(racy_3d), static_cast<unsigned long long>(racy_lists),
            static_cast<unsigned long long>(fixed_data),
            static_cast<unsigned long long>(g_cw_dropped.exchange(0, std::memory_order_relaxed)));
  }
  draws_before = draws;
  racy[0] = racy[1] = racy_3d = racy_lists = fixed_data = 0;
  lines = 0;
}

const Block* WrittenBlock(const State* st, const ID3D11Resource* r) {
  for (int i = 0; i < kWritten; ++i) {
    if (st->written_r[i] == r) return &st->written[i];
  }
  return nullptr;
}

}  // namespace

void OnVertexShader(ID3D11DeviceContext* c, ID3D11VertexShader* s) {
  State* st = Get(c);
  if (!st || st->vs == s) return;
  static const uint64_t watched = Settings().fix_stale_vs;  // the 3D vertex shader fddcd6db... (docs/FRAMEGEN.md)
  st->vs = s;
  st->vs3d = s && (!watched || shaders::HashOf(s) == watched);
}

void OnVSConstantBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b) {
  if (n == 0) return;
  if (State* st = Get(c)) {
    SetCbs(st, 0, slot, n, b);
    if (slot == 0) st->cb0 = b ? b[0] : nullptr;
  }
}

void OnPSConstantBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b) {
  if (n == 0) return;
  if (State* st = Get(c)) SetCbs(st, 1, slot, n, b);
}

void BeforeDraw(ID3D11DeviceContext* c, UINT count) {
  if (State* st = static_cast<State*>(g_states.Find(c))) CheckConstants(st, count);
}

void OnVertexBuffers(ID3D11DeviceContext* c, UINT slot, UINT n, ID3D11Buffer* const* b, const UINT* strides,
                     const UINT* offsets) {
  if (slot != 0 || n == 0) return;
  if (State* st = Get(c)) {
    st->vb = b ? b[0] : nullptr;
    st->vb_stride = strides ? strides[0] : 0;
    st->vb_offset = offsets ? offsets[0] : 0;
  }
}

void OnIndexBuffer(ID3D11DeviceContext* c, ID3D11Buffer* b, DXGI_FORMAT format, UINT offset) {
  if (State* st = Get(c)) {
    st->ib = b;
    st->ib_format = format;
    st->ib_offset = offset;
  }
}

void AfterMap(ID3D11DeviceContext* c, ID3D11Resource* r, D3D11_MAP type, void* data) {
  if (type != D3D11_MAP_WRITE_DISCARD || !r || !data) return;
  if (State* st = Get(c)) NoteWrite(st, r);
  if (!g_on.load(std::memory_order_relaxed) && !g_watch.load(std::memory_order_relaxed)) return;
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return;
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
  if (d.ByteWidth != kBlockBytes || !(d.BindFlags & D3D11_BIND_CONSTANT_BUFFER)) return;
  if (State* st = Get(c)) {
    st->open = r;
    st->open_data = data;
  }
}

void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r) {
  State* st = static_cast<State*>(g_states.Find(c));
  if (!st || !st->open || st->open != r) return;
  int at = -1;
  for (int i = 0; i < kWritten; ++i) {
    if (st->written_r[i] == r) at = i;
  }
  if (at < 0) {
    at = st->next_written;
    st->next_written = (st->next_written + 1) % kWritten;
    st->written_r[at] = r;
  }
  memcpy(st->written[at].f, st->open_data, kBlockBytes);
  st->open = nullptr;
  st->open_data = nullptr;
}

void BeforeDrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base) {
  State* st = static_cast<State*>(g_states.Find(c));
  if (st) CheckConstants(st, count);
  const bool fix = g_on.load(std::memory_order_relaxed);
  if (!fix && !g_watch.load(std::memory_order_relaxed)) return;
  if (!st || !st->vs3d || !st->cb0) return;
  const Block* bk = WrittenBlock(st, st->cb0);
  g_draws3d.fetch_add(1, std::memory_order_relaxed);
  if (!bk) {  // (drawn with whatever the buffer holds when its list runs: the fault [Fixes] OwnConstants is for)
    g_no_own.fetch_add(1, std::memory_order_relaxed);
    return;
  }
  if (st->label == kNoLabel) st->label = g_epoch.load(std::memory_order_acquire);
  const uint32_t label = st->label;

  uint64_t key = Mix(0, reinterpret_cast<uintptr_t>(st->vb));
  key = Mix(key, (uint64_t{st->vb_stride} << 32) | st->vb_offset);
  key = Mix(key, reinterpret_cast<uintptr_t>(st->ib));
  key = Mix(key, (uint64_t{static_cast<uint32_t>(st->ib_format)} << 32) | st->ib_offset);
  key = Mix(key, (uint64_t{count} << 32) | start);
  key = Mix(key, static_cast<uint32_t>(base));

  const uint64_t hb = HashBlock(*bk);
  const bool tri = count == 3;
  if (count > 6) {  // (a model's worth of triangles: the level and its props)
    const float len = std::sqrt(bk->f[12] * bk->f[12] + bk->f[13] * bk->f[13] + bk->f[14] * bk->f[14]);
    if (std::fabs(len - 1) <= 2e-3f) {
      AcquireSRWLockExclusive(&g_view_lock);
      float* slot = g_view_ring[g_view_at++ % kViewRing];
      slot[0] = bk->f[12], slot[1] = bk->f[13], slot[2] = bk->f[14];
      if (g_view_filled < kViewRing) ++g_view_filled;
      ReleaseSRWLockExclusive(&g_view_lock);
    }
  }
  Block fixed{};
  bool replace = false, by_cam = false;
  Shard& sh = g_shards[key % kShards];
  AcquireSRWLockExclusive(&sh.lock);
  Record& rec = sh.map[key];
  const Vec t_raw = Col3(*bk);
  // Its record of the tick before: the key's only one; or, the mesh being drawn in several places, the one place it
  // clearly continues (it stands where that one stood, or where the camera's move puts that one, or four times
  // nearer to it than to any other).
  Inst* mine = nullptr;
  bool paired = false;
  {
    int alive = 0, open = 0, matches = 0;
    Inst *only = nullptr, *match = nullptr, *nearest = nullptr;
    double nearest_d = 0, second_d = -1;
    for (Inst& i : rec.places) {
      if (i.label == label) {  // (another draw of this tick has it)
        ++alive;
        continue;
      }
      if (i.label == kNoLabel || label - i.label > kMaxAge) continue;
      ++alive;
      ++open;
      only = &i;
      if (!NearRot(*bk, i.m)) continue;
      const double dist = Len(Sub(t_raw, i.t));
      if (!nearest || dist < nearest_d) {
        if (nearest) second_d = nearest_d;
        nearest = &i, nearest_d = dist;
      } else if (second_d < 0 || dist < second_d) {
        second_d = dist;
      }
      Vec cam{};
      bool hit = dist <= TolAbs(i.t);
      if (!hit && ReadCam(label, i.label, &cam)) hit = Len(Sub(t_raw, Add(i.t, cam))) <= Tol(cam, i.t);
      if (hit) ++matches, match = &i;
    }
    if (alive == 1 && open == 1) mine = only, paired = true;
    else if (matches == 1) mine = match, paired = true;
    else if (nearest && !matches && (second_d < 0 || nearest_d * 4 <= second_d)) mine = nearest, paired = true;
    else mine = nearest;  // (kept up to date; nothing is decided from it)
    if (!paired && (alive > 1 || open > 1) && tri) g_unpaired.fetch_add(1, std::memory_order_relaxed);
    if (!mine) {
      for (Inst& i : rec.places) {
        if (i.label == kNoLabel || (i.label != label && label - i.label > kMaxAge)) mine = &i;
      }
      if (mine) {
        *mine = {};
      } else if (rec.places.size() < kMaxPlaces) {
        rec.places.emplace_back();
        mine = &rec.places.back();
      } else {  // (drawn in too many places to follow)
        ReleaseSRWLockExclusive(&sh.lock);
        return;
      }
    }
  }
  const Inst old = *mine;
  const bool has_prev = paired && old.label != kNoLabel;
  uint64_t h_out = hb;
  Vec t_out = t_raw;
  bool same_rot = false;
  if (has_prev) {
    // The camera's move over this draw's ticks, whether the draw made it, and whether it made the camera's move of
    // its ticks before.
    same_rot = SameRot(*bk, old.m);
    const Vec d_raw = Sub(t_raw, old.t);
    Vec cam{}, cam_before{};
    const bool cam_known = ReadCam(label, old.label, &cam);
    if (cam_known) g_cam_seen.store(label + 1, std::memory_order_relaxed);
    const double tol = cam_known ? Tol(cam, old.t) : 0;
    const bool follows = cam_known && Len(Sub(d_raw, cam)) <= tol;
    // (its translation made the camera's move in its tick before; `followed`: and it did not turn)
    // (As it was drawn: a draw put right in its tick before made the move with the block it was given.)
    const bool went_along = ReadCam(old.label, old.prev_label, &cam_before) &&
                            Len(Sub(Sub(old.t, old.prev_t), cam_before)) <= Tol(cam_before, old.prev_t);
    const bool followed = went_along && old.same_rot;
    const bool kept = hb == old.hash;  // the very block of its tick before

    // Its group's block now: from the draws before it in its list (and whether it has one of theirs), or from
    // another list.
    const uint64_t ref = Mix(old.hash, old.label);
    auto it = st->refs.find(ref);
    const Cand* best = nullptr;
    bool agrees = false;
    if (it != st->refs.end()) {
      for (int32_t i = it->second.first; i >= 0; i = st->cands[i].next) {
        const Cand& cand = st->cands[i];
        if (cand.hash == old.hash || !cand.steady) continue;
        if (cand.hash == hb) {
          agrees = true;
          break;
        }
        if (!best || cand.steady > best->steady) best = &cand;
      }
    }
    Block cross{}, own{};
    const bool has_cross = tri && cam_known && !follows && FindMate(ref, &cross);
    // A draw left behind several ticks running is put right in each: with its group's block for up to kRunMate
    // ticks (triangles of one model always share a transform, so the group's block is the right one), with its own
    // block moved for up to kRunOwn (then it shows as the game drew it, should it be something that moves by itself).
    constexpr uint8_t kRunMate = 12, kRunOwn = 4;
    const bool may_fix = fix && tri && !agrees && old.run < kRunMate;
    const Block* take = nullptr;
    if (may_fix && !kept && best && Same3x3(*bk, best->block) && LeftBehind(*bk, best->block, old.t)) {
      take = &best->block;
    } else if (may_fix && !kept && has_cross && Same3x3(*bk, cross) && LeftBehind(*bk, cross, old.t)) {
      take = &cross;
    } else if (may_fix && cam_known && !follows) {
      // Off the camera's move. A draw of its group (the draws that shared its block the tick before: one model's
      // triangles, which always share a transform) has made the move: it is drawn with that one's block, wherever
      // its own lies. With no such draw yet: if it kept its old block, or lies behind the camera's move of this tick
      // or of the one before (at the top of a jump the camera turns), and it made the camera's move before, it is
      // drawn with its own block moved.
      const Vec want = Add(old.t, cam);
      const Vec off = Sub(d_raw, cam);
      if (best && Len(Sub(Col3(best->block), want)) <= tol && (kept || Same3x3(*bk, best->block))) {
        take = &best->block;
      } else if (has_cross && (kept || Same3x3(*bk, cross))) {
        take = &cross;
      } else if (old.run < kRunOwn &&
                 (kept ? went_along : followed && same_rot && (Behind(off, cam) || Behind(off, cam_before)))) {
        own = *bk;
        own.f[3] = want.v[0], own.f[7] = want.v[1], own.f[11] = want.v[2], own.f[15] = want.v[3];
        take = &own;
      }
      by_cam = take != nullptr;
    }
    if (take) {
      fixed = *take;
      h_out = HashBlock(fixed);
      replace = true;
    }
    uint32_t why = 0;
    if (tri && !replace && !follows && (kept || !cam_known || Len(Sub(d_raw, cam)) > tol)) {
      if (!cam_known) why |= kWhyNoCamera;
      if (old.run >= kRunOwn) why |= kWhyJustFixed;
      if (agrees) why |= kWhyAgrees;
      if (!best && !has_cross) why |= kWhyNoMate;
      if (kept ? !went_along : !followed) why |= kWhyNoHistory;
      if (cam_known && !kept && !Behind(Sub(d_raw, cam), cam) && !Behind(Sub(d_raw, cam), cam_before)) {
        why |= kWhyNotBehind;
      }
    }
    if (tri && follows && !replace) AddMate(ref, label, *bk);
    if (cam_known && same_rot) {  // (the watch of every kind of draw)
      OffCounts& oc = g_off[tri ? 0 : 1];
      oc.seen.fetch_add(1, std::memory_order_relaxed);
      if (!follows && !replace) {
        const Vec off = Sub(d_raw, cam);
        const bool is_behind = Behind(off, cam) || Behind(off, cam_before);
        const size_t slot = static_cast<size_t>(hb % kRecent);
        const bool of_another = g_recent_hash[slot].load(std::memory_order_relaxed) == hb &&
                                g_recent_key[slot].load(std::memory_order_relaxed) != key;
        oc.off.fetch_add(1, std::memory_order_relaxed);
        if (kept) oc.kept.fetch_add(1, std::memory_order_relaxed);
        if (is_behind) oc.behind.fetch_add(1, std::memory_order_relaxed);
        if (of_another) oc.others.fetch_add(1, std::memory_order_relaxed);
        if (g_watch.load(std::memory_order_relaxed) && g_off_lines.fetch_add(1, std::memory_order_relaxed) < 12) {
          NR_INFO("Off the camera's move: tick %u, a draw of %u indices (start %u, base %d): moved (%.2f, %.2f, %.2f), "
                  "the camera (%.2f, %.2f, %.2f)%s%s%s",
                  label, count, start, base, d_raw.v[0], d_raw.v[1], d_raw.v[3], cam.v[0], cam.v[1], cam.v[3],
                  kept ? "; the very block of the tick before" : "", is_behind ? "; behind" : "",
                  of_another ? "; a block another draw just had" : "");
        }
      }
    }
    {
      const size_t slot = static_cast<size_t>(hb % kRecent);
      g_recent_hash[slot].store(hb, std::memory_order_relaxed);
      g_recent_key[slot].store(key, std::memory_order_relaxed);
    }
    if (replace) t_out = Col3(fixed);

    // This draw is a reference for the rest of its list.
    const Vec& rr = old.prev_label != kNoLabel && old.label - old.prev_label <= kMaxAge ? old.prev_t : old.t;
    const bool steady = h_out != old.hash && Steady(t_out, old.t, rr);
    int32_t found = -1, last = -1;
    if (it != st->refs.end()) {
      for (int32_t i = it->second.first; i >= 0; i = st->cands[i].next) {
        last = i;
        if (st->cands[i].hash == h_out) {
          found = i;
          break;
        }
      }
    }
    if (found < 0) {
      Cand cand{ref, h_out, replace ? fixed : *bk, 0, -1};
      cand.r_t = old.t;
      cand.r_hash = old.hash;
      cand.pos = it != st->refs.end() ? it->second.draws : 0;
      cand.tri = tri;
      st->cands.push_back(cand);
      found = static_cast<int32_t>(st->cands.size() - 1);
      if (last >= 0) st->cands[last].next = found;
      else it = st->refs.emplace(ref, Ref{found, 0}).first;
    }
    Cand& filed = st->cands[found];
    if (steady) ++filed.steady;
    ++filed.votes;
    if (replace) ++filed.fixed;
    if (by_cam) ++filed.by_cam;
    filed.why |= why;
    if (cam_known) ++filed.cam;
    if (follows || replace) ++filed.with_cam;
    ++it->second.draws;
    if (same_rot && !replace) VoteCam(label, old.label, d_raw, old.t);
  }
  if (old.label != kNoLabel) {
    mine->prev_label = old.label;
    mine->prev_t = old.t;
  }
  mine->label = label;
  mine->hash = h_out;
  mine->t = t_out;
  for (int i = 0; i < 12; ++i) mine->m[i] = bk->f[kRot[i]];
  mine->same_rot = same_rot;
  mine->fixed = replace;
  mine->run = replace ? static_cast<uint8_t>(old.run < 255 ? old.run + 1 : 255) : 0;
  ReleaseSRWLockExclusive(&sh.lock);

  if (has_prev) g_checked.fetch_add(1, std::memory_order_relaxed);
  if (!replace) return;
  // Written again through the context (the trace and 120 FPS's twin see it as the game's write).
  ID3D11Buffer* cb = st->cb0;
  D3D11_MAPPED_SUBRESOURCE m{};
  if (SUCCEEDED(c->Map(cb, 0, D3D11_MAP_WRITE_DISCARD, 0, &m)) && m.pData) {
    memcpy(m.pData, fixed.f, kBlockBytes);
    c->Unmap(cb, 0);
    g_replaced.fetch_add(1, std::memory_order_relaxed);
  } else {
    static std::atomic<bool> told{false};
    if (!told.exchange(true)) NR_WARN("Stale transform fix: the constant buffer could not be mapped again");
  }
}

// Every small group (a display of one or two quads) of a tick in which the camera's move was known, one row per block
// it drew: Disgaea5-Reforged\stale_small.tsv. What such a display does tick by tick during a jump, with what the
// fix did to it (the user's "worst" display is two triangles: a group too small for the log lines above).
static void SmallGroup(uint32_t tick, uint64_t ref, const Group& g, uint32_t draws) {
  static FILE* file = nullptr;
  static uint32_t rows = 0;
  uint32_t cam = 0;
  for (const Var& v : g.vars) cam += v.cam;
  if (!cam || rows > 400000) return;
  if (!file) {
    file = _wfopen((GetPaths().data_dir / L"stale_small.tsv").c_str(), L"wb");
    if (!file) {
      rows = UINT32_MAX;
      return;
    }
    fprintf(file, "tick\tgroup\tdraws\tlists\tblocks\tvotes\tcamera_known\tmade_the_move\tkept_old_block\tput_right\t"
                  "by_camera\twhy\told_x\told_y\told_w\tx\ty\tw\n");
  }
  for (const Var& v : g.vars) {
    const Vec t = Col3(v.block);
    fprintf(file, "%u\t%016llx\t%u\t%u\t%zu\t%u\t%u\t%u\t%d\t%u\t%u\t0x%X\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f\t%.3f\n", tick,
            static_cast<unsigned long long>(ref), draws, g.lists, g.vars.size(), v.votes, v.cam, v.with_cam,
            v.hash == g.r_hash ? 1 : 0, v.fixed, v.by_cam, v.why, g.r_t.v[0], g.r_t.v[1], g.r_t.v[3], t.v[0], t.v[1],
            t.v[3]);
    ++rows;
  }
  if (rows % 64 < g.vars.size()) fflush(file);
}

// Ticks whose lists are all finished (three ticks back): their groups' blocks left behind, logged.
static void Watch(uint32_t epoch) {
  static int lines = 0;
  if (epoch % 600 == 0) {
    static uint64_t last_unpaired = 0;
    const uint64_t unpaired = g_unpaired.load(std::memory_order_relaxed);
    if (unpaired - last_unpaired > 600) {
      NR_INFO("Stale transform watch, last 600 ticks: %llu one-triangle draws a tick not followed (their mesh is drawn "
              "in several places and none was clearly theirs)",
              static_cast<unsigned long long>((unpaired - last_unpaired) / 600));
    }
    last_unpaired = unpaired;
    if (g_wc.behind || g_wc.fixed) {
      NR_INFO("Stale transform watch, last 600 ticks: %llu hologram triangles left behind (%llu groups): put right %llu; "
              "not: first of their group in their list %llu, the group's only block in their list %llu, other %llu",
              static_cast<unsigned long long>(g_wc.behind + g_wc.fixed), static_cast<unsigned long long>(g_wc.groups),
              static_cast<unsigned long long>(g_wc.fixed), static_cast<unsigned long long>(g_wc.first),
              static_cast<unsigned long long>(g_wc.alone), static_cast<unsigned long long>(g_wc.other));
    }
    g_wc = {};
    lines = 0;
  }
  std::vector<std::pair<uint32_t, std::unordered_map<uint64_t, Group>>> done;
  {
    std::lock_guard lock(g_watch_mutex);
    while (!g_watched.empty() && epoch - g_watched.begin()->first >= 3 && epoch - g_watched.begin()->first < 0x80000000u) {
      done.emplace_back(g_watched.begin()->first, std::move(g_watched.begin()->second));
      g_watched.erase(g_watched.begin());
    }
  }
  for (auto& [tick, groups] : done) {
    for (auto& [ref, g] : groups) {
      uint32_t draws = 0;
      const Var* m = nullptr;
      for (const Var& v : g.vars) {
        draws += v.votes;
        if (!m || v.votes > m->votes) m = &v;
      }
      if (!m) continue;
      if (draws <= 4) SmallGroup(tick, ref, g, draws);
      if (draws < 3) {  // (two triangles: the one that made the camera's move is the group's)
        const Var* mover = nullptr;
        int movers = 0;
        for (const Var& v : g.vars) {
          if (v.with_cam) mover = &v, ++movers;
        }
        if (movers != 1 && !g.fixed) continue;
        if (movers == 1) m = mover;
      }
      std::string what;
      uint32_t behind = 0;
      for (const Var& v : g.vars) {
        // (the very block of the tick before, or the group's with another translation)
        if (&v == m || !(v.hash == g.r_hash || Same3x3(v.block, m->block)) || !LeftBehind(v.block, m->block, g.r_t)) {
          continue;
        }
        behind += v.votes;
        g_wc.first += v.first ? v.votes : 0;
        g_wc.alone += !v.first && v.alone ? v.votes : 0;
        g_wc.other += !v.first && !v.alone ? v.votes : 0;
        const Vec d = Sub(Col3(m->block), g.r_t), o = Sub(Col3(v.block), Col3(m->block));
        char part[200];
        snprintf(part, sizeof(part),
                 " | %u left behind by %.2f ticks of its move%s, in %u lists (alone %u, first %u, later %u), why 0x%X",
                 v.votes, Len(o) / (std::max)(Len(d), 1e-9), v.hash == g.r_hash ? " (the block of the tick before)" : "",
                 v.lists, v.alone, v.first, v.later, v.why);
        what += part;
      }
      g_wc.behind += behind;
      g_wc.fixed += g.fixed;
      if (behind || g.fixed) ++g_wc.groups;
      if ((behind || g.fixed) && lines < 40) {
        ++lines;
        const Vec t = Col3(m->block);
        NR_INFO("Stale transform watch: tick %u, a group of %u triangles in %u lists (centre %.2f, %.2f): put right %u "
                "(%u by the camera's move)%s",
                tick, draws, g.lists, t.v[3] != 0 ? t.v[0] / t.v[3] : 0.f, t.v[3] != 0 ? t.v[1] / t.v[3] : 0.f,
                g.fixed, g.by_cam, what.c_str());
      }
    }
  }
}

void OnFinishCommandList(ID3D11DeviceContext* c, BOOL restore) {
  State* st = static_cast<State*>(g_states.Find(c));
  if (!st) return;
  if (g_watch.load(std::memory_order_relaxed) && st->label != kNoLabel && !st->cands.empty()) {
    std::lock_guard lock(g_watch_mutex);
    auto& tick = g_watched[st->label];
    for (const auto& [ref, info] : st->refs) {
      const Cand& head = st->cands[info.first];
      if (!head.tri) continue;
      int blocks = 0;
      for (int32_t i = info.first; i >= 0; i = st->cands[i].next) ++blocks;
      Group& g = tick[ref];
      g.r_t = head.r_t;
      g.r_hash = head.r_hash;
      ++g.lists;
      for (int32_t i = info.first; i >= 0; i = st->cands[i].next) {
        const Cand& cand = st->cands[i];
        g.fixed += cand.fixed;
        g.by_cam += cand.by_cam;
        Var* v = nullptr;
        for (Var& x : g.vars) {
          if (x.hash == cand.hash) v = &x;
        }
        if (!v) {
          g.vars.push_back({});
          v = &g.vars.back();
          v->hash = cand.hash;
          v->block = cand.block;
        }
        v->votes += cand.votes;
        v->why |= cand.why;
        v->cam += cand.cam, v->with_cam += cand.with_cam, v->fixed += cand.fixed, v->by_cam += cand.by_cam;
        ++v->lists;
        if (blocks == 1) ++v->alone;
        else if (cand.pos == 0) ++v->first;
        else ++v->later;
      }
    }
  }
  if (!st->unwritten.empty()) {
    const uint32_t now = g_epoch.load(std::memory_order_relaxed);
    std::lock_guard lock(g_unwritten_mutex);
    for (Unwritten& u : st->unwritten) {
      u.label = now;
      g_unwritten.push_back(u);
    }
  }
  st->unwritten.clear();
  if (st->wrote_n) std::fill(st->wrote.begin(), st->wrote.end(), uintptr_t{0});
  st->wrote_n = 0;
  st->list_draws = 0;
  st->label = kNoLabel;
  st->refs.clear();
  st->cands.clear();
  st->open = nullptr;
  st->open_data = nullptr;
  for (auto& r : st->written_r) r = nullptr;  // (a new list maps its buffers again)
  if (!restore) ResetBindings(st);
}

void OnClearState(ID3D11DeviceContext* c) {
  if (State* st = static_cast<State*>(g_states.Find(c))) ResetBindings(st);
}

void OnGamePresent() {
  const bool on = Settings().fix_stale_transforms;
  if (on != g_on.load(std::memory_order_relaxed)) {
    g_on.store(on, std::memory_order_relaxed);
    NR_INFO("Stale transform fix %s", on ? "on" : "off");
  }
  const bool watch = Settings().stale_transforms_log;
  if (watch != g_watch.load(std::memory_order_relaxed)) {
    g_watch.store(watch, std::memory_order_relaxed);
    NR_INFO("Stale transform watch %s", watch ? "on: every hologram triangle left behind is logged" : "off");
  }
  const uint32_t epoch = g_epoch.fetch_add(1, std::memory_order_acq_rel) + 1;
  AcquireSRWLockExclusive(&g_mates_lock);  // (groups of ticks gone)
  for (auto it = g_mates.begin(); it != g_mates.end();) {
    if (epoch - it->second.label > 2) it = g_mates.erase(it);
    else ++it;
  }
  ReleaseSRWLockExclusive(&g_mates_lock);
  WatchConstants(epoch);
  Watch(epoch);
  if (epoch % 600 != 0) return;
  {
    static uint64_t d0 = 0, n0 = 0;
    const uint64_t d = g_draws3d.load(std::memory_order_relaxed), n = g_no_own.load(std::memory_order_relaxed);
    if (d != d0) {
      NR_INFO("3D draws without constants of their own in their list: %llu of %llu in the last 600 ticks",
              static_cast<unsigned long long>(n - n0), static_cast<unsigned long long>(d - d0));
    }
    d0 = d, n0 = n;
    static uint64_t was[2][5];
    uint64_t now[2][5], delta[2][5], any = 0;
    for (int k = 0; k < 2; ++k) {
      now[k][0] = g_off[k].seen.load(std::memory_order_relaxed), now[k][1] = g_off[k].off.load(std::memory_order_relaxed);
      now[k][2] = g_off[k].kept.load(std::memory_order_relaxed), now[k][3] = g_off[k].behind.load(std::memory_order_relaxed);
      now[k][4] = g_off[k].others.load(std::memory_order_relaxed);
      for (int j = 0; j < 5; ++j) delta[k][j] = now[k][j] - was[k][j], was[k][j] = now[k][j];
      any += delta[k][1];
    }
    if (any) {
      NR_INFO("Draws off the camera's move, last 600 ticks: one-triangle %llu of %llu (kept the old block %llu, behind "
              "%llu, another draw's block %llu); other 3D draws %llu of %llu (kept %llu, behind %llu, another's %llu)",
              static_cast<unsigned long long>(delta[0][1]), static_cast<unsigned long long>(delta[0][0]),
              static_cast<unsigned long long>(delta[0][2]), static_cast<unsigned long long>(delta[0][3]),
              static_cast<unsigned long long>(delta[0][4]), static_cast<unsigned long long>(delta[1][1]),
              static_cast<unsigned long long>(delta[1][0]), static_cast<unsigned long long>(delta[1][2]),
              static_cast<unsigned long long>(delta[1][3]), static_cast<unsigned long long>(delta[1][4]));
    }
    g_off_lines.store(0, std::memory_order_relaxed);
  }
  static uint64_t last_checked = 0, last_replaced = 0;
  const uint64_t checked = g_checked.load(std::memory_order_relaxed);
  const uint64_t replaced = g_replaced.load(std::memory_order_relaxed);
  if (replaced != last_replaced) {
    NR_INFO("Stale transform fix: %llu of %llu 3D draws given their group's transform in the last 600 ticks",
            static_cast<unsigned long long>(replaced - last_replaced),
            static_cast<unsigned long long>(checked - last_checked));
  }
  last_checked = checked;
  last_replaced = replaced;
  size_t kept = 0;
  for (Shard& sh : g_shards) {  // records of draws not seen for 2 s go
    AcquireSRWLockExclusive(&sh.lock);
    for (auto it = sh.map.begin(); it != sh.map.end();) {
      bool dead = true;
      for (const Inst& i : it->second.places) dead = dead && (i.label == kNoLabel || epoch - i.label > 120);
      if (dead) it = sh.map.erase(it);
      else ++it;
    }
    kept += sh.map.size();
    ReleaseSRWLockExclusive(&sh.lock);
  }
  NR_DEBUG("Stale transform fix: %zu 3D draw records", kept);
}

bool ViewDirection(double out[3]) {
  float ring[kViewRing][3];
  AcquireSRWLockShared(&g_view_lock);
  const uint32_t n = g_view_filled;
  memcpy(ring, g_view_ring, sizeof(ring));
  ReleaseSRWLockShared(&g_view_lock);
  uint32_t best = 0, best_at = 0;
  for (uint32_t i = 0; i < n; ++i) {
    uint32_t same = 0;
    for (uint32_t j = 0; j < n; ++j) {
      same += std::fabs(ring[i][0] - ring[j][0]) + std::fabs(ring[i][1] - ring[j][1]) +
                  std::fabs(ring[i][2] - ring[j][2]) <= 3e-4f;
    }
    if (same > best) best = same, best_at = i;
  }
  if (best < 8) return false;
  const double x = ring[best_at][0], y = ring[best_at][1], z = ring[best_at][2], len = std::sqrt(x * x + y * y + z * z);
  out[0] = x / len, out[1] = y / len, out[2] = z / len;
  return true;
}

bool CameraMoving() {
  const uint32_t seen = g_cam_seen.load(std::memory_order_relaxed);
  return seen && g_epoch.load(std::memory_order_relaxed) + 1 - seen <= 2;
}

void OnUpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, const void* data) {
  State* st = r && data ? Get(c) : nullptr;
  if (st) NoteWrite(st, r);
  if (!st || !data || r != st->cb0 || !st->cb0) return;  // (the bound 3D constant buffer only: 208 bytes)
  int at = -1;
  for (int i = 0; i < kWritten; ++i) {
    if (st->written_r[i] == r) at = i;
  }
  if (at < 0) {
    at = st->next_written;
    st->next_written = (st->next_written + 1) % kWritten;
    st->written_r[at] = r;
  }
  memcpy(st->written[at].f, data, kBlockBytes);
}

Stats GetStats() {
  return {g_checked.load(std::memory_order_relaxed), g_replaced.load(std::memory_order_relaxed)};
}

}  // namespace nr::fix
