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

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/registers.h>
#include <rex/graphics/util/cp_l101_levers.h>
#include <rex/graphics/util/rt_memo2.h>

#include <cstdint>
#include <random>
#include <string>

namespace {

using rex::graphics::CountRtInputCensus;
using rex::graphics::FormatCpL118Line;
using rex::graphics::FormatRtMemo2ConfigLine;
using rex::graphics::kRtCensusNames;
using rex::graphics::kRtCensusSlots;
using rex::graphics::kRtInputCount;
using rex::graphics::ProjectRtUpdateInputs;
using rex::graphics::RtCensusCounters;
using rex::graphics::RtInput;
using rex::graphics::RtMemo2Options;
using rex::graphics::RtMemoOptions;
using rex::graphics::RtUpdateContext;
using rex::graphics::RtUpdateInputs;
using rex::graphics::RtUpdateMemo;
namespace reg = rex::graphics::reg;

// A typical scene draw: rasterization, depth test, RT0 written, 1280x720 2x.
RtUpdateInputs SceneDraw() {
  RtUpdateInputs in;
  in[RtInput::kRasterizationDone] = 1;
  reg::RB_DEPTHCONTROL dc;
  dc.value = 0;
  dc.z_enable = 1;
  dc.z_write_enable = 1;
  dc.zfunc = rex::graphics::xenos::CompareFunction::kLessEqual;
  in[RtInput::kNormalizedDepthControl] = dc.value;
  in[RtInput::kNormalizedColorMask] = 0xF;
  reg::RB_SURFACE_INFO surface;
  surface.value = 0;
  surface.surface_pitch = 1280;
  surface.msaa_samples = rex::graphics::xenos::MsaaSamples::k2X;
  in[RtInput::kRbSurfaceInfo] = surface.value;
  in[RtInput::kRbDepthInfo] = 1024;         // base 1024, D24S8
  in[RtInput::kRbColorInfo0] = 0;           // base 0, k_8_8_8_8
  in[RtInput::kRbColorInfo1] = 0x00050200;  // unused render target
  in[RtInput::kPaScWindowOffset] = 0;
  in[RtInput::kPaScWindowScissorTl] = 0;
  in[RtInput::kPaScWindowScissorBr] = (720u << 16) | 1280u;
  in[RtInput::kPaScScreenScissorBr] = (720u << 16) | 1280u;
  in[RtInput::kPaClClipCntl] = 0;
  in[RtInput::kPaClVteCntl] = 0x3F;
  in[RtInput::kPaSuScModeCntl] = 0;
  in[RtInput::kPaSuVtxCntl] = 0;
  in[RtInput::kPaClVportYScale] = 0xC3B40000u;   // -360.0f
  in[RtInput::kPaClVportYOffset] = 0x43B40000u;  // 360.0f
  in.vertex_shader = 0x1000;
  return in;
}

bool SameProjection(const RtUpdateInputs& a, const RtUpdateInputs& b) {
  return ProjectRtUpdateInputs(a) == ProjectRtUpdateInputs(b);
}

}  // namespace

TEST_CASE("l118 memo2 ignores the bits Update never reads", "[l118]") {
  const RtUpdateInputs base = SceneDraw();
  RtUpdateInputs v = base;

  // Culling, face, polygon offset: PA_SU_SC_MODE_CNTL bits other than
  // vtx_window_offset_enable.
  v[RtInput::kPaSuScModeCntl] = 0x3 | (1u << 11) | (1u << 15);
  CHECK(SameProjection(base, v));
  // The vertex shader of a clipped draw.
  v = base;
  v.vertex_shader = 0x2000;
  CHECK(SameProjection(base, v));
  // Depth function / write enable (z_enable unchanged).
  v = base;
  reg::RB_DEPTHCONTROL dc;
  dc.value = v[RtInput::kNormalizedDepthControl];
  dc.z_write_enable = 0;
  dc.zfunc = rex::graphics::xenos::CompareFunction::kAlways;
  dc.stencilfunc = rex::graphics::xenos::CompareFunction::kEqual;
  v[RtInput::kNormalizedDepthControl] = dc.value;
  CHECK(SameProjection(base, v));
  // A partial colour write mask of a used render target.
  v = base;
  v[RtInput::kNormalizedColorMask] = 0x7;
  CHECK(SameProjection(base, v));
  // The colour info of render targets the draw does not write.
  v = base;
  v[RtInput::kRbColorInfo1] = 0x12345678;
  v[RtInput::kRbColorInfo2] = 0xFFFFFFFF;
  v[RtInput::kRbColorInfo3] = 7;
  CHECK(SameProjection(base, v));
  // hiz_pitch of RB_SURFACE_INFO, bit 11 of the depth base.
  v = base;
  v[RtInput::kRbSurfaceInfo] |= 0xABCu << 18;
  v[RtInput::kRbDepthInfo] |= 1u << 11;
  CHECK(SameProjection(base, v));
  // The scissor top-left, the x halves of the scissors and of the window
  // offset (read only with clip_disable).
  v = base;
  v[RtInput::kPaScWindowScissorTl] = (100u << 16) | 64u;
  v[RtInput::kPaScWindowScissorBr] = (720u << 16) | 640u;
  v[RtInput::kPaScScreenScissorBr] = (720u << 16) | 8191u;
  v[RtInput::kPaScWindowOffset] = 32;
  CHECK(SameProjection(base, v));
  // Viewport y scale sign, the x / z enables and the format bits of VTE.
  v = base;
  v[RtInput::kPaClVportYScale] = 0x43B40000u;  // +360.0f
  v[RtInput::kPaClVteCntl] = 0x3F & ~0x13u;    // x scale, x offset, z scale off
  CHECK(SameProjection(base, v));
  // Vertex rounding / quantization.
  v = base;
  v[RtInput::kPaSuVtxCntl] = 0x3E;
  CHECK(SameProjection(base, v));
  // The other clip control bits (user clip planes, NaN retain).
  v = base;
  v[RtInput::kPaClClipCntl] = 0x3F | (1u << 19) | (1u << 22);
  CHECK(SameProjection(base, v));
}

