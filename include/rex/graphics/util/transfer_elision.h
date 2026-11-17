/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l108 ownership-transfer elision before a
 *              full overwrite
 */

#pragma once

// M11 l108: the full-overwrite proof of a draw that triggers render-target
// ownership transfers (d3d12_transfer_elide_full_overwrite and its verify).
// No globals, no OS or D3D12 calls; unit-tested in
// tests/unit/graphics/transfer_elision_test.cpp.
//
// A transfer copies the previous owner's data of an EDRAM range into the
// destination host render target before a draw. When that draw writes every
// sample of a region of the destination for a plane (colour of one render
// target; depth; stencil), the copied data of that plane in that region is
// never read: the transfer of the region can be left out for that plane and
// only the rest of the range is copied (the region is passed as the cutout of
// Transfer::GetRectangles, the mechanism resolve clears already use).
// Ownership bookkeeping is unchanged: the destination becomes the owner as
// before.
//
// The proof (ProveFullOverwrite), all of it required, anything unproven keeps
// the transfer:
// - one rectangle: a rectangle list of exactly 3 auto-indexed vertices, not
//   tessellated, no memexport;
// - every sample of the region passes every per-sample test and is not
//   discarded: no pixel-shader kill, no alpha test, no alpha to coverage, depth
//   test off or ALWAYS, stencil test off or ALWAYS (both faces); MSAA 1x / 4x
//   or native 2x (2x emulated with a 4x sample mask is refused);
// - the plane is written in full: colour all 4 bits of the normalized mask
//   (which marks components the format lacks as written) with blending
//   ONE / ZERO / ADD for colour and alpha; depth with z test on and z write
//   on; stencil with test on, the pass operation REPLACE or ZERO and write
//   mask 0xFF (both faces when two-sided);
// - the geometry: the vertex shader is interpreted on the CPU (the Xenia
//   ShaderInterpreter that the draw extent estimator uses) for the 3
//   vertices; every position is finite with an equal positive W, not killed;
//   with clipping on there are no user clip planes and every host NDC Z is
//   inside [kZMargin, 1 - kZMargin]; the positions are mapped exactly as the
//   host does it (draw_util::GetHostViewportInfo: ndc_scale / ndc_offset and
//   the host viewport, Direct3D Y down) and must be three distinct corners of
//   an axis-aligned rectangle (tolerance kCornerToleranceHostPx) whose inner
//   edges lie outside the scissor by at least -kCoverageMarginHostPx: no
//   sample of the standard 1x / 2x / 4x patterns is closer than 1/8 host
//   pixel to a pixel edge, so a margin of 1/16 absorbs the CPU / GPU
//   rounding and the rasterizer snapping (1/256);
// - the scissor (guest pixels of the render targets, draw_util::GetScissor)
//   is not empty and the host viewport contains it (the implicit viewport
//   scissor of the host).
// The proven region is then the scissor rectangle, for every plane in the
// result. The host scissor of the draw is the same rectangle times the draw
// resolution scale, so a single rectangle covering it writes each of its
// samples exactly once: an occlusion query around the draw must count
// ElideExpectedSamples (the verify).

#include <algorithm>
#include <array>
#include <cmath>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace rex::graphics {

enum class ElideRefusal : uint8_t {
  kNone,
  kNotRectangle,     // not a rectangle list of 3 auto-indexed vertices, or tessellated
  kMemexport,        // a shader exports to memory
  kMsaa,             // 2x emulated with 4x, or an unknown sample count
  kScissor,          // empty scissor, or the host viewport does not contain it
  kVertexShader,     // not interpretable, no position, vertex kill, not finite, W <= 0 or unequal
  kClip,             // clipping on with user clip planes or a Z near the clip planes
  kCoverage,         // not an axis-aligned rectangle covering the scissor with the margin
  kKill,             // pixel shader kill
  kAlphaTest,        // alpha test not ALWAYS
  kAlphaToCoverage,  // alpha to coverage
  kDepthFunc,        // depth test on and not ALWAYS
  kStencilFunc,      // stencil test on and not ALWAYS (a face)
  kWriteMask,        // no plane written in full (colour mask, no z write, stencil op or mask)
  kBlend,            // a colour target written in full but blended
  kMemo,             // a rectangle-list draw whose render-target update the l101 memo skipped
  kCount,
};
inline constexpr size_t kElideRefusalCount = size_t(ElideRefusal::kCount);
inline constexpr std::array<std::string_view, kElideRefusalCount> kElideRefusalNames = {
    "none",         "rect",       "memexport", "msaa",       "scissor", "vs",
    "clip",         "coverage",   "kill",      "alpha_test", "a2c",     "depth_func",
    "stencil_func", "write_mask", "blend",     "memo"};

