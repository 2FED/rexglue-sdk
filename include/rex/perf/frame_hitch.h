/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l99 per-hitch attribution (MCLA_HITCH)
 */

#pragma once

// l99 (M11, docs/evidence/M11-l99-sdk-hitch-20261113.md): MCLA_HITCH, one log
// line per long command-processor frame, always on.
//
// At every frame end (EndSubmission closing a guest frame, where the frame
// pacing interval is measured) the command processor (CP) pushes the frame
// interval into a running median and copies a small set of cumulative
// counters (HitchCounters). Only when the interval is above the floor
// (kHitchFloorUs) is the median computed; when the interval is also above
// kHitchMedianFactor x the median, the frame is a hitch: the per-frame deltas
// of the counters (against the copy taken at the previous frame end) are
// turned into one line (rate-limited per minute) plus a per-minute summary.
//
// Everything in this header is pure (no globals, no OS calls) and
// unit-tested in tests/unit/core/frame_hitch_test.cpp. The runtime state the
// host polls is declared at the end (rexruntime, perf_split.cpp).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/perf/play_state.h>

namespace rex::perf {

inline constexpr uint32_t kHitchVersion = 1;
// A frame is a hitch when its interval is above max(floor, factor x median).
// l101: floor 50 -> 35 ms and factor 2 -> 1.6 (8 / 5, integer arithmetic).
inline constexpr uint64_t kHitchFloorUs = 35000;
inline constexpr uint64_t kHitchMedianFactorNum = 8;
inline constexpr uint64_t kHitchMedianFactorDen = 5;
// Hitch lines per minute; further hitches of the minute are only counted.
inline constexpr uint32_t kHitchLinesPerMinute = 20;
// Frames in the running median (odd, so a full window has one middle).
inline constexpr size_t kHitchMedianWindow = 255;

constexpr uint64_t HitchThresholdUs(uint64_t median_us) {
  return std::max(kHitchFloorUs, kHitchMedianFactorNum * median_us / kHitchMedianFactorDen);
}

constexpr bool IsHitch(uint64_t interval_us, uint64_t median_us) {
  return interval_us > HitchThresholdUs(median_us);
}

// Running median of the last kHitchMedianWindow frame intervals. Push is O(1);
// Median is O(n) on a copy and is asked for only when an interval is above
// kHitchFloorUs (the threshold is never below it).
class FrameIntervalMedian {
 public:
  void Push(uint32_t interval_us) {
    ring_[next_] = interval_us;
    next_ = next_ + 1 == kHitchMedianWindow ? 0 : next_ + 1;
    if (count_ < kHitchMedianWindow) {
      ++count_;
    }
  }
  // The middle element (the upper middle for an even count); 0 when empty.
  uint32_t Median() const {
    if (!count_) {
      return 0;
    }
    std::array<uint32_t, kHitchMedianWindow> copy;
    std::copy_n(ring_.begin(), count_, copy.begin());
    auto middle = copy.begin() + count_ / 2;
    std::nth_element(copy.begin(), middle, copy.begin() + count_);
    return *middle;
  }
  size_t count() const { return count_; }

