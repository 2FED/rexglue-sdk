#pragma once
/**
 * M11 l113 (KI-085): the admission of the verify occlusion queries (the draw
 * extent verify, d3d12_draw_extent_from_rect_verify, and the transfer elision
 * verify, d3d12_transfer_elide_full_overwrite_verify).
 *
 * Every candidate draw asks once. It is measured when
 *   - it is the Nth candidate (every: 1 = all, 4 = every fourth),
 *   - the frame has not used its query budget (0 = unlimited), and
 *   - the query ring has a free slot: fewer than `capacity` queries are in
 *     flight (allocated and not yet collected), so a slot is never reused
 *     before its result was read (the slots are a FIFO ring).
 * Otherwise it is skipped and counted (sampled out, budget, ring). The verify
 * then degrades to a sample instead of adding unbounded GPU work.
 *
 * Pure: no SDK types, unit-tested in verify_query_budget_test.cpp.
 */

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::graphics {

struct VerifyQueryCounters {
  uint64_t candidates = 0;
  uint64_t granted = 0;
  uint64_t sampled_out = 0;  // not the Nth candidate
  uint64_t budget = 0;       // the frame's budget was used up
  uint64_t ring = 0;         // the query ring was full (nothing unresolved is reused)
};

class VerifyQueryBudget {
 public:
  static constexpr uint32_t kMaxEvery = 1024;

  // Settings for the following candidates (read per frame from cvars).
  void Configure(uint32_t every, uint32_t frame_budget) {
    every_ = std::clamp<uint32_t>(every, 1, kMaxEvery);
    frame_budget_ = frame_budget;
  }
  uint32_t every() const { return every_; }
  uint32_t frame_budget() const { return frame_budget_; }

  // A candidate of frame `frame` with `in_flight` queries outstanding in a ring
  // of `capacity` slots: whether to measure it (then one query is used).
  bool Request(uint64_t frame, size_t in_flight, size_t capacity) {
    if (frame != frame_) {
      frame_ = frame;
      frame_used_ = 0;
    }
    ++counters_.candidates;
    if ((candidate_index_++ % every_) != 0) {
      ++counters_.sampled_out;
      return false;
    }
    if (frame_budget_ && frame_used_ >= frame_budget_) {
      ++counters_.budget;
      return false;
    }
    if (in_flight >= capacity) {
      ++counters_.ring;
      return false;
    }
    ++frame_used_;
    ++counters_.granted;
    return true;
  }
  uint32_t frame_used() const { return frame_used_; }

  const VerifyQueryCounters& counters() const { return counters_; }
  VerifyQueryCounters TakeCounters() {
    const VerifyQueryCounters c = counters_;
    counters_ = VerifyQueryCounters();
    return c;
  }

 private:
  uint32_t every_ = 1;
  uint32_t frame_budget_ = 0;
  uint64_t frame_ = UINT64_MAX;
  uint32_t frame_used_ = 0;
  uint64_t candidate_index_ = 0;
  VerifyQueryCounters counters_;
};

// " vq=every:,budget:,cand:,granted:,sampled_out:,over_budget:,ring_full:"
inline std::string FormatVerifyQueryFields(const char* name, const VerifyQueryBudget& budget,
                                           const VerifyQueryCounters& c) {
  return fmt::format(
      " {}=every:{},budget:{},cand:{},granted:{},sampled_out:{},over_budget:{},"
      "ring_full:{}",
      name, budget.every(), budget.frame_budget(), c.candidates, c.granted, c.sampled_out, c.budget,
      c.ring);
}

}  // namespace rex::graphics