TEST_CASE("l118 memo2 keeps every bit Update reads", "[l118]") {
  const RtUpdateInputs base = SceneDraw();
  auto differs = [&](RtInput i, uint32_t value) {
    RtUpdateInputs v = base;
    v[i] = value;
    return !SameProjection(base, v);
  };
  CHECK(differs(RtInput::kRasterizationDone, 0));
  CHECK(differs(RtInput::kNormalizedDepthControl, 0));  // depth unused
  CHECK(differs(RtInput::kNormalizedDepthControl, 1));  // stencil only
  CHECK(differs(RtInput::kNormalizedColorMask, 0));     // RT0 unused
  CHECK(differs(RtInput::kNormalizedColorMask, 0xF1));  // RT1 used
  CHECK(differs(RtInput::kMrtClampToMin, 1));
  CHECK(differs(RtInput::kRbSurfaceInfo, base[RtInput::kRbSurfaceInfo] + 16));  // pitch
  CHECK(differs(RtInput::kRbSurfaceInfo, 1280));                                // 1x
  CHECK(differs(RtInput::kRbDepthInfo, 1025));                                  // base
  CHECK(differs(RtInput::kRbDepthInfo, 1024 | (1u << 16)));                     // float depth
  CHECK(differs(RtInput::kRbColorInfo0, 1));                                    // base
  CHECK(differs(RtInput::kRbColorInfo0, 6u << 16));                             // format
  CHECK(differs(RtInput::kPaScWindowOffset, 1u << 16));                         // y offset
  CHECK(differs(RtInput::kPaScWindowScissorTl, 1u << 31));                      // offset disable
  CHECK(differs(RtInput::kPaScWindowScissorBr, (512u << 16) | 1280u));
  CHECK(differs(RtInput::kPaScScreenScissorBr, (512u << 16) | 1280u));
  CHECK(differs(RtInput::kPaClVteCntl, 0x3F & ~0x4u));      // y scale enable
  CHECK(differs(RtInput::kPaClVteCntl, 0x3F & ~0x8u));      // y offset enable
  CHECK(differs(RtInput::kPaSuScModeCntl, 1u << 16));       // vtx window offset
  CHECK(differs(RtInput::kPaSuVtxCntl, 1));                 // pix center
  CHECK(differs(RtInput::kPaClVportYScale, 0xC3800000u));   // -256.0f
  CHECK(differs(RtInput::kPaClVportYOffset, 0x43800000u));  // 256.0f
  // clip_disable: not projected at all (the memo misses on cpu_vs anyway).
  RtUpdateInputs clip = base;
  clip[RtInput::kPaClClipCntl] = 1u << 16;
  CHECK(ProjectRtUpdateInputs(clip) == clip);
  CHECK(!SameProjection(base, clip));
}

TEST_CASE("l118 memo2 conditional fields", "[l118]") {
  RtUpdateInputs base = SceneDraw();
  // Depth unused: its info is not read.
  base[RtInput::kNormalizedDepthControl] = 0;
  RtUpdateInputs v = base;
  v[RtInput::kRbDepthInfo] = 77;
  CHECK(SameProjection(base, v));
  // No rasterization: no render target info is read.
  base = SceneDraw();
  base[RtInput::kRasterizationDone] = 0;
  v = base;
  v[RtInput::kRbDepthInfo] = 77;
  v[RtInput::kRbColorInfo0] = 99;
  CHECK(SameProjection(base, v));
  // Viewport values without their enables.
  base = SceneDraw();
  base[RtInput::kPaClVteCntl] = 0;
  v = base;
  v[RtInput::kPaClVportYScale] = 1;
  v[RtInput::kPaClVportYOffset] = 2;
  CHECK(SameProjection(base, v));
}

