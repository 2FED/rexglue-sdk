#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include <rex/graphics/util/frame_lead_limit.h>

using rex::graphics::FormatFrameLeadLimitFields;
using rex::graphics::FrameLeadLimitAwaitFrame;
using rex::graphics::FrameLeadLimitStats;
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
ModelResult RunModel(const ModelInput& in, int32_t limit, bool reference) {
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
    {
      // Existing rule: frame F-3 (unbounded).
      const uint64_t sub = closed[frame % kQueueFrames];
      if (sub && gpu_done[sub] > now) {
        now = gpu_done[sub];
      }
    }
    res.open_times.push_back(now);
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
    }
    const uint64_t closing = gpu_done.size() - 1;
    closed[frame % kQueueFrames] = closing;
    frame_end_subs.push_back(closing);
    const uint64_t gauge = in_flight_frames(now, 8);
    res.gauge_max = std::max(res.gauge_max, gauge);
    res.gauge2 += gauge >= 2 ? 1 : 0;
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
