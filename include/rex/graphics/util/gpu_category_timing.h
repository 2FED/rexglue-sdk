/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l105 GPU time by category
 */

#pragma once

// M11 l105: pure helpers of the GPU time by category measurement (no globals,
// no OS or D3D12 calls); unit-tested in
// tests/unit/graphics/gpu_category_timing_test.cpp.
//
// d3d12_gpu_category_timing (default off, a measurement switch: timestamp
// queries inside a command list can perturb the driver) splits the GPU time
// of the command processor's own command lists (the gpu_busy_ms of
// MCLA_PERF_SPLIT) by what the commands do. Every recording site sets a
// *pending* category (GpuCatScope in the command processor; nested scopes
// restore the previous one). A timestamp is written into the deferred command
// list only in front of the first command recorded under a category that
// differs from the category of the previous timestamp of the submission, so a
// scope that records nothing costs no query, and consecutive commands of one
// category share one segment. The GPU time between two consecutive
// timestamps of a submission belongs to the category of the first of them;
// the last segment of a submission ends at a closing timestamp written after
// the list's last command. A category change therefore closes the previous
// segment: the segments of a list never overlap and their sum is the span
// from the first category timestamp to the end of the list.
//
// The query heap is a ring of kCapacity timestamps. The timestamps of one
// submission are contiguous in the ring (modulo its size) and resolved at the
// end of the submission; a submission's slots are released when its fence
// has passed (Collect). A frame may use at most kFrameBudget timestamps; a
// frame that would need more (or finds the ring full) stops writing
// timestamps and is dropped as a whole (dropped_frames), and the sampling
// interval doubles (every, at most kMaxEvery): only every Nth frame is then
// measured. Times are reported per sampled frame (ms_pf); `scale` =
// frames / sampled_frames converts a per-sampled-frame value into the
// window total.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

