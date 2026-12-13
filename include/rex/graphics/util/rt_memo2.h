/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l118 render-target Update memo, second level
 */

#pragma once

// M11 l118: pure helpers of the second-level render-target Update memo
// (d3d12_rt_update_memo2) and of the per-input miss census (MCLA_CP_L118 v=1);
// no globals, no OS calls; unit-tested in tests/unit/graphics/rt_memo2_test.cpp.
//
// The l101 memo (cp_l101_levers.h, section 2) skips RenderTargetCache::Update
// when all 20 RtInput words and the vertex shader pointer equal the previous
// draw's bit for bit. The l117 session logs show 29 % of the lookups missing
// on "inputs" although 99 % of the draws keep the same render-target key: the
// memo compares whole register words of which Update reads a few bits only.
//
// ProjectRtUpdateInputs keeps exactly the bits RenderTargetCache::Update and
// DrawExtentEstimator::EstimateMaxY read on the memoised path, and zeroes the
// rest. The memo is only consulted with PA_CL_CLIP_CNTL.clip_disable = 0
// (RtMemoMiss::kCpuVs otherwise), so the projection assumes that branch; with
// clip_disable set it returns the inputs unchanged. Proof, per input, from
// src/graphics/pipeline/render_target/cache.cpp Update (l118 line numbers)
// and src/graphics/util/draw_extent_estimator.cpp EstimateMaxY:
//
//   kRasterizationDone       kept (Update :512 selects every render target).
//   kNormalizedDepthControl  z_enable, stencil_enable only (:513, the depth
//                            render target is used when either is set). The
//                            D3D12 part reads more of it (z_write_enable,
//                            zfunc) only when the Update produced ownership
//                            transfers (render_target_cache.cpp :1862), which
//                            a memo hit excludes (see below).
//   kNormalizedColorMask     per render target only "nibble != 0" (:522); a
//                            used nibble is projected to 0xF. The D3D12 part's
//                            "== 0xF" test is also under transfers only.
//   kMrtClampToMin           kept.
//   kRbSurfaceInfo           surface_pitch, msaa_samples (:457-:468, :604-:605);
//                            hiz_pitch is never read.
//   kRbDepthInfo             depth_base (11 bits) and depth_format, and only
//                            when the depth render target is used (:513-:519);
//                            else 0.
//   kRbColorInfo0..3         color_base (11 bits) and color_format, only when
//                            rasterization is done and the nibble is used
//                            (:521-:530); else 0.
//   kPaScWindowOffset        window_y_offset (EstimateMaxY :270; the x offset
//                            is read in the clip_disable branch only, :298).
//   kPaScWindowScissorTl     window_offset_disable (:275); tl_x / tl_y never.
//   kPaScWindowScissorBr     br_y (:274; br_x in the clip_disable branch only).
//   kPaScScreenScissorBr     br_y (:280; br_x in the clip_disable branch only).
//   kPaClClipCntl            clip_disable (:283); it is 0 here.
//   kPaClVteCntl             vport_y_offset_ena, vport_y_scale_ena (:325, :328).
//   kPaSuScModeCntl          vtx_window_offset_enable (:318); the cull, face,
//                            polygon-mode and offset bits are never read.
//   kPaSuVtxCntl             pix_center (:321).
//   kPaClVportYScale         |value| (sign bit cleared), only with
//                            vport_y_scale_ena (:328-:330); else 0.
//   kPaClVportYOffset        the bits, only with vport_y_offset_ena (:325); else 0.
//   vertex shader            0: read by EstimateMaxY only in the clip_disable
//                            branch (:307), and by the D3D12 rectangle-list
//                            extent bound only for clip-disabled draws
//                            (draw_extent_rect.h :109 refuses otherwise).
//
// The rest of the hit condition is unchanged (same update epoch, no resolve,
// same submission and frame, the previous Update had no transfers): equal
// projections mean Update reads equal values, so it computes the same keys,
// ranges and bindings as the recorded Update, finds every range owned and
// produces no transfer; the D3D12 part then binds the same render targets.
// d3d12_rt_update_memo_verify (the existing verify) checks every such hit by
// running the full Update and comparing the state before and after it.
//
// MCLA-R l123 (extended EDRAM, gpu_edram_extended): Update then reads 12-bit
// bases (RB_COLOR_INFO::GetColorBase / RB_DEPTH_INFO::GetDepthBase at 4096
// tiles), so the projection keeps color_base_bit_11 / depth_base_bit_11 too
// (keep_base_bit_11, true exactly in the extended mode). With false (the
// standard mode) the projection is bit-identical to l118. The l123 tall
// render-target choice in Update depends on the claim lengths (computed from
// the projected inputs) and on whether a tall render target of the same
// surface exists; render-target creation and destruction bump the update
// epoch, which the hit condition compares, so equal projections still mean
// the same keys.

#include <array>
#include <cstddef>
#include <cstdint>
#include <iterator>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/graphics/registers.h>
#include <rex/graphics/util/cp_l101_levers.h>
#include <rex/perf/perf_split.h>