 private:
  std::array<uint32_t, kHitchMedianWindow> ring_{};
  size_t next_ = 0;
  size_t count_ = 0;
};

// Cumulative counters copied at every frame end (CP thread). The *_ticks
// fields are exclusive perf-split region times (TSC) and advance only while
// d3d12_perf_split is on; everything else is always counted.
struct HitchCounters {
  uint64_t fence_wait_ticks = 0;     // kFenceWait (the strict / limit waits included)
  uint64_t pipeline_wait_ticks = 0;  // kPipelineWait
  uint64_t upload_ticks = 0;         // kUpload
  uint64_t readback_wait_ticks = 0;  // kReadbackWait
  uint64_t stream_finish_ticks = 0;  // kStreamFinishWait
  uint64_t present_ticks = 0;        // kPresent
  uint64_t draw_packet_ticks = 0;    // census class draw (exclusive of regions)
  uint64_t upload_bytes = 0;
  uint64_t ring_idle_us = 0;    // CP ring idle: waiting for the game to submit
  uint64_t wrm_us = 0;          // WAIT_REG_MEM waits
  uint64_t watch_arm_us = 0;    // memory watch arming
  uint64_t gpu_busy_us = 0;     // resolved GPU timestamps (lag up to 2 frames)
  uint64_t strict_wait_us = 0;  // d3d12_frame_lead_strict / _limit waits
  uint64_t ll_sleep_us = 0;     // low-latency (Reflex) sleep, guest thread
  uint64_t tex_create_us = 0;   // texture resource creation
  uint64_t tex_creates = 0;
  uint64_t tex_evicts = 0;
  uint64_t tex_loads = 0;
  uint64_t pso_new = 0;     // pipeline state objects created (any thread)
  uint64_t shader_new = 0;  // shader translations (any thread)
  uint64_t im_loads = 0;    // IM_LOAD + IM_LOAD_IMMEDIATE packets
  uint64_t submissions = 0;
};

// The attributed frame (milliseconds unless named otherwise).
struct HitchFrame {
  uint64_t frame = 0;
  double ms = 0.0;
  double median_ms = 0.0;
  double guest_sim_ms = 0.0;  // CP ring idle (waiting for the game)
  double cp_busy_ms = 0.0;    // ms - cp_wait_ms
  double cp_wait_ms = 0.0;    // guest_sim_ms + wrm_ms
  double strict_wait_ms = 0.0;
  double ll_sleep_ms = 0.0;
  double fence_wait_ms = 0.0;  // fence waits other than the strict / limit waits
  double wrm_ms = 0.0;
  double rbsync_ms = 0.0;
  double stream_finish_ms = 0.0;
  double upload_ms = 0.0;
  double upload_mb = 0.0;
  double watch_arm_ms = 0.0;
  double draw_ms = 0.0;
  double present_ms = 0.0;
  double gpu_busy_ms = 0.0;
  double tex_create_ms = 0.0;
  double pso_wait_ms = 0.0;
  uint64_t tex_creates = 0;
  uint64_t tex_evicts = 0;
  uint64_t tex_loads = 0;
  uint64_t pso_new = 0;
  uint64_t shader_new = 0;
  uint64_t im_loads = 0;
  uint64_t draws = 0;
  uint64_t subm = 0;
  uint64_t lead = 0;  // frames in flight at this frame end (this one included)
  bool vram_known = false;
  int64_t vram_over_mb = 0;  // host usage - host budget (negative: under)
  bool split = false;        // d3d12_perf_split on (the region fields are 0 when off)
  // l116: the host's play state at this frame end (paused / unfocused frames
  // say nothing about play: cause_hint names the state instead).
  PlayState play_state = PlayState::kPlay;
};

constexpr uint64_t HitchDelta(uint64_t before, uint64_t after) {
  return after >= before ? after - before : 0;
}

// Per-frame inputs that are not cumulative counters.
struct HitchFrameInputs {
  uint64_t frame = 0;
  uint64_t interval_us = 0;
  uint64_t median_us = 0;
  double tsc_mhz = 0.0;
  uint64_t draws = 0;
  uint64_t lead = 0;
  bool split = false;
  bool vram_known = false;
  int64_t vram_over_mb = 0;
  PlayState play_state = PlayState::kPlay;  // l116
};

inline HitchFrame ComputeHitchFrame(const HitchCounters& p, const HitchCounters& c,
                                    const HitchFrameInputs& in) {
  auto ticks_ms = [&in](uint64_t before, uint64_t after) {
    const uint64_t d = HitchDelta(before, after);
    return in.tsc_mhz > 0.0 ? double(d) / (in.tsc_mhz * 1000.0) : 0.0;
  };
  auto us_ms = [](uint64_t before, uint64_t after) {
    return double(HitchDelta(before, after)) / 1000.0;
  };
  HitchFrame f;
  f.frame = in.frame;
  f.ms = double(in.interval_us) / 1000.0;
  f.median_ms = double(in.median_us) / 1000.0;
  f.guest_sim_ms = us_ms(p.ring_idle_us, c.ring_idle_us);
  f.wrm_ms = us_ms(p.wrm_us, c.wrm_us);
  f.cp_wait_ms = f.guest_sim_ms + f.wrm_ms;
  f.cp_busy_ms = std::max(0.0, f.ms - f.cp_wait_ms);
  f.strict_wait_ms = us_ms(p.strict_wait_us, c.strict_wait_us);
  f.ll_sleep_ms = us_ms(p.ll_sleep_us, c.ll_sleep_us);
  // The strict and limit waits are kFenceWait regions too (split on only).
  f.fence_wait_ms =
      in.split ? std::max(0.0, ticks_ms(p.fence_wait_ticks, c.fence_wait_ticks) - f.strict_wait_ms)
               : 0.0;
  f.rbsync_ms = ticks_ms(p.readback_wait_ticks, c.readback_wait_ticks);
  f.stream_finish_ms = ticks_ms(p.stream_finish_ticks, c.stream_finish_ticks);
  f.upload_ms = ticks_ms(p.upload_ticks, c.upload_ticks);
  f.upload_mb = double(HitchDelta(p.upload_bytes, c.upload_bytes)) / double(1u << 20);
  f.watch_arm_ms = us_ms(p.watch_arm_us, c.watch_arm_us);
  f.draw_ms = ticks_ms(p.draw_packet_ticks, c.draw_packet_ticks);
  f.present_ms = ticks_ms(p.present_ticks, c.present_ticks);
  f.gpu_busy_ms = us_ms(p.gpu_busy_us, c.gpu_busy_us);
  f.tex_create_ms = us_ms(p.tex_create_us, c.tex_create_us);
  f.pso_wait_ms = ticks_ms(p.pipeline_wait_ticks, c.pipeline_wait_ticks);
  f.tex_creates = HitchDelta(p.tex_creates, c.tex_creates);
  f.tex_evicts = HitchDelta(p.tex_evicts, c.tex_evicts);
  f.tex_loads = HitchDelta(p.tex_loads, c.tex_loads);
  f.pso_new = HitchDelta(p.pso_new, c.pso_new);
  f.shader_new = HitchDelta(p.shader_new, c.shader_new);
  f.im_loads = HitchDelta(p.im_loads, c.im_loads);
  f.subm = HitchDelta(p.submissions, c.submissions);
  f.draws = in.draws;
  f.lead = in.lead;
  f.split = in.split;
  f.vram_known = in.vram_known;
  f.vram_over_mb = in.vram_over_mb;
  f.play_state = in.play_state;
  return f;
}

// cause_hint: the largest of seven non-overlapping contributors (ties go to
// the earlier one in this order):
//   guest   = max(0, guest_sim_ms - ll_sleep_ms): the CP had nothing to do,
//             waiting for the game, without the low-latency sleep;
//   cp_busy = max(0, cp_busy_ms - (fence + strict + rbsync + present + upload
//             + tex_create + pso_wait)): CP work that is none of the others
//             (packet processing, draws, stream finish, watch arming);
//   gpu     = fence_wait + strict_wait + rbsync + present + wrm: the CP waited
//             for the GPU (or the display) to catch up;
//   sleep   = ll_sleep_ms (the Reflex sleep on the guest thread; the CP is
//             idle meanwhile, so it is taken out of guest);
//   upload  = upload_ms; tex = tex_create_ms; pso = pso_wait_ms.
// With the perf split off the region terms are 0 and their time stays in
// cp_busy; split=0 on the line says so.
enum class HitchCause : uint8_t {
  kGuest,
  kCpBusy,
  kGpu,
  kSleep,
  kUpload,
  kTex,
  kPso,
  kCount,
};

inline constexpr const char* kHitchCauseNames[size_t(HitchCause::kCount)] = {
    "guest", "cp_busy", "gpu", "sleep", "upload", "tex", "pso"};

inline std::array<double, size_t(HitchCause::kCount)> HitchContributions(const HitchFrame& f) {
  std::array<double, size_t(HitchCause::kCount)> c{};
  const double gpu = f.fence_wait_ms + f.strict_wait_ms + f.rbsync_ms + f.present_ms + f.wrm_ms;
  const double inside_busy = f.fence_wait_ms + f.strict_wait_ms + f.rbsync_ms + f.present_ms +
                             f.upload_ms + f.tex_create_ms + f.pso_wait_ms;
  c[size_t(HitchCause::kGuest)] = std::max(0.0, f.guest_sim_ms - f.ll_sleep_ms);
  c[size_t(HitchCause::kCpBusy)] = std::max(0.0, f.cp_busy_ms - inside_busy);
  c[size_t(HitchCause::kGpu)] = gpu;
  c[size_t(HitchCause::kSleep)] = f.ll_sleep_ms;
  c[size_t(HitchCause::kUpload)] = f.upload_ms;
  c[size_t(HitchCause::kTex)] = f.tex_create_ms;
  c[size_t(HitchCause::kPso)] = f.pso_wait_ms;
  return c;
}

struct HitchCauseResult {
  HitchCause cause = HitchCause::kCpBusy;
  double ms = 0.0;
};

inline HitchCauseResult HitchCauseHint(const HitchFrame& f) {
  const auto c = HitchContributions(f);
  HitchCauseResult r;
  r.cause = HitchCause(0);
  r.ms = c[0];
  for (size_t i = 1; i < c.size(); ++i) {
    if (c[i] > r.ms) {
      r.cause = HitchCause(i);
      r.ms = c[i];
    }
  }
  return r;
}

inline const char* HitchCauseName(HitchCause cause) {
  return cause < HitchCause::kCount ? kHitchCauseNames[size_t(cause)] : "?";
}

// l116 (M11 KI-087): the cause_hint of the line. A frame ended while the game
// was paused or its window unfocused is labelled with that state instead of a
// cause (the l115 15:38 cluster: a video-memory squeeze during an unfocused
// pause read as guest); the computed cause stays in raw_cause.
inline const char* HitchLineCauseName(const HitchFrame& f, HitchCause cause) {
  return f.play_state != PlayState::kPlay ? PlayStateName(f.play_state) : HitchCauseName(cause);
}

// The event line. tod_hour and the other game-state fields come from the
// host's companion MCLA_HITCH_HOST line (same seq).
inline std::string FormatHitchLine(const HitchFrame& f, uint64_t seq) {
  const HitchCauseResult cause = HitchCauseHint(f);
  return fmt::format(
      "MCLA_HITCH v={} frame={} ms={:.1f} median_ms={:.1f} cause_hint={} guest_sim_ms={:.2f} "
      "cp_busy_ms={:.2f} cp_wait_ms={:.2f} strict_wait_ms={:.2f} ll_sleep_ms={:.2f} "
      "fence_wait_ms={:.2f} wrm_ms={:.2f} rbsync_ms={:.2f} stream_finish_ms={:.2f} "
      "upload_ms={:.2f} upload_mb={:.2f} watch_arm_ms={:.2f} draw_ms={:.2f} present_ms={:.2f} "
      "gpu_busy_ms={:.2f} tex_creates={} tex_create_ms={:.2f} tex_evicts={} tex_loads={} "
      "pso_new={} pso_wait_ms={:.2f} shader_new={} im_loads={} draws={} subm={} lead={} "
      "vram_over_mb={} cause_ms={:.2f} split={} seq={} state={} raw_cause={}",
      kHitchVersion, f.frame, f.ms, f.median_ms, HitchLineCauseName(f, cause.cause), f.guest_sim_ms,
      f.cp_busy_ms, f.cp_wait_ms, f.strict_wait_ms, f.ll_sleep_ms, f.fence_wait_ms, f.wrm_ms,
      f.rbsync_ms, f.stream_finish_ms, f.upload_ms, f.upload_mb, f.watch_arm_ms, f.draw_ms,
      f.present_ms, f.gpu_busy_ms, f.tex_creates, f.tex_create_ms, f.tex_evicts, f.tex_loads,
      f.pso_new, f.pso_wait_ms, f.shader_new, f.im_loads, f.draws, f.subm, f.lead,
      f.vram_known ? fmt::format("{}", f.vram_over_mb) : std::string("na"), cause.ms,
      f.split ? 1 : 0, seq, PlayStateName(f.play_state), HitchCauseName(cause.cause));
}

// Minute counters of the reporter.
struct HitchMinute {
  uint64_t count = 0;       // hitches
  uint64_t logged = 0;      // event lines written
  uint64_t suppressed = 0;  // hitches over the per-minute line budget
  uint64_t max_us = 0;
  uint64_t max_frame = 0;
};

// Rate limiter and sequence numbers (CP thread). seq counts every hitch of
// the session; logged_seq every event line.
class HitchReporter {
 public:
  // A hitch: true when its line is to be written (within the budget).
  bool Note(uint64_t interval_us, uint64_t frame) {
    ++seq_;
    ++minute_.count;
    if (interval_us > minute_.max_us) {
      minute_.max_us = interval_us;
      minute_.max_frame = frame;
    }
    if (minute_.logged < kHitchLinesPerMinute) {
      ++minute_.logged;
      ++logged_seq_;
      return true;
    }
    ++minute_.suppressed;
    return false;
  }
  HitchMinute TakeMinute() {
    const HitchMinute m = minute_;
    minute_ = {};
    return m;
  }
  uint64_t seq() const { return seq_; }
  uint64_t logged_seq() const { return logged_seq_; }

