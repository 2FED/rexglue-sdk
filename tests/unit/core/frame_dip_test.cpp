// l101: MCLA_DIP (frame_dip.h).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>

#include <rex/perf/frame_dip.h>

using rex::perf::DipAccumulator;
using rex::perf::DipCause;
using rex::perf::DipCauseHint;
using rex::perf::DipDetector;
using rex::perf::DipSecondStats;
using rex::perf::DipStep;

namespace {

DipSecondStats Second(double fps, double draws = 4000.0) {
  DipSecondStats s;
  s.fps = fps;
  s.frames = uint64_t(fps + 0.5);
  s.frame_ms = 1000.0 / fps;
  s.draws = draws;
  // A GPU-light, CP-light frame by default (cause unknown).
  s.cp_work_ms = 0.3 * s.frame_ms;
  s.gpu_busy_ms = 0.5 * s.frame_ms;
  return s;
}

}  // namespace

TEST_CASE("Dip: accumulator closes a second at 1 s of frames", "[perf][frame_dip][l101]") {
  DipAccumulator a;
  for (int i = 0; i < 49; ++i) {
    REQUIRE_FALSE(a.AddFrame(20000, 4000));
  }
  REQUIRE(a.AddFrame(20000, 4000));
  const DipAccumulator::Second s = a.Take();
  REQUIRE(s.frames == 50);
  REQUIRE(s.elapsed_us == 1000000);
  REQUIRE(s.fps() == 50.0);
  REQUIRE(s.draws_per_frame() == 4000.0);
  REQUIRE(a.Take().frames == 0);
}

TEST_CASE("Dip: no detection before 10 baseline seconds", "[perf][frame_dip][l101]") {
  DipDetector d;
  for (int i = 0; i < 9; ++i) {
    REQUIRE(d.OnSecond(Second(50.0)).kind == DipStep::Kind::kNone);
  }
  // The 10th second is still before a full minimum baseline when measured.
  REQUIRE(d.OnSecond(Second(20.0)).kind == DipStep::Kind::kNone);
  REQUIRE(d.baseline_count() == 10);
}

TEST_CASE("Dip: open, continue, close and the summary", "[perf][frame_dip][l101]") {
  DipDetector d;
  for (int i = 0; i < 30; ++i) {
    d.OnSecond(Second(50.0));
  }
  // 40.0 is not more than 20 % below 50 (fps < 40 opens).
  REQUIRE(d.OnSecond(Second(40.0)).kind == DipStep::Kind::kNone);
  DipStep s = d.OnSecond(Second(39.9, 7000.0));
  REQUIRE(s.kind == DipStep::Kind::kOpen);
  REQUIRE(s.write_second_line);
  REQUIRE(s.seq == 1);
  REQUIRE(s.second == 1);
  REQUIRE(s.median_fps == 50.0);
  s = d.OnSecond(Second(31.7, 8700.0));
  REQUIRE(s.kind == DipStep::Kind::kContinue);
  REQUIRE(s.second == 2);
  // The baseline is frozen in the dip: the median stays 50.
  REQUIRE(s.median_fps == 50.0);
  s = d.OnSecond(Second(48.0));
  REQUIRE(s.kind == DipStep::Kind::kClose);
  REQUIRE(s.summary.seq == 1);
  REQUIRE(s.summary.seconds == 2);
  REQUIRE(s.summary.min_fps == 31.7);
  REQUIRE(s.summary.median_fps == 50.0);
  REQUIRE(s.summary.max_draws == 8700.0);
  REQUIRE(s.summary.duration_s > 1.9);
  REQUIRE(s.summary.duration_s < 2.1);
  REQUIRE(!d.open());
  const rex::perf::DipMinute m = d.TakeMinute();
  REQUIRE(m.dips == 1);
  REQUIRE(m.seconds == 2);
  REQUIRE(m.logged == 2);
  REQUIRE(m.min_fps == 31.7);
  const std::string summary = rex::perf::FormatDipSummaryLine(s.summary, 99);
  REQUIRE(summary.rfind("MCLA_DIP v=1 kind=summary seq=1 frame=99 seconds=2 ", 0) == 0);
  REQUIRE(summary.find(" min_fps=31.7 ") != std::string::npos);
}

