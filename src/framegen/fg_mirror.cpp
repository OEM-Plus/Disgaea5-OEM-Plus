// The twin stream: every call the game makes on one of its deferred contexts is made again on that context's twin,
// with the data it writes moved halfway back to the tick before: the transforms in vertex-shader constant buffers
// and the clip-space positions of CPU-built sprite quads. When the game finishes a list the twin finishes its own,
// which rides on the game's list (private data); the render thread's runs of the tick pick the twins of the lists
// recorded this tick for the in-between frame.
//
// Pairing with the tick before: each 3D draw is keyed by what it draws (vertex shader, buffers, ranges); among the
// tick before's draws with that key the nearest transform is its pair. A transform that moved more than kJump (a
// camera cut, an object put somewhere else) is not interpolated.
//
// Sprites are keyed by what they show (texture and the exact texture coordinates: a glyph, an animation frame), not
// by their vertex buffer: the game hands its small sprite buffers out from a pool, so one buffer holds another glyph
// each tick (pairing by buffer put the "e" of "selection" halfway to the "e" of "Make"). They pair the way Under
// Night's 2D pairs (uni2mod d3dhook.cpp Fg2DCall / Fg2DEndFrame), in a nominal 1280x720 screen's pixels: among the
// tick before's sprites of the same image, one pairs only if this sprite is where it was (kStill) or where its own
// movement leads; the one at the same place in the draw order first (identical rows of a list starting to scroll,
// identical bars: the nearest would be the neighbour's); a sprite that rested kRested ticks and then moves is a step
// (a cursor going to the next row) and is shown where the game puts it. A sprite with no pair gets a guess at the
// tick's end (the one of the tick before left over at the same place in the order, or the nearest), so it is in
// between from its second moving tick on. Disgaea's own addition: a sprite with no pair that is not a step (an
// animation frame changed, a row scrolled in) moves half the way the nearest paired sprite on screen moved.
// Every group of one image is searched, however large: Under Night paired a group of over 256 by draw order only (one
// stream: the order held), but Disgaea records its lists on many threads and deals one image's sprites out to them in
// another order each tick (the 271 squares of a special's range grid in nine lists), so the place in the order of one
// list is no place in the tick's order (each square was paired with another, the grid drawn as a block of squares
// halfway between their neighbours: the user's capture of 2026-12-17 10:00). A sprite farther than kMaxJump on either
// axis is passed over before the fit is worked out, so a field of particles costs little.
// Shape is paired as place is: among several records of its image a sprite takes the one of its size and turn (the
// way its first corner lies from its centre), one whose corner is kMaxJump off is another sprite, and the place in
// the order never beats a record nearer in shape (copies of one picture around one point, each turned and sized its
// own way and dealt out to two lists: see Fits and FindPrevSprite).

#include <algorithm>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <mutex>
#include <string>
#include <unordered_map>
#include <vector>

#include "core/log.h"
#include "core/ptr_table.h"
#include "framegen/fg_internal.h"
#include "render/d3d11_hooks.h"
#include "render/movie_play.h"

