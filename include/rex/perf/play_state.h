/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l116 play state, thin and repeat frames
 */

#pragma once

// l116 (M11 KI-087 / KI-086, docs/evidence/M11-l116-sdk-guard-and-thin-frames-20261119.md).
//
// The play state of a command-processor frame: whether the frame says
// anything about play. The host publishes two signals (lock-free):
//   - the window focus (rex_play_window_focus, from the host's window focus
//     events; focused until the host says otherwise);
//   - the game's own pause (rex_play_game_paused, from the host's menu-state
//     hook: the simulation pause, the local pause or the deactivated racer,
//     the same signal that forces the 60 Hz UI cap in the unlocked mode).
// PlayFrameFilter turns them plus the frame interval and GPU time into a
// per-frame skip reason (used by the lead-2 guard, frame_lead_limit.h): the
// frame is skipped while unfocused or paused, for kPlaySettleFrames frames
// after either ends, and when its interval or GPU time is more than
// kPlayOutlierFactor x the running median of play frames (an outlier).
//
// ThinFrameDetector (MCLA_THIN kind=frame), SwapWriteTracker (repeat
// presents) and BlackFrameDetector (MCLA_BLACK) are the KI-086 probes.
//
// Everything above the runtime section is pure (no globals, no OS calls) and
// unit-tested in tests/unit/core/play_state_test.cpp.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::perf {

enum class PlayState : uint8_t {
  kPlay = 0,
  kPaused = 1,     // the game's own pause / menu limiter (host signal)
  kUnfocused = 2,  // the game window is not focused (host signal)
};

inline const char* PlayStateName(PlayState s) {
  switch (s) {
    case PlayState::kPlay:
      return "play";
    case PlayState::kPaused:
      return "paused";
    case PlayState::kUnfocused:
      return "unfocused";
  }
  return "?";
}

// Unfocused wins over paused (an alt-tab pauses the game too).
constexpr PlayState PlayStateFrom(bool focused, bool paused) {
  return !focused ? PlayState::kUnfocused : (paused ? PlayState::kPaused : PlayState::kPlay);
}

// Why a frame is kept out of the lead-2 guard (none = counted).
enum class PlaySkip : uint8_t { kNone = 0, kUnfocused, kPaused, kOutlier, kCount };
inline constexpr size_t kPlaySkipReasons = 3;  // unfocused, paused, outlier

inline const char* PlaySkipName(PlaySkip s) {
  switch (s) {
    case PlaySkip::kNone:
      return "none";
    case PlaySkip::kUnfocused:
      return "unfocused";
    case PlaySkip::kPaused:
      return "paused";
    case PlaySkip::kOutlier:
      return "outlier";
    default:
      return "?";
  }
}

// Index into a [unfocused, paused, outlier] counter array (kNone: none).
constexpr size_t PlaySkipIndex(PlaySkip s) {
  return s == PlaySkip::kNone ? kPlaySkipReasons : size_t(s) - 1;
}

inline std::string FormatPlaySkipCounts(const std::array<uint64_t, kPlaySkipReasons>& c) {
  return fmt::format("unfocused:{},paused:{},outlier:{}", c[0], c[1], c[2]);
}

// Frames after the end of an unfocused or paused span that are still skipped
// with the same reason (the resume and pause-exit frames: 35-105 ms frames
// and Reflex stale-sleep fallbacks in l115). About 2 s at 60 fps.
inline constexpr uint32_t kPlaySettleFrames = 120;
// A play frame whose interval or GPU time is above this factor times the
// running median of play frames is an outlier.
inline constexpr uint32_t kPlayOutlierFactor = 3;
// Running medians over the last kPlayBaselineWindow play frames, recomputed
// every kPlayBaselineRefresh pushes, used once kPlayBaselineMin are in.
inline constexpr size_t kPlayBaselineWindow = 255;
inline constexpr size_t kPlayBaselineMin = 64;
inline constexpr uint32_t kPlayBaselineRefresh = 32;

// Running median with a cached value (O(1) push, an O(n) refresh every
// kPlayBaselineRefresh pushes).
class PlayBaselineMedian {
 public:
  void Push(uint32_t v) {
    ring_[next_] = v;
    next_ = next_ + 1 == kPlayBaselineWindow ? 0 : next_ + 1;
    if (count_ < kPlayBaselineWindow) {
      ++count_;
    }
    if (++since_refresh_ >= kPlayBaselineRefresh || count_ == kPlayBaselineMin) {
      Refresh();
    }
  }
  bool ready() const { return count_ >= kPlayBaselineMin && cached_ > 0; }
  // The cached median (0 until kPlayBaselineMin values are in).
  uint32_t median() const { return count_ >= kPlayBaselineMin ? cached_ : 0; }
  size_t count() const { return count_; }