// Plane bits of a descriptor.
inline constexpr uint32_t kElidePlaneDepth = 1;
inline constexpr uint32_t kElidePlaneStencil = 2;
constexpr uint32_t ElidePlaneColor(uint32_t index) {
  return uint32_t(4) << index;
}

// Raw register values (xenos::CompareFunction, StencilOp, BlendFactor,
// BlendOp).
inline constexpr uint32_t kElideCompareAlways = 7;
inline constexpr uint32_t kElideStencilOpZero = 1;
inline constexpr uint32_t kElideStencilOpReplace = 2;
inline constexpr uint32_t kElideBlendZero = 0;
inline constexpr uint32_t kElideBlendOne = 1;
inline constexpr uint32_t kElideBlendOpAdd = 0;

inline constexpr float kElideCoverageMarginHostPx = 1.0f / 16.0f;
inline constexpr float kElideCornerToleranceHostPx = 1.0f / 256.0f;
inline constexpr float kElideZMargin = 1.0e-5f;
inline constexpr float kElideWRelativeTolerance = 1.0e-6f;

struct ElideVertex {
  bool position = false;  // all four components exported
  bool killed = false;    // vertex kill export set
  float x = 0.0f;
  float y = 0.0f;
  float z = 0.0f;
  float w = 0.0f;
};

struct ElideBlend {
  uint32_t color_src = kElideBlendOne;
  uint32_t color_dest = kElideBlendZero;
  uint32_t color_op = kElideBlendOpAdd;
  uint32_t alpha_src = kElideBlendOne;
  uint32_t alpha_dest = kElideBlendZero;
  uint32_t alpha_op = kElideBlendOpAdd;
};

struct ElideDrawState {
  // Primitive.
  bool rectangle_list = false;
  bool auto_index = false;
  uint32_t vertex_count = 0;
  bool tessellated = false;
  bool memexport = false;
  bool vs_interpretable = false;
  std::array<ElideVertex, 3> vertices{};
  // PA_CL_VTE_CNTL.
  bool xy_divided = false;        // vtx_xy_fmt
  bool z_divided = false;         // vtx_z_fmt
  bool w_not_reciprocal = false;  // vtx_w0_fmt
  // PA_CL_CLIP_CNTL.
  bool clip_disable = false;
  uint32_t user_clip_planes = 0;
  // Host viewport (draw_util::ViewportInfo): host pixels.
  std::array<float, 3> ndc_scale{1.0f, 1.0f, 1.0f};
  std::array<float, 3> ndc_offset{0.0f, 0.0f, 0.0f};
  uint32_t viewport_x = 0;
  uint32_t viewport_y = 0;
  uint32_t viewport_width = 0;
  uint32_t viewport_height = 0;
  // Scissor in guest pixels of the render targets (draw_util::GetScissor).
  uint32_t scissor_x = 0;
  uint32_t scissor_y = 0;
  uint32_t scissor_width = 0;
  uint32_t scissor_height = 0;
  uint32_t scale_x = 1;
  uint32_t scale_y = 1;
  uint32_t msaa_log2 = 0;  // xenos::MsaaSamples
  bool msaa_2x_emulated = false;
  // Per-sample state.
  bool ps_kills = false;
  bool alpha_test = false;  // a pixel shader with alpha test not ALWAYS
  bool alpha_to_coverage = false;
  bool z_enable = false;  // normalized depth control
  bool z_write = false;
  uint32_t zfunc = kElideCompareAlways;
  bool stencil_enable = false;
  bool stencil_backface = false;
  uint32_t stencil_func = kElideCompareAlways;
  uint32_t stencil_zpass = 0;
  uint32_t stencil_func_bf = kElideCompareAlways;
  uint32_t stencil_zpass_bf = 0;
  uint32_t stencil_write_mask = 0;
  uint32_t stencil_write_mask_bf = 0;
  uint32_t color_mask = 0;  // normalized, 4 bits per render target
  std::array<ElideBlend, 4> blend{};
};