namespace nr::fg {

Global g;
std::atomic<bool> g_live{false};
std::atomic<uint32_t> g_epoch{0};  // raised whenever g_live changes (fg_pacing.cpp)

namespace {

using render::ModScope;

// {6A3F2C1E-9B47-4E85-A0D2-71C5E8B39F04}: the twin list, on the game's command list.
constexpr GUID kTwinListGuid = {0x6a3f2c1e, 0x9b47, 0x4e85, {0xa0, 0xd2, 0x71, 0xc5, 0xe8, 0xb3, 0x9f, 0x04}};
// {2C9D4F61-7B3A-4E52-9F18-6D0A3B5C7E21}: on the game's deferred context; lets its twin go with it.
constexpr GUID kWatchGuid = {0x2c9d4f61, 0x7b3a, 0x4e52, {0x9f, 0x18, 0x6d, 0x0a, 0x3b, 0x5c, 0x7e, 0x21}};

constexpr float kJump = 0.3f;          // relative change of a transform beyond which it is not interpolated
// Sprite pairing (see the top), in a nominal 1280x720 screen's pixels; Under Night's values.
constexpr float kPxX = 640.f, kPxY = 360.f;  // clip x/w, y/w -> those pixels
constexpr float kMaxJump = 64.f;     // further than this from the tick before: another sprite
constexpr float kStill = 2.f;        // this near where it was: the same sprite
constexpr float kGuessSlack = 4.f;   // off where its movement leads by at most this (or 1.5x the movement): the same
constexpr float kRestMove = 0.25f;   // moved less than this: resting
constexpr uint8_t kRested = 4;       // ticks at rest after which a move is a step
constexpr float kOrderSlack = 0.5f;  // the one at the same place in the draw order wins if this near as the best
constexpr float kNeighbour = 64.f;   // how near a paired sprite must be to lend its movement to one with no pair
constexpr uint32_t kRecent = 16;     // placed sprites of a list remembered for that
constexpr uint32_t kMaxGap3D = 16;   // the same for a 3D draw (placed by the time its record is old: see Weight)
constexpr uint32_t kMaxGap = 4;      // a draw last recorded more ticks ago than this (F9 off and on) is not interpolated
constexpr uint32_t kNoSeq = 0xFFFFFFFFu;
constexpr uint32_t kMaxAge = 600;      // ticks a draw's data is kept while it is not recorded again
constexpr uint32_t kMaxFloats = 256;   // transform floats per draw (more: not interpolated)
constexpr UINT kMaxSpriteBytes = 4096;
constexpr uint32_t kMaxVerts = kMaxSpriteBytes / 16;  // vertices of a sprite: all its buffer can hold (an icon such as
                                                      // the guides' vortex is one draw of many triangles)
constexpr UINT kMaxCbBytes = 65536;
constexpr UINT kMaxMapBytes = 1u << 20;
constexpr uint32_t kMaxCandidates = 512;

struct Counters {
  std::atomic<uint32_t> lists{0}, twins{0}, abandoned{0}, draws{0}, lerped{0}, sprites{0}, sprites_lerped{0},
      unpaired{0}, shifted{0}, steps{0}, draws_new{0}, jumps{0}, gap2{0}, gap3{0}, lists_same{0}, lists_next{0},
      lists_later{0}, repaired{0}, span1{0}, span2{0}, span_other{0}, late{0}, late_settled{0}, late_paired{0};
};
Counters g_count;
std::atomic<const char*> g_last_abandon{""};

uint64_t Mix(uint64_t h, uint64_t v) {
  h = (h ^ v) * 0x9E3779B97F4A7C15ull;
  return h ^ (h >> 29);
}
uint64_t Ptr(const void* p) { return reinterpret_cast<uintptr_t>(p); }

// ---- the tick before ---------------------------------------------------------------------------------------------
// A sprite's place (centre, pixels), its movement per tick (from its pair in the tick before; while resting the last
// one; with no pair the guess made at the tick's end), ticks at rest, whether it had a pair, and how many of its image
// the tick before had. (A tick in which the game ran its lists again without recording them keeps the tick before's
// sprites on screen: the movement since then is the movement per tick times the ticks since they were recorded.)
struct SpriteState {
  float cx = 0, cy = 0, mx = 0, my = 0;
  float hw = 0, hh = 0;  // half width and height (pixels)
  float ox = 0, oy = 0;  // its first corner from its centre (pixels): with the size, how it is turned
  uint32_t grp_before = 0;
  uint8_t rest = 0;
  bool hist = false;
};
struct Rec {
  uint64_t key;
  uint64_t tag;
  uint32_t tick;
  uint32_t first;  // into History::floats
  uint32_t n;
  uint32_t seq;    // sprites recorded in the tick: their order, context by context (else kNoSeq)
  SpriteState s;
};
struct History {
  std::unordered_map<uint64_t, std::pair<uint32_t, uint32_t>> index;  // key -> first record, count
  std::vector<Rec> recs;
  std::vector<float> floats;
  std::vector<uint32_t> by_seq;  // seq -> record
  std::unordered_map<uint64_t, std::vector<uint32_t>> by_tag;  // the tick's sprites by texture
  // Paired this tick: 1, 2 once the sprite's movement since is in moved (atomic_ref: lists are recorded on several
  // threads).
  mutable std::vector<uint8_t> used;
  mutable std::vector<float> moved;  // x, y per record
};
bool Used(const History& h, uint32_t i) {
  return std::atomic_ref<uint8_t>(h.used[i]).load(std::memory_order_relaxed) != 0;
}
bool Claim(const History& h, uint32_t i) {
  uint8_t free = 0;
  return std::atomic_ref<uint8_t>(h.used[i]).compare_exchange_strong(free, 1, std::memory_order_relaxed);
}
void Publish(const History& h, uint32_t i, float dx, float dy) {
  h.moved[2 * i] = dx;
  h.moved[2 * i + 1] = dy;
  std::atomic_ref<uint8_t>(h.used[i]).store(2, std::memory_order_release);
}
bool Published(const History& h, uint32_t i, float* dx, float* dy) {
  if (std::atomic_ref<uint8_t>(h.used[i]).load(std::memory_order_acquire) != 2) return false;
  *dx = h.moved[2 * i];
  *dy = h.moved[2 * i + 1];
  return true;
}
std::atomic<uint32_t> g_hist_tick{0};  // the newest tick in the history (EndTickHistory)
// Ticks that recorded something, counted (a tick that recorded nothing, such as one that ran the old lists again, put
// nothing on the screen that moved): the history's count, and the count each recent tick's records were filed at.
std::atomic<uint32_t> g_hist_gen{0};
std::atomic<uint32_t> g_gen_of_tick[64];
SRWLOCK g_hist_lock = SRWLOCK_INIT;  // workers read g_hist shared; the render thread swaps it exclusively
History* g_hist = new History;
History* g_spare = new History;

// The tick before's record of `key` (and `tag`) nearest to `cur`; false if none. `prev` gets its floats, `tick` the
// tick it was recorded in.
bool FindPrev(uint64_t key, uint64_t tag, const float* cur, uint32_t n, float* prev, uint32_t* tick) {
  AcquireSRWLockShared(&g_hist_lock);
  const History& h = *g_hist;
  bool found = false;
  if (auto it = h.index.find(key); it != h.index.end()) {
    const uint32_t first = it->second.first;
    const uint32_t count = std::min(it->second.second, kMaxCandidates);
    float best = INFINITY;
    uint32_t best_at = 0, best_tick = 0;
    for (uint32_t i = first; i < first + count; ++i) {
      const Rec& r = h.recs[i];
      if (r.n != n || r.tag != tag) continue;
      const float* f = h.floats.data() + r.first;
      float d = 0;
      for (uint32_t j = 0; j < n; ++j) {
        const float e = f[j] - cur[j];
        d += e * e;
      }
      if (d < best) {
        best = d;
        best_at = r.first;
        best_tick = r.tick;
        found = true;
        if (d == 0) break;
      }
    }
    if (found) {
      memcpy(prev, h.floats.data() + best_at, n * sizeof(float));
      *tick = best_tick;
    }
  }
  ReleaseSRWLockShared(&g_hist_lock);
  return found;
}


// ---- the twin list on the game's list --------------------------------------------------------------------------
struct TwinList final : IUnknown {
  std::atomic<ULONG> ref{1};
  ID3D11CommandList* twin;  // owned
  uint32_t first_run = 0;   // the tick the immediate context first ran the game's list (render thread only)
  const void* owner = nullptr;  // the twin that recorded it, its list number and the tick it was finished in
  uint32_t no = 0, made = 0;
  uint32_t hist0 = UINT32_MAX;  // the history's newest tick when its first draw was recorded
  explicit TwinList(ID3D11CommandList* t) : twin(t) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (riid == __uuidof(IUnknown)) {
      *out = this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref;
    if (r == 0) {
      twin->Release();
      delete this;
    }
    return r;
  }
};

// ---- data the game wrote, not yet written to the twin -------------------------------------------------------------
struct Pending {
  ID3D11Resource* r = nullptr;  // held until written
  UINT sub = 0;
  D3D11_MAP type = D3D11_MAP_WRITE_DISCARD;
  bool update = false;  // written by UpdateSubresource (else by Map)
  bool open = false;    // mapped by the game, not unmapped yet
  bool cb = false;      // a constant buffer: its transforms are interpolated at the draw
  void* game_ptr = nullptr;
  UINT size = 0;
  std::vector<uint8_t> data;
};

// A constant buffer written in the list being recorded: the game's data and what the twin holds now. Every draw
// that uses it pairs its own transforms (a write is shared by the parts of an object, and the order they are drawn
// in changes as transparent ones are sorted again; a clear or copy may come between the write and the draws).
struct WrittenCb {
  ID3D11Resource* r = nullptr;  // held while listed
  UINT sub = 0, size = 0;
  D3D11_MAP type = D3D11_MAP_WRITE_DISCARD;
  bool update = false;
  uint32_t lerped_at = 0;  // the draw (Twin::draw_no) that last paired it
  std::vector<uint8_t> game, twin;
};

struct LocalRec {
  uint64_t key, tag;
  uint32_t first, n;
  uint32_t seq;  // sprites: kSprite while recorded, their order in the tick once merged; else kNoSeq
  SpriteState s;
};
constexpr uint32_t kSprite = 0;

struct DrawInfo {
  UINT count, instances, start;
  INT base;
  bool indexed = false;  // count and start are of indices (base: the vertex index 0 is)
};

}  // namespace

struct Twin {
  uint32_t list_no = 0;                  // lists begun on this context (the dump's draw log)
  uint32_t list_hist0 = UINT32_MAX;      // the history's newest tick at this list's first draw
  struct DrawNote {                      // what the draw being recorded got (the dump's draw log)
    const char* what;
    uint32_t gap;
    uint64_t key;
    float x, y, px, py;
  } note{};
  ID3D11DeviceContext* game = nullptr;  // weak: lives as long as the game
  ID3D11DeviceContext* ctx = nullptr;   // owned
  ID3D11DeviceContext1* ctx1 = nullptr; // the same (owned reference), if the device has it
  bool following = false;  // repeating the list being recorded since its start
  bool whole = true;       // nothing given up in this list
  bool dirty = false;      // the twin recorded calls since its last FinishCommandList
  bool fresh_default = true;  // the twin's state is the default (just finished with restore = FALSE)
  uint32_t epoch = 0;
  ID3D11CommandList* finished = nullptr;  // between Before/AfterFinish
  // State the draw needs.
  ID3D11VertexShader* vs = nullptr;
  const ShaderInfo* vs_info = nullptr;
  ID3D11InputLayout* layout = nullptr;
  const LayoutInfo* layout_info = nullptr;
  ID3D11Buffer* vb[2] = {};
  UINT stride[2] = {}, offset[2] = {};
  ID3D11Buffer* ib = nullptr;
  UINT ib_offset = 0;
  ID3D11Buffer* vs_cb[kMaxCbSlots] = {};
  ID3D11ShaderResourceView* ps_srv0 = nullptr;
  struct Moved {
    float x, y, dx, dy;  // a sprite's centre and its movement since the tick before (pixels)
    float hw, hh;        // its half width and height (pixels)
    float mx, my;        // its movement per tick
    uint64_t tag;        // its texture
    bool late;           // placed by a stand-in movement, settled at the Present (QueueLate)
  } recent[kRecent];
  uint32_t recent_n = 0;      // sprites placed by a movement in this list: paired, or moved with their figure
  uint32_t sprite_index = 0;  // sprites drawn here in this list
  std::unordered_map<uint64_t, uint32_t> ranks;  // sprites of each image drawn here in this list
  std::vector<Pending> pending;
  size_t n_pending = 0;
  std::vector<WrittenCb> written;  // (n_written in use)
  size_t n_written = 0;
  uint32_t draw_no = 0;  // draws flushed in this list
  struct LateCopy {
    bool pending = false;
    UINT dst = 0, src = 0, len = 0;  // the sprite's vertices in its buffer; its patch (SettleLate)
  } late;
  struct Late3DBind {
    bool pending = false;
    int slot = 0;
    UINT first = 0, num = 0;  // the draw's constants in the ring of 3D parts (QueueLate3D)
  } late3d;
  // This tick's records (taken by the render thread at the tick's end).
  SRWLOCK lock = SRWLOCK_INIT;
  std::vector<LocalRec> recs;
  std::vector<float> floats;
  std::vector<uint8_t> out;  // the data written to the twin
  std::vector<float> sprite_cur, sprite_prev;  // a sprite's vertices now and in the tick before (kMaxVerts * 6)
};

namespace {

// One twin per game deferred context (Disgaea 5 makes about 200), made with the context and looked up on every call
// through a lock-free table. A twin goes when its game context does and is reused for the next; the Twin itself is
// never freed (the render thread reads every twin's records at the tick's end).
constexpr size_t kMaxTwins = 2048;
std::mutex g_twins_mutex;
PtrTable<4096> g_twin_of;  // game context -> Twin
Twin* g_twins[kMaxTwins] = {};
std::atomic<size_t> g_twin_count{0};
std::vector<Twin*> g_free_twins;  // (under g_twins_mutex)
uint32_t g_twins_made = 0;       // (under g_twins_mutex)

Twin* Find(ID3D11DeviceContext* c) { return static_cast<Twin*>(g_twin_of.Find(c)); }

void ResetState(Twin* t) {
  t->vs = nullptr;
  t->vs_info = nullptr;
  t->layout = nullptr;
  t->layout_info = nullptr;
  for (int i = 0; i < 2; ++i) {
    t->vb[i] = nullptr;
    t->stride[i] = t->offset[i] = 0;
  }
  t->ib = nullptr;
  t->ib_offset = 0;
  for (auto& b : t->vs_cb) b = nullptr;
  t->ps_srv0 = nullptr;
}
void ForgetWritten(Twin* t) {
  for (size_t i = 0; i < t->n_written; ++i) {
    if (t->written[i].r) t->written[i].r->Release();
    t->written[i].r = nullptr;
  }
  t->n_written = 0;
  t->draw_no = 0;
}

void NewList(Twin* t) {
  ForgetWritten(t);
  ++t->list_no;
  t->list_hist0 = UINT32_MAX;
  t->recent_n = 0;
  t->sprite_index = 0;
  t->ranks.clear();
}

void Record(Twin* t, uint64_t key, uint64_t tag, const float* cur, uint32_t n, const SpriteState* sprite = nullptr) {
  AcquireSRWLockExclusive(&t->lock);
  t->recs.push_back({key, tag, static_cast<uint32_t>(t->floats.size()), n, sprite ? kSprite : kNoSeq,
                     sprite ? *sprite : SpriteState{}});
  t->floats.insert(t->floats.end(), cur, cur + n);
  ReleaseSRWLockExclusive(&t->lock);
}

Pending* FindPending(Twin* t, ID3D11Resource* r, UINT sub) {
  for (size_t i = 0; i < t->n_pending; ++i) {
    if (t->pending[i].r == r && t->pending[i].sub == sub) return &t->pending[i];
  }
  return nullptr;
}

Pending* NewPending(Twin* t, ID3D11Resource* r, UINT sub) {
  if (t->n_pending == t->pending.size()) t->pending.emplace_back();
  Pending* p = &t->pending[t->n_pending++];
  p->r = r;
  r->AddRef();
  p->sub = sub;
  p->open = false;
  return p;
}

// ---- the draw log (with a 120 FPS dump; the sprite log's window) ----------------------------------------------
struct DrawLogRow {
  const void* twin;
  uint32_t list_no, tick, hist, gap;
  uint64_t vs, key;
  const char* what;
  float x, y, px, py;  // the object's origin on screen (1280x720) now and in the record it was paired with
};
struct ListLogRow {
  const void* twin;
  uint32_t no, made, run, hist0;
};
std::atomic<bool> g_dlog_on{false};
std::mutex g_dlog_mutex;
std::vector<DrawLogRow> g_dlog;
std::vector<ListLogRow> g_llog;

// Where a draw's transforms put its origin (1280x720): the game's two layouts, one matrix to the screen (mat0, its
// own divide: x / row 3) or a world and a view-projection matrix; false for anything else.
bool Origin(const ShaderInfo* si, int slot, const float* f, float* x, float* y) {
  float cx, cy, cw;
  if (si->range_count[slot] == 1 && si->ranges[slot][0].floats == 16) {
    cx = f[3];
    cy = f[7];
    cw = f[15];
  } else if (si->range_count[slot] == 2 && si->ranges[slot][0].floats == 16 && si->ranges[slot][1].floats == 16) {
    const float w[4] = {f[3], f[7], f[11], f[15]};
    cx = f[16] * w[0] + f[17] * w[1] + f[18] * w[2] + f[19] * w[3];
    cy = f[20] * w[0] + f[21] * w[1] + f[22] * w[2] + f[23] * w[3];
    cw = f[28] * w[0] + f[29] * w[1] + f[30] * w[2] + f[31] * w[3];
  } else {
    return false;
  }
  if (std::fabs(cw) < 1e-6f) return false;
  *x = (cx / cw + 1.0f) * 640.0f;
  *y = (1.0f - cy / cw) * 360.0f;
  return true;
}

// Notes what the draw being recorded got (logged by DrawCall).
// ---- 3D parts placed at the Present, by the camera -----------------------------------------------------------------
// A 3D part drawn only on some ticks (the lounge's hologram screens: pieces of them flicker in and out; the flames
// under the cauldron, a different mesh each tick) has no record from the tick before: one several ticks old puts it
// where its average speed since then leads (see LerpConstants), and none at all where the game put it, half a tick
// ahead of everything around it. While the camera keeps still or keeps its speed that is near enough; in a jump it
// is not (the camera follows the jump: it starts at full speed, turns at the top and stops on landing), and the
// pieces broke away from the screen they belong to. So such a part goes to the Present, as the figure pieces do
// (SettleLate): by then every list of the tick is recorded, and the 3D draws paired with their record of the tick
// before (16-float transforms, clip = M v with M[i][j] = f[4i + j] as Disgaea 5's shaders take them) show how the
// view changed in this tick: for anything still in the world M = PV W, so A_prev A_cur^-1 = PV_prev PV_cur^-1 for any
// still object A, the same for all of them (most of a scene is still: the one most of them agree on is taken). A
// part is placed by it when it is still in the world: no record (it appears; a moving one is no worse off than where
// the game put it), or a record that this camera's ticks since lead to. A part drawn with the very transform of one
// paired this tick moves as that one did, whatever it is. A transform with no perspective (w independent of the
// vertex: the menus) is left as it is. (Disgaea 5 draws its characters as sprites; its 3D is the scene.)
constexpr uint32_t kCamRefs = 256, kCamRings = 4, kCamHist = 16;
constexpr double kCamAgree = 2e-3;  // transforms that differ by less than this (relative) are the same
struct CamRef {
  float cur[16], prev[16];
};
struct CamRing {
  std::atomic<uint32_t> tick{UINT32_MAX};
  std::atomic<uint32_t> n{0};
  std::atomic<bool> ok[kCamRefs];
  CamRef ref[kCamRefs];
};
CamRing g_cam[kCamRings];
struct CamDelta {
  uint32_t tick = UINT32_MAX;
  bool ok = false;
  double d[16];
};
CamDelta g_cam_hist[kCamHist];  // (the render thread's: SettleLate)

// w depends on where the vertex is (a projection with perspective: the scene).
bool InWorld(const float* m) {
  const float s = std::fabs(m[0]) + std::fabs(m[5]) + std::fabs(m[10]) + std::fabs(m[15]);
  return std::fabs(m[12]) + std::fabs(m[13]) + std::fabs(m[14]) > 1e-4f * s;
}

// A 3D draw paired with its record of the tick before (`tick`: its list's): a measure of the camera's change.
void NoteCamera(uint32_t tick, const float* cur, const float* prev) {
  if (!InWorld(cur)) return;
  CamRing& c = g_cam[tick % kCamRings];
  if (c.tick.load(std::memory_order_acquire) != tick) return;
  const uint32_t have = std::min(c.n.load(std::memory_order_relaxed), kCamRefs);
  for (uint32_t i = 0; i < have; ++i) {  // (once per transform: an object of many parts counts once)
    if (c.ok[i].load(std::memory_order_acquire) && memcmp(c.ref[i].cur, cur, sizeof(c.ref[i].cur)) == 0) return;
  }
  const uint32_t i = c.n.fetch_add(1, std::memory_order_relaxed);
  if (i >= kCamRefs) return;
  memcpy(c.ref[i].cur, cur, sizeof(c.ref[i].cur));
  memcpy(c.ref[i].prev, prev, sizeof(c.ref[i].prev));
  c.ok[i].store(true, std::memory_order_release);
}

bool Invert4(const double* m, double* o) {
  double inv[16];
  inv[0] = m[5] * m[10] * m[15] - m[5] * m[11] * m[14] - m[9] * m[6] * m[15] + m[9] * m[7] * m[14] +
           m[13] * m[6] * m[11] - m[13] * m[7] * m[10];
  inv[4] = -m[4] * m[10] * m[15] + m[4] * m[11] * m[14] + m[8] * m[6] * m[15] - m[8] * m[7] * m[14] -
           m[12] * m[6] * m[11] + m[12] * m[7] * m[10];
  inv[8] = m[4] * m[9] * m[15] - m[4] * m[11] * m[13] - m[8] * m[5] * m[15] + m[8] * m[7] * m[13] +
           m[12] * m[5] * m[11] - m[12] * m[7] * m[9];
  inv[12] = -m[4] * m[9] * m[14] + m[4] * m[10] * m[13] + m[8] * m[5] * m[14] - m[8] * m[6] * m[13] -
            m[12] * m[5] * m[10] + m[12] * m[6] * m[9];
  inv[1] = -m[1] * m[10] * m[15] + m[1] * m[11] * m[14] + m[9] * m[2] * m[15] - m[9] * m[3] * m[14] -
           m[13] * m[2] * m[11] + m[13] * m[3] * m[10];
  inv[5] = m[0] * m[10] * m[15] - m[0] * m[11] * m[14] - m[8] * m[2] * m[15] + m[8] * m[3] * m[14] +
           m[12] * m[2] * m[11] - m[12] * m[3] * m[10];
  inv[9] = -m[0] * m[9] * m[15] + m[0] * m[11] * m[13] + m[8] * m[1] * m[15] - m[8] * m[3] * m[13] -
           m[12] * m[1] * m[11] + m[12] * m[3] * m[9];
  inv[13] = m[0] * m[9] * m[14] - m[0] * m[10] * m[13] - m[8] * m[1] * m[14] + m[8] * m[2] * m[13] +
            m[12] * m[1] * m[10] - m[12] * m[2] * m[9];
  inv[2] = m[1] * m[6] * m[15] - m[1] * m[7] * m[14] - m[5] * m[2] * m[15] + m[5] * m[3] * m[14] +
           m[13] * m[2] * m[7] - m[13] * m[3] * m[6];
  inv[6] = -m[0] * m[6] * m[15] + m[0] * m[7] * m[14] + m[4] * m[2] * m[15] - m[4] * m[3] * m[14] -
           m[12] * m[2] * m[7] + m[12] * m[3] * m[6];
  inv[10] = m[0] * m[5] * m[15] - m[0] * m[7] * m[13] - m[4] * m[1] * m[15] + m[4] * m[3] * m[13] +
            m[12] * m[1] * m[7] - m[12] * m[3] * m[5];
  inv[14] = -m[0] * m[5] * m[14] + m[0] * m[6] * m[13] + m[4] * m[1] * m[14] - m[4] * m[2] * m[13] -
            m[12] * m[1] * m[6] + m[12] * m[2] * m[5];
  inv[3] = -m[1] * m[6] * m[11] + m[1] * m[7] * m[10] + m[5] * m[2] * m[11] - m[5] * m[3] * m[10] -
           m[9] * m[2] * m[7] + m[9] * m[3] * m[6];
  inv[7] = m[0] * m[6] * m[11] - m[0] * m[7] * m[10] - m[4] * m[2] * m[11] + m[4] * m[3] * m[10] +
           m[8] * m[2] * m[7] - m[8] * m[3] * m[6];
  inv[11] = -m[0] * m[5] * m[11] + m[0] * m[7] * m[9] + m[4] * m[1] * m[11] - m[4] * m[3] * m[9] -
            m[8] * m[1] * m[7] + m[8] * m[3] * m[5];
  inv[15] = m[0] * m[5] * m[10] - m[0] * m[6] * m[9] - m[4] * m[1] * m[10] + m[4] * m[2] * m[9] +
            m[8] * m[1] * m[6] - m[8] * m[2] * m[5];
  const double det = m[0] * inv[0] + m[1] * inv[4] + m[2] * inv[8] + m[3] * inv[12];
  if (!(std::fabs(det) > 1e-30)) return false;
  for (int i = 0; i < 16; ++i) o[i] = inv[i] / det;
  return true;
}
template <class A, class B>
void Mul4(const A* a, const B* b, double* o) {  // o = a b
  for (int i = 0; i < 4; ++i) {
    for (int j = 0; j < 4; ++j) {
      double v = 0;
      for (int k = 0; k < 4; ++k) v += double(a[i * 4 + k]) * double(b[k * 4 + j]);
      o[i * 4 + j] = v;
    }
  }
}
template <class A, class B>
bool Near4(const A* a, const B* b) {  // the same transform (relative to b's size)
  double e = 0, m = 0;
  for (int j = 0; j < 16; ++j) {
    e += (double(a[j]) - double(b[j])) * (double(a[j]) - double(b[j]));
    m += double(b[j]) * double(b[j]);
  }
  return e <= kCamAgree * kCamAgree * m;
}

// The camera's change in `tick` (A_prev A_cur^-1 of the still objects): the one most transforms paired in it agree on.
bool CameraDelta(uint32_t tick, double* d) {
  CamRing& c = g_cam[tick % kCamRings];
  if (c.tick.load(std::memory_order_acquire) != tick) return false;
  static uint32_t idx[kCamRefs];
  uint32_t n = 0;
  const uint32_t have = std::min(c.n.load(std::memory_order_acquire), kCamRefs);
  for (uint32_t i = 0; i < have; ++i) {
    if (c.ok[i].load(std::memory_order_acquire)) idx[n++] = i;
  }
  if (n < 2) return false;
  uint32_t best = 0;
  const uint32_t tries = std::min<uint32_t>(n, 16);
  for (uint32_t k = 0; k < tries && best * 2 <= n; ++k) {
    const CamRef& a = c.ref[idx[k * n / tries]];
    double cur[16], inv[16], cand[16];
    for (int j = 0; j < 16; ++j) cur[j] = a.cur[j];
    if (!Invert4(cur, inv)) continue;
    Mul4(a.prev, inv, cand);
    uint32_t agree = 0;
    for (uint32_t i = 0; i < n; ++i) {
      double p[16];
      Mul4(cand, c.ref[idx[i]].cur, p);
      agree += Near4(p, c.ref[idx[i]].prev);
    }
    if (agree > best) {
      best = agree;
      memcpy(d, cand, sizeof(cand));
    }
  }
  return best >= 2 && best * 3 >= n;
}

// The camera's change in `tick` as found at its Present (identity for a tick that recorded nothing: the game ran
// the lists of the tick before again, nothing moved).
const double* CameraOf(uint32_t tick) {
  static const double kSame[16] = {1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1, 0, 0, 0, 0, 1};
  const CamDelta& h = g_cam_hist[tick % kCamHist];
  if (h.tick == tick && h.ok) return h.d;
  if (g_gen_of_tick[tick % 64].load(std::memory_order_relaxed) ==
      g_gen_of_tick[(tick - 1) % 64].load(std::memory_order_relaxed))
    return kSame;
  return nullptr;
}

// The parts: their whole constant buffers (as the twin would have them) go into a ring of 256-byte slots that the
// twin binds in place of the game's buffer for that draw (VSSetConstantBuffers1), written at the Present.
constexpr uint32_t kLate3DRings = 4, kLate3DSlot = 256, kLate3DMaxRingBytes = 64 * 1024, kLate3DMats = 2;
struct Late3DFix {
  uint32_t off;             // in its ring
  uint32_t mats;            // its 16-float transforms
  uint16_t at[kLate3DMats];  // where they are in its buffer
  float cur[kLate3DMats][16], prev[kLate3DMats][16];
  bool has_prev;
  uint32_t prev_tick;
};
struct Late3DRing {
  uint32_t tick = UINT32_MAX, n = 0, bytes = 0;
  bool settled = false;
  Late3DFix fix[kLate3DMaxRingBytes / kLate3DSlot];
  uint8_t data[kLate3DMaxRingBytes];
};
Late3DRing g_late3d[kLate3DRings];
std::mutex g_late3d_mutex;
ID3D11Buffer* g_late3d_buf = nullptr;  // (kept)
uint32_t g_late3d_ring_bytes = 0;      // 0: not made yet; UINT32_MAX: the device cannot
std::atomic<uint32_t> g_late3d_count{0}, g_late3d_placed{0}, g_late3d_moving{0};

// Queues the draw's part (`bytes`: its buffer as the twin has it, `size` bytes; `cur`: the floats of its transforms,
// `prev` those of its record if it has one, of `prev_tick`): the draw takes it from the ring (Twin::late3d).
void QueueLate3D(Twin* t, int slot, const uint8_t* bytes, UINT size, const float* cur, const float* prev,
                 uint32_t prev_tick) {
  if (!t->ctx1 || size > 4 * kLate3DSlot) return;
  const ShaderInfo* si = t->vs_info;
  Late3DFix f{};
  uint32_t k = 0;
  bool world = false;
  for (int i = 0; i < si->range_count[slot]; ++i) {
    const MatrixRange& r = si->ranges[slot][i];
    if (r.floats == 16 && f.mats < kLate3DMats) {
      f.at[f.mats] = r.offset;
      memcpy(f.cur[f.mats], cur + k, sizeof(f.cur[0]));
      if (prev) memcpy(f.prev[f.mats], prev + k, sizeof(f.prev[0]));
      world |= InWorld(cur + k);
      ++f.mats;
    }
    k += r.floats;
  }
  if (!f.mats || !world) return;
  f.has_prev = prev != nullptr;
  f.prev_tick = prev_tick;
  const uint32_t tick = t->list_hist0 + 1;  // (the tick whose Present runs this list: see QueueLate)
  const uint32_t len = (size + kLate3DSlot - 1) / kLate3DSlot * kLate3DSlot;
  const std::lock_guard<std::mutex> lock(g_late3d_mutex);
  if (!g_late3d_ring_bytes) {
    g_late3d_ring_bytes = UINT32_MAX;
    ID3D11Device* dev = nullptr;
    t->ctx->GetDevice(&dev);
    if (!dev) return;
    const ModScope mod;
    D3D11_FEATURE_DATA_D3D11_OPTIONS o{};
    if (SUCCEEDED(dev->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS, &o, sizeof(o))) &&
        o.ConstantBufferOffsetting && o.ConstantBufferPartialUpdate) {
      for (const uint32_t ring : {kLate3DMaxRingBytes, kLate3DMaxRingBytes / 4}) {  // (a bigger buffer than 64 KB:
        D3D11_BUFFER_DESC bd{kLate3DRings * ring, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
        if (SUCCEEDED(dev->CreateBuffer(&bd, nullptr, &g_late3d_buf))) {  //  a device may not take one)
          g_late3d_ring_bytes = ring;
          break;
        }
        g_late3d_buf = nullptr;
      }
    }
    dev->Release();
    nr::log::Write(nr::log::Level::Info, "framegen: 3D parts placed at the Present: %s",
                  g_late3d_buf ? "on" : "off (the device cannot bind part of a constant buffer)");
  }
  if (!g_late3d_buf) return;
  Late3DRing& r = g_late3d[tick % kLate3DRings];
  if (r.tick != tick) {
    r.tick = tick;
    r.n = r.bytes = 0;
    r.settled = false;
  }
  if (r.settled || r.bytes + len > g_late3d_ring_bytes) return;  // (settled: recorded too late)
  f.off = r.bytes;
  r.fix[r.n++] = f;
  memcpy(r.data + r.bytes, bytes, size);
  t->late3d = {true, slot, ((tick % kLate3DRings) * g_late3d_ring_bytes + r.bytes) / 16, len / 16};
  r.bytes += len;
  g_late3d_count.fetch_add(1, std::memory_order_relaxed);
}

// At the Present of `tick` (SettleLate): the camera's change in it, and the queued parts placed by it.
void Settle3D(uint32_t tick) {
  double d[16];
  const bool cam = CameraDelta(tick, d);
  CamDelta& ch = g_cam_hist[tick % kCamHist];
  ch.tick = tick;
  ch.ok = cam;
  if (cam) memcpy(ch.d, d, sizeof(d));
  const std::lock_guard<std::mutex> lock(g_late3d_mutex);
  Late3DRing& r = g_late3d[tick % kLate3DRings];
  if (r.tick != tick || r.settled) return;
  r.settled = true;
  if (!r.n || !g_late3d_buf || !g.imm) return;
  const CamRing& c = g_cam[tick % kCamRings];
  const uint32_t have =
      c.tick.load(std::memory_order_acquire) == tick ? std::min(c.n.load(std::memory_order_acquire), kCamRefs) : 0;
  for (uint32_t i = 0; i < r.n; ++i) {
    const Late3DFix& f = r.fix[i];
    for (uint32_t m = 0; m < f.mats; ++m) {
      const float* cur = f.cur[m];
      double est[16];
      bool have_est = false;
      for (uint32_t j = 0; j < have && !have_est; ++j) {  // the very transform of a part paired in this tick
        if (!c.ok[j].load(std::memory_order_acquire) || memcmp(c.ref[j].cur, cur, sizeof(c.ref[j].cur)) != 0) continue;
        for (int e = 0; e < 16; ++e) est[e] = c.ref[j].prev[e];
        have_est = true;
      }
      if (!have_est && cam && InWorld(cur)) {
        bool still = !f.has_prev;
        if (f.has_prev && tick - f.prev_tick <= kCamHist) {  // still in the world since its record?
          double chain[16], next[16];
          for (int e = 0; e < 16; ++e) chain[e] = cur[e];
          still = true;
          for (uint32_t u = tick; u != f.prev_tick && still; --u) {
            const double* du = u == tick ? d : CameraOf(u);
            if (!du) {
              still = false;
              break;
            }
            Mul4(du, chain, next);
            memcpy(chain, next, sizeof(chain));
          }
          still = still && Near4(chain, f.prev[m]);
          if (!still) g_late3d_moving.fetch_add(1, std::memory_order_relaxed);
        }
        if (still) {
          Mul4(d, cur, est);
          have_est = true;
        }
      }
      if (!have_est) continue;  // (as the twin had it: see LerpConstants)
      float diff = 0, mag = 0;
      float mid[16];
      for (int e = 0; e < 16; ++e) {
        diff += float((cur[e] - est[e]) * (cur[e] - est[e]));
        mag += cur[e] * cur[e];
        mid[e] = float(0.5 * (cur[e] + est[e]));
      }
      if (diff > kJump * kJump * (mag + 1e-12f)) memcpy(mid, cur, sizeof(mid));  // (a cut)
      memcpy(r.data + f.off + f.at[m], mid, sizeof(mid));
      g_late3d_placed.fetch_add(1, std::memory_order_relaxed);
    }
  }
  const UINT at = (tick % kLate3DRings) * g_late3d_ring_bytes;
  const D3D11_BOX b{at, 0, 0, at + r.bytes, 1, 1};
  const ModScope mod;
  static ID3D11DeviceContext1* imm1 = nullptr;  // (part of a constant buffer is written by UpdateSubresource1 only)
  static ID3D11DeviceContext* imm1_of = nullptr;
  if (imm1_of != g.imm) {
    if (imm1) imm1->Release();
    imm1 = nullptr;
    imm1_of = g.imm;
    if (FAILED(g.imm->QueryInterface(IID_PPV_ARGS(&imm1)))) imm1 = nullptr;
  }
  if (imm1) imm1->UpdateSubresource1(g_late3d_buf, 0, &b, r.data, 0, 0, D3D11_COPY_NO_OVERWRITE);  // (the ring's last use: 4 ticks ago)
}

void NoteDraw(Twin* t, int slot, const char* what, uint64_t key, uint32_t gap, const float* cur, const float* prev) {
  if (!g_dlog_on.load(std::memory_order_relaxed)) return;
  t->note = {what, gap, key, NAN, NAN, NAN, NAN};
  if (cur) Origin(t->vs_info, slot, cur, &t->note.x, &t->note.y);
  if (prev) Origin(t->vs_info, slot, prev, &t->note.px, &t->note.py);
}

void LogDraw(const Twin* t) {
  if (!g_dlog_on.load(std::memory_order_relaxed)) return;
  const Twin::DrawNote& n = t->note;
  DrawLogRow r{t, t->list_no, g.tick.load(std::memory_order_relaxed), g_hist_tick.load(std::memory_order_relaxed),
               n.gap, t->vs_info ? t->vs_info->hash : 0, n.key, n.what, n.x, n.y, n.px, n.py};
  const std::lock_guard<std::mutex> lock(g_dlog_mutex);
  if (g_dlog.size() < 400000) g_dlog.push_back(r);
}

// The constant buffer's transforms, halfway to the tick before's (or the data as it is).
const uint8_t* LerpConstants(Twin* t, ID3D11Resource* res, const uint8_t* data, UINT size, const DrawInfo& d,
                             bool* found = nullptr) {
  if (found) *found = false;
  const ShaderInfo* si = t->vs_info;
  int slot = -1;
  for (int s = 0; s < kMaxCbSlots; ++s) {
    if (si->range_count[s] && t->vs_cb[s] == res) {
      slot = s;
      break;
    }
  }
  if (slot < 0) return data;
  float cur[kMaxFloats];
  uint32_t n = 0;
  for (int i = 0; i < si->range_count[slot]; ++i) {
    const MatrixRange& r = si->ranges[slot][i];
    if (r.offset + r.floats * 4u > size || n + r.floats > kMaxFloats) return data;
    memcpy(cur + n, data + r.offset, r.floats * sizeof(float));
    n += r.floats;
  }
  g_count.draws.fetch_add(1, std::memory_order_relaxed);
  uint64_t key = Mix(Ptr(t->vs), Ptr(t->vb[0]));
  key = Mix(key, t->offset[0]);
  key = Mix(key, Ptr(t->ib));
  key = Mix(key, t->ib_offset);
  key = Mix(key, (uint64_t(d.count) << 32) | d.start);
  key = Mix(key, (uint64_t(uint32_t(d.base)) << 32) | d.instances);
  key = Mix(key, slot);
  Record(t, key, 0, cur, n);
  float prev[kMaxFloats];
  uint32_t prev_tick = 0;
  const uint32_t now = g.tick.load(std::memory_order_relaxed);
  if (!FindPrev(key, 0, cur, n, prev, &prev_tick) || now - prev_tick > kMaxGap3D) {  // (none; or seconds old: F9)
    g_count.draws_new.fetch_add(1, std::memory_order_relaxed);
    NoteDraw(t, slot, "new", key, 0, cur, nullptr);
    QueueLate3D(t, slot, data, size, cur, nullptr, 0);  // (placed by the camera at the Present, if it can be)
    return data;
  }
  if (found) *found = true;
  const uint32_t gap = now - prev_tick;
  if (gap == 2) g_count.gap2.fetch_add(1, std::memory_order_relaxed);
  else if (gap >= 3) g_count.gap3.fetch_add(1, std::memory_order_relaxed);
  // The in-between frame shows half a tick before now. A record from the tick before puts it halfway; an older one
  // (a part drawn only every few ticks: the flames under the cauldron are a different mesh each tick, the same one
  // again 2 to 5 ticks later) puts it 1/(2 * ticks) of the way back to that record, as far as the object went in
  // half a tick at the speed it went since. Halfway to a record four ticks old drew the flames one and a half ticks
  // behind the cauldron they burn under. Ticks are counted as the ticks that recorded anything (see g_hist_gen).
  const uint32_t ticks = std::max<uint32_t>(
      1, g_hist_gen.load(std::memory_order_relaxed) + 1 - g_gen_of_tick[prev_tick % 64].load(std::memory_order_relaxed));
  const float back = 0.5f / static_cast<float>(ticks);
  uint32_t jumped = 0;
  t->out.assign(data, data + size);
  uint32_t k = 0;
  bool any = false;
  const uint32_t list_tick = t->list_hist0 + 1;
  for (int i = 0; i < si->range_count[slot]; ++i) {
    const MatrixRange& r = si->ranges[slot][i];
    if (r.floats == 16 && ticks == 1) NoteCamera(list_tick, cur + k, prev + k);
    float diff = 0, mag = 0;
    for (uint32_t j = 0; j < r.floats; ++j) {
      const float e = cur[k + j] - prev[k + j];
      diff += e * e;
      mag += cur[k + j] * cur[k + j];
    }
    if (diff > kJump * kJump * (mag + 1e-12f) * static_cast<float>(ticks * ticks)) {  // (the change per tick)
      g_count.jumps.fetch_add(1, std::memory_order_relaxed);
      jumped |= 1u << i;
    } else if (diff > 0) {
      for (uint32_t j = 0; j < r.floats; ++j) {
        const float mid = cur[k + j] + back * (prev[k + j] - cur[k + j]);
        memcpy(t->out.data() + r.offset + 4 * j, &mid, sizeof(mid));
      }
      any = true;
    }
    k += r.floats;
  }
  if (any) g_count.lerped.fetch_add(1, std::memory_order_relaxed);
  NoteDraw(t, slot, any ? (jumped ? "interpolated, part cut" : "interpolated") : jumped ? "cut" : "same as its record",
           key, gap, cur, prev);
  if (ticks > 1) QueueLate3D(t, slot, t->out.data(), size, cur, prev, prev_tick);  // (see QueueLate3D)
  return t->out.data();
}

// A sprite's centre in pixels (see kPxX); false if a vertex is behind the eye.
bool Centre(const float* f, uint32_t verts, uint32_t per, float* x, float* y) {
  float sx = 0, sy = 0;
  for (uint32_t v = 0; v < verts; ++v) {
    const float* p = f + v * per;
    if (p[3] <= 1e-6f) return false;
    sx += p[0] / p[3];
    sy += p[1] / p[3];
  }
  *x = sx / verts * kPxX;
  *y = sy / verts * kPxY;
  return true;
}

// A sprite's half width and height in pixels (its vertices' bounds; Centre checked w).
void Extent(const float* f, uint32_t verts, uint32_t per, float* hw, float* hh) {
  float x0 = INFINITY, x1 = -INFINITY, y0 = INFINITY, y1 = -INFINITY;
  for (uint32_t v = 0; v < verts; ++v) {
    const float* p = f + v * per;
    const float x = p[0] / p[3] * kPxX, y = p[1] / p[3] * kPxY;
    x0 = std::min(x0, x);
    x1 = std::max(x1, x);
    y0 = std::min(y0, y);
    y1 = std::max(y1, y);
  }
  *hw = 0.5f * (x1 - x0);
  *hh = 0.5f * (y1 - y0);
}

enum class SpritePick : uint8_t { kNone, kOrder, kPlace };  // the same place in the draw order; the best fit
enum class SpriteMiss : uint8_t { kPaired, kNew, kFar, kStep };  // no image like it; none fits; a step from rest
struct SpriteFind {
  SpritePick pick = SpritePick::kNone;
  SpriteMiss miss = SpriteMiss::kNew;
  uint32_t seq = kNoSeq, candidates = 0, rank = 0;
  float cost = INFINITY;
  float motion[2] = {};  // with no pair: its group's, its old frame's, or the neighbour's
  bool has_motion = false, old_frame = false, group = false;
  const History* late_h = nullptr;  // the history it was placed by
  uint32_t late = kNoSeq;           // its group's piece of the tick before, not yet paired in this tick
  bool settle = false;              // placed by a movement of the tick before: settled at the Present (QueueLate)
};

// The movement of the nearest sprite on screen already placed in the list (within kNeighbour); false if none.
bool NeighbourMotion(const Twin* t, float x, float y, float* motion) {
  float best = kNeighbour;
  bool found = false;
  for (uint32_t i = 0; i < std::min(t->recent_n, kRecent); ++i) {
    const Twin::Moved& m = t->recent[i];
    const float d = std::hypot(m.x - x, m.y - y);
    if (d <= best) {
      best = d;
      motion[0] = m.dx;
      motion[1] = m.dy;
      found = true;
    }
  }
  return found;
}

// The movement of the sprite of its group: the last one placed in the list with the same texture whose quad overlaps
// this one's (a character or an icon drawn in pieces from one atlas: a piece showing a new frame moves with the
// pieces around it, so the figure stays whole); false if none.
bool GroupMotion(const Twin* t, uint64_t tag, float x, float y, float hw, float hh, const Twin::Moved** out) {
  const uint32_t n = std::min(t->recent_n, kRecent);
  for (uint32_t k = 0; k < n; ++k) {
    const Twin::Moved& m = t->recent[(t->recent_n - 1 - k) % kRecent];
    if (m.tag == tag && std::fabs(m.x - x) <= m.hw + hw && std::fabs(m.y - y) <= m.hh + hh) {
      *out = &m;
      return true;
    }
  }
  return false;
}

float Gap(const Rec& r, uint32_t now);

// The game draws a figure's pieces in several lists (on several threads): a piece showing a new frame in one list moves
// with the figure's sprite of the same texture it overlaps, paired in the tick before (a measured movement): by its
// movement this tick if its list was paired already, else by its movement in the tick before (none if it rested).
bool GroupBefore(const History& h, uint64_t tag, uint32_t now, float x, float y, float hw, float hh, SpriteState* st,
                 float* motion, uint32_t* late) {
  auto it = h.by_tag.find(tag);
  if (it == h.by_tag.end() || it->second.size() > kMaxCandidates) return false;
  float best = 0, mv[2] = {}, gap_of = 1;
  uint32_t best_i = kNoSeq;
  bool best_pub = false;
  for (const uint32_t i : it->second) {
    const Rec& r = h.recs[i];
    if (!r.s.hist || now - r.tick > kMaxGap) continue;
    const float gap = Gap(r, now);
    float dx, dy;
    const bool pub = Published(h, i, &dx, &dy);
    if (!pub) {
      dx = r.s.rest ? 0.f : r.s.mx * gap;
      dy = r.s.rest ? 0.f : r.s.my * gap;
    }
    const float px = r.s.cx + dx, py = r.s.cy + dy;
    const float ox = std::min(px + r.s.hw, x + hw) - std::max(px - r.s.hw, x - hw);
    const float oy = std::min(py + r.s.hh, y + hh) - std::max(py - r.s.hh, y - hh);
    if (ox > 0 && oy > 0 && ox * oy > best) {
      best = ox * oy;
      mv[0] = dx;
      mv[1] = dy;
      gap_of = gap;
      best_i = i;
      best_pub = pub;
    }
  }
  if (best == 0) return false;
  *late = best_pub ? kNoSeq : best_i;  // (its movement this tick is known at the Present: SettleLate)
  motion[0] = mv[0];
  motion[1] = mv[1];
  st->mx = mv[0] / gap_of;
  st->my = mv[1] / gap_of;
  return true;
}

float Gap(const Rec& r, uint32_t now) { return static_cast<float>(std::max<int32_t>(1, static_cast<int32_t>(now - r.tick))); }

// Can record i of the tick before be the sprite `s` (its centre, half size and first corner): is it where that one
// was, or where its movement leads? cost: how far from there, plus how much its shape differs; shape: that part alone
// (pixels: the larger of the change in size and of the way its first corner went around its centre. Two copies of
// one image at one place, as the guides' marker text and its larger outline, are told apart by their size; the Item
// World's backdrop is one picture of scattered items drawn four times around one point, each copy turned its own way
// and shrinking: boxes around two of them can be the same size, their corners are hundreds of pixels apart, and a
// copy's own record is 4 off); step: set when it is passed over as resting. many: its image has other records: then
// a corner farther than kMaxJump from where it was is another sprite, as a centre that far off is (without that a
// copy that starts again at full size took another copy's record, their centre being one).
bool Fits(const History& h, uint32_t i, uint32_t now, const SpriteState& s, bool many, float* cost, bool* step,
          float* shape = nullptr) {
  if (Used(h, i)) return false;
  const SpriteState& p = h.recs[i].s;
  const float gap = Gap(h.recs[i], now);
  const float x = s.cx, y = s.cy;
  const float dx = x - p.cx, dy = y - p.cy, dd = dx * dx + dy * dy;
  if (dd >= kMaxJump * kMaxJump) return false;
  const float turn = std::hypot(s.ox - p.ox, s.oy - p.oy);
  if (many && turn >= kMaxJump) return false;
  const float differs = std::max(turn, std::fabs(s.hw - p.hw) + std::fabs(s.hh - p.hh));
  if (shape) *shape = differs;
  bool ok = dd <= kStill * kStill;
  if (ok) *cost = std::sqrt(dd);
  if ((p.mx != 0 || p.my != 0) && (!p.hist || p.rest < kRested)) {
    const float e = std::hypot(dx - p.mx * gap, dy - p.my * gap);
    if (e <= std::max(kGuessSlack, 1.5f * gap * std::hypot(p.mx, p.my)) && (!ok || e < *cost)) {
      *cost = e;
      ok = true;
    }
  }
  if (!ok && p.hist && p.rest >= kRested) *step = true;
  if (ok) *cost += differs;
  return ok;
}

// The pair of a sprite of image `key` at (x, y) on twin `t` (see the top of the file); `prev` gets its floats, `st` the
// sprite's state for the next tick.
SpriteFind FindPrevSprite(Twin* t, uint64_t key, uint64_t tag, uint32_t n, float x, float y, float hw, float hh,
                          float ox, float oy, float* prev, SpriteState* st) {
  SpriteFind out;
  out.rank = t->ranks[key]++;
  const uint32_t now = g.tick.load(std::memory_order_relaxed);
  st->cx = x;
  st->cy = y;
  st->hw = hw;
  st->hh = hh;
  st->ox = ox;
  st->oy = oy;
  AcquireSRWLockShared(&g_hist_lock);
  const History& h = *g_hist;
  uint32_t cand[kMaxCandidates];
  uint32_t nc = 0;
  if (auto it = h.index.find(key); it != h.index.end()) {
    for (uint32_t i = it->second.first; i < it->second.first + it->second.second && nc < kMaxCandidates; ++i) {
      if (h.recs[i].seq != kNoSeq && h.recs[i].n == n && now - h.recs[i].tick <= kMaxGap) cand[nc++] = i;  // (kNoSeq: kept from an older tick)
    }
  }
  out.candidates = st->grp_before = nc;
  const uint32_t jr = out.rank < nc ? cand[out.rank] : kNoSeq;  // the one at the same place in the draw order
  uint32_t j = kNoSeq;
  bool step = false;
  if (nc) {
    const bool many = nc > 1;
    float rc = 0, rs = 0;
    const bool r_ok = jr != kNoSeq && Fits(h, jr, now, *st, many, &rc, &step, &rs);
    if (r_ok && rc <= kOrderSlack) {
      j = jr;
      out.cost = rc;
    } else {
      float best = INFINITY, c = 0, cs = 0, bs = 0;
      for (uint32_t k = 0; k < nc; ++k) {
        const SpriteState& p = h.recs[cand[k]].s;
        if (std::fabs(x - p.cx) >= kMaxJump || std::fabs(y - p.cy) >= kMaxJump) continue;  // (Fits: another sprite)
        if (Fits(h, cand[k], now, *st, many, &c, &step, &cs) && c < best) {
          best = c;
          bs = cs;
          j = cand[k];
          if (c == 0) break;  // (where it was, of its size: none fits better)
        }
      }
      out.cost = best;
      const bool steady = nc > 1 && h.recs[cand[0]].s.grp_before == nc;
      // The place in the order settles which of several records as near in place is the sprite's (rows starting to
      // scroll, a trail), never which shape it had: the place is counted in this list alone, and the game deals one
      // image's sprites out to several lists, after another one each tick (the backdrop's copies were each drawn
      // halfway to another copy: the user's "entire background is flickering", 2026-12-18).
      if (r_ok && j != jr && rs <= bs + kOrderSlack && (steady ? best > kOrderSlack : rc <= best + kOrderSlack)) {
        j = jr;
        out.cost = rc;
      }
    }
  }
  if (j != kNoSeq && !Claim(h, j)) j = kNoSeq;  // (taken by a sprite of another list)
  if (j != kNoSeq) {
    const Rec& r = h.recs[j];
    const SpriteState& p = r.s;
    memcpy(prev, h.floats.data() + r.first, n * sizeof(float));
    out.pick = j == jr ? SpritePick::kOrder : SpritePick::kPlace;
    out.miss = SpriteMiss::kPaired;
    out.seq = r.seq;
    const float dx = x - p.cx, dy = y - p.cy, gap = Gap(r, now);
    st->hist = true;
    if (dx * dx + dy * dy < kRestMove * kRestMove) {
      st->rest = p.rest < 255 ? p.rest + 1 : 255;
      if (p.hist) {
        st->mx = p.mx;
        st->my = p.my;
      }
    } else {
      st->rest = 0;
      st->mx = dx / gap;
      st->my = dy / gap;
    }
    t->recent[t->recent_n++ % kRecent] = {x, y, dx, dy, hw, hh, st->mx, st->my, tag, false};
    Publish(h, j, dx, dy);  // (for the pieces of its figure in other lists)
  } else {
    out.miss = step ? SpriteMiss::kStep : nc ? SpriteMiss::kFar : SpriteMiss::kNew;
    out.late_h = &h;  // (settled at the Present unless a movement of this tick places it: QueueLate)
    // Another animation frame: it moves with its group (above), else as its old frame: the tick before's sprite of the
    // same texture no sprite took, nearest to where its movement puts it (BBCF anchors a new cell to the same
    // character's old one; Disgaea has no piece table, so the movement is that of the old frame).
    const Twin::Moved* grp = nullptr;
    if (!step && GroupMotion(t, tag, x, y, hw, hh, &grp)) {
      out.group = out.has_motion = true;
      out.settle = grp->late;  // (its group's piece moved by a stand-in: both settled at the Present)
      st->mx = grp->mx;
      st->my = grp->my;
      out.motion[0] = grp->dx;
      out.motion[1] = grp->dy;
    } else if (!step && GroupBefore(h, tag, now, x, y, hw, hh, st, out.motion, &out.late)) {
      out.group = out.has_motion = true;
      out.settle = out.late != kNoSeq;
    } else if (!step) {
      if (auto it = h.by_tag.find(tag); it != h.by_tag.end() && it->second.size() <= kMaxCandidates) {
        float best = kMaxJump * kMaxJump;
        const Rec* old = nullptr;
        for (const uint32_t i : it->second) {
          const Rec& r = h.recs[i];
          if (Used(h, i) || r.n != n || now - r.tick > kMaxGap) continue;
          const float gap = Gap(r, now);
          const float dx = x - (r.s.cx + r.s.mx * gap), dy = y - (r.s.cy + r.s.my * gap), d = dx * dx + dy * dy;
          if (d < best) {
            best = d;
            old = &r;
          }
        }
        if (old) {
          const float gap = Gap(*old, now);
          out.old_frame = out.has_motion = out.settle = true;
          const float k = old->s.rest ? 0.f : 1.f;  // (a resting one did not move; its movement is from before)
          st->mx = old->s.mx * k;
          st->my = old->s.my * k;
          out.motion[0] = st->mx * gap;  // (since the sprites on screen were recorded)
          out.motion[1] = st->my * gap;
          out.cost = std::sqrt(best);
        }
      }
    }
  }
  ReleaseSRWLockShared(&g_hist_lock);
  return out;
}

// ---- pieces settled at the game's Present ---------------------------------------------------------------------
// A piece of a figure showing a new frame moves with a piece of its figure the game drew in another list (GroupBefore).
// The game records its lists on many threads: when that list is recorded after this one, that piece's movement in this
// tick is not known yet, and its movement in the tick before stands in, wrong by half the change of speed (when the
// camera starts a pan, half the movement: the piece a quarter tick behind, the figure shaking against the scene).
// Such a piece is drawn from a patch the twin copies over its vertices; at the game's Present, every list of the tick
// recorded, the patch gets the movement of this tick (SettleLate), before the twins run.
constexpr uint32_t kLateRings = 4, kLateRingBytes = 64 * 1024, kLateMax = 1024, kLateVerts = 8;
struct LateFix {
  const History* h;
  uint64_t key, tag;       // its image; its texture
  uint32_t n;              // its floats (as its records)
  bool missed;             // its image was in the tick before, but no record of it fitted
  const void* twin;        // the list it was drawn in (its twin, and the twin's list number)
  uint32_t list_no;
  float x, y, hw, hh;      // its centre and half size (pixels)
  float mx, my;            // the movement per tick it was placed by (its figure's in the tick before)
  uint32_t off;            // the patch in its ring
  uint32_t verts, stride, pos;
  float xyw[kLateVerts][3];  // the piece's vertices as the game placed them
};
struct LateRing {
  uint32_t tick = UINT32_MAX, n = 0, bytes = 0;
  bool settled = false;
  LateFix fix[kLateMax];
  uint8_t data[kLateRingBytes];
};
LateRing g_late[kLateRings];
std::mutex g_late_mutex;
ID3D11Buffer* g_late_buf = nullptr;  // kLateRings rings of patches (kept)

// The piece's vertices (`base` in the twin's copy of its buffer, t->out, placed by its group's movement of the tick
// before) go into a patch; Flush copies the patch over them in the twin. False (as it is placed) if there is no room.
bool QueueLate(Twin* t, const History* h, uint64_t key, uint32_t n, bool missed, uint64_t tag, float x, float y, float hw,
               float hh, float mx, float my, UINT base, uint32_t verts, UINT stride, UINT pos, const float* cur,
               uint32_t per) {
  if (verts > kLateVerts || !h) return false;
  // (the tick whose Present runs this list: the game records most of the next tick's lists while the Present of
  // this one is still under way, before g.tick moves on)
  const uint32_t len = verts * stride, tick = t->list_hist0 + 1;
  const std::lock_guard<std::mutex> lock(g_late_mutex);
  if (!g_late_buf) {
    ID3D11Device* dev = nullptr;
    t->ctx->GetDevice(&dev);
    if (!dev) return false;
    D3D11_BUFFER_DESC bd{kLateRings * kLateRingBytes, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
    const ModScope mod;
    if (FAILED(dev->CreateBuffer(&bd, nullptr, &g_late_buf))) g_late_buf = nullptr;
    dev->Release();
    if (!g_late_buf) return false;
  }
  LateRing& r = g_late[tick % kLateRings];
  if (r.tick != tick) {
    r.tick = tick;
    r.n = r.bytes = 0;
    r.settled = false;
  }
  if (r.settled || r.n >= kLateMax || r.bytes + len > kLateRingBytes) return false;  // (settled: recorded too late)
  LateFix& f = r.fix[r.n++];
  f.h = h;
  f.key = key;
  f.n = n;
  f.missed = missed;
  f.twin = t;
  f.list_no = t->list_no;
  f.tag = tag;
  f.x = x;
  f.y = y;
  f.hw = hw;
  f.hh = hh;
  f.mx = mx;
  f.my = my;
  f.off = r.bytes;
  f.verts = verts;
  f.stride = stride;
  f.pos = pos;
  for (uint32_t v = 0; v < verts; ++v) {
    f.xyw[v][0] = cur[v * per];
    f.xyw[v][1] = cur[v * per + 1];
    f.xyw[v][2] = cur[v * per + 3];
  }
  memcpy(r.data + r.bytes, t->out.data() + base, len);
  t->late = {true, base, (tick % kLateRings) * kLateRingBytes + r.bytes, len};
  r.bytes += (len + 15) & ~15u;
  g_count.late.fetch_add(1, std::memory_order_relaxed);
  return true;
}

// In the twin, after its copy of the piece's buffer is written: the patch over the piece's vertices.
void CopyLate(Twin* t, ID3D11Resource* r) {
  if (!t->late.pending) return;
  t->late.pending = false;
  const D3D11_BOX b{t->late.src, 0, 0, t->late.src + t->late.len, 1, 1};
  const ModScope mod;
  t->ctx->CopySubresourceRegion(r, 0, t->late.dst, 0, 0, g_late_buf, 0, &b);
}

}  // namespace

// At the game's Present of `tick`, before its history is filed, every list of the tick recorded, each queued piece is
// moved by a movement measured in this tick, and the patches go to the GPU before the twins run:
//  1. as the piece of its figure paired in this tick that covers most of it (the same texture, where it is now; not its
//     own old frame, which no sprite pairs again). A piece of its figure moved with it in the tick before too: one
//     that moved otherwise is another figure of the same texture passing (two monsters of a kind);
//  2. else as the sprite paired in this tick it stands on: the one whose box holds the foot of the piece (the middle
//     of its lower edge), its middle the nearest, not much bigger than the piece: a character's shadow (a character
//     showing a new frame in every piece, as Desco animating, has no piece paired; its shadow is the same image every
//     tick, at its feet);
//  3. else as a piece of its texture settled by 1 or 2 that it overlaps (a head above the piece on the shadow), else
//     as a piece of another texture drawn in its list (its figure: Desco's tail, the only piece of its texture).
// A piece none of them moves stays as it was placed.
void SettleLate(uint32_t tick) {
  {
    CamRing& c = g_cam[(tick + 1) % kCamRings];  // (the next tick's lists start after this tick's history is filed)
    c.tick.store(UINT32_MAX, std::memory_order_relaxed);
    c.n.store(0, std::memory_order_relaxed);
    for (auto& ok : c.ok) ok.store(false, std::memory_order_relaxed);
    c.tick.store(tick + 1, std::memory_order_release);
  }
  Settle3D(tick);
  const std::lock_guard<std::mutex> lock(g_late_mutex);
  LateRing& r = g_late[tick % kLateRings];
  if (r.tick != tick || r.settled) return;
  r.settled = true;
  if (!r.n || !g_late_buf || !g.imm) return;
  static float mv[kLateMax][2];
  static bool done[kLateMax];
  AcquireSRWLockShared(&g_hist_lock);
  const History* h = g_hist;
  // 0. A sprite whose image was in the tick before but where its movement did not lead (it changed speed: a pan
  //    starting, a shadow under a figure starting to walk), now that no list is left to claim that record: paired with
  //    it if it is the only one of its image left near, and the only such sprite. It is offered to the others (2).
  for (uint32_t i = 0; i < r.n; ++i) {
    const LateFix& f = r.fix[i];
    done[i] = false;
    if (f.h != h || !f.missed) continue;
    bool alone = true;
    for (uint32_t j = 0; j < r.n && alone; ++j) alone = j == i || r.fix[j].key != f.key;
    const auto it = h->index.find(f.key);
    if (!alone || it == h->index.end()) continue;
    uint32_t pick = kNoSeq, found = 0;
    for (uint32_t k = it->second.first; k < it->second.first + it->second.second; ++k) {
      const Rec& c = h->recs[k];
      if (c.seq == kNoSeq || c.n != f.n || Used(*h, k) || tick - c.tick > kMaxGap) continue;
      if (std::hypot(f.x - c.s.cx, f.y - c.s.cy) >= kMaxJump) continue;
      pick = k;
      ++found;
    }
    if (found != 1 || !Claim(*h, pick)) continue;
    mv[i][0] = f.x - h->recs[pick].s.cx;
    mv[i][1] = f.y - h->recs[pick].s.cy;
    Publish(*h, pick, mv[i][0], mv[i][1]);
    done[i] = true;
    g_count.late_paired.fetch_add(1, std::memory_order_relaxed);
  }
  for (uint32_t i = 0; i < r.n; ++i) {
    const LateFix& f = r.fix[i];
    if (done[i] || f.h != h) continue;
    float best = 0;
    if (const auto it = h->by_tag.find(f.tag); it != h->by_tag.end() && it->second.size() <= kMaxCandidates) {
      for (const uint32_t k : it->second) {
        float mx, my;
        if (!Published(*h, k, &mx, &my)) continue;
        const SpriteState& p = h->recs[k].s;
        const float bx = p.rest ? 0.f : p.mx, by = p.rest ? 0.f : p.my;  // (its movement in the tick before)
        if (!std::isnan(f.mx) && std::hypot(bx - f.mx, by - f.my) > std::max(2.f, 0.25f * std::hypot(f.mx, f.my))) {
          continue;
        }
        const float px = p.cx + mx, py = p.cy + my;
        const float ox = std::min(px + p.hw, f.x + f.hw) - std::max(px - p.hw, f.x - f.hw);
        const float oy = std::min(py + p.hh, f.y + f.hh) - std::max(py - p.hh, f.y - f.hh);
        if (ox > 0 && oy > 0 && ox * oy > best) {
          best = ox * oy;
          mv[i][0] = mx;
          mv[i][1] = my;
          done[i] = true;
        }
      }
    }
    if (done[i]) continue;
    const float fx = f.x, fy = f.y - f.hh;  // (the foot: y is up)
    float nearest = INFINITY;
    for (uint32_t k = 0; k < h->recs.size(); ++k) {
      float mx, my;
      if (!Published(*h, k, &mx, &my)) continue;
      const SpriteState& p = h->recs[k].s;
      if (p.hw * p.hh > 8.f * f.hw * f.hh || h->recs[k].tag == f.tag) continue;
      const float px = p.cx + mx, py = p.cy + my;
      if (std::fabs(fx - px) > p.hw || std::fabs(fy - py) > p.hh) continue;
      const float d = std::hypot(fx - px, fy - py);
      if (d < nearest) {
        nearest = d;
        mv[i][0] = mx;
        mv[i][1] = my;
        done[i] = true;
      }
    }
  }
  for (int round = 0; round < 2; ++round) {
    for (uint32_t i = 0; i < r.n; ++i) {
      const LateFix& f = r.fix[i];
      if (done[i] || f.h != h) continue;
      float best = 0;
      for (int same_list = 0; same_list < 2 && best == 0; ++same_list) {
        for (uint32_t j = 0; j < r.n; ++j) {
          const LateFix& e = r.fix[j];
          if (!done[j] || j == i) continue;
          if (same_list ? e.tag == f.tag || e.twin != f.twin || e.list_no != f.list_no : e.tag != f.tag) continue;
          const float ox = std::min(e.x + e.hw, f.x + f.hw) - std::max(e.x - e.hw, f.x - f.hw);
          const float oy = std::min(e.y + e.hh, f.y + f.hh) - std::max(e.y - e.hh, f.y - f.hh);
          if (ox > 0 && oy > 0 && ox * oy > best) {
            best = ox * oy;
            mv[i][0] = mv[j][0];
            mv[i][1] = mv[j][1];
          }
        }
      }
      if (best > 0) done[i] = true;
    }
  }
  ReleaseSRWLockShared(&g_hist_lock);
  for (uint32_t i = 0; i < r.n; ++i) {
    if (!done[i]) continue;
    const LateFix& f = r.fix[i];
    for (uint32_t v = 0; v < f.verts; ++v) {
      const float w = f.xyw[v][2];
      const float mid[2] = {f.xyw[v][0] - 0.5f * mv[i][0] / kPxX * w, f.xyw[v][1] - 0.5f * mv[i][1] / kPxY * w};
      memcpy(r.data + f.off + v * f.stride + f.pos, mid, sizeof(mid));
    }
    g_count.late_settled.fetch_add(1, std::memory_order_relaxed);
  }
  const UINT at = (tick % kLateRings) * kLateRingBytes;
  const D3D11_BOX b{at, 0, 0, at + r.bytes, 1, 1};
  const ModScope mod;
  g.imm->UpdateSubresource(g_late_buf, 0, &b, r.data, 0, 0);
}

namespace {

// ---- the sprite log (with a 120 FPS dump) ----------------------------------------------------------------------
struct SpriteLogRow {
  const Twin* twin;
  uint32_t index, n, verts;
  uint64_t key, srv;
  SpriteFind find;
  const char* outcome;
  std::vector<float> cur;
};
std::atomic<bool> g_slog_on{false};
std::mutex g_slog_mutex;
std::vector<SpriteLogRow> g_slog;

void LogSprite(const Twin* t, uint32_t index, uint64_t key, const float* cur, uint32_t n, uint32_t verts,
               const SpriteFind& find, const char* outcome) {
  if (!g_slog_on.load(std::memory_order_relaxed)) return;
  SpriteLogRow r{t, index, n, verts, key, Ptr(t->ps_srv0), find, outcome, std::vector<float>(cur, cur + n)};
  const std::lock_guard<std::mutex> lock(g_slog_mutex);
  if (g_slog.size() < 200000) g_slog.push_back(std::move(r));
}

void WriteFloats(FILE* f, const float* v, uint32_t n) {
  for (uint32_t j = 0; j < n; ++j) fprintf(f, "\t%.6g", v[j]);
  fputc('\n', f);
}

}  // namespace

void SpriteLogBegin(const std::wstring& file) {
  if (FILE* f = _wfopen(file.c_str(), L"w")) {
    fprintf(f, "seq\tkey\tsrv\tx\ty\tmotion_x\tmotion_y\trest\tpaired\tgroup_before\tn\tfloats (x y z w u v per vertex)\n");
    AcquireSRWLockShared(&g_hist_lock);
    const History& h = *g_hist;
    for (const uint32_t at : h.by_seq) {
      const Rec& r = h.recs[at];
      fprintf(f, "%u\t%016llx\t%llx\t%.2f\t%.2f\t%.2f\t%.2f\t%u\t%d\t%u\t%u", r.seq,
              static_cast<unsigned long long>(r.key), static_cast<unsigned long long>(r.tag), r.s.cx, r.s.cy, r.s.mx,
              r.s.my, r.s.rest, r.s.hist ? 1 : 0, r.s.grp_before, r.n);
      WriteFloats(f, h.floats.data() + r.first, r.n);
    }
    ReleaseSRWLockShared(&g_hist_lock);
    fclose(f);
  }
  const std::lock_guard<std::mutex> lock(g_slog_mutex);
  g_slog.clear();
  g_slog_on = true;
}

void DrawLogBegin() {
  const std::lock_guard<std::mutex> lock(g_dlog_mutex);
  g_dlog.clear();
  g_llog.clear();
  g_dlog_on = true;
}

void DrawLogEnd(const std::wstring& draws_file, const std::wstring& lists_file) {
  g_dlog_on = false;
  const std::lock_guard<std::mutex> lock(g_dlog_mutex);
  if (FILE* f = _wfopen(draws_file.c_str(), L"w")) {
    fprintf(f, "twin\tlist\ttick\thist\tvs\tkey\twhat\tgap\tx\ty\tprev_x\tprev_y\n");
    for (const DrawLogRow& r : g_dlog) {
      fprintf(f, "%p\t%u\t%u\t%u\t%016llx\t%016llx\t%s\t%u\t%.2f\t%.2f\t%.2f\t%.2f\n", r.twin, r.list_no,
              r.tick, r.hist, static_cast<unsigned long long>(r.vs), static_cast<unsigned long long>(r.key), r.what,
              r.gap, r.x, r.y, r.px, r.py);
    }
    fclose(f);
  }
  if (FILE* f = _wfopen(lists_file.c_str(), L"w")) {
    fprintf(f, "twin\tlist\tmade\trun\thist0\n");
    for (const ListLogRow& r : g_llog) fprintf(f, "%p\t%u\t%u\t%u\t%u\n", r.twin, r.no, r.made, r.run, r.hist0);
    fclose(f);
  }
  NR_INFO("120 FPS dump: %zu draws and %zu lists logged", g_dlog.size(), g_llog.size());
  g_dlog.clear();
  g_llog.clear();
}

void SpriteLogEnd(const std::wstring& file) {
  g_slog_on = false;
  const std::lock_guard<std::mutex> lock(g_slog_mutex);
  if (FILE* f = _wfopen(file.c_str(), L"w")) {
    static const char* const kPick[] = {"none", "order", "place"};
    fprintf(f, "twin\tindex\tkey\tsrv\tpick\tseq\trank\tcandidates\tcost\tneighbour_x\tneighbour_y\tneighbour\toutcome\tn"
               "\tfloats (x y z w u v per vertex)\n");
    for (const SpriteLogRow& r : g_slog) {
      fprintf(f, "%p\t%u\t%016llx\t%llx\t%s\t%d\t%u\t%u\t%.4g\t%.4g\t%.4g\t%d\t%s\t%u", r.twin, r.index,
              static_cast<unsigned long long>(r.key), static_cast<unsigned long long>(r.srv),
              kPick[static_cast<int>(r.find.pick)], r.find.seq == kNoSeq ? -1 : static_cast<int>(r.find.seq),
              r.find.rank, r.find.candidates, r.find.cost, r.find.motion[0], r.find.motion[1],
              r.find.has_motion ? 1 : 0, r.outcome, r.n);
      WriteFloats(f, r.cur.data(), r.n);
    }
    fclose(f);
    NR_INFO("120 FPS dump: %zu sprites logged", g_slog.size());
  }
  g_slog.clear();
}

namespace {

// A CPU-built sprite's clip-space positions (all the vertices draw `d` uses), halfway to the tick before's (or the
// data as it is).
const uint8_t* LerpSprite(Twin* t, const Pending& p, const DrawInfo& d) {
  t->note.what = "sprite";
  const LayoutInfo* li = t->layout_info;
  if (!li || li->pos_slot != 0 || li->pos_floats != 4 || p.r != t->vb[0]) return p.data.data();
  const UINT stride = t->stride[0], offset = t->offset[0];
  if (stride < 16 || stride > 256 || offset >= p.size) return p.data.data();
  const uint32_t room = (p.size - offset) / stride;  // vertices the buffer holds
  const uint32_t first = d.indexed ? static_cast<uint32_t>(std::max(d.base, 0)) : d.start;
  if (first >= room) return p.data.data();
  const uint32_t verts = std::min({room - first, d.count, kMaxVerts});  // (an indexed draw: at most one per index)
  const UINT base = offset + first * stride;
  if (verts < 3) return p.data.data();
  const bool uv = li->uv_slot == 0 && li->uv_floats == 2;
  if (t->sprite_cur.empty()) {
    t->sprite_cur.resize(kMaxVerts * 6);
    t->sprite_prev.resize(kMaxVerts * 6);
  }
  float* const cur = t->sprite_cur.data();
  uint32_t n = 0;
  for (uint32_t v = 0; v < verts; ++v) {
    const uint8_t* vtx = p.data.data() + base + v * stride;
    if (li->pos_offset + 16u > stride) return p.data.data();
    memcpy(cur + n, vtx + li->pos_offset, 16);
    n += 4;
    if (uv && li->uv_offset + 8u <= stride) {
      memcpy(cur + n, vtx + li->uv_offset, 8);
      n += 2;
    }
  }
  g_count.sprites.fetch_add(1, std::memory_order_relaxed);
  // What it shows: the texture and the exact texture coordinates of every vertex.
  uint64_t key = Mix(Mix(0x5B417E5ull, Ptr(t->ps_srv0)), verts);
  const uint32_t per_vertex = n / verts;
  for (uint32_t v = 0; v < verts; ++v) {
    for (uint32_t j = 4; j < per_vertex; ++j) {
      uint32_t bits;
      memcpy(&bits, cur + v * per_vertex + j, sizeof(bits));
      key = Mix(key, bits);
    }
  }
  const uint32_t index = t->sprite_index++;
  const uint32_t per = n / verts;
  float x, y;
  if (!Centre(cur, verts, per, &x, &y)) {
    LogSprite(t, index, key, cur, n, verts, SpriteFind{}, "behind the eye");
    return p.data.data();
  }
  float hw, hh;
  Extent(cur, verts, per, &hw, &hh);
  const float ox = cur[0] / cur[3] * kPxX - x, oy = cur[1] / cur[3] * kPxY - y;  // (Centre checked w)
  float* const prev = t->sprite_prev.data();
  SpriteState st;
  SpriteFind find = FindPrevSprite(t, key, Ptr(t->ps_srv0), n, x, y, hw, hh, ox, oy, prev, &st);
  Record(t, key, Ptr(t->ps_srv0), cur, n, &st);
  if (find.pick == SpritePick::kNone) {
    g_count.unpaired.fetch_add(1, std::memory_order_relaxed);
    if (find.miss == SpriteMiss::kStep) {
      g_count.steps.fetch_add(1, std::memory_order_relaxed);
      LogSprite(t, index, key, cur, n, verts, find, "step");
      return p.data.data();
    }
    // (another animation frame, a row scrolled in, or new): half the movement of its old frame, or else of its
    // neighbour, back
    float mv[2] = {find.motion[0], find.motion[1]};
    if (!find.has_motion) {
      find.has_motion = NeighbourMotion(t, x, y, mv);
      find.motion[0] = mv[0];
      find.motion[1] = mv[1];
    }
    const char* why = find.miss == SpriteMiss::kNew ? "new" : "far";
    // (its own movement, to tell its figure from another of its texture at the Present: known from its old frame)
    const bool own = find.settle;
    const float own_mx = own ? st.mx : NAN, own_my = own ? st.my : NAN;
    if (!find.has_motion || (mv[0] == 0 && mv[1] == 0)) {
      t->out.assign(p.data.begin(), p.data.begin() + p.size);
      const bool late = (!find.has_motion || find.settle) &&
                        QueueLate(t, find.late_h, key, n, find.miss == SpriteMiss::kFar, Ptr(t->ps_srv0), x, y, hw,
                                  hh, own_mx, own_my, base, verts, stride, li->pos_offset, cur, per);
      LogSprite(t, index, key, cur, n, verts, find, why);
      return late ? t->out.data() : p.data.data();
    }
    t->out.assign(p.data.begin(), p.data.begin() + p.size);
    for (uint32_t v = 0; v < verts; ++v) {
      const float* c = cur + v * per;
      const float mid[2] = {c[0] - 0.5f * mv[0] / kPxX * c[3], c[1] - 0.5f * mv[1] / kPxY * c[3]};
      memcpy(t->out.data() + base + v * stride + li->pos_offset, mid, sizeof(mid));
    }
    bool queued = false;
    if (find.settle || !find.group) {  // (its group's movement of the tick before, its old frame's, or a neighbour's)
      queued = QueueLate(t, find.late_h, key, n, find.miss == SpriteMiss::kFar, Ptr(t->ps_srv0), x, y, hw, hh, own_mx,
                         own_my, base, verts, stride, li->pos_offset, cur, per);
    }
    // (the pieces of its figure after it in the list, of its texture or another, move as it: GroupMotion,
    // NeighbourMotion)
    t->recent[t->recent_n++ % kRecent] = {x, y, mv[0], mv[1], hw, hh, st.mx, st.my, Ptr(t->ps_srv0), queued};
    g_count.shifted.fetch_add(1, std::memory_order_relaxed);
    const bool fresh = find.miss == SpriteMiss::kNew;
    LogSprite(t, index, key, cur, n, verts, find,
              find.group       ? (fresh ? "new, moved with its group" : "far, moved with its group")
              : find.old_frame ? (fresh ? "new, moved as its old frame" : "far, moved as its old frame")
                               : (fresh ? "new, moved as its neighbour" : "far, moved as its neighbour"));
    return t->out.data();
  }
  bool moved = false;
  for (uint32_t j = 0; j < n; ++j) moved |= cur[j] != prev[j];
  if (!moved) {
    LogSprite(t, index, key, cur, n, verts, find, "still");
    return p.data.data();
  }
  t->out.assign(p.data.begin(), p.data.begin() + p.size);
  for (uint32_t v = 0; v < verts; ++v) {
    const float* c = cur + v * per;
    float mid[4];
    for (int j = 0; j < 4; ++j) mid[j] = 0.5f * (c[j] + prev[v * per + j]);
    // The depth of this tick: the pieces of a figure or an icon share one depth, and the game's draw order sorts
    // them (depth test LEQUAL); a piece with no pair keeps this tick's depth, so a halfway one must too, or a figure
    // walking away shows its earlier pieces through its later ones (Metallia's hair through her hat, an icon's
    // platform through its label).
    mid[2] = c[3] != 0 ? c[2] / c[3] * mid[3] : c[2];
    memcpy(t->out.data() + base + v * stride + li->pos_offset, mid, sizeof(mid));
  }
  g_count.sprites_lerped.fetch_add(1, std::memory_order_relaxed);
  LogSprite(t, index, key, cur, n, verts, find, "halfway");
  return t->out.data();
}

void WriteTwin(Twin* t, const Pending& p, const uint8_t* bytes) {
  const ModScope mod;
  if (p.update) {
    t->ctx->UpdateSubresource(p.r, p.sub, nullptr, bytes, 0, 0);
    return;
  }
  D3D11_MAPPED_SUBRESOURCE ms{};
  if (FAILED(t->ctx->Map(p.r, p.sub, p.type, 0, &ms)) || !ms.pData) {
    t->whole = false;
    g_last_abandon.store("a map on the twin failed", std::memory_order_relaxed);
    return;
  }
  memcpy(ms.pData, bytes, p.size);
  t->ctx->Unmap(p.r, p.sub);
}

// A constant buffer the game wrote in this list, as it wrote it and as the twin holds it (`paired`: by this draw).
void RememberWritten(Twin* t, const Pending& p, const uint8_t* twin_bytes, bool paired) {
  WrittenCb* e = nullptr;
  for (size_t i = 0; i < t->n_written; ++i) {
    if (t->written[i].r == p.r && t->written[i].sub == p.sub) {
      e = &t->written[i];
      break;
    }
  }
  if (!e) {
    if (t->n_written == t->written.size()) t->written.emplace_back();
    e = &t->written[t->n_written++];
    e->r = p.r;
    e->r->AddRef();
    e->sub = p.sub;
  }
  e->size = p.size;
  e->type = p.type;
  e->update = p.update;
  e->lerped_at = paired ? t->draw_no : 0;
  e->game.assign(p.data.begin(), p.data.begin() + p.size);
  e->twin.assign(twin_bytes, twin_bytes + p.size);
}

// The draw's transforms that were written earlier in this list (for another draw, or before other work): paired for
// this draw, and written to the twin again where that changes them (only a whole write can be repeated: a discard
// or an update; data added to a buffer the game keeps drawing from is left as it is).
void PairWritten(Twin* t, const DrawInfo& d) {
  const ShaderInfo* si = t->vs_info;
  for (int s = 0; s < kMaxCbSlots; ++s) {
    if (!si->range_count[s] || !t->vs_cb[s]) continue;
    for (size_t i = 0; i < t->n_written; ++i) {
      WrittenCb& e = t->written[i];
      if (e.r != t->vs_cb[s] || e.sub != 0) continue;
      if (e.lerped_at == t->draw_no) break;  // (paired by this draw as it was written)
      e.lerped_at = t->draw_no;
      bool found = false;
      const uint8_t* bytes = LerpConstants(t, e.r, e.game.data(), e.size, d, &found);
      if (!found) break;  // (new here: it keeps the transforms of the draw it shares them with)
      if (memcmp(bytes, e.twin.data(), e.size) == 0) break;
      if (!e.update && e.type != D3D11_MAP_WRITE_DISCARD) break;
      Pending p;
      p.r = e.r;
      p.sub = e.sub;
      p.type = e.type;
      p.update = e.update;
      p.size = e.size;
      WriteTwin(t, p, bytes);
      e.twin.assign(bytes, bytes + e.size);
      g_count.repaired.fetch_add(1, std::memory_order_relaxed);
      break;
    }
  }
}

// Writes the pending data to the twin before a draw (`d`: transforms and sprites the draw uses are interpolated)
// or before other work (`d` null: all as it is).
void Flush(Twin* t, const DrawInfo* d) {
  if (d) ++t->draw_no;
  size_t keep = 0;
  for (size_t i = 0; i < t->n_pending; ++i) {
    Pending& p = t->pending[i];
    if (p.open) {  // still mapped by the game: stays pending
      if (keep != i) std::swap(t->pending[keep], p);
      ++keep;
      continue;
    }
    const uint8_t* bytes = p.data.data();
    if (d && t->vs_info) {
      if (p.cb && !t->vs_info->clip_space) bytes = LerpConstants(t, p.r, p.data.data(), p.size, *d);
      else if (p.update && !p.cb && t->vs_info->clip_space) bytes = LerpSprite(t, p, *d);
    }
    WriteTwin(t, p, bytes);
    CopyLate(t, p.r);  // (a piece settled at the Present: LerpSprite)
    if (p.cb) RememberWritten(t, p, bytes, d != nullptr);
    p.r->Release();
    p.r = nullptr;
  }
  t->n_pending = keep;
  if (d && t->vs_info && !t->vs_info->clip_space) PairWritten(t, *d);
}

void DropPending(Twin* t) {
  for (size_t i = 0; i < t->n_pending; ++i) {
    if (t->pending[i].r) t->pending[i].r->Release();
    t->pending[i].r = nullptr;
  }
  t->n_pending = 0;
}

template <class F>
void DrawCall(ID3D11DeviceContext* c, const DrawInfo& d, F&& call) {
  Twin* t = TwinOf(c);
  if (!t) return;
  if (t->list_hist0 == UINT32_MAX) t->list_hist0 = g_hist_tick.load(std::memory_order_relaxed);
  t->note = {"no transform written in its list", 0, 0, NAN, NAN, NAN, NAN};
  t->late3d.pending = false;
  Flush(t, &d);
  LogDraw(t);
  t->dirty = true;
  const ModScope mod;
  if (t->late3d.pending && t->ctx1) {  // (a 3D part placed at the Present: QueueLate3D)
    ID3D11Buffer* ring = g_late3d_buf;
    t->ctx1->VSSetConstantBuffers1(t->late3d.slot, 1, &ring, &t->late3d.first, &t->late3d.num);
    call(t->ctx);
    ID3D11Buffer* own = t->vs_cb[t->late3d.slot];
    t->ctx->VSSetConstantBuffers(t->late3d.slot, 1, &own);
    t->late3d.pending = false;
    return;
  }
  call(t->ctx);
}

// The game released its deferred context: its twin goes too (on the thread that released it).
void ContextGone(Twin* t) {
  std::lock_guard lock(g_twins_mutex);
  g_twin_of.Erase(t->game);
  DropPending(t);
  ForgetWritten(t);
  if (t->finished) t->finished->Release();
  t->finished = nullptr;
  if (t->ctx1) t->ctx1->Release();
  t->ctx1 = nullptr;
  if (t->ctx) t->ctx->Release();
  t->ctx = nullptr;
  t->game = nullptr;
  t->following = false;
  g_free_twins.push_back(t);
}

struct ContextWatch final : IUnknown {
  std::atomic<ULONG> ref{1};
  Twin* twin;
  explicit ContextWatch(Twin* t) : twin(t) {}
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID riid, void** out) override {
    if (riid == __uuidof(IUnknown)) {
      *out = this;
      AddRef();
      return S_OK;
    }
    *out = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++ref; }
  ULONG STDMETHODCALLTYPE Release() override {
    const ULONG r = --ref;
    if (r == 0) {
      ContextGone(twin);
      delete this;
    }
    return r;
  }
};

// ---- the tick's work on the immediate context (render thread) ------------------------------------------------------
struct Op {
  enum Kind : uint8_t { kList, kClearRtv, kClearDsv, kClearUavUint, kClearUavFloat, kCopy, kCopyRegion, kResolve };
  Kind kind = kList;
  IUnknown* a = nullptr;  // the list, view or destination (held)
  IUnknown* b = nullptr;  // the twin list or source (held)
  UINT u[5] = {};         // restore; flags and stencil; values; sub-resources and position
  FLOAT f[4] = {};
  D3D11_BOX box{};
  bool has_box = false;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
};
std::vector<Op> g_ops;
uint32_t g_op_lists = 0;
const char* g_imm_work = nullptr;

Op& NewOp(Op::Kind kind, IUnknown* a, IUnknown* b) {
  Op& o = g_ops.emplace_back();
  o.kind = kind;
  o.a = a;
  o.b = b;
  if (a) a->AddRef();
  if (b) b->AddRef();
  return o;
}

}  // namespace

// ---- set-up ------------------------------------------------------------------------------------------------------

void OnGameDeferred(ID3D11DeviceContext* ctx) {
  if (!ctx) return;
  std::lock_guard lock(g_twins_mutex);
  if (Find(ctx)) return;
  const size_t n = g_twin_count.load(std::memory_order_relaxed);
  if (g_free_twins.empty() && n >= kMaxTwins) {
    static bool warned = false;
    if (!warned) NR_WARN("120 FPS: more than %zu deferred contexts; the rest are not followed", kMaxTwins);
    warned = true;
    return;
  }
  ID3D11Device* device = nullptr;
  ctx->GetDevice(&device);
  if (!device) return;
  ID3D11DeviceContext* twin = nullptr;
  HRESULT hr;
  {
    const ModScope mod;
    hr = device->CreateDeferredContext(0, &twin);
  }
  device->Release();
  if (FAILED(hr) || !twin) {
    NR_WARN("120 FPS: no twin context for deferred context %p (0x%08X)", static_cast<void*>(ctx),
            static_cast<unsigned>(hr));
    return;
  }
  Twin* t;
  if (!g_free_twins.empty()) {
    t = g_free_twins.back();
    g_free_twins.pop_back();
  } else {
    t = new Twin;
    g_twins[n] = t;
    g_twin_count.store(n + 1, std::memory_order_release);
  }
  // Both contexts start from the default state: the twin follows from the first call if 120 FPS is on.
  t->game = ctx;
  t->ctx = twin;
  t->ctx1 = nullptr;
  twin->QueryInterface(IID_PPV_ARGS(&t->ctx1));
  t->following = Live();
  t->whole = true;
  t->dirty = false;
  t->fresh_default = true;
  t->epoch = g_epoch.load(std::memory_order_relaxed);
  t->finished = nullptr;
  ResetState(t);
  if (!g_twin_of.Insert(ctx, t)) {
    if (t->ctx1) t->ctx1->Release();
    t->ctx1 = nullptr;
    twin->Release();
    t->ctx = nullptr;
    t->game = nullptr;
    g_free_twins.push_back(t);
    return;
  }
  auto* watch = new ContextWatch(t);
  if (FAILED(ctx->SetPrivateDataInterface(kWatchGuid, watch))) {
    NR_WARN("120 FPS: cannot watch deferred context %p (its twin stays)", static_cast<void*>(ctx));
  }
  watch->Release();
  ++g_twins_made;
  if (g_twins_made <= 2 || g_twins_made % 64 == 0) {
    NR_INFO("120 FPS: %u twin contexts so far (twin %p follows the game's deferred context %p)", g_twins_made,
            static_cast<void*>(twin), static_cast<void*>(ctx));
  }
}

// ---- the game's deferred contexts ----------------------------------------------------------------------------------

Twin* TwinOf(ID3D11DeviceContext* c) {
  if (!Live()) return nullptr;
  Twin* t = Find(c);
  return t && t->following ? t : nullptr;
}

ID3D11DeviceContext* TwinContext(Twin* t) {
  t->dirty = true;
  return t->ctx;
}

ID3D11DeviceContext1* TwinContext1(Twin* t) {
  t->dirty = true;
  return t->ctx1;
}

void NoteVertexShader(Twin* t, ID3D11VertexShader* s) {
  if (s == t->vs) return;
  t->vs = s;
  t->vs_info = InfoOf(s);
}
void NoteInputLayout(Twin* t, ID3D11InputLayout* l) {
  if (l == t->layout) return;
  t->layout = l;
  t->layout_info = InfoOf(l);
}
void NoteVertexBuffers(Twin* t, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* strides,
                       const UINT* offsets) {
  for (UINT i = 0; i < n; ++i) {
    const UINT slot = start + i;
    if (slot >= 2) break;
    t->vb[slot] = b ? b[i] : nullptr;
    t->stride[slot] = strides ? strides[i] : 0;
    t->offset[slot] = offsets ? offsets[i] : 0;
  }
}
void NoteIndexBuffer(Twin* t, ID3D11Buffer* b, DXGI_FORMAT, UINT offset) {
  t->ib = b;
  t->ib_offset = offset;
}
void NoteVSConstantBuffers(Twin* t, UINT start, UINT n, ID3D11Buffer* const* b) {
  for (UINT i = 0; i < n; ++i) {
    if (start + i >= kMaxCbSlots) break;
    t->vs_cb[start + i] = b ? b[i] : nullptr;
  }
}
void NoteVSConstantBuffers1(Twin* t, UINT start, UINT n, ID3D11Buffer* const* b, const UINT* first) {
  for (UINT i = 0; i < n; ++i) {
    if (start + i >= kMaxCbSlots) break;
    t->vs_cb[start + i] = b && !(first && first[i] != 0) ? b[i] : nullptr;
  }
}
void NotePSShaderResources(Twin* t, UINT start, UINT n, ID3D11ShaderResourceView* const* v) {
  if (start == 0 && n > 0) t->ps_srv0 = v ? v[0] : nullptr;
}
void NoteClearState(Twin* t) { ResetState(t); }

void Abandon(Twin* t, const char* why) {
  if (!t) return;
  if (t->whole) g_last_abandon.store(why, std::memory_order_relaxed);
  t->whole = false;
}

void DrawIndexed(ID3D11DeviceContext* c, UINT count, UINT start, INT base) {
  DrawCall(c, {count, 1, start, base, true}, [&](ID3D11DeviceContext* tc) { tc->DrawIndexed(count, start, base); });
}
void Draw(ID3D11DeviceContext* c, UINT count, UINT start) {
  DrawCall(c, {count, 1, start, 0}, [&](ID3D11DeviceContext* tc) { tc->Draw(count, start); });
}
void DrawIndexedInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, INT base, UINT first) {
  DrawCall(c, {count, instances, start, base, true},
           [&](ID3D11DeviceContext* tc) { tc->DrawIndexedInstanced(count, instances, start, base, first); });
}
void DrawInstanced(ID3D11DeviceContext* c, UINT count, UINT instances, UINT start, UINT first) {
  DrawCall(c, {count, instances, start, 0},
           [&](ID3D11DeviceContext* tc) { tc->DrawInstanced(count, instances, start, first); });
}

