// l95 (M11): vendor-neutral low-latency layer. See rex/ui/low_latency.h.

#include <rex/ui/low_latency.h>

#include <atomic>
#include <chrono>
#include <shared_mutex>
#include <thread>

#include <fmt/format.h>

#include <rex/content_log.h>
#include <rex/cvar.h>
#include <rex/logging.h>

#if defined(_WIN32)
#include <Windows.h>
#include <intrin.h>
#endif

REXCVAR_DEFINE_STRING(d3d12_low_latency_mode, "off", "UI/D3D12",
                      "M11 l95: low-latency mode: off | reflex (NVIDIA Reflex through NVAPI) | "
                      "antilag2 (AMD Anti-Lag 2) | auto (l97: Reflex on NVIDIA; Anti-Lag 2 on "
                      "AMD only with d3d12_low_latency_auto_antilag2; off elsewhere and under "
                      "Wine). Read once at the first frame; never under Wine unless "
                      "d3d12_low_latency_allow_wine (explicit modes only)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(d3d12_low_latency_boost, false, "UI/D3D12",
                    "M11 l95: Reflex low-latency boost (keeps GPU clocks high; more power)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(d3d12_low_latency_markers_only, false, "UI/D3D12",
                    "M11 l95: latency markers and the latency report only, no sleep "
                    "(Reflex low-latency mode off, Anti-Lag 2 disabled)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_INT32(d3d12_low_latency_presleep_margin_us, 1500, "UI/D3D12",
                     "M11 l95: bounds the driver's busy wait: a waitable-timer pre-sleep of "
                     "(average of the last sleeps - this margin) runs before the driver sleep; "
                     "0 disables the pre-sleep")
    .range(0, 20000);

REXCVAR_DEFINE_INT32(d3d12_low_latency_max_sleep_ms, 30, "UI/D3D12",
                     "M11 l95: cap of the pre-sleep per frame in ms")
    .range(1, 250);

REXCVAR_DEFINE_BOOL(d3d12_low_latency_allow_wine, false, "UI/D3D12",
                    "M11 l95: allow loading the vendor low-latency libraries under Wine / Proton "
                    "(normally never)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(d3d12_low_latency_auto_antilag2, false, "UI/D3D12",
                    "M11 l97: d3d12_low_latency_mode=auto selects AMD Anti-Lag 2 on an AMD "
                    "adapter (default false: untested hardware; auto is then off on AMD)")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