TEST_CASE("Dip: line budget of 30 per minute", "[perf][frame_dip][l101]") {
  DipDetector d;
  for (int i = 0; i < 30; ++i) {
    d.OnSecond(Second(50.0));
  }
  int lines = 0;
  for (int i = 0; i < 45; ++i) {
    lines += d.OnSecond(Second(30.0)).write_second_line ? 1 : 0;
  }
  REQUIRE(lines == 30);
  const rex::perf::DipMinute m = d.TakeMinute();
  REQUIRE(m.suppressed == 15);
  REQUIRE(m.seconds == 45);
  // The next minute writes again.
  REQUIRE(d.OnSecond(Second(30.0)).write_second_line);
}

TEST_CASE("Dip: a lasting new level becomes the baseline after 60 s", "[perf][frame_dip][l101]") {
  DipDetector d;
  for (int i = 0; i < 30; ++i) {
    d.OnSecond(Second(60.0));
  }
  DipStep s;
  int seconds = 0;
  do {
    s = d.OnSecond(Second(40.0));
    ++seconds;
  } while (s.kind != DipStep::Kind::kClose && seconds < 200);
  // Frozen for 60 s, then the 40 fps seconds enter the ring and take over
  // the median after 15 more (30-entry ring).
  REQUIRE(s.kind == DipStep::Kind::kClose);
  REQUIRE(seconds > 60);
  REQUIRE(seconds < 90);
}

TEST_CASE("Dip: cause rules", "[perf][frame_dip][l101]") {
  DipSecondStats s = Second(37.7, 7155.0);  // the l100 PC dip: 26.5 ms
  s.frame_ms = 26.53;
  s.cp_work_ms = 22.12;
  s.gpu_busy_ms = 21.23;
  s.strict_wait_ms = 3.02;
  REQUIRE(DipCauseHint(s, 3885.0) == DipCause::kCpDraws);
  // Same frame without more draws: strict (CP-bound, strict >= 10 %).
  REQUIRE(DipCauseHint(s, 7000.0) == DipCause::kStrict);
  s.strict_wait_ms = 0.5;
  REQUIRE(DipCauseHint(s, 7000.0) == DipCause::kCpOther);
  // GPU-bound.
  s.gpu_busy_ms = 24.0;
  REQUIRE(DipCauseHint(s, 3885.0) == DipCause::kGpu);
  // Guest-bound wins first (the Reflex sleep is taken out).
  s.guest_sim_ms = 10.0;
  REQUIRE(DipCauseHint(s, 3885.0) == DipCause::kGuest);
  s.ll_sleep_ms = 8.0;
  REQUIRE(DipCauseHint(s, 3885.0) == DipCause::kGpu);
  // Nothing dominant.
  DipSecondStats u = Second(30.0);
  REQUIRE(DipCauseHint(u, 4000.0) == DipCause::kUnknown);
  u.frame_ms = 0.0;
  REQUIRE(DipCauseHint(u, 4000.0) == DipCause::kUnknown);
}

