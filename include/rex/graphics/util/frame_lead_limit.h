#pragma once

#include <algorithm>
#include <array>
#include <cstdint>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <rex/perf/play_state.h>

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
  // l99: empties the window, keeping its size (guard re-arm).
  void Clear() { Reset(size_); }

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
  // l99 guard actions: re-arms (action 2) and would-be trips (action 3, each
  // time the window goes above the threshold).
  uint64_t guard_rearms = 0;
  uint64_t guard_would_trip = 0;
  // l116: frame ends kept out of the guard (unfocused, paused, outlier),
  // the lead-2 frames among the relaxed ones, and session latches (action 4).
  std::array<uint64_t, rex::perf::kPlaySkipReasons> skipped{};
  uint64_t skipped_lead2 = 0;
  uint64_t session_latches = 0;
};

// l99 (docs/evidence/M11-l99-sdk-hitch-20261113.md): what a guard trip does
// (d3d12_frame_lead_strict_low_latency_guard_action). The l98 pc/auto soak
// tripped the l97 guard after 5 minutes (81 lead-2 frames in 2700) and ran
// the strict bound for 90 % of the session.
enum class FrameLeadGuardAction : int32_t {
  kLatch = 0,  // l97: the configured mode for the rest of the session
  kAdaptive =
      1,  // adaptive (instead of the configured mode) while the sleep is active, for the session
  kRearm = 2,    // the configured mode until guard_rearm_frames clean frames, then relaxed again
  kObserve = 3,  // observe only: count would-be trips, never change the mode
  // l116 (KI-087), the SDK default: the configured mode for a cool-down of
  // counted play time, then relaxed again; quick re-trips double the
  // cool-down up to a cap, after which the trip latches for the session.
  kCooldown = 4,
};

inline FrameLeadGuardAction FrameLeadGuardActionFromCvar(int32_t value) {
  switch (value) {
    case 1:
      return FrameLeadGuardAction::kAdaptive;
    case 2:
      return FrameLeadGuardAction::kRearm;
    case 3:
      return FrameLeadGuardAction::kObserve;
    case 4:
      return FrameLeadGuardAction::kCooldown;
    default:
      return FrameLeadGuardAction::kLatch;
  }
}

// l116 (KI-087, docs/evidence/M11-l116-sdk-guard-and-thin-frames-20261119.md):
// the cool-down of guard action 4. After a trip the configured strict mode
// applies until cooldown_s << backoff seconds of counted play (frames that are
// not skipped, see rex::perf::PlayFrameFilter) have passed; then the window is
// emptied and the bound is replaced again (kind=guard_rearm). A trip within
// retrip_s seconds of counted play after a re-arm is a quick re-trip and
// raises the backoff by one (60, 120, 240, 480 s with the defaults); a later
// trip starts at backoff 0 again. A quick re-trip that would go above
// backoff_max latches the configured mode for the session.
inline constexpr int32_t kFrameLeadGuardCooldownSDefault = 60;
inline constexpr int32_t kFrameLeadGuardCooldownSMax = 3600;
inline constexpr int32_t kFrameLeadGuardBackoffMaxDefault = 3;
inline constexpr int32_t kFrameLeadGuardBackoffMaxMax = 16;
inline constexpr int32_t kFrameLeadGuardRetripSDefault = 300;
inline constexpr int32_t kFrameLeadGuardRetripSMax = 86400;
// The longest cool-down (backoff applied), so the shift cannot overflow.
inline constexpr uint64_t kFrameLeadGuardCooldownCapS = 86400;

struct FrameLeadGuardCooldown {
  int32_t cooldown_s = kFrameLeadGuardCooldownSDefault;
  int32_t backoff_max = kFrameLeadGuardBackoffMaxDefault;
  int32_t retrip_s = kFrameLeadGuardRetripSDefault;
};

inline uint64_t FrameLeadGuardCooldownUs(const FrameLeadGuardCooldown& c, uint32_t backoff) {
  const uint64_t base = uint64_t(std::max<int32_t>(c.cooldown_s, 1));
  const uint64_t s = backoff >= 32
                         ? kFrameLeadGuardCooldownCapS
                         : std::min<uint64_t>(base << backoff, kFrameLeadGuardCooldownCapS);
  return s * 1000000;
}

