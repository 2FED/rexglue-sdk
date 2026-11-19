/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l101 sustained fps dip detector (MCLA_DIP)
 */

#pragma once

// l101 (M11, docs/evidence/M11-l101-sdk-per-draw-levers-20261114.md): MCLA_DIP,
// always on. The l100 PC drops were sustained dips (seconds at 30-45 fps
// against a 48-52 baseline), not long frames, so MCLA_HITCH did not see them.
//
// At every frame end the command processor adds the frame interval to a
// one-second accumulator (DipAccumulator). When a second is complete its fps
// is compared with the median fps of the last kDipBaselineSeconds seconds
// (DipDetector): a dip opens when the second is more than 20 % below the
// median (fps < kDipOpenRatio x median) and closes at the first second that is
// not. While a dip is open one kind=second line per second is written (at most
// kDipLinesPerMinute per minute; the rest are counted), with the per-frame
// averages of the same counters MCLA_HITCH uses (HitchCounters deltas over the
// second), and a kind=summary line when it closes. Seconds inside a dip do not
// enter the baseline for the first kDipFreezeSeconds (so a long dip does not
// pull its own baseline down); after that they do, so a lasting new level
// becomes the baseline. Cost per frame: one add; per second: a 30-entry
// median and, only in a dip, the line.
//
// Pure (no globals, no OS calls); unit-tested in tests/unit/core/frame_dip_test.cpp.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include <fmt/format.h>

#include <rex/perf/frame_hitch.h>

namespace rex::perf {

inline constexpr uint32_t kDipVersion = 1;
inline constexpr uint64_t kDipSecondUs = 1000000;
inline constexpr size_t kDipBaselineSeconds = 30;
inline constexpr size_t kDipMinBaselineSeconds = 10;
inline constexpr double kDipOpenRatio = 0.8;
inline constexpr uint32_t kDipFreezeSeconds = 60;
inline constexpr uint32_t kDipLinesPerMinute = 30;

// One-second accumulator of frame intervals (CP thread).
class DipAccumulator {
 public:
  // Returns true when the frames added so far span at least one second; the
  // caller then takes the second (Take) and the accumulator restarts.
  // l116: state counts the frames ended while paused or unfocused.
  bool AddFrame(uint64_t interval_us, uint64_t draws, PlayState state = PlayState::kPlay) {
    elapsed_us_ += interval_us;
    draws_ += draws;
    ++frames_;
    paused_ += state == PlayState::kPaused ? 1 : 0;
    unfocused_ += state == PlayState::kUnfocused ? 1 : 0;
    return elapsed_us_ >= kDipSecondUs;
  }
  struct Second {
    uint64_t frames = 0;
    uint64_t elapsed_us = 0;
    uint64_t draws = 0;
    uint64_t paused = 0;     // l116: frames ended while paused
    uint64_t unfocused = 0;  // l116: frames ended while unfocused
    double fps() const { return elapsed_us ? double(frames) * 1e6 / double(elapsed_us) : 0.0; }
    double draws_per_frame() const { return frames ? double(draws) / double(frames) : 0.0; }
  };
  Second Take() {
    Second s{frames_, elapsed_us_, draws_, paused_, unfocused_};
    frames_ = 0;
    elapsed_us_ = 0;
    draws_ = 0;
    paused_ = 0;
    unfocused_ = 0;
    return s;
  }
  // Drops a partial second (e.g. after a gap without frames).
  void Reset() { Take(); }