 private:
  void Refresh() {
    since_refresh_ = 0;
    std::array<uint32_t, kPlayBaselineWindow> copy;
    std::copy_n(ring_.begin(), count_, copy.begin());
    auto middle = copy.begin() + count_ / 2;
    std::nth_element(copy.begin(), middle, copy.begin() + count_);
    cached_ = *middle;
  }
  std::array<uint32_t, kPlayBaselineWindow> ring_{};
  size_t next_ = 0;
  size_t count_ = 0;
  uint32_t since_refresh_ = 0;
  uint32_t cached_ = 0;
};

struct PlayFrameInputs {
  PlayState state = PlayState::kPlay;
  bool have_interval = false;
  uint64_t interval_us = 0;
  bool have_gpu = false;
  uint64_t gpu_us = 0;  // GPU busy of the frame (resolved timestamps, lag up to 2 frames)
};

struct PlayFrameResult {
  PlayState state = PlayState::kPlay;
  PlaySkip skip = PlaySkip::kNone;
  bool settling = false;           // a play frame inside the settle span
  uint64_t since_play_frames = 0;  // play frames since the last non-play frame (1 = first)
  bool outlier_interval = false;
  bool outlier_gpu = false;
};

// One per command processor (CP thread), fed at every frame end.
class PlayFrameFilter {
 public:
  PlayFrameResult Classify(const PlayFrameInputs& in) {
    PlayFrameResult r;
    r.state = in.state;
    if (in.state != PlayState::kPlay) {
      settle_left_ = kPlaySettleFrames;
      settle_reason_ = in.state == PlayState::kUnfocused ? PlaySkip::kUnfocused : PlaySkip::kPaused;
      since_play_ = 0;
      r.skip = settle_reason_;
      return r;
    }
    r.since_play_frames = ++since_play_;
    // The decision uses the baselines before this frame enters them.
    r.outlier_interval = in.have_interval && interval_.ready() &&
                         in.interval_us > uint64_t(kPlayOutlierFactor) * interval_.median();
    r.outlier_gpu =
        in.have_gpu && gpu_.ready() && in.gpu_us > uint64_t(kPlayOutlierFactor) * gpu_.median();
    // Every play frame (settle and outliers included) enters the baselines:
    // the median ignores a few outliers, and a lasting new level is learnt.
    if (in.have_interval) {
      interval_.Push(uint32_t(std::min<uint64_t>(in.interval_us, UINT32_MAX)));
    }
    if (in.have_gpu) {
      gpu_.Push(uint32_t(std::min<uint64_t>(in.gpu_us, UINT32_MAX)));
    }
    if (settle_left_) {
      --settle_left_;
      r.settling = true;
      r.skip = settle_reason_;
      return r;
    }
    if (r.outlier_interval || r.outlier_gpu) {
      r.skip = PlaySkip::kOutlier;
    }
    return r;
  }
  uint32_t interval_median_us() const { return interval_.median(); }
  uint32_t gpu_median_us() const { return gpu_.median(); }
  uint32_t settle_left() const { return settle_left_; }

 private:
  PlayBaselineMedian interval_;
  PlayBaselineMedian gpu_;
  uint32_t settle_left_ = 0;
  PlaySkip settle_reason_ = PlaySkip::kNone;
  uint64_t since_play_ = 0;
};

// ---------------------------------------------------------------------------
// KI-086 (a): thin frames. A frame presented during play (state play) whose
// GPU busy is below kThinGpuUs or whose draws are below kThinDrawsPercent of
// the running median draws of play frames. Rate-limited lines.
// ---------------------------------------------------------------------------
inline constexpr uint64_t kThinGpuUs = 1000;
inline constexpr uint32_t kThinDrawsPercent = 25;
inline constexpr uint32_t kThinLinesPerMinute = 20;

struct ThinInputs {
  PlayState state = PlayState::kPlay;
  bool settling = false;
  uint64_t since_play_frames = 0;
  uint64_t frame = 0;
  uint64_t draws = 0;
  bool have_gpu = false;
  uint64_t gpu_us = 0;
  uint64_t interval_us = 0;
  bool ui_cap = false;  // the SDK's UI cap (stock vblank rate) is on
};

