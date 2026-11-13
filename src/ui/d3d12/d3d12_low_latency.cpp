// l95 (M11): D3D12 low-latency backends.
//
// - NVIDIA Reflex through NVAPI: the types and the interface ids come from the
//   vendored MIT NVAPI SDK headers (thirdparty/nvapi, NVIDIA/nvapi); the
//   functions are resolved from the driver's nvapi64.dll (System32 only)
//   through nvapi_QueryInterface. nvapi64.lib is not linked.
// - AMD Anti-Lag 2: the vendored MIT header thirdparty/amd_antilag2/
//   ffx_antilag2_dx12.h (GPUOpen-LibrariesAndSDKs/AntiLag2-SDK); it uses the
//   driver's amdxc64.dll, which the AMD D3D12 driver has loaded into the
//   process (otherwise it is taken from System32 only).
// See thirdparty/nvapi/README-MCLA.md and thirdparty/amd_antilag2/README-MCLA.md.

#include <rex/ui/low_latency.h>

#include <cstring>
#include <memory>
#include <string>

#include <fmt/format.h>

#include <Windows.h>
#include <d3d12.h>
#include <dxgi1_4.h>
#include <unknwn.h>

#include <nvapi.h>

#include <ffx_antilag2_dx12.h>

namespace rex::ui::low_latency {

namespace {

// The MIT interface table (name -> id); internal linkage.
#include <nvapi_interface.h>

unsigned int NvapiId(const char* name) {
  for (const NVAPI_INTERFACE_TABLE& entry : nvapi_interface_table) {
    if (entry.func && std::strcmp(entry.func, name) == 0) {
      return entry.id;
    }
  }
  return 0;
}

HMODULE LoadDriverLibrary(const wchar_t* name, bool* already_loaded) {
  HMODULE module = GetModuleHandleW(name);
  *already_loaded = module != nullptr;
  if (!module) {
    module = LoadLibraryExW(name, nullptr, LOAD_LIBRARY_SEARCH_SYSTEM32);
  }
  return module;
}

using QueryInterfaceFn = void*(__cdecl*)(unsigned int);
using NvInitializeFn = decltype(&NvAPI_Initialize);
using NvSetSleepModeFn = decltype(&NvAPI_D3D_SetSleepMode);
using NvSleepFn = decltype(&NvAPI_D3D_Sleep);
using NvSetLatencyMarkerFn = decltype(&NvAPI_D3D_SetLatencyMarker);
using NvGetLatencyFn = decltype(&NvAPI_D3D_GetLatency);
using NvGetSleepStatusFn = decltype(&NvAPI_D3D_GetSleepStatus);

NV_LATENCY_MARKER_TYPE ToNvMarker(Marker marker) {
  switch (marker) {
    case Marker::kSimulationStart:
      return SIMULATION_START;
    case Marker::kSimulationEnd:
      return SIMULATION_END;
    case Marker::kRenderSubmitStart:
      return RENDERSUBMIT_START;
    case Marker::kRenderSubmitEnd:
      return RENDERSUBMIT_END;
    case Marker::kPresentStart:
      return PRESENT_START;
    case Marker::kPresentEnd:
      return PRESENT_END;
  }
  return SIMULATION_START;
}

class ReflexBackend final : public Backend {
 public:
  explicit ReflexBackend(IUnknown* device) : device_(device) {}

  bool Initialize(bool markers_only, bool boost, std::string* result) {
    bool loaded = false;
    HMODULE module = LoadDriverLibrary(L"nvapi64.dll", &loaded);
    if (!module) {
      *result = "nvapi_not_found";
      return false;
    }
    auto query = reinterpret_cast<QueryInterfaceFn>(
        reinterpret_cast<void*>(GetProcAddress(module, "nvapi_QueryInterface")));
    if (!query) {
      *result = "nvapi_no_query_interface";
      return false;
    }
    auto resolve = [query](const char* name) -> void* {
      const unsigned int id = NvapiId(name);
      return id ? query(id) : nullptr;
    };
    auto initialize = reinterpret_cast<NvInitializeFn>(resolve("NvAPI_Initialize"));
    set_sleep_mode_ = reinterpret_cast<NvSetSleepModeFn>(resolve("NvAPI_D3D_SetSleepMode"));
    sleep_ = reinterpret_cast<NvSleepFn>(resolve("NvAPI_D3D_Sleep"));
    set_marker_ = reinterpret_cast<NvSetLatencyMarkerFn>(resolve("NvAPI_D3D_SetLatencyMarker"));
    get_latency_ = reinterpret_cast<NvGetLatencyFn>(resolve("NvAPI_D3D_GetLatency"));
    get_sleep_status_ = reinterpret_cast<NvGetSleepStatusFn>(resolve("NvAPI_D3D_GetSleepStatus"));
    if (!initialize || !set_sleep_mode_ || !sleep_ || !set_marker_) {
      *result = "nvapi_missing_functions";
      return false;
    }
    NvAPI_Status status = initialize();
    if (status != NVAPI_OK) {
      *result = fmt::format("nvapi_initialize_{}", int(status));
      return false;
    }
    NV_SET_SLEEP_MODE_PARAMS params = {};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER;
    params.bLowLatencyMode = markers_only ? 0 : 1;
    params.bLowLatencyBoost = boost ? 1 : 0;
    params.minimumIntervalUs = 0;
    params.bUseMarkersToOptimize = 0;
    status = set_sleep_mode_(device_, &params);
    if (status != NVAPI_OK) {
      *result = fmt::format("set_sleep_mode_{}", int(status));
      return false;
    }
    std::string status_text = "sleep_status=n/a";
    if (get_sleep_status_) {
      NV_GET_SLEEP_STATUS_PARAMS sleep_status = {};
      sleep_status.version = NV_GET_SLEEP_STATUS_PARAMS_VER;
      const NvAPI_Status s = get_sleep_status_(device_, &sleep_status);
      status_text = s == NVAPI_OK
                        ? fmt::format("driver_low_latency={} fs_vrr={} cpl_vsync_on={}",
                                      int(sleep_status.bLowLatencyMode), int(sleep_status.bFsVrr),
                                      int(sleep_status.bCplVsyncOn))
                        : fmt::format("sleep_status_{}", int(s));
    }
    *result = fmt::format("ok nvapi_preloaded={} {}", int(loaded), status_text);
    active_ = true;
    return true;
  }

