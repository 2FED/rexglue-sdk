#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <initializer_list>
#include <iterator>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <rex/graphics/util/frame_lead_limit.h>

using rex::graphics::FormatFrameLeadLimitFields;
using rex::graphics::FormatFrameLeadLowLatencyFields;
using rex::graphics::FormatFrameLeadLowLatencyGuardLine;
using rex::graphics::FormatFrameLeadLowLatencyStateLine;
using rex::graphics::FormatFrameLeadStrictFields;
using rex::graphics::FrameLeadAdaptiveState;
using rex::graphics::FrameLeadAdaptiveTrigger;
using rex::graphics::FrameLeadEffectiveStrictMode;
using rex::graphics::FrameLeadLead2Window;
using rex::graphics::FrameLeadLimitAwaitFrame;
using rex::graphics::FrameLeadLimitStats;
using rex::graphics::FrameLeadLowLatencyDecision;
using rex::graphics::FrameLeadLowLatencyMode;
using rex::graphics::FrameLeadLowLatencyModeFromCvar;
using rex::graphics::FrameLeadLowLatencyState;
using rex::graphics::FrameLeadLowLatencyStats;
using rex::graphics::FrameLeadStrictAwaitFrame;
using rex::graphics::FrameLeadStrictMode;
using rex::graphics::FrameLeadStrictModeFromCvar;
using rex::graphics::FrameLeadStrictStats;
using rex::graphics::kFrameLeadAdaptiveHoldFrames;
using rex::graphics::kFrameLeadLimitWaitTimeoutMs;
using rex::graphics::kFrameLeadLowLatencyGuardFramesDefault;
using rex::graphics::kFrameLeadLowLatencyGuardFramesMax;
using rex::graphics::kFrameLeadLowLatencyGuardLead2Default;
using rex::graphics::kFrameLeadLowLatencyStateLinesMax;
using rex::graphics::PlanReadbackBufferRelease;
using rex::graphics::ReadbackReleaseDecision;
using rex::graphics::ReadbackReleaseStats;

namespace {
constexpr uint64_t kQueueFrames = 3;  // D3D12CommandProcessor::kQueueFrames
}  // namespace

TEST_CASE("Frame lead limit: await frame", "[graphics][frame_lead_limit]") {
  for (uint64_t f = 0; f < 64; ++f) {
    // Off, and limits not tighter than the queue depth: no extra wait.
    CHECK(FrameLeadLimitAwaitFrame(f, 0, kQueueFrames) == 0);
    CHECK(FrameLeadLimitAwaitFrame(f, -1, kQueueFrames) == 0);
    CHECK(FrameLeadLimitAwaitFrame(f, 2, kQueueFrames) == 0);
    CHECK(FrameLeadLimitAwaitFrame(f, 7, kQueueFrames) == 0);
  }
  // 1: frame F waits for frame F-2 (frames start at 1).
  CHECK(FrameLeadLimitAwaitFrame(1, 1, kQueueFrames) == 0);
  CHECK(FrameLeadLimitAwaitFrame(2, 1, kQueueFrames) == 0);
  CHECK(FrameLeadLimitAwaitFrame(3, 1, kQueueFrames) == 1);
  CHECK(FrameLeadLimitAwaitFrame(10, 1, kQueueFrames) == 8);
  // A deeper queue: 2 means F-3.
  CHECK(FrameLeadLimitAwaitFrame(10, 2, 4) == 7);
  CHECK(FrameLeadLimitAwaitFrame(10, 3, 4) == 0);
  // The awaited frame is always within the closing-submission ring.
  for (uint64_t f = 1; f < 64; ++f) {
    const uint64_t a = FrameLeadLimitAwaitFrame(f, 1, kQueueFrames);
    if (a) {
      CHECK(f - a < kQueueFrames);
      CHECK(a >= 1);
    }
  }
}

TEST_CASE("Frame lead limit: release decision", "[graphics][frame_lead_limit]") {
  ReadbackReleaseDecision d = PlanReadbackBufferRelease(0, 0, false);
  CHECK(!d.in_flight);
  CHECK(!d.deferred);
  d = PlanReadbackBufferRelease(5, 4, false);
  CHECK(d.in_flight);
  CHECK(!d.deferred);
  d = PlanReadbackBufferRelease(5, 5, false);
  CHECK(!d.in_flight);
  d = PlanReadbackBufferRelease(5, 9, false);
  CHECK(!d.in_flight);
  // On: every release is deferred, in flight or not.
  d = PlanReadbackBufferRelease(5, 4, true);
  CHECK(d.in_flight);
  CHECK(d.deferred);
  d = PlanReadbackBufferRelease(5, 6, true);
  CHECK(!d.in_flight);
  CHECK(d.deferred);
  d = PlanReadbackBufferRelease(0, 0, true);
  CHECK(!d.in_flight);
  CHECK(d.deferred);

  ReadbackReleaseStats r;
  r.Note(PlanReadbackBufferRelease(5, 4, false));
  r.Note(PlanReadbackBufferRelease(5, 5, false));
  r.Note(PlanReadbackBufferRelease(5, 4, true));
  r.Note(PlanReadbackBufferRelease(5, 6, true));
  CHECK(r.released == 4);
  CHECK(r.inflight == 1);
  CHECK(r.deferred == 2);
  CHECK(r.deferred_inflight == 1);
}

TEST_CASE("Frame lead limit: counters and line fields", "[graphics][frame_lead_limit]") {
  FrameLeadLimitStats s;
  ReadbackReleaseStats r;
  CHECK(FormatFrameLeadLimitFields(s, 0, r, false) ==
        " lead_limit=0 lead_cap_waits=0 lead_cap_wait_ms_total=0.000 lead_cap_wait_ms_max=0.000 "
        "lead_cap_timeouts=0 lead_open_samples=0 lead_open_frames_max=0 lead_open2_frames=0 "
        "rb_deferred_release=0 rb_release=0 rb_release_inflight=0 rb_release_deferred=0 "
        "rb_release_deferred_inflight=0");
  s.NoteWait(1500, true);
  s.NoteWait(100250, false);
  s.NoteOpen(1);
  s.NoteOpen(2);
  s.NoteOpen(0);
  r.Note(PlanReadbackBufferRelease(3, 2, true));
  CHECK(s.waits == 2);
  CHECK(s.timeouts == 1);
  CHECK(s.wait_us_max == 100250);
  CHECK(FormatFrameLeadLimitFields(s, 1, r, true) ==
        " lead_limit=1 lead_cap_waits=2 lead_cap_wait_ms_total=101.750 "
        "lead_cap_wait_ms_max=100.250 lead_cap_timeouts=1 lead_open_samples=3 "
        "lead_open_frames_max=2 lead_open2_frames=1 rb_deferred_release=1 rb_release=1 "
        "rb_release_inflight=0 rb_release_deferred=1 rb_release_deferred_inflight=1");
}