// Rectangle in guest pixels of the render targets (as Transfer::Rectangle).
struct ElideRect {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

struct ElideDescriptor {
  uint32_t planes = 0;  // kElidePlane* bits; 0 = nothing proven
  ElideRefusal refusal = ElideRefusal::kNone;
  ElideRect rect;
  uint64_t samples = 0;  // host samples of rect (the verify expectation)
};

constexpr bool ElideBlendWrites(const ElideBlend& b) {
  return b.color_src == kElideBlendOne && b.color_dest == kElideBlendZero &&
         b.color_op == kElideBlendOpAdd && b.alpha_src == kElideBlendOne &&
         b.alpha_dest == kElideBlendZero && b.alpha_op == kElideBlendOpAdd;
}
constexpr bool ElideStencilOpOverwrites(uint32_t op) {
  return op == kElideStencilOpZero || op == kElideStencilOpReplace;
}

// The planes the state writes in full (no geometry), and the refusal when
// none.
inline uint32_t ElideWrittenPlanes(const ElideDrawState& s, ElideRefusal* refusal_out) {
  uint32_t planes = 0;
  ElideRefusal refusal = ElideRefusal::kWriteMask;
  if (s.z_enable && s.z_write) {
    planes |= kElidePlaneDepth;
  }
  if (s.stencil_enable && ElideStencilOpOverwrites(s.stencil_zpass) &&
      (s.stencil_write_mask & 0xFF) == 0xFF &&
      (!s.stencil_backface || (ElideStencilOpOverwrites(s.stencil_zpass_bf) &&
                               (s.stencil_write_mask_bf & 0xFF) == 0xFF))) {
    planes |= kElidePlaneStencil;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    const uint32_t nibble = (s.color_mask >> (4 * i)) & 0xF;
    if (nibble != 0xF) {
      continue;
    }
    if (!ElideBlendWrites(s.blend[i])) {
      refusal = ElideRefusal::kBlend;
      continue;
    }
    planes |= ElidePlaneColor(i);
  }
  if (refusal_out) {
    *refusal_out = planes ? ElideRefusal::kNone : refusal;
  }
  return planes;
}

inline ElideDescriptor ProveFullOverwrite(const ElideDrawState& s) {
  ElideDescriptor d;
  auto refuse = [&d](ElideRefusal r) {
    d.planes = 0;
    d.refusal = r;
    return d;
  };
  if (!s.rectangle_list || !s.auto_index || s.vertex_count != 3 || s.tessellated) {
    return refuse(ElideRefusal::kNotRectangle);
  }
  if (s.memexport) {
    return refuse(ElideRefusal::kMemexport);
  }
  if (s.msaa_2x_emulated || s.msaa_log2 > 2) {
    return refuse(ElideRefusal::kMsaa);
  }
  if (s.ps_kills) {
    return refuse(ElideRefusal::kKill);
  }
  if (s.alpha_test) {
    return refuse(ElideRefusal::kAlphaTest);
  }
  if (s.alpha_to_coverage) {
    return refuse(ElideRefusal::kAlphaToCoverage);
  }
  if (s.z_enable && s.zfunc != kElideCompareAlways) {
    return refuse(ElideRefusal::kDepthFunc);
  }
  if (s.stencil_enable && (s.stencil_func != kElideCompareAlways ||
                           (s.stencil_backface && s.stencil_func_bf != kElideCompareAlways))) {
    return refuse(ElideRefusal::kStencilFunc);
  }
  ElideRefusal plane_refusal;
  const uint32_t planes = ElideWrittenPlanes(s, &plane_refusal);
  if (!planes) {
    return refuse(plane_refusal);
  }
  if (!s.scissor_width || !s.scissor_height || !s.scale_x || !s.scale_y) {
    return refuse(ElideRefusal::kScissor);
  }
  // Scissor in host pixels (integers).
  const uint64_t sc_left = uint64_t(s.scissor_x) * s.scale_x;
  const uint64_t sc_top = uint64_t(s.scissor_y) * s.scale_y;
  const uint64_t sc_right = uint64_t(s.scissor_x + s.scissor_width) * s.scale_x;
  const uint64_t sc_bottom = uint64_t(s.scissor_y + s.scissor_height) * s.scale_y;
  if (uint64_t(s.viewport_x) > sc_left || uint64_t(s.viewport_y) > sc_top ||
      uint64_t(s.viewport_x) + s.viewport_width < sc_right ||
      uint64_t(s.viewport_y) + s.viewport_height < sc_bottom) {
    return refuse(ElideRefusal::kScissor);
  }
  if (!s.clip_disable && s.user_clip_planes) {
    return refuse(ElideRefusal::kClip);
  }
  if (!s.vs_interpretable) {
    return refuse(ElideRefusal::kVertexShader);
  }
  // Host screen positions (Direct3D: x right, y down).
  float hx[3];
  float hy[3];
  float w_first = 0.0f;
  for (uint32_t i = 0; i < 3; ++i) {
    const ElideVertex& v = s.vertices[i];
    if (!v.position || v.killed) {
      return refuse(ElideRefusal::kVertexShader);
    }
    // The translated vertex shader: W = 1 / w unless vtx_w0_fmt; XY (and Z)
    // are in clip space unless pre-divided.
    const float w = s.w_not_reciprocal ? v.w : 1.0f / v.w;
    if (!std::isfinite(w) || !(w > 0.0f)) {
      return refuse(ElideRefusal::kVertexShader);
    }
    if (i == 0) {
      w_first = w;
    } else if (std::abs(w - w_first) > kElideWRelativeTolerance * w_first) {
      return refuse(ElideRefusal::kVertexShader);
    }
    const float ndc_x = s.xy_divided ? v.x : v.x / w;
    const float ndc_y = s.xy_divided ? v.y : v.y / w;
    const float host_ndc_x = ndc_x * s.ndc_scale[0] + s.ndc_offset[0];
    const float host_ndc_y = ndc_y * s.ndc_scale[1] + s.ndc_offset[1];
    hx[i] = float(s.viewport_x) + (host_ndc_x + 1.0f) * 0.5f * float(s.viewport_width);
    hy[i] = float(s.viewport_y) + (1.0f - host_ndc_y) * 0.5f * float(s.viewport_height);
    if (!std::isfinite(hx[i]) || !std::isfinite(hy[i])) {
      return refuse(ElideRefusal::kVertexShader);
    }
    if (!s.clip_disable) {
      const float ndc_z = s.z_divided ? v.z : v.z / w;
      const float host_z = ndc_z * s.ndc_scale[2] + s.ndc_offset[2];
      if (!(host_z >= kElideZMargin && host_z <= 1.0f - kElideZMargin)) {
        return refuse(ElideRefusal::kClip);
      }
    }
  }
  const float min_x = std::min({hx[0], hx[1], hx[2]});
  const float max_x = std::max({hx[0], hx[1], hx[2]});
  const float min_y = std::min({hy[0], hy[1], hy[2]});
  const float max_y = std::max({hy[0], hy[1], hy[2]});
  if (max_x - min_x < 1.0f || max_y - min_y < 1.0f) {
    return refuse(ElideRefusal::kCoverage);
  }
  // Three distinct corners; the inner edges bound the rectangle the host
  // draws (the fourth vertex mirrors one across the longest edge).
  float left = min_x;
  float right = max_x;
  float top = min_y;
  float bottom = max_y;
  uint32_t corners = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    const bool near_left = hx[i] - min_x <= kElideCornerToleranceHostPx;
    const bool near_right = max_x - hx[i] <= kElideCornerToleranceHostPx;
    const bool near_top = hy[i] - min_y <= kElideCornerToleranceHostPx;
    const bool near_bottom = max_y - hy[i] <= kElideCornerToleranceHostPx;
    if (near_left == near_right || near_top == near_bottom) {
      return refuse(ElideRefusal::kCoverage);
    }
    if (near_left) {
      left = std::max(left, hx[i]);
    } else {
      right = std::min(right, hx[i]);
    }
    if (near_top) {
      top = std::max(top, hy[i]);
    } else {
      bottom = std::min(bottom, hy[i]);
    }
    const uint32_t corner = uint32_t(1) << ((near_right ? 1 : 0) | (near_bottom ? 2 : 0));
    if (corners & corner) {
      return refuse(ElideRefusal::kCoverage);
    }
    corners |= corner;
  }
  if (left > float(sc_left) + kElideCoverageMarginHostPx ||
      top > float(sc_top) + kElideCoverageMarginHostPx ||
      right < float(sc_right) - kElideCoverageMarginHostPx ||
      bottom < float(sc_bottom) - kElideCoverageMarginHostPx) {
    return refuse(ElideRefusal::kCoverage);
  }
  d.planes = planes;
  d.refusal = ElideRefusal::kNone;
  d.rect.x = s.scissor_x;
  d.rect.y = s.scissor_y;
  d.rect.width = s.scissor_width;
  d.rect.height = s.scissor_height;
  d.samples = (sc_right - sc_left) * (sc_bottom - sc_top) * (uint64_t(1) << s.msaa_log2);
  return d;
}

