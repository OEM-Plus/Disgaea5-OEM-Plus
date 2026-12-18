#pragma once
// A fixed-size table from pointer to pointer for lookups on every hooked call: Find runs on any thread without a
// lock; Insert and Erase are made under the caller's own lock. An erased slot stays behind as a marker that lookups
// pass over and Insert reuses.

#include <atomic>
#include <cstddef>
#include <cstdint>

namespace nr {

template <size_t N>
class PtrTable {
  static_assert(N >= 16 && (N & (N - 1)) == 0, "N: a power of two");

 public:
  void* Find(const void* key) const {
    for (size_t i = Hash(key), n = 0; n < N; ++n, i = (i + 1) & (N - 1)) {
      const void* k = keys_[i].load(std::memory_order_acquire);
      if (k == key) return vals_[i].load(std::memory_order_acquire);
      if (!k) return nullptr;
    }
    return nullptr;
  }

  // False when the table is full.
  bool Insert(const void* key, void* value) {
    size_t slot = N;
    for (size_t i = Hash(key), n = 0; n < N; ++n, i = (i + 1) & (N - 1)) {
      const void* k = keys_[i].load(std::memory_order_relaxed);
      if (k == key) {
        vals_[i].store(value, std::memory_order_release);
        return true;
      }
      if (k == Erased() && slot == N) slot = i;
      if (!k) {
        if (slot == N) slot = i;
        break;
      }
    }
    if (slot == N) return false;
    vals_[slot].store(value, std::memory_order_release);
    keys_[slot].store(key, std::memory_order_release);
    ++count_;
    return true;
  }

  void Erase(const void* key) {
    for (size_t i = Hash(key), n = 0; n < N; ++n, i = (i + 1) & (N - 1)) {
      const void* k = keys_[i].load(std::memory_order_relaxed);
      if (k == key) {
        keys_[i].store(Erased(), std::memory_order_release);
        vals_[i].store(nullptr, std::memory_order_release);
        --count_;
        return;
      }
      if (!k) return;
    }
  }

  size_t Count() const { return count_; }  // (under the caller's lock)

 private:
  static const void* Erased() { return reinterpret_cast<const void*>(uintptr_t{1}); }
  static size_t Hash(const void* p) {
    uint64_t x = reinterpret_cast<uintptr_t>(p);
    x ^= x >> 33;
    x *= 0xff51afd7ed558ccdULL;
    x ^= x >> 33;
    return static_cast<size_t>(x) & (N - 1);
  }

  std::atomic<const void*> keys_[N]{};
  std::atomic<void*> vals_[N]{};
  size_t count_ = 0;
};

}  // namespace nr