namespace {

// A model of the D3D12 command processor frame pipeline (BeginSubmission
// frame open, EndSubmission signal, the GPU executing submissions in order).
// Times in microseconds.
struct ModelResult {
  std::vector<uint64_t> open_times;
  // Earlier frames in flight at each frame open (after the waits).
  std::vector<uint64_t> open_lead;
  // Opens whose limit wait timed out.
  std::vector<bool> open_timed_out;
  // The frame-end gauge (the closed frame included), as lead2_frames reads it.
  uint64_t gauge_max = 0;
  uint64_t gauge2 = 0;
  uint64_t frames_done_at_end = 0;
  uint64_t end_time = 0;
  FrameLeadLimitStats stats;
  // l91: the frame-end gauge of every frame, whether that frame's strict /
  // adaptive wait timed out, the strict stats, and the deferred guest fence
  // lateness (one fence per submission, frames between parse and store).
  std::vector<uint64_t> gauges;
  std::vector<bool> strict_timed_out;
  FrameLeadStrictStats strict;
  uint64_t fence_f0 = 0;
  uint64_t fence_f1 = 0;
  uint64_t fence_f2p = 0;
};

struct ModelInput {
  uint32_t frames = 400;
  uint32_t subs_per_frame = 4;
  // CPU recording time per submission, GPU execution time per submission
  // (uniform in [min, max]); rare GPU stalls.
  uint64_t cpu_min = 2000, cpu_max = 4000;
  uint64_t gpu_min = 2000, gpu_max = 4000;
  double stall_chance = 0.0;
  uint64_t stall_us = 0;
  uint32_t seed = 1;
};

// l97: d3d12_frame_lead_strict_low_latency in the model: whether the
// low-latency sleep is active at each frame open (index frame - 1), the guard
// cvars, and what happened (effective mode and strict wait per frame, the
// frame at which the guard tripped).
struct LowLatencyModel {
  FrameLeadLowLatencyMode mode = FrameLeadLowLatencyMode::kOff;
  std::vector<bool> active;
  int32_t guard_frames = 0;
  int32_t guard_lead2 = 0;
  FrameLeadLowLatencyState state;
  std::vector<FrameLeadStrictMode> effective;
  std::vector<bool> waited;
  uint64_t trip_frame = 0;
};

// reference: the 7cbfe3b rule only (no FrameLeadLimitAwaitFrame call).
// strict: l91 d3d12_frame_lead_strict (kOff: the 4ec7abd model unchanged; the
// fence bookkeeping below does not change any time).
// ll: l97, as BeginSubmission / EndSubmission (nullptr: unchanged).
ModelResult RunModel(const ModelInput& in, int32_t limit, bool reference,
                     FrameLeadStrictMode strict = FrameLeadStrictMode::kOff,
                     LowLatencyModel* ll = nullptr) {
  std::mt19937 rng(in.seed);
  ModelResult res;
  // Per submission (1-based): GPU completion time.
  std::vector<uint64_t> gpu_done(1, 0);
  uint64_t gpu_free = 0;
  uint64_t closed[kQueueFrames] = {};
  std::vector<uint64_t> frame_end_subs;  // closing submission per frame
  uint64_t now = 0;
  auto completed_at = [&](uint64_t t) {
    // Largest submission completed by time t (completion times are monotonic).
    auto it = std::upper_bound(gpu_done.begin() + 1, gpu_done.end(), t);
    return uint64_t(it - (gpu_done.begin() + 1));
  };
  auto in_flight_frames = [&](uint64_t t, size_t count) {
    uint64_t completed = completed_at(t);
    uint64_t n = 0;
    size_t first = frame_end_subs.size() > count ? frame_end_subs.size() - count : 0;
    for (size_t i = first; i < frame_end_subs.size(); ++i) {
      n += frame_end_subs[i] > completed ? 1 : 0;
    }
    return n;
  };
  // Deferred guest fences: {submission, parse frame}, FIFO; stored at the
  // first poll (frame open after the waits, every recorded submission) once
  // the GPU has completed the submission, with the frame current then.
  std::deque<std::pair<uint64_t, uint64_t>> fences;
  auto flush_fences = [&](uint64_t t, uint64_t frame_now) {
    const uint64_t completed = completed_at(t);
    while (!fences.empty() && fences.front().first <= completed) {
      const uint64_t late = frame_now - fences.front().second;
      if (late == 0) {
        ++res.fence_f0;
      } else if (late == 1) {
        ++res.fence_f1;
      } else {
        ++res.fence_f2p;
      }
      fences.pop_front();
    }
  };
  FrameLeadAdaptiveState adaptive;
  uint64_t prev_gauge = 0;
  std::uniform_int_distribution<uint64_t> cpu_d(in.cpu_min, in.cpu_max);
  std::uniform_int_distribution<uint64_t> gpu_d(in.gpu_min, in.gpu_max);
  std::uniform_real_distribution<double> u(0.0, 1.0);
  for (uint64_t frame = 1; frame <= in.frames; ++frame) {
    // Frame open.
    bool timed_out = false;
    if (!reference) {
      const uint64_t a = FrameLeadLimitAwaitFrame(frame, limit, kQueueFrames);
      if (a && frame - a < kQueueFrames) {
        const uint64_t sub = closed[a % kQueueFrames];
        if (sub && gpu_done[sub] > now) {
          const uint64_t budget = uint64_t(kFrameLeadLimitWaitTimeoutMs) * 1000;
          const uint64_t until = std::min(gpu_done[sub], now + budget);
          const bool reached = gpu_done[sub] <= now + budget;
          res.stats.NoteWait(until - now, reached);
          timed_out = !reached;
          now = until;
        }
      }
    }
    bool strict_timed_out = false;
    {
      // l91 strict / adaptive (as BeginSubmission: after the l90 wait, before
      // the F-3 rule; the fence queue as left by the last poll).
      FrameLeadStrictMode mode = strict;
      if (ll) {
        // l97: the per-frame effective mode; the adaptive hold resets when
        // the frame's mode is not adaptive (as the command processor).
        mode = ll->state.OnFrameOpen(strict, ll->mode, ll->active[frame - 1]).effective;
        ll->effective.push_back(mode);
        if (mode != FrameLeadStrictMode::kAdaptive) {
          adaptive = {};
        }
      }
      const uint64_t waits_before = res.strict.waits;
      const uint64_t a = FrameLeadStrictAwaitFrame(frame, mode);
      if (a) {
        const uint64_t sub = closed[a % kQueueFrames];
        const bool incomplete = sub && gpu_done[sub] > now;
        bool wait = incomplete;
        if (mode == FrameLeadStrictMode::kAdaptive) {
          const bool trigger = FrameLeadAdaptiveTrigger(frame, prev_gauge, !fences.empty(),
                                                        fences.empty() ? 0 : fences.front().second);
          res.strict.triggers += trigger ? 1 : 0;
          wait = adaptive.Decide(trigger, incomplete);
          res.strict.skips += (incomplete && !wait) ? 1 : 0;
        }
        if (wait) {
          const uint64_t budget = uint64_t(kFrameLeadLimitWaitTimeoutMs) * 1000;
          const uint64_t until = std::min(gpu_done[sub], now + budget);
          const bool reached = gpu_done[sub] <= now + budget;
          res.strict.NoteWait(until - now, reached);
          strict_timed_out = !reached;
          now = until;
        }
      }
      if (ll) {
        ll->waited.push_back(res.strict.waits != waits_before);
      }
    }
    {
      // Existing rule: frame F-3 (unbounded).
      const uint64_t sub = closed[frame % kQueueFrames];
      if (sub && gpu_done[sub] > now) {
        now = gpu_done[sub];
      }
    }
    res.open_times.push_back(now);
    flush_fences(now, frame);
    const uint64_t lead = in_flight_frames(now, kQueueFrames);
    res.open_lead.push_back(lead);
    res.open_timed_out.push_back(timed_out);
    res.stats.NoteOpen(lead);
    // Record and submit.
    for (uint32_t s = 0; s < in.subs_per_frame; ++s) {
      now += cpu_d(rng);
      uint64_t dur = gpu_d(rng);
      if (in.stall_chance > 0.0 && u(rng) < in.stall_chance) {
        dur += in.stall_us;
      }
      const uint64_t start = std::max(gpu_free, now);
      gpu_free = start + dur;
      gpu_done.push_back(gpu_free);
      // One guest fence per submission (parsed in it), then a poll.
      fences.emplace_back(gpu_done.size() - 1, frame);
      flush_fences(now, frame);
    }
    const uint64_t closing = gpu_done.size() - 1;
    closed[frame % kQueueFrames] = closing;
    frame_end_subs.push_back(closing);
    const uint64_t gauge = in_flight_frames(now, 8);
    res.gauge_max = std::max(res.gauge_max, gauge);
    res.gauge2 += gauge >= 2 ? 1 : 0;
    res.gauges.push_back(gauge);
    res.strict_timed_out.push_back(strict_timed_out);
    prev_gauge = gauge;
    if (ll && ll->state.OnFrameEnd(gauge, ll->guard_frames, ll->guard_lead2) && !ll->trip_frame) {
      ll->trip_frame = frame;
    }
  }
  res.end_time = gpu_free;
  return res;
}

}  // namespace

TEST_CASE("Frame lead limit: model, off equals 7cbfe3b", "[graphics][frame_lead_limit]") {
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    for (int variant = 0; variant < 3; ++variant) {
      ModelInput in;
      in.seed = seed;
      if (variant == 1) {
        in.gpu_min = 4000, in.gpu_max = 7000;  // GPU bound
      } else if (variant == 2) {
        in.stall_chance = 0.01, in.stall_us = 250000;  // stalls
      }
      const ModelResult ref = RunModel(in, 0, true);
      for (int32_t limit : {0, 2}) {
        const ModelResult m = RunModel(in, limit, false);
        CHECK(m.open_times == ref.open_times);
        CHECK(m.stats.waits == 0);
        CHECK(m.end_time == ref.end_time);
      }
    }
  }
}

TEST_CASE("Frame lead limit: model, 1 bounds the open lead", "[graphics][frame_lead_limit]") {
  uint64_t total_timeouts = 0;
  uint64_t gauge2_limited_gpu_bound = 0;
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    for (int variant = 0; variant < 4; ++variant) {
      ModelInput in;
      in.seed = seed;
      if (variant == 1) {
        in.gpu_min = 4000, in.gpu_max = 7000;  // GPU bound
      } else if (variant == 2) {
        in.stall_chance = 0.01, in.stall_us = 250000;  // stalls beyond the timeout
      } else if (variant == 3) {
        in.cpu_min = 1000, in.cpu_max = 6000;  // CPU about GPU, high jitter
        in.gpu_min = 1500, in.gpu_max = 5500;
      }
      const ModelResult off = RunModel(in, 0, false);
      const ModelResult on = RunModel(in, 1, false);
      for (size_t i = 0; i < on.open_lead.size(); ++i) {
        // Never more than 1 earlier frame in flight while a frame is
        // recorded, unless that open's bounded wait timed out.
        if (!on.open_timed_out[i]) {
          CHECK(on.open_lead[i] <= 1);
        }
      }
      // The frame-end gauge counts the closed frame too (a timed-out open
      // may leave 2 earlier frames in flight, so 3 at its end).
      if (on.stats.timeouts == 0) {
        CHECK(on.gauge_max <= 2);
      }
      CHECK(off.gauge_max <= 3);
      total_timeouts += on.stats.timeouts;
      if (variant == 2) {
        // Never deadlocks: every frame was opened, waits bounded.
        CHECK(on.open_times.size() == in.frames);
        CHECK(on.stats.wait_us_max <= uint64_t(kFrameLeadLimitWaitTimeoutMs) * 1000);
      } else {
        CHECK(on.stats.timeouts == 0);
      }
      if (variant == 1) {
        // GPU bound: the GPU stays saturated (one frame queued while the
        // next is recorded), so the same frames finish at the same time
        // within 1 %.
        CHECK(double(on.end_time) <= double(off.end_time) * 1.01);
        gauge2_limited_gpu_bound += on.gauge2;
      }
      // Throughput within 5 % in every variant.
      CHECK(double(on.end_time) <= double(off.end_time) * 1.05);
    }
  }
  CHECK(total_timeouts > 0);
  // Documented: with the limit at 1 the frame-end gauge still reads 2 when
  // the GPU is the bottleneck (F-1 still running when F ends).
  CHECK(gauge2_limited_gpu_bound > 0);
}

TEST_CASE("Frame lead strict: mode and await frame", "[graphics][frame_lead_limit]") {
  CHECK(FrameLeadStrictModeFromCvar(0) == FrameLeadStrictMode::kOff);
  CHECK(FrameLeadStrictModeFromCvar(1) == FrameLeadStrictMode::kStrict);
  CHECK(FrameLeadStrictModeFromCvar(2) == FrameLeadStrictMode::kAdaptive);
  CHECK(FrameLeadStrictModeFromCvar(-1) == FrameLeadStrictMode::kOff);
  CHECK(FrameLeadStrictModeFromCvar(3) == FrameLeadStrictMode::kOff);
  for (uint64_t f = 0; f < 64; ++f) {
    CHECK(FrameLeadStrictAwaitFrame(f, FrameLeadStrictMode::kOff) == 0);
  }
  for (const FrameLeadStrictMode m :
       {FrameLeadStrictMode::kStrict, FrameLeadStrictMode::kAdaptive}) {
    CHECK(FrameLeadStrictAwaitFrame(0, m) == 0);
    CHECK(FrameLeadStrictAwaitFrame(1, m) == 0);
    CHECK(FrameLeadStrictAwaitFrame(2, m) == 1);
    CHECK(FrameLeadStrictAwaitFrame(10, m) == 9);
    for (uint64_t f = 2; f < 64; ++f) {
      const uint64_t a = FrameLeadStrictAwaitFrame(f, m);
      // F-1: inside the closing-submission ring, and tighter than limit 1.
      CHECK(a + 1 == f);
      CHECK(f - a < kQueueFrames);
      CHECK(a > FrameLeadLimitAwaitFrame(f, 1, kQueueFrames));
    }
  }
}