// Which parts of the transfers into one destination a descriptor covers:
// main = the colour copy, or the depth copy (on adapters with a pixel-shader
// stencil reference the depth copy also writes stencil, so both planes are
// needed); stencil = the stencil clear and per-bit passes (adapters without
// it).
struct ElideCuts {
  bool main = false;
  bool stencil = false;
};
constexpr ElideCuts ElideCutsForDest(uint32_t planes, bool dest_is_depth, uint32_t color_index,
                                     bool stencil_reference_output) {
  ElideCuts c;
  if (!dest_is_depth) {
    c.main = ((planes >> 2 >> color_index) & 1) != 0;
    return c;
  }
  const bool depth = (planes & kElidePlaneDepth) != 0;
  const bool stencil = (planes & kElidePlaneStencil) != 0;
  if (stencil_reference_output) {
    c.main = depth && stencil;
  } else {
    c.main = depth;
    c.stencil = stencil;
  }
  return c;
}

struct ElideCounters {
  uint64_t draws = 0;   // rectangle-list draws with transfers that were evaluated
  uint64_t proven = 0;  // of those, with at least one plane proven
  std::array<uint64_t, kElideRefusalCount> refusals{};
  uint64_t proven_depth = 0;  // proven draws by plane
  uint64_t proven_stencil = 0;
  uint64_t proven_color = 0;
  uint64_t xfers = 0;        // transfers into destinations of evaluated draws
  uint64_t xfers_cut = 0;    // with at least one part cut (or that would be)
  uint64_t xfers_whole = 0;  // with nothing left
  uint64_t samples = 0;      // destination host samples of the transfers considered
  uint64_t cut_color = 0;    // host samples cut (or that would be), by plane
  uint64_t cut_depth = 0;
  uint64_t cut_stencil = 0;
  uint64_t stencil_passes = 0;  // per-bit stencil passes left out (or that would be)
  uint64_t restored = 0;        // elided transfers performed late (the draw was not issued)
  uint64_t checks = 0;          // verify: occlusion counts compared
  uint64_t ok = 0;
  uint64_t bad = 0;
  uint64_t lost = 0;  // not measured (guest occlusion query active, ring full)
};