namespace rex::ui::low_latency {

// --- pure helpers -----------------------------------------------------------

std::optional<Mode> ParseMode(std::string_view text) {
  if (text == "off" || text == "0") {
    return Mode::kOff;
  }
  if (text == "reflex" || text == "1") {
    return Mode::kReflex;
  }
  if (text == "antilag2" || text == "2") {
    return Mode::kAntiLag2;
  }
  if (text == "auto" || text == "3") {
    return Mode::kAuto;
  }
  return std::nullopt;
}

const char* ModeName(Mode mode) {
  switch (mode) {
    case Mode::kOff:
      return "off";
    case Mode::kReflex:
      return "reflex";
    case Mode::kAntiLag2:
      return "antilag2";
    case Mode::kAuto:
      return "auto";
  }
  return "off";
}

const char* BackendName(BackendKind kind) {
  switch (kind) {
    case BackendKind::kNone:
      return "none";
    case BackendKind::kReflex:
      return "reflex";
    case BackendKind::kAntiLag2:
      return "antilag2";
    case BackendKind::kNull:
      return "null";
  }
  return "none";
}

Selection SelectBackend(Mode mode, uint32_t vendor_id, bool under_wine, bool allow_wine,
                        bool auto_antilag2) {
  if (mode == Mode::kOff) {
    return {BackendKind::kNone, "off"};
  }
  // l97: auto is off under Wine whatever d3d12_low_latency_allow_wine says.
  if (under_wine && (!allow_wine || mode == Mode::kAuto)) {
    return {BackendKind::kNone, "wine"};
  }
  switch (mode) {
    case Mode::kReflex:
      return vendor_id == kVendorNvidia ? Selection{BackendKind::kReflex, "selected"}
                                        : Selection{BackendKind::kNone, "vendor"};
    case Mode::kAntiLag2:
      return vendor_id == kVendorAmd ? Selection{BackendKind::kAntiLag2, "selected"}
                                     : Selection{BackendKind::kNone, "vendor"};
    case Mode::kAuto:
      if (vendor_id == kVendorNvidia) {
        return {BackendKind::kReflex, "selected"};
      }
      if (vendor_id == kVendorAmd) {
        return auto_antilag2 ? Selection{BackendKind::kAntiLag2, "selected"}
                             : Selection{BackendKind::kNone, "auto_antilag2"};
      }
      return {BackendKind::kNone, "vendor"};
    case Mode::kOff:
      break;
  }
  return {BackendKind::kNone, "off"};
}

const char* LeadActiveReasonName(LeadActiveReason reason) {
  switch (reason) {
    case LeadActiveReason::kActive:
      return "active";
    case LeadActiveReason::kUndecided:
      return "undecided";
    case LeadActiveReason::kInit:
      return "init";
    case LeadActiveReason::kWine:
      return "wine";
    case LeadActiveReason::kBackend:
      return "backend";
    case LeadActiveReason::kAntiLag2:
      return "antilag2";
    case LeadActiveReason::kMarkersOnly:
      return "markers_only";
    case LeadActiveReason::kSleepOff:
      return "sleep_off";
    case LeadActiveReason::kNoSleep:
      return "no_sleep";
    case LeadActiveReason::kSleepFailed:
      return "sleep_failed";
    case LeadActiveReason::kStaleSleep:
      return "stale_sleep";
  }
  return "undecided";
}

LeadActiveReason EvaluateLeadActive(const LeadStateInputs& s, bool allow_antilag2) {
  if (!s.decided) {
    return LeadActiveReason::kUndecided;
  }
  if (!s.init_ok) {
    return LeadActiveReason::kInit;
  }
  if (s.wine) {
    return LeadActiveReason::kWine;
  }
  if (s.backend == BackendKind::kAntiLag2) {
    if (!allow_antilag2) {
      return LeadActiveReason::kAntiLag2;
    }
  } else if (s.backend != BackendKind::kReflex) {
    return LeadActiveReason::kBackend;
  }
  if (s.markers_only) {
    return LeadActiveReason::kMarkersOnly;
  }
  if (!s.last_sleep_frame) {
    return LeadActiveReason::kNoSleep;
  }
  if (!s.sleeping) {
    return LeadActiveReason::kSleepOff;
  }
  if (!s.last_sleep_ok) {
    return LeadActiveReason::kSleepFailed;
  }
  if (!LeadSleepFresh(s.last_sleep_frame, s.guest_swaps)) {
    return LeadActiveReason::kStaleSleep;
  }
  return LeadActiveReason::kActive;
}

LatencySummary SummarizeLatency(const LatencyFrame* frames, size_t count) {
  LatencySummary s;
  double gpu = 0, present = 0, gpu_end = 0;
  uint32_t present_n = 0;
  for (size_t i = 0; i < count; ++i) {
    const LatencyFrame& f = frames[i];
    if (!f.frame_id || !f.sim_start || !f.gpu_render_end || f.gpu_render_end < f.sim_start) {
      continue;
    }
    ++s.frames;
    gpu += double(f.gpu_active_render_us);
    gpu_end += double(f.gpu_render_end - f.sim_start);
    if (f.present_end >= f.sim_start && f.present_end) {
      present += double(f.present_end - f.sim_start);
      ++present_n;
    }
  }
  if (s.frames) {
    s.gpu_render_ms = gpu / s.frames / 1000.0;
    s.sim_to_gpu_end_ms = gpu_end / s.frames / 1000.0;
  }
  if (present_n) {
    s.sim_to_present_ms = present / present_n / 1000.0;
  }
  return s;
}

double SpinEstimateMs(uint64_t thread_cycles, uint64_t tsc_delta, uint64_t wall_delta_us) {
  if (!tsc_delta || !wall_delta_us) {
    return 0.0;
  }
  const double tsc_per_ms = double(tsc_delta) / (double(wall_delta_us) / 1000.0);
  return tsc_per_ms > 0 ? double(thread_cycles) / tsc_per_ms : 0.0;
}

std::string FormatMinuteLine(const MinuteStats& m, const MinuteContext& c) {
  const double wall_us = c.now_us > m.start_us ? double(c.now_us - m.start_us) : 0.0;
  const double spin_ms = SpinEstimateMs(m.spin_cycles, c.now_tsc - m.start_tsc,
                                        c.now_us > m.start_us ? c.now_us - m.start_us : 0);
  std::string latency = "lat_frames=0";
  if (c.latency) {
    latency = fmt::format(
        "lat_frames={} gpu_ms={:.2f} sim_to_present_ms={:.2f} "
        "sim_to_gpu_end_ms={:.2f}",
        c.latency->frames, c.latency->gpu_render_ms, c.latency->sim_to_present_ms,
        c.latency->sim_to_gpu_end_ms);
  }
  return fmt::format(
      "MCLA_LOWLAT v={} kind=minute mode={} backend={} markers_only={} sleeping={} frames={} "
      "fps={:.1f} sims={} sleeps={} sleep_skipped={} sleep_ms_p50={:.1f} sleep_ms_p99={:.1f} "
      "sleep_ms_max={:.1f} sleep_ms_total={:.0f} presleep_ms_total={:.0f} spin_ms_est={:.0f} "
      "overshoots={} markers={} present_frames={} marker_mismatch={} sim_per_swap0={} "
      "sim_per_swap2p={} drift_min={} drift_max={} {} lead_hist={},{},{},{}",
      kLineVersion, ModeName(c.mode), BackendName(c.backend), int(c.markers_only), int(c.sleeping),
      m.frames, wall_us > 0 ? double(m.frames) * 1e6 / wall_us : 0.0, m.sims, m.sleeps,
      m.sleep_skipped, double(m.sleep_hist.PercentileUs(0.5)) / 1000.0,
      double(m.sleep_hist.PercentileUs(0.99)) / 1000.0, double(m.sleep_hist.max_us) / 1000.0,
      double(m.sleep_hist.sum_us) / 1000.0, double(m.presleep_us) / 1000.0, spin_ms, c.overshoots,
      m.markers, m.present_frames, m.MarkerMismatches(), m.sim_per_swap_zero,
      m.sim_per_swap_two_plus, m.drift_min, m.drift_max, latency, m.lead_hist[0], m.lead_hist[1],
      m.lead_hist[2], m.lead_hist[3]);
}

std::string FormatInitLine(Mode mode, uint32_t vendor_id, BackendKind backend,
                           std::string_view result, bool markers_only, bool boost,
                           uint32_t presleep_margin_us, uint32_t max_sleep_ms, bool under_wine) {
  return fmt::format(
      "MCLA_LOWLAT v={} kind=init mode={} vendor=0x{:04X} backend={} result={} markers_only={} "
      "boost={} presleep_margin_us={} max_sleep_ms={} wine={}",
      kLineVersion, ModeName(mode), vendor_id, BackendName(backend), result, int(markers_only),
      int(boost), presleep_margin_us, max_sleep_ms, int(under_wine));
}

// --- controller -------------------------------------------------------------

Controller::Controller(std::unique_ptr<Backend> backend, Mode mode, TimeSource* time,
                       LeadAtomics* publish)
    : backend_(std::move(backend)),
      mode_(mode),
      time_(time),
      lead_(publish ? publish : &own_lead_) {
  minute_.start_us = time_->NowUs();
  minute_.start_tsc = time_->Tsc();
}

Controller::~Controller() = default;

void Controller::OnSimulationStart(const Config& config) {
  FrameIdTracker::SimStart sim;
  uint64_t presleep_us = 0;
  bool sleep = false;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    last_markers_only_ = config.markers_only;
    sim = tracker_.OnSimulationStart();
    ++minute_.sims;
    // l97: published before the sleep (the command processor reads it).
    lead_->markers_only.store(config.markers_only, std::memory_order_relaxed);
    lead_->sleeping.store(!config.markers_only && !governor_.backed_off, std::memory_order_relaxed);
    if (!sim.first_of_frame) {
      ++minute_.sleep_skipped;
      return;
    }
    sleep = !config.markers_only && !governor_.backed_off;
    if (sleep) {
      presleep_us = governor_.NextPreSleepUs(config.presleep_margin_us, config.max_sleep_ms);
    }
  }
  if (sleep) {
    if (presleep_us) {
      time_->WaitUs(presleep_us);
    }
    const uint64_t t0 = time_->NowUs();
    const uint64_t c0 = time_->ThreadCycles();
    const bool sleep_ok = backend_->Sleep();
    const uint64_t c1 = time_->ThreadCycles();
    const uint64_t t1 = time_->NowUs();
    const uint64_t driver_us = t1 > t0 ? t1 - t0 : 0;
    std::lock_guard<std::mutex> lock(mutex_);
    governor_.Note(presleep_us, driver_us);
    // l97: the sleep of this frame (the frame id last, with release, so a
    // reader that sees the id also sees its result).
    lead_->sleeping.store(!governor_.backed_off, std::memory_order_relaxed);
    lead_->last_sleep_ok.store(sleep_ok, std::memory_order_relaxed);
    lead_->last_sleep_frame.store(sim.frame_id, std::memory_order_release);
    lead_->sleep_us_total.fetch_add(presleep_us + driver_us, std::memory_order_relaxed);
    minute_.sleep_hist.Add(presleep_us + driver_us);
    minute_.presleep_us += presleep_us;
    minute_.spin_cycles += c1 > c0 ? c1 - c0 : 0;
    ++minute_.sleeps;
  }
  if (backend_->supports_markers()) {
    backend_->SetMarker(Marker::kSimulationStart, sim.frame_id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
}

void Controller::OnGuestSwap() {
  uint64_t id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    SimPerSwap category = SimPerSwap::kNone;
    id = tracker_.OnGuestSwap(&category);
    lead_->guest_swaps.store(id, std::memory_order_release);
    if (category == SimPerSwap::kZero || category == SimPerSwap::kTwoPlus) {
      if (category == SimPerSwap::kZero) {
        ++minute_.sim_per_swap_zero;
      } else {
        ++minute_.sim_per_swap_two_plus;
      }
      if (mismatch_lines_ < 8) {
        ++mismatch_lines_;
        pending_mismatch_ +=
            fmt::format("{}MCLA_LOWLAT v={} kind=mismatch guest_swap={} sims={} render_swaps={}",
                        pending_mismatch_.empty() ? "" : "\n", kLineVersion, id,
                        category == SimPerSwap::kZero ? "0" : "2+", tracker_.render_swaps);
      }
    }
    minute_.NoteDrift(tracker_.Drift());
  }
  if (backend_->supports_markers()) {
    backend_->SetMarker(Marker::kSimulationEnd, id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
}

void Controller::OnRenderSubmitStart() {
  uint64_t id;
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = tracker_.OnRenderSubmitStart();
  }
  if (id && backend_->supports_markers()) {
    backend_->SetMarker(Marker::kRenderSubmitStart, id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
}

std::string Controller::OnRenderSubmitEnd(uint64_t frames_in_flight, const Config& config) {
  uint64_t id;
  bool due = false;
  const uint64_t now_us = time_->NowUs();
  {
    std::lock_guard<std::mutex> lock(mutex_);
    id = tracker_.OnRenderSubmitEnd();
    if (id) {
      ++minute_.frames;
      minute_.NoteLead(frames_in_flight);
      minute_.NoteDrift(tracker_.Drift());
    }
    due = now_us >= minute_.start_us + kMinuteUs;
  }
  if (id && backend_->supports_markers()) {
    backend_->SetMarker(Marker::kRenderSubmitEnd, id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
  if (!due) {
    return {};
  }
  MinuteContext context;
  context.mode = mode_;
  context.backend = backend_->kind();
  context.markers_only = config.markers_only;
  LatencySummary latency;
  if (backend_->QueryLatency(latency)) {
    context.latency = latency;
  }
  std::lock_guard<std::mutex> lock(mutex_);
  context.sleeping = !config.markers_only && !governor_.backed_off;
  context.overshoots = governor_.overshoots;
  context.now_us = now_us;
  context.now_tsc = time_->Tsc();
  std::string line = FormatMinuteLine(minute_, context);
  minute_ = {};
  minute_.start_us = now_us;
  minute_.start_tsc = context.now_tsc;
  governor_.overshoots = 0;
  return line;
}

uint64_t Controller::CurrentRenderFrameId() {
  std::lock_guard<std::mutex> lock(mutex_);
  return tracker_.render_swaps;
}

void Controller::OnPresentStart(uint64_t frame_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frame_id || frame_id <= present_started_) {
      return;
    }
    present_started_ = frame_id;
    ++minute_.present_frames;
  }
  if (backend_->supports_markers()) {
    backend_->SetMarker(Marker::kPresentStart, frame_id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
}

void Controller::OnPresentEnd(uint64_t frame_id) {
  {
    std::lock_guard<std::mutex> lock(mutex_);
    if (!frame_id || frame_id != present_started_ || frame_id <= present_ended_) {
      return;
    }
    present_ended_ = frame_id;
  }
  if (backend_->supports_markers()) {
    backend_->SetMarker(Marker::kPresentEnd, frame_id);
    std::lock_guard<std::mutex> lock(mutex_);
    ++minute_.markers;
  }
}

std::string Controller::TakeMismatchLines() {
  std::lock_guard<std::mutex> lock(mutex_);
  std::string out;
  out.swap(pending_mismatch_);
  return out;
}

void Controller::Shutdown() {
  if (backend_) {
    backend_->Shutdown();
  }
}

// --- runtime ----------------------------------------------------------------

// Defined in d3d12/d3d12_low_latency.cpp (D3D12 builds); nullptr with *result
// set when the backend cannot be initialized.
std::unique_ptr<Backend> CreateD3D12LowLatencyBackend(BackendKind kind, void* native_device,
                                                      bool markers_only, bool boost,
                                                      std::string* result);
#if !defined(REXUI_HAS_D3D12_LOW_LATENCY)
std::unique_ptr<Backend> CreateD3D12LowLatencyBackend(BackendKind, void*, bool, bool,
                                                      std::string* result) {
  *result = "no_d3d12";
  return nullptr;
}
#endif

namespace {

class SystemTimeSource final : public TimeSource {
 public:
  uint64_t NowUs() override {
    return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
  }
  uint64_t Tsc() override {
#if defined(_WIN32)
    return __rdtsc();
#else
    return 0;
#endif
  }
  uint64_t ThreadCycles() override {
#if defined(_WIN32)
    ULONG64 cycles = 0;
    return QueryThreadCycleTime(GetCurrentThread(), &cycles) ? uint64_t(cycles) : 0;
#else
    return 0;
#endif
  }
  void WaitUs(uint64_t us) override {
#if defined(_WIN32)
    thread_local HANDLE timer = CreateWaitableTimerExW(
        nullptr, nullptr, CREATE_WAITABLE_TIMER_HIGH_RESOLUTION, TIMER_ALL_ACCESS);
    if (timer) {
      LARGE_INTEGER due;
      due.QuadPart = -int64_t(us * 10 > 0 ? us * 10 : 1);
      if (SetWaitableTimerEx(timer, &due, 0, nullptr, nullptr, nullptr, 0)) {
        WaitForSingleObject(timer, INFINITE);
        return;
      }
    }
    Sleep(DWORD(us / 1000));
#else
    std::this_thread::sleep_for(std::chrono::microseconds(us));
#endif
  }
};

// 0 = undecided, 1 = off, 2 = active.
std::atomic<int> g_state{0};
std::atomic<bool> g_attached{false};
std::shared_mutex g_runtime_mutex;
std::mutex g_activation_mutex;
void* g_device = nullptr;
uint32_t g_vendor = 0;
std::optional<Mode> g_mode_override;
std::unique_ptr<Controller> g_controller;
SystemTimeSource g_time;
// l97: lead state (QueryLeadState); backend kind and Wine set at activation.
LeadAtomics g_lead;
std::atomic<uint8_t> g_lead_backend{uint8_t(BackendKind::kNone)};
std::atomic<bool> g_lead_wine{false};

Config CurrentConfig() {
  Config c;
  c.markers_only = REXCVAR_GET(d3d12_low_latency_markers_only);
  c.presleep_margin_us = uint32_t(std::max(0, REXCVAR_GET(d3d12_low_latency_presleep_margin_us)));
  c.max_sleep_ms = uint32_t(std::max(1, REXCVAR_GET(d3d12_low_latency_max_sleep_ms)));
  return c;
}

void Activate() {
  std::lock_guard<std::mutex> activation(g_activation_mutex);
  if (g_state.load(std::memory_order_acquire) != 0 || !g_attached.load()) {
    return;
  }
  const std::string mode_text = REXCVAR_GET(d3d12_low_latency_mode);
  std::optional<Mode> parsed = g_mode_override ? g_mode_override : ParseMode(mode_text);
  const Mode mode = parsed.value_or(Mode::kOff);
  const bool wine = rex::content_log::RunningUnderWine();
  const bool boost = REXCVAR_GET(d3d12_low_latency_boost);
  const Config config = CurrentConfig();
  const Selection selection =
      SelectBackend(mode, g_vendor, wine, REXCVAR_GET(d3d12_low_latency_allow_wine),
                    REXCVAR_GET(d3d12_low_latency_auto_antilag2));
  std::string result = parsed ? selection.reason : "bad_mode";
  std::unique_ptr<Backend> backend;
  if (selection.backend != BackendKind::kNone) {
    std::string detail;
    backend = CreateD3D12LowLatencyBackend(selection.backend, g_device, config.markers_only, boost,
                                           &detail);
    result = detail;
  }
  if (mode != Mode::kOff || !parsed) {
    REXLOG_INFO("{}", FormatInitLine(mode, g_vendor, backend ? backend->kind() : BackendKind::kNone,
                                     result, config.markers_only, boost, config.presleep_margin_us,
                                     config.max_sleep_ms, wine));
  }
  g_lead_wine.store(wine, std::memory_order_relaxed);
  if (!backend) {
    g_state.store(1, std::memory_order_release);
    return;
  }
  g_lead_backend.store(uint8_t(backend->kind()), std::memory_order_relaxed);
  {
    std::unique_lock<std::shared_mutex> lock(g_runtime_mutex);
    g_controller = std::make_unique<Controller>(std::move(backend), mode, &g_time, &g_lead);
  }
  g_state.store(2, std::memory_order_release);
}

// Shared access to the active controller; nullptr while off or undecided.
template <typename F>
void WithController(F&& f) {
  int state = g_state.load(std::memory_order_acquire);
  if (state == 1) {
    return;
  }
  if (state == 0) {
    if (!g_attached.load(std::memory_order_acquire)) {
      return;
    }
    Activate();
    if (g_state.load(std::memory_order_acquire) != 2) {
      return;
    }
  }
  std::shared_lock<std::shared_mutex> lock(g_runtime_mutex);
  if (g_controller) {
    f(*g_controller);
  }
}

void LogMismatches(Controller& c) {
  std::string lines = c.TakeMismatchLines();
  if (!lines.empty()) {
    REXLOG_INFO("{}", lines);
  }
}

}  // namespace

void Init(void* native_device, uint32_t adapter_vendor_id) {
  std::lock_guard<std::mutex> activation(g_activation_mutex);
  if (g_attached.load() || !native_device) {
    return;
  }
  g_device = native_device;
  g_vendor = adapter_vendor_id;
  g_attached.store(true, std::memory_order_release);
}

void Shutdown(void* native_device) {
  std::lock_guard<std::mutex> activation(g_activation_mutex);
  if (!g_attached.load() || native_device != g_device) {
    return;
  }
  std::unique_ptr<Controller> controller;
  {
    std::unique_lock<std::shared_mutex> lock(g_runtime_mutex);
    controller = std::move(g_controller);
    g_state.store(1, std::memory_order_release);
  }
  if (controller) {
    controller->Shutdown();
    REXLOG_INFO("MCLA_LOWLAT v={} kind=shutdown", kLineVersion);
  }
  g_attached.store(false, std::memory_order_release);
  g_device = nullptr;
}

void SetMode(Mode mode) {
  std::lock_guard<std::mutex> activation(g_activation_mutex);
  g_mode_override = mode;
}

bool Active() {
  return g_state.load(std::memory_order_acquire) == 2;
}

LeadStateInputs QueryLeadState() {
  LeadStateInputs s;
  const int state = g_state.load(std::memory_order_acquire);
  s.decided = state != 0;
  s.init_ok = state == 2;
  if (!s.init_ok) {
    return s;
  }
  s.backend = BackendKind(g_lead_backend.load(std::memory_order_relaxed));
  s.wine = g_lead_wine.load(std::memory_order_relaxed);
  s.guest_swaps = g_lead.guest_swaps.load(std::memory_order_acquire);
  s.last_sleep_frame = g_lead.last_sleep_frame.load(std::memory_order_acquire);
  s.last_sleep_ok = g_lead.last_sleep_ok.load(std::memory_order_relaxed);
  s.markers_only = g_lead.markers_only.load(std::memory_order_relaxed);
  s.sleeping = g_lead.sleeping.load(std::memory_order_relaxed);
  return s;
}

uint64_t SleepMicrosecondsTotal() {
  return g_lead.sleep_us_total.load(std::memory_order_relaxed);
}

void OnSimulationStart(uint64_t) {
  WithController([](Controller& c) {
    c.OnSimulationStart(CurrentConfig());
    LogMismatches(c);
  });
}

void OnGuestSwap() {
  WithController([](Controller& c) { c.OnGuestSwap(); });
}

void OnRenderSubmitStart() {
  WithController([](Controller& c) { c.OnRenderSubmitStart(); });
}

void OnRenderSubmitEnd(uint64_t frames_in_flight) {
  WithController([frames_in_flight](Controller& c) {
    const std::string line = c.OnRenderSubmitEnd(frames_in_flight, CurrentConfig());
    if (!line.empty()) {
      REXLOG_INFO("{}", line);
    }
  });
}

uint64_t CurrentRenderFrameId() {
  uint64_t id = 0;
  WithController([&id](Controller& c) { id = c.CurrentRenderFrameId(); });
  return id;
}

void OnPresentStart(uint64_t frame_id) {
  if (!frame_id) {
    return;
  }
  WithController([frame_id](Controller& c) { c.OnPresentStart(frame_id); });
}

void OnPresentEnd(uint64_t frame_id) {
  if (!frame_id) {
    return;
  }
  WithController([frame_id](Controller& c) { c.OnPresentEnd(frame_id); });
}

}  // namespace rex::ui::low_latency

extern "C" uint32_t rex_low_latency_abi_version(void) {
  return 1;
}

extern "C" int rex_low_latency_enabled(void) {
  return rex::ui::low_latency::g_state.load(std::memory_order_acquire) != 1 ? 1 : 0;
}

extern "C" void rex_low_latency_simulation_start(void) {
  rex::ui::low_latency::OnSimulationStart(0);
}