Twin* BeforeWork(ID3D11DeviceContext* c) {
  Twin* t = TwinOf(c);
  if (!t) return nullptr;
  Flush(t, nullptr);
  t->dirty = true;
  return t;
}

void AfterMap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, D3D11_MAP type, UINT,
              const D3D11_MAPPED_SUBRESOURCE& mapped) {
  Twin* t = TwinOf(c);
  if (!t || !r) return;
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim != D3D11_RESOURCE_DIMENSION_BUFFER) return Abandon(t, "a texture mapped on a deferred context");
  D3D11_BUFFER_DESC d;
  static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
  const bool cb = (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
  if (d.ByteWidth > (cb ? kMaxCbBytes : kMaxMapBytes)) return Abandon(t, "a large buffer mapped");
  Pending* p = FindPending(t, r, sub);
  if (!p) {
    p = NewPending(t, r, sub);
    p->type = type;
  } else if (type == D3D11_MAP_WRITE_DISCARD) {
    p->type = type;  // (a NO_OVERWRITE after an unwritten DISCARD keeps the DISCARD)
  }
  p->update = false;
  p->open = true;
  p->cb = cb;
  p->game_ptr = mapped.pData;
  p->size = d.ByteWidth;
  t->dirty = true;
}

void BeforeUnmap(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub) {
  Twin* t = TwinOf(c);
  if (!t) return;
  Pending* p = FindPending(t, r, sub);
  if (!p || !p->open) return;
  p->open = false;
  if (!p->game_ptr) {
    Abandon(t, "a map without data");
    p->size = 0;
  }
  p->data.resize(p->size);
  if (p->size) memcpy(p->data.data(), p->game_ptr, p->size);
  if (!p->cb) {
    // Vertex or index data: written as it is, now.
    WriteTwin(t, *p, p->data.data());
    p->r->Release();
    p->r = nullptr;
    const size_t at = static_cast<size_t>(p - t->pending.data());
    std::swap(t->pending[at], t->pending[t->n_pending - 1]);
    --t->n_pending;
  }
}

