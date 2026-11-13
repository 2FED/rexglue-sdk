#pragma once

// l95 (M11 KI-074 / KI-076): vendor-neutral low-latency layer (NVIDIA Reflex
// through NVAPI, AMD Anti-Lag 2), default off.
//
// Points (docs/evidence/M11-ki076-pacing-and-low-latency-design-20261111.md):
// - simulation start = the sleep point: the host calls
//   rex_low_latency_simulation_start() from its override of the game's frame
//   timer (guest main thread), before the original timer runs;
// - simulation end = VdSwap (guest render thread);
// - render submit start = the frame open in the command processor's
//   BeginSubmission, render submit end = the frame-closing EndSubmission
//   (IssueSwap);
// - present start / end around IDXGISwapChain::Present.
// Frame ids are swap ordinals: the guest side and the command processor each
// count their own swaps, and a frame's id is "swaps so far + 1" while it is
// being built, so guest frame N and command-processor frame N carry the same
// id. At most one sleep per guest swap (the driver wants exactly one per
// frame); a second simulation start before the next swap is counted and
// skipped.
//
// Under Wine / Proton neither vendor library is ever touched unless
// d3d12_low_latency_allow_wine is set. Vendor DLLs come with the driver and
// are only taken from the process (already loaded by the driver) or from
// System32 (LOAD_LIBRARY_SEARCH_SYSTEM32); none is bundled.
//
// Everything below the runtime section is pure and unit-tested
// (tests/unit/ui/low_latency_test.cpp); no test calls a vendor library.

#include <array>
#include <atomic>
#include <cstddef>
#include <cstdint>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

namespace rex::ui::low_latency {

inline constexpr uint32_t kLineVersion = 1;
inline constexpr uint32_t kVendorNvidia = 0x10DE;
inline constexpr uint32_t kVendorAmd = 0x1002;
inline constexpr uint64_t kMinuteUs = 60ull * 1000 * 1000;

enum class Mode : uint8_t { kOff, kReflex, kAntiLag2, kAuto };
enum class BackendKind : uint8_t { kNone, kReflex, kAntiLag2, kNull };

// "off" | "reflex" | "antilag2" | "auto" (also "0".."3"); nullopt otherwise.
std::optional<Mode> ParseMode(std::string_view text);
const char* ModeName(Mode mode);
const char* BackendName(BackendKind kind);

struct Selection {
  BackendKind backend = BackendKind::kNone;
  // "selected" | "off" | "wine" | "vendor" | "auto_antilag2"
  const char* reason = "off";
};
// Mode from the cvar, the adapter vendor, whether the process runs under
// Wine and whether the Wine rule is explicitly overridden.
// l97: auto = Reflex on NVIDIA; Anti-Lag 2 on AMD only with auto_antilag2
// (d3d12_low_latency_auto_antilag2, default false: untested hardware, reason
// "auto_antilag2" otherwise); none elsewhere, and none under Wine even with
// allow_wine (only an explicit reflex / antilag2 mode honours allow_wine).
Selection SelectBackend(Mode mode, uint32_t vendor_id, bool under_wine, bool allow_wine,
                        bool auto_antilag2 = false);

// ---------------------------------------------------------------------------
// l97 (M11): "low latency replaces strict". The command processor asks at
// every frame open whether the low-latency sleep is active; only then may
// d3d12_frame_lead_strict_low_latency relax the strict frame lead bound for
// that frame (rex/graphics/util/frame_lead_limit.h). Read lock-free from
// atomics the controller publishes (QueryLeadState).
struct LeadStateInputs {
  bool decided = false;  // activation ran (first frame call after the device)
  bool init_ok = false;  // a backend is active (init succeeded, not shut down)
  BackendKind backend = BackendKind::kNone;
  bool wine = false;
  bool markers_only = false;  // as of the last simulation start
  bool sleeping = false;      // sleep enabled: not markers-only, not backed off
  // Frame id (guest swaps + 1 at the time) of the last driver sleep call, 0 =
  // none yet, and whether that call succeeded.
  uint64_t last_sleep_frame = 0;
  bool last_sleep_ok = false;
  uint64_t guest_swaps = 0;  // VdSwap calls so far
};

enum class LeadActiveReason : uint8_t {
  kActive,
  kUndecided,    // no frame call yet
  kInit,         // mode off, init failed, or shut down
  kWine,         // under Wine (even with d3d12_low_latency_allow_wine)
  kBackend,      // not Reflex (and not an allowed Anti-Lag 2)
  kAntiLag2,     // Anti-Lag 2 without d3d12_frame_lead_strict_low_latency_antilag2
  kMarkersOnly,  // d3d12_low_latency_markers_only
  kNoSleep,      // no sleep call yet
  kSleepOff,     // sleep turned off for the session (three > 250 ms sleeps)
  kSleepFailed,  // the last sleep call returned an error
  kStaleSleep,   // the last sleep was neither for the current nor the previous swap
};
const char* LeadActiveReasonName(LeadActiveReason reason);

// The sleep belongs to the frame in progress (guest_swaps + 1) or to the one
// just swapped (guest_swaps).
inline bool LeadSleepFresh(uint64_t last_sleep_frame, uint64_t guest_swaps) {
  return last_sleep_frame != 0 && last_sleep_frame >= guest_swaps;
}

// Active = every condition holds; otherwise the first failing one.
LeadActiveReason EvaluateLeadActive(const LeadStateInputs& s, bool allow_antilag2);

// Published by the controller (the runtime's instance is global, so reads
// need no lock and survive shutdown).
struct LeadAtomics {
  std::atomic<uint64_t> guest_swaps{0};
  std::atomic<uint64_t> last_sleep_frame{0};
  std::atomic<bool> last_sleep_ok{false};
  std::atomic<bool> markers_only{false};
  std::atomic<bool> sleeping{false};
  // l99 (MCLA_HITCH ll_sleep_ms): microseconds slept so far (pre-sleep plus
  // the driver sleep), added after each sleep.
  std::atomic<uint64_t> sleep_us_total{0};
};

// ---------------------------------------------------------------------------
// Frame ids and the one-simulation-start-per-swap check.
enum class SimPerSwap : uint8_t { kNone, kZero, kOne, kTwoPlus };

struct FrameIdTracker {
  uint64_t guest_swaps = 0;
  uint64_t render_swaps = 0;
  uint32_t sims_since_swap = 0;
  bool render_open = false;
  bool any_sim = false;