namespace rex::graphics {

inline RtUpdateInputs ProjectRtUpdateInputs(const RtUpdateInputs& in,
                                            bool keep_base_bit_11 = false) {
  reg::PA_CL_CLIP_CNTL clip;
  clip.value = in[RtInput::kPaClClipCntl];
  if (clip.clip_disable) {
    // Not the memoised path (RtMemoMiss::kCpuVs): nothing is dropped.
    return in;
  }
  RtUpdateInputs p;
  const bool raster = in[RtInput::kRasterizationDone] != 0;
  p[RtInput::kRasterizationDone] = in[RtInput::kRasterizationDone];

  reg::RB_DEPTHCONTROL depth_control;
  depth_control.value = in[RtInput::kNormalizedDepthControl];
  reg::RB_DEPTHCONTROL depth_control_p;
  depth_control_p.value = 0;
  depth_control_p.z_enable = depth_control.z_enable;
  depth_control_p.stencil_enable = depth_control.stencil_enable;
  p[RtInput::kNormalizedDepthControl] = depth_control_p.value;
  const bool depth_used = raster && (depth_control.z_enable || depth_control.stencil_enable);

  const uint32_t color_mask = in[RtInput::kNormalizedColorMask];
  uint32_t color_mask_p = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    if ((color_mask >> (4 * i)) & 0xF) {
      color_mask_p |= uint32_t(0xF) << (4 * i);
    }
  }
  p[RtInput::kNormalizedColorMask] = color_mask_p;
  p[RtInput::kMrtClampToMin] = in[RtInput::kMrtClampToMin];

  reg::RB_SURFACE_INFO surface;
  surface.value = in[RtInput::kRbSurfaceInfo];
  reg::RB_SURFACE_INFO surface_p;
  surface_p.value = 0;
  surface_p.surface_pitch = surface.surface_pitch;
  surface_p.msaa_samples = surface.msaa_samples;
  p[RtInput::kRbSurfaceInfo] = surface_p.value;

  if (depth_used) {
    reg::RB_DEPTH_INFO depth;
    depth.value = in[RtInput::kRbDepthInfo];
    reg::RB_DEPTH_INFO depth_p;
    depth_p.value = 0;
    depth_p.depth_base = depth.depth_base;
    if (keep_base_bit_11) {
      depth_p.depth_base_bit_11 = depth.depth_base_bit_11;
    }
    depth_p.depth_format = depth.depth_format;
    p[RtInput::kRbDepthInfo] = depth_p.value;
  }
  for (uint32_t i = 0; i < 4; ++i) {
    if (!raster || !((color_mask >> (4 * i)) & 0xF)) {
      continue;
    }
    const RtInput slot = RtInput(uint32_t(RtInput::kRbColorInfo0) + i);
    reg::RB_COLOR_INFO color;
    color.value = in[slot];
    reg::RB_COLOR_INFO color_p;
    color_p.value = 0;
    color_p.color_base = color.color_base;
    if (keep_base_bit_11) {
      color_p.color_base_bit_11 = color.color_base_bit_11;
    }
    color_p.color_format = color.color_format;
    p[slot] = color_p.value;
  }

  reg::PA_SC_WINDOW_OFFSET window_offset;
  window_offset.value = in[RtInput::kPaScWindowOffset];
  reg::PA_SC_WINDOW_OFFSET window_offset_p;
  window_offset_p.value = 0;
  window_offset_p.window_y_offset = window_offset.window_y_offset;
  p[RtInput::kPaScWindowOffset] = window_offset_p.value;

  reg::PA_SC_WINDOW_SCISSOR_TL scissor_tl;
  scissor_tl.value = in[RtInput::kPaScWindowScissorTl];
  reg::PA_SC_WINDOW_SCISSOR_TL scissor_tl_p;
  scissor_tl_p.value = 0;
  scissor_tl_p.window_offset_disable = scissor_tl.window_offset_disable;
  p[RtInput::kPaScWindowScissorTl] = scissor_tl_p.value;

  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br;
  scissor_br.value = in[RtInput::kPaScWindowScissorBr];
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br_p;
  scissor_br_p.value = 0;
  scissor_br_p.br_y = scissor_br.br_y;
  p[RtInput::kPaScWindowScissorBr] = scissor_br_p.value;

  reg::PA_SC_SCREEN_SCISSOR_BR screen_br;
  screen_br.value = in[RtInput::kPaScScreenScissorBr];
  reg::PA_SC_SCREEN_SCISSOR_BR screen_br_p;
  screen_br_p.value = 0;
  screen_br_p.br_y = screen_br.br_y;
  p[RtInput::kPaScScreenScissorBr] = screen_br_p.value;

  // clip_disable is 0 here.
  p[RtInput::kPaClClipCntl] = 0;

  reg::PA_CL_VTE_CNTL vte;
  vte.value = in[RtInput::kPaClVteCntl];
  reg::PA_CL_VTE_CNTL vte_p;
  vte_p.value = 0;
  vte_p.vport_y_scale_ena = vte.vport_y_scale_ena;
  vte_p.vport_y_offset_ena = vte.vport_y_offset_ena;
  p[RtInput::kPaClVteCntl] = vte_p.value;