void UpdateSubresource(ID3D11DeviceContext* c, ID3D11Resource* r, UINT sub, const D3D11_BOX* box, const void* data,
                       UINT row_pitch, UINT depth_pitch) {
  Twin* t = TwinOf(c);
  if (!t || !r) return;
  t->dirty = true;
  D3D11_RESOURCE_DIMENSION dim;
  r->GetType(&dim);
  if (dim == D3D11_RESOURCE_DIMENSION_BUFFER && !box && data) {
    D3D11_BUFFER_DESC d;
    static_cast<ID3D11Buffer*>(r)->GetDesc(&d);
    const bool cb = (d.BindFlags & D3D11_BIND_CONSTANT_BUFFER) != 0;
    const bool vb = (d.BindFlags & D3D11_BIND_VERTEX_BUFFER) != 0;
    if ((cb && d.ByteWidth <= kMaxCbBytes) || (vb && d.ByteWidth <= kMaxSpriteBytes)) {
      Pending* p = FindPending(t, r, sub);
      if (!p) p = NewPending(t, r, sub);
      p->update = true;
      p->open = false;
      p->cb = cb;
      p->size = d.ByteWidth;
      p->data.assign(static_cast<const uint8_t*>(data), static_cast<const uint8_t*>(data) + d.ByteWidth);
      return;
    }
  }
  // Anything else: as it is, now (the data is only valid during the call).
  if (Pending* p = FindPending(t, r, sub); p && !p->open) {
    WriteTwin(t, *p, p->data.data());
    p->r->Release();
    p->r = nullptr;
    const size_t at = static_cast<size_t>(p - t->pending.data());
    std::swap(t->pending[at], t->pending[t->n_pending - 1]);
    --t->n_pending;
  }
  const ModScope mod;
  t->ctx->UpdateSubresource(r, sub, box, data, row_pitch, depth_pitch);
}