// One frame end as the guard sees it: why the frame is kept out (none: it
// counts) and its interval (counted play time of the cool-down).
struct FrameLeadGuardFrame {
  rex::perf::PlaySkip skip = rex::perf::PlaySkip::kNone;
  uint64_t interval_us = 0;
};

// What the guard is doing (MCLA_LEAD_LL lines and the minute fields).
enum class FrameLeadGuardStateKind : uint8_t {
  kRelaxed,   // not latched
  kCooldown,  // action 4, in a cool-down
  kLatched,   // latched (actions 0-2; action 2 until its clean frames)
  kSession,   // action 4, latched for the session (backoff cap)
};

inline const char* FrameLeadGuardStateName(FrameLeadGuardStateKind k) {
  switch (k) {
    case FrameLeadGuardStateKind::kRelaxed:
      return "relaxed";
    case FrameLeadGuardStateKind::kCooldown:
      return "cooldown";
    case FrameLeadGuardStateKind::kLatched:
      return "latched";
    case FrameLeadGuardStateKind::kSession:
      return "session";
  }
  return "?";
}

// Clean frames (frames opened with the low-latency sleep active whose
// frame-end gauge was below 2) after a trip before action 2 re-arms: about two
// minutes at 45 fps.
inline constexpr int32_t kFrameLeadLowLatencyGuardRearmFramesDefault = 5400;
inline constexpr int32_t kFrameLeadLowLatencyGuardRearmFramesMax = 1 << 20;

// The strict mode of one frame with the l99 guard action. latched: the guard
// has tripped (never with kObserve).
inline FrameLeadStrictMode FrameLeadEffectiveStrictModeGuarded(FrameLeadStrictMode configured,
                                                               FrameLeadLowLatencyMode low_latency,
                                                               bool active, bool latched,
                                                               FrameLeadGuardAction action) {
  if (latched && action == FrameLeadGuardAction::kAdaptive &&
      low_latency != FrameLeadLowLatencyMode::kOff && active) {
    return FrameLeadStrictMode::kAdaptive;
  }
  return FrameLeadEffectiveStrictMode(configured, low_latency, active, latched);
}

enum class FrameLeadGuardEvent : uint8_t {
  kNone,
  kTrip,       // the guard tripped now (actions 0-2)
  kRearm,      // action 2: relaxed again after the clean frames
  kWouldTrip,  // action 3: the first would-be trip of the session (one line)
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
  // l99 guard actions (the action of the last frame open applies).
  FrameLeadGuardAction action = FrameLeadGuardAction::kLatch;
  bool open_active = false;   // the sleep was active at the last open (mode on)
  uint32_t clean_frames = 0;  // action 2: clean frames since the trip
  bool observe_over = false;  // action 3: the window is above the threshold
  bool would_trip_logged = false;
  uint64_t trips_total = 0;
  uint64_t rearms_total = 0;
  uint64_t would_trip_total = 0;
  // l116 guard action 4 (kCooldown) and the skipped frames.
  bool session_latched = false;  // the backoff cap was reached: latched for the session
  uint32_t backoff = 0;          // of the last trip (cool-down = cooldown_s << backoff)
  uint64_t cooldown_us = 0;      // the target of the current cool-down (0: none)
  uint64_t cooldown_played_us = 0;
  uint64_t since_rearm_us = 0;  // counted play since the last re-arm (or the start)
  bool rearmed_once = false;    // a re-arm happened: the next trip may be a quick re-trip
  bool last_trip_quick = false;
  uint64_t last_cooldown_us = 0;  // the cool-down of the last re-arm
  std::array<uint64_t, rex::perf::kPlaySkipReasons> skipped_total{};
  uint64_t skipped_lead2_total = 0;

  FrameLeadGuardStateKind StateKind() const {
    if (!latched) {
      return FrameLeadGuardStateKind::kRelaxed;
    }
    if (session_latched) {
      return FrameLeadGuardStateKind::kSession;
    }
    return action == FrameLeadGuardAction::kCooldown ? FrameLeadGuardStateKind::kCooldown
                                                     : FrameLeadGuardStateKind::kLatched;
  }
  // Seconds of counted play left in the current cool-down (0 when none).
  double CooldownLeftS() const {
    if (StateKind() != FrameLeadGuardStateKind::kCooldown || cooldown_us <= cooldown_played_us) {
      return 0.0;
    }
    return double(cooldown_us - cooldown_played_us) / 1e6;
  }

