#pragma once

// l99 (M11, docs/evidence/M11-l99-sdk-hitch-20261113.md): MCLA_VRAM_SDK v=1,
// once per minute (CP thread): where the process's video memory goes, from the
// sizes the subsystems already track, next to the host's DXGI budget sample
// (rex::perf::GetHostVideoMemorySample; no D3D query of the SDK's own). The
// prefix is not MCLA_VRAM because the host already logs MCLA_VRAM v=1 lines
// with other fields. Pure; unit-tested in tests/unit/core/frame_hitch_test.cpp.

#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace rex::graphics {

// Bytes unless named otherwise.
struct SdkVramCensus {
  bool host_valid = false;
  uint64_t budget_mb = 0;
  uint64_t usage_mb = 0;
  uint64_t nonlocal_mb = 0;
  uint64_t host_age_ms = 0;
  // Local (default-heap) memory.
  uint64_t tex_heaps_reserved = 0;  // placed texture heaps in the allocator
  uint64_t tex_ready_heaps = 0;     // pre-created heaps not yet in the allocator
  uint64_t tex_used = 0;            // all textures (placed + committed)
  uint64_t tex_placed_used = 0;     // of them inside the placed heaps
  uint64_t rt = 0;                  // host render targets
  uint64_t edram = 0;               // the EDRAM buffer
  uint64_t scaled_resolve = 0;      // resident scaled-resolve heaps
  uint64_t shared_mem = 0;          // resident shared-memory (guest mirror) heaps or buffer
  uint64_t other_known = 0;         // scratch and resolve-downscale buffers
  // System-memory heaps (upload / readback; usually non-local).
  uint64_t readback = 0;
  uint64_t upload_pool = 0;
};

constexpr uint64_t VramMb(uint64_t bytes) {
  return (bytes + (uint64_t(1) << 19)) >> 20;
}

// Local memory the census can name: the heaps, the committed textures (all
// textures minus the placed ones), render targets, EDRAM, scaled resolve,
// shared memory and the other known buffers. Swap chain buffers and driver
// allocations are not visible to the SDK (swapchain_mb=na).
constexpr uint64_t SdkVramLocalKnownBytes(const SdkVramCensus& c) {
  const uint64_t committed = c.tex_used > c.tex_placed_used ? c.tex_used - c.tex_placed_used : 0;
  return c.tex_heaps_reserved + c.tex_ready_heaps + committed + c.rt + c.edram + c.scaled_resolve +
         c.shared_mem + c.other_known;
}

inline std::string FormatSdkVramLine(const SdkVramCensus& c, std::string_view reason) {
  const uint64_t known_mb = VramMb(SdkVramLocalKnownBytes(c));
  const uint64_t committed = c.tex_used > c.tex_placed_used ? c.tex_used - c.tex_placed_used : 0;
  std::string host = "budget_mb=na usage_mb=na over_mb=na nonlocal_mb=na host_age_s=na";
  std::string unaccounted = "na";
  if (c.host_valid) {
    host = fmt::format("budget_mb={} usage_mb={} over_mb={} nonlocal_mb={} host_age_s={:.1f}",
                       c.budget_mb, c.usage_mb, int64_t(c.usage_mb) - int64_t(c.budget_mb),
                       c.nonlocal_mb, double(c.host_age_ms) / 1000.0);
    unaccounted = fmt::format("{}", int64_t(c.usage_mb) - int64_t(known_mb));
  }
  return fmt::format(
      "MCLA_VRAM_SDK v=1 reason={} {} tex_heaps_reserved_mb={} tex_ready_heaps_mb={} "
      "tex_used_mb={} tex_committed_mb={} rt_mb={} edram_mb={} scaled_resolve_mb={} "
      "shared_mem_mb={} readback_mb={} upload_pool_mb={} swapchain_mb=na other_known_mb={} "
      "local_known_mb={} unaccounted_mb={}",
      reason, host, VramMb(c.tex_heaps_reserved), VramMb(c.tex_ready_heaps), VramMb(c.tex_used),
      VramMb(committed), VramMb(c.rt), VramMb(c.edram), VramMb(c.scaled_resolve),
      VramMb(c.shared_mem), VramMb(c.readback), VramMb(c.upload_pool), VramMb(c.other_known),
      known_mb, unaccounted);
}

}  // namespace rex::graphics