void DeferredExecute(ID3D11DeviceContext* c, ID3D11CommandList* list, BOOL restore) {
  Twin* t = BeforeWork(c);
  if (!t) return;
  const ModScope mod;
  t->ctx->ExecuteCommandList(list, restore);  // the game's own list: not interpolated
}

void BeforeFinish(ID3D11DeviceContext* c, BOOL restore) {
  Twin* t = Find(c);
  if (!t) return;
  t->fresh_default = false;
  if (!t->dirty) {
    DropPending(t);
    return;
  }
  if (t->following && Live()) Flush(t, nullptr);
  DropPending(t);
  ID3D11CommandList* list = nullptr;
  HRESULT hr;
  {
    const ModScope mod;
    hr = t->ctx->FinishCommandList(restore, &list);
  }
  t->dirty = false;
  t->fresh_default = SUCCEEDED(hr) && !restore;
  const bool keep = SUCCEEDED(hr) && list && t->following && t->whole && Live() &&
                    t->epoch == g_epoch.load(std::memory_order_relaxed);
  if (keep) {
    t->finished = list;
  } else {
    if (list) list->Release();
    if (t->following) g_count.abandoned.fetch_add(1, std::memory_order_relaxed);
  }
}

void AfterFinish(ID3D11DeviceContext* c, BOOL restore, HRESULT hr, ID3D11CommandList* list) {
  Twin* t = Find(c);
  if (!t) return;
  bool kept = false;
  if (t->finished) {
    if (SUCCEEDED(hr) && list) {
      auto* holder = new TwinList(t->finished);
      holder->owner = t;
      holder->no = t->list_no;
      holder->made = g.tick.load(std::memory_order_relaxed);
      holder->hist0 = t->list_hist0;
      kept = SUCCEEDED(list->SetPrivateDataInterface(kTwinListGuid, holder));
      holder->Release();  // the game's list holds it now (or it is gone)
      if (kept) g_count.twins.fetch_add(1, std::memory_order_relaxed);
    } else {
      t->finished->Release();
    }
    t->finished = nullptr;
  }
  if (Live()) g_count.lists.fetch_add(1, std::memory_order_relaxed);
  // The next list is followed from its start: with restore = FALSE both contexts start from the default state; with
  // TRUE the twin keeps the state only if it repeated this whole list.
  const bool next = Live() && (!restore || (t->following && kept));
  if (!restore) ResetState(t);
  NewList(t);
  t->whole = true;
  t->epoch = g_epoch.load(std::memory_order_relaxed);
  if (next && !restore && !t->fresh_default) {
    const ModScope mod;
    t->ctx->ClearState();
    t->dirty = true;
  }
  t->following = next;
}