  struct SimStart {
    uint64_t frame_id = 0;
    // false: a second simulation start before the next guest swap.
    bool first_of_frame = false;
  };
  SimStart OnSimulationStart() {
    SimStart s;
    s.frame_id = guest_swaps + 1;
    s.first_of_frame = sims_since_swap == 0;
    ++sims_since_swap;
    any_sim = true;
    return s;
  }
  // Returns the id of the swapped frame; *category: simulation starts seen in
  // that frame (kNone before the first simulation start of the session).
  uint64_t OnGuestSwap(SimPerSwap* category) {
    SimPerSwap c = SimPerSwap::kNone;
    if (any_sim) {
      c = sims_since_swap == 0   ? SimPerSwap::kZero
          : sims_since_swap == 1 ? SimPerSwap::kOne
                                 : SimPerSwap::kTwoPlus;
    }
    if (category) {
      *category = c;
    }
    sims_since_swap = 0;
    return ++guest_swaps;
  }
  // 0 when a frame is already open.
  uint64_t OnRenderSubmitStart() {
    if (render_open) {
      return 0;
    }
    render_open = true;
    return render_swaps + 1;
  }
  // 0 when no frame is open.
  uint64_t OnRenderSubmitEnd() {
    if (!render_open) {
      return 0;
    }
    render_open = false;
    return ++render_swaps;
  }
  // Guest swaps the command processor has not closed yet.
  int64_t Drift() const { return int64_t(guest_swaps) - int64_t(render_swaps); }
};

// ---------------------------------------------------------------------------
// Pre-sleep: the driver sleep (NvAPI_D3D_Sleep) may busy-wait. When the last
// sleeps averaged T, a waitable-timer pre-sleep of T - margin runs first, so
// the driver only waits the remaining margin. An overshoot (the driver had
// nothing left to wait) clears the history: the next frame sleeps in the
// driver alone and measures again.
inline constexpr size_t kGovernorHistory = 8;
inline constexpr size_t kGovernorMinSamples = 4;
inline constexpr uint64_t kOvershootDriverUs = 50;
inline constexpr uint64_t kLongSleepUs = 250 * 1000;
inline constexpr uint32_t kLongSleepBackoff = 3;

struct SleepGovernor {
  std::array<uint64_t, kGovernorHistory> totals_us{};
  size_t count = 0;
  size_t next = 0;
  uint32_t consecutive_long = 0;
  bool backed_off = false;
  uint64_t overshoots = 0;