struct ThinStep {
  bool thin = false;
  bool log = false;
  bool by_gpu = false;
  bool by_draws = false;
  uint32_t base_draws = 0;
};

struct ThinMinute {
  uint64_t thin = 0;
  uint64_t logged = 0;
  uint64_t suppressed = 0;
  uint64_t by_gpu = 0;
  uint64_t by_draws = 0;
  uint64_t settling = 0;  // thin frames within the settle span after a pause / unfocus
  uint64_t ui_cap = 0;    // thin frames with the UI cap on
  // l117: play frames whose GPU time read exactly 0 (timing missing, not a
  // thin frame: never counted as by_gpu).
  uint64_t gpu_zero = 0;
};

class ThinFrameDetector {
 public:
  ThinStep OnFrame(const ThinInputs& in) {
    ThinStep s;
    if (in.state != PlayState::kPlay) {
      return s;
    }
    s.base_draws = draws_.median();
    // l117: a GPU time of exactly 0 means the timing is not available for
    // this frame (l116: 87 of 189 by=gpu lines were settled play frames with
    // normal draw counts and gpu_ms=0.00); it is counted, not reported.
    const bool gpu_zero = in.have_gpu && in.gpu_us == 0;
    minute_.gpu_zero += gpu_zero ? 1 : 0;
    s.by_gpu = in.have_gpu && !gpu_zero && in.gpu_us < kThinGpuUs;
    s.by_draws = draws_.ready() && in.draws * 100 < uint64_t(kThinDrawsPercent) * s.base_draws;
    draws_.Push(uint32_t(std::min<uint64_t>(in.draws, UINT32_MAX)));
    s.thin = s.by_gpu || s.by_draws;
    if (!s.thin) {
      return s;
    }
    ++seq_;
    ++minute_.thin;
    minute_.by_gpu += s.by_gpu ? 1 : 0;
    minute_.by_draws += s.by_draws ? 1 : 0;
    minute_.settling += in.settling ? 1 : 0;
    minute_.ui_cap += in.ui_cap ? 1 : 0;
    if (minute_.logged < kThinLinesPerMinute) {
      ++minute_.logged;
      s.log = true;
    } else {
      ++minute_.suppressed;
    }
    return s;
  }
  ThinMinute TakeMinute() {
    const ThinMinute m = minute_;
    minute_ = {};
    return m;
  }
  uint64_t seq() const { return seq_; }

 private:
  PlayBaselineMedian draws_;
  ThinMinute minute_;
  uint64_t seq_ = 0;
};

inline std::string FormatThinFrameLine(const ThinStep& s, const ThinInputs& in, uint64_t seq) {
  return fmt::format(
      "MCLA_THIN v=1 kind=frame frame={} by={} draws={} base_draws={} gpu_ms={} frame_ms={:.1f} "
      "since_play_frames={} settling={} ui_cap={} fade=na seq={}",
      in.frame, s.by_gpu && s.by_draws ? "both" : (s.by_gpu ? "gpu" : "draws"), in.draws,
      s.base_draws, in.have_gpu ? fmt::format("{:.2f}", double(in.gpu_us) / 1000.0) : "na",
      double(in.interval_us) / 1000.0, in.since_play_frames, in.settling ? 1 : 0, in.ui_cap ? 1 : 0,
      seq);
}

// ---------------------------------------------------------------------------
// KI-086 (b): repeat presents. Guest memory written by resolves since the
// previous swap; a swap whose source (texture fetch constant 0) was not
// inside any of them presents a surface that was not written in that frame.
// ---------------------------------------------------------------------------
enum class SwapSource : uint8_t {
  kWritten,  // the swap source was resolved to since the previous swap
  kRepeat,   // not written since the previous swap
  kUnknown,  // more resolves than tracked; not decided
};

struct SwapWriteCounters {
  uint64_t swaps = 0;
  uint64_t written = 0;
  uint64_t repeat = 0;
  uint64_t unknown = 0;
};

class SwapWriteTracker {
 public:
  static constexpr size_t kMaxRanges = 64;
  static constexpr uint32_t kPhysicalMask = 0x1FFFFFFFu;

  struct Range {
    uint32_t address = 0;
    uint32_t length = 0;
    bool delivered = false;  // also copied into guest memory by the CP (read-back)
  };