// ---- the immediate context ----------------------------------------------------------------------------------------

void ImmediateExecute(ID3D11CommandList* list, BOOL restore) {
  if (!list) return;
  IUnknown* u = nullptr;
  UINT size = sizeof(u);
  ID3D11CommandList* twin = nullptr;
  if (SUCCEEDED(list->GetPrivateData(kTwinListGuid, &size, &u)) && u) {
    auto* h = static_cast<TwinList*>(u);
    const uint32_t tick = g.tick.load(std::memory_order_relaxed);
    if (h->first_run == 0) {
      h->first_run = tick;
      const uint32_t late = tick - h->made;
      (late == 0 ? g_count.lists_same : late == 1 ? g_count.lists_next : g_count.lists_later)
          .fetch_add(1, std::memory_order_relaxed);
      if (h->hist0 != UINT32_MAX) {
        const uint32_t span = tick - h->hist0;
        (span == 1 ? g_count.span1 : span == 2 ? g_count.span2 : g_count.span_other)
            .fetch_add(1, std::memory_order_relaxed);
      }
      if (g_dlog_on.load(std::memory_order_relaxed)) {
        const std::lock_guard<std::mutex> lock(g_dlog_mutex);
        g_llog.push_back({h->owner, h->no, h->made, tick, h->hist0});
      }
    }
    if (h->first_run == tick) twin = h->twin;
    u->Release();
  }
  NewOp(Op::kList, list, twin).u[0] = restore;
  ++g_op_lists;
}