namespace rex::graphics {

enum class GpuCat : uint8_t {
  kOther,               // anything outside the scopes below
  kDraw1x,              // guest draws (and their state / barriers), 1x MSAA RT
  kDraw2x,              // guest draws, 2x MSAA
  kDraw4x,              // guest draws, 4x MSAA
  kResolveDump,         // resolve: render targets dumped into the EDRAM buffer
  kResolveCopy,         // resolve: the copy dispatch into the (scaled) resolve memory
  kResolveClear,        // resolve: the clear of the source render targets
  kTransferColor,       // ownership transfer into a colour render target
  kTransferDepth,       // ownership transfer into depth (incl. host depth store)
  kTransferStencilBit,  // the per-bit stencil passes of a depth transfer
  kTextureLoad,         // texture loads / untiling (compute and copies)
  kSharedMemoryUpload,  // shared-memory uploads (CopyBufferRegion into the 512 MB buffer)
  kReadbackCopy,        // read-back copies (resolve read-back, memexport read-back)
  kGuestOutput,         // the guest-output refresh at the swap (gamma, FXAA)
  kCount,
};
inline constexpr size_t kGpuCatCount = size_t(GpuCat::kCount);
inline constexpr std::array<std::string_view, kGpuCatCount> kGpuCatNames = {
    "other",      "draw1x",     "draw2x",       "draw4x",   "res_dump",   "res_copy", "res_clear",
    "xfer_color", "xfer_depth", "xfer_stencil", "tex_load", "shm_upload", "readback", "output",
};

// The draw category of a guest MSAA sample count (xenos::MsaaSamples: 0 = 1x,
// 1 = 2x, 2 = 4x).
constexpr GpuCat GpuCatForDrawMsaa(uint32_t msaa_samples_log2) {
  return msaa_samples_log2 == 0   ? GpuCat::kDraw1x
         : msaa_samples_log2 == 1 ? GpuCat::kDraw2x
                                  : GpuCat::kDraw4x;
}

// ResourceBarrier classes (counted always, not only with the timing on).
enum class GpuBarrierClass : uint8_t {
  kSharedMemoryCopyDest,        // the shared-memory buffer to or from COPY_DEST
  kRenderTargetShaderResource,  // RENDER_TARGET / DEPTH_* to or from a shader resource
  kOther,
  kCount,
};
inline constexpr size_t kGpuBarrierClassCount = size_t(GpuBarrierClass::kCount);
inline constexpr std::array<std::string_view, kGpuBarrierClassCount> kGpuBarrierClassNames = {
    "shm_copy", "rt_sr", "other"};

// D3D12_RESOURCE_STATES bits used by the classification (the values of
// d3d12.h; static_assert'ed against it in command_processor.cpp).
inline constexpr uint32_t kGpuStateRenderTarget = 0x4;
inline constexpr uint32_t kGpuStateDepthWrite = 0x10;
inline constexpr uint32_t kGpuStateDepthRead = 0x20;
inline constexpr uint32_t kGpuStateNonPixelShaderResource = 0x40;
inline constexpr uint32_t kGpuStatePixelShaderResource = 0x80;
inline constexpr uint32_t kGpuStateCopyDest = 0x400;

constexpr GpuBarrierClass ClassifyGpuBarrier(bool transition, bool shared_memory_buffer,
                                             uint32_t before, uint32_t after) {
  if (!transition) {
    return GpuBarrierClass::kOther;
  }
  if (shared_memory_buffer && ((before | after) & kGpuStateCopyDest)) {
    return GpuBarrierClass::kSharedMemoryCopyDest;
  }
  constexpr uint32_t rt = kGpuStateRenderTarget | kGpuStateDepthWrite | kGpuStateDepthRead;
  constexpr uint32_t sr = kGpuStateNonPixelShaderResource | kGpuStatePixelShaderResource;
  if (((before & rt) && (after & sr)) || ((before & sr) && (after & rt))) {
    return GpuBarrierClass::kRenderTargetShaderResource;
  }
  return GpuBarrierClass::kOther;
}

// The class of one ResourceBarrier call: the first present of shm_copy,
// rt_sr, other.
constexpr GpuBarrierClass GpuBarrierCallClass(bool any_shared_memory, bool any_render_target) {
  return any_shared_memory   ? GpuBarrierClass::kSharedMemoryCopyDest
         : any_render_target ? GpuBarrierClass::kRenderTargetShaderResource
                             : GpuBarrierClass::kOther;
}

// Monotonic counters (always on; the line reports their window deltas).
struct GpuCatCounters {
  // Ownership transfers: Transfer entries by destination kind, transfer draws
  // (all passes), the stencil-bit passes among them and the merged transfer
  // invocations that needed them, host depth store dispatches.
  uint64_t transfers_color = 0;
  uint64_t transfers_depth = 0;
  uint64_t transfer_draws = 0;
  uint64_t stencil_bit_passes = 0;
  uint64_t stencil_bit_transfers = 0;
  uint64_t host_depth_stores = 0;
  // Resolves (IssueCopy with a non-empty area) and their parts; the resolved
  // copy rectangles by source MSAA and their host samples
  // (width x height x draw scale x samples).
  uint64_t resolves = 0;
  uint64_t resolve_dumps = 0;
  uint64_t resolve_copies = 0;
  uint64_t resolve_clears = 0;
  std::array<uint64_t, 3> resolves_msaa{};
  uint64_t resolve_samples = 0;
  // ResourceBarrier calls and entries by class.
  std::array<uint64_t, kGpuBarrierClassCount> barrier_calls{};
  std::array<uint64_t, kGpuBarrierClassCount> barrier_entries{};
  // Pipeline state switches: guest pipelines and external (compute,
  // transfers, clears, resolves).
  uint64_t pso_guest = 0;
  uint64_t pso_external = 0;
  // Guest draws by render-target MSAA and the "shaded samples" proxy: the
  // host scissor area x samples of every draw (an upper bound of the pixels
  // a draw can touch).
  std::array<uint64_t, 3> draws_msaa{};
  uint64_t scissor_samples = 0;
};

// Accumulated GPU time of the measured (sampled, not dropped) frames.
struct GpuCatTimes {
  std::array<uint64_t, kGpuCatCount> ticks{};
  std::array<uint64_t, kGpuCatCount> segments{};
  uint64_t sampled_frames = 0;
  uint64_t dropped_frames = 0;
  uint64_t timestamps = 0;
  uint64_t submissions = 0;

