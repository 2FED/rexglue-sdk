// l95 (M11): low-latency layer pure logic and the controller with the null
// backend. No test calls a vendor library.

#include <catch2/catch_test_macros.hpp>

#include <rex/ui/low_latency.h>

#include <array>
#include <cstdint>
#include <memory>
#include <string>

namespace ll = rex::ui::low_latency;

namespace {

class FakeTime final : public ll::TimeSource {
 public:
  uint64_t NowUs() override { return now_us; }
  uint64_t Tsc() override { return now_us * 3000; }  // 3 GHz
  uint64_t ThreadCycles() override { return cycles; }
  void WaitUs(uint64_t us) override {
    waited_us += us;
    last_wait_us = us;
    now_us += us;
  }
  uint64_t now_us = 1000;
  uint64_t cycles = 0;
  uint64_t waited_us = 0;
  uint64_t last_wait_us = 0;
};

// A backend whose driver sleep takes a fixed time and spins part of it.
class TimedBackend final : public ll::Backend {
 public:
  explicit TimedBackend(FakeTime* time) : time_(time) {}
  ll::BackendKind kind() const override { return ll::BackendKind::kNull; }
  bool supports_markers() const override { return markers; }
  bool Sleep() override {
    ++sleeps;
    // The driver wakes at the same point whatever was pre-slept.
    const uint64_t wait = time_->last_wait_us;
    time_->last_wait_us = 0;
    const uint64_t driver = driver_us > wait ? driver_us - wait : 0;
    time_->now_us += driver;
    time_->cycles += driver * 3000 / 2;  // half of it spinning
    return sleep_ok;
  }
  void SetMarker(ll::Marker marker, uint64_t frame_id) override {
    ++marker_count[size_t(marker)];
    last_id[size_t(marker)] = frame_id;
  }
  bool QueryLatency(ll::LatencySummary&) override { return false; }
  void Shutdown() override { shut = true; }

  FakeTime* time_;
  bool markers = true;
  uint64_t driver_us = 0;
  uint64_t sleeps = 0;
  std::array<uint64_t, 6> marker_count{};
  std::array<uint64_t, 6> last_id{};
  bool shut = false;
  bool sleep_ok = true;
};

}  // namespace

TEST_CASE("l95 low latency mode parsing and backend selection", "[l95][low_latency]") {
  CHECK(ll::ParseMode("off") == ll::Mode::kOff);
  CHECK(ll::ParseMode("reflex") == ll::Mode::kReflex);
  CHECK(ll::ParseMode("antilag2") == ll::Mode::kAntiLag2);
  CHECK(ll::ParseMode("auto") == ll::Mode::kAuto);
  CHECK(ll::ParseMode("0") == ll::Mode::kOff);
  CHECK(ll::ParseMode("1") == ll::Mode::kReflex);
  CHECK(ll::ParseMode("2") == ll::Mode::kAntiLag2);
  CHECK(ll::ParseMode("3") == ll::Mode::kAuto);
  CHECK_FALSE(ll::ParseMode("Reflex").has_value());
  CHECK_FALSE(ll::ParseMode("").has_value());
  CHECK_FALSE(ll::ParseMode("4").has_value());
  CHECK(std::string(ll::ModeName(ll::Mode::kAntiLag2)) == "antilag2");
  CHECK(std::string(ll::BackendName(ll::BackendKind::kReflex)) == "reflex");

  using ll::BackendKind;
  using ll::Mode;
  const uint32_t nv = ll::kVendorNvidia, amd = ll::kVendorAmd, intel = 0x8086;
  // off never selects, whatever the vendor or Wine.
  for (uint32_t v : {nv, amd, intel}) {
    CHECK(ll::SelectBackend(Mode::kOff, v, false, false).backend == BackendKind::kNone);
    CHECK(std::string(ll::SelectBackend(Mode::kOff, v, true, true).reason) == "off");
  }
  CHECK(ll::SelectBackend(Mode::kReflex, nv, false, false).backend == BackendKind::kReflex);
  CHECK(ll::SelectBackend(Mode::kReflex, amd, false, false).backend == BackendKind::kNone);
  CHECK(std::string(ll::SelectBackend(Mode::kReflex, amd, false, false).reason) == "vendor");
  CHECK(ll::SelectBackend(Mode::kAntiLag2, amd, false, false).backend == BackendKind::kAntiLag2);
  CHECK(ll::SelectBackend(Mode::kAntiLag2, nv, false, false).backend == BackendKind::kNone);
  CHECK(ll::SelectBackend(Mode::kAuto, nv, false, false).backend == BackendKind::kReflex);
  // l97: auto selects Anti-Lag 2 only with auto_antilag2.
  CHECK(ll::SelectBackend(Mode::kAuto, amd, false, false).backend == BackendKind::kNone);
  CHECK(ll::SelectBackend(Mode::kAuto, amd, false, false, true).backend == BackendKind::kAntiLag2);
  CHECK(ll::SelectBackend(Mode::kAuto, intel, false, false).backend == BackendKind::kNone);
  // Wine: never, unless explicitly allowed.
  for (Mode m : {Mode::kReflex, Mode::kAntiLag2, Mode::kAuto}) {
    const ll::Selection s = ll::SelectBackend(m, m == Mode::kAntiLag2 ? amd : nv, true, false);
    CHECK(s.backend == BackendKind::kNone);
    CHECK(std::string(s.reason) == "wine");
  }
  // l97: auto stays off under Wine even with the override; explicit modes honour it.
  CHECK(ll::SelectBackend(Mode::kAuto, amd, true, true, true).backend == BackendKind::kNone);
  CHECK(ll::SelectBackend(Mode::kAntiLag2, amd, true, true).backend == BackendKind::kAntiLag2);
  CHECK(ll::SelectBackend(Mode::kReflex, nv, true, true).backend == BackendKind::kReflex);
}

