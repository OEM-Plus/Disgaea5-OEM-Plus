#pragma once

#include <cstdint>

namespace nr::stats {

constexpr int kHistory = 240;

struct Snapshot {
  float frame_ms[kHistory] = {};  // ring buffer of Present-to-Present intervals
  int head = 0;                   // index of the oldest sample
  float avg_ms = 0.0f;            // over the whole history
  float max_ms = 0.0f;
  uint32_t draws = 0;             // in the last completed frame
  uint32_t dispatches = 0;
  uint64_t frame_index = 0;
};

void CountDraw();
void CountDispatch();

// Draw calls made while paused (our own overlay) are not counted.
void SetPaused(bool paused);

// Closes the current frame. Called once per game Present.
void OnPresent();

const Snapshot& Get();

}  // namespace nr::stats