  void Add(const GpuCatTimes& o) {
    for (size_t i = 0; i < kGpuCatCount; ++i) {
      ticks[i] += o.ticks[i];
      segments[i] += o.segments[i];
    }
    sampled_frames += o.sampled_frames;
    dropped_frames += o.dropped_frames;
    timestamps += o.timestamps;
    submissions += o.submissions;
  }
};

// The ring allocation, sampling and accumulation (command processor thread).
class GpuCatRecorder {
 public:
  static constexpr uint32_t kNoSlot = UINT32_MAX;
  static constexpr uint32_t kCapacity = 32768;
  static constexpr uint32_t kFrameBudget = 8192;
  static constexpr uint32_t kMaxEvery = 64;
  static constexpr uint8_t kNoCategory = 0xFF;

  struct Batch {
    uint64_t submission = 0;
    uint32_t first = 0;
    uint32_t count = 0;  // including the closing timestamp; 0 = nothing to resolve
    uint32_t closing = kNoSlot;
    bool frame_end = false;
    bool sampled = false;
    bool overflow = false;  // the frame (at its end) ran out of slots or budget
  };

  explicit GpuCatRecorder(uint32_t capacity = kCapacity, uint32_t frame_budget = kFrameBudget)
      : capacity_(std::clamp<uint32_t>(capacity, 4, kCapacity)), frame_budget_(frame_budget) {
    labels_.fill(kNoCategory);
  }

  uint32_t capacity() const { return capacity_; }
  uint32_t frame_budget() const { return frame_budget_; }
  uint32_t every() const { return every_; }
  uint32_t used() const { return used_; }
  bool frame_sampled() const { return frame_sampled_; }

  // Frame open: whether this frame is measured (enabled latched for the frame).
  bool BeginFrame(bool enabled, uint32_t min_every) {
    frame_overflow_ = false;
    frame_slots_ = 0;
    if (!enabled) {
      frame_sampled_ = false;
      every_ = 1;
      frame_index_ = 0;
      return false;
    }
    min_every = std::clamp<uint32_t>(min_every, 1, kMaxEvery);
    if (every_ < min_every) {
      every_ = min_every;
    }
    frame_sampled_ = (frame_index_++ % every_) == 0;
    return frame_sampled_;
  }

  void BeginSubmission() {
    recorded_ = kNoCategory;
    sub_first_ = next_;
    sub_count_ = 0;
  }

  GpuCat pending() const { return pending_; }
  void SetPending(GpuCat category) { pending_ = category; }

  // Before a command is written: the slot to write a timestamp to, or kNoSlot.
  uint32_t OnCommand() {
    if (!frame_sampled_ || frame_overflow_ || recorded_ == uint8_t(pending_)) {
      return kNoSlot;
    }
    // One slot is kept for the closing timestamp of the submission.
    if (used_ + 2 > capacity_ || frame_slots_ + 2 > frame_budget_) {
      frame_overflow_ = true;
      return kNoSlot;
    }
    uint32_t slot = next_;
    next_ = (next_ + 1) % capacity_;
    labels_[slot] = uint8_t(pending_);
    recorded_ = uint8_t(pending_);
    ++used_;
    ++sub_count_;
    ++frame_slots_;
    return slot;
  }

  // Submission end: allocates the closing slot when the submission wrote a
  // timestamp. A frame end also adapts the sampling interval.
  Batch EndSubmission(bool frame_end, uint64_t submission) {
    Batch batch;
    batch.submission = submission;
    batch.first = sub_first_;
    batch.frame_end = frame_end;
    batch.sampled = frame_sampled_;
    if (sub_count_) {
      uint32_t slot = next_;
      next_ = (next_ + 1) % capacity_;
      labels_[slot] = kNoCategory;
      ++used_;
      ++frame_slots_;
      batch.count = sub_count_ + 1;
      batch.closing = slot;
    }
    batch.overflow = frame_overflow_;
    if (frame_end && frame_sampled_ && frame_overflow_) {
      every_ = std::min(every_ * 2, kMaxEvery);
    }
    recorded_ = kNoCategory;
    sub_count_ = 0;
    sub_first_ = next_;
    if (frame_end) {
      frame_sampled_ = false;
    }
    return batch;
  }

  // The contiguous slot ranges of a batch: {first, count} pairs (second
  // count 0 when the batch does not wrap).
  std::array<std::pair<uint32_t, uint32_t>, 2> Ranges(const Batch& batch) const {
    uint32_t head = std::min(batch.count, capacity_ - batch.first);
    return {{{batch.first, head}, {0u, batch.count - head}}};
  }

