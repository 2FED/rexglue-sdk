// l99: MCLA_HITCH (frame_hitch.h) and MCLA_VRAM_SDK (vram_census.h).

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <cstdint>
#include <random>
#include <string>
#include <vector>

#include <rex/graphics/util/vram_census.h>
#include <rex/perf/frame_hitch.h>

using rex::perf::ComputeHitchFrame;
using rex::perf::FormatHitchLine;
using rex::perf::FormatHitchSummaryLine;
using rex::perf::FrameIntervalMedian;
using rex::perf::HitchCause;
using rex::perf::HitchCauseHint;
using rex::perf::HitchCounters;
using rex::perf::HitchFrame;
using rex::perf::HitchFrameInputs;
using rex::perf::HitchReporter;
using rex::perf::IsHitch;

namespace {

size_t CountOf(const std::string& text, const std::string& needle) {
  size_t count = 0;
  for (size_t pos = text.find(needle); pos != std::string::npos; pos = text.find(needle, pos + 1)) {
    ++count;
  }
  return count;
}

std::string FieldValue(const std::string& line, const std::string& key) {
  const std::string needle = " " + key + "=";
  const size_t pos = line.find(needle);
  if (pos == std::string::npos) {
    return "<missing>";
  }
  const size_t start = pos + needle.size();
  const size_t end = line.find(' ', start);
  return line.substr(start, end == std::string::npos ? std::string::npos : end - start);
}

}  // namespace

TEST_CASE("Hitch: threshold is max(35 ms, 1.6 x median)", "[perf][frame_hitch][l99]") {
  // l101: max(35 ms, 1.6 x median).
  CHECK(rex::perf::HitchThresholdUs(0) == 35000);
  CHECK(rex::perf::HitchThresholdUs(16667) == 35000);
  CHECK(rex::perf::HitchThresholdUs(21875) == 35000);
  CHECK(rex::perf::HitchThresholdUs(25000) == 40000);
  CHECK(rex::perf::HitchThresholdUs(30000) == 48000);
  CHECK_FALSE(IsHitch(35000, 10000));
  CHECK(IsHitch(35001, 10000));
  CHECK_FALSE(IsHitch(48000, 30000));
  CHECK(IsHitch(48001, 30000));
  // The l100 PC normal frame (19.2 ms median): the 35 ms floor applies.
  CHECK(rex::perf::HitchThresholdUs(19240) == 35000);
  CHECK(IsHitch(35500, 19240));
  CHECK(rex::perf::HitchThresholdUs(24000) == 38400);
  // Every interval at or below the floor is never a hitch, whatever the median.
  for (uint64_t median = 0; median <= 100000; median += 997) {
    CHECK_FALSE(IsHitch(rex::perf::kHitchFloorUs, median));
  }
}

TEST_CASE("Hitch: running median matches a sorted reference", "[perf][frame_hitch][l99]") {
  FrameIntervalMedian median;
  CHECK(median.Median() == 0);
  CHECK(median.count() == 0);
  std::mt19937 rng(99);
  std::uniform_int_distribution<uint32_t> dist(1000, 200000);
  std::vector<uint32_t> all;
  for (int i = 0; i < 2000; ++i) {
    const uint32_t v = dist(rng);
    median.Push(v);
    all.push_back(v);
    const size_t n = std::min(all.size(), rex::perf::kHitchMedianWindow);
    std::vector<uint32_t> window(all.end() - ptrdiff_t(n), all.end());
    std::sort(window.begin(), window.end());
    REQUIRE(median.count() == n);
    REQUIRE(median.Median() == window[n / 2]);
  }
}