void ImmediateClear(ID3D11RenderTargetView* view, const FLOAT color[4]) {
  if (!view || !color) return;
  memcpy(NewOp(Op::kClearRtv, view, nullptr).f, color, sizeof(FLOAT) * 4);
}
void ImmediateClear(ID3D11DepthStencilView* view, UINT flags, FLOAT depth, UINT8 stencil) {
  if (!view) return;
  Op& o = NewOp(Op::kClearDsv, view, nullptr);
  o.u[0] = flags;
  o.u[1] = stencil;
  o.f[0] = depth;
}
void ImmediateClear(ID3D11UnorderedAccessView* view, const UINT values[4]) {
  if (!view || !values) return;
  memcpy(NewOp(Op::kClearUavUint, view, nullptr).u, values, sizeof(UINT) * 4);
}
void ImmediateClear(ID3D11UnorderedAccessView* view, const FLOAT values[4]) {
  if (!view || !values) return;
  memcpy(NewOp(Op::kClearUavFloat, view, nullptr).f, values, sizeof(FLOAT) * 4);
}
void ImmediateCopy(ID3D11Resource* dst, ID3D11Resource* src) {
  if (dst && src) NewOp(Op::kCopy, dst, src);
}
void ImmediateCopyRegion(ID3D11Resource* dst, UINT dst_sub, UINT x, UINT y, UINT z, ID3D11Resource* src,
                         UINT src_sub, const D3D11_BOX* box) {
  if (!dst || !src) return;
  Op& o = NewOp(Op::kCopyRegion, dst, src);
  o.u[0] = dst_sub;
  o.u[1] = x;
  o.u[2] = y;
  o.u[3] = z;
  o.u[4] = src_sub;
  if (box) o.box = *box;
  o.has_box = box != nullptr;
}
void ImmediateResolve(ID3D11Resource* dst, UINT dst_sub, ID3D11Resource* src, UINT src_sub, DXGI_FORMAT format) {
  if (!dst || !src) return;
  Op& o = NewOp(Op::kResolve, dst, src);
  o.u[0] = dst_sub;
  o.u[1] = src_sub;
  o.format = format;
}