TEST_CASE("Frame lead strict: adaptive trigger and hold", "[graphics][frame_lead_limit]") {
  // The frame-end gauge of F-1 read 2 or more.
  CHECK(!FrameLeadAdaptiveTrigger(10, 0, false, 0));
  CHECK(!FrameLeadAdaptiveTrigger(10, 1, false, 0));
  CHECK(FrameLeadAdaptiveTrigger(10, 2, false, 0));
  CHECK(FrameLeadAdaptiveTrigger(10, 3, false, 0));
  // A queued fence parsed at F-2 or earlier (2+ frames late when stored).
  CHECK(!FrameLeadAdaptiveTrigger(10, 1, true, 10));
  CHECK(!FrameLeadAdaptiveTrigger(10, 1, true, 9));
  CHECK(FrameLeadAdaptiveTrigger(10, 1, true, 8));
  CHECK(FrameLeadAdaptiveTrigger(10, 0, true, 1));
  // Not pending: the frame value is ignored.
  CHECK(!FrameLeadAdaptiveTrigger(10, 1, false, 1));

  FrameLeadAdaptiveState st;
  // Not armed: never waits, also with F-1 incomplete.
  CHECK(!st.Decide(false, true));
  CHECK(!st.Decide(false, false));
  CHECK(st.hold == 0);
  // Armed: waits while F-1 is incomplete; the hold does not run down then.
  CHECK(st.Decide(true, true));
  CHECK(st.hold == kFrameLeadAdaptiveHoldFrames);
  CHECK(st.Decide(false, true));
  CHECK(st.hold == kFrameLeadAdaptiveHoldFrames);
  // Opens with F-1 complete use the hold up.
  for (uint32_t i = 0; i < kFrameLeadAdaptiveHoldFrames; ++i) {
    CHECK(!st.Decide(false, false));
  }
  CHECK(st.hold == 0);
  CHECK(!st.Decide(false, true));
  // A trigger with F-1 already complete arms without a wait.
  CHECK(!st.Decide(true, false));
  CHECK(st.hold == kFrameLeadAdaptiveHoldFrames - 1);
  CHECK(st.Decide(false, true));
}

TEST_CASE("Frame lead strict: counters and line fields", "[graphics][frame_lead_limit]") {
  FrameLeadStrictStats s;
  CHECK(FormatFrameLeadStrictFields(s, FrameLeadStrictMode::kOff) ==
        " lead_strict=0 lead_strict_waits=0 lead_strict_wait_ms_total=0.000 "
        "lead_strict_wait_ms_max=0.000 lead_strict_timeouts=0 lead_adaptive_triggers=0 "
        "lead_adaptive_skips=0");
  s.NoteWait(2500, true);
  s.NoteWait(100125, false);
  s.triggers = 3;
  s.skips = 4;
  CHECK(s.waits == 2);
  CHECK(s.timeouts == 1);
  CHECK(s.wait_us_max == 100125);
  CHECK(FormatFrameLeadStrictFields(s, FrameLeadStrictMode::kStrict) ==
        " lead_strict=1 lead_strict_waits=2 lead_strict_wait_ms_total=102.625 "
        "lead_strict_wait_ms_max=100.125 lead_strict_timeouts=1 lead_adaptive_triggers=3 "
        "lead_adaptive_skips=4");
  const FrameLeadStrictStats empty;
  CHECK(FormatFrameLeadStrictFields(empty, FrameLeadStrictMode::kAdaptive)
            .rfind(" lead_strict=2 ", 0) == 0);
}

namespace {

// The four load shapes of the l90 model tests.
ModelInput StrictShape(int variant, uint32_t seed) {
  ModelInput in;
  in.seed = seed;
  if (variant == 1) {
    in.gpu_min = 4000, in.gpu_max = 7000;  // GPU bound
  } else if (variant == 2) {
    in.stall_chance = 0.01, in.stall_us = 250000;  // stalls beyond the timeout
  } else if (variant == 3) {
    in.cpu_min = 1000, in.cpu_max = 6000;  // CPU about GPU, high jitter
    in.gpu_min = 1500, in.gpu_max = 5500;
  }
  return in;
}

}  // namespace

TEST_CASE("Frame lead strict: model, off keeps 4ec7abd", "[graphics][frame_lead_limit]") {
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    for (int variant = 0; variant < 4; ++variant) {
      const ModelInput in = StrictShape(variant, seed);
      const ModelResult ref = RunModel(in, 0, true);
      for (int32_t limit : {0, 1}) {
        const ModelResult a = RunModel(in, limit, false);
        const ModelResult b = RunModel(in, limit, false, FrameLeadStrictMode::kOff);
        CHECK(b.open_times == a.open_times);
        CHECK(b.end_time == a.end_time);
        CHECK(b.stats.waits == a.stats.waits);
        CHECK(b.strict.waits == 0);
        CHECK(b.strict.triggers == 0);
        CHECK(b.strict.skips == 0);
        if (limit == 0) {
          CHECK(b.open_times == ref.open_times);
        }
      }
    }
  }
}

TEST_CASE("Frame lead strict: model, strict bounds the frame-end gauge",
          "[graphics][frame_lead_limit]") {
  uint64_t total_timeouts = 0;
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    for (int variant = 0; variant < 4; ++variant) {
      const ModelInput in = StrictShape(variant, seed);
      const ModelResult off = RunModel(in, 0, false);
      const ModelResult on = RunModel(in, 0, false, FrameLeadStrictMode::kStrict);
      // Never deadlocks; every wait bounded.
      CHECK(on.open_times.size() == in.frames);
      CHECK(on.strict.wait_us_max <= uint64_t(kFrameLeadLimitWaitTimeoutMs) * 1000);
      for (size_t i = 0; i < on.gauges.size(); ++i) {
        if (!on.strict_timed_out[i]) {
          // F-1 complete before F was recorded: no earlier frame in flight
          // at the open, at most F itself at its end.
          CHECK(on.open_lead[i] == 0);
          CHECK(on.gauges[i] <= 1);
        }
      }
      if (on.strict.timeouts == 0) {
        CHECK(on.gauge_max <= 1);
        CHECK(on.gauge2 == 0);
        // No guest fence 2+ frames late.
        CHECK(on.fence_f2p == 0);
      }
      if (variant != 2) {
        CHECK(on.strict.timeouts == 0);
      }
      total_timeouts += on.strict.timeouts;
      // Without the bound the gauge reaches 2 in every shape.
      CHECK(off.gauge2 > 0);
      // Model cost bound (a model, not the game; numbers in the l91 notes).
      CHECK(double(on.end_time) <= double(off.end_time) * 1.40);
    }
  }
  CHECK(total_timeouts > 0);
}

TEST_CASE("Frame lead strict: model, adaptive", "[graphics][frame_lead_limit]") {
  for (int variant = 0; variant < 4; ++variant) {
    uint64_t off_g2 = 0, strict_g2 = 0, strict_waits = 0, adaptive_g2 = 0, adaptive_waits = 0;
    uint64_t frames = 0;
    for (uint32_t seed = 1; seed <= 40; ++seed) {
      const ModelInput in = StrictShape(variant, seed);
      const ModelResult off = RunModel(in, 0, false);
      const ModelResult strict = RunModel(in, 0, false, FrameLeadStrictMode::kStrict);
      const ModelResult ad = RunModel(in, 0, false, FrameLeadStrictMode::kAdaptive);
      CHECK(ad.open_times.size() == in.frames);
      CHECK(ad.strict.wait_us_max <= uint64_t(kFrameLeadLimitWaitTimeoutMs) * 1000);
      if (variant != 2) {
        CHECK(ad.strict.timeouts == 0);
      }
      off_g2 += off.gauge2;
      strict_g2 += strict.gauge2;
      strict_waits += strict.strict.waits;
      adaptive_g2 += ad.gauge2;
      adaptive_waits += ad.strict.waits;
      frames += in.frames;
    }
    // Measured (l91 notes): one gauge-2 frame per run (the one that arms it)
    // in the shapes without timeouts, 0.25 % of the frames against 52-100 %
    // unbounded; in the stall shape the timed-out waits leave gauge-2 frames
    // in strict too (7.4 %), and adaptive stays within strict plus one per run.
    if (variant == 2) {
      CHECK(adaptive_g2 * 2 <= off_g2);
      CHECK(adaptive_g2 <= strict_g2 + strict_g2 / 20 + 40);
    } else {
      CHECK(strict_g2 == 0);
      CHECK(adaptive_g2 * 20 <= off_g2);
      CHECK(adaptive_g2 * 100 <= frames);
    }
    CHECK(adaptive_waits <= strict_waits);
    if (variant == 0 || variant == 3) {
      // With GPU slack adaptive waits less than strict.
      CHECK(adaptive_waits < strict_waits);
    }
  }
}

// --- l97: d3d12_frame_lead_strict_low_latency -------------------------------