TEST_CASE("Hitch: per-frame deltas and the cause hint", "[perf][frame_hitch][l99]") {
  HitchCounters p;
  p.ring_idle_us = 1000;
  p.wrm_us = 500;
  p.strict_wait_us = 100;
  p.ll_sleep_us = 50;
  p.tex_creates = 10;
  p.tex_create_us = 100;
  p.tex_evicts = 4;
  p.tex_loads = 7;
  p.pso_new = 3;
  p.shader_new = 2;
  p.im_loads = 11;
  p.submissions = 40;
  p.upload_bytes = 1u << 20;
  HitchCounters c = p;
  HitchFrameInputs in;
  in.frame = 1234;
  in.interval_us = 120000;
  in.median_us = 22000;
  in.tsc_mhz = 1000.0;  // 1e6 ticks per ms
  in.draws = 5000;
  in.lead = 1;
  in.split = true;

  SECTION("guest") {
    c.ring_idle_us += 90000;
    c.ll_sleep_us += 10000;
    const HitchFrame f = ComputeHitchFrame(p, c, in);
    CHECK(f.guest_sim_ms == 90.0);
    CHECK(f.ll_sleep_ms == 10.0);
    CHECK(f.cp_wait_ms == 90.0);
    CHECK(f.cp_busy_ms == 30.0);
    const auto cause = HitchCauseHint(f);
    CHECK(cause.cause == HitchCause::kGuest);
    CHECK(cause.ms == 80.0);
  }
  SECTION("gpu: strict wait inside the fence region is not counted twice") {
    c.strict_wait_us += 40000;
    c.fence_wait_ticks += 50000000;  // 50 ms of kFenceWait, 40 of them strict
    c.wrm_us += 20000;
    const HitchFrame f = ComputeHitchFrame(p, c, in);
    CHECK(f.strict_wait_ms == 40.0);
    CHECK(f.fence_wait_ms == 10.0);
    CHECK(f.wrm_ms == 20.0);
    CHECK(f.cp_busy_ms == 100.0);
    const auto cause = HitchCauseHint(f);
    CHECK(cause.cause == HitchCause::kGpu);
    CHECK(cause.ms == 70.0);
  }
  SECTION("cp_busy minus the regions inside it") {
    c.upload_ticks += 20000000;
    c.pipeline_wait_ticks += 10000000;
    c.tex_create_us += 5000;
    const HitchFrame f = ComputeHitchFrame(p, c, in);
    CHECK(f.upload_ms == 20.0);
    CHECK(f.pso_wait_ms == 10.0);
    CHECK(f.tex_create_ms == 5.0);
    const auto cause = HitchCauseHint(f);
    CHECK(cause.cause == HitchCause::kCpBusy);
    CHECK(cause.ms == 85.0);
  }
  SECTION("each single contributor wins when it dominates") {
    struct Case {
      HitchCause cause;
      void (*apply)(HitchCounters&);
    } cases[] = {
        // The CP is idle while the guest sleeps: ring idle includes the sleep.
        {HitchCause::kSleep,
         [](HitchCounters& x) {
           x.ll_sleep_us += 100000;
           x.ring_idle_us += 100000;
         }},
        {HitchCause::kUpload, [](HitchCounters& x) { x.upload_ticks += 100000000; }},
        {HitchCause::kTex, [](HitchCounters& x) { x.tex_create_us += 100000; }},
        {HitchCause::kPso, [](HitchCounters& x) { x.pipeline_wait_ticks += 100000000; }},
        {HitchCause::kGpu, [](HitchCounters& x) { x.present_ticks += 100000000; }},
        {HitchCause::kGpu, [](HitchCounters& x) { x.readback_wait_ticks += 100000000; }},
        {HitchCause::kGuest, [](HitchCounters& x) { x.ring_idle_us += 110000; }},
    };
    for (const auto& k : cases) {
      HitchCounters x = p;
      k.apply(x);
      CHECK(HitchCauseHint(ComputeHitchFrame(p, x, in)).cause == k.cause);
    }
  }
  SECTION("split off: region terms are 0 and stay in cp_busy") {
    in.split = false;
    c.fence_wait_ticks += 50000000;
    c.strict_wait_us += 40000;
    const HitchFrame f = ComputeHitchFrame(p, c, in);
    CHECK(f.fence_wait_ms == 0.0);
    CHECK(f.strict_wait_ms == 40.0);
    CHECK_FALSE(f.split);
  }
  SECTION("counter deltas and wrap safety") {
    c.tex_creates += 9;
    c.tex_evicts += 8;
    c.tex_loads += 6;
    c.pso_new += 2;
    c.shader_new += 1;
    c.im_loads += 300;
    c.submissions += 3;
    c.upload_bytes += 3u << 20;
    c.gpu_busy_us = p.gpu_busy_us + 18000;
    const HitchFrame f = ComputeHitchFrame(p, c, in);
    CHECK(f.tex_creates == 9);
    CHECK(f.tex_evicts == 8);
    CHECK(f.tex_loads == 6);
    CHECK(f.pso_new == 2);
    CHECK(f.shader_new == 1);
    CHECK(f.im_loads == 300);
    CHECK(f.subm == 3);
    CHECK(f.upload_mb == 3.0);
    CHECK(f.gpu_busy_ms == 18.0);
    CHECK(f.draws == 5000);
    CHECK(f.lead == 1);
    // A counter that went backwards (reset) gives 0, not a huge delta.
    HitchCounters back = p;
    back.tex_creates = 0;
    CHECK(ComputeHitchFrame(p, back, in).tex_creates == 0);
  }
}