TEST_CASE("l95 low latency frame ids and the sim-per-swap check", "[l95][low_latency]") {
  ll::FrameIdTracker t;
  ll::SimPerSwap c = ll::SimPerSwap::kOne;
  // Swaps before the first simulation start are not judged.
  CHECK(t.OnGuestSwap(&c) == 1);
  CHECK(c == ll::SimPerSwap::kNone);
  auto s = t.OnSimulationStart();
  CHECK(s.frame_id == 2);
  CHECK(s.first_of_frame);
  auto s2 = t.OnSimulationStart();
  CHECK(s2.frame_id == 2);
  CHECK_FALSE(s2.first_of_frame);
  CHECK(t.OnGuestSwap(&c) == 2);
  CHECK(c == ll::SimPerSwap::kTwoPlus);
  CHECK(t.OnGuestSwap(&c) == 3);
  CHECK(c == ll::SimPerSwap::kZero);
  CHECK(t.OnSimulationStart().frame_id == 4);
  CHECK(t.OnGuestSwap(&c) == 4);
  CHECK(c == ll::SimPerSwap::kOne);
  // Command processor: its own swaps; a frame's id is swaps + 1.
  CHECK(t.OnRenderSubmitEnd() == 0);  // nothing open
  CHECK(t.OnRenderSubmitStart() == 1);
  CHECK(t.OnRenderSubmitStart() == 0);  // already open
  CHECK(t.OnRenderSubmitEnd() == 1);
  CHECK(t.Drift() == 3);
  CHECK(t.OnRenderSubmitStart() == 2);
  CHECK(t.OnRenderSubmitEnd() == 2);
  CHECK(t.Drift() == 2);
}

TEST_CASE("l95 low latency pre-sleep governor", "[l95][low_latency]") {
  ll::SleepGovernor g;
  // Not before kGovernorMinSamples sleeps, never with margin 0.
  for (size_t i = 0; i < ll::kGovernorMinSamples - 1; ++i) {
    g.Note(0, 10000);
    CHECK(g.NextPreSleepUs(1500, 30) == 0);
  }
  g.Note(0, 10000);
  CHECK(g.AverageUs() == 10000);
  CHECK(g.NextPreSleepUs(1500, 30) == 8500);
  CHECK(g.NextPreSleepUs(0, 30) == 0);
  // Capped by max_sleep_ms.
  CHECK(g.NextPreSleepUs(1500, 5) == 5000);
  // Average at or below the margin: none.
  ll::SleepGovernor small;
  for (int i = 0; i < 8; ++i)
    small.Note(0, 1000);
  CHECK(small.NextPreSleepUs(1500, 30) == 0);
  // The total (pre-sleep + driver) is what is averaged.
  g.Note(8500, 1400);
  CHECK(g.NextPreSleepUs(1500, 30) > 8000);
  // Overshoot: the driver had nothing left; the history is cleared.
  g.Note(8500, 10);
  CHECK(g.overshoots == 1);
  CHECK(g.count == 0);
  CHECK(g.NextPreSleepUs(1500, 30) == 0);
  // History is a ring of kGovernorHistory.
  ll::SleepGovernor ring;
  for (int i = 0; i < 8; ++i)
    ring.Note(0, 2000);
  for (int i = 0; i < 8; ++i)
    ring.Note(0, 6000);
  CHECK(ring.AverageUs() == 6000);
  // Three consecutive sleeps over 250 ms back off for good.
  ll::SleepGovernor longs;
  longs.Note(0, 300000);
  longs.Note(0, 300000);
  longs.Note(0, 1000);
  longs.Note(0, 300000);
  longs.Note(0, 300000);
  CHECK_FALSE(longs.backed_off);
  longs.Note(0, 300000);
  CHECK(longs.backed_off);
  for (int i = 0; i < 8; ++i)
    longs.Note(0, 5000);
  CHECK(longs.NextPreSleepUs(1500, 30) == 0);
}

