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
// M11 l109: the coverage criterion above (the inner edges within 1/16 host
// pixel of the scissor) is replaced by the exact sample coverage of
// ElideCoverAxis: the rasterizer's 1/256 snapping (with the CPU / GPU rounding
// range), the top-left rule and the standard 1x / 2x / 4x sample positions;
// the proven region is the guest pixels of the scissor all of whose host
// samples are covered (the whole scissor, or less: partial), and the verify
// expects the covered samples of the whole host scissor. A host Z exactly on
// a clip plane is accepted where the host computes it exactly (see the clip
// check). ElideDiag reports the details of a refusal (MCLA_XFER_REFUSE,
// transfer_diagnostics.h).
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
#include <limits>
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
  uint32_t primitive_type_raw = 0;  // M11 l109 diagnostics: xenos::PrimitiveType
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
  // M11 l109: the other stencil operations (diagnostics: which planes a draw
  // writes at all).
  uint32_t stencil_fail = 0;
  uint32_t stencil_zfail = 0;
  uint32_t stencil_fail_bf = 0;
  uint32_t stencil_zfail_bf = 0;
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
  // M11 l109: the guest pixels of the render targets every host sample of
  // which the draw writes (the scissor, or less when the rectangle covers only
  // part of its edge pixels: partial).
  ElideRect rect;
  // M11 l109 (the verify expectation): the host samples the draw writes inside
  // the host scissor, under the least (samples) and the most (samples_max)
  // favourable rasterizer snapping of the edges; equal unless an edge lies
  // within the CPU / GPU rounding of a 1/256 host pixel half step.
  uint64_t samples = 0;
  uint64_t samples_max = 0;
  bool partial = false;  // rect is smaller than the scissor
  bool zplane = false;   // proven with a Z exactly on a clip plane (kept by D3D clipping)
};

// M11 l109 (MCLA_XFER_REFUSE): why a proof failed in more detail, and what
// the draw writes at all. Filled by ProveFullOverwrite when asked.
enum class ElideSub : uint8_t {
  kNone,
  kFull,           // proven, the whole scissor
  kPartial,        // proven, the fully covered guest pixels only
  kRectPrimitive,  // not a rectangle list
  kRectCount,      // not 3 vertices
  kRectIndexed,    // indexed (DMA)
  kRectTessellated,
  kVsNotInterpretable,  // ShaderInterpreter::CanInterpretShader (texture fetch)
  kVsNoPosition,
  kVsKill,
  kVsW,  // W not finite or not positive
  kVsWUnequal,
  kVsNotFinite,
  kClipUserPlanes,
  kClipNear,        // host Z below the margin, at or above 0
  kClipFar,         // host Z above 1 - margin, at or below 1
  kClipOutside,     // host Z outside [0, 1]: really clipped
  kCovDegenerate,   // narrower or lower than one host pixel
  kCovNotCorners,   // a vertex is not on a corner of an axis-aligned rectangle
  kCovDuplicate,    // two vertices on one corner
  kCovNoFullPixel,  // no guest pixel of the scissor has every sample covered
  kCount,
};
inline constexpr size_t kElideSubCount = size_t(ElideSub::kCount);
inline constexpr std::array<std::string_view, kElideSubCount> kElideSubNames = {
    "none",   "full",  "partial",  "prim",  "count",   "indexed",   "tess",
    "tfetch", "nopos", "vkill",    "w",     "wdiff",   "nonfinite", "ucp",
    "znear",  "zfar",  "zoutside", "degen", "corners", "dup",       "nopixel"};

// Planes a draw writes at all (not necessarily in full).
inline constexpr uint32_t kElideWritesColor = 1;
inline constexpr uint32_t kElideWritesDepth = 2;
inline constexpr uint32_t kElideWritesStencil = 4;