 private:
  uint64_t frames_ = 0;
  uint64_t elapsed_us_ = 0;
  uint64_t draws_ = 0;
  uint64_t paused_ = 0;
  uint64_t unfocused_ = 0;
};

// Per-frame averages of one second (milliseconds per frame).
struct DipSecondStats {
  double fps = 0.0;
  uint64_t frames = 0;
  double frame_ms = 0.0;
  double draws = 0.0;  // per frame
  double cp_busy_ms = 0.0;
  double cp_work_ms = 0.0;  // cp_busy - fence_wait - strict_wait
  double gpu_busy_ms = 0.0;
  double guest_sim_ms = 0.0;
  double ll_sleep_ms = 0.0;
  double strict_wait_ms = 0.0;
  double fence_wait_ms = 0.0;
  double wrm_ms = 0.0;
  double upload_ms = 0.0;
  double draw_ms = 0.0;
  double watch_arm_ms = 0.0;
  double present_ms = 0.0;
  double subm = 0.0;         // per frame
  uint64_t tex_creates = 0;  // in the second
  uint64_t pso_new = 0;      // in the second
  bool split = false;
  uint64_t paused_frames = 0;     // l116
  uint64_t unfocused_frames = 0;  // l116
};

// `totals` is ComputeHitchFrame over the whole second (interval = the
// second's elapsed time).
inline DipSecondStats ComputeDipSecond(const HitchFrame& totals, const DipAccumulator::Second& s) {
  DipSecondStats d;
  d.fps = s.fps();
  d.frames = s.frames;
  const double n = s.frames ? double(s.frames) : 1.0;
  d.frame_ms = totals.ms / n;
  d.draws = s.draws_per_frame();
  d.cp_busy_ms = totals.cp_busy_ms / n;
  d.fence_wait_ms = totals.fence_wait_ms / n;
  d.strict_wait_ms = totals.strict_wait_ms / n;
  d.cp_work_ms = std::max(0.0, d.cp_busy_ms - d.fence_wait_ms - d.strict_wait_ms);
  d.gpu_busy_ms = totals.gpu_busy_ms / n;
  d.guest_sim_ms = totals.guest_sim_ms / n;
  d.ll_sleep_ms = totals.ll_sleep_ms / n;
  d.wrm_ms = totals.wrm_ms / n;
  d.upload_ms = totals.upload_ms / n;
  d.draw_ms = totals.draw_ms / n;
  d.watch_arm_ms = totals.watch_arm_ms / n;
  d.present_ms = totals.present_ms / n;
  d.subm = double(totals.subm) / n;
  d.tex_creates = totals.tex_creates;
  d.pso_new = totals.pso_new;
  d.split = totals.split;
  d.paused_frames = s.paused;
  d.unfocused_frames = s.unfocused;
  return d;
}

// cause_hint of a dip second (the first rule that holds):
//   guest    guest_sim - ll_sleep >= 25 % of the frame: the game did not
//            submit (guest-bound);
//   gpu      gpu_busy >= 90 % of the frame: GPU-bound;
//   cp_draws cp_work >= 60 % of the frame and draws >= 1.25 x the baseline
//            median draws: CP-bound by the number of draws (the l100 PC case);
//   strict   strict_wait >= 10 % of the frame while cp_work >= gpu_busy: the
//            strict lead wait in a CP-bound frame (pure loss);
//   cp_other cp_work >= 60 % of the frame: CP-bound without more draws;
//   unknown  none of these.
// l116 (M11 KI-087): before all of them, a second in which at least half of
// the frames ended while the game was paused or its window unfocused is
// labelled with that state (unfocused when its frames are at least as many as
// the paused ones): the pause limiter and the background say nothing about play.
enum class DipCause : uint8_t {
  kGuest,
  kGpu,
  kCpDraws,
  kStrict,
  kCpOther,
  kPaused,
  kUnfocused,
  kUnknown,
  kCount
};
inline constexpr size_t kDipCauseCount = size_t(DipCause::kCount);
inline constexpr std::array<const char*, kDipCauseCount> kDipCauseNames = {
    "guest", "gpu", "cp_draws", "strict", "cp_other", "paused", "unfocused", "unknown"};

inline DipCause DipCauseHint(const DipSecondStats& s, double baseline_draws) {
  const double f = s.frame_ms;
  if (s.frames && (s.paused_frames + s.unfocused_frames) * 2 >= s.frames) {
    return s.unfocused_frames >= s.paused_frames ? DipCause::kUnfocused : DipCause::kPaused;
  }
  if (f <= 0.0) {
    return DipCause::kUnknown;
  }
  if (std::max(0.0, s.guest_sim_ms - s.ll_sleep_ms) >= 0.25 * f) {
    return DipCause::kGuest;
  }
  if (s.gpu_busy_ms >= 0.9 * f) {
    return DipCause::kGpu;
  }
  const bool cp_bound = s.cp_work_ms >= 0.6 * f;
  if (cp_bound && baseline_draws > 0.0 && s.draws >= 1.25 * baseline_draws) {
    return DipCause::kCpDraws;
  }
  if (s.strict_wait_ms >= 0.1 * f && s.cp_work_ms >= s.gpu_busy_ms) {
    return DipCause::kStrict;
  }
  if (cp_bound) {
    return DipCause::kCpOther;
  }
  return DipCause::kUnknown;
}

inline const char* DipCauseName(DipCause c) {
  return c < DipCause::kCount ? kDipCauseNames[size_t(c)] : "?";
}

// Median of up to kDipBaselineSeconds values (upper middle for even counts).
inline double DipMedian(const std::array<double, kDipBaselineSeconds>& ring, size_t count) {
  if (!count) {
    return 0.0;
  }
  std::array<double, kDipBaselineSeconds> copy{};
  std::copy_n(ring.begin(), count, copy.begin());
  auto middle = copy.begin() + count / 2;
  std::nth_element(copy.begin(), middle, copy.begin() + count);
  return *middle;
}

struct DipSummary {
  uint64_t seq = 0;
  uint32_t seconds = 0;
  double duration_s = 0.0;
  double min_fps = 0.0;
  double mean_fps = 0.0;
  double median_fps = 0.0;  // the baseline when it opened
  double max_draws = 0.0;
  DipCause cause = DipCause::kUnknown;  // the most frequent second cause
};

struct DipStep {
  enum class Kind : uint8_t { kNone, kOpen, kContinue, kClose };
  Kind kind = Kind::kNone;
  bool write_second_line = false;  // kOpen / kContinue within the budget
  uint64_t seq = 0;                // the dip
  uint32_t second = 0;             // 1-based second of the dip
  double median_fps = 0.0;
  double baseline_draws = 0.0;
  DipCause cause = DipCause::kUnknown;
  DipSummary summary;  // kClose
};

struct DipMinute {
  uint64_t dips = 0;        // opened this minute
  uint64_t seconds = 0;     // dip seconds this minute
  uint64_t logged = 0;      // second lines written
  uint64_t suppressed = 0;  // second lines over the budget
  double min_fps = 0.0;     // 0 when no dip second
};

class DipDetector {
 public:
  // One complete second: fps, draws per frame and its stats (for the cause).
  DipStep OnSecond(const DipSecondStats& s) {
    DipStep step;
    const double median = DipMedian(fps_, count_);
    const double base_draws = DipMedian(draws_, count_);
    const bool baseline_ready = count_ >= kDipMinBaselineSeconds && median > 0.0;
    const bool below = baseline_ready && s.fps < kDipOpenRatio * median;
    if (open_) {
      if (below) {
        step.kind = DipStep::Kind::kContinue;
      } else {
        step.kind = DipStep::Kind::kClose;
        step.summary = Close();
      }
    } else if (below) {
      step.kind = DipStep::Kind::kOpen;
      open_ = true;
      ++seq_;
      ++minute_.dips;
      summary_ = {};
      summary_.seq = seq_;
      summary_.median_fps = median;
      summary_.min_fps = s.fps;
      cause_counts_ = {};
      fps_sum_ = 0.0;
    }
    if (step.kind == DipStep::Kind::kOpen || step.kind == DipStep::Kind::kContinue) {
      ++summary_.seconds;
      summary_.duration_s += s.frames ? double(s.frames) / std::max(s.fps, 1e-9) : 0.0;
      summary_.min_fps = std::min(summary_.min_fps, s.fps);
      summary_.max_draws = std::max(summary_.max_draws, s.draws);
      fps_sum_ += s.fps;
      step.cause = DipCauseHint(s, base_draws);
      ++cause_counts_[size_t(step.cause)];
      ++minute_.seconds;
      minute_.min_fps = minute_.min_fps == 0.0 ? s.fps : std::min(minute_.min_fps, s.fps);
      if (minute_.logged < kDipLinesPerMinute) {
        ++minute_.logged;
        step.write_second_line = true;
      } else {
        ++minute_.suppressed;
      }
    }
    step.seq = seq_;
    step.second = summary_.seconds;
    step.median_fps = median;
    step.baseline_draws = base_draws;
    // The baseline: every second outside a dip, and dip seconds after the
    // first kDipFreezeSeconds of the dip.
    const bool in_dip = step.kind == DipStep::Kind::kOpen || step.kind == DipStep::Kind::kContinue;
    if (!in_dip || summary_.seconds > kDipFreezeSeconds) {
      Push(s.fps, s.draws);
    }
    return step;
  }