TEST_CASE("Frame lead low latency: mode and effective strict mode",
          "[graphics][frame_lead_limit][l97]") {
  using L = FrameLeadLowLatencyMode;
  using S = FrameLeadStrictMode;
  CHECK(FrameLeadLowLatencyModeFromCvar(0) == L::kOff);
  CHECK(FrameLeadLowLatencyModeFromCvar(1) == L::kStrictOff);
  CHECK(FrameLeadLowLatencyModeFromCvar(2) == L::kAdaptive);
  CHECK(FrameLeadLowLatencyModeFromCvar(3) == L::kOff);
  CHECK(FrameLeadLowLatencyModeFromCvar(-1) == L::kOff);
  for (S configured : {S::kOff, S::kStrict, S::kAdaptive}) {
    for (bool active : {false, true}) {
      for (bool latched : {false, true}) {
        // 0: the configured mode always.
        CHECK(FrameLeadEffectiveStrictMode(configured, L::kOff, active, latched) == configured);
        // Not active or latched: the configured mode on the same frame.
        if (!active || latched) {
          CHECK(FrameLeadEffectiveStrictMode(configured, L::kStrictOff, active, latched) ==
                configured);
          CHECK(FrameLeadEffectiveStrictMode(configured, L::kAdaptive, active, latched) ==
                configured);
        } else {
          CHECK(FrameLeadEffectiveStrictMode(configured, L::kStrictOff, true, false) == S::kOff);
          CHECK(FrameLeadEffectiveStrictMode(configured, L::kAdaptive, true, false) ==
                S::kAdaptive);
        }
      }
    }
  }
}

TEST_CASE("Frame lead low latency: guard window", "[graphics][frame_lead_limit][l97]") {
  FrameLeadLead2Window w;
  CHECK(w.Push(true, 0) == 0);  // size 0 keeps nothing
  CHECK(w.filled() == 0);
  // Sliding window of 4.
  CHECK(w.Push(true, 4) == 1);
  CHECK(w.Push(false, 4) == 1);
  CHECK(w.Push(true, 4) == 2);
  CHECK(w.Push(true, 4) == 3);
  CHECK(w.filled() == 4);
  CHECK(w.Push(false, 4) == 2);  // the first push left
  CHECK(w.Push(false, 4) == 2);
  CHECK(w.Push(false, 4) == 1);
  CHECK(w.Push(false, 4) == 0);
  // A new size empties it.
  CHECK(w.Push(true, 3) == 1);
  CHECK(w.filled() == 1);
  CHECK(w.size() == 3);
  // Capped at the maximum.
  w.Push(false, 1u << 30);
  CHECK(w.size() == kFrameLeadLowLatencyGuardFramesMax);
  // A long random sequence against a plain reference count, across the word
  // boundaries of the bit ring.
  std::mt19937 rng(97);
  for (uint32_t size : {1u, 63u, 64u, 65u, 600u, 2700u}) {
    FrameLeadLead2Window x;
    std::deque<bool> ref;
    uint32_t ones = 0;
    for (int i = 0; i < 9000; ++i) {
      const bool v = (rng() % 7) == 0;
      ref.push_back(v);
      ones += v ? 1 : 0;
      if (ref.size() > size) {
        ones -= ref.front() ? 1 : 0;
        ref.pop_front();
      }
      REQUIRE(x.Push(v, size) == ones);
    }
  }
}

TEST_CASE("Frame lead low latency: per-frame decision, fallback and counters",
          "[graphics][frame_lead_limit][l97]") {
  using L = FrameLeadLowLatencyMode;
  using S = FrameLeadStrictMode;
  FrameLeadLowLatencyState st;
  // Mode off: the configured mode, no state line, no low-latency counters.
  FrameLeadLowLatencyDecision d = st.OnFrameOpen(S::kStrict, L::kOff, true);
  CHECK(d.effective == S::kStrict);
  CHECK_FALSE(d.relaxed);
  CHECK_FALSE(d.log_state);
  CHECK(st.stats.active_frames == 0);
  CHECK(st.stats.fallback_frames == 0);
  CHECK(st.stats.effective[1] == 1);
  CHECK_FALSE(st.OnFrameEnd(2, 600, 0));  // not relaxed: nothing enters the guard
  // First open with the mode on: a state line (inactive here).
  d = st.OnFrameOpen(S::kStrict, L::kStrictOff, false);
  CHECK(d.effective == S::kStrict);
  CHECK(d.changed);
  CHECK(d.log_state);
  CHECK(st.stats.fallback_frames == 1);
  CHECK(st.stats.changes == 0);
  // Same state: no line.
  d = st.OnFrameOpen(S::kStrict, L::kStrictOff, false);
  CHECK_FALSE(d.changed);
  CHECK_FALSE(d.log_state);
  // Active: strict off for this frame.
  d = st.OnFrameOpen(S::kStrict, L::kStrictOff, true);
  CHECK(d.effective == S::kOff);
  CHECK(d.relaxed);
  CHECK(d.log_state);
  CHECK(st.stats.changes == 1);
  CHECK(st.stats.active_frames == 1);
  CHECK_FALSE(st.OnFrameEnd(1, 600, 0));
  // Inactive again: strict on the same frame.
  d = st.OnFrameOpen(S::kStrict, L::kStrictOff, false);
  CHECK(d.effective == S::kStrict);
  CHECK_FALSE(d.relaxed);
  CHECK(st.stats.changes == 2);
  CHECK(st.stats.fallback_frames == 3);
  // Adaptive replacement.
  d = st.OnFrameOpen(S::kStrict, L::kAdaptive, true);
  CHECK(d.effective == S::kAdaptive);
  CHECK(st.stats.effective[2] == 1);
  CHECK(st.stats.effective[0] == 1);
  CHECK(st.stats.effective[1] == 4);
  // Turning the mode off and on again logs the state again.
  st.OnFrameOpen(S::kStrict, L::kOff, true);
  d = st.OnFrameOpen(S::kStrict, L::kStrictOff, true);
  CHECK(d.log_state);
  // Line text.
  CHECK(FormatFrameLeadLowLatencyStateLine(true, "active", 1234, L::kStrictOff, S::kStrict, S::kOff,
                                           false) ==
        "MCLA_LEAD_LL v=1 kind=state active=1 reason=active frame=1234 ll_mode=1 "
        "configured_strict=1 effective_strict=0 latched=0");
  FrameLeadLowLatencyStats s;
  CHECK(FormatFrameLeadLowLatencyFields(s, L::kOff, false, 2700, 80) ==
        " lead_ll_mode=0 lead_ll_active_frames=0 lead_ll_fallback_frames=0 "
        "lead_ll_guard_trips=0 lead_ll_eff_hist=0,0,0 lead_ll_latched=0 lead_ll_changes=0 "
        "lead_ll_window_lead2_max=0 lead_ll_guard_frames=2700 lead_ll_guard_lead2=80");
  CHECK(FormatFrameLeadLowLatencyFields(st.stats, L::kStrictOff, true, 600, 17) ==
        " lead_ll_mode=1 lead_ll_active_frames=3 lead_ll_fallback_frames=3 "
        "lead_ll_guard_trips=0 lead_ll_eff_hist=2,5,1 lead_ll_latched=1 lead_ll_changes=3 "
        "lead_ll_window_lead2_max=0 lead_ll_guard_frames=600 lead_ll_guard_lead2=17");
  CHECK(FormatFrameLeadLowLatencyGuardLine(99, 18, 300, 600, 17, S::kStrict) ==
        "MCLA_LEAD_LL v=1 kind=guard_trip frame=99 lead2_in_window=18 window_filled=300 "
        "guard_frames=600 guard_lead2=17 strict_now=1 (latched for the session)");
  // State lines are capped per session; every change is still counted.
  FrameLeadLowLatencyState flap;
  uint32_t logged = 0, capped = 0;
  for (uint32_t i = 0; i < kFrameLeadLowLatencyStateLinesMax + 50; ++i) {
    const FrameLeadLowLatencyDecision f = flap.OnFrameOpen(S::kStrict, L::kStrictOff, i % 2);
    logged += f.log_state ? 1 : 0;
    capped += f.log_capped ? 1 : 0;
  }
  CHECK(logged == kFrameLeadLowLatencyStateLinesMax);
  CHECK(capped == 1);
  CHECK(flap.stats.changes == kFrameLeadLowLatencyStateLinesMax + 49);
}

TEST_CASE("Frame lead low latency: guard trip and latch", "[graphics][frame_lead_limit][l97]") {
  using L = FrameLeadLowLatencyMode;
  using S = FrameLeadStrictMode;
  FrameLeadLowLatencyState st;
  // More than G = 3 lead-2 frames among the last W = 10 relaxed frames.
  int trips = 0;
  for (int i = 0; i < 9; ++i) {
    REQUIRE(st.OnFrameOpen(S::kStrict, L::kStrictOff, true).relaxed);
    trips += st.OnFrameEnd(i % 3 == 0 ? 2 : 1, 10, 3) ? 1 : 0;  // 3 lead-2 frames in 9
  }
  CHECK(trips == 0);
  CHECK(st.stats.window_lead2_max == 3);
  REQUIRE(st.OnFrameOpen(S::kStrict, L::kStrictOff, true).relaxed);
  CHECK(st.OnFrameEnd(2, 10, 3));  // the 4th
  CHECK(st.latched);
  CHECK(st.stats.guard_trips == 1);
  // Latched for the session: active no longer relaxes; the mode toggle does
  // not clear it either.
  FrameLeadLowLatencyDecision d = st.OnFrameOpen(S::kStrict, L::kStrictOff, true);
  CHECK(d.effective == S::kStrict);
  CHECK_FALSE(d.relaxed);
  CHECK_FALSE(st.OnFrameEnd(2, 10, 3));
  st.OnFrameOpen(S::kStrict, L::kOff, true);
  d = st.OnFrameOpen(S::kStrict, L::kAdaptive, true);
  CHECK(d.effective == S::kStrict);
  CHECK(st.stats.guard_trips == 1);
  // The latch restores the configured mode (here: adaptive configured).
  CHECK(st.OnFrameOpen(S::kAdaptive, L::kStrictOff, true).effective == S::kAdaptive);
  // guard_frames 0: no guard.
  FrameLeadLowLatencyState off;
  for (int i = 0; i < 100; ++i) {
    off.OnFrameOpen(S::kStrict, L::kStrictOff, true);
    CHECK_FALSE(off.OnFrameEnd(3, 0, 0));
  }
  CHECK_FALSE(off.latched);
  // G >= W never trips.
  FrameLeadLowLatencyState never;
  for (int i = 0; i < 100; ++i) {
    never.OnFrameOpen(S::kStrict, L::kStrictOff, true);
    CHECK_FALSE(never.OnFrameEnd(2, 10, 10));
  }
  // Inactive frames (fallback to strict) do not enter the window.
  FrameLeadLowLatencyState mixed;
  for (int i = 0; i < 100; ++i) {
    const bool active = i % 10 == 0;
    mixed.OnFrameOpen(S::kStrict, L::kStrictOff, active);
    CHECK_FALSE(mixed.OnFrameEnd(2, 600, 17));
  }
  CHECK(mixed.window.filled() == 10);
  CHECK(mixed.window.ones() == 10);
  CHECK_FALSE(mixed.latched);
}

