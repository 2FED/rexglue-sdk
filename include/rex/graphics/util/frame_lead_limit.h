#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

namespace rex::graphics {

// l90 (M11 KI-074): d3d12_frame_lead_limit bounds how many earlier guest
// frames may still be on the GPU when the command processor opens a frame.
//
// Without it, frame F opens once the closing submission of frame
// F - queue_frames has completed (kQueueFrames = 3), so up to 2 earlier
// frames (F-1, F-2) can still be in flight while F is recorded. With
// limit N (0 < N < queue_frames - 1), frame F also waits for the closing
// submission of frame F - 1 - N: at most N earlier frames are in flight while
// F is recorded. N = 1: frame F waits for frame F-2.
//
// The frame-end gauge (cp_lead_frames, lead2_frames) counts the frame just
// closed too, so with N = 1 it can still read 2 (F and F-1 in flight when F
// ends); the bounded quantity is the open lead (lead_open_frames_max).

// The wait of one frame open is bounded; on a timeout the frame opens anyway
// (as today) and the timeout is counted.
inline constexpr uint32_t kFrameLeadLimitWaitTimeoutMs = 100;

// Returns the guest frame whose closing submission must have completed before
// `frame_opening` is opened, or 0 when the limit adds no wait (off, or not
// tighter than the queue_frames rule, or no such frame yet; guest frames start
// at 1). Pure; the caller looks the frame up in its closing-submission ring.
inline uint64_t FrameLeadLimitAwaitFrame(uint64_t frame_opening, int32_t limit,
                                         uint64_t queue_frames) {
  if (limit <= 0) {
    return 0;
  }
  const uint64_t back = uint64_t(limit) + 1;
  if (back >= queue_frames) {
    // Covered by the existing wait for frame F - queue_frames (or looser).
    return 0;
  }
  if (frame_opening <= back) {
    return 0;
  }
  return frame_opening - back;
}

// Counters of the minute (MCLA_READBACK v=1 minute and mark lines).
struct FrameLeadLimitStats {
  // Frame opens that actually blocked on the limit wait, their time and how
  // many of them gave up after kFrameLeadLimitWaitTimeoutMs.
  uint64_t waits = 0;
  uint64_t wait_us_total = 0;
  uint64_t wait_us_max = 0;
  uint64_t timeouts = 0;
  // Earlier frames still in flight when a frame opens (after any wait).
  uint64_t open_samples = 0;
  uint64_t open_frames_max = 0;
  uint64_t open2_frames = 0;

  void NoteWait(uint64_t elapsed_us, bool reached) {
    ++waits;
    wait_us_total += elapsed_us;
    wait_us_max = std::max(wait_us_max, elapsed_us);
    timeouts += reached ? 0 : 1;
  }
  void NoteOpen(uint64_t earlier_frames_in_flight) {
    ++open_samples;
    open_frames_max = std::max(open_frames_max, earlier_frames_in_flight);
    open2_frames += earlier_frames_in_flight >= 2 ? 1 : 0;
  }
};

// l90: release of a read-back slot buffer (slot growth, eviction).
// last_gpu_submission: the submission of the last GPU copy recorded into the
// buffer (0 = none); completed: the completed submission as polled.
struct ReadbackReleaseDecision {
  // The GPU may still be copying into the buffer.
  bool in_flight = false;
  // Release through resources_for_deletion_ (with the current submission)
  // instead of immediately: d3d12_readback_deferred_release.
  bool deferred = false;
};

inline ReadbackReleaseDecision PlanReadbackBufferRelease(uint64_t last_gpu_submission,
                                                         uint64_t completed,
                                                         bool deferred_release) {
  ReadbackReleaseDecision d;
  d.in_flight = last_gpu_submission != 0 && last_gpu_submission > completed;
  // Every release is deferred with the switch on (also when the tracking
  // finds no copy in flight), so a tracking gap cannot release early.
  d.deferred = deferred_release;
  return d;
}

struct ReadbackReleaseStats {
  uint64_t released = 0;
  // Immediate releases of a buffer whose last copy had not completed (the
  // hazard; 0 by construction with the switch on).
  uint64_t inflight = 0;
  uint64_t deferred = 0;
  // Deferred releases whose last copy had not completed (would have been the
  // hazard without the switch).
  uint64_t deferred_inflight = 0;