  FrameLeadLowLatencyDecision OnFrameOpen(
      FrameLeadStrictMode configured, FrameLeadLowLatencyMode low_latency, bool active,
      FrameLeadGuardAction guard_action = FrameLeadGuardAction::kLatch) {
    FrameLeadLowLatencyDecision d;
    action = guard_action;
    if (low_latency == FrameLeadLowLatencyMode::kOff) {
      evaluated = false;
      open_relaxed = false;
      open_active = false;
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
    open_active = active;
    d.relaxed = active && !latched;
    d.effective =
        FrameLeadEffectiveStrictModeGuarded(configured, low_latency, active, latched, action);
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
    return OnFrameEndEvent(frames_in_flight, guard_frames, guard_lead2,
                           kFrameLeadLowLatencyGuardRearmFramesDefault) ==
           FrameLeadGuardEvent::kTrip;
  }

  // l99: the same with the guard action of the last open.
  // - kLatch / kAdaptive: a trip latches for the session (kAdaptive makes the
  //   latched frames adaptive while the sleep is active, see
  //   FrameLeadEffectiveStrictModeGuarded).
  // - kRearm: while latched, every frame opened with the sleep active and a
  //   frame-end gauge below 2 is clean (a lead-2 frame restarts the count);
  //   rearm_frames clean frames unlatch, empty the window and return kRearm
  //   (rearm_frames <= 0: never).
  // - kObserve: never latches; each time the window goes above the threshold
  //   counts one would-be trip (guard_would_trip); the first of the session
  //   returns kWouldTrip.
  //
  // l116 (KI-087): `frame` says whether this frame end counts. A skipped frame
  // (unfocused, paused, outlier) is counted by reason and changes nothing
  // else: it does not enter the window (the window is frozen, so the last
  // guard_frames counted frames stay in it), it is not a clean frame of
  // action 2 and it does not advance a cool-down or the re-trip interval.
  // - kCooldown: a trip latches the configured mode for a cool-down of
  //   counted play time (FrameLeadGuardCooldown); its end re-arms (kRearm).
  FrameLeadGuardEvent OnFrameEndEvent(uint64_t frames_in_flight, int32_t guard_frames,
                                      int32_t guard_lead2, int32_t rearm_frames,
                                      const FrameLeadGuardFrame& frame = {},
                                      const FrameLeadGuardCooldown& cooldown = {}) {
    const bool was_active = open_active;
    const bool was_relaxed = open_relaxed;
    open_active = false;
    open_relaxed = false;
    if (frame.skip != rex::perf::PlaySkip::kNone) {
      const size_t i = rex::perf::PlaySkipIndex(frame.skip);
      if (i < rex::perf::kPlaySkipReasons) {
        ++stats.skipped[i];
        ++skipped_total[i];
      }
      if (was_relaxed && !latched && frames_in_flight >= 2) {
        ++stats.skipped_lead2;
        ++skipped_lead2_total;
      }
      return FrameLeadGuardEvent::kNone;
    }
    const bool cooling = action == FrameLeadGuardAction::kCooldown;
    if (latched) {
      if (cooling) {
        if (session_latched) {
          return FrameLeadGuardEvent::kNone;
        }
        if (!cooldown_us) {
          // Switched to action 4 while latched by another action.
          cooldown_us = FrameLeadGuardCooldownUs(cooldown, backoff);
        }
        cooldown_played_us += frame.interval_us;
        if (cooldown_played_us < cooldown_us) {
          return FrameLeadGuardEvent::kNone;
        }
        last_cooldown_us = cooldown_us;
        latched = false;
        cooldown_us = 0;
        cooldown_played_us = 0;
        since_rearm_us = 0;
        rearmed_once = true;
        clean_frames = 0;
        window.Clear();
        ++stats.guard_rearms;
        ++rearms_total;
        return FrameLeadGuardEvent::kRearm;
      }
      if (action != FrameLeadGuardAction::kRearm || !was_active) {
        return FrameLeadGuardEvent::kNone;
      }
      clean_frames = frames_in_flight >= 2 ? 0 : clean_frames + 1;
      if (rearm_frames <= 0 || clean_frames < uint32_t(rearm_frames)) {
        return FrameLeadGuardEvent::kNone;
      }
      latched = false;
      session_latched = false;
      clean_frames = 0;
      window.Clear();
      ++stats.guard_rearms;
      ++rearms_total;
      return FrameLeadGuardEvent::kRearm;
    }
    since_rearm_us += frame.interval_us;
    if (!was_relaxed) {
      return FrameLeadGuardEvent::kNone;
    }
    const uint32_t size = guard_frames > 0 ? uint32_t(guard_frames) : 0;
    const uint32_t ones = window.Push(frames_in_flight >= 2, size);
    stats.window_lead2_max = std::max(stats.window_lead2_max, ones);
    const bool over = size && guard_lead2 >= 0 && ones > uint32_t(guard_lead2);
    if (action == FrameLeadGuardAction::kObserve) {
      const bool edge = over && !observe_over;
      observe_over = over;
      if (!edge) {
        return FrameLeadGuardEvent::kNone;
      }
      ++stats.guard_would_trip;
      ++would_trip_total;
      if (would_trip_logged) {
        return FrameLeadGuardEvent::kNone;
      }
      would_trip_logged = true;
      return FrameLeadGuardEvent::kWouldTrip;
    }
    observe_over = false;
    if (!over) {
      return FrameLeadGuardEvent::kNone;
    }
    latched = true;
    clean_frames = 0;
    ++stats.guard_trips;
    ++trips_total;
    if (cooling) {
      last_trip_quick = rearmed_once && cooldown.retrip_s > 0 &&
                        since_rearm_us < uint64_t(cooldown.retrip_s) * 1000000;
      backoff = last_trip_quick ? backoff + 1 : 0;
      cooldown_played_us = 0;
      if (int64_t(backoff) > int64_t(cooldown.backoff_max)) {
        session_latched = true;
        cooldown_us = 0;
        ++stats.session_latches;
      } else {
        cooldown_us = FrameLeadGuardCooldownUs(cooldown, backoff);
      }
    }
    return FrameLeadGuardEvent::kTrip;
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

// l99: appended to the MCLA_READBACK v=1 minute and mark lines after the l97
// fields. rearms / would_trip per window; *_total for the session.
inline std::string FormatFrameLeadGuardActionFields(const FrameLeadLowLatencyStats& s,
                                                    FrameLeadGuardAction action,
                                                    int32_t rearm_frames, uint64_t trips_total,
                                                    uint64_t rearms_total,
                                                    uint64_t would_trip_total) {
  return fmt::format(
      " lead_ll_guard_action={} lead_ll_guard_rearm_frames={} lead_ll_guard_rearms={} "
      "lead_ll_guard_would_trip={} lead_ll_guard_trips_total={} lead_ll_guard_rearms_total={} "
      "lead_ll_guard_would_trip_total={}",
      int32_t(action), rearm_frames, s.guard_rearms, s.guard_would_trip, trips_total, rearms_total,
      would_trip_total);
}

// l99: the trip line of the guard actions 1 and 2 (action 0 keeps the l97
// FormatFrameLeadLowLatencyGuardLine text exactly).
inline std::string FormatFrameLeadGuardTripLine(uint64_t frame, uint32_t lead2,
                                                uint32_t window_frames, int32_t guard_frames,
                                                int32_t guard_lead2, FrameLeadStrictMode configured,
                                                FrameLeadGuardAction action, int32_t rearm_frames,
                                                uint64_t trips_total) {
  if (action == FrameLeadGuardAction::kLatch) {
    return FormatFrameLeadLowLatencyGuardLine(frame, lead2, window_frames, guard_frames,
                                              guard_lead2, configured);
  }
  const bool adaptive = action == FrameLeadGuardAction::kAdaptive;
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_trip frame={} lead2_in_window={} window_filled={} "
      "guard_frames={} guard_lead2={} strict_now={} guard_action={} trips={} ({})",
      frame, lead2, window_frames, guard_frames, guard_lead2,
      adaptive ? int32_t(FrameLeadStrictMode::kAdaptive) : int32_t(configured), int32_t(action),
      trips_total,
      adaptive ? std::string("adaptive while the sleep is active, for the session")
               : fmt::format("the configured mode until {} clean frames", rearm_frames));
}

inline std::string FormatFrameLeadGuardRearmLine(uint64_t frame, int32_t rearm_frames,
                                                 uint64_t trips_total, uint64_t rearms_total) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_rearm frame={} clean_frames={} trips={} rearms={} (relaxed "
      "again)",
      frame, rearm_frames, trips_total, rearms_total);
}

inline std::string FormatFrameLeadGuardWouldTripLine(uint64_t frame, uint32_t lead2,
                                                     uint32_t window_frames, int32_t guard_frames,
                                                     int32_t guard_lead2) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_would_trip frame={} lead2_in_window={} window_filled={} "
      "guard_frames={} guard_lead2={} (observe only; the mode is unchanged; later ones are "
      "counted in lead_ll_guard_would_trip)",
      frame, lead2, window_frames, guard_frames, guard_lead2);
}