  void OnWrite(uint32_t address, uint32_t length) {
    if (!length) {
      return;
    }
    if (count_ == kMaxRanges) {
      overflow_ = true;
      return;
    }
    ranges_[count_++] = {address & kPhysicalMask, length, false};
  }
  // The read-back path copied [address, +length) into guest memory.
  void OnDeliver(uint32_t address, uint32_t length) {
    address &= kPhysicalMask;
    for (size_t i = count_; i-- > 0;) {
      if (ranges_[i].address == address && ranges_[i].length == length) {
        ranges_[i].delivered = true;
        return;
      }
    }
  }
  // A swap of the surface at `base`; `range_out` (if not null) receives the
  // newest write containing it. The tracked writes restart.
  SwapSource OnSwap(uint32_t base, Range* range_out = nullptr) {
    base &= kPhysicalMask;
    SwapSource source = overflow_ ? SwapSource::kUnknown : SwapSource::kRepeat;
    for (size_t i = count_; i-- > 0;) {
      const Range& r = ranges_[i];
      if (base >= r.address && base - r.address < r.length) {
        source = SwapSource::kWritten;
        if (range_out) {
          *range_out = r;
        }
        break;
      }
    }
    ++counters_.swaps;
    switch (source) {
      case SwapSource::kWritten:
        ++counters_.written;
        break;
      case SwapSource::kRepeat:
        ++counters_.repeat;
        break;
      case SwapSource::kUnknown:
        ++counters_.unknown;
        break;
    }
    count_ = 0;
    overflow_ = false;
    return source;
  }
  SwapWriteCounters TakeCounters() {
    const SwapWriteCounters c = counters_;
    counters_ = {};
    return c;
  }
  const SwapWriteCounters& counters() const { return counters_; }

 private:
  std::array<Range, kMaxRanges> ranges_{};
  size_t count_ = 0;
  bool overflow_ = false;
  SwapWriteCounters counters_;
};

// ---------------------------------------------------------------------------
// KI-086 (c): black frames, from the bytes the read-back path already copied
// into guest memory (no new GPU read-back). kBlackSamples 32-bit texels of an
// 8:8:8:8 surface, spread evenly over its resolved range (the tiling only
// permutes texels, so an even spread is still an even sample). The alpha byte
// lane is not known (endianness, format swizzle), so the per-lane means are
// sorted and the three smallest are taken as the colour lanes (the largest
// lane is either alpha or the brightest colour; dropping it is conservative).
// ---------------------------------------------------------------------------
inline constexpr size_t kBlackSamples = 144;   // a 16 x 9 grid's worth
inline constexpr double kBlackMaxLevel = 3.0;  // of 255: colour lanes all below
inline constexpr double kBlackBrightLevel = 20.0;
// A texel is bright when its second-largest byte is above this.
inline constexpr uint32_t kBlackTexelBright = 24;
// The neighbours (previous / next checked swap) must be at most this many
// swaps away.
inline constexpr uint64_t kBlackMaxGap = 4;
inline constexpr uint32_t kBlackLinesPerMinute = 10;

struct LumaSample {
  bool valid = false;
  uint64_t swap = 0;   // swap sequence number
  uint64_t frame = 0;  // CP frame
  double level = 0.0;  // the largest of the three smallest lane means (0..255)
  uint32_t bright_permille = 0;
  bool play = false;
};

// Samples `bytes` (`length` bytes of a 32-bit-per-texel surface).
inline LumaSample SampleLuma(const uint8_t* bytes, uint32_t length) {
  LumaSample s;
  const uint32_t texels = length / 4;
  if (!bytes || texels < kBlackSamples) {
    return s;
  }
  std::array<uint64_t, 4> lane{};
  uint32_t bright = 0;
  for (size_t i = 0; i < kBlackSamples; ++i) {
    // The middle of each of kBlackSamples equal parts.
    const uint64_t t = (uint64_t(2 * i + 1) * texels) / (2 * kBlackSamples);
    const uint8_t* p = bytes + t * 4;
    std::array<uint8_t, 4> b = {p[0], p[1], p[2], p[3]};
    for (size_t k = 0; k < 4; ++k) {
      lane[k] += b[k];
    }
    std::sort(b.begin(), b.end());
    bright += b[2] > kBlackTexelBright ? 1 : 0;
  }
  std::array<double, 4> mean{};
  for (size_t k = 0; k < 4; ++k) {
    mean[k] = double(lane[k]) / double(kBlackSamples);
  }
  std::sort(mean.begin(), mean.end());
  s.valid = true;
  s.level = mean[2];
  s.bright_permille = uint32_t(bright * 1000 / kBlackSamples);
  return s;
}