  void Note(const ReadbackReleaseDecision& d) {
    ++released;
    if (d.deferred) {
      ++deferred;
      deferred_inflight += d.in_flight ? 1 : 0;
    } else {
      inflight += d.in_flight ? 1 : 0;
    }
  }
};

inline std::string FormatFrameLeadLimitFields(const FrameLeadLimitStats& s, int32_t limit,
                                              const ReadbackReleaseStats& r,
                                              bool deferred_release) {
  return fmt::format(
      " lead_limit={} lead_cap_waits={} lead_cap_wait_ms_total={:.3f} lead_cap_wait_ms_max={:.3f} "
      "lead_cap_timeouts={} lead_open_samples={} lead_open_frames_max={} lead_open2_frames={} "
      "rb_deferred_release={} rb_release={} rb_release_inflight={} rb_release_deferred={} "
      "rb_release_deferred_inflight={}",
      limit, s.waits, double(s.wait_us_total) / 1000.0, double(s.wait_us_max) / 1000.0, s.timeouts,
      s.open_samples, s.open_frames_max, s.open2_frames, deferred_release ? 1 : 0, r.released,
      r.inflight, r.deferred, r.deferred_inflight);
}

// l91 (M11 KI-074): d3d12_frame_lead_strict, the strict lead bound.
//
// The l90 all-runs table (docs/evidence/M11-l90-ab-invalid-and-all-runs-
// 20261111.md) separates the flicker runs from the clean runs by the frame-end
// gauge reaching 2 (lead2_frames > 0) and guest fences stored 2+ frames late
// (fence_late_f2p > 0); limit 1 above bounds only the open lead and leaves the
// frame-end gauge at 2 when the GPU is the bottleneck.
//
// Strict (mode 1): frame F waits at its open for the closing submission of
// frame F-1 (fence only, at most kFrameLeadLimitWaitTimeoutMs, never with the
// device removed). Why this bounds the frame-end gauge to 1: submissions
// complete in order, so once the closing submission of F-1 has completed every
// earlier frame has too; F is recorded after that, so when F ends the only
// frame whose closing submission can still be on the GPU is F itself. And why
// no guest fence is stored 2+ frames late: a fence parsed in frame p waits for
// a submission no later than the closing submission of p (the open one, or the
// last ended one); the open of p+1 waits for exactly that submission and the
// CheckSubmissionFence that follows flushes the queue with frame_current_ =
// p+1, i.e. at most 1 frame late. Both hold for every open whose wait did not
// time out.
//
// Adaptive (mode 2): the same wait, but only while "armed". It is armed (for
// kFrameLeadAdaptiveHoldFrames opens) when lead 2 is imminent by the existing
// state: the frame-end gauge of F-1 read 2 or more, or the head of the
// deferred guest fence queue was parsed at frame F-2 or earlier and has not
// been stored (it is stored 2+ frames late whatever happens now). While armed
// an open waits when F-1 is not complete; every armed open at which F-1 had
// already completed (the GPU kept up without the wait) uses up one frame of
// the hold. Reactive: the frame that shows lead 2 has already happened, so
// adaptive allows about one gauge-2 frame per arming; it saves waits only
// when the GPU has slack (in a steadily GPU-bound scene it waits like strict).
enum class FrameLeadStrictMode : int32_t {
  kOff = 0,
  kStrict = 1,
  kAdaptive = 2,
};

inline FrameLeadStrictMode FrameLeadStrictModeFromCvar(int32_t value) {
  if (value == 1) {
    return FrameLeadStrictMode::kStrict;
  }
  if (value == 2) {
    return FrameLeadStrictMode::kAdaptive;
  }
  return FrameLeadStrictMode::kOff;
}

// Opens of an armed hold that found F-1 already complete before adaptive
// stops waiting.
inline constexpr uint32_t kFrameLeadAdaptiveHoldFrames = 30;

// The guest frame whose closing submission frame `frame_opening` awaits in
// the strict and adaptive modes (F-1), or 0: off, or no earlier frame yet
// (guest frames start at 1). Pure; F-1 is always inside the ring of closing
// submissions (queue_frames >= 2).
inline uint64_t FrameLeadStrictAwaitFrame(uint64_t frame_opening, FrameLeadStrictMode mode) {
  if (mode == FrameLeadStrictMode::kOff || frame_opening < 2) {
    return 0;
  }
  return frame_opening - 1;
}

// Adaptive trigger: lead 2 is imminent. prev_frame_end_gauge: the frame-end
// gauge (frames in flight, the closed frame included) sampled when F-1 ended.
// fence_head_pending / fence_head_frame: the deferred fence queue is not empty
// and its head (the oldest unstored write) was parsed in that frame.
inline bool FrameLeadAdaptiveTrigger(uint64_t frame_opening, uint64_t prev_frame_end_gauge,
                                     bool fence_head_pending, uint64_t fence_head_frame) {
  if (prev_frame_end_gauge >= 2) {
    return true;
  }
  return fence_head_pending && fence_head_frame + 2 <= frame_opening;
}

// The adaptive hold (one per command processor; reset when the mode is not
// adaptive). Decide returns whether this open waits for F-1.
struct FrameLeadAdaptiveState {
  uint32_t hold = 0;

