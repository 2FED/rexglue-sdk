/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l110 draw extent bounded by the interpreted
 *              rectangle of a rectangle-list draw
 */

#pragma once

// M11 l110 (d3d12_draw_extent_from_rect and its verify): the EDRAM rows a
// clip-disabled rectangle-list draw can touch, from its CPU-interpreted
// vertices. No globals, no OS or D3D12 calls; unit-tested in
// tests/unit/graphics/draw_extent_rect_test.cpp.
//
// RenderTargetCache::Update takes ownership of the EDRAM range from the
// render-target base to the estimated height of the draw
// (DrawExtentEstimator::EstimateMaxY: the scissor, the viewport with clipping
// on, the CPU vertex extent only with execute_unclipped_draw_vs_on_cpu and,
// unless execute_unclipped_draw_vs_on_cpu_with_scissor, only for a scissor of
// at least 8192 x 8192). A clip-disabled clear with a scissor 8192 rows high
// but a narrower width therefore claims, and transfers, every row the
// previous owner had. A rectangle-list draw cannot write a sample below its
// rectangle: with the bottom edge B (host pixels, after the 1/256 snapping,
// upper end of the CPU / GPU rounding range of ElideSnapEdge) every covered
// sample lies in a host pixel row r < B (the bottom edge is exclusive under the
// top-left rule, and every sample of a pixel row lies inside it), so the host
// rows [0, ceil(B)) and the guest rows [0, ceil(ceil(B) / scale_y)) bound
// every write. The rounding to whole host pixels is independent of the sample
// positions. Only the bottom matters: ownership ranges are contiguous tiles
// from the render-target base, whole rows of the pitch.
//
// Geometry conditions (the same vertex mapping as ProveFullOverwrite in
// transfer_elision.h, which the l108 / l109 verify audited): a rectangle list
// of exactly 3 auto-indexed vertices, not tessellated; clipping disabled (the
// l101 RT Update memo never skips such a draw, and with clipping on the
// viewport already bounds the extent); the vertex shader interpretable (no
// texture fetch); every position exported, not killed, W finite, positive and
// equal; finite host positions; three distinct corners of an axis-aligned
// rectangle (the host's fourth vertex then lies inside their bounding box).
// Nothing about the pixel stage matters: kill, tests and blending only remove
// writes, pixel-shader depth does not move coverage.

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/graphics/util/transfer_elision.h>