inline bool LumaIsBlack(const LumaSample& s) {
  return s.valid && s.level < kBlackMaxLevel && s.bright_permille < 20;
}
inline bool LumaIsLit(const LumaSample& s) {
  return s.valid && (s.level > kBlackBrightLevel || s.bright_permille > 100);
}

struct BlackMinute {
  uint64_t checked = 0;    // swaps with a sample
  uint64_t unchecked = 0;  // swaps without one (source not delivered this frame, other format)
  uint64_t black_samples = 0;
  uint64_t black = 0;  // isolated black frames (N black, neighbours lit)
  uint64_t logged = 0;
};

// Keeps the last two checked samples; an isolated black sample is reported
// when the next checked sample arrives (one swap later at the earliest).
class BlackFrameDetector {
 public:
  // A swap without a sample.
  void OnUnchecked() { ++minute_.unchecked; }
  // A checked swap. Returns true (and fills `black`, `before`, `after`) when
  // the previous checked sample was an isolated black frame.
  bool OnSample(const LumaSample& s, LumaSample* black = nullptr, LumaSample* before = nullptr) {
    ++minute_.checked;
    minute_.black_samples += LumaIsBlack(s) ? 1 : 0;
    bool found = false;
    if (prev_.valid && prev2_.valid && LumaIsBlack(prev_) && LumaIsLit(prev2_) && LumaIsLit(s) &&
        prev_.swap - prev2_.swap <= kBlackMaxGap && s.swap - prev_.swap <= kBlackMaxGap) {
      found = true;
      ++minute_.black;
      if (black) {
        *black = prev_;
      }
      if (before) {
        *before = prev2_;
      }
    }
    prev2_ = prev_;
    prev_ = s;
    return found;
  }
  // true when the line is within the budget.
  bool NoteLogged() {
    if (minute_.logged >= kBlackLinesPerMinute) {
      return false;
    }
    ++minute_.logged;
    return true;
  }
  BlackMinute TakeMinute() {
    const BlackMinute m = minute_;
    minute_ = {};
    return m;
  }

 private:
  LumaSample prev_;
  LumaSample prev2_;
  BlackMinute minute_;
};

inline std::string FormatBlackLine(const LumaSample& black, const LumaSample& before,
                                   const LumaSample& after) {
  return fmt::format(
      "MCLA_BLACK v=1 frame={} swap={} level={:.1f} bright_permille={} play={} prev_swap={} "
      "prev_level={:.1f} next_swap={} next_level={:.1f} source=readback_delivered",
      black.frame, black.swap, black.level, black.bright_permille, black.play ? 1 : 0, before.swap,
      before.level, after.swap, after.level);
}

inline std::string FormatThinMinuteLine(const ThinMinute& t, const SwapWriteCounters& w,
                                        const BlackMinute& b, bool black_probe) {
  return fmt::format(
      "MCLA_THIN v=1 kind=minute thin={} logged={} suppressed={} by_gpu={} by_draws={} "
      "settling={} ui_cap={} swaps={} swap_written={} repeat_presents={} swap_unknown={} "
      "black_probe={} black_checked={} black_unchecked={} black_samples={} black={} gpu_ms_lt={} "
      "draws_pct_lt={} lines_max={} gpu_zero={}",
      t.thin, t.logged, t.suppressed, t.by_gpu, t.by_draws, t.settling, t.ui_cap, w.swaps,
      w.written, w.repeat, w.unknown, black_probe ? 1 : 0, b.checked, b.unchecked, b.black_samples,
      b.black, double(kThinGpuUs) / 1000.0, kThinDrawsPercent, kThinLinesPerMinute, t.gpu_zero);
}

// ---------------------------------------------------------------------------
// Runtime state (rexruntime, perf_split.cpp). Thread-safe, lock-free.
// ---------------------------------------------------------------------------

struct HostPlayState {
  bool focused = true;
  bool paused = false;
  bool focus_reported = false;   // the host has published the focus at least once
  bool paused_reported = false;  // the host has published the pause at least once
};
void SetHostWindowFocused(bool focused);
void SetHostGamePaused(bool paused);
HostPlayState GetHostPlayState();

}  // namespace rex::perf

// C entry points for hosts that resolve them at run time (GetProcAddress on
// rexruntime.dll), so a host still builds and runs against an SDK without
// them.
extern "C" {
// 1 for this layer.
uint32_t rex_play_abi_version(void);
// The game window gained (1) or lost (0) the focus.
void rex_play_window_focus(int focused);
// The game's own pause / menu limiter state (1 paused, 0 running).
void rex_play_game_paused(int paused);
}
