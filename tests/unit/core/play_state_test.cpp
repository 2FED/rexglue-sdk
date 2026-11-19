// l116 (M11 KI-087 / KI-086): play state, thin frames, repeat presents and
// the black-frame probe (play_state.h).

#include <catch2/catch_test_macros.hpp>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

#include <rex/perf/play_state.h>

using rex::perf::BlackFrameDetector;
using rex::perf::FormatPlaySkipCounts;
using rex::perf::FormatThinFrameLine;
using rex::perf::FormatThinMinuteLine;
using rex::perf::kPlayBaselineMin;
using rex::perf::kPlaySettleFrames;
using rex::perf::LumaSample;
using rex::perf::PlayBaselineMedian;
using rex::perf::PlayFrameFilter;
using rex::perf::PlayFrameInputs;
using rex::perf::PlayFrameResult;
using rex::perf::PlaySkip;
using rex::perf::PlayState;
using rex::perf::PlayStateFrom;
using rex::perf::SampleLuma;
using rex::perf::SwapSource;
using rex::perf::SwapWriteTracker;
using rex::perf::ThinFrameDetector;
using rex::perf::ThinInputs;

namespace {

PlayFrameInputs Frame(PlayState state, uint64_t interval_us = 15000, uint64_t gpu_us = 13000) {
  PlayFrameInputs in;
  in.state = state;
  in.have_interval = true;
  in.interval_us = interval_us;
  in.have_gpu = true;
  in.gpu_us = gpu_us;
  return in;
}

// A 32-bit-per-texel surface of `texels` texels, every texel = `texel`.
std::vector<uint8_t> Surface(uint32_t texels, std::array<uint8_t, 4> texel) {
  std::vector<uint8_t> v(size_t(texels) * 4);
  for (uint32_t i = 0; i < texels; ++i) {
    for (size_t k = 0; k < 4; ++k) {
      v[size_t(i) * 4 + k] = texel[k];
    }
  }
  return v;
}

LumaSample Sample(const std::vector<uint8_t>& v, uint64_t swap) {
  LumaSample s = SampleLuma(v.data(), uint32_t(v.size()));
  s.swap = swap;
  s.frame = swap * 2;
  s.play = true;
  return s;
}

}  // namespace

TEST_CASE("Play state: host signals and skip names", "[perf][play_state][l116]") {
  CHECK(PlayStateFrom(true, false) == PlayState::kPlay);
  CHECK(PlayStateFrom(true, true) == PlayState::kPaused);
  CHECK(PlayStateFrom(false, false) == PlayState::kUnfocused);
  CHECK(PlayStateFrom(false, true) == PlayState::kUnfocused);  // unfocused wins
  CHECK(std::string(rex::perf::PlayStateName(PlayState::kPlay)) == "play");
  CHECK(std::string(rex::perf::PlayStateName(PlayState::kPaused)) == "paused");
  CHECK(std::string(rex::perf::PlayStateName(PlayState::kUnfocused)) == "unfocused");
  CHECK(std::string(rex::perf::PlaySkipName(PlaySkip::kNone)) == "none");
  CHECK(std::string(rex::perf::PlaySkipName(PlaySkip::kOutlier)) == "outlier");
  CHECK(rex::perf::PlaySkipIndex(PlaySkip::kUnfocused) == 0);
  CHECK(rex::perf::PlaySkipIndex(PlaySkip::kPaused) == 1);
  CHECK(rex::perf::PlaySkipIndex(PlaySkip::kOutlier) == 2);
  CHECK(rex::perf::PlaySkipIndex(PlaySkip::kNone) == rex::perf::kPlaySkipReasons);
  CHECK(FormatPlaySkipCounts({7, 8, 9}) == "unfocused:7,paused:8,outlier:9");
}

TEST_CASE("Play state: baseline median", "[perf][play_state][l116]") {
  PlayBaselineMedian m;
  for (uint32_t i = 1; i < kPlayBaselineMin; ++i) {
    m.Push(i);
    REQUIRE_FALSE(m.ready());
    REQUIRE(m.median() == 0);
  }
  m.Push(kPlayBaselineMin);  // 1..64: the upper middle is 33
  CHECK(m.ready());
  CHECK(m.median() == 33);
  // The cached value moves only at a refresh (every 32 pushes).
  for (int i = 0; i < 31; ++i) {
    m.Push(1000);
  }
  CHECK(m.median() == 33);
  m.Push(1000);  // refresh: 64 + 32 values, 32 of them 1000: the middle is 49
  CHECK(m.median() == 49);
  for (int i = 0; i < 300; ++i) {
    m.Push(1000);
  }
  CHECK(m.median() == 1000);
  CHECK(m.count() == rex::perf::kPlayBaselineWindow);
}

