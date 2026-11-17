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

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/transfer_elision.h>

#include <cstdint>
#include <functional>
#include <string>
#include <vector>

namespace {

using rex::graphics::ElideBlend;
using rex::graphics::ElideCountDescriptor;
using rex::graphics::ElideCounters;
using rex::graphics::ElideCuts;
using rex::graphics::ElideCutsForDest;
using rex::graphics::ElideDescriptor;
using rex::graphics::ElideDrawState;
using rex::graphics::ElidePlaneColor;
using rex::graphics::ElideRefusal;
using rex::graphics::ElideVertex;
using rex::graphics::ElideWrittenPlanes;
using rex::graphics::FormatElideLine;
using rex::graphics::kElidePlaneDepth;
using rex::graphics::kElidePlaneStencil;
using rex::graphics::ProveFullOverwrite;

// Guest pixel x / y of a clip-disabled, pre-divided (W = 1) vertex.
ElideVertex Pixel(float x, float y, float z = 0.5f) {
  ElideVertex v;
  v.position = true;
  v.x = x;
  v.y = y;
  v.z = z;
  v.w = 1.0f;
  return v;
}

// The game's clear: 960x540 guest at 2x2 resolution scale, native 2x MSAA,
// clipping off (the huge host viewport of draw_util::GetHostViewportInfo:
// 8192 guest pixels, half-pixel offset 0.5), a screen rectangle from
// (-0.5, -0.5) to (959.5, 539.5), colour 0, depth and stencil written.
ElideDrawState Clear() {
  ElideDrawState s;
  s.rectangle_list = true;
  s.auto_index = true;
  s.vertex_count = 3;
  s.vs_interpretable = true;
  s.xy_divided = true;
  s.z_divided = true;
  s.w_not_reciprocal = true;
  s.clip_disable = true;
  const float pixels_to_ndc = 2.0f / 8192.0f;
  s.ndc_scale = {pixels_to_ndc, -pixels_to_ndc, 1.0f};
  s.ndc_offset = {(-4096.0f + 0.5f) * pixels_to_ndc, -(-4096.0f + 0.5f) * pixels_to_ndc, 0.0f};
  s.viewport_width = 16384;
  s.viewport_height = 16384;
  s.scissor_width = 960;
  s.scissor_height = 540;
  s.scale_x = 2;
  s.scale_y = 2;
  s.msaa_log2 = 1;
  s.vertices = {Pixel(-0.5f, -0.5f), Pixel(959.5f, -0.5f), Pixel(-0.5f, 539.5f)};
  s.z_enable = true;
  s.z_write = true;
  s.zfunc = 7;
  s.stencil_enable = true;
  s.stencil_func = 7;
  s.stencil_zpass = 2;
  s.stencil_write_mask = 0xFF;
  s.color_mask = 0xF;
  return s;
}

TEST_CASE("l108 elision: the clear is proven for every plane", "[l108]") {
  const ElideDescriptor d = ProveFullOverwrite(Clear());
  CHECK(d.refusal == ElideRefusal::kNone);
  CHECK(d.planes == (kElidePlaneDepth | kElidePlaneStencil | ElidePlaneColor(0)));
  CHECK(d.rect.x == 0);
  CHECK(d.rect.y == 0);
  CHECK(d.rect.width == 960);
  CHECK(d.rect.height == 540);
  CHECK(d.samples == uint64_t(1920) * 1080 * 2);
  // The corner order does not matter (the host mirrors across the diagonal).
  ElideDrawState s = Clear();
  s.vertices = {Pixel(959.5f, 539.5f), Pixel(-0.5f, 539.5f), Pixel(959.5f, -0.5f)};
  CHECK(ProveFullOverwrite(s).planes != 0);
  // 4x and 1x.
  s = Clear();
  s.msaa_log2 = 2;
  CHECK(ProveFullOverwrite(s).samples == uint64_t(1920) * 1080 * 4);
  s.msaa_log2 = 0;
  CHECK(ProveFullOverwrite(s).samples == uint64_t(1920) * 1080);
  // A tile with a window offset: the scissor is in render-target pixels.
  s = Clear();
  s.scissor_y = 100;
  s.scissor_height = 220;
  s.vertices = {Pixel(-0.5f, 99.5f), Pixel(959.5f, 99.5f), Pixel(-0.5f, 319.5f)};
  const ElideDescriptor tile = ProveFullOverwrite(s);
  CHECK(tile.planes != 0);
  CHECK(tile.rect.y == 100);
  CHECK(tile.rect.height == 220);
  // A rectangle larger than the scissor is clipped by it: still proven.
  s = Clear();
  s.vertices = {Pixel(-100.5f, -100.5f), Pixel(2000.5f, -100.5f), Pixel(-100.5f, 1000.5f)};
  CHECK(ProveFullOverwrite(s).planes != 0);
}

struct RefusalCase {
  const char* name;
  std::function<void(ElideDrawState&)> change;
  ElideRefusal expected;
};

TEST_CASE("l108 elision: each refusal reason", "[l108]") {
  const std::vector<RefusalCase> cases = {
      {"not a rectangle list", [](ElideDrawState& s) { s.rectangle_list = false; },
       ElideRefusal::kNotRectangle},
      {"two rectangles", [](ElideDrawState& s) { s.vertex_count = 6; },
       ElideRefusal::kNotRectangle},
      {"indexed", [](ElideDrawState& s) { s.auto_index = false; }, ElideRefusal::kNotRectangle},
      {"tessellated", [](ElideDrawState& s) { s.tessellated = true; }, ElideRefusal::kNotRectangle},
      {"memexport", [](ElideDrawState& s) { s.memexport = true; }, ElideRefusal::kMemexport},
      {"2x emulated", [](ElideDrawState& s) { s.msaa_2x_emulated = true; }, ElideRefusal::kMsaa},
      {"kill", [](ElideDrawState& s) { s.ps_kills = true; }, ElideRefusal::kKill},
      {"alpha test", [](ElideDrawState& s) { s.alpha_test = true; }, ElideRefusal::kAlphaTest},
      {"alpha to coverage", [](ElideDrawState& s) { s.alpha_to_coverage = true; },
       ElideRefusal::kAlphaToCoverage},
      {"depth LESS", [](ElideDrawState& s) { s.zfunc = 1; }, ElideRefusal::kDepthFunc},
      {"stencil EQUAL", [](ElideDrawState& s) { s.stencil_func = 2; }, ElideRefusal::kStencilFunc},
      {"back face stencil NOTEQUAL",
       [](ElideDrawState& s) {
         s.stencil_backface = true;
         s.stencil_func_bf = 5;
       },
       ElideRefusal::kStencilFunc},
      {"no plane in full",
       [](ElideDrawState& s) {
         s.color_mask = 0x7;
         s.z_write = false;
         s.stencil_write_mask = 0x7F;
       },
       ElideRefusal::kWriteMask},
      {"only a blended colour",
       [](ElideDrawState& s) {
         s.z_write = false;
         s.stencil_enable = false;
         s.blend[0].color_src = 6;   // SRC_ALPHA
         s.blend[0].color_dest = 7;  // ONE_MINUS_SRC_ALPHA
       },
       ElideRefusal::kBlend},
      {"empty scissor", [](ElideDrawState& s) { s.scissor_width = 0; }, ElideRefusal::kScissor},
      {"viewport inside the scissor", [](ElideDrawState& s) { s.viewport_width = 1000; },
       ElideRefusal::kScissor},
      {"user clip planes",
       [](ElideDrawState& s) {
         s.clip_disable = false;
         s.user_clip_planes = 1;
       },
       ElideRefusal::kClip},
      {"Z on the far plane with clipping",
       [](ElideDrawState& s) {
         s.clip_disable = false;
         for (ElideVertex& v : s.vertices) {
           v.z = 1.0f;
         }
       },
       ElideRefusal::kClip},
      {"not interpretable", [](ElideDrawState& s) { s.vs_interpretable = false; },
       ElideRefusal::kVertexShader},
      {"vertex killed", [](ElideDrawState& s) { s.vertices[1].killed = true; },
       ElideRefusal::kVertexShader},
      {"no position", [](ElideDrawState& s) { s.vertices[2].position = false; },
       ElideRefusal::kVertexShader},
      {"W not positive", [](ElideDrawState& s) { s.vertices[0].w = -1.0f; },
       ElideRefusal::kVertexShader},
      {"W unequal", [](ElideDrawState& s) { s.vertices[1].w = 2.0f; }, ElideRefusal::kVertexShader},
      {"not axis-aligned",
       [](ElideDrawState& s) {
         s.vertices = {Pixel(-0.5f, -0.5f), Pixel(959.5f, 10.5f), Pixel(-0.5f, 539.5f)};
       },
       ElideRefusal::kCoverage},
      {"two vertices on one corner",
       [](ElideDrawState& s) {
         s.vertices = {Pixel(-0.5f, -0.5f), Pixel(-0.5f, -0.5f), Pixel(959.5f, 539.5f)};
       },
       ElideRefusal::kCoverage},
      {"degenerate",
       [](ElideDrawState& s) {
         s.vertices = {Pixel(-0.5f, -0.5f), Pixel(959.5f, -0.5f), Pixel(-0.5f, -0.25f)};
       },
       ElideRefusal::kCoverage},
  };
  for (const RefusalCase& c : cases) {
    INFO(c.name);
    ElideDrawState s = Clear();
    c.change(s);
    const ElideDescriptor d = ProveFullOverwrite(s);
    CHECK(d.refusal == c.expected);
    CHECK(d.planes == 0);
  }
}

TEST_CASE("l108 elision: planes", "[l108]") {
  ElideDrawState s = Clear();
  ElideRefusal r;
  // Stencil: INCR keeps the old value in the result.
  s.stencil_zpass = 3;
  CHECK(ElideWrittenPlanes(s, &r) == (kElidePlaneDepth | ElidePlaneColor(0)));
  s.stencil_zpass = 1;  // ZERO overwrites
  CHECK((ElideWrittenPlanes(s, &r) & kElidePlaneStencil) != 0);
  s.stencil_write_mask = 0xFE;
  CHECK((ElideWrittenPlanes(s, &r) & kElidePlaneStencil) == 0);
  s.stencil_write_mask = 0xFF;
  s.stencil_backface = true;
  s.stencil_zpass_bf = 0;  // KEEP on back faces
  s.stencil_write_mask_bf = 0xFF;
  CHECK((ElideWrittenPlanes(s, &r) & kElidePlaneStencil) == 0);
  s.stencil_zpass_bf = 2;
  CHECK((ElideWrittenPlanes(s, &r) & kElidePlaneStencil) != 0);
  // Depth: no z write; z test off (normalized: no write either).
  s = Clear();
  s.z_write = false;
  CHECK((ElideWrittenPlanes(s, &r) & kElidePlaneDepth) == 0);
  s.z_enable = false;
  CHECK(ProveFullOverwrite(s).planes == (kElidePlaneStencil | ElidePlaneColor(0)));
  // Colour: each render target on its own.
  s = Clear();
  s.z_write = false;
  s.stencil_enable = false;
  s.color_mask = 0xF0F0;
  s.blend[3].alpha_op = 3;  // MAX
  CHECK(ElideWrittenPlanes(s, &r) == ElidePlaneColor(1));
  s.color_mask = 0x00F0;
  s.blend[1].color_dest = 1;  // additive
  CHECK(ElideWrittenPlanes(s, &r) == 0);
  CHECK(r == ElideRefusal::kBlend);
}

TEST_CASE("l108 elision: the sample margin", "[l108]") {
  ElideDrawState s = Clear();
  // 1/64 guest pixel = 1/32 host pixel inside: within the 1/16 margin.
  s.vertices = {Pixel(-0.5f + 1.0f / 64.0f, -0.5f), Pixel(959.5f, -0.5f), Pixel(-0.5f, 539.5f)};
  // Not three exact corners any more (left x differs): refused as a shape.
  CHECK(ProveFullOverwrite(s).refusal == ElideRefusal::kCoverage);
  s.vertices = {Pixel(-0.5f + 1.0f / 64.0f, -0.5f), Pixel(959.5f, -0.5f),
                Pixel(-0.5f + 1.0f / 64.0f, 539.5f)};
  CHECK(ProveFullOverwrite(s).planes != 0);
  // M11 l109 (exact sample coverage): 1/8 guest pixel = 1/4 host pixel
  // inside puts the left edge exactly on the left 2x sample (x + 0.25): the
  // left edge is inclusive (top-left rule), still the whole scissor.
  s.vertices = {Pixel(-0.5f + 0.125f, -0.5f), Pixel(959.5f, -0.5f), Pixel(-0.5f + 0.125f, 539.5f)};
  ElideDescriptor d = ProveFullOverwrite(s);
  CHECK(d.planes != 0);
  CHECK_FALSE(d.partial);
  // 3/16 guest pixel = 3/8 host pixel: the left sample of the first host
  // column is outside, so the first guest column is not proven.
  s.vertices = {Pixel(-0.5f + 0.1875f, -0.5f), Pixel(959.5f, -0.5f),
                Pixel(-0.5f + 0.1875f, 539.5f)};
  d = ProveFullOverwrite(s);
  CHECK(d.planes != 0);
  CHECK(d.partial);
  CHECK(d.rect.x == 1);
  CHECK(d.rect.width == 959);
  // Bottom edge 1/4 guest pixel short (host 1079.5): the 2x sample at
  // y + 0.75 of the last host row is outside: the last guest row is not
  // proven; the expected samples count the covered half of that row.
  s.vertices = {Pixel(-0.5f, -0.5f), Pixel(959.5f, -0.5f), Pixel(-0.5f, 539.25f)};
  d = ProveFullOverwrite(s);
  CHECK(d.planes != 0);
  CHECK(d.rect.height == 539);
  CHECK(d.samples == uint64_t(1920) * 1080 * 2 - 1920);
  CHECK(d.samples_max == d.samples);
  // One guest pixel short on the right: 959 columns proven.
  s.vertices = {Pixel(-0.5f, -0.5f), Pixel(958.5f, -0.5f), Pixel(-0.5f, 539.5f)};
  d = ProveFullOverwrite(s);
  CHECK(d.planes != 0);
  CHECK(d.rect.width == 959);
  CHECK(d.samples == uint64_t(1918) * 1080 * 2);
}

TEST_CASE("l108 elision: clipping on, W and the host viewport", "[l108]") {
  // Clip space -1.1..1.1 (beyond the viewport: the host viewport scissor
  // clips), W = 2 not reciprocal, XY not pre-divided, D3D clip space.
  ElideDrawState s = Clear();
  s.clip_disable = false;
  s.xy_divided = false;
  s.z_divided = false;
  s.ndc_scale = {1.0f, -1.0f, 1.0f};
  s.ndc_offset = {0.0f, 0.0f, 0.0f};
  s.viewport_width = 1920;
  s.viewport_height = 1080;
  auto clip = [](float x, float y, float z, float w) {
    ElideVertex v;
    v.position = true;
    v.x = x * w;
    v.y = y * w;
    v.z = z * w;
    v.w = w;
    return v;
  };
  s.vertices = {clip(-1.1f, 1.1f, 0.5f, 2.0f), clip(1.1f, 1.1f, 0.5f, 2.0f),
                clip(-1.1f, -1.1f, 0.5f, 2.0f)};
  CHECK(ProveFullOverwrite(s).planes != 0);
  // W reciprocal (vtx_w0_fmt off): w = 0.5 means W = 2.
  s.w_not_reciprocal = false;
  for (ElideVertex& v : s.vertices) {
    v.w = 0.5f;
  }
  CHECK(ProveFullOverwrite(s).planes != 0);
  // Z outside with clipping on.
  s.vertices[0].z = -0.2f;
  CHECK(ProveFullOverwrite(s).refusal == ElideRefusal::kClip);
  // Exactly the viewport: -1..1 maps to the viewport edges.
  s = Clear();
  s.clip_disable = false;
  s.ndc_scale = {1.0f, -1.0f, 1.0f};
  s.ndc_offset = {0.0f, 0.0f, 0.0f};
  s.viewport_width = 1920;
  s.viewport_height = 1080;
  s.vertices = {Pixel(-1.0f, 1.0f), Pixel(1.0f, 1.0f), Pixel(-1.0f, -1.0f)};
  CHECK(ProveFullOverwrite(s).planes != 0);
  // A viewport smaller than the scissor.
  s.viewport_height = 1078;
  CHECK(ProveFullOverwrite(s).refusal == ElideRefusal::kScissor);
}

TEST_CASE("l108 elision: cuts per destination", "[l108]") {
  const uint32_t all = kElidePlaneDepth | kElidePlaneStencil | ElidePlaneColor(0);
  struct CutCase {
    uint32_t planes;
    bool depth;
    uint32_t color;
    bool stencil_ref;
    bool main;
    bool stencil;
  };
  const CutCase cases[] = {
      {all, false, 0, false, true, false},
      {all, false, 1, false, false, false},
      {ElidePlaneColor(2), false, 2, false, true, false},
      {all, true, 0, false, true, true},
      {all, true, 0, true, true, false},
      {kElidePlaneDepth, true, 0, false, true, false},
      {kElidePlaneDepth, true, 0, true, false, false},
      {kElidePlaneStencil, true, 0, false, false, true},
      {kElidePlaneStencil, true, 0, true, false, false},
      {0, true, 0, false, false, false},
  };
  for (const CutCase& c : cases) {
    const ElideCuts cuts = ElideCutsForDest(c.planes, c.depth, c.color, c.stencil_ref);
    INFO("planes " << c.planes << " depth " << c.depth << " colour " << c.color);
    CHECK(cuts.main == c.main);
    CHECK(cuts.stencil == c.stencil);
  }
}

TEST_CASE("l108 elision: counters and the line", "[l108]") {
  ElideCounters c;
  ElideCountDescriptor(c, ProveFullOverwrite(Clear()));
  ElideDrawState s = Clear();
  s.ps_kills = true;
  ElideCountDescriptor(c, ProveFullOverwrite(s));
  CHECK(c.draws == 2);
  CHECK(c.proven == 1);
  CHECK(c.proven_depth == 1);
  CHECK(c.proven_stencil == 1);
  CHECK(c.proven_color == 1);
  CHECK(c.refusals[size_t(ElideRefusal::kKill)] == 1);
  c.xfers = 5;
  c.xfers_cut = 4;
  c.xfers_whole = 3;
  c.samples = 1000;
  c.cut_color = 10;
  c.cut_depth = 20;
  c.cut_stencil = 30;
  c.stencil_passes = 16;
  c.checks = 2;
  c.ok = 2;
  CHECK(FormatElideLine("minute", 7, 60, true, false, c) ==
        "MCLA_XFER_ELIDE v=1 reason=minute seq=7 frames=60 on=1 verify=0 draws=2 proven=1 "
        "planes=depth:1,stencil:1,color:1 refuse=rect:0,memexport:0,msaa:0,scissor:0,vs:0,"
        "clip:0,coverage:0,kill:1,alpha_test:0,a2c:0,depth_func:0,stencil_func:0,write_mask:0,"
        "blend:0,memo:0 xfers=5 cut=4 whole=3 samples=1000 cut_samples=color:10,depth:20,"
        "stencil:30 st_passes=16 restored=0 check=n:2,ok:2,bad:0,lost:0");
}

}  // namespace