  BackendKind kind() const override { return BackendKind::kReflex; }
  bool supports_markers() const override { return true; }
  bool Sleep() override {
    // l97: the result feeds the strict-replacement decision.
    return active_ && sleep_(device_) == NVAPI_OK;
  }
  void SetMarker(Marker marker, uint64_t frame_id) override {
    if (!active_) {
      return;
    }
    NV_LATENCY_MARKER_PARAMS params = {};
    params.version = NV_LATENCY_MARKER_PARAMS_VER;
    params.frameID = frame_id;
    params.markerType = ToNvMarker(marker);
    set_marker_(device_, &params);
  }
  bool QueryLatency(LatencySummary& out) override {
    if (!active_ || !get_latency_) {
      return false;
    }
    // About 15 KB; once a minute.
    auto params = std::make_unique<NV_LATENCY_RESULT_PARAMS>();
    std::memset(params.get(), 0, sizeof(*params));
    params->version = NV_LATENCY_RESULT_PARAMS_VER;
    if (get_latency_(device_, params.get()) != NVAPI_OK) {
      return false;
    }
    LatencyFrame frames[64];
    for (size_t i = 0; i < 64; ++i) {
      const auto& r = params->frameReport[i];
      frames[i].frame_id = r.frameID;
      frames[i].sim_start = r.simStartTime;
      frames[i].present_end = r.presentEndTime;
      frames[i].gpu_render_end = r.gpuRenderEndTime;
      frames[i].gpu_active_render_us = r.gpuActiveRenderTimeUs;
    }
    out = SummarizeLatency(frames, 64);
    return true;
  }
  void Shutdown() override {
    if (!active_) {
      return;
    }
    NV_SET_SLEEP_MODE_PARAMS params = {};
    params.version = NV_SET_SLEEP_MODE_PARAMS_VER;
    set_sleep_mode_(device_, &params);
    active_ = false;
  }

 private:
  IUnknown* device_;
  bool active_ = false;
  NvSetSleepModeFn set_sleep_mode_ = nullptr;
  NvSleepFn sleep_ = nullptr;
  NvSetLatencyMarkerFn set_marker_ = nullptr;
  NvGetLatencyFn get_latency_ = nullptr;
  NvGetSleepStatusFn get_sleep_status_ = nullptr;
};

class AntiLag2Backend final : public Backend {
 public:
  explicit AntiLag2Backend(ID3D12Device* device) : device_(device) {}

  bool Initialize(bool markers_only, std::string* result) {
    bool loaded = false;
    if (!LoadDriverLibrary(L"amdxc64.dll", &loaded)) {
      *result = "amdxc64_not_found";
      return false;
    }
    const HRESULT hr = AMD::AntiLag2DX12::Initialize(&context_, device_);
    if (hr != S_OK) {
      *result = fmt::format("antilag2_initialize_0x{:08X}", uint32_t(hr));
      return false;
    }
    enable_ = !markers_only;
    active_ = true;
    *result = fmt::format("ok amdxc64_preloaded={}", int(loaded));
    return true;
  }

  BackendKind kind() const override { return BackendKind::kAntiLag2; }
  bool supports_markers() const override { return false; }
  bool Sleep() override {
    return active_ && SUCCEEDED(AMD::AntiLag2DX12::Update(&context_, enable_, 0));
  }
  void SetMarker(Marker, uint64_t) override {}
  bool QueryLatency(LatencySummary&) override { return false; }
  void Shutdown() override {
    if (!active_) {
      return;
    }
    AMD::AntiLag2DX12::Update(&context_, false, 0);
    AMD::AntiLag2DX12::DeInitialize(&context_);
    active_ = false;
  }

 private:
  ID3D12Device* device_;
  AMD::AntiLag2DX12::Context context_ = {};
  bool enable_ = true;
  bool active_ = false;
};

}  // namespace

std::unique_ptr<Backend> CreateD3D12LowLatencyBackend(BackendKind kind, void* native_device,
                                                      bool markers_only, bool boost,
                                                      std::string* result) {
  auto* device = static_cast<ID3D12Device*>(native_device);
  if (!device) {
    *result = "no_device";
    return nullptr;
  }
  if (kind == BackendKind::kReflex) {
    auto backend = std::make_unique<ReflexBackend>(device);
    if (!backend->Initialize(markers_only, boost, result)) {
      return nullptr;
    }
    return backend;
  }
  if (kind == BackendKind::kAntiLag2) {
    auto backend = std::make_unique<AntiLag2Backend>(device);
    if (!backend->Initialize(markers_only, result)) {
      return nullptr;
    }
    return backend;
  }
  *result = "no_backend";
  return nullptr;
}

}  // namespace rex::ui::low_latency