TEST_CASE("Play state: filter table (pause, unfocus, settle, outliers)",
          "[perf][play_state][l116]") {
  PlayFrameFilter f;
  // No baseline yet: a long frame is not an outlier.
  PlayFrameResult r = f.Classify(Frame(PlayState::kPlay, 500000, 400000));
  CHECK(r.skip == PlaySkip::kNone);
  CHECK(r.since_play_frames == 1);
  for (int i = 0; i < 200; ++i) {
    r = f.Classify(Frame(PlayState::kPlay));
    REQUIRE(r.skip == PlaySkip::kNone);
  }
  CHECK(f.interval_median_us() == 15000);
  CHECK(f.gpu_median_us() == 13000);
  // Interval above 3 x median: outlier; at 3 x: not.
  CHECK(f.Classify(Frame(PlayState::kPlay, 45001)).skip == PlaySkip::kOutlier);
  CHECK(f.Classify(Frame(PlayState::kPlay, 45000)).skip == PlaySkip::kNone);
  // GPU above 3 x its median with a normal interval: outlier (both flags kept).
  r = f.Classify(Frame(PlayState::kPlay, 15000, 41000));
  CHECK(r.skip == PlaySkip::kOutlier);
  CHECK(r.outlier_gpu);
  CHECK_FALSE(r.outlier_interval);
  // The game pauses: every frame is skipped as paused, the baselines keep the play level.
  for (int i = 0; i < 1000; ++i) {
    r = f.Classify(Frame(PlayState::kPaused, 33333, 41000));
    REQUIRE(r.skip == PlaySkip::kPaused);
    REQUIRE(r.state == PlayState::kPaused);
  }
  CHECK(f.interval_median_us() == 15000);
  CHECK(f.gpu_median_us() == 13000);
  // The window loses the focus (and the pause holds): unfocused wins.
  r = f.Classify(Frame(PlayStateFrom(false, true)));
  CHECK(r.skip == PlaySkip::kUnfocused);
  // Back to play: kPlaySettleFrames frames are still skipped as unfocused.
  for (uint32_t i = 1; i <= kPlaySettleFrames; ++i) {
    r = f.Classify(Frame(PlayState::kPlay, i == 1 ? 105000 : 15000));
    REQUIRE(r.skip == PlaySkip::kUnfocused);
    REQUIRE(r.settling);
    REQUIRE(r.since_play_frames == i);
  }
  r = f.Classify(Frame(PlayState::kPlay));
  CHECK(r.skip == PlaySkip::kNone);
  CHECK_FALSE(r.settling);
  CHECK(r.since_play_frames == kPlaySettleFrames + 1);
  // A pause alone settles as paused.
  f.Classify(Frame(PlayState::kPaused));
  r = f.Classify(Frame(PlayState::kPlay));
  CHECK(r.skip == PlaySkip::kPaused);
  CHECK(f.settle_left() == kPlaySettleFrames - 1);
  // A lasting new level is learnt: 2x frames become the baseline.
  PlayFrameFilter g;
  for (int i = 0; i < 300; ++i) {
    g.Classify(Frame(PlayState::kPlay));
  }
  uint32_t outliers = 0;
  for (int i = 0; i < 300; ++i) {
    outliers += g.Classify(Frame(PlayState::kPlay, 50000, 13000)).skip == PlaySkip::kOutlier;
  }
  CHECK(outliers > 0);
  CHECK(outliers < 160);
  CHECK(g.interval_median_us() == 50000);
  CHECK(g.Classify(Frame(PlayState::kPlay, 50000, 13000)).skip == PlaySkip::kNone);
  // Without interval / GPU: never an outlier.
  PlayFrameInputs none;
  CHECK(g.Classify(none).skip == PlaySkip::kNone);
}