struct ElideDiag {
  ElideSub sub = ElideSub::kNone;
  uint32_t writes = 0;  // kElideWrites* bits
  // Coverage (host pixels): the rectangle's inner edges as computed on the
  // CPU, and the host scissor. valid_edges once the corners were found.
  bool valid_edges = false;
  float left = 0.0f;
  float top = 0.0f;
  float right = 0.0f;
  float bottom = 0.0f;
  int64_t sc_left = 0;
  int64_t sc_top = 0;
  int64_t sc_right = 0;
  int64_t sc_bottom = 0;
  // The l108 criterion (every inner edge within 1/16 host pixel of the
  // scissor) on the same edges.
  bool l108_ok = false;
  // Host NDC Z of the vertices (clipping on), and whether a Z exactly on a
  // clip plane would be kept if the W reciprocal (1 / w, rounded by the GPU)
  // were trusted.
  bool valid_z = false;
  float z_min = 0.0f;
  float z_max = 0.0f;
  bool zplane_needs_reciprocal = false;
  uint64_t vs_hash = 0;  // set by the caller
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

// M11 l109: what a draw writes at all (diagnostics; not necessarily in full).
inline uint32_t ElideAnyWrites(const ElideDrawState& s) {
  uint32_t w = 0;
  if (s.color_mask & 0xFFFF) {
    w |= kElideWritesColor;
  }
  if (s.z_enable && s.z_write) {
    w |= kElideWritesDepth;
  }
  if (s.stencil_enable) {
    const bool front =
        (s.stencil_write_mask & 0xFF) && (s.stencil_fail || s.stencil_zfail || s.stencil_zpass);
    const bool back = s.stencil_backface && (s.stencil_write_mask_bf & 0xFF) &&
                      (s.stencil_fail_bf || s.stencil_zfail_bf || s.stencil_zpass_bf);
    if (front || back) {
      w |= kElideWritesStencil;
    }
  }
  return w;
}

// ---------------------------------------------------------------------------
// M11 l109: exact sample coverage of an axis-aligned screen rectangle.
//
// The host draws a rectangle list as two triangles; the D3D rasterizer snaps
// the vertex positions to 1/256 host pixel and applies the top-left rule, so
// with the rectangle's snapped edges L, R (x) and T, B (y, down) a sample at
// (x, y) is covered exactly when L <= x < R and T <= y < B (the left and the
// top edges are inclusive, the right and the bottom edges exclusive; the
// shared diagonal covers every sample once). The samples sit at the D3D10+
// standard positions (draw_util::kD3D10StandardSamplePositions2x / 4x, which
// this SDK's host render-target and ROV paths already assume; 1x: the pixel
// centre) on the 1/16 grid, so with the snapped edges every comparison is
// exact in integer units of 1/256 host pixel. The snapped edge itself is
// uncertain by the CPU / GPU rounding of the position (kElideSnapToleranceHostPx
// or 4 float ulps of the coordinate, whichever is larger) and the tie rule of
// the snapping: ElideSnapEdge gives the range of the possible snapped values,
// and the proof uses its least favourable end.
// ---------------------------------------------------------------------------

inline constexpr int64_t kElideSubpixels = 256;
inline constexpr float kElideSnapToleranceHostPx = 1.0f / 1024.0f;

struct ElideSampleOffsets {
  uint32_t count = 1;
  // Offsets from the pixel centre in 1/16 pixel (D3D: y down).
  std::array<int32_t, 4> x{};
  std::array<int32_t, 4> y{};
};

constexpr ElideSampleOffsets ElideStandardSampleOffsets(uint32_t msaa_log2) {
  ElideSampleOffsets o;
  if (msaa_log2 == 1) {
    o.count = 2;
    o.x = {4, -4, 0, 0};
    o.y = {4, -4, 0, 0};
  } else if (msaa_log2 >= 2) {
    o.count = 4;
    o.x = {-2, 6, -6, 2};
    o.y = {-6, -2, 2, 6};
  }
  return o;
}

constexpr int64_t ElideFloorDiv(int64_t a, int64_t b) {
  const int64_t q = a / b;
  return (a % b != 0 && ((a < 0) != (b < 0))) ? q - 1 : q;
}
constexpr int64_t ElideCeilDiv(int64_t a, int64_t b) {
  return -ElideFloorDiv(-a, b);
}

// The possible snapped positions (1/256 host pixel) of an edge the CPU
// computed at `edge` host pixels.
struct ElideSnapRange {
  int64_t lo = 0;
  int64_t hi = 0;
};
inline ElideSnapRange ElideSnapEdge(float edge) {
  const float a = std::abs(edge);
  const double ulp = double(std::nextafter(a, std::numeric_limits<float>::infinity()) - a);
  const double t = std::max(double(kElideSnapToleranceHostPx), 4.0 * ulp);
  const double e = double(edge);
  ElideSnapRange r;
  r.lo = int64_t(std::ceil((e - t) * double(kElideSubpixels) - 0.5));
  r.hi = int64_t(std::floor((e + t) * double(kElideSubpixels) + 0.5));
  return r;
}

// Coverage along one axis: host pixel columns (or rows) [c0, c1) of the
// scissor, the snapped edges begin (inclusive) and end (exclusive), the
// sample offsets of the axis.
struct ElideAxisCoverage {
  int64_t full_begin = 0;  // host pixels with every sample covered, [full_begin, full_end)
  int64_t full_end = 0;
  std::array<int64_t, 4> covered{};  // covered pixels per sample index
};
inline ElideAxisCoverage ElideCoverAxis(int64_t begin, int64_t end, int64_t c0, int64_t c1,
                                        const std::array<int32_t, 4>& offsets, uint32_t count) {
  ElideAxisCoverage a;
  int64_t fb = c0;
  int64_t fe = c1;
  for (uint32_t i = 0; i < count; ++i) {
    // Sample position of pixel c: 256 c + 128 + 16 offset.
    const int64_t base = kElideSubpixels / 2 + 16 * int64_t(offsets[i]);
    const int64_t cmin = ElideCeilDiv(begin - base, kElideSubpixels);
    const int64_t cend = ElideCeilDiv(end - base, kElideSubpixels);
    const int64_t lo = std::max(c0, cmin);
    const int64_t hi = std::min(c1, cend);
    a.covered[i] = hi > lo ? hi - lo : 0;
    fb = std::max(fb, cmin);
    fe = std::min(fe, cend);
  }
  a.full_begin = fb;
  a.full_end = std::max(fb, fe);
  return a;
}

// Host samples inside the scissor covered under the given edges.
inline uint64_t ElideCoveredSamples(const ElideAxisCoverage& x, const ElideAxisCoverage& y,
                                    uint32_t count) {
  uint64_t n = 0;
  for (uint32_t i = 0; i < count; ++i) {
    n += uint64_t(x.covered[i]) * uint64_t(y.covered[i]);
  }
  return n;
}

inline ElideDescriptor ProveFullOverwrite(const ElideDrawState& s, ElideDiag* diag = nullptr) {
  ElideDescriptor d;
  ElideDiag local_diag;
  ElideDiag& g = diag ? *diag : local_diag;
  const uint64_t vs_hash = g.vs_hash;
  g = ElideDiag();
  g.vs_hash = vs_hash;
  g.writes = ElideAnyWrites(s);
  auto refuse = [&d, &g](ElideRefusal r, ElideSub sub = ElideSub::kNone) {
    d.planes = 0;
    d.refusal = r;
    g.sub = sub;
    return d;
  };
  if (!s.rectangle_list) {
    return refuse(ElideRefusal::kNotRectangle, ElideSub::kRectPrimitive);
  }
  if (!s.auto_index) {
    return refuse(ElideRefusal::kNotRectangle, ElideSub::kRectIndexed);
  }
  if (s.vertex_count != 3) {
    return refuse(ElideRefusal::kNotRectangle, ElideSub::kRectCount);
  }
  if (s.tessellated) {
    return refuse(ElideRefusal::kNotRectangle, ElideSub::kRectTessellated);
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
  const int64_t sc_left = int64_t(s.scissor_x) * s.scale_x;
  const int64_t sc_top = int64_t(s.scissor_y) * s.scale_y;
  const int64_t sc_right = int64_t(uint64_t(s.scissor_x) + s.scissor_width) * s.scale_x;
  const int64_t sc_bottom = int64_t(uint64_t(s.scissor_y) + s.scissor_height) * s.scale_y;
  g.sc_left = sc_left;
  g.sc_top = sc_top;
  g.sc_right = sc_right;
  g.sc_bottom = sc_bottom;
  if (int64_t(s.viewport_x) > sc_left || int64_t(s.viewport_y) > sc_top ||
      int64_t(s.viewport_x) + int64_t(s.viewport_width) < sc_right ||
      int64_t(s.viewport_y) + int64_t(s.viewport_height) < sc_bottom) {
    return refuse(ElideRefusal::kScissor);
  }
  if (!s.clip_disable && s.user_clip_planes) {
    return refuse(ElideRefusal::kClip, ElideSub::kClipUserPlanes);
  }
  if (!s.vs_interpretable) {
    return refuse(ElideRefusal::kVertexShader, ElideSub::kVsNotInterpretable);
  }
  // Host screen positions (Direct3D: x right, y down).
  float hx[3];
  float hy[3];
  float w_first = 0.0f;
  bool zplane = false;
  ElideSub clip_sub = ElideSub::kNone;
  for (uint32_t i = 0; i < 3; ++i) {
    const ElideVertex& v = s.vertices[i];
    if (!v.position) {
      return refuse(ElideRefusal::kVertexShader, ElideSub::kVsNoPosition);
    }
    if (v.killed) {
      return refuse(ElideRefusal::kVertexShader, ElideSub::kVsKill);
    }
    // The translated vertex shader: W = 1 / w unless vtx_w0_fmt; XY (and Z)
    // are in clip space unless pre-divided.
    const float w = s.w_not_reciprocal ? v.w : 1.0f / v.w;
    if (!std::isfinite(w) || !(w > 0.0f)) {
      return refuse(ElideRefusal::kVertexShader, ElideSub::kVsW);
    }
    if (i == 0) {
      w_first = w;
    } else if (std::abs(w - w_first) > kElideWRelativeTolerance * w_first) {
      return refuse(ElideRefusal::kVertexShader, ElideSub::kVsWUnequal);
    }
    const float ndc_x = s.xy_divided ? v.x : v.x / w;
    const float ndc_y = s.xy_divided ? v.y : v.y / w;
    const float host_ndc_x = ndc_x * s.ndc_scale[0] + s.ndc_offset[0];
    const float host_ndc_y = ndc_y * s.ndc_scale[1] + s.ndc_offset[1];
    hx[i] = float(s.viewport_x) + (host_ndc_x + 1.0f) * 0.5f * float(s.viewport_width);
    hy[i] = float(s.viewport_y) + (1.0f - host_ndc_y) * 0.5f * float(s.viewport_height);
    if (!std::isfinite(hx[i]) || !std::isfinite(hy[i])) {
      return refuse(ElideRefusal::kVertexShader, ElideSub::kVsNotFinite);
    }
    if (!s.clip_disable) {
      const float ndc_z = s.z_divided ? v.z : v.z / w;
      const float host_z = ndc_z * s.ndc_scale[2] + s.ndc_offset[2];
      if (!g.valid_z) {
        g.valid_z = true;
        g.z_min = host_z;
        g.z_max = host_z;
      } else {
        g.z_min = std::min(g.z_min, host_z);
        g.z_max = std::max(g.z_max, host_z);
      }
      if (!(host_z >= kElideZMargin && host_z <= 1.0f - kElideZMargin)) {
        // M11 l109: a Z exactly on a clip plane is kept by D3D clipping
        // (0 <= z <= w, inclusive) when the host computes it exactly. The
        // host vertex shader writes z' = z * ndc_scale.z + ndc_offset.z * W
        // (mad), w' = W: with ndc_offset.z == 0 and z == 0, z' is exactly 0
        // (also when Z is pre-divided: 0 * W); with ndc_scale.z == 1,
        // ndc_offset.z == 0, Z not pre-divided and W not reciprocal
        // (no GPU division), z == w gives z' == w' exactly. Anything else
        // (including 1 / w rounded by the GPU) stays refused.
        bool kept = false;
        if (s.ndc_offset[2] == 0.0f && v.z == 0.0f) {
          kept = true;
        } else if (s.ndc_offset[2] == 0.0f && s.ndc_scale[2] == 1.0f && !s.z_divided &&
                   s.w_not_reciprocal && v.z == v.w) {
          kept = true;
        } else if (s.ndc_offset[2] == 0.0f && s.ndc_scale[2] == 1.0f && !s.z_divided &&
                   !s.w_not_reciprocal && v.z == w) {
          g.zplane_needs_reciprocal = true;
        }
        if (kept) {
          zplane = true;
        } else if (clip_sub == ElideSub::kNone) {
          clip_sub = (host_z < 0.0f || host_z > 1.0f || !std::isfinite(host_z))
                         ? ElideSub::kClipOutside
                         : (host_z < kElideZMargin ? ElideSub::kClipNear : ElideSub::kClipFar);
        }
      }
    }
  }
  if (clip_sub != ElideSub::kNone) {
    return refuse(ElideRefusal::kClip, clip_sub);
  }
  const float min_x = std::min({hx[0], hx[1], hx[2]});
  const float max_x = std::max({hx[0], hx[1], hx[2]});
  const float min_y = std::min({hy[0], hy[1], hy[2]});
  const float max_y = std::max({hy[0], hy[1], hy[2]});
  if (max_x - min_x < 1.0f || max_y - min_y < 1.0f) {
    return refuse(ElideRefusal::kCoverage, ElideSub::kCovDegenerate);
  }
  // Three distinct corners; the inner edges bound the rectangle the host
  // draws (the fourth vertex mirrors one across the longest edge). Per edge
  // the least (worst) and the most (best) favourable snapped position.
  float left = min_x;
  float right = max_x;
  float top = min_y;
  float bottom = max_y;
  int64_t l_worst = INT64_MIN, l_best = INT64_MAX;
  int64_t r_worst = INT64_MAX, r_best = INT64_MIN;
  int64_t t_worst = INT64_MIN, t_best = INT64_MAX;
  int64_t b_worst = INT64_MAX, b_best = INT64_MIN;
  uint32_t corners = 0;
  for (uint32_t i = 0; i < 3; ++i) {
    const bool near_left = hx[i] - min_x <= kElideCornerToleranceHostPx;
    const bool near_right = max_x - hx[i] <= kElideCornerToleranceHostPx;
    const bool near_top = hy[i] - min_y <= kElideCornerToleranceHostPx;
    const bool near_bottom = max_y - hy[i] <= kElideCornerToleranceHostPx;
    if (near_left == near_right || near_top == near_bottom) {
      return refuse(ElideRefusal::kCoverage, ElideSub::kCovNotCorners);
    }
    const ElideSnapRange sx = ElideSnapEdge(hx[i]);
    const ElideSnapRange sy = ElideSnapEdge(hy[i]);
    if (near_left) {
      left = std::max(left, hx[i]);
      l_worst = std::max(l_worst, sx.hi);
      l_best = std::min(l_best, sx.lo);
    } else {
      right = std::min(right, hx[i]);
      r_worst = std::min(r_worst, sx.lo);
      r_best = std::max(r_best, sx.hi);
    }
    if (near_top) {
      top = std::max(top, hy[i]);
      t_worst = std::max(t_worst, sy.hi);
      t_best = std::min(t_best, sy.lo);
    } else {
      bottom = std::min(bottom, hy[i]);
      b_worst = std::min(b_worst, sy.lo);
      b_best = std::max(b_best, sy.hi);
    }
    const uint32_t corner = uint32_t(1) << ((near_right ? 1 : 0) | (near_bottom ? 2 : 0));
    if (corners & corner) {
      return refuse(ElideRefusal::kCoverage, ElideSub::kCovDuplicate);
    }
    corners |= corner;
  }
  g.valid_edges = true;
  g.left = left;
  g.top = top;
  g.right = right;
  g.bottom = bottom;
  g.l108_ok = !(left > float(sc_left) + kElideCoverageMarginHostPx ||
                top > float(sc_top) + kElideCoverageMarginHostPx ||
                right < float(sc_right) - kElideCoverageMarginHostPx ||
                bottom < float(sc_bottom) - kElideCoverageMarginHostPx);
  const ElideSampleOffsets offsets = ElideStandardSampleOffsets(s.msaa_log2);
  const ElideAxisCoverage x_worst =
      ElideCoverAxis(l_worst, r_worst, sc_left, sc_right, offsets.x, offsets.count);
  const ElideAxisCoverage y_worst =
      ElideCoverAxis(t_worst, b_worst, sc_top, sc_bottom, offsets.y, offsets.count);
  const ElideAxisCoverage x_best =
      ElideCoverAxis(l_best, r_best, sc_left, sc_right, offsets.x, offsets.count);
  const ElideAxisCoverage y_best =
      ElideCoverAxis(t_best, b_best, sc_top, sc_bottom, offsets.y, offsets.count);
  // Guest pixels all of whose host pixels have every sample covered.
  const int64_t gx0 = std::max<int64_t>(s.scissor_x, ElideCeilDiv(x_worst.full_begin, s.scale_x));
  const int64_t gx1 = std::min<int64_t>(int64_t(s.scissor_x) + s.scissor_width,
                                        ElideFloorDiv(x_worst.full_end, s.scale_x));
  const int64_t gy0 = std::max<int64_t>(s.scissor_y, ElideCeilDiv(y_worst.full_begin, s.scale_y));
  const int64_t gy1 = std::min<int64_t>(int64_t(s.scissor_y) + s.scissor_height,
                                        ElideFloorDiv(y_worst.full_end, s.scale_y));
  if (gx1 <= gx0 || gy1 <= gy0) {
    return refuse(ElideRefusal::kCoverage, ElideSub::kCovNoFullPixel);
  }
  d.planes = planes;
  d.refusal = ElideRefusal::kNone;
  d.rect.x = uint32_t(gx0);
  d.rect.y = uint32_t(gy0);
  d.rect.width = uint32_t(gx1 - gx0);
  d.rect.height = uint32_t(gy1 - gy0);
  d.partial = d.rect.x != s.scissor_x || d.rect.y != s.scissor_y ||
              d.rect.width != s.scissor_width || d.rect.height != s.scissor_height;
  d.zplane = zplane;
  d.samples = ElideCoveredSamples(x_worst, y_worst, offsets.count);
  d.samples_max = ElideCoveredSamples(x_best, y_best, offsets.count);
  g.sub = d.partial ? ElideSub::kPartial : ElideSub::kFull;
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
