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

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/draw_extent_rect.h>
#include <rex/graphics/util/transfer_elision.h>

#include <algorithm>
#include <array>
#include <cmath>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

namespace {

using rex::graphics::ComputeRectExtent;
using rex::graphics::ElideCeilDiv;
using rex::graphics::ElideCoverAxis;
using rex::graphics::ElideDiag;
using rex::graphics::ElideDrawState;
using rex::graphics::ElideStandardSampleOffsets;
using rex::graphics::ElideVertex;
using rex::graphics::ExtentBeyond;
using rex::graphics::ExtentBound;
using rex::graphics::ExtentCounters;
using rex::graphics::ExtentLengthTilesAt32bpp;
using rex::graphics::ExtentRefusal;
using rex::graphics::ExtentRowsFromBottom;
using rex::graphics::ExtentTilesBeyond;
using rex::graphics::FormatExtentLine;
using rex::graphics::ProveFullOverwrite;

ElideVertex Pixel(float x, float y) {
  ElideVertex v;
  v.position = true;
  v.x = x;
  v.y = y;
  v.z = 0.5f;
  v.w = 1.0f;
  return v;
}

// A clip-disabled, pre-divided rectangle list in guest pixels, mapped as
// draw_util::GetHostViewportInfo maps it with clipping off: an 8192-pixel
// guest viewport times the resolution scale, the half-pixel offset
// (pix_center D3D zero) and the window offset added before scaling, so
// host = scale * (guest + half + window).
ElideDrawState Rect(float x0, float y0, float x1, float y1, uint32_t scale, uint32_t msaa_log2,
                    bool half_pixel = true, int32_t window_y = 0) {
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
  const float half = half_pixel ? 0.5f : 0.0f;
  s.ndc_scale = {pixels_to_ndc, -pixels_to_ndc, 1.0f};
  s.ndc_offset = {(-4096.0f + half) * pixels_to_ndc,
                  -(-4096.0f + half + float(window_y)) * pixels_to_ndc, 0.0f};
  s.viewport_width = 8192 * scale;
  s.viewport_height = 8192 * scale;
  s.scissor_width = 960;
  s.scissor_height = 8192;
  s.scale_x = scale;
  s.scale_y = scale;
  s.msaa_log2 = msaa_log2;
  s.vertices = {Pixel(x0, y0), Pixel(x1, y0), Pixel(x0, y1)};
  s.z_enable = true;
  s.z_write = true;
  s.zfunc = 7;
  s.stencil_enable = true;
  s.stencil_func = 7;
  s.stencil_zpass = 2;
  s.stencil_write_mask = 0xFF;
  return s;
}

// The last host row (exclusive) holding a covered sample of any of the
// standard patterns, from the coverage arithmetic of the l109 proof
// (ElideCoverAxis), for a snapped bottom edge in 1/256 host pixel.
int64_t CoveredRowsEnd(int64_t bottom_snapped, uint32_t msaa_log2) {
  const auto offsets = ElideStandardSampleOffsets(msaa_log2);
  const auto axis =
      ElideCoverAxis(INT64_MIN / 4, bottom_snapped, 0, int64_t(1) << 20, offsets.y, offsets.count);
  int64_t end = 0;
  for (uint32_t i = 0; i < offsets.count; ++i) {
    end = std::max(end, axis.covered[i]);
  }
  return end;
}

TEST_CASE("l110 extent: rows of the game's clears (scale, MSAA, half-pixel, window)", "[l110]") {
  struct Row {
    float y0, y1;
    uint32_t scale;
    bool half;
    int32_t window_y;
    uint32_t host_rows;
    uint32_t guest_rows;
  };
  // The MCLA_XFER_REFUSE examples at scale 2 (r= host): 240x256, 960x528,
  // 960x1072, the edge strip 960..1024 x 0..512; and scales 1 and 3.
  const std::vector<Row> rows = {
      {-0.5f, 127.5f, 2, true, 0, 256, 128},      // r=0,0,240,256
      {-0.5f, 263.5f, 2, true, 0, 528, 264},      // r=0,0,960,528
      {-0.5f, 535.5f, 2, true, 0, 1072, 536},     // r=0,0,960,1072
      {-0.5f, 255.5f, 2, true, 0, 512, 256},      // r=960,0,1024,512
      {-0.5f, 527.5f, 1, true, 0, 528, 528},      // scale 1
      {-0.5f, 527.5f, 3, true, 0, 1584, 528},     // scale 3
      {0.0f, 528.0f, 2, false, 0, 1056, 528},     // no half-pixel offset
      {-0.5f, 527.75f, 2, true, 0, 1057, 529},    // bottom inside a host pixel: outward
      {-0.5f, 527.6f, 3, true, 0, 1585, 529},     // 1584.3 host -> 1585 -> guest 529
      {319.5f, 539.5f, 2, true, -320, 440, 220},  // second tile (window offset -320)
      {-10.5f, -5.5f, 2, true, 0, 0, 1},          // above the render target: at least 1 row
  };
  for (const Row& r : rows) {
    for (uint32_t msaa = 0; msaa <= 2; ++msaa) {
      const ExtentBound b =
          ComputeRectExtent(Rect(-0.5f, r.y0, 239.5f, r.y1, r.scale, msaa, r.half, r.window_y));
      INFO("y1=" << r.y1 << " scale=" << r.scale << " msaa=" << msaa);
      CHECK(b.refusal == ExtentRefusal::kNone);
      CHECK(b.host_rows == r.host_rows);
      CHECK(b.guest_rows == r.guest_rows);
      // No covered sample at or below the bound.
      CHECK(CoveredRowsEnd(b.bottom_hi, msaa) <= int64_t(b.host_rows));
    }
  }
}

TEST_CASE("l110 extent: snapping and the top-left rule at the bottom edge", "[l110]") {
  // Bottom edges at every 1/64 host pixel around host row 1056 (scale 1-3):
  // the bound never cuts a covered sample, and is never more than one host
  // pixel beyond the exact edge.
  for (uint32_t scale = 1; scale <= 3; ++scale) {
    for (int32_t step = -128; step <= 128; ++step) {
      const float host_bottom = 1056.0f + float(step) / 64.0f;
      const float guest_bottom = host_bottom / float(scale) - 0.5f;
      const ElideDrawState s = Rect(-0.5f, -0.5f, 959.5f, guest_bottom, scale, 2);
      const ExtentBound b = ComputeRectExtent(s);
      REQUIRE(b.refusal == ExtentRefusal::kNone);
      INFO("scale=" << scale << " step=" << step);
      for (uint32_t msaa = 0; msaa <= 2; ++msaa) {
        CHECK(CoveredRowsEnd(b.bottom_hi, msaa) <= int64_t(b.host_rows));
      }
      CHECK(double(b.host_rows) + 1.0 / 256.0 >= double(b.bottom));
      CHECK(double(b.host_rows) < double(b.bottom) + 1.01);
      CHECK(uint64_t(b.guest_rows) * scale >= b.host_rows);
      CHECK(uint64_t(b.guest_rows - 1) * scale < b.host_rows);
    }
  }
  // An edge exactly on a host row: that row is not touched (exclusive).
  ExtentBound b = ComputeRectExtent(Rect(-0.5f, -0.5f, 959.5f, 527.5f, 2, 0));
  CHECK(b.bottom == 1056.0f);
  CHECK(b.bottom_hi == 1056 * 256);
  CHECK(b.host_rows == 1056);
  // 1/256 host pixel beyond: one more row.
  b = ComputeRectExtent(Rect(-0.5f, -0.5f, 959.5f, 527.5f + 1.0f / 512.0f, 2, 0));
  CHECK(b.host_rows == 1057);
  CHECK(b.guest_rows == 529);
  // Within the CPU / GPU rounding (1/2048 host pixel): the snapped edge is
  // 1056 or 1056 + 1/256 only through the rounding range; still 1056 rows.
  b = ComputeRectExtent(Rect(-0.5f, -0.5f, 959.5f, 527.5f + 1.0f / 4096.0f, 2, 0));
  CHECK(b.host_rows == 1056);
}

TEST_CASE("l110 extent: rows helper and clamps", "[l110]") {
  uint32_t host = 0;
  uint32_t guest = 0;
  struct Row {
    int64_t bottom_hi;
    uint32_t scale;
    uint32_t host, guest;
  };
  const std::vector<Row> rows = {
      {0, 1, 0, 1},
      {1, 1, 1, 1},
      {256, 1, 1, 1},
      {257, 1, 2, 2},
      {256 * 1056, 2, 1056, 528},
      {256 * 1057, 2, 1057, 529},
      {256 * 1585, 3, 1585, 529},
      {-1000, 2, 0, 1},
      {int64_t(1) << 40, 1, 1u << 24, 1u << 24},
      {256 * 10, 0, 10, 10},  // scale 0 treated as 1
  };
  for (const Row& r : rows) {
    ExtentRowsFromBottom(r.bottom_hi, r.scale, host, guest);
    INFO("bottom_hi=" << r.bottom_hi << " scale=" << r.scale);
    CHECK(host == r.host);
    CHECK(guest == r.guest);
  }
}

TEST_CASE("l110 extent: corner order and agreement with the l109 proof", "[l110]") {
  ElideDrawState s = Rect(-0.5f, -0.5f, 239.5f, 127.5f, 2, 2);
  const ExtentBound a = ComputeRectExtent(s);
  REQUIRE(a.refusal == ExtentRefusal::kNone);
  const std::vector<std::array<ElideVertex, 3>> orders = {
      {Pixel(239.5f, 127.5f), Pixel(-0.5f, 127.5f), Pixel(239.5f, -0.5f)},
      {Pixel(-0.5f, 127.5f), Pixel(239.5f, -0.5f), Pixel(-0.5f, -0.5f)},
      {Pixel(239.5f, -0.5f), Pixel(239.5f, 127.5f), Pixel(-0.5f, 127.5f)},
  };
  for (const auto& order : orders) {
    s.vertices = order;
    const ExtentBound b = ComputeRectExtent(s);
    CHECK(b.refusal == ExtentRefusal::kNone);
    CHECK(b.host_rows == a.host_rows);
    CHECK(b.bottom_hi == a.bottom_hi);
  }
  // The same host edges as the proof's diagnostics (the same mapping).
  s = Rect(-0.5f, 3.25f, 239.5f, 127.75f, 2, 2);
  s.scissor_height = 128;
  ElideDiag diag;
  ProveFullOverwrite(s, &diag);
  REQUIRE(diag.valid_edges);
  const ExtentBound c = ComputeRectExtent(s);
  CHECK(c.bottom == diag.bottom);
  CHECK(c.top == diag.top);
  // The pixel stage does not matter: kill, tests, blending.
  s = Rect(-0.5f, -0.5f, 239.5f, 127.5f, 2, 2);
  s.ps_kills = true;
  s.alpha_test = true;
  s.zfunc = 3;
  s.stencil_func = 2;
  s.memexport = true;
  CHECK(ComputeRectExtent(s).refusal == ExtentRefusal::kNone);
  CHECK(ComputeRectExtent(s).host_rows == a.host_rows);
}

TEST_CASE("l110 extent: refusals", "[l110]") {
  struct Row {
    const char* name;
    void (*mutate)(ElideDrawState&);
    ExtentRefusal expected;
  };
  const std::vector<Row> rows = {
      {"not a rectangle list", [](ElideDrawState& s) { s.rectangle_list = false; },
       ExtentRefusal::kRect},
      {"indexed", [](ElideDrawState& s) { s.auto_index = false; }, ExtentRefusal::kRect},
      {"6 vertices", [](ElideDrawState& s) { s.vertex_count = 6; }, ExtentRefusal::kRect},
      {"tessellated", [](ElideDrawState& s) { s.tessellated = true; }, ExtentRefusal::kRect},
      {"clipping on", [](ElideDrawState& s) { s.clip_disable = false; }, ExtentRefusal::kClip},
      {"texture fetch", [](ElideDrawState& s) { s.vs_interpretable = false; },
       ExtentRefusal::kTfetch},
      {"no position", [](ElideDrawState& s) { s.vertices[1].position = false; },
       ExtentRefusal::kVs},
      {"vertex kill", [](ElideDrawState& s) { s.vertices[2].killed = true; }, ExtentRefusal::kVs},
      {"W zero", [](ElideDrawState& s) { s.vertices[0].w = 0.0f; }, ExtentRefusal::kVs},
      {"W negative (reciprocal)",
       [](ElideDrawState& s) {
         s.w_not_reciprocal = false;
         for (auto& v : s.vertices) {
           v.w = -1.0f;
         }
       },
       ExtentRefusal::kVs},
      {"W unequal",
       [](ElideDrawState& s) {
         s.xy_divided = false;
         s.vertices[1].w = 2.0f;
       },
       ExtentRefusal::kVs},
      {"not finite",
       [](ElideDrawState& s) { s.vertices[2].y = std::numeric_limits<float>::infinity(); },
       ExtentRefusal::kVs},
      {"NaN", [](ElideDrawState& s) { s.vertices[0].x = std::nanf(""); }, ExtentRefusal::kVs},
      {"triangle (not corners)", [](ElideDrawState& s) { s.vertices[2] = Pixel(100.0f, 60.0f); },
       ExtentRefusal::kCorners},
      {"duplicate corner", [](ElideDrawState& s) { s.vertices[2] = s.vertices[0]; },
       ExtentRefusal::kCorners},
      {"degenerate (a line)",
       [](ElideDrawState& s) {
         s.vertices = {Pixel(-0.5f, 10.0f), Pixel(239.5f, 10.0f), Pixel(-0.5f, 10.0f)};
       },
       ExtentRefusal::kCorners},
  };
  for (const Row& r : rows) {
    ElideDrawState s = Rect(-0.5f, -0.5f, 239.5f, 127.5f, 2, 2);
    r.mutate(s);
    INFO(r.name);
    CHECK(ComputeRectExtent(s).refusal == r.expected);
  }
  // Clip-space positions with an equal W (not pre-divided) are accepted.
  ElideDrawState s = Rect(-0.5f, -0.5f, 239.5f, 127.5f, 2, 2);
  s.xy_divided = false;
  for (auto& v : s.vertices) {
    v.x *= 4.0f;
    v.y *= 4.0f;
    v.w = 4.0f;
  }
  const ExtentBound b = ComputeRectExtent(s);
  CHECK(b.refusal == ExtentRefusal::kNone);
  CHECK(b.host_rows == 256);
}

TEST_CASE("l110 extent: ownership-range arithmetic", "[l110]") {
  // As RenderTargetCache::Update: rows of 16 sample rows, 2 per pixel at
  // 2x / 4x, times the pitch.
  struct Len {
    uint32_t height, msaa_log2, pitch, tiles;
  };
  const std::vector<Len> lens = {
      {528, 0, 12, 33 * 12}, {528, 1, 12, 66 * 12},  {528, 2, 6, 66 * 6}, {264, 2, 24, 33 * 24},
      {128, 2, 4, 16 * 4},   {129, 2, 4, 17 * 4},    {1, 0, 12, 12},      {1, 2, 12, 12},
      {0, 2, 12, 0},         {8192, 2, 4, 1024 * 4},
  };
  for (const Len& l : lens) {
    INFO("height=" << l.height << " msaa=" << l.msaa_log2 << " pitch=" << l.pitch);
    CHECK(ExtentLengthTilesAt32bpp(l.height, l.msaa_log2, l.pitch) == l.tiles);
  }
  struct Beyond {
    uint32_t start, end, base, length;
    uint32_t out_start, out_tiles;
  };
  const std::vector<Beyond> beyond = {
      {100, 150, 100, 60, 0, 0},      // inside the bound
      {100, 200, 100, 60, 160, 40},   // straddles: the tail is left out
      {200, 260, 100, 60, 200, 60},   // wholly beyond: dropped
      {160, 260, 100, 60, 160, 100},  // starts exactly at the bound
      {0, 52, 2000, 60, 12, 40},      // wrapped part: relative 48..100
      {2000, 2048, 2000, 30, 2030, 18}, {0, 52, 2000, 200, 0, 0}, {5, 5, 0, 1, 0, 0},  // empty
      {300, 400, 2348, 60, 360, 40},  // base above the EDRAM size is wrapped
  };
  for (const Beyond& c : beyond) {
    INFO("start=" << c.start << " end=" << c.end << " base=" << c.base << " len=" << c.length);
    const ExtentBeyond r = ExtentTilesBeyond(c.start, c.end, c.base, c.length);
    CHECK(r.tiles == c.out_tiles);
    if (c.out_tiles) {
      CHECK(r.start == c.out_start);
    }
  }
  // The 240x256 host clear (guest 120x128, 4x, pitch 4 tiles) inside a
  // source extent of 320x1024 host rows (guest 512 rows): 64 of 256 tile rows
  // are claimed, 192 x 4 tiles stay with the previous owner.
  const uint32_t old_len = ExtentLengthTilesAt32bpp(512, 2, 4);
  const uint32_t new_len = ExtentLengthTilesAt32bpp(128, 2, 4);
  CHECK(old_len == 256);
  CHECK(new_len == 64);
  CHECK(ExtentTilesBeyond(288, 288 + old_len, 288, new_len).tiles == 192);
}

TEST_CASE("l110 extent: MCLA_XFER_EXTENT line", "[l110]") {
  ExtentCounters c;
  c.considered = 40;
  c.bounded = 30;
  c.refusals[size_t(ExtentRefusal::kClip)] = 5;
  c.refusals[size_t(ExtentRefusal::kTfetch)] = 2;
  c.refusals[size_t(ExtentRefusal::kNoGain)] = 3;
  c.rows_before = 30 * 8192;
  c.rows_after = 30 * 264;
  c.xfers = 50;
  c.xfers_shrunk = 20;
  c.xfers_dropped = 25;
  c.samples = 1000000;
  c.saved_color = 1;
  c.saved_depth = 600000;
  c.saved_stencil = 600000;
  c.stencil_passes_dropped = 200;
  c.checks = 30;
  c.ok = 30;
  CHECK(FormatExtentLine("minute", 3, 2563, false, true, c) ==
        "MCLA_XFER_EXTENT v=1 reason=minute seq=3 frames=2563 on=0 verify=1 considered=40 "
        "bounded=30 refuse=rect:0,clip:5,tfetch:2,vs:0,corners:0,nogain:3 "
        "rows=before:245760,after:7920 xfers=50 shrunk=20 dropped=25 samples=1000000 "
        "saved=color:1,depth:600000,stencil:600000 st_passes_dropped=200 "
        "check=n:30,ok:30,bad:0,lost:0");
}

}  // namespace