TEST_CASE("Play state: thin frames", "[perf][play_state][l116]") {
  ThinFrameDetector d;
  ThinInputs in;
  in.have_gpu = true;
  in.gpu_us = 13000;
  in.draws = 4000;
  in.interval_us = 15000;
  for (int i = 0; i < 100; ++i) {
    REQUIRE_FALSE(d.OnFrame(in).thin);
  }
  // A race-start fade frame: 0.1 ms of GPU work at 700 draws.
  in.gpu_us = 100;
  in.draws = 700;
  in.frame = 5;
  in.since_play_frames = 3;
  in.settling = true;
  rex::perf::ThinStep s = d.OnFrame(in);
  CHECK(s.thin);
  CHECK(s.by_gpu);
  CHECK(s.by_draws);  // 700 < 25 % of 4000
  CHECK(s.log);
  CHECK(s.base_draws == 4000);
  CHECK(FormatThinFrameLine(s, in, d.seq()) ==
        "MCLA_THIN v=1 kind=frame frame=5 by=both draws=700 base_draws=4000 gpu_ms=0.10 "
        "frame_ms=15.0 since_play_frames=3 settling=1 ui_cap=0 fade=na seq=1");
  // Draws only (1000 = 25 %: not thin; 999: thin).
  in.gpu_us = 13000;
  in.settling = false;
  in.draws = 1000;
  CHECK_FALSE(d.OnFrame(in).thin);
  in.draws = 999;
  s = d.OnFrame(in);
  CHECK(s.thin);
  CHECK(s.by_draws);
  CHECK_FALSE(s.by_gpu);
  // GPU only; the GPU time unknown never counts.
  in.draws = 4000;
  in.gpu_us = 999;
  CHECK(d.OnFrame(in).by_gpu);
  in.have_gpu = false;
  CHECK_FALSE(d.OnFrame(in).thin);
  // Not in play: never thin.
  in.have_gpu = true;
  in.gpu_us = 0;
  in.state = PlayState::kPaused;
  CHECK_FALSE(d.OnFrame(in).thin);
  in.state = PlayState::kUnfocused;
  CHECK_FALSE(d.OnFrame(in).thin);
  // l117: a GPU time of exactly 0 in play is missing timing: not thin, counted.
  in.state = PlayState::kPlay;
  {
    const rex::perf::ThinStep zero = d.OnFrame(in);
    CHECK_FALSE(zero.thin);
    CHECK_FALSE(zero.by_gpu);
    in.gpu_us = 1;
    CHECK(d.OnFrame(in).by_gpu);  // 1 us is real timing
    in.gpu_us = 0;
    in.draws = 999;
    const rex::perf::ThinStep zero_draws = d.OnFrame(in);
    CHECK(zero_draws.thin);  // thin by draws still counts
    CHECK(zero_draws.by_draws);
    CHECK_FALSE(zero_draws.by_gpu);
    in.draws = 4000;
  }
  // The line budget: 20 per minute, the rest counted.
  in.gpu_us = 100;
  in.ui_cap = true;
  uint32_t logged = 0;
  for (int i = 0; i < 50; ++i) {
    logged += d.OnFrame(in).log ? 1 : 0;
  }
  CHECK(logged == rex::perf::kThinLinesPerMinute - 5);
  const rex::perf::ThinMinute m = d.TakeMinute();
  CHECK(m.thin == 55);
  CHECK(m.logged == 20);
  CHECK(m.suppressed == 35);
  CHECK(m.by_gpu == 53);
  CHECK(m.by_draws == 3);
  CHECK(m.settling == 1);
  CHECK(m.ui_cap == 50);
  CHECK(m.gpu_zero == 2);
  CHECK(d.TakeMinute().thin == 0);
  CHECK(d.OnFrame(in).log);  // a new minute
}

TEST_CASE("Play state: repeat presents", "[perf][play_state][l116]") {
  SwapWriteTracker t;
  // The guest resolves the frame to 0x1E000000 (+2 MB) and swaps it.
  t.OnWrite(0x00100000, 0x1000);
  t.OnWrite(0xBE000000, 0x200000);  // a virtual-view address: masked to physical
  SwapWriteTracker::Range range;
  CHECK(t.OnSwap(0x1E000000, &range) == SwapSource::kWritten);
  CHECK(range.address == 0x1E000000);
  CHECK(range.length == 0x200000);
  CHECK_FALSE(range.delivered);
  // Nothing written since: a repeat present.
  CHECK(t.OnSwap(0x1E000000) == SwapSource::kRepeat);
  // A write that covers the base from below.
  t.OnWrite(0x1DFFF000, 0x2000);
  t.OnDeliver(0x1DFFF000, 0x2000);
  CHECK(t.OnSwap(0x1E000000, &range) == SwapSource::kWritten);
  CHECK(range.delivered);
  // The byte after the range is not inside it; zero lengths are ignored.
  t.OnWrite(0x1E000000, 0x1000);
  t.OnWrite(0x1E001000, 0);
  CHECK(t.OnSwap(0x1E001000) == SwapSource::kRepeat);
  // More writes than tracked: unknown unless one of the tracked ones covers it.
  for (size_t i = 0; i <= SwapWriteTracker::kMaxRanges; ++i) {
    t.OnWrite(0x00200000 + uint32_t(i) * 0x1000, 0x1000);
  }
  CHECK(t.OnSwap(0x1E000000) == SwapSource::kUnknown);
  const rex::perf::SwapWriteCounters c = t.TakeCounters();
  CHECK(c.swaps == 5);
  CHECK(c.written == 2);
  CHECK(c.repeat == 2);
  CHECK(c.unknown == 1);
  CHECK(t.TakeCounters().swaps == 0);
}