  DipMinute TakeMinute() {
    const DipMinute m = minute_;
    minute_ = {};
    return m;
  }
  bool open() const { return open_; }
  uint64_t seq() const { return seq_; }
  size_t baseline_count() const { return count_; }

 private:
  DipSummary Close() {
    open_ = false;
    DipSummary s = summary_;
    s.mean_fps = s.seconds ? fps_sum_ / double(s.seconds) : 0.0;
    size_t best = size_t(DipCause::kUnknown);
    uint32_t best_count = 0;
    for (size_t i = 0; i < kDipCauseCount; ++i) {
      if (cause_counts_[i] > best_count) {
        best = i;
        best_count = cause_counts_[i];
      }
    }
    s.cause = DipCause(best);
    return s;
  }
  void Push(double fps, double draws) {
    fps_[next_] = fps;
    draws_[next_] = draws;
    next_ = next_ + 1 == kDipBaselineSeconds ? 0 : next_ + 1;
    count_ = std::min(count_ + 1, kDipBaselineSeconds);
  }

  std::array<double, kDipBaselineSeconds> fps_{};
  std::array<double, kDipBaselineSeconds> draws_{};
  size_t next_ = 0;
  size_t count_ = 0;
  bool open_ = false;
  uint64_t seq_ = 0;
  DipSummary summary_;
  std::array<uint32_t, kDipCauseCount> cause_counts_{};
  double fps_sum_ = 0.0;
  DipMinute minute_;
};

inline std::string FormatDipSecondLine(const DipStep& step, const DipSecondStats& s,
                                       uint64_t frame) {
  return fmt::format(
      "MCLA_DIP v={} kind=second seq={} sec={} frame={} fps={:.1f} median_fps={:.1f} "
      "ratio={:.2f} cause_hint={} frame_ms={:.2f} draws={:.0f} base_draws={:.0f} "
      "cp_busy_ms={:.2f} cp_work_ms={:.2f} gpu_busy_ms={:.2f} guest_sim_ms={:.2f} "
      "ll_sleep_ms={:.2f} strict_wait_ms={:.2f} fence_wait_ms={:.2f} wrm_ms={:.2f} "
      "upload_ms={:.2f} draw_ms={:.2f} watch_arm_ms={:.2f} present_ms={:.2f} subm={:.1f} "
      "tex_creates={} pso_new={} split={} paused_frames={} unfocused_frames={}",
      kDipVersion, step.seq, step.second, frame, s.fps, step.median_fps,
      step.median_fps > 0.0 ? s.fps / step.median_fps : 0.0, DipCauseName(step.cause), s.frame_ms,
      s.draws, step.baseline_draws, s.cp_busy_ms, s.cp_work_ms, s.gpu_busy_ms, s.guest_sim_ms,
      s.ll_sleep_ms, s.strict_wait_ms, s.fence_wait_ms, s.wrm_ms, s.upload_ms, s.draw_ms,
      s.watch_arm_ms, s.present_ms, s.subm, s.tex_creates, s.pso_new, s.split ? 1 : 0,
      s.paused_frames, s.unfocused_frames);
}

inline std::string FormatDipSummaryLine(const DipSummary& d, uint64_t frame) {
  return fmt::format(
      "MCLA_DIP v={} kind=summary seq={} frame={} seconds={} duration_s={:.1f} min_fps={:.1f} "
      "mean_fps={:.1f} median_fps={:.1f} max_draws={:.0f} cause_hint={}",
      kDipVersion, d.seq, frame, d.seconds, d.duration_s, d.min_fps, d.mean_fps, d.median_fps,
      d.max_draws, DipCauseName(d.cause));
}

inline std::string FormatDipMinuteLine(const DipMinute& m, uint64_t total) {
  return fmt::format(
      "MCLA_DIP v={} kind=minute dips={} seconds={} logged={} suppressed={} min_fps={:.1f} "
      "total={} open_ratio={:.2f} baseline_s={} lines_max={}",
      kDipVersion, m.dips, m.seconds, m.logged, m.suppressed, m.min_fps, total, kDipOpenRatio,
      kDipBaselineSeconds, kDipLinesPerMinute);
}

}  // namespace rex::perf