  // A completed batch: `ticks_by_slot[slot]` is the resolved timestamp of
  // every slot of the batch. Frames are added to `times` at their end.
  void Collect(const Batch& batch, const uint64_t* ticks_by_slot, GpuCatTimes& times) {
    for (uint32_t i = 0; i + 1 < batch.count; ++i) {
      uint32_t cur = (batch.first + i) % capacity_;
      uint32_t nxt = (batch.first + i + 1) % capacity_;
      uint8_t label = labels_[cur];
      if (label < kGpuCatCount && ticks_by_slot[nxt] >= ticks_by_slot[cur]) {
        frame_.ticks[label] += ticks_by_slot[nxt] - ticks_by_slot[cur];
        ++frame_.segments[label];
      }
    }
    if (batch.count) {
      frame_.timestamps += batch.count;
      ++frame_.submissions;
      used_ -= std::min(used_, batch.count);
    }
    if (batch.frame_end) {
      if (batch.sampled) {
        if (batch.overflow) {
          ++times.dropped_frames;
        } else {
          frame_.sampled_frames = 1;
          times.Add(frame_);
        }
      }
      frame_ = {};
    }
  }

 private:
  uint32_t capacity_;
  uint32_t frame_budget_;
  std::array<uint8_t, kCapacity> labels_{};
  uint32_t next_ = 0;
  uint32_t used_ = 0;
  uint32_t sub_first_ = 0;
  uint32_t sub_count_ = 0;
  uint32_t frame_slots_ = 0;
  uint64_t frame_index_ = 0;
  uint32_t every_ = 1;
  bool frame_sampled_ = false;
  bool frame_overflow_ = false;
  GpuCat pending_ = GpuCat::kOther;
  uint8_t recorded_ = kNoCategory;
  GpuCatTimes frame_;
};

struct GpuCatLineOptions {
  bool enabled = false;
  uint32_t every = 1;
  uint64_t frequency = 0;    // timestamp ticks per second (0: unknown)
  uint64_t frames = 0;       // frames of the window (MCLA_PERF_SPLIT frames)
  uint64_t gpu_busy_us = 0;  // gpu_busy of the window (MCLA_PERF_SPLIT)
};

inline uint64_t GpuCatDelta(uint64_t current, uint64_t previous) {
  return current >= previous ? current - previous : 0;
}

// ms per sampled frame of a tick delta.
inline double GpuCatMsPerFrame(uint64_t ticks, uint64_t frequency, uint64_t frames) {
  if (!frequency || !frames) {
    return 0.0;
  }
  return double(ticks) * 1000.0 / double(frequency) / double(frames);
}

inline std::string FormatGpuCatConfigLine(bool enabled, uint32_t min_every, uint32_t capacity,
                                          uint32_t budget, uint64_t frequency, uint64_t frame) {
  return fmt::format(
      "MCLA_GPU_CAT v=1 kind=config enabled={} min_every={} capacity={} budget={} freq={} "
      "frame={}",
      uint32_t(enabled), min_every, capacity, budget, frequency, frame);
}

// One line per perf-split window (reason and seq as MCLA_PERF_SPLIT).
inline std::string FormatGpuCatLine(std::string_view reason, uint64_t seq, const GpuCatTimes& t0,
                                    const GpuCatTimes& t1, const GpuCatCounters& c0,
                                    const GpuCatCounters& c1, const GpuCatLineOptions& o) {
  const uint64_t sampled = GpuCatDelta(t1.sampled_frames, t0.sampled_frames);
  const uint64_t dropped = GpuCatDelta(t1.dropped_frames, t0.dropped_frames);
  const uint64_t timestamps = GpuCatDelta(t1.timestamps, t0.timestamps);
  uint64_t sum_ticks = 0;
  for (size_t i = 0; i < kGpuCatCount; ++i) {
    sum_ticks += GpuCatDelta(t1.ticks[i], t0.ticks[i]);
  }
  const double scale = sampled ? double(o.frames) / double(sampled) : 0.0;
  const double busy_ms_pf = o.frames ? double(o.gpu_busy_us) / 1000.0 / double(o.frames) : 0.0;
  std::string line = fmt::format(
      "MCLA_GPU_CAT v=1 reason={} seq={} enabled={} every={} frames={} sampled_frames={} "
      "dropped_frames={} scale={:.2f} submissions={} ts_pf={:.1f} busy_ms_pf={:.3f} "
      "sum_ms_pf={:.3f} ms_pf=",
      reason, seq, uint32_t(o.enabled), o.every, o.frames, sampled, dropped, scale,
      GpuCatDelta(t1.submissions, t0.submissions),
      sampled ? double(timestamps) / double(sampled) : 0.0, busy_ms_pf,
      GpuCatMsPerFrame(sum_ticks, o.frequency, sampled));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < kGpuCatCount; ++i) {
    fmt::format_to(out, "{}{}:{:.3f}", i ? "," : "", kGpuCatNames[i],
                   GpuCatMsPerFrame(GpuCatDelta(t1.ticks[i], t0.ticks[i]), o.frequency, sampled));
  }
  line += " segs=";
  for (size_t i = 0; i < kGpuCatCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kGpuCatNames[i],
                   GpuCatDelta(t1.segments[i], t0.segments[i]));
  }
  auto d = [](uint64_t a, uint64_t b) { return GpuCatDelta(a, b); };
  fmt::format_to(out,
                 " xfer=color:{},depth:{},draws:{},stencil_bit_passes:{},stencil_bit_xfers:{},"
                 "host_depth_store:{}",
                 d(c1.transfers_color, c0.transfers_color),
                 d(c1.transfers_depth, c0.transfers_depth), d(c1.transfer_draws, c0.transfer_draws),
                 d(c1.stencil_bit_passes, c0.stencil_bit_passes),
                 d(c1.stencil_bit_transfers, c0.stencil_bit_transfers),
                 d(c1.host_depth_stores, c0.host_depth_stores));
  fmt::format_to(
      out, " res=n:{},dump:{},copy:{},clear:{},1x:{},2x:{},4x:{},samples:{}",
      d(c1.resolves, c0.resolves), d(c1.resolve_dumps, c0.resolve_dumps),
      d(c1.resolve_copies, c0.resolve_copies), d(c1.resolve_clears, c0.resolve_clears),
      d(c1.resolves_msaa[0], c0.resolves_msaa[0]), d(c1.resolves_msaa[1], c0.resolves_msaa[1]),
      d(c1.resolves_msaa[2], c0.resolves_msaa[2]), d(c1.resolve_samples, c0.resolve_samples));
  line += " bar_calls=";
  for (size_t i = 0; i < kGpuBarrierClassCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kGpuBarrierClassNames[i],
                   d(c1.barrier_calls[i], c0.barrier_calls[i]));
  }
  line += " bar_entries=";
  for (size_t i = 0; i < kGpuBarrierClassCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kGpuBarrierClassNames[i],
                   d(c1.barrier_entries[i], c0.barrier_entries[i]));
  }
  fmt::format_to(out, " pso=guest:{},external:{} draws=1x:{},2x:{},4x:{} scissor_samples={}",
                 d(c1.pso_guest, c0.pso_guest), d(c1.pso_external, c0.pso_external),
                 d(c1.draws_msaa[0], c0.draws_msaa[0]), d(c1.draws_msaa[1], c0.draws_msaa[1]),
                 d(c1.draws_msaa[2], c0.draws_msaa[2]), d(c1.scissor_samples, c0.scissor_samples));
  return line;
}