  uint64_t AverageUs() const {
    if (!count) {
      return 0;
    }
    uint64_t sum = 0;
    for (size_t i = 0; i < count; ++i) {
      sum += totals_us[i];
    }
    return sum / count;
  }
  // margin_us 0 disables the pre-sleep; max_sleep_ms caps it.
  uint64_t NextPreSleepUs(uint32_t margin_us, uint32_t max_sleep_ms) const {
    if (!margin_us || backed_off || count < kGovernorMinSamples) {
      return 0;
    }
    const uint64_t avg = AverageUs();
    if (avg <= margin_us) {
      return 0;
    }
    const uint64_t want = avg - margin_us;
    const uint64_t cap = uint64_t(max_sleep_ms) * 1000;
    return want < cap ? want : cap;
  }
  // One completed sleep: the pre-sleep and the driver part.
  void Note(uint64_t presleep_us, uint64_t driver_us) {
    const uint64_t total = presleep_us + driver_us;
    if (presleep_us && driver_us < kOvershootDriverUs) {
      ++overshoots;
      count = 0;
      next = 0;
    } else {
      totals_us[next] = total;
      next = (next + 1) % kGovernorHistory;
      count = count < kGovernorHistory ? count + 1 : count;
    }
    if (total > kLongSleepUs) {
      if (++consecutive_long >= kLongSleepBackoff) {
        backed_off = true;
      }
    } else {
      consecutive_long = 0;
    }
  }
};

// ---------------------------------------------------------------------------
// Sleep durations: 100 us bins up to 50 ms, then overflow.
inline constexpr uint32_t kSleepBinUs = 100;
inline constexpr size_t kSleepBins = 500;

struct SleepHistogram {
  std::array<uint32_t, kSleepBins + 1> bins{};
  uint64_t count = 0;
  uint64_t max_us = 0;
  uint64_t sum_us = 0;

  void Add(uint64_t us) {
    const uint64_t bin = us / kSleepBinUs;
    ++bins[bin < kSleepBins ? size_t(bin) : kSleepBins];
    ++count;
    sum_us += us;
    max_us = us > max_us ? us : max_us;
  }
  // Upper edge of the bin holding the p-quantile (0 < p <= 1); the maximum
  // for the overflow bin; 0 without samples.
  uint64_t PercentileUs(double p) const {
    if (!count) {
      return 0;
    }
    uint64_t rank = uint64_t(p * double(count) + 0.999999);
    rank = rank < 1 ? 1 : (rank > count ? count : rank);
    uint64_t seen = 0;
    for (size_t i = 0; i < bins.size(); ++i) {
      seen += bins[i];
      if (seen >= rank) {
        return i < kSleepBins ? uint64_t(i + 1) * kSleepBinUs : max_us;
      }
    }
    return max_us;
  }
};

// ---------------------------------------------------------------------------
// Latency report (Reflex NvAPI_D3D_GetLatency), vendor-neutral copy. Times in
// microseconds; 0 = not reported.
struct LatencyFrame {
  uint64_t frame_id = 0;
  uint64_t sim_start = 0;
  uint64_t present_end = 0;
  uint64_t gpu_render_end = 0;
  uint32_t gpu_active_render_us = 0;
};
struct LatencySummary {
  uint32_t frames = 0;  // frames with a simulation start and a GPU end
  double gpu_render_ms = 0;
  double sim_to_present_ms = 0;
  double sim_to_gpu_end_ms = 0;
};
LatencySummary SummarizeLatency(const LatencyFrame* frames, size_t count);

// Estimated CPU time of the sleeping thread during the driver sleep: thread
// cycles over the TSC rate measured across the minute.
double SpinEstimateMs(uint64_t thread_cycles, uint64_t tsc_delta, uint64_t wall_delta_us);

// ---------------------------------------------------------------------------
// Minute counters. lead_hist: the command processor's frame-end lead gauge
// (frames in flight at frame end: 0, 1, 2, 3+), for comparison.
struct MinuteStats {
  uint64_t frames = 0;  // command-processor frames closed
  uint64_t sims = 0;
  uint64_t sleeps = 0;
  uint64_t sleep_skipped = 0;  // second simulation start in a frame
  uint64_t presleep_us = 0;
  uint64_t spin_cycles = 0;
  SleepHistogram sleep_hist;
  uint64_t markers = 0;
  uint64_t present_frames = 0;
  uint64_t sim_per_swap_zero = 0;
  uint64_t sim_per_swap_two_plus = 0;
  int64_t drift_min = 0;
  int64_t drift_max = 0;
  bool drift_seen = false;
  std::array<uint64_t, 4> lead_hist{};
  uint64_t start_us = 0;
  uint64_t start_tsc = 0;