TEST_CASE("l118 memo2 projection is idempotent and a function of the bits read", "[l118]") {
  std::mt19937 rng(118);
  for (int n = 0; n < 2000; ++n) {
    RtUpdateInputs a;
    for (size_t i = 0; i < kRtInputCount; ++i) {
      a.values[i] = rng();
    }
    a[RtInput::kRasterizationDone] &= 1;
    a[RtInput::kMrtClampToMin] &= 1;
    a.vertex_shader = rng();
    const RtUpdateInputs p = ProjectRtUpdateInputs(a);
    CHECK(ProjectRtUpdateInputs(p) == p);
    // Equal raw inputs always project equal (the second level never misses
    // where the first hits).
    CHECK(ProjectRtUpdateInputs(a) == p);
  }
}

TEST_CASE("l118 memo2 with the l101 memo predicate", "[l118]") {
  // The memo itself is unchanged; it receives projected inputs.
  RtUpdateMemo memo;
  rex::graphics::RtMemoCounters c;
  RtUpdateContext ctx;
  ctx.host_render_targets = true;
  ctx.epoch = 5;
  ctx.submission = 2;
  ctx.frame = 9;
  const RtUpdateInputs a = SceneDraw();
  memo.Record(ProjectRtUpdateInputs(a), ctx, true);
  RtUpdateInputs b = a;
  b[RtInput::kPaSuScModeCntl] = 2;  // cull back
  b.vertex_shader = 0x3000;
  CHECK(!memo.Decide(b, ctx, c));  // l101: inputs differ
  CHECK(c.miss[size_t(rex::graphics::RtMemoMiss::kInputs)] == 1);
  CHECK(memo.Decide(ProjectRtUpdateInputs(b), ctx, c));  // l118: hit
  // Every other reason still misses.
  RtUpdateContext later = ctx;
  later.epoch = 6;
  CHECK(!memo.Decide(ProjectRtUpdateInputs(b), later, c));
  CHECK(c.miss[size_t(rex::graphics::RtMemoMiss::kEpoch)] == 1);
}

TEST_CASE("l118 per-input census", "[l118]") {
  RtCensusCounters c;
  const RtUpdateInputs a = SceneDraw();
  CountRtInputCensus(a, a, c);
  CHECK(c.compared == 0);
  RtUpdateInputs b = a;
  b[RtInput::kPaSuScModeCntl] = 1;
  b.vertex_shader = 0x5000;
  CountRtInputCensus(a, b, c);
  CHECK(c.compared == 1);
  CHECK(c.rescued == 1);
  CHECK(c.raw[size_t(RtInput::kPaSuScModeCntl)] == 1);
  CHECK(c.raw[kRtInputCount] == 1);
  CHECK(c.relevant[size_t(RtInput::kPaSuScModeCntl)] == 0);
  CHECK(c.relevant[kRtInputCount] == 0);
  RtUpdateInputs d = a;
  d[RtInput::kRbColorInfo0] = 5;
  CountRtInputCensus(a, d, c);
  CHECK(c.compared == 2);
  CHECK(c.rescued == 1);
  CHECK(c.raw[size_t(RtInput::kRbColorInfo0)] == 1);
  CHECK(c.relevant[size_t(RtInput::kRbColorInfo0)] == 1);
}

TEST_CASE("l118 MCLA_CP_L118 lines", "[l118]") {
  RtMemo2Options o;
  o.memo2 = true;
  o.census = true;
  RtMemoOptions l101;
  l101.memo = true;
  CHECK(FormatRtMemo2ConfigLine(o, l101, 42) ==
        "MCLA_CP_L118 v=1 kind=config rt_memo2=1 census=1 rt_memo=1 rt_memo_verify=0 frame=42");
  RtCensusCounters p, c;
  c.compared = 10;
  c.rescued = 7;
  c.raw[size_t(RtInput::kPaSuScModeCntl)] = 6;
  c.raw[kRtInputCount] = 9;
  c.relevant[size_t(RtInput::kRbColorInfo0)] = 3;
  p.compared = 12;  // goes back: 0
  const std::string line = FormatCpL118Line("minute", 3, p, c, o);
  CHECK(line.rfind("MCLA_CP_L118 v=1 reason=minute seq=3 rt_memo2=1 census=1 compared=0 "
                   "rescued=7 raw=raster:0,depthctl:0,",
                   0) == 0);
  CHECK(line.find(",sc_mode:6,") != std::string::npos);
  CHECK(line.find(",vs:9 rel=raster:0,") != std::string::npos);
  CHECK(line.find("rel=raster:0,depthctl:0,colormask:0,clamp:0,surface:0,depth:0,color0:3,") !=
        std::string::npos);
  CHECK(kRtCensusSlots == 21);
  CHECK(std::string(kRtCensusNames[kRtCensusSlots - 1]) == "vs");
}