  // trigger: FrameLeadAdaptiveTrigger. target_incomplete: the closing
  // submission of F-1 has not completed (as polled at this open).
  bool Decide(bool trigger, bool target_incomplete) {
    if (trigger) {
      hold = kFrameLeadAdaptiveHoldFrames;
    }
    if (!hold) {
      return false;
    }
    if (!target_incomplete) {
      --hold;
      return false;
    }
    return true;
  }
};

// Counters of the minute (MCLA_READBACK v=1 minute and mark lines, after the
// l90 fields).
struct FrameLeadStrictStats {
  // Opens that actually blocked on the strict / adaptive wait.
  uint64_t waits = 0;
  uint64_t wait_us_total = 0;
  uint64_t wait_us_max = 0;
  uint64_t timeouts = 0;
  // Adaptive only: opens at which the trigger fired, and opens with F-1 not
  // complete that did not wait (not armed).
  uint64_t triggers = 0;
  uint64_t skips = 0;

  void NoteWait(uint64_t elapsed_us, bool reached) {
    ++waits;
    wait_us_total += elapsed_us;
    wait_us_max = std::max(wait_us_max, elapsed_us);
    timeouts += reached ? 0 : 1;
  }
};

inline std::string FormatFrameLeadStrictFields(const FrameLeadStrictStats& s,
                                               FrameLeadStrictMode mode) {
  return fmt::format(
      " lead_strict={} lead_strict_waits={} lead_strict_wait_ms_total={:.3f} "
      "lead_strict_wait_ms_max={:.3f} lead_strict_timeouts={} lead_adaptive_triggers={} "
      "lead_adaptive_skips={}",
      int32_t(mode), s.waits, double(s.wait_us_total) / 1000.0, double(s.wait_us_max) / 1000.0,
      s.timeouts, s.triggers, s.skips);
}

// l97 (M11 KI-074 / KI-076): d3d12_frame_lead_strict_low_latency, "low
// latency replaces strict".
//
// The l96 PC runs (docs/evidence/M11-l96-pc-analysis-20261113.md): with the
// strict bound on, the Reflex sleep has nothing left to do (sim-to-present
// 36.1 ms, the same as markers only); with strict off, Reflex alone cut it to
// 12.6 ms at +1.9 fps and -2.5 W with no flicker in 13 night minutes, but left
// lead-2 frames (12/min) and late guest fences (58/min) that strict prevents.
// So: while the low-latency sleep is active (rex::ui::low_latency::
// EvaluateLeadActive, asked at every frame open), the effective strict mode
// of that frame is the replacement (1: off, 2: adaptive); whenever the sleep
// is not active the configured d3d12_frame_lead_strict applies on that same
// frame. A guard latches the configured mode back for the session when the
// relaxed frames show too many lead-2 frames.
enum class FrameLeadLowLatencyMode : int32_t {
  kOff = 0,        // strict decided by d3d12_frame_lead_strict only
  kStrictOff = 1,  // low latency active: strict off for the frame
  kAdaptive = 2,   // low latency active: adaptive for the frame
};

inline FrameLeadLowLatencyMode FrameLeadLowLatencyModeFromCvar(int32_t value) {
  if (value == 1) {
    return FrameLeadLowLatencyMode::kStrictOff;
  }
  if (value == 2) {
    return FrameLeadLowLatencyMode::kAdaptive;
  }
  return FrameLeadLowLatencyMode::kOff;
}

// Guard defaults: more than 80 lead-2 frames among the last 2700 relaxed
// frames (about one minute at 45 fps; 81 = 3.0 %) latch the configured mode.
// From l96 reflex-nostrict (14 minute lines): the largest minute had 53
// lead-2 frames in 1934 frames (the loading minute, 2.7 %), the largest
// driving minute 40 in 2783 (1.4 %), and no two adjacent minutes sum to more
// than 53, so no 2700-frame window of that run exceeded 53 (< 81). The l90
// limit-1 flicker run had 91-94 per minute (> 80).
inline constexpr int32_t kFrameLeadLowLatencyGuardFramesDefault = 2700;
inline constexpr int32_t kFrameLeadLowLatencyGuardLead2Default = 80;
inline constexpr uint32_t kFrameLeadLowLatencyGuardFramesMax = 16384;
// MCLA_LEAD_LL kind=state lines per session (every change is still counted).
inline constexpr uint32_t kFrameLeadLowLatencyStateLinesMax = 256;

// The strict mode of one frame. latched: the guard has tripped.
inline FrameLeadStrictMode FrameLeadEffectiveStrictMode(FrameLeadStrictMode configured,
                                                        FrameLeadLowLatencyMode low_latency,
                                                        bool active, bool latched) {
  if (low_latency == FrameLeadLowLatencyMode::kOff || !active || latched) {
    return configured;
  }
  return low_latency == FrameLeadLowLatencyMode::kStrictOff ? FrameLeadStrictMode::kOff
                                                            : FrameLeadStrictMode::kAdaptive;
}

// Sliding window over the last `size` pushes: how many were lead-2 frames.
// A new size empties the window; size 0 keeps nothing.
class FrameLeadLead2Window {
 public:
  uint32_t Push(bool lead2, uint32_t size) {
    size = std::min(size, kFrameLeadLowLatencyGuardFramesMax);
    if (size != size_) {
      Reset(size);
    }
    if (!size_) {
      return 0;
    }
    if (filled_ == size_) {
      ones_ -= Get(next_) ? 1 : 0;
    } else {
      ++filled_;
    }
    Set(next_, lead2);
    ones_ += lead2 ? 1 : 0;
    next_ = next_ + 1 == size_ ? 0 : next_ + 1;
    return ones_;
  }
  uint32_t ones() const { return ones_; }
  uint32_t filled() const { return filled_; }
  uint32_t size() const { return size_; }