TEST_CASE("l95 low latency histogram, latency summary and spin estimate", "[l95][low_latency]") {
  ll::SleepHistogram h;
  CHECK(h.PercentileUs(0.5) == 0);
  for (int i = 0; i < 98; ++i)
    h.Add(1050);  // bin 10 -> 1.1 ms
  h.Add(20000);
  h.Add(70000);  // overflow
  CHECK(h.count == 100);
  CHECK(h.PercentileUs(0.5) == 1100);
  CHECK(h.PercentileUs(0.99) == 20100);
  CHECK(h.PercentileUs(1.0) == 70000);
  CHECK(h.max_us == 70000);

  ll::LatencyFrame f[4] = {};
  f[0] = {1, 1000, 21000, 16000, 9000};
  f[1] = {2, 2000, 0, 14000, 7000};      // no present end
  f[2] = {0, 3000, 30000, 25000, 9000};  // no id: skipped
  f[3] = {4, 5000, 0, 0, 0};             // no GPU end: skipped
  const ll::LatencySummary s = ll::SummarizeLatency(f, 4);
  CHECK(s.frames == 2);
  CHECK(s.gpu_render_ms == 8.0);
  CHECK(s.sim_to_gpu_end_ms == 13.5);
  CHECK(s.sim_to_present_ms == 20.0);
  CHECK(ll::SummarizeLatency(f, 0).frames == 0);

  CHECK(ll::SpinEstimateMs(3000000, 3000000000ull, 1000000) == 1.0);
  CHECK(ll::SpinEstimateMs(5, 0, 10) == 0.0);
  CHECK(ll::SpinEstimateMs(5, 10, 0) == 0.0);
}

TEST_CASE("l95 low latency null backend and line texts", "[l95][low_latency]") {
  ll::NullBackend n;
  CHECK(n.kind() == ll::BackendKind::kNull);
  CHECK(n.Sleep());
  n.SetMarker(ll::Marker::kPresentEnd, 7);
  ll::LatencySummary s;
  CHECK_FALSE(n.QueryLatency(s));
  n.Shutdown();
  CHECK(n.sleeps == 1);
  CHECK(n.markers[size_t(ll::Marker::kPresentEnd)] == 1);
  CHECK(n.last_frame_id[size_t(ll::Marker::kPresentEnd)] == 7);
  CHECK(n.shut_down);
  n.sleep_ok = false;
  CHECK_FALSE(n.Sleep());

  const std::string init = ll::FormatInitLine(ll::Mode::kReflex, 0x10DE, ll::BackendKind::kReflex,
                                              "ok", false, true, 1500, 30, false);
  CHECK(init ==
        "MCLA_LOWLAT v=1 kind=init mode=reflex vendor=0x10DE backend=reflex result=ok "
        "markers_only=0 boost=1 presleep_margin_us=1500 max_sleep_ms=30 wine=0");

  ll::MinuteStats m;
  m.start_us = 0;
  m.start_tsc = 0;
  m.frames = 3000;
  m.sims = 3000;
  m.sleeps = 2999;
  m.sleep_hist.Add(2000);
  m.NoteLead(1);
  m.NoteLead(2);
  m.NoteLead(5);
  ll::MinuteContext c;
  c.mode = ll::Mode::kReflex;
  c.backend = ll::BackendKind::kReflex;
  c.sleeping = true;
  c.now_us = 60000000;
  c.now_tsc = 60000000ull * 3000;
  const std::string line = ll::FormatMinuteLine(m, c);
  CHECK(line.rfind("MCLA_LOWLAT v=1 kind=minute mode=reflex backend=reflex markers_only=0 "
                   "sleeping=1 frames=3000 fps=50.0 sims=3000 sleeps=2999 sleep_skipped=0 "
                   "sleep_ms_p50=2.1 ",
                   0) == 0);
  CHECK(line.find(" lat_frames=0 lead_hist=0,1,1,1") != std::string::npos);
  c.latency = ll::LatencySummary{64, 8.0, 20.5, 13.25};
  CHECK(ll::FormatMinuteLine(m, c).find(
            "lat_frames=64 gpu_ms=8.00 sim_to_present_ms=20.50 sim_to_gpu_end_ms=13.25") !=
        std::string::npos);
}