TEST_CASE("Frame lead low latency: guard defaults against the l96 minutes",
          "[graphics][frame_lead_limit][l97]") {
  using L = FrameLeadLowLatencyMode;
  using S = FrameLeadStrictMode;
  CHECK(kFrameLeadLowLatencyGuardFramesDefault == 2700);
  CHECK(kFrameLeadLowLatencyGuardLead2Default == 80);
  // l96 reflex-nostrict (session 07a6416f), minute lines: frames, lead-2 frames.
  const uint32_t minutes[][2] = {{1934, 53}, {2877, 0},  {2617, 2}, {2812, 30}, {2674, 0},
                                 {2647, 8},  {2931, 26}, {2618, 0}, {2771, 29}, {2726, 2},
                                 {2741, 7},  {2783, 40}, {2614, 1}, {2927, 12}};
  uint64_t total = 0, lead2 = 0;
  for (const auto& m : minutes) {
    total += m[0];
    lead2 += m[1];
  }
  CHECK(lead2 == 210);
  CHECK(total == 37672);
  CHECK(lead2 * 100 < total);  // 0.56 % on average
  // Worst case for a sliding window: every minute's lead-2 frames packed at
  // the minute boundary nearest the next minute's, so adjacent minutes merge.
  for (int layout = 0; layout < 2; ++layout) {
    FrameLeadLowLatencyState st;
    uint32_t max_window = 0;
    for (size_t i = 0; i < std::size(minutes); ++i) {
      const uint32_t frames = minutes[i][0], n = minutes[i][1];
      for (uint32_t f = 0; f < frames; ++f) {
        // layout 0: at the end of each minute; layout 1: alternate end / start.
        const bool at_end = layout == 0 || i % 2 == 0;
        const bool is_lead2 = at_end ? f >= frames - n : f < n;
        REQUIRE(st.OnFrameOpen(S::kStrict, L::kStrictOff, true).relaxed);
        REQUIRE_FALSE(st.OnFrameEnd(is_lead2 ? 2 : 1, kFrameLeadLowLatencyGuardFramesDefault,
                                    kFrameLeadLowLatencyGuardLead2Default));
        max_window = std::max(max_window, st.window.ones());
      }
    }
    CHECK_FALSE(st.latched);
    CHECK(max_window <= 53);
  }
  // The l90 limit-1 flicker run: 91 lead-2 frames per minute at ~45 fps trips
  // within the first minute, even spread evenly.
  FrameLeadLowLatencyState flicker;
  uint64_t trip_at = 0;
  for (uint64_t f = 1; f <= 2700 && !trip_at; ++f) {
    flicker.OnFrameOpen(S::kStrict, L::kStrictOff, true);
    if (flicker.OnFrameEnd(f % 30 == 0 ? 2 : 1, kFrameLeadLowLatencyGuardFramesDefault,
                           kFrameLeadLowLatencyGuardLead2Default)) {
      trip_at = f;
    }
  }
  CHECK(trip_at == 81 * 30);
  CHECK(flicker.latched);
}

namespace {

std::vector<bool> ActiveSchedule(uint32_t frames,
                                 std::initializer_list<std::pair<uint32_t, bool>> changes) {
  // changes: {first frame (1-based), active from then on}; active before the first.
  std::vector<bool> v(frames, true);
  for (const auto& c : changes) {
    for (uint32_t f = c.first; f <= frames; ++f) {
      v[f - 1] = c.second;
    }
  }
  return v;
}

}  // namespace

TEST_CASE("Frame lead low latency: model, active replaces strict",
          "[graphics][frame_lead_limit][l97]") {
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    for (int variant = 0; variant < 4; ++variant) {
      const ModelInput in = StrictShape(variant, seed);
      const ModelResult off = RunModel(in, 0, false, FrameLeadStrictMode::kOff);
      const ModelResult strict = RunModel(in, 0, false, FrameLeadStrictMode::kStrict);
      const ModelResult adaptive = RunModel(in, 0, false, FrameLeadStrictMode::kAdaptive);
      // Active on every frame, no guard: 1 = strict off, 2 = adaptive.
      LowLatencyModel a1;
      a1.mode = FrameLeadLowLatencyMode::kStrictOff;
      a1.active = std::vector<bool>(in.frames, true);
      a1.guard_frames = 0;
      const ModelResult r1 = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &a1);
      CHECK(r1.open_times == off.open_times);
      CHECK(r1.strict.waits == 0);
      CHECK(a1.state.stats.active_frames == in.frames);
      CHECK(a1.state.stats.fallback_frames == 0);
      LowLatencyModel a2 = a1;
      a2.mode = FrameLeadLowLatencyMode::kAdaptive;
      const ModelResult r2 = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &a2);
      CHECK(r2.open_times == adaptive.open_times);
      CHECK(r2.strict.waits == adaptive.strict.waits);
      // Never active: strict exactly as configured, every frame a fallback.
      LowLatencyModel n1 = a1;
      n1.active = std::vector<bool>(in.frames, false);
      const ModelResult rn = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &n1);
      CHECK(rn.open_times == strict.open_times);
      CHECK(rn.strict.waits == strict.strict.waits);
      CHECK(n1.state.stats.fallback_frames == in.frames);
      // Mode 0: the configured mode whatever the sleep does.
      LowLatencyModel z = a1;
      z.mode = FrameLeadLowLatencyMode::kOff;
      const ModelResult rz = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &z);
      CHECK(rz.open_times == strict.open_times);
    }
  }
}

TEST_CASE("Frame lead low latency: model, strict resumes at the next frame open",
          "[graphics][frame_lead_limit][l97]") {
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    for (int variant : {0, 1, 3}) {  // the shapes without timeouts
      const ModelInput in = StrictShape(variant, seed);
      LowLatencyModel m;
      m.mode = FrameLeadLowLatencyMode::kStrictOff;
      // Active for frames 1..199, inactive 200..299, active again from 300.
      m.active = ActiveSchedule(in.frames, {{200, false}, {300, true}});
      m.guard_frames = 0;
      const ModelResult r = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &m);
      REQUIRE(m.effective.size() == in.frames);
      uint64_t relaxed_gauge2 = 0;
      for (uint32_t f = 1; f <= in.frames; ++f) {
        const bool active = m.active[f - 1];
        CHECK(m.effective[f - 1] ==
              (active ? FrameLeadStrictMode::kOff : FrameLeadStrictMode::kStrict));
        if (active) {
          // The strict wait is not taken.
          CHECK_FALSE(m.waited[f - 1]);
          relaxed_gauge2 += r.gauges[f - 1] >= 2 ? 1 : 0;
        } else {
          // From the first inactive open on: F-1 complete before F is
          // recorded, at most F in flight at its end.
          CHECK(r.open_lead[f - 1] == 0);
          CHECK(r.gauges[f - 1] <= 1);
          CHECK_FALSE(r.strict_timed_out[f - 1]);
        }
      }
      CHECK(m.state.stats.changes == 2);
      CHECK(m.state.stats.fallback_frames == 100);
      // Without strict the model reaches lead 2 (the reason for the guard).
      if (variant == 1) {
        CHECK(relaxed_gauge2 > 0);
      }
    }
  }
}

TEST_CASE("Frame lead low latency: model, guard trip latches strict",
          "[graphics][frame_lead_limit][l97]") {
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    const ModelInput in = StrictShape(1, seed);  // GPU bound: lead 2 almost every frame
    LowLatencyModel m;
    m.mode = FrameLeadLowLatencyMode::kStrictOff;
    m.active = std::vector<bool>(in.frames, true);
    m.guard_frames = 600;
    m.guard_lead2 = 17;
    const ModelResult r = RunModel(in, 0, false, FrameLeadStrictMode::kStrict, &m);
    REQUIRE(m.trip_frame != 0);
    CHECK(m.state.latched);
    CHECK(m.state.stats.guard_trips == 1);
    // Tripped at the 18th lead-2 frame.
    uint64_t lead2 = 0;
    for (uint32_t f = 1; f <= m.trip_frame; ++f) {
      lead2 += r.gauges[f - 1] >= 2 ? 1 : 0;
    }
    CHECK(lead2 == 18);
    for (uint32_t f = 1; f <= in.frames; ++f) {
      if (f <= m.trip_frame) {
        CHECK(m.effective[f - 1] == FrameLeadStrictMode::kOff);
      } else {
        // Latched: strict from the next open on, although the sleep is active.
        CHECK(m.effective[f - 1] == FrameLeadStrictMode::kStrict);
        CHECK(r.gauges[f - 1] <= 1);
      }
    }
    CHECK(m.state.stats.fallback_frames == in.frames - m.trip_frame);
  }
}

// ---------------------------------------------------------------------------
// l99: the guard actions (d3d12_frame_lead_strict_low_latency_guard_action).

namespace {

using rex::graphics::FrameLeadGuardAction;
using rex::graphics::FrameLeadGuardEvent;

struct GuardRun {
  FrameLeadLowLatencyState state;
  FrameLeadGuardAction action;
  int32_t guard_frames;
  int32_t guard_lead2;
  int32_t rearm_frames;

  // One frame: open (sleep active or not), end with the given frame-end
  // gauge. Returns the event and the frame's effective strict mode.
  std::pair<FrameLeadGuardEvent, FrameLeadStrictMode> Frame(bool active, uint64_t gauge) {
    const FrameLeadLowLatencyDecision d = state.OnFrameOpen(
        FrameLeadStrictMode::kStrict, FrameLeadLowLatencyMode::kStrictOff, active, action);
    const FrameLeadGuardEvent e =
        state.OnFrameEndEvent(gauge, guard_frames, guard_lead2, rearm_frames);
    return {e, d.effective};
  }
};

}  // namespace