TEST_CASE("Hitch: event line fields", "[perf][frame_hitch][l99]") {
  HitchFrame f;
  f.frame = 77;
  f.ms = 149.7;
  f.median_ms = 22.1;
  f.guest_sim_ms = 100.0;
  f.vram_known = true;
  f.vram_over_mb = 125;
  f.split = true;
  const std::string line = FormatHitchLine(f, 5);
  CHECK(line.rfind("MCLA_HITCH v=1 frame=77 ms=149.7 median_ms=22.1 cause_hint=guest ", 0) == 0);
  const char* keys[] = {"frame",
                        "ms",
                        "median_ms",
                        "cause_hint",
                        "guest_sim_ms",
                        "cp_busy_ms",
                        "cp_wait_ms",
                        "strict_wait_ms",
                        "ll_sleep_ms",
                        "fence_wait_ms",
                        "wrm_ms",
                        "rbsync_ms",
                        "stream_finish_ms",
                        "upload_ms",
                        "upload_mb",
                        "watch_arm_ms",
                        "draw_ms",
                        "present_ms",
                        "gpu_busy_ms",
                        "tex_creates",
                        "tex_create_ms",
                        "tex_evicts",
                        "tex_loads",
                        "pso_new",
                        "pso_wait_ms",
                        "shader_new",
                        "im_loads",
                        "draws",
                        "subm",
                        "lead",
                        "vram_over_mb",
                        "cause_ms",
                        "split",
                        "seq"};
  size_t last = 0;
  for (const char* key : keys) {
    const std::string needle = std::string(" ") + key + "=";
    INFO(key);
    CHECK(CountOf(line, needle) == 1);
    const size_t pos = line.find(needle);
    CHECK(pos > last);
    last = pos;
  }
  CHECK(FieldValue(line, "vram_over_mb") == "125");
  CHECK(FieldValue(line, "split") == "1");
  CHECK(FieldValue(line, "seq") == "5");
  f.vram_known = false;
  CHECK(FieldValue(FormatHitchLine(f, 6), "vram_over_mb") == "na");
}

TEST_CASE("Hitch: reporter rate limit and summary", "[perf][frame_hitch][l99]") {
  HitchReporter r;
  size_t logged = 0;
  for (uint64_t i = 0; i < 35; ++i) {
    logged += r.Note(60000 + i * 1000, 100 + i) ? 1 : 0;
  }
  CHECK(logged == rex::perf::kHitchLinesPerMinute);
  CHECK(r.seq() == 35);
  CHECK(r.logged_seq() == 20);
  const rex::perf::HitchMinute m = r.TakeMinute();
  CHECK(m.count == 35);
  CHECK(m.logged == 20);
  CHECK(m.suppressed == 15);
  CHECK(m.max_us == 94000);
  CHECK(m.max_frame == 134);
  const std::string line = FormatHitchSummaryLine(m, 2700, 22000, r.seq());
  CHECK(line ==
        "MCLA_HITCH v=1 kind=summary count=35 max_ms=94.0 suppressed=15 logged=20 frames=2700 "
        "median_ms=22.0 max_frame=134 total=35 floor_ms=35 factor=1.6 lines_max=20");
  // A new minute has a new budget; the sequences continue.
  CHECK(r.Note(70000, 200));
  CHECK(r.seq() == 36);
  CHECK(r.logged_seq() == 21);
  const rex::perf::HitchMinute empty_after = r.TakeMinute();
  CHECK(empty_after.count == 1);
  CHECK(r.TakeMinute().count == 0);
}