TEST_CASE("l95 low latency controller with a test backend", "[l95][low_latency]") {
  FakeTime time;
  auto owned = std::make_unique<TimedBackend>(&time);
  TimedBackend* b = owned.get();
  b->driver_us = 4000;
  ll::Controller c(std::move(owned), ll::Mode::kReflex, &time);
  ll::Config config;
  config.presleep_margin_us = 1500;
  config.max_sleep_ms = 30;

  auto frame = [&](int sims) {
    for (int i = 0; i < sims; ++i) {
      c.OnSimulationStart(config);
    }
    c.OnGuestSwap();
    c.OnRenderSubmitStart();
    time.now_us += 10000;
    const std::string line = c.OnRenderSubmitEnd(1, config);
    c.OnPresentStart(c.CurrentRenderFrameId());
    c.OnPresentEnd(c.CurrentRenderFrameId());
    return line;
  };
  CHECK(frame(1).empty());
  CHECK(b->sleeps == 1);
  CHECK(b->last_id[size_t(ll::Marker::kSimulationStart)] == 1);
  CHECK(b->last_id[size_t(ll::Marker::kSimulationEnd)] == 1);
  CHECK(b->last_id[size_t(ll::Marker::kRenderSubmitStart)] == 1);
  CHECK(b->last_id[size_t(ll::Marker::kRenderSubmitEnd)] == 1);
  CHECK(b->last_id[size_t(ll::Marker::kPresentStart)] == 1);
  CHECK(b->last_id[size_t(ll::Marker::kPresentEnd)] == 1);
  // A repeated present of the same frame sets no marker.
  c.OnPresentStart(1);
  c.OnPresentEnd(1);
  CHECK(b->marker_count[size_t(ll::Marker::kPresentStart)] == 1);
  // Two simulation starts in one frame: one sleep, one marker.
  frame(2);
  CHECK(b->sleeps == 2);
  CHECK(b->marker_count[size_t(ll::Marker::kSimulationStart)] == 2);
  // A frame without a simulation start.
  frame(0);
  const std::string mismatches = c.TakeMismatchLines();
  CHECK(mismatches ==
        "MCLA_LOWLAT v=1 kind=mismatch guest_swap=2 sims=2+ render_swaps=1\n"
        "MCLA_LOWLAT v=1 kind=mismatch guest_swap=3 sims=0 render_swaps=2");
  CHECK(c.TakeMismatchLines().empty());
  // After kGovernorMinSamples sleeps the pre-sleep starts (4 ms - 1.5 ms).
  for (int i = 0; i < 2; ++i)
    frame(1);
  const uint64_t waited = time.waited_us;
  frame(1);
  CHECK(time.waited_us - waited == 2500);
  // Markers only: no sleep, markers still set.
  config.markers_only = true;
  const uint64_t sleeps = b->sleeps;
  frame(1);
  CHECK(b->sleeps == sleeps);
  config.markers_only = false;
  // The minute line arrives once a minute of frames has passed.
  std::string line;
  for (int i = 0; i < 6000 && line.empty(); ++i)
    line = frame(1);
  REQUIRE_FALSE(line.empty());
  CHECK(line.find("kind=minute mode=reflex backend=null") != std::string::npos);
  CHECK(line.find(" marker_mismatch=2 sim_per_swap0=1 sim_per_swap2p=1 ") != std::string::npos);
  CHECK(line.find(" lead_hist=0,") != std::string::npos);
  // The next minute starts empty.
  line.clear();
  for (int i = 0; i < 6000 && line.empty(); ++i)
    line = frame(1);
  CHECK(line.find(" marker_mismatch=0 ") != std::string::npos);
  c.Shutdown();
  CHECK(b->shut);

  // A backend without markers (Anti-Lag 2) still sleeps once per frame.
  FakeTime time2;
  auto owned2 = std::make_unique<TimedBackend>(&time2);
  TimedBackend* b2 = owned2.get();
  b2->markers = false;
  ll::Controller c2(std::move(owned2), ll::Mode::kAntiLag2, &time2);
  c2.OnSimulationStart(config);
  c2.OnSimulationStart(config);
  c2.OnGuestSwap();
  CHECK(b2->sleeps == 1);
  CHECK(b2->marker_count[size_t(ll::Marker::kSimulationStart)] == 0);
}

