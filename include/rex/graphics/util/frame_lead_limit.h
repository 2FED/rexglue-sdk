#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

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

}  // namespace rex::graphics