// ---------------------------------------------------------------------------
// Tiling audit (l105, always on, cheap): how the game draws a frame. Every
// rasterizing guest draw reports its EDRAM surface configuration (surface
// pitch, MSAA, colour 0 base, depth base: all in guest units) and its window
// offset (PA_SC_WINDOW_OFFSET, raw); the caller reports only draws whose key
// differs from the previous draw's. Per frame: the distinct configurations,
// the distinct window offsets (a tiled frame draws the same surface at two or
// more offsets) and the configuration changes; summed per window.
// ---------------------------------------------------------------------------

struct GpuSurfKey {
  uint64_t surface = 0;  // pitch | msaa << 14 | colour base << 16 | depth base << 28
  uint32_t window_offset = 0;
  bool operator==(const GpuSurfKey& o) const {
    return surface == o.surface && window_offset == o.window_offset;
  }
};

constexpr GpuSurfKey MakeGpuSurfKey(uint32_t pitch, uint32_t msaa_log2, uint32_t color_base,
                                    uint32_t depth_base, uint32_t window_offset_raw) {
  return {uint64_t(pitch & 0x3FFF) | (uint64_t(msaa_log2 & 0x3) << 14) |
              (uint64_t(color_base & 0xFFF) << 16) | (uint64_t(depth_base & 0xFFF) << 28),
          window_offset_raw};
}