TEST_CASE("l95 low latency runtime stays off by default", "[l95][low_latency]") {
  // No device attached in the unit test process: every call is a no-op.
  ll::OnSimulationStart();
  ll::OnGuestSwap();
  ll::OnRenderSubmitStart();
  ll::OnRenderSubmitEnd(1);
  ll::OnPresentStart(1);
  ll::OnPresentEnd(1);
  CHECK_FALSE(ll::Active());
  CHECK(ll::CurrentRenderFrameId() == 0);
  CHECK(rex_low_latency_abi_version() == 1);
  rex_low_latency_simulation_start();
  CHECK_FALSE(ll::Active());
}

TEST_CASE("l97 low latency auto selection", "[l97][low_latency]") {
  using ll::BackendKind;
  using ll::Mode;
  const uint32_t nv = ll::kVendorNvidia, amd = ll::kVendorAmd, intel = 0x8086;
  // auto: Reflex on NVIDIA; Anti-Lag 2 on AMD only when allowed; none elsewhere.
  CHECK(ll::SelectBackend(Mode::kAuto, nv, false, false).backend == BackendKind::kReflex);
  CHECK(ll::SelectBackend(Mode::kAuto, nv, false, false, true).backend == BackendKind::kReflex);
  CHECK(ll::SelectBackend(Mode::kAuto, amd, false, false).backend == BackendKind::kNone);
  CHECK(std::string(ll::SelectBackend(Mode::kAuto, amd, false, false).reason) == "auto_antilag2");
  CHECK(ll::SelectBackend(Mode::kAuto, amd, false, false, true).backend == BackendKind::kAntiLag2);
  CHECK(ll::SelectBackend(Mode::kAuto, intel, false, false, true).backend == BackendKind::kNone);
  CHECK(std::string(ll::SelectBackend(Mode::kAuto, intel, false, false, true).reason) == "vendor");
  // auto under Wine: none, even with allow_wine and auto_antilag2.
  for (uint32_t v : {nv, amd}) {
    for (bool allow : {false, true}) {
      const ll::Selection s = ll::SelectBackend(Mode::kAuto, v, true, allow, true);
      CHECK(s.backend == BackendKind::kNone);
      CHECK(std::string(s.reason) == "wine");
    }
  }
  // The explicit antilag2 mode does not need auto_antilag2.
  CHECK(ll::SelectBackend(Mode::kAntiLag2, amd, false, false, false).backend ==
        BackendKind::kAntiLag2);
}

namespace {

ll::LeadStateInputs ActiveLeadInputs() {
  ll::LeadStateInputs s;
  s.decided = true;
  s.init_ok = true;
  s.backend = ll::BackendKind::kReflex;
  s.wine = false;
  s.markers_only = false;
  s.sleeping = true;
  s.last_sleep_frame = 10;
  s.last_sleep_ok = true;
  s.guest_swaps = 9;
  return s;
}

}  // namespace