inline void ElideCountDescriptor(ElideCounters& c, const ElideDescriptor& d) {
  ++c.draws;
  if (!d.planes) {
    ++c.refusals[size_t(d.refusal)];
    return;
  }
  ++c.proven;
  c.proven_depth += (d.planes & kElidePlaneDepth) ? 1 : 0;
  c.proven_stencil += (d.planes & kElidePlaneStencil) ? 1 : 0;
  c.proven_color += (d.planes >> 2) ? 1 : 0;
}

// MCLA_XFER_ELIDE v=1, one per perf-split window after MCLA_XFER, while the
// elision or its verify is on.
inline std::string FormatElideLine(std::string_view reason, uint64_t seq, uint64_t frames, bool on,
                                   bool verify, const ElideCounters& c) {
  std::string refusals;
  for (size_t i = 1; i < kElideRefusalCount; ++i) {
    refusals += fmt::format("{}{}:{}", i > 1 ? "," : "", kElideRefusalNames[i], c.refusals[i]);
  }
  return fmt::format(
      "MCLA_XFER_ELIDE v=1 reason={} seq={} frames={} on={} verify={} draws={} proven={} "
      "planes=depth:{},stencil:{},color:{} refuse={} xfers={} cut={} whole={} samples={} "
      "cut_samples=color:{},depth:{},stencil:{} st_passes={} restored={} "
      "check=n:{},ok:{},bad:{},lost:{}",
      reason, seq, frames, on ? 1 : 0, verify ? 1 : 0, c.draws, c.proven, c.proven_depth,
      c.proven_stencil, c.proven_color, refusals, c.xfers, c.xfers_cut, c.xfers_whole, c.samples,
      c.cut_color, c.cut_depth, c.cut_stencil, c.stencil_passes, c.restored, c.checks, c.ok, c.bad,
      c.lost);
}

}  // namespace rex::graphics