  void NoteDrift(int64_t drift) {
    if (!drift_seen) {
      drift_seen = true;
      drift_min = drift_max = drift;
      return;
    }
    drift_min = drift < drift_min ? drift : drift_min;
    drift_max = drift > drift_max ? drift : drift_max;
  }
  void NoteLead(uint64_t frames_in_flight) {
    ++lead_hist[frames_in_flight >= 3 ? 3 : size_t(frames_in_flight)];
  }
  uint64_t MarkerMismatches() const { return sim_per_swap_zero + sim_per_swap_two_plus; }
};

struct MinuteContext {
  Mode mode = Mode::kOff;
  BackendKind backend = BackendKind::kNone;
  bool markers_only = false;
  bool sleeping = false;  // sleep enabled (not markers-only, not backed off)
  uint64_t overshoots = 0;
  uint64_t now_us = 0;
  uint64_t now_tsc = 0;
  std::optional<LatencySummary> latency;
};
std::string FormatMinuteLine(const MinuteStats& stats, const MinuteContext& context);

std::string FormatInitLine(Mode mode, uint32_t vendor_id, BackendKind backend,
                           std::string_view result, bool markers_only, bool boost,
                           uint32_t presleep_margin_us, uint32_t max_sleep_ms, bool under_wine);

// ---------------------------------------------------------------------------
// Backends.
enum class Marker : uint8_t {
  kSimulationStart,
  kSimulationEnd,
  kRenderSubmitStart,
  kRenderSubmitEnd,
  kPresentStart,
  kPresentEnd,
};

class Backend {
 public:
  virtual ~Backend() = default;
  virtual BackendKind kind() const = 0;
  virtual bool supports_markers() const = 0;
  // The driver sleep point (Reflex NvAPI_D3D_Sleep, Anti-Lag 2 Update).
  // l97: false when the call failed (or the backend is not active).
  virtual bool Sleep() = 0;
  virtual void SetMarker(Marker marker, uint64_t frame_id) = 0;
  virtual bool QueryLatency(LatencySummary& out) = 0;
  // Turns the feature off in the driver; called once before destruction.
  virtual void Shutdown() = 0;
};

// No driver: counts the calls (tests, and a placeholder).
class NullBackend final : public Backend {
 public:
  BackendKind kind() const override { return BackendKind::kNull; }
  bool supports_markers() const override { return true; }
  bool Sleep() override {
    ++sleeps;
    return sleep_ok;
  }
  void SetMarker(Marker marker, uint64_t frame_id) override {
    ++markers[size_t(marker)];
    last_frame_id[size_t(marker)] = frame_id;
  }
  bool QueryLatency(LatencySummary&) override { return false; }
  void Shutdown() override { shut_down = true; }