struct GpuSurfCounters {
  uint64_t frames = 0;
  uint64_t keys_sum = 0;
  uint64_t keys_max = 0;  // within the window (reset by the line)
  uint64_t offsets_sum = 0;
  uint64_t offsets_max = 0;          // within the window (reset by the line)
  uint64_t multi_offset_frames = 0;  // frames with two or more window offsets
  uint64_t changes = 0;
  uint64_t overflow = 0;    // keys beyond kMaxKeys in a frame (not distinguished)
  uint64_t rect_draws = 0;  // rectangle-list draws (the game's clear / full-screen quads)
  uint64_t rect_full = 0;   // of those, with a scissor covering the surface pitch
  uint64_t swaps = 0;
  uint32_t swap_width = 0;  // the last guest front buffer
  uint32_t swap_height = 0;
};

class GpuSurfaceAudit {
 public:
  static constexpr size_t kMaxKeys = 32;

  // A draw whose key differs from the previous draw's.
  void OnKeyChange(const GpuSurfKey& key) {
    ++counters_.changes;
    bool found = false;
    for (size_t i = 0; i < key_count_; ++i) {
      if (keys_[i] == key) {
        found = true;
        break;
      }
    }
    if (!found) {
      if (key_count_ < kMaxKeys) {
        keys_[key_count_++] = key;
      } else {
        ++counters_.overflow;
      }
    }
  }

  // M11 l107: one issued guest draw with the current key (window table of
  // draws per surface key and window offset: draws per tile).
  void OnDraw(const GpuSurfKey& key) {
    if (draw_last_ < draw_key_count_ && draw_keys_[draw_last_] == key) {
      ++draw_counts_[draw_last_];
      return;
    }
    for (size_t i = 0; i < draw_key_count_; ++i) {
      if (draw_keys_[i] == key) {
        draw_last_ = i;
        ++draw_counts_[i];
        return;
      }
    }
    if (draw_key_count_ < kMaxKeys) {
      draw_last_ = draw_key_count_++;
      draw_keys_[draw_last_] = key;
      draw_counts_[draw_last_] = 1;
      return;
    }
    ++draw_overflow_;
  }
  // " draws_by_key=<key>:<draws>;...(top n by draws) draws_overflow=<n>" for
  // the window; resets the table.
  std::string TakeDrawsByKeyField(size_t top) {
    std::array<size_t, kMaxKeys> order;
    for (size_t i = 0; i < draw_key_count_; ++i) {
      order[i] = i;
    }
    std::sort(order.begin(), order.begin() + draw_key_count_, [this](size_t a, size_t b) {
      if (draw_counts_[a] != draw_counts_[b]) {
        return draw_counts_[a] > draw_counts_[b];
      }
      return a < b;
    });
    std::string field = " draws_by_key=";
    const size_t n = std::min(top, draw_key_count_);
    for (size_t i = 0; i < n; ++i) {
      field += fmt::format("{}{}:{}", i ? ";" : "", FormatGpuSurfKeyText(draw_keys_[order[i]]),
                           draw_counts_[order[i]]);
    }
    if (!n) {
      field += "none";
    }
    field += fmt::format(" draw_keys={} draws_overflow={}", draw_key_count_, draw_overflow_);
    draw_key_count_ = 0;
    draw_last_ = 0;
    draw_overflow_ = 0;
    return field;
  }

  void OnRectDraw(bool full) {
    ++counters_.rect_draws;
    counters_.rect_full += full ? 1 : 0;
  }

  void OnSwap(uint32_t width, uint32_t height) {
    ++counters_.swaps;
    counters_.swap_width = width;
    counters_.swap_height = height;
  }