TEST_CASE("l97 low latency lead state: active predicate", "[l97][low_latency]") {
  using R = ll::LeadActiveReason;
  // Every condition holds: active.
  CHECK(ll::EvaluateLeadActive(ActiveLeadInputs(), false) == R::kActive);
  CHECK(std::string(ll::LeadActiveReasonName(R::kActive)) == "active");
  // Each single failing condition gives its reason.
  struct Case {
    void (*mutate)(ll::LeadStateInputs&);
    R reason;
    const char* name;
  };
  const Case cases[] = {
      {[](ll::LeadStateInputs& s) { s.decided = false; }, R::kUndecided, "undecided"},
      {[](ll::LeadStateInputs& s) { s.init_ok = false; }, R::kInit, "init"},
      {[](ll::LeadStateInputs& s) { s.wine = true; }, R::kWine, "wine"},
      {[](ll::LeadStateInputs& s) { s.backend = ll::BackendKind::kNone; }, R::kBackend, "backend"},
      {[](ll::LeadStateInputs& s) { s.backend = ll::BackendKind::kNull; }, R::kBackend, "backend"},
      {[](ll::LeadStateInputs& s) { s.backend = ll::BackendKind::kAntiLag2; }, R::kAntiLag2,
       "antilag2"},
      {[](ll::LeadStateInputs& s) { s.markers_only = true; }, R::kMarkersOnly, "markers_only"},
      {[](ll::LeadStateInputs& s) { s.sleeping = false; }, R::kSleepOff, "sleep_off"},
      {[](ll::LeadStateInputs& s) { s.last_sleep_frame = 0; }, R::kNoSleep, "no_sleep"},
      {[](ll::LeadStateInputs& s) { s.last_sleep_ok = false; }, R::kSleepFailed, "sleep_failed"},
      {[](ll::LeadStateInputs& s) { s.guest_swaps = 11; }, R::kStaleSleep, "stale_sleep"},
  };
  for (const Case& c : cases) {
    ll::LeadStateInputs s = ActiveLeadInputs();
    c.mutate(s);
    CHECK(ll::EvaluateLeadActive(s, false) == c.reason);
    CHECK(std::string(ll::LeadActiveReasonName(c.reason)) == c.name);
  }
  // Truth table over all 2^10 combinations of the ten conditions: active
  // exactly when all hold; otherwise the first failing one in the order above.
  for (uint32_t bits = 0; bits < (1u << 10); ++bits) {
    ll::LeadStateInputs s = ActiveLeadInputs();
    const bool ok[10] = {bool(bits & 1),   bool(bits & 2),  bool(bits & 4),  bool(bits & 8),
                         bool(bits & 16),  bool(bits & 32), bool(bits & 64), bool(bits & 128),
                         bool(bits & 256), bool(bits & 512)};
    s.decided = ok[0];
    s.init_ok = ok[1];
    s.wine = !ok[2];
    s.backend = ok[3] ? ll::BackendKind::kReflex : ll::BackendKind::kNone;
    s.markers_only = !ok[4];
    s.sleeping = ok[5];
    s.last_sleep_frame = ok[6] ? 10 : 0;
    s.last_sleep_ok = ok[7];
    s.guest_swaps = ok[8] ? 10 : 11;
    const bool allow_al2 = ok[9];
    if (!ok[3] && allow_al2) {
      s.backend = ll::BackendKind::kAntiLag2;  // allowed Anti-Lag 2 counts
    }
    const R expected = !ok[0]                   ? R::kUndecided
                       : !ok[1]                 ? R::kInit
                       : !ok[2]                 ? R::kWine
                       : (!ok[3] && !allow_al2) ? R::kBackend
                       : !ok[4]                 ? R::kMarkersOnly
                       : !ok[6]                 ? R::kNoSleep
                       : !ok[5]                 ? R::kSleepOff
                       : !ok[7]                 ? R::kSleepFailed
                       : !ok[8]                 ? R::kStaleSleep
                                                : R::kActive;
    CHECK(ll::EvaluateLeadActive(s, allow_al2) == expected);
  }
  // Anti-Lag 2 counts only when allowed.
  ll::LeadStateInputs al2 = ActiveLeadInputs();
  al2.backend = ll::BackendKind::kAntiLag2;
  CHECK(ll::EvaluateLeadActive(al2, false) == R::kAntiLag2);
  CHECK(ll::EvaluateLeadActive(al2, true) == R::kActive);
  // A Reflex backend under Wine (allow_wine) never counts.
  ll::LeadStateInputs wine = ActiveLeadInputs();
  wine.wine = true;
  CHECK(ll::EvaluateLeadActive(wine, true) == R::kWine);
}