void ImmediateWrite(const char* what) {
  if (g_op_lists && !g_imm_work) g_imm_work = what;
}

void ImmediateWork(const char* what) {
  if (!g_imm_work) g_imm_work = what;
}

const char* ReplayBlocker() {
  if (g_imm_work) return g_imm_work;
  return movie::Playing() ? "a movie (drawn by the mod)" : nullptr;
}
uint32_t ReplayLists() { return g_op_lists; }

void Replay() {
  ID3D11DeviceContext* c = g.imm;
  for (const Op& o : g_ops) {
    switch (o.kind) {
      case Op::kList:
        c->ExecuteCommandList(static_cast<ID3D11CommandList*>(o.b ? o.b : o.a), o.u[0]);
        break;
      case Op::kClearRtv:
        c->ClearRenderTargetView(static_cast<ID3D11RenderTargetView*>(o.a), o.f);
        break;
      case Op::kClearDsv:
        c->ClearDepthStencilView(static_cast<ID3D11DepthStencilView*>(o.a), o.u[0], o.f[0],
                                 static_cast<UINT8>(o.u[1]));
        break;
      case Op::kClearUavUint:
        c->ClearUnorderedAccessViewUint(static_cast<ID3D11UnorderedAccessView*>(o.a), o.u);
        break;
      case Op::kClearUavFloat:
        c->ClearUnorderedAccessViewFloat(static_cast<ID3D11UnorderedAccessView*>(o.a), o.f);
        break;
      case Op::kCopy:
        c->CopyResource(static_cast<ID3D11Resource*>(o.a), static_cast<ID3D11Resource*>(o.b));
        break;
      case Op::kCopyRegion:
        c->CopySubresourceRegion(static_cast<ID3D11Resource*>(o.a), o.u[0], o.u[1], o.u[2], o.u[3],
                                 static_cast<ID3D11Resource*>(o.b), o.u[4], o.has_box ? &o.box : nullptr);
        break;
      case Op::kResolve:
        c->ResolveSubresource(static_cast<ID3D11Resource*>(o.a), o.u[0], static_cast<ID3D11Resource*>(o.b), o.u[1],
                              o.format);
        break;
    }
  }
}

void ReleaseRuns() {
  for (Op& o : g_ops) {
    if (o.a) o.a->Release();
    if (o.b) o.b->Release();
  }
  g_ops.clear();
  g_op_lists = 0;
  g_imm_work = nullptr;
}

// ---- the tick's end ---------------------------------------------------------------------------------------------------

namespace {
// The tick's end: a sprite with no pair may still be one of the tick before that no sprite took (starting to move from
// rest, or moving since it appeared): its movement from that one is noted as a guess, and the next tick pairs it when
// it goes on like that (Fits). Which one: the same place in the draw order when the number of its image held (a list
// starting to scroll: the nearest would be the neighbour's row), otherwise the nearest pairs first (a group too large
// for that gets no guess).
void GuessSprites(const History& old, History* h, uint32_t tick) {
  struct Pr {
    float d;
    uint32_t a, b;
  };
  static std::vector<uint32_t> un, fr, pc;
  static std::vector<Pr> prs;
  static std::vector<uint8_t> taken;
  taken.assign(old.recs.size(), 0);
  auto free_old = [&](uint32_t i) { return !Used(old, i) && !taken[i]; };
  auto d2 = [](const SpriteState& a, const SpriteState& b) {
    return (a.cx - b.cx) * (a.cx - b.cx) + (a.cy - b.cy) * (a.cy - b.cy);
  };
  const float lim = kMaxJump * kMaxJump;
  for (const auto& [key, range] : h->index) {
    if (h->recs[range.first].seq == kNoSeq) continue;  // (not sprites)
    auto ip = old.index.find(key);
    if (ip == old.index.end()) continue;
    pc.clear();
    for (uint32_t i = ip->second.first; i < ip->second.first + ip->second.second; ++i) {
      if (old.recs[i].seq != kNoSeq) pc.push_back(i);
    }
    if (pc.empty()) continue;
    const uint32_t first = range.first, count = range.second;
    if (pc.size() == count) {
      for (uint32_t q = 0; q < count && q < pc.size(); ++q) {
        Rec& r = h->recs[first + q];
        const Rec& p = old.recs[pc[q]];
        if (!r.s.hist && r.n == p.n && free_old(pc[q]) && d2(r.s, p.s) < lim) {
          taken[pc[q]] = 1;
          r.s.mx = (r.s.cx - p.s.cx) / Gap(p, tick);
          r.s.my = (r.s.cy - p.s.cy) / Gap(p, tick);
        }
      }
      continue;
    }
    un.clear();
    fr.clear();
    prs.clear();
    for (uint32_t i = first; i < first + count; ++i) {
      if (!h->recs[i].s.hist) un.push_back(i);
    }
    for (const uint32_t i : pc) {
      if (free_old(i)) fr.push_back(i);
    }
    if (un.empty() || fr.empty() || un.size() * fr.size() > 65536) continue;
    for (const uint32_t a : un) {
      for (const uint32_t b : fr) {
        if (h->recs[a].n != old.recs[b].n) continue;
        const float d = d2(h->recs[a].s, old.recs[b].s);
        if (d < lim) prs.push_back({d, a, b});
      }
    }
    std::sort(prs.begin(), prs.end(), [](const Pr& x, const Pr& y) { return x.d < y.d; });
    static std::vector<uint8_t> guessed;
    guessed.assign(count, 0);
    for (const Pr& x : prs) {
      if (guessed[x.a - first] || taken[x.b]) continue;
      guessed[x.a - first] = taken[x.b] = 1;
      Rec& r = h->recs[x.a];
      const Rec& p = old.recs[x.b];
      r.s.mx = (r.s.cx - p.s.cx) / Gap(p, tick);
      r.s.my = (r.s.cy - p.s.cy) / Gap(p, tick);
    }
  }
}
}  // namespace

void EndTickHistory(uint32_t tick) {
  static std::vector<LocalRec> recs;
  static std::vector<float> floats;
  recs.clear();
  floats.clear();
  const size_t n = g_twin_count.load(std::memory_order_acquire);
  uint32_t sprites = 0;
  for (size_t i = 0; i < n; ++i) {
    Twin* t = g_twins[i];
    AcquireSRWLockExclusive(&t->lock);
    const uint32_t base = static_cast<uint32_t>(floats.size());
    for (const LocalRec& r : t->recs) {
      LocalRec x = r;
      x.first += base;
      x.seq = r.seq == kSprite ? sprites++ : kNoSeq;
      recs.push_back(x);
    }
    floats.insert(floats.end(), t->floats.begin(), t->floats.end());
    t->recs.clear();
    t->floats.clear();
    ReleaseSRWLockExclusive(&t->lock);
  }
  if (recs.empty()) {  // nothing recorded this tick: the tick before stays what the screen showed
    g_gen_of_tick[tick % 64].store(g_hist_gen.load(std::memory_order_relaxed), std::memory_order_relaxed);
    g_hist_tick.store(tick, std::memory_order_release);
    return;
  }

  // This tick's records, then the older ones of keys not drawn this tick.
  std::stable_sort(recs.begin(), recs.end(), [](const LocalRec& a, const LocalRec& b) { return a.key < b.key; });
  History* h = g_spare;
  h->index.clear();
  h->recs.clear();
  h->floats.clear();
  h->by_seq.assign(sprites, 0);
  for (size_t i = 0; i < recs.size();) {
    size_t j = i;
    const uint32_t first = static_cast<uint32_t>(h->recs.size());
    for (; j < recs.size() && recs[j].key == recs[i].key; ++j) {
      const LocalRec& r = recs[j];
      if (r.seq != kNoSeq) h->by_seq[r.seq] = static_cast<uint32_t>(h->recs.size());
      h->recs.push_back({r.key, r.tag, tick, static_cast<uint32_t>(h->floats.size()), r.n, r.seq, r.s});
      h->floats.insert(h->floats.end(), floats.begin() + r.first, floats.begin() + r.first + r.n);
    }
    h->index.emplace(recs[i].key, std::make_pair(first, static_cast<uint32_t>(j - i)));
    i = j;
  }
  h->by_tag.clear();
  for (uint32_t i = 0; i < h->recs.size(); ++i) {
    if (h->recs[i].seq != kNoSeq) h->by_tag[h->recs[i].tag].push_back(i);
  }
  const History& old = *g_hist;  // only this thread replaces it
  GuessSprites(old, h, tick);
  for (const auto& [key, range] : old.index) {
    if (h->index.count(key)) continue;
    if (tick - old.recs[range.first].tick > kMaxAge) continue;
    const uint32_t first = static_cast<uint32_t>(h->recs.size());
    for (uint32_t i = range.first; i < range.first + range.second; ++i) {
      Rec r = old.recs[i];
      r.seq = kNoSeq;  // (no longer in a tick's order)
      const uint32_t at = static_cast<uint32_t>(h->floats.size());
      h->floats.insert(h->floats.end(), old.floats.begin() + r.first, old.floats.begin() + r.first + r.n);
      r.first = at;
      h->recs.push_back(r);
    }
    h->index.emplace(key, std::make_pair(first, range.second));
  }
  h->used.assign(h->recs.size(), 0);
  h->moved.assign(2 * h->recs.size(), 0.f);
  AcquireSRWLockExclusive(&g_hist_lock);
  std::swap(g_hist, g_spare);
  ReleaseSRWLockExclusive(&g_hist_lock);
  const uint32_t gen = g_hist_gen.load(std::memory_order_relaxed) + 1;
  g_gen_of_tick[tick % 64].store(gen, std::memory_order_relaxed);
  g_hist_gen.store(gen, std::memory_order_release);
  g_hist_tick.store(tick, std::memory_order_release);
}

MirrorStats TakeStats() {
  MirrorStats s;
  s.lists = g_count.lists.exchange(0);
  s.twins = g_count.twins.exchange(0);
  s.abandoned = g_count.abandoned.exchange(0);
  s.draws = g_count.draws.exchange(0);
  s.lerped = g_count.lerped.exchange(0);
  s.sprites = g_count.sprites.exchange(0);
  s.sprites_lerped = g_count.sprites_lerped.exchange(0);
  s.unpaired = g_count.unpaired.exchange(0);
  s.shifted = g_count.shifted.exchange(0);
  s.steps = g_count.steps.exchange(0);
  s.draws_new = g_count.draws_new.exchange(0);
  s.jumps = g_count.jumps.exchange(0);
  s.gap2 = g_count.gap2.exchange(0);
  s.gap3 = g_count.gap3.exchange(0);
  s.lists_same = g_count.lists_same.exchange(0);
  s.lists_next = g_count.lists_next.exchange(0);
  s.lists_later = g_count.lists_later.exchange(0);
  s.repaired = g_count.repaired.exchange(0);
  s.late = g_count.late.exchange(0);
  s.late_settled = g_count.late_settled.exchange(0);
  s.late_paired = g_count.late_paired.exchange(0);
  s.late3d = g_late3d_count.exchange(0);
  s.late3d_placed = g_late3d_placed.exchange(0);
  s.late3d_moving = g_late3d_moving.exchange(0);
  s.span1 = g_count.span1.exchange(0);
  s.span2 = g_count.span2.exchange(0);
  s.span_other = g_count.span_other.exchange(0);
  s.last_abandon = g_last_abandon.exchange("");
  return s;
}

}  // namespace nr::fg