  void EndFrame() {
    uint64_t offsets = 0;
    for (size_t i = 0; i < key_count_; ++i) {
      bool seen = false;
      for (size_t j = 0; j < i; ++j) {
        if (keys_[j].window_offset == keys_[i].window_offset) {
          seen = true;
          break;
        }
      }
      offsets += seen ? 0 : 1;
    }
    ++counters_.frames;
    counters_.keys_sum += key_count_;
    counters_.keys_max = std::max<uint64_t>(counters_.keys_max, key_count_);
    counters_.offsets_sum += offsets;
    counters_.offsets_max = std::max(counters_.offsets_max, offsets);
    counters_.multi_offset_frames += offsets >= 2 ? 1 : 0;
    last_keys_ = keys_;
    last_key_count_ = key_count_;
    key_count_ = 0;
  }

  const GpuSurfCounters& counters() const { return counters_; }
  // The maxima are per window.
  void ResetWindowMaxima() {
    counters_.keys_max = 0;
    counters_.offsets_max = 0;
  }
  const std::array<GpuSurfKey, kMaxKeys>& last_keys() const { return last_keys_; }
  size_t last_key_count() const { return last_key_count_; }

 private:
  GpuSurfCounters counters_;
  std::array<GpuSurfKey, kMaxKeys> keys_{};
  size_t key_count_ = 0;
  std::array<GpuSurfKey, kMaxKeys> last_keys_{};
  size_t last_key_count_ = 0;
  std::array<GpuSurfKey, kMaxKeys> draw_keys_{};
  std::array<uint64_t, kMaxKeys> draw_counts_{};
  size_t draw_key_count_ = 0;
  size_t draw_last_ = 0;
  uint64_t draw_overflow_ = 0;

  static std::string FormatGpuSurfKeyText(const GpuSurfKey& k);
};

// "p<pitch>m<samples>c<colour base>d<depth base>o<x>,<y>" (window offset signed).
inline std::string FormatGpuSurfKey(const GpuSurfKey& k) {
  auto sext15 = [](uint32_t v) { return int32_t(v << 17) >> 17; };
  return fmt::format("p{}m{}c{}d{}o{},{}", uint32_t(k.surface & 0x3FFF),
                     uint32_t(1) << uint32_t((k.surface >> 14) & 0x3),
                     uint32_t((k.surface >> 16) & 0xFFF), uint32_t((k.surface >> 28) & 0xFFF),
                     sext15(k.window_offset & 0x7FFF), sext15((k.window_offset >> 16) & 0x7FFF));
}

inline std::string GpuSurfaceAudit::FormatGpuSurfKeyText(const GpuSurfKey& k) {
  return FormatGpuSurfKey(k);
}

// MCLA_GPU_SURF v=1: the window's audit totals and the keys of the last
// completed frame (l107: the command processor appends
// GpuSurfaceAudit::TakeDrawsByKeyField).
inline std::string FormatGpuSurfLine(std::string_view reason, uint64_t seq,
                                     const GpuSurfCounters& c0, const GpuSurfCounters& c1,
                                     const std::array<GpuSurfKey, GpuSurfaceAudit::kMaxKeys>& keys,
                                     size_t key_count) {
  auto d = [](uint64_t a, uint64_t b) { return GpuCatDelta(a, b); };
  std::string line = fmt::format(
      "MCLA_GPU_SURF v=1 reason={} seq={} frames={} keys_sum={} keys_max={} offsets_sum={} "
      "offsets_max={} multi_offset_frames={} changes={} overflow={} rect_draws={} rect_full={} "
      "swaps={} swap={}x{} last_frame_keys=",
      reason, seq, d(c1.frames, c0.frames), d(c1.keys_sum, c0.keys_sum), c1.keys_max,
      d(c1.offsets_sum, c0.offsets_sum), c1.offsets_max,
      d(c1.multi_offset_frames, c0.multi_offset_frames), d(c1.changes, c0.changes),
      d(c1.overflow, c0.overflow), d(c1.rect_draws, c0.rect_draws), d(c1.rect_full, c0.rect_full),
      d(c1.swaps, c0.swaps), c1.swap_width, c1.swap_height);
  for (size_t i = 0; i < std::min(key_count, keys.size()); ++i) {
    if (i) {
      line += ';';
    }
    line += FormatGpuSurfKey(keys[i]);
  }
  if (!key_count) {
    line += "none";
  }
  return line;
}

// ---------------------------------------------------------------------------
// Start-up lines (l105 S2): which adapter owns the output the swap chain is
// on, and the D3D12 capabilities that decide the per-pixel paths.
// ---------------------------------------------------------------------------