  reg::PA_SU_SC_MODE_CNTL mode;
  mode.value = in[RtInput::kPaSuScModeCntl];
  reg::PA_SU_SC_MODE_CNTL mode_p;
  mode_p.value = 0;
  mode_p.vtx_window_offset_enable = mode.vtx_window_offset_enable;
  p[RtInput::kPaSuScModeCntl] = mode_p.value;

  reg::PA_SU_VTX_CNTL vtx;
  vtx.value = in[RtInput::kPaSuVtxCntl];
  reg::PA_SU_VTX_CNTL vtx_p;
  vtx_p.value = 0;
  vtx_p.pix_center = vtx.pix_center;
  p[RtInput::kPaSuVtxCntl] = vtx_p.value;

  if (vte.vport_y_scale_ena) {
    p[RtInput::kPaClVportYScale] = in[RtInput::kPaClVportYScale] & 0x7FFFFFFFu;
  }
  if (vte.vport_y_offset_ena) {
    p[RtInput::kPaClVportYOffset] = in[RtInput::kPaClVportYOffset];
  }
  p.vertex_shader = 0;
  return p;
}

// ---------------------------------------------------------------------------
// Per-input census (MCLA_CP_L118 v=1)
// ---------------------------------------------------------------------------

// The 20 RtInput words and the vertex shader pointer (last).
inline constexpr size_t kRtCensusSlots = kRtInputCount + 1;
inline constexpr std::array<const char*, kRtCensusSlots> kRtCensusNames = {
    "raster", "depthctl", "colormask", "clamp",   "surface", "depth",  "color0",
    "color1", "color2",   "color3",    "win_off", "win_tl",  "win_br", "scr_br",
    "clip",   "vte",      "sc_mode",   "vtx",     "vp_ys",   "vp_yo",  "vs"};

struct RtCensusCounters {
  // Lookups whose raw inputs differ from those of the last recorded Update.
  uint64_t compared = 0;
  // Of those, the lookups whose projected inputs are equal (the second level
  // compares them equal).
  uint64_t rescued = 0;
  // Per slot: raw words that differ / projected words that differ.
  std::array<uint64_t, kRtCensusSlots> raw{};
  std::array<uint64_t, kRtCensusSlots> relevant{};
};

// Counts one lookup against the inputs of the last recorded Update (raw, as
// gathered). Nothing is counted when the raw inputs are equal.
inline void CountRtInputCensus(const RtUpdateInputs& previous, const RtUpdateInputs& current,
                               RtCensusCounters& c, bool keep_base_bit_11 = false) {
  if (current == previous) {
    return;
  }
  ++c.compared;
  const RtUpdateInputs pp = ProjectRtUpdateInputs(previous, keep_base_bit_11);
  const RtUpdateInputs pc = ProjectRtUpdateInputs(current, keep_base_bit_11);
  for (size_t i = 0; i < kRtInputCount; ++i) {
    c.raw[i] += previous.values[i] != current.values[i] ? 1 : 0;
    c.relevant[i] += pp.values[i] != pc.values[i] ? 1 : 0;
  }
  c.raw[kRtInputCount] += previous.vertex_shader != current.vertex_shader ? 1 : 0;
  c.relevant[kRtInputCount] += pp.vertex_shader != pc.vertex_shader ? 1 : 0;
  c.rescued += pp == pc ? 1 : 0;
}

struct RtMemo2Options {
  bool memo2 = false;   // d3d12_rt_update_memo2 (implies the l101 memo)
  bool census = false;  // the census runs with memo2 or the l101 verify
};

inline std::string FormatRtMemo2ConfigLine(const RtMemo2Options& o, const RtMemoOptions& l101,
                                           uint64_t frame) {
  return fmt::format(
      "MCLA_CP_L118 v=1 kind=config rt_memo2={} census={} rt_memo={} rt_memo_verify={} "
      "frame={}",
      int(o.memo2), int(o.census), int(l101.memo), int(l101.verify), frame);
}

// The per-window line after MCLA_CP_L101 (same reason and seq); counters that
// go back print 0.
inline std::string FormatCpL118Line(std::string_view reason, uint64_t seq,
                                    const RtCensusCounters& previous,
                                    const RtCensusCounters& current, const RtMemo2Options& o) {
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  std::string line = fmt::format(
      "MCLA_CP_L118 v=1 reason={} seq={} rt_memo2={} census={} compared={} rescued={} raw=",
      rex::perf::SanitizePerfSplitReason(reason), seq, int(o.memo2), int(o.census),
      d(current.compared, previous.compared), d(current.rescued, previous.rescued));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < kRtCensusSlots; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kRtCensusNames[i],
                   d(current.raw[i], previous.raw[i]));
  }
  line += " rel=";
  for (size_t i = 0; i < kRtCensusSlots; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kRtCensusNames[i],
                   d(current.relevant[i], previous.relevant[i]));
  }
  return line;
}

}  // namespace rex::graphics