 private:
  void Reset(uint32_t size) {
    size_ = size;
    filled_ = next_ = ones_ = 0;
    bits_.assign((size + 63) / 64, 0);
  }
  bool Get(uint32_t i) const { return (bits_[i / 64] >> (i % 64)) & 1; }
  void Set(uint32_t i, bool v) {
    const uint64_t bit = uint64_t(1) << (i % 64);
    bits_[i / 64] = v ? (bits_[i / 64] | bit) : (bits_[i / 64] & ~bit);
  }
  std::vector<uint64_t> bits_;
  uint32_t size_ = 0;
  uint32_t filled_ = 0;
  uint32_t next_ = 0;
  uint32_t ones_ = 0;
};

// Counters of the minute (MCLA_READBACK v=1 minute and mark lines, appended).
struct FrameLeadLowLatencyStats {
  // Opens with the replacement applied (low latency active, guard not latched).
  uint64_t active_frames = 0;
  // Opens with the replacement requested but not applied (low latency not
  // active, or the guard latched): the configured mode applied.
  uint64_t fallback_frames = 0;
  uint64_t guard_trips = 0;
  // active <-> inactive transitions.
  uint64_t changes = 0;
  // Every open by its effective strict mode (0 off, 1 strict, 2 adaptive).
  std::array<uint64_t, 3> effective{};
  // Largest lead-2 count of the guard window seen in the minute.
  uint32_t window_lead2_max = 0;
};

struct FrameLeadLowLatencyDecision {
  FrameLeadStrictMode effective = FrameLeadStrictMode::kOff;
  bool relaxed = false;
  // The first open with the mode on, or active flipped.
  bool changed = false;
  // Log the MCLA_LEAD_LL state line / the one "capped" line.
  bool log_state = false;
  bool log_capped = false;
};

// One per command processor.
struct FrameLeadLowLatencyState {
  bool latched = false;  // for the session
  bool evaluated = false;
  bool last_active = false;
  bool open_relaxed = false;  // the frame opened last
  uint32_t state_lines = 0;
  FrameLeadLead2Window window;
  FrameLeadLowLatencyStats stats;

