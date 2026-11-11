#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <deque>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <rex/graphics/util/frame_lead_limit.h>

using rex::graphics::FormatFrameLeadLimitFields;
using rex::graphics::FormatFrameLeadStrictFields;
using rex::graphics::FrameLeadAdaptiveState;
using rex::graphics::FrameLeadAdaptiveTrigger;
using rex::graphics::FrameLeadLimitAwaitFrame;
using rex::graphics::FrameLeadLimitStats;
using rex::graphics::FrameLeadStrictAwaitFrame;
using rex::graphics::FrameLeadStrictMode;
using rex::graphics::FrameLeadStrictModeFromCvar;
using rex::graphics::FrameLeadStrictStats;
using rex::graphics::kFrameLeadAdaptiveHoldFrames;
using rex::graphics::kFrameLeadLimitWaitTimeoutMs;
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

// reference: the 7cbfe3b rule only (no FrameLeadLimitAwaitFrame call).
// strict: l91 d3d12_frame_lead_strict (kOff: the 4ec7abd model unchanged; the
// fence bookkeeping below does not change any time).
ModelResult RunModel(const ModelInput& in, int32_t limit, bool reference,
                     FrameLeadStrictMode strict = FrameLeadStrictMode::kOff) {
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
      const uint64_t a = FrameLeadStrictAwaitFrame(frame, strict);
      if (a) {
        const uint64_t sub = closed[a % kQueueFrames];
        const bool incomplete = sub && gpu_done[sub] > now;
        bool wait = incomplete;
        if (strict == FrameLeadStrictMode::kAdaptive) {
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