TEST_CASE("l97 low latency lead state: stale-sleep rule", "[l97][low_latency]") {
  // The sleep of the frame in progress (guest_swaps + 1) or of the frame just
  // swapped (guest_swaps) is fresh; anything older is stale; none is never fresh.
  CHECK(ll::LeadSleepFresh(1, 0));
  CHECK_FALSE(ll::LeadSleepFresh(0, 0));
  CHECK(ll::LeadSleepFresh(5, 4));
  CHECK(ll::LeadSleepFresh(5, 5));
  CHECK_FALSE(ll::LeadSleepFresh(5, 6));
  CHECK_FALSE(ll::LeadSleepFresh(5, 100));
  // The guest may already be one frame ahead of the published swap count.
  CHECK(ll::LeadSleepFresh(7, 5));
}

TEST_CASE("l97 low latency controller publishes the lead state", "[l97][low_latency]") {
  using R = ll::LeadActiveReason;
  FakeTime time;
  auto owned = std::make_unique<TimedBackend>(&time);
  TimedBackend* b = owned.get();
  b->driver_us = 4000;
  ll::LeadAtomics published;
  ll::Controller c(std::move(owned), ll::Mode::kReflex, &time, &published);
  CHECK(&c.lead() == &published);
  ll::Config config;
  auto state = [&]() {
    ll::LeadStateInputs s;
    s.decided = true;
    s.init_ok = true;
    s.backend = ll::BackendKind::kReflex;
    s.guest_swaps = published.guest_swaps.load();
    s.last_sleep_frame = published.last_sleep_frame.load();
    s.last_sleep_ok = published.last_sleep_ok.load();
    s.markers_only = published.markers_only.load();
    s.sleeping = published.sleeping.load();
    return ll::EvaluateLeadActive(s, false);
  };
  // Nothing slept yet.
  CHECK(state() == R::kNoSleep);
  c.OnSimulationStart(config);
  CHECK(published.last_sleep_frame.load() == 1);
  CHECK(published.last_sleep_ok.load());
  CHECK(state() == R::kActive);  // frame 1 in progress, 0 swaps
  c.OnGuestSwap();
  CHECK(published.guest_swaps.load() == 1);
  CHECK(state() == R::kActive);  // the sleep of the frame just swapped
  // A swap without a simulation start: the sleep is now two frames old.
  c.OnGuestSwap();
  CHECK(state() == R::kStaleSleep);
  // The next simulation start sleeps again: fresh.
  c.OnSimulationStart(config);
  CHECK(published.last_sleep_frame.load() == 3);
  CHECK(state() == R::kActive);
  // A second simulation start in the same frame does not sleep (or change it).
  c.OnSimulationStart(config);
  CHECK(published.last_sleep_frame.load() == 3);
  c.OnGuestSwap();
  // A failed driver sleep.
  b->sleep_ok = false;
  c.OnSimulationStart(config);
  CHECK(state() == R::kSleepFailed);
  b->sleep_ok = true;
  c.OnGuestSwap();
  c.OnSimulationStart(config);
  CHECK(state() == R::kActive);
  c.OnGuestSwap();
  // Markers only: published at the simulation start, no sleep.
  config.markers_only = true;
  c.OnSimulationStart(config);
  CHECK(state() == R::kMarkersOnly);
  c.OnGuestSwap();
  config.markers_only = false;
  c.OnSimulationStart(config);
  CHECK(state() == R::kActive);
  c.OnGuestSwap();
  // Three sleeps over 250 ms turn the sleep off for the session.
  b->driver_us = 300000;
  for (int i = 0; i < 3; ++i) {
    c.OnSimulationStart(config);
    c.OnGuestSwap();
  }
  CHECK_FALSE(published.sleeping.load());
  c.OnSimulationStart(config);
  CHECK(state() == R::kSleepOff);
  // The controller's own atomics when nothing is passed.
  FakeTime time2;
  ll::Controller own(std::make_unique<TimedBackend>(&time2), ll::Mode::kReflex, &time2);
  own.OnSimulationStart(config);
  CHECK(own.lead().last_sleep_frame.load() == 1);
  CHECK(published.last_sleep_frame.load() != 1);
}

TEST_CASE("l97 low latency runtime lead state stays undecided", "[l97][low_latency]") {
  // No device attached in the unit test process.
  const ll::LeadStateInputs s = ll::QueryLeadState();
  CHECK_FALSE(s.decided);
  CHECK_FALSE(s.init_ok);
  CHECK(ll::EvaluateLeadActive(s, true) == ll::LeadActiveReason::kUndecided);
}