 private:
  HitchMinute minute_;
  uint64_t seq_ = 0;
  uint64_t logged_seq_ = 0;
};

// One per minute (also with no hitch): frames and median of the minute's
// last frame end.
inline std::string FormatHitchSummaryLine(const HitchMinute& m, uint64_t frames, uint64_t median_us,
                                          uint64_t total) {
  return fmt::format(
      "MCLA_HITCH v={} kind=summary count={} max_ms={:.1f} suppressed={} logged={} frames={} "
      "median_ms={:.1f} max_frame={} total={} floor_ms={} factor={:.1f} lines_max={}",
      kHitchVersion, m.count, double(m.max_us) / 1000.0, m.suppressed, m.logged, frames,
      double(median_us) / 1000.0, m.max_frame, total, kHitchFloorUs / 1000,
      double(kHitchMedianFactorNum) / double(kHitchMedianFactorDen), kHitchLinesPerMinute);
}

// ---------------------------------------------------------------------------
// Runtime state (rexruntime, perf_split.cpp). Thread-safe.
// ---------------------------------------------------------------------------

// Published by the CP at every hitch (logged or not).
void PublishHitch(uint64_t seq, uint64_t logged_seq, uint64_t frame, uint64_t interval_us);
struct HitchLast {
  uint64_t seq = 0;
  uint64_t logged_seq = 0;
  uint64_t frame = 0;
  uint64_t interval_us = 0;
};
HitchLast GetLastHitch();
// Lock-free: the number of MCLA_HITCH event lines written so far.
uint64_t HitchLoggedSequence();

// The host's once-per-second DXGI QueryVideoMemoryInfo sample (local
// segment group; MB), so the SDK lines need no D3D query of their own.
void SetHostVideoMemorySample(uint64_t budget_mb, uint64_t usage_mb, uint64_t nonlocal_mb);
struct HostVideoMemorySample {
  bool valid = false;
  uint64_t budget_mb = 0;
  uint64_t usage_mb = 0;
  uint64_t nonlocal_mb = 0;
  uint64_t age_ms = 0;  // since the host published it
};
HostVideoMemorySample GetHostVideoMemorySample();

}  // namespace rex::perf

// C entry points for hosts that resolve them at run time (GetProcAddress on
// rexruntime.dll), so a host still builds and runs against an SDK without
// them.
extern "C" {
// 1 for this layer.
uint32_t rex_hitch_abi_version(void);
// The number of MCLA_HITCH event lines written so far (lock-free).
uint64_t rex_hitch_logged_sequence(void);
// The last hitch (logged or not); 0 when there was none. Null outputs are
// skipped.
int rex_hitch_last(uint64_t* seq, uint64_t* logged_seq, uint64_t* frame, uint64_t* interval_us);
// The host's video-memory sample (MB), see SetHostVideoMemorySample.
void rex_vram_host_sample(uint64_t budget_mb, uint64_t usage_mb, uint64_t nonlocal_mb);
}