TEST_CASE("Frame lead guard action: cvar mapping and effective mode",
          "[graphics][frame_lead_limit][l99]") {
  using rex::graphics::FrameLeadEffectiveStrictModeGuarded;
  using rex::graphics::FrameLeadGuardActionFromCvar;
  CHECK(FrameLeadGuardActionFromCvar(0) == FrameLeadGuardAction::kLatch);
  CHECK(FrameLeadGuardActionFromCvar(1) == FrameLeadGuardAction::kAdaptive);
  CHECK(FrameLeadGuardActionFromCvar(2) == FrameLeadGuardAction::kRearm);
  CHECK(FrameLeadGuardActionFromCvar(3) == FrameLeadGuardAction::kObserve);
  // l116: 4 is the cool-down action; other values stay the latch.
  CHECK(FrameLeadGuardActionFromCvar(4) == FrameLeadGuardAction::kCooldown);
  CHECK(FrameLeadGuardActionFromCvar(5) == FrameLeadGuardAction::kLatch);
  CHECK(FrameLeadGuardActionFromCvar(-1) == FrameLeadGuardAction::kLatch);
  const FrameLeadStrictMode configs[] = {FrameLeadStrictMode::kOff, FrameLeadStrictMode::kStrict,
                                         FrameLeadStrictMode::kAdaptive};
  const FrameLeadLowLatencyMode modes[] = {FrameLeadLowLatencyMode::kOff,
                                           FrameLeadLowLatencyMode::kStrictOff,
                                           FrameLeadLowLatencyMode::kAdaptive};
  const FrameLeadGuardAction actions[] = {
      FrameLeadGuardAction::kLatch, FrameLeadGuardAction::kAdaptive, FrameLeadGuardAction::kRearm,
      FrameLeadGuardAction::kObserve, FrameLeadGuardAction::kCooldown};
  for (const auto configured : configs) {
    for (const auto mode : modes) {
      for (const bool active : {false, true}) {
        for (const bool latched : {false, true}) {
          for (const auto action : actions) {
            const FrameLeadStrictMode got =
                FrameLeadEffectiveStrictModeGuarded(configured, mode, active, latched, action);
            const FrameLeadStrictMode l97 =
                FrameLeadEffectiveStrictMode(configured, mode, active, latched);
            if (latched && active && mode != FrameLeadLowLatencyMode::kOff &&
                action == FrameLeadGuardAction::kAdaptive) {
              CHECK(got == FrameLeadStrictMode::kAdaptive);
            } else {
              CHECK(got == l97);
            }
          }
        }
      }
    }
  }
}

TEST_CASE("Frame lead guard action 0: l97 behaviour unchanged",
          "[graphics][frame_lead_limit][l99]") {
  GuardRun run{{}, FrameLeadGuardAction::kLatch, 30, 0, 5};
  auto r = run.Frame(true, 1);
  CHECK(r.first == FrameLeadGuardEvent::kNone);
  CHECK(r.second == FrameLeadStrictMode::kOff);
  r = run.Frame(true, 2);  // 1 lead-2 frame in 30 > 0: trip
  CHECK(r.first == FrameLeadGuardEvent::kTrip);
  CHECK(run.state.latched);
  CHECK(run.state.trips_total == 1);
  for (int i = 0; i < 100; ++i) {
    r = run.Frame(true, 1);
    CHECK(r.first == FrameLeadGuardEvent::kNone);
    CHECK(r.second == FrameLeadStrictMode::kStrict);  // latched for the session
  }
  CHECK(run.state.stats.guard_rearms == 0);
  // The l97 OnFrameEnd wrapper still reports a trip as true.
  FrameLeadLowLatencyState s;
  s.OnFrameOpen(FrameLeadStrictMode::kStrict, FrameLeadLowLatencyMode::kStrictOff, true);
  CHECK(s.OnFrameEnd(2, 30, 0));
  CHECK(s.latched);
}

TEST_CASE("Frame lead guard action 1: adaptive while tripped",
          "[graphics][frame_lead_limit][l99]") {
  GuardRun run{{}, FrameLeadGuardAction::kAdaptive, 30, 0, 5};
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kTrip);
  for (int i = 0; i < 50; ++i) {
    const auto r = run.Frame(true, i % 7 == 0 ? 2 : 1);
    CHECK(r.first == FrameLeadGuardEvent::kNone);
    CHECK(r.second == FrameLeadStrictMode::kAdaptive);
  }
  // Sleep not active: the configured mode, as always.
  CHECK(run.Frame(false, 1).second == FrameLeadStrictMode::kStrict);
  CHECK(run.state.latched);
  CHECK(run.state.trips_total == 1);
  CHECK(run.state.stats.effective[size_t(FrameLeadStrictMode::kAdaptive)] == 50);
}

TEST_CASE("Frame lead guard action 2: re-arm after clean frames",
          "[graphics][frame_lead_limit][l99]") {
  GuardRun run{{}, FrameLeadGuardAction::kRearm, 30, 0, 5};
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kTrip);
  // Latched: strict; 4 clean frames, a lead-2 frame restarts the count,
  // inactive frames do not count.
  for (int i = 0; i < 4; ++i) {
    const auto r = run.Frame(true, 1);
    CHECK(r.first == FrameLeadGuardEvent::kNone);
    CHECK(r.second == FrameLeadStrictMode::kStrict);
  }
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kNone);
  CHECK(run.state.clean_frames == 0);
  for (int i = 0; i < 10; ++i) {
    CHECK(run.Frame(false, 1).first == FrameLeadGuardEvent::kNone);
  }
  CHECK(run.state.clean_frames == 0);
  for (int i = 0; i < 4; ++i) {
    CHECK(run.Frame(true, 0).first == FrameLeadGuardEvent::kNone);
  }
  CHECK(run.Frame(true, 1).first == FrameLeadGuardEvent::kRearm);
  CHECK_FALSE(run.state.latched);
  CHECK(run.state.window.filled() == 0);
  CHECK(run.state.stats.guard_rearms == 1);
  CHECK(run.state.rearms_total == 1);
  // Relaxed again, and it can trip again.
  auto r = run.Frame(true, 1);
  CHECK(r.second == FrameLeadStrictMode::kOff);
  r = run.Frame(true, 2);
  CHECK(r.first == FrameLeadGuardEvent::kTrip);
  CHECK(run.state.trips_total == 2);
  CHECK(run.state.stats.guard_trips == 2);
  // rearm_frames 0: never re-arms.
  GuardRun never{{}, FrameLeadGuardAction::kRearm, 30, 0, 0};
  CHECK(never.Frame(true, 2).first == FrameLeadGuardEvent::kTrip);
  for (int i = 0; i < 1000; ++i) {
    CHECK(never.Frame(true, 1).first == FrameLeadGuardEvent::kNone);
  }
  CHECK(never.state.latched);
}

TEST_CASE("Frame lead guard action 3: observe only", "[graphics][frame_lead_limit][l99]") {
  GuardRun run{{}, FrameLeadGuardAction::kObserve, 10, 1, 5};
  // Two lead-2 frames in 10 exceed 1: the first would-be trip, one line.
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kNone);
  const auto first = run.Frame(true, 2);
  CHECK(first.first == FrameLeadGuardEvent::kWouldTrip);
  CHECK(first.second == FrameLeadStrictMode::kOff);
  CHECK_FALSE(run.state.latched);
  // Staying above the threshold is the same would-be trip.
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kNone);
  CHECK(run.state.stats.guard_would_trip == 1);
  // Back below (the lead-2 frames slide out), then above again: counted, no
  // second line.
  for (int i = 0; i < 10; ++i) {
    const auto r = run.Frame(true, 1);
    CHECK(r.second == FrameLeadStrictMode::kOff);
    CHECK(r.first == FrameLeadGuardEvent::kNone);
  }
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kNone);
  CHECK(run.Frame(true, 2).first == FrameLeadGuardEvent::kNone);
  CHECK(run.state.stats.guard_would_trip == 2);
  CHECK(run.state.would_trip_total == 2);
  CHECK(run.state.stats.guard_trips == 0);
  CHECK(run.state.trips_total == 0);
  // The mode never changes: every active open is relaxed.
  CHECK(run.state.stats.fallback_frames == 0);
  CHECK(run.state.stats.active_frames == 15);
  // Inactive frames still fall back (stale sleep), as without the guard.
  CHECK(run.Frame(false, 1).second == FrameLeadStrictMode::kStrict);
}

TEST_CASE("Frame lead guard action: lines and fields", "[graphics][frame_lead_limit][l99]") {
  using rex::graphics::FormatFrameLeadGuardActionFields;
  using rex::graphics::FormatFrameLeadGuardRearmLine;
  using rex::graphics::FormatFrameLeadGuardTripLine;
  using rex::graphics::FormatFrameLeadGuardWouldTripLine;
  CHECK(
      FormatFrameLeadGuardTripLine(10737, 81, 2700, 2700, 80, FrameLeadStrictMode::kStrict,
                                   FrameLeadGuardAction::kLatch, 5400, 1) ==
      FormatFrameLeadLowLatencyGuardLine(10737, 81, 2700, 2700, 80, FrameLeadStrictMode::kStrict));
  CHECK(FormatFrameLeadGuardTripLine(10737, 81, 2700, 2700, 80, FrameLeadStrictMode::kStrict,
                                     FrameLeadGuardAction::kAdaptive, 5400, 1) ==
        "MCLA_LEAD_LL v=1 kind=guard_trip frame=10737 lead2_in_window=81 window_filled=2700 "
        "guard_frames=2700 guard_lead2=80 strict_now=2 guard_action=1 trips=1 (adaptive while "
        "the sleep is active, for the session)");
  CHECK(FormatFrameLeadGuardTripLine(10737, 81, 2700, 2700, 80, FrameLeadStrictMode::kStrict,
                                     FrameLeadGuardAction::kRearm, 5400, 3) ==
        "MCLA_LEAD_LL v=1 kind=guard_trip frame=10737 lead2_in_window=81 window_filled=2700 "
        "guard_frames=2700 guard_lead2=80 strict_now=1 guard_action=2 trips=3 (the configured "
        "mode until 5400 clean frames)");
  CHECK(FormatFrameLeadGuardRearmLine(20000, 5400, 3, 2) ==
        "MCLA_LEAD_LL v=1 kind=guard_rearm frame=20000 clean_frames=5400 trips=3 rearms=2 "
        "(relaxed again)");
  CHECK(FormatFrameLeadGuardWouldTripLine(10737, 81, 2700, 2700, 80) ==
        "MCLA_LEAD_LL v=1 kind=guard_would_trip frame=10737 lead2_in_window=81 "
        "window_filled=2700 guard_frames=2700 guard_lead2=80 (observe only; the mode is "
        "unchanged; later ones are counted in lead_ll_guard_would_trip)");
  FrameLeadLowLatencyStats s;
  s.guard_rearms = 2;
  s.guard_would_trip = 5;
  CHECK(FormatFrameLeadGuardActionFields(s, FrameLeadGuardAction::kObserve, 5400, 1, 2, 7) ==
        " lead_ll_guard_action=3 lead_ll_guard_rearm_frames=5400 lead_ll_guard_rearms=2 "
        "lead_ll_guard_would_trip=5 lead_ll_guard_trips_total=1 lead_ll_guard_rearms_total=2 "
        "lead_ll_guard_would_trip_total=7");
}