TEST_CASE("Dip: second stats and the line", "[perf][frame_dip][l101]") {
  rex::perf::HitchFrame totals;
  totals.ms = 1000.0;
  totals.guest_sim_ms = 50.0;
  totals.wrm_ms = 0.0;
  totals.cp_wait_ms = 50.0;
  totals.cp_busy_ms = 950.0;
  totals.fence_wait_ms = 100.0;
  totals.strict_wait_ms = 150.0;
  totals.gpu_busy_ms = 800.0;
  totals.subm = 400;
  totals.tex_creates = 12;
  totals.split = true;
  DipAccumulator::Second sec{40, 1000000, 40 * 7000};
  const DipSecondStats s = rex::perf::ComputeDipSecond(totals, sec);
  REQUIRE(s.fps == 40.0);
  REQUIRE(s.frame_ms == 25.0);
  REQUIRE(s.cp_busy_ms == 23.75);
  REQUIRE(s.cp_work_ms == 17.5);
  REQUIRE(s.gpu_busy_ms == 20.0);
  REQUIRE(s.draws == 7000.0);
  REQUIRE(s.subm == 10.0);
  REQUIRE(s.tex_creates == 12);
  DipStep step;
  step.seq = 3;
  step.second = 2;
  step.median_fps = 50.0;
  step.baseline_draws = 4000.0;
  step.cause = DipCause::kCpDraws;
  const std::string line = rex::perf::FormatDipSecondLine(step, s, 1234);
  REQUIRE(line.rfind("MCLA_DIP v=1 kind=second seq=3 sec=2 frame=1234 fps=40.0 median_fps=50.0 "
                     "ratio=0.80 cause_hint=cp_draws frame_ms=25.00 draws=7000 base_draws=4000 ",
                     0) == 0);
  REQUIRE(line.find(" split=1") != std::string::npos);
  const std::string minute = rex::perf::FormatDipMinuteLine({}, 0);
  REQUIRE(minute ==
          "MCLA_DIP v=1 kind=minute dips=0 seconds=0 logged=0 suppressed=0 min_fps=0.0 total=0 "
          "open_ratio=0.80 baseline_s=30 lines_max=30");
}

TEST_CASE("Dip: paused and unfocused seconds are labelled", "[perf][frame_dip][l116]") {
  using rex::perf::PlayState;
  // The accumulator counts the frames by play state.
  DipAccumulator a;
  for (int i = 0; i < 30; ++i) {
    a.AddFrame(20000, 100, PlayState::kPaused);
  }
  for (int i = 0; i < 20; ++i) {
    a.AddFrame(20000, 100, i < 5 ? PlayState::kUnfocused : PlayState::kPlay);
  }
  const DipAccumulator::Second sec = a.Take();
  CHECK(sec.frames == 50);
  CHECK(sec.paused == 30);
  CHECK(sec.unfocused == 5);
  CHECK(a.Take().paused == 0);
  rex::perf::HitchFrame totals;
  totals.ms = 1000.0;
  totals.guest_sim_ms = 900.0;  // would be guest
  DipSecondStats s = rex::perf::ComputeDipSecond(totals, sec);
  CHECK(s.paused_frames == 30);
  CHECK(s.unfocused_frames == 5);
  CHECK(DipCauseHint(s, 100.0) == DipCause::kPaused);
  s.unfocused_frames = 30;
  CHECK(DipCauseHint(s, 100.0) == DipCause::kUnfocused);  // ties go to unfocused
  s.paused_frames = 0;
  s.unfocused_frames = 25;  // exactly half
  CHECK(DipCauseHint(s, 100.0) == DipCause::kUnfocused);
  s.unfocused_frames = 24;  // below half: the play rules
  CHECK(DipCauseHint(s, 100.0) == DipCause::kGuest);
  CHECK(std::string(rex::perf::DipCauseName(DipCause::kPaused)) == "paused");
  CHECK(std::string(rex::perf::DipCauseName(DipCause::kUnfocused)) == "unfocused");
  CHECK(std::string(rex::perf::DipCauseName(DipCause::kUnknown)) == "unknown");
  DipStep step;
  step.cause = DipCause::kPaused;
  s.unfocused_frames = 5;
  s.paused_frames = 30;
  const std::string line = rex::perf::FormatDipSecondLine(step, s, 1);
  CHECK(line.find(" cause_hint=paused ") != std::string::npos);
  CHECK(line.find(" paused_frames=30 unfocused_frames=5") != std::string::npos);
  // A dip summary of paused seconds names the state.
  DipDetector d;
  for (int i = 0; i < 20; ++i) {
    d.OnSecond(Second(60.0));
  }
  DipSecondStats p = Second(30.0);
  p.paused_frames = p.frames;
  CHECK(d.OnSecond(p).cause == DipCause::kPaused);
  CHECK(d.OnSecond(p).cause == DipCause::kPaused);
  const DipStep close = d.OnSecond(Second(60.0));
  CHECK(close.kind == DipStep::Kind::kClose);
  CHECK(close.summary.cause == DipCause::kPaused);
}