  FrameLeadLowLatencyDecision OnFrameOpen(FrameLeadStrictMode configured,
                                          FrameLeadLowLatencyMode low_latency, bool active) {
    FrameLeadLowLatencyDecision d;
    if (low_latency == FrameLeadLowLatencyMode::kOff) {
      evaluated = false;
      open_relaxed = false;
      d.effective = configured;
      ++stats.effective[size_t(d.effective)];
      return d;
    }
    d.changed = !evaluated || active != last_active;
    if (d.changed && evaluated) {
      ++stats.changes;
    }
    if (d.changed) {
      if (state_lines < kFrameLeadLowLatencyStateLinesMax) {
        d.log_state = true;
        ++state_lines;
      } else if (state_lines == kFrameLeadLowLatencyStateLinesMax) {
        d.log_capped = true;
        ++state_lines;
      }
    }
    evaluated = true;
    last_active = active;
    d.relaxed = active && !latched;
    d.effective = FrameLeadEffectiveStrictMode(configured, low_latency, active, latched);
    open_relaxed = d.relaxed;
    ++(d.relaxed ? stats.active_frames : stats.fallback_frames);
    ++stats.effective[size_t(d.effective)];
    return d;
  }

  // The end of the frame opened last: frame-end gauge (frames in flight, this
  // one included). Only relaxed frames enter the guard window. Returns true
  // when the guard trips now (more than guard_lead2 lead-2 frames among the
  // last guard_frames relaxed frames; guard_frames 0 disables the guard).
  bool OnFrameEnd(uint64_t frames_in_flight, int32_t guard_frames, int32_t guard_lead2) {
    if (!open_relaxed) {
      return false;
    }
    open_relaxed = false;
    const uint32_t size = guard_frames > 0 ? uint32_t(guard_frames) : 0;
    const uint32_t ones = window.Push(frames_in_flight >= 2, size);
    stats.window_lead2_max = std::max(stats.window_lead2_max, ones);
    if (latched || !size || guard_lead2 < 0 || ones <= uint32_t(guard_lead2)) {
      return false;
    }
    latched = true;
    ++stats.guard_trips;
    return true;
  }
};

inline std::string FormatFrameLeadLowLatencyFields(const FrameLeadLowLatencyStats& s,
                                                   FrameLeadLowLatencyMode mode, bool latched,
                                                   int32_t guard_frames, int32_t guard_lead2) {
  return fmt::format(
      " lead_ll_mode={} lead_ll_active_frames={} lead_ll_fallback_frames={} "
      "lead_ll_guard_trips={} lead_ll_eff_hist={},{},{} lead_ll_latched={} lead_ll_changes={} "
      "lead_ll_window_lead2_max={} lead_ll_guard_frames={} lead_ll_guard_lead2={}",
      int32_t(mode), s.active_frames, s.fallback_frames, s.guard_trips, s.effective[0],
      s.effective[1], s.effective[2], latched ? 1 : 0, s.changes, s.window_lead2_max, guard_frames,
      guard_lead2);
}

inline std::string FormatFrameLeadLowLatencyStateLine(bool active, std::string_view reason,
                                                      uint64_t frame, FrameLeadLowLatencyMode mode,
                                                      FrameLeadStrictMode configured,
                                                      FrameLeadStrictMode effective, bool latched) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=state active={} reason={} frame={} ll_mode={} "
      "configured_strict={} effective_strict={} latched={}",
      active ? 1 : 0, reason, frame, int32_t(mode), int32_t(configured), int32_t(effective),
      latched ? 1 : 0);
}

inline std::string FormatFrameLeadLowLatencyGuardLine(uint64_t frame, uint32_t lead2,
                                                      uint32_t window_frames, int32_t guard_frames,
                                                      int32_t guard_lead2,
                                                      FrameLeadStrictMode configured) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_trip frame={} lead2_in_window={} window_filled={} "
      "guard_frames={} guard_lead2={} strict_now={} (latched for the session)",
      frame, lead2, window_frames, guard_frames, guard_lead2, int32_t(configured));
}

}  // namespace rex::graphics