TEST_CASE("VRAM census line", "[graphics][vram_census][l99]") {
  rex::graphics::SdkVramCensus c;
  constexpr uint64_t kMb = 1u << 20;
  c.tex_heaps_reserved = 2304 * kMb;
  c.tex_ready_heaps = 256 * kMb;
  c.tex_used = 2200 * kMb;
  c.tex_placed_used = 2120 * kMb;
  c.rt = 700 * kMb;
  c.edram = 40 * kMb;
  c.scaled_resolve = 160 * kMb;
  c.shared_mem = 512 * kMb;
  c.other_known = 16 * kMb;
  c.readback = 8 * kMb;
  c.upload_pool = 64 * kMb;
  CHECK(rex::graphics::SdkVramLocalKnownBytes(c) ==
        (2304 + 256 + 80 + 700 + 40 + 160 + 512 + 16) * kMb);
  std::string line = rex::graphics::FormatSdkVramLine(c, "minute");
  CHECK(line.rfind("MCLA_VRAM_SDK v=1 reason=minute budget_mb=na usage_mb=na over_mb=na ", 0) == 0);
  CHECK(FieldValue(line, "unaccounted_mb") == "na");
  CHECK(FieldValue(line, "local_known_mb") == "4068");
  CHECK(FieldValue(line, "tex_committed_mb") == "80");
  CHECK(FieldValue(line, "swapchain_mb") == "na");
  c.host_valid = true;
  c.budget_mb = 5680;
  c.usage_mb = 5897;
  c.nonlocal_mb = 200;
  c.host_age_ms = 400;
  line = rex::graphics::FormatSdkVramLine(c, "minute");
  CHECK(FieldValue(line, "over_mb") == "217");
  CHECK(FieldValue(line, "unaccounted_mb") == "1829");
  CHECK(FieldValue(line, "host_age_s") == "0.4");
  const char* keys[] = {"reason",
                        "budget_mb",
                        "usage_mb",
                        "over_mb",
                        "nonlocal_mb",
                        "host_age_s",
                        "tex_heaps_reserved_mb",
                        "tex_ready_heaps_mb",
                        "tex_used_mb",
                        "tex_committed_mb",
                        "rt_mb",
                        "edram_mb",
                        "scaled_resolve_mb",
                        "shared_mem_mb",
                        "readback_mb",
                        "upload_pool_mb",
                        "swapchain_mb",
                        "other_known_mb",
                        "local_known_mb",
                        "unaccounted_mb"};
  for (const char* key : keys) {
    INFO(key);
    CHECK(CountOf(line, std::string(" ") + key + "=") == 1);
  }
  CHECK(rex::graphics::VramMb(kMb / 2 - 1) == 0);
  CHECK(rex::graphics::VramMb(kMb / 2) == 1);
}

TEST_CASE("Hitch: paused and unfocused frames are labelled, not attributed",
          "[perf][frame_hitch][l116]") {
  using rex::perf::HitchFrameInputs;
  using rex::perf::PlayState;
  // The l115 15:38 cluster: guest_sim 150 ms while the window was unfocused.
  HitchFrame f;
  f.frame = 9;
  f.ms = 200.0;
  f.guest_sim_ms = 150.0;
  CHECK(FieldValue(FormatHitchLine(f, 1), "cause_hint") == "guest");
  CHECK(FieldValue(FormatHitchLine(f, 1), "state") == "play");
  CHECK(FieldValue(FormatHitchLine(f, 1), "raw_cause") == "guest");
  f.play_state = PlayState::kUnfocused;
  std::string line = FormatHitchLine(f, 2);
  CHECK(FieldValue(line, "cause_hint") == "unfocused");
  CHECK(FieldValue(line, "state") == "unfocused");
  CHECK(FieldValue(line, "raw_cause") == "guest");
  CHECK(FieldValue(line, "cause_ms") == "150.00");
  f.play_state = PlayState::kPaused;
  line = FormatHitchLine(f, 3);
  CHECK(FieldValue(line, "cause_hint") == "paused");
  CHECK(FieldValue(line, "raw_cause") == "guest");
  // The appended fields come after seq.
  CHECK(line.find(" state=") > line.find(" seq="));
  CHECK(line.find(" raw_cause=") > line.find(" state="));
  // ComputeHitchFrame carries the input state.
  HitchCounters p, c;
  HitchFrameInputs in;
  in.interval_us = 50000;
  in.play_state = PlayState::kUnfocused;
  CHECK(ComputeHitchFrame(p, c, in).play_state == PlayState::kUnfocused);
}