// l116: the trip line of guard action 4 (after OnFrameEndEvent returned kTrip).
inline std::string FormatFrameLeadGuardCooldownTripLine(uint64_t frame,
                                                        const FrameLeadLowLatencyState& s,
                                                        int32_t guard_frames, int32_t guard_lead2,
                                                        FrameLeadStrictMode configured,
                                                        const FrameLeadGuardCooldown& c) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_trip frame={} lead2_in_window={} window_filled={} "
      "guard_frames={} guard_lead2={} strict_now={} guard_action=4 trips={} quick={} backoff={} "
      "backoff_max={} cooldown_s={:.0f} retrip_s={} skipped={} skipped_lead2={} ({})",
      frame, s.window.ones(), s.window.filled(), guard_frames, guard_lead2, int32_t(configured),
      s.trips_total, s.last_trip_quick ? 1 : 0, s.backoff, c.backoff_max,
      double(s.cooldown_us) / 1e6, c.retrip_s, rex::perf::FormatPlaySkipCounts(s.skipped_total),
      s.skipped_lead2_total,
      s.session_latched
          ? std::string("latched for the session: quick re-trip above the backoff cap")
          : fmt::format("the configured mode for {:.0f} s of counted play, then relaxed again",
                        double(s.cooldown_us) / 1e6));
}