  uint64_t sleeps = 0;
  std::array<uint64_t, 6> markers{};
  std::array<uint64_t, 6> last_frame_id{};
  bool shut_down = false;
  bool sleep_ok = true;
};

// Time and the pre-sleep wait (real one in low_latency.cpp).
class TimeSource {
 public:
  virtual ~TimeSource() = default;
  virtual uint64_t NowUs() = 0;
  virtual uint64_t Tsc() = 0;
  virtual uint64_t ThreadCycles() = 0;
  virtual void WaitUs(uint64_t us) = 0;
};

struct Config {
  bool markers_only = false;
  uint32_t presleep_margin_us = 1500;
  uint32_t max_sleep_ms = 30;
};

// The per-session controller: frame ids, the sleep, markers and the minute
// line. Thread safe: one small mutex for the counters, never held across a
// backend call or a wait.
class Controller {
 public:
  // publish: where the l97 lead state goes (nullptr = the controller's own).
  Controller(std::unique_ptr<Backend> backend, Mode mode, TimeSource* time,
             LeadAtomics* publish = nullptr);
  ~Controller();

  // Guest main thread (host frame-timer hook).
  void OnSimulationStart(const Config& config);
  // Guest render thread (VdSwap).
  void OnGuestSwap();
  // Command processor thread.
  void OnRenderSubmitStart();
  // Returns a minute line when one is due (empty otherwise).
  std::string OnRenderSubmitEnd(uint64_t frames_in_flight, const Config& config);
  uint64_t CurrentRenderFrameId();
  // Presenting thread; frame 0 or a frame already presented is ignored.
  void OnPresentStart(uint64_t frame_id);
  void OnPresentEnd(uint64_t frame_id);
  // Up to 8 per session: "MCLA_LOWLAT v=1 kind=mismatch ..." lines to log.
  std::string TakeMismatchLines();
  void Shutdown();

  Backend* backend() { return backend_.get(); }
  const LeadAtomics& lead() const { return *lead_; }

 private:
  std::unique_ptr<Backend> backend_;
  Mode mode_;
  TimeSource* time_;
  std::mutex mutex_;
  FrameIdTracker tracker_;
  SleepGovernor governor_;
  MinuteStats minute_;
  uint64_t present_started_ = 0;
  uint64_t present_ended_ = 0;
  uint32_t mismatch_lines_ = 0;
  std::string pending_mismatch_;
  bool last_markers_only_ = false;
  LeadAtomics own_lead_;
  LeadAtomics* lead_;
};

// ---------------------------------------------------------------------------
// Runtime (one per process; rexruntime). All calls are cheap no-ops while the
// mode is off or before Init.

// D3D12 provider, after device creation: the native device (ID3D12Device*)
// and the adapter's PCI vendor id. The backend is chosen and initialized
// lazily at the first frame call (so cvars written at host start-up apply).
void Init(void* native_device, uint32_t adapter_vendor_id);
// Before the device is released.
void Shutdown(void* native_device);
// Overrides the cvar mode for the next activation (before the first frame).
void SetMode(Mode mode);
// True while a backend is active.
bool Active();
// l97: the state for the command processor's strict-replacement decision
// (lock-free; atomics only).
LeadStateInputs QueryLeadState();
// l99: microseconds the low-latency sleep has slept so far (0 while off;
// lock-free).
uint64_t SleepMicrosecondsTotal();

void OnSimulationStart(uint64_t frame_id = 0);
void OnGuestSwap();
void OnRenderSubmitStart();
void OnRenderSubmitEnd(uint64_t frames_in_flight);
uint64_t CurrentRenderFrameId();
void OnPresentStart(uint64_t frame_id);
void OnPresentEnd(uint64_t frame_id);

}  // namespace rex::ui::low_latency

// C entry points for hosts that resolve them at run time (GetProcAddress on
// rexruntime.dll), so a host still builds and runs against an SDK without
// them.
extern "C" {
// 1 for this layer.
uint32_t rex_low_latency_abi_version(void);
// 1 while a backend is active (or not yet decided), 0 when off.
int rex_low_latency_enabled(void);
// The simulation-start / sleep point.
void rex_low_latency_simulation_start(void);
}