TEST_CASE("Frame lead guard action 3 against the l98 soak shape",
          "[graphics][frame_lead_limit][l99]") {
  // l98 pc/auto: 81 lead-2 frames in the 2700-frame window tripped the l97
  // guard 5 minutes in. With action 3 the same frames never change the mode.
  GuardRun run{{},
               FrameLeadGuardAction::kObserve,
               kFrameLeadLowLatencyGuardFramesDefault,
               kFrameLeadLowLatencyGuardLead2Default,
               5400};
  uint64_t would_lines = 0;
  for (int frame = 0; frame < 20000; ++frame) {
    const bool lead2 = frame % 30 == 0;  // 90 in every 2700
    const auto r = run.Frame(true, lead2 ? 2 : 1);
    would_lines += r.first == FrameLeadGuardEvent::kWouldTrip ? 1 : 0;
    REQUIRE(r.second == FrameLeadStrictMode::kOff);
  }
  CHECK(would_lines == 1);
  CHECK(run.state.trips_total == 0);
  CHECK_FALSE(run.state.latched);
  // The l97 action trips on the same input.
  GuardRun latch{{},
                 FrameLeadGuardAction::kLatch,
                 kFrameLeadLowLatencyGuardFramesDefault,
                 kFrameLeadLowLatencyGuardLead2Default,
                 5400};
  int trip_frame = -1;
  for (int frame = 0; frame < 20000 && trip_frame < 0; ++frame) {
    if (latch.Frame(true, frame % 30 == 0 ? 2 : 1).first == FrameLeadGuardEvent::kTrip) {
      trip_frame = frame;
    }
  }
  CHECK(trip_frame == 2400);  // the 81st lead-2 frame (frames 0, 30, ..., 2400)
}

// ---------------------------------------------------------------------------
// l116 (KI-087): skipped frames and guard action 4 (cool-down, re-arm,
// exponential back-off, session latch at the cap).

namespace {

using rex::graphics::FormatFrameLeadGuardCooldownRearmLine;
using rex::graphics::FormatFrameLeadGuardCooldownTripLine;
using rex::graphics::FormatFrameLeadGuardSkipFields;
using rex::graphics::FormatFrameLeadGuardSkipLine;
using rex::graphics::FrameLeadGuardCooldown;
using rex::graphics::FrameLeadGuardCooldownUs;
using rex::graphics::FrameLeadGuardFrame;
using rex::graphics::FrameLeadGuardStateKind;
using rex::perf::PlaySkip;

// One table row: open (sleep active), end with `gauge`, skip reason and the
// frame interval; the expected event, guard state and effective mode.
struct CoolStep {
  int repeat;
  uint64_t gauge;
  PlaySkip skip;
  FrameLeadGuardEvent event;  // of the last repetition
  FrameLeadGuardStateKind kind;
  FrameLeadStrictMode effective;  // of the last repetition
};

struct CoolRun {
  FrameLeadLowLatencyState state;
  FrameLeadGuardAction action = FrameLeadGuardAction::kCooldown;
  int32_t guard_frames = 30;
  int32_t guard_lead2 = 2;                   // the 3rd lead-2 frame in the window trips
  FrameLeadGuardCooldown cooldown{1, 2, 3};  // 1 s, backoff_max 2, retrip 3 s
  uint64_t interval_us = 100000;             // 10 frames per counted second

  std::pair<FrameLeadGuardEvent, FrameLeadStrictMode> Frame(uint64_t gauge, PlaySkip skip,
                                                            bool active = true) {
    const FrameLeadLowLatencyDecision d = state.OnFrameOpen(
        FrameLeadStrictMode::kStrict, FrameLeadLowLatencyMode::kStrictOff, active, action);
    FrameLeadGuardFrame f;
    f.skip = skip;
    f.interval_us = interval_us;
    const FrameLeadGuardEvent e =
        state.OnFrameEndEvent(gauge, guard_frames, guard_lead2, 5400, f, cooldown);
    return {e, d.effective};
  }

  void Run(std::initializer_list<CoolStep> steps) {
    int row = 0;
    for (const CoolStep& s : steps) {
      INFO("row " << row);
      std::pair<FrameLeadGuardEvent, FrameLeadStrictMode> r{};
      for (int i = 0; i < s.repeat; ++i) {
        r = Frame(s.gauge, s.skip);
        if (i + 1 < s.repeat) {
          REQUIRE(r.first == FrameLeadGuardEvent::kNone);
        }
      }
      CHECK(r.first == s.event);
      CHECK(state.StateKind() == s.kind);
      CHECK(r.second == s.effective);
      ++row;
    }
  }
};

constexpr auto kNone = FrameLeadGuardEvent::kNone;
constexpr auto kTrip = FrameLeadGuardEvent::kTrip;
constexpr auto kRearm = FrameLeadGuardEvent::kRearm;
constexpr auto kRelaxed = FrameLeadGuardStateKind::kRelaxed;
constexpr auto kCooling = FrameLeadGuardStateKind::kCooldown;
constexpr auto kSession = FrameLeadGuardStateKind::kSession;
constexpr auto kOffMode = FrameLeadStrictMode::kOff;
constexpr auto kStrictMode = FrameLeadStrictMode::kStrict;

}  // namespace

TEST_CASE("Frame lead guard l116: cool-down length and the back-off",
          "[graphics][frame_lead_limit][l116]") {
  FrameLeadGuardCooldown c;
  CHECK(c.cooldown_s == 60);
  CHECK(c.backoff_max == 3);
  CHECK(c.retrip_s == 300);
  CHECK(FrameLeadGuardCooldownUs(c, 0) == 60000000ull);
  CHECK(FrameLeadGuardCooldownUs(c, 1) == 120000000ull);
  CHECK(FrameLeadGuardCooldownUs(c, 2) == 240000000ull);
  CHECK(FrameLeadGuardCooldownUs(c, 3) == 480000000ull);
  // Capped at one day, also for absurd shifts.
  CHECK(FrameLeadGuardCooldownUs(c, 20) == 86400000000ull);
  CHECK(FrameLeadGuardCooldownUs(c, 40) == 86400000000ull);
  c.cooldown_s = 0;  // the cvar range starts at 1; 0 acts as 1
  CHECK(FrameLeadGuardCooldownUs(c, 0) == 1000000ull);
}

TEST_CASE("Frame lead guard l116: trip, cool-down, re-arm", "[graphics][frame_lead_limit][l116]") {
  CoolRun run;
  run.Run({
      {5, 1, PlaySkip::kNone, kNone, kRelaxed, kOffMode},
      {2, 2, PlaySkip::kNone, kNone, kRelaxed, kOffMode},      // 2 lead-2 frames: not over
      {1, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},      // the 3rd trips (opened relaxed)
      {9, 1, PlaySkip::kNone, kNone, kCooling, kStrictMode},   // 0.9 s of the 1 s
      {1, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},  // 1.0 s: relaxed again
      {1, 1, PlaySkip::kNone, kNone, kRelaxed, kOffMode},
  });
  CHECK(run.state.trips_total == 1);
  CHECK(run.state.rearms_total == 1);
  CHECK(run.state.backoff == 0);
  CHECK(run.state.window.ones() == 0);  // emptied at the re-arm
  CHECK(run.state.last_cooldown_us == 1000000);
  // Lead-2 frames during the cool-down do not count anywhere.
  CoolRun run2;
  run2.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
      {9, 2, PlaySkip::kNone, kNone, kCooling, kStrictMode},
      {1, 2, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
  });
  CHECK(run2.state.window.ones() == 0);
}

TEST_CASE("Frame lead guard l116: a pause during the cool-down does not advance it",
          "[graphics][frame_lead_limit][l116]") {
  CoolRun run;
  run.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
      {5, 1, PlaySkip::kNone, kNone, kCooling, kStrictMode},      // 0.5 s
      {500, 2, PlaySkip::kPaused, kNone, kCooling, kStrictMode},  // 50 s paused: no progress
      {300, 2, PlaySkip::kUnfocused, kNone, kCooling, kStrictMode},
      {40, 1, PlaySkip::kOutlier, kNone, kCooling, kStrictMode},
      {4, 1, PlaySkip::kNone, kNone, kCooling, kStrictMode},  // 0.9 s
      {1, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
  });
  CHECK(run.state.skipped_total[0] == 300);  // unfocused
  CHECK(run.state.skipped_total[1] == 500);  // paused
  CHECK(run.state.skipped_total[2] == 40);   // outlier
  // Not relaxed while cooling down: no lead-2 frame was kept out of a window.
  CHECK(run.state.skipped_lead2_total == 0);
  CHECK(run.state.stats.skipped[1] == 500);
}