TEST_CASE("Play state: luminance sample and isolated black frames", "[perf][play_state][l116]") {
  // Black with an opaque alpha byte in either lane order.
  const auto black_argb = Surface(960 * 540 / 16, {0xFF, 0, 1, 0});
  const auto black_bgra = Surface(960 * 540 / 16, {0, 1, 0, 0xFF});
  const auto lit = Surface(960 * 540 / 16, {0xFF, 90, 120, 60});
  const auto dark_red = Surface(960 * 540 / 16, {0xFF, 40, 0, 0});
  LumaSample s = SampleLuma(black_argb.data(), uint32_t(black_argb.size()));
  CHECK(s.valid);
  CHECK(s.level < 3.0);
  CHECK(rex::perf::LumaIsBlack(s));
  CHECK(rex::perf::LumaIsBlack(SampleLuma(black_bgra.data(), uint32_t(black_bgra.size()))));
  s = SampleLuma(lit.data(), uint32_t(lit.size()));
  CHECK(rex::perf::LumaIsLit(s));
  CHECK_FALSE(rex::perf::LumaIsBlack(s));
  CHECK(s.level == 120.0);  // the three smallest lanes: 60, 90, 120 -> the largest of them
  // A dark red picture is not black (its second-largest byte is 40).
  CHECK_FALSE(rex::perf::LumaIsBlack(SampleLuma(dark_red.data(), uint32_t(dark_red.size()))));
  // Too small or null: invalid.
  CHECK_FALSE(SampleLuma(nullptr, 1 << 20).valid);
  CHECK_FALSE(SampleLuma(lit.data(), 4 * 100).valid);
  // A mostly black frame with a lit 10 % strip is not black.
  auto strip = black_argb;
  for (size_t i = 0; i < strip.size() / 10; ++i) {
    strip[i] = 200;
  }
  CHECK_FALSE(rex::perf::LumaIsBlack(SampleLuma(strip.data(), uint32_t(strip.size()))));

  BlackFrameDetector d;
  LumaSample found, before;
  CHECK_FALSE(d.OnSample(Sample(lit, 1), &found, &before));
  CHECK_FALSE(d.OnSample(Sample(black_argb, 2), &found, &before));
  CHECK(d.OnSample(Sample(lit, 3), &found, &before));  // swap 2 was isolated
  CHECK(found.swap == 2);
  CHECK(before.swap == 1);
  CHECK(rex::perf::FormatBlackLine(found, before, Sample(lit, 3))
            .rfind("MCLA_BLACK v=1 frame=4 swap=2 level=", 0) == 0);
  // Two black frames in a row: not isolated (a fade).
  d.OnSample(Sample(black_argb, 4));
  CHECK_FALSE(d.OnSample(Sample(black_argb, 5)));
  CHECK_FALSE(d.OnSample(Sample(lit, 6)));
  // Neighbours too far apart (unchecked swaps between): not reported.
  d.OnSample(Sample(lit, 10));
  d.OnSample(Sample(black_argb, 15));
  CHECK_FALSE(d.OnSample(Sample(lit, 16)));
  d.OnSample(Sample(black_argb, 17));
  CHECK(d.OnSample(Sample(lit, 21)));  // gaps of 1 and 4
  d.OnUnchecked();
  CHECK(d.NoteLogged());
  const rex::perf::BlackMinute m = d.TakeMinute();
  CHECK(m.checked == 11);
  CHECK(m.unchecked == 1);
  CHECK(m.black_samples == 5);
  CHECK(m.black == 2);
  CHECK(m.logged == 1);
  for (uint32_t i = 0; i < rex::perf::kBlackLinesPerMinute; ++i) {
    REQUIRE(d.NoteLogged());
  }
  CHECK_FALSE(d.NoteLogged());
  CHECK(FormatThinMinuteLine({}, {}, {}, true) ==
        "MCLA_THIN v=1 kind=minute thin=0 logged=0 suppressed=0 by_gpu=0 by_draws=0 settling=0 "
        "ui_cap=0 swaps=0 swap_written=0 repeat_presents=0 swap_unknown=0 black_probe=1 "
        "black_checked=0 black_unchecked=0 black_samples=0 black=0 gpu_ms_lt=1 draws_pct_lt=25 "
        "lines_max=20 gpu_zero=0");
}

TEST_CASE("Play state: the host entry points", "[perf][play_state][l116]") {
  CHECK(rex_play_abi_version() == 1);
  rex_play_window_focus(0);
  rex_play_game_paused(1);
  rex::perf::HostPlayState s = rex::perf::GetHostPlayState();
  CHECK_FALSE(s.focused);
  CHECK(s.paused);
  CHECK(s.focus_reported);
  CHECK(s.paused_reported);
  rex_play_window_focus(1);
  rex_play_game_paused(0);
  s = rex::perf::GetHostPlayState();
  CHECK(s.focused);
  CHECK_FALSE(s.paused);
}