// l116: the re-arm line of guard action 4 (after kRearm).
inline std::string FormatFrameLeadGuardCooldownRearmLine(uint64_t frame,
                                                         const FrameLeadLowLatencyState& s) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_rearm frame={} guard_action=4 cooldown_s={:.0f} trips={} "
      "rearms={} backoff={} skipped={} (relaxed again)",
      frame, double(s.last_cooldown_us) / 1e6, s.trips_total, s.rearms_total, s.backoff,
      rex::perf::FormatPlaySkipCounts(s.skipped_total));
}

// l116: a change of the skip span (none / unfocused / paused; outlier frames
// are only counted). span_* describe the span that ended.
inline std::string FormatFrameLeadGuardSkipLine(uint64_t frame, rex::perf::PlaySkip from,
                                                rex::perf::PlaySkip to, uint64_t span_frames,
                                                uint64_t span_lead2,
                                                const FrameLeadLowLatencyState& s) {
  return fmt::format(
      "MCLA_LEAD_LL v=1 kind=guard_skip frame={} from={} to={} span_frames={} span_lead2={} "
      "guard_state={} cooldown_left_s={:.0f} skipped={} skipped_lead2={} (skipped frames do not "
      "enter the guard window and do not advance a cool-down)",
      frame, rex::perf::PlaySkipName(from), rex::perf::PlaySkipName(to), span_frames, span_lead2,
      FrameLeadGuardStateName(s.StateKind()), s.CooldownLeftS(),
      rex::perf::FormatPlaySkipCounts(s.skipped_total), s.skipped_lead2_total);
}

// l116: appended to the MCLA_READBACK v=1 minute and mark lines after the l99
// fields (per window: skipped, skipped_lead2; the rest is the current state).
inline std::string FormatFrameLeadGuardSkipFields(const FrameLeadLowLatencyState& s,
                                                  const FrameLeadGuardCooldown& c, bool skip_on,
                                                  uint64_t skip_lines_suppressed) {
  return fmt::format(
      " lead_ll_skipped={} lead_ll_skipped_lead2={} lead_ll_guard_skip={} lead_ll_guard_state={} "
      "lead_ll_guard_backoff={} lead_ll_guard_cooldown_s={} lead_ll_guard_cooldown_left_s={:.0f} "
      "lead_ll_guard_session_latches={} lead_ll_skip_lines_suppressed={}",
      rex::perf::FormatPlaySkipCounts(s.stats.skipped), s.stats.skipped_lead2, skip_on ? 1 : 0,
      FrameLeadGuardStateName(s.StateKind()), s.backoff, c.cooldown_s, s.CooldownLeftS(),
      s.stats.session_latches, skip_lines_suppressed);
}

}  // namespace rex::graphics