namespace rex::graphics {

enum class ExtentRefusal : uint8_t {
  kNone,
  kRect,     // not a rectangle list of 3 auto-indexed vertices, or tessellated
  kClip,     // clipping on (the viewport bounds the extent; the memo may skip)
  kTfetch,   // the vertex shader is not interpretable (texture fetch)
  kVs,       // no position, vertex kill, W not finite / not positive / unequal, not finite
  kCorners,  // not three distinct corners of an axis-aligned rectangle
  kNoGain,   // the bound is not below the extent of the scissor / render target
  kCount,
};
inline constexpr size_t kExtentRefusalCount = size_t(ExtentRefusal::kCount);
inline constexpr std::array<std::string_view, kExtentRefusalCount> kExtentRefusalNames = {
    "none", "rect", "clip", "tfetch", "vs", "corners", "nogain"};

struct ExtentBound {
  ExtentRefusal refusal = ExtentRefusal::kRect;
  // Rectangle edges as computed on the CPU (host pixels; diagnostics).
  float top = 0.0f;
  float bottom = 0.0f;
  // The largest possible snapped bottom edge (1/256 host pixel).
  int64_t bottom_hi = 0;
  // Host pixel rows [0, host_rows) can hold a written sample; guest pixel
  // rows [0, guest_rows) of the render targets (at least 1).
  uint32_t host_rows = 0;
  uint32_t guest_rows = 0;
};

// Rows from a snapped bottom edge (1/256 host pixel) and the resolution scale.
inline void ExtentRowsFromBottom(int64_t bottom_hi, uint32_t scale_y, uint32_t& host_rows_out,
                                 uint32_t& guest_rows_out) {
  const int64_t limit = int64_t(1) << 24;
  const int64_t host_rows = std::clamp<int64_t>(ElideCeilDiv(bottom_hi, kElideSubpixels), 0, limit);
  const int64_t guest_rows =
      std::max<int64_t>(1, ElideCeilDiv(host_rows, std::max<int64_t>(1, scale_y)));
  host_rows_out = uint32_t(host_rows);
  guest_rows_out = uint32_t(guest_rows);
}

inline ExtentBound ComputeRectExtent(const ElideDrawState& s) {
  ExtentBound b;
  auto refuse = [&b](ExtentRefusal r) {
    b.refusal = r;
    return b;
  };
  if (!s.rectangle_list || !s.auto_index || s.vertex_count != 3 || s.tessellated) {
    return refuse(ExtentRefusal::kRect);
  }
  if (!s.clip_disable) {
    return refuse(ExtentRefusal::kClip);
  }
  if (!s.vs_interpretable) {
    return refuse(ExtentRefusal::kTfetch);
  }
  // Host screen positions exactly as ProveFullOverwrite maps them.
  float hx[3];
  float hy[3];
  float w_first = 0.0f;
  for (uint32_t i = 0; i < 3; ++i) {
    const ElideVertex& v = s.vertices[i];
    if (!v.position || v.killed) {
      return refuse(ExtentRefusal::kVs);
    }
    const float w = s.w_not_reciprocal ? v.w : 1.0f / v.w;
    if (!std::isfinite(w) || !(w > 0.0f)) {
      return refuse(ExtentRefusal::kVs);
    }
    if (i == 0) {
      w_first = w;
    } else if (std::abs(w - w_first) > kElideWRelativeTolerance * w_first) {
      return refuse(ExtentRefusal::kVs);
    }
    const float ndc_x = s.xy_divided ? v.x : v.x / w;
    const float ndc_y = s.xy_divided ? v.y : v.y / w;
    const float host_ndc_x = ndc_x * s.ndc_scale[0] + s.ndc_offset[0];
    const float host_ndc_y = ndc_y * s.ndc_scale[1] + s.ndc_offset[1];
    hx[i] = float(s.viewport_x) + (host_ndc_x + 1.0f) * 0.5f * float(s.viewport_width);
    hy[i] = float(s.viewport_y) + (1.0f - host_ndc_y) * 0.5f * float(s.viewport_height);
    if (!std::isfinite(hx[i]) || !std::isfinite(hy[i])) {
      return refuse(ExtentRefusal::kVs);
    }
  }
  const float min_x = std::min({hx[0], hx[1], hx[2]});
  const float max_x = std::max({hx[0], hx[1], hx[2]});
  const float min_y = std::min({hy[0], hy[1], hy[2]});
  const float max_y = std::max({hy[0], hy[1], hy[2]});
  uint32_t corners = 0;
  int64_t bottom_hi = INT64_MIN;
  for (uint32_t i = 0; i < 3; ++i) {
    const bool near_left = hx[i] - min_x <= kElideCornerToleranceHostPx;
    const bool near_right = max_x - hx[i] <= kElideCornerToleranceHostPx;
    const bool near_top = hy[i] - min_y <= kElideCornerToleranceHostPx;
    const bool near_bottom = max_y - hy[i] <= kElideCornerToleranceHostPx;
    if (near_left == near_right || near_top == near_bottom) {
      return refuse(ExtentRefusal::kCorners);
    }
    const uint32_t corner = uint32_t(1) << ((near_right ? 1 : 0) | (near_bottom ? 2 : 0));
    if (corners & corner) {
      return refuse(ExtentRefusal::kCorners);
    }
    corners |= corner;
    // Every vertex, not only the bottom ones: the bounding box (conservative
    // within the corner tolerance).
    bottom_hi = std::max(bottom_hi, ElideSnapEdge(hy[i]).hi);
  }
  b.refusal = ExtentRefusal::kNone;
  b.top = min_y;
  b.bottom = max_y;
  b.bottom_hi = bottom_hi;
  ExtentRowsFromBottom(bottom_hi, s.scale_y, b.host_rows, b.guest_rows);
  return b;
}

// ---------------------------------------------------------------------------
// Ownership-range arithmetic (as RenderTargetCache::Update / ChangeOwnership).
// ---------------------------------------------------------------------------

inline constexpr uint32_t kExtentEdramTiles = 2048;       // xenos::kEdramTileCount
inline constexpr uint32_t kExtentTileHeightSamples = 16;  // xenos::kEdramTileHeightSamples

// Tiles (at 32bpp) from the base that a height in guest pixels claims: rows
// of 80x16-sample tiles of the pitch (2x and 4x MSAA have 2 sample rows per
// pixel).
constexpr uint32_t ExtentLengthTilesAt32bpp(uint32_t height_pixels, uint32_t msaa_log2,
                                            uint32_t pitch_tiles_at_32bpp) {
  return ((height_pixels << uint32_t(msaa_log2 >= 1)) + (kExtentTileHeightSamples - 1)) /
         kExtentTileHeightSamples * pitch_tiles_at_32bpp;
}

// The part of a transfer [start, end) (absolute EDRAM tiles, not crossing the
// end of the EDRAM) that lies at or beyond `length` tiles of the range
// starting at `base` (the range wraps around the end of the EDRAM): the tiles
// a shorter ownership change would not transfer; start is the first such tile
// (absolute). MCLA-R l123: tile_count is the runtime EDRAM tile count
// (RenderTargetCache::edram_tile_count(), a power of two: 2048 standard,
// 4096 extended); the default keeps the l110 value.
struct ExtentBeyond {
  uint32_t start = 0;
  uint32_t tiles = 0;
};
constexpr ExtentBeyond ExtentTilesBeyond(uint32_t start, uint32_t end, uint32_t base,
                                         uint32_t length,
                                         uint32_t tile_count = kExtentEdramTiles) {
  ExtentBeyond r;
  if (end <= start) {
    return r;
  }
  const uint32_t rel_start =
      (start + tile_count - (base & (tile_count - 1))) & (tile_count - 1);
  const uint32_t rel_end = rel_start + (end - start);
  const uint32_t from = std::max(rel_start, length);
  if (rel_end <= from) {
    return r;
  }
  r.start = start + (from - rel_start);
  r.tiles = rel_end - from;
  return r;
}

// ---------------------------------------------------------------------------
// Counters and the MCLA_XFER_EXTENT v=1 line.
// ---------------------------------------------------------------------------

struct ExtentCounters {
  uint64_t considered = 0;  // rectangle-list draws evaluated (host render targets)
  uint64_t bounded = 0;     // the bound is below the old extent
  std::array<uint64_t, kExtentRefusalCount> refusals{};
  uint64_t rows_before = 0;    // guest rows of the old extent (bounded draws)
  uint64_t rows_after = 0;     // guest rows of the bounded extent
  uint64_t xfers = 0;          // transfers into the render targets of bounded draws
  uint64_t xfers_shrunk = 0;   // shortened by the bound (verify: would be)
  uint64_t xfers_dropped = 0;  // left out entirely (verify: would be)
  uint64_t samples = 0;        // host samples of those transfers
  uint64_t saved_color = 0;    // host samples (verify: would be) saved per plane
  uint64_t saved_depth = 0;
  uint64_t saved_stencil = 0;  // area of the per-bit stencil passes
  uint64_t stencil_passes_dropped = 0;
  uint64_t checks = 0;
  uint64_t ok = 0;
  uint64_t bad = 0;
  uint64_t lost = 0;
};

inline std::string FormatExtentLine(std::string_view reason, uint64_t seq, uint64_t frames, bool on,
                                    bool verify, const ExtentCounters& c) {
  std::string line = fmt::format(
      "MCLA_XFER_EXTENT v=1 reason={} seq={} frames={} on={} verify={} considered={} bounded={} "
      "refuse=",
      reason, seq, frames, on ? 1 : 0, verify ? 1 : 0, c.considered, c.bounded);
  for (size_t i = 1; i < kExtentRefusalCount; ++i) {
    line += fmt::format("{}{}:{}", i > 1 ? "," : "", kExtentRefusalNames[i], c.refusals[i]);
  }
  line += fmt::format(
      " rows=before:{},after:{} xfers={} shrunk={} dropped={} samples={} "
      "saved=color:{},depth:{},stencil:{} st_passes_dropped={} check=n:{},ok:{},bad:{},lost:{}",
      c.rows_before, c.rows_after, c.xfers, c.xfers_shrunk, c.xfers_dropped, c.samples,
      c.saved_color, c.saved_depth, c.saved_stencil, c.stencil_passes_dropped, c.checks, c.ok,
      c.bad, c.lost);
  return line;
}

}  // namespace rex::graphics