TEST_CASE("Frame lead guard l116: quick re-trips back off, then latch for the session",
          "[graphics][frame_lead_limit][l116]") {
  CoolRun run;  // cool-down 1 s, backoff_max 2, retrip 3 s
  run.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},  // trip 1: backoff 0 (1 s)
      {10, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},  // 0.3 s after: quick, backoff 1 (2 s)
  });
  CHECK(run.state.backoff == 1);
  CHECK(run.state.last_trip_quick);
  CHECK(run.state.cooldown_us == 2000000);
  run.Run({
      {19, 1, PlaySkip::kNone, kNone, kCooling, kStrictMode},
      {1, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      // A pause after the re-arm does not count towards the re-trip interval.
      {1000, 2, PlaySkip::kPaused, kNone, kRelaxed, kOffMode},
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},  // quick: backoff 2 (4 s)
  });
  CHECK(run.state.backoff == 2);
  CHECK(run.state.cooldown_us == 4000000);
  CHECK(run.state.skipped_lead2_total == 1000);  // relaxed lead-2 frames kept out
  run.Run({
      {40, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {3, 2, PlaySkip::kNone, kTrip, kSession, kOffMode},  // quick, backoff 3 > 2: session
  });
  CHECK(run.state.session_latched);
  CHECK(run.state.trips_total == 4);
  CHECK(run.state.rearms_total == 3);
  CHECK(run.state.stats.session_latches == 1);
  run.Run({
      {20000, 1, PlaySkip::kNone, kNone, kSession, kStrictMode},  // never re-armed
  });
  CHECK(run.state.CooldownLeftS() == 0.0);
}

TEST_CASE("Frame lead guard l116: a trip long after the re-arm starts at the base cool-down",
          "[graphics][frame_lead_limit][l116]") {
  CoolRun run;
  run.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
      {10, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
  });
  REQUIRE(run.state.backoff == 1);
  run.Run({
      {20, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {30, 1, PlaySkip::kNone, kNone, kRelaxed, kOffMode},  // 3.0 s of counted play: not quick
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
  });
  CHECK_FALSE(run.state.last_trip_quick);
  CHECK(run.state.backoff == 0);
  CHECK(run.state.cooldown_us == 1000000);
  // retrip_s 0: never quick.
  CoolRun never;
  never.cooldown.retrip_s = 0;
  never.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
      {10, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
  });
  CHECK(never.state.backoff == 0);
  // backoff_max 0: the first quick re-trip latches for the session.
  CoolRun strict;
  strict.cooldown.backoff_max = 0;
  strict.Run({
      {3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode},
      {10, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
      {3, 2, PlaySkip::kNone, kTrip, kSession, kOffMode},
  });
}

TEST_CASE("Frame lead guard l116: skipped frames freeze the window",
          "[graphics][frame_lead_limit][l116]") {
  for (const PlaySkip skip : {PlaySkip::kUnfocused, PlaySkip::kPaused, PlaySkip::kOutlier}) {
    INFO("skip " << rex::perf::PlaySkipName(skip));
    CoolRun run;
    run.Run({
        {2, 2, PlaySkip::kNone, kNone, kRelaxed, kOffMode},  // 2 lead-2 frames in the window
        {500, 2, skip, kNone, kRelaxed, kOffMode},           // 500 skipped lead-2 frames
    });
    CHECK(run.state.window.ones() == 2);  // frozen: the skipped frames never entered it
    CHECK(run.state.window.filled() == 2);
    CHECK(run.state.skipped_lead2_total == 500);
    CHECK(run.state.skipped_total[rex::perf::PlaySkipIndex(skip)] == 500);
    run.Run({{1, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode}});  // the 3rd counted lead-2
  }
  // A frame that opened with the sleep inactive (not relaxed) is counted as
  // skipped but not as a skipped lead-2 frame.
  CoolRun inactive;
  inactive.Frame(2, PlaySkip::kPaused, false);
  CHECK(inactive.state.skipped_total[1] == 1);
  CHECK(inactive.state.skipped_lead2_total == 0);
}

TEST_CASE("Frame lead guard l116: the l115 background squeeze no longer trips",
          "[graphics][frame_lead_limit][l116]") {
  // Session 29865940: a clean play window, then 14 minutes paused and
  // unfocused during which 74 frames of one minute ran at lead 2 (81 in the
  // window with the play frames before): the l97 guard latched.
  auto replay = [](FrameLeadGuardAction action, bool skip_on) {
    CoolRun run;
    run.action = action;
    run.guard_frames = kFrameLeadLowLatencyGuardFramesDefault;
    run.guard_lead2 = kFrameLeadLowLatencyGuardLead2Default;
    run.cooldown = {};
    run.interval_us = 15000;
    uint64_t trips = 0;
    for (int f = 0; f < 2600; ++f) {  // play: 7 lead-2 frames
      trips += run.Frame(f % 370 == 0 ? 2 : 1, PlaySkip::kNone).first == kTrip ? 1 : 0;
    }
    for (int f = 0; f < 2700; ++f) {  // unfocused pause: 74 lead-2 frames
      const PlaySkip skip = skip_on ? PlaySkip::kUnfocused : PlaySkip::kNone;
      trips += run.Frame(f < 74 ? 2 : 1, skip).first == kTrip ? 1 : 0;
    }
    for (int f = 0; f < 20000; ++f) {  // play again: 1 lead-2 frame in 400
      trips += run.Frame(f % 400 == 0 ? 2 : 1, PlaySkip::kNone).first == kTrip ? 1 : 0;
    }
    return std::make_pair(trips, run.state.StateKind());
  };
  const auto with_skip = replay(FrameLeadGuardAction::kCooldown, true);
  CHECK(with_skip.first == 0);
  CHECK(with_skip.second == kRelaxed);
  // Without the skip the l97 latch (action 0) trips once and holds.
  const auto l115 = replay(FrameLeadGuardAction::kLatch, false);
  CHECK(l115.first == 1);
  CHECK(l115.second == FrameLeadGuardStateKind::kLatched);
  // Without the skip, action 4 trips but re-arms after 60 s of play.
  const auto cool = replay(FrameLeadGuardAction::kCooldown, false);
  CHECK(cool.first == 1);
  CHECK(cool.second == kRelaxed);
}

TEST_CASE("Frame lead guard l116: action 0 keeps the session latch",
          "[graphics][frame_lead_limit][l116]") {
  CoolRun run;
  run.action = FrameLeadGuardAction::kLatch;
  run.Run({
      {3, 2, PlaySkip::kNone, kTrip, FrameLeadGuardStateKind::kLatched, kOffMode},
      {20000, 1, PlaySkip::kNone, kNone, FrameLeadGuardStateKind::kLatched, kStrictMode},
  });
  CHECK(run.state.rearms_total == 0);
  // Switching to action 4 while latched starts a cool-down at the current backoff.
  run.action = FrameLeadGuardAction::kCooldown;
  run.Run({
      {9, 1, PlaySkip::kNone, kNone, kCooling, kStrictMode},
      {1, 1, PlaySkip::kNone, kRearm, kRelaxed, kStrictMode},
  });
}

TEST_CASE("Frame lead guard l116: lines and fields", "[graphics][frame_lead_limit][l116]") {
  CoolRun run;
  run.cooldown = {};
  run.Run({{3, 2, PlaySkip::kNone, kTrip, kCooling, kOffMode}});
  run.Frame(2, PlaySkip::kPaused);
  const std::string trip = FormatFrameLeadGuardCooldownTripLine(
      77, run.state, 30, 2, FrameLeadStrictMode::kStrict, run.cooldown);
  CHECK(trip ==
        "MCLA_LEAD_LL v=1 kind=guard_trip frame=77 lead2_in_window=3 window_filled=3 "
        "guard_frames=30 guard_lead2=2 strict_now=1 guard_action=4 trips=1 quick=0 backoff=0 "
        "backoff_max=3 cooldown_s=60 retrip_s=300 skipped=unfocused:0,paused:1,outlier:0 "
        "skipped_lead2=0 (the configured mode for 60 s of counted play, then relaxed again)");
  run.state.session_latched = true;
  CHECK(FormatFrameLeadGuardCooldownTripLine(77, run.state, 30, 2, FrameLeadStrictMode::kStrict,
                                             run.cooldown)
            .find("(latched for the session: quick re-trip above the backoff cap)") !=
        std::string::npos);
  run.state.session_latched = false;
  run.state.last_cooldown_us = 120000000;
  run.state.rearms_total = 2;
  CHECK(FormatFrameLeadGuardCooldownRearmLine(90, run.state) ==
        "MCLA_LEAD_LL v=1 kind=guard_rearm frame=90 guard_action=4 cooldown_s=120 trips=1 "
        "rearms=2 backoff=0 skipped=unfocused:0,paused:1,outlier:0 (relaxed again)");
  CHECK(
      FormatFrameLeadGuardSkipLine(91, PlaySkip::kNone, PlaySkip::kUnfocused, 500, 3, run.state) ==
      "MCLA_LEAD_LL v=1 kind=guard_skip frame=91 from=none to=unfocused span_frames=500 "
      "span_lead2=3 guard_state=cooldown cooldown_left_s=60 "
      "skipped=unfocused:0,paused:1,outlier:0 skipped_lead2=0 (skipped frames do not enter "
      "the guard window and do not advance a cool-down)");
  CHECK(FormatFrameLeadGuardSkipFields(run.state, run.cooldown, true, 4) ==
        " lead_ll_skipped=unfocused:0,paused:1,outlier:0 lead_ll_skipped_lead2=0 "
        "lead_ll_guard_skip=1 lead_ll_guard_state=cooldown lead_ll_guard_backoff=0 "
        "lead_ll_guard_cooldown_s=60 lead_ll_guard_cooldown_left_s=60 "
        "lead_ll_guard_session_latches=0 lead_ll_skip_lines_suppressed=4");
  // The state names.
  CHECK(std::string(rex::graphics::FrameLeadGuardStateName(kRelaxed)) == "relaxed");
  CHECK(std::string(rex::graphics::FrameLeadGuardStateName(kSession)) == "session");
  CHECK(std::string(rex::graphics::FrameLeadGuardStateName(FrameLeadGuardStateKind::kLatched)) ==
        "latched");
}