// Spaces and '=' in adapter names become '_' so that every field stays one
// token.
inline std::string GpuLineToken(std::string_view text) {
  std::string out;
  out.reserve(text.size());
  for (char c : text) {
    out.push_back((c == ' ' || c == '=' || c == '\t') ? '_' : c);
  }
  if (out.empty()) {
    out = "unknown";
  }
  return out;
}

struct GpuOutputInfo {
  std::string adapter;  // the adapter that owns the monitor of the window
  uint32_t vendor = 0;
  std::string output;         // its output device name (\\.\DISPLAYn)
  int32_t same_adapter = -1;  // 1: the render adapter owns it; -1: unknown
  uint32_t refresh_hz = 0;
  uint32_t desktop_width = 0;
  uint32_t desktop_height = 0;
  std::string render_adapter;
  uint32_t render_vendor = 0;
  int32_t containing_same = -1;  // GetContainingOutput's adapter is the render adapter
  uint32_t adapters = 0;         // adapters enumerated
  uint32_t swap_width = 0;
  uint32_t swap_height = 0;
  // M11 l107: create (a new swap chain) or resize (ResizeBuffers).
  std::string event = "create";
};

inline std::string FormatGpuOutputLine(const GpuOutputInfo& i) {
  auto tri = [](int32_t v) { return v < 0 ? std::string("na") : std::to_string(v); };
  return fmt::format(
      "MCLA_OUTPUT v=1 adapter={} vendor=0x{:04X} output={} same_adapter={} refresh_hz={} "
      "desktop={}x{} render_adapter={} render_vendor=0x{:04X} containing_same={} adapters={} "
      "swapchain={}x{} event={}",
      GpuLineToken(i.adapter), i.vendor, GpuLineToken(i.output), tri(i.same_adapter), i.refresh_hz,
      i.desktop_width, i.desktop_height, GpuLineToken(i.render_adapter), i.render_vendor,
      tri(i.containing_same), i.adapters, i.swap_width, i.swap_height, GpuLineToken(i.event));
}

struct GpuCapsMsaa {
  std::string_view format;
  int32_t levels_2x = -1;  // NumQualityLevels; 0 = unsupported; -1 = query failed
  int32_t levels_4x = -1;
};

struct GpuCapsInfo {
  uint32_t vendor = 0;
  uint64_t dedicated_mb = 0;
  uint64_t shared_mb = 0;
  int32_t gpu_upload_heap = -1;  // OPTIONS16 GPUUploadHeapSupported (needs ReBAR); -1 = no query
  int32_t uma = -1;              // ARCHITECTURE1 UMA
  int32_t cache_coherent_uma = -1;
  int32_t ps_stencil_ref = -1;  // PSSpecifiedStencilRefSupported (0: 8-pass stencil transfers)
  int32_t rov = -1;
  int32_t sample_positions_tier = -1;
  std::array<GpuCapsMsaa, 10> msaa{};
  size_t msaa_count = 0;
};

inline std::string FormatGpuCapsLine(const GpuCapsInfo& i) {
  auto tri = [](int32_t v) { return v < 0 ? std::string("na") : std::to_string(v); };
  std::string line = fmt::format(
      "MCLA_GPUCAPS v=1 vendor=0x{:04X} dedicated_mb={} shared_mb={} gpu_upload_heap={} uma={} "
      "cache_coherent_uma={} ps_stencil_ref={} stencil_transfer_passes={} rov={} "
      "sample_positions_tier={} msaa_quality=",
      i.vendor, i.dedicated_mb, i.shared_mb, tri(i.gpu_upload_heap), tri(i.uma),
      tri(i.cache_coherent_uma), tri(i.ps_stencil_ref),
      i.ps_stencil_ref < 0 ? std::string("na") : std::string(i.ps_stencil_ref ? "1" : "8"),
      tri(i.rov), tri(i.sample_positions_tier));
  auto out = std::back_inserter(line);
  for (size_t k = 0; k < std::min(i.msaa_count, i.msaa.size()); ++k) {
    fmt::format_to(out, "{}{}:2x={},4x={}", k ? ";" : "", i.msaa[k].format,
                   tri(i.msaa[k].levels_2x), tri(i.msaa[k].levels_4x));
  }
  if (!i.msaa_count) {
    line += "na";
  }
  return line;
}

}  // namespace rex::graphics
