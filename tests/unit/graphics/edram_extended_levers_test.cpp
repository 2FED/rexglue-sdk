/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - l123 the l108 / l110 / l112-l114 / l118 levers
 *              at the runtime EDRAM tile count, and the tall host render
 *              target on demand (extended EDRAM, gpu_edram_extended)
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/registers.h>
#include <rex/graphics/util/cp_l101_levers.h>
#include <rex/graphics/util/draw_extent_rect.h>
#include <rex/graphics/util/edram_extended.h>
#include <rex/graphics/util/extent_below_audit.h>
#include <rex/graphics/util/rt_memo2.h>
#include <rex/graphics/xenos.h>

#include <algorithm>
#include <cstdint>
#include <iterator>
#include <string>
#include <vector>

namespace {

namespace edram_ext = rex::graphics::edram_ext;
namespace reg = rex::graphics::reg;
namespace xenos = rex::graphics::xenos;
using rex::graphics::BelowChainExact;
using rex::graphics::BelowKind;
using rex::graphics::BelowRead;
using rex::graphics::ExtentBelowAudit;
using rex::graphics::ExtentBeyond;
using rex::graphics::ExtentTilesBeyond;
using rex::graphics::FormatBelowKey;
using rex::graphics::kBelowKeyBaseBit11Shift;
using rex::graphics::kBelowKeyTallShift;
using rex::graphics::kBelowResolveReader;
using rex::graphics::MakeBelowBaseReader;
using rex::graphics::MakeBelowKey;
using rex::graphics::ProjectRtUpdateInputs;
using rex::graphics::RtCensusCounters;
using rex::graphics::RtInput;
using rex::graphics::RtUpdateInputs;
using rex::graphics::CountRtInputCensus;

constexpr uint32_t kStd = xenos::kEdramTileCount;          // 2048
constexpr uint32_t kExt = xenos::kEdramTileCountExtended;  // 4096

// The l114 MakeBelowKey, verbatim (the standard-mode reference).
uint32_t MakeBelowKeyL114(uint32_t base, uint32_t pitch, uint32_t msaa_log2, bool is_depth,
                          uint32_t format) {
  return (base & 0x7FF) | ((pitch & 0xFF) << 11) | ((msaa_log2 & 3) << 19) |
         (uint32_t(is_depth) << 21) | ((format & 0xF) << 22);
}

// Brute force for ExtentTilesBeyond: the tiles t of [start, end) whose offset
// from base (mod tile_count) is at least length, for a transfer not crossing
// the base (as every transfer into a render target: it lies inside the
// render target's range from its base).
ExtentBeyond BeyondReference(uint32_t start, uint32_t end, uint32_t base, uint32_t length,
                             uint32_t tile_count) {
  ExtentBeyond r;
  bool first = true;
  for (uint32_t t = start; t < end; ++t) {
    const uint32_t rel = (t - base) & (tile_count - 1);
    if (rel >= length) {
      if (first) {
        r.start = t;
        first = false;
      }
      ++r.tiles;
    }
  }
  return r;
}

uint64_t LiveTiles(const ExtentBelowAudit& a) {
  uint64_t tiles = 0;
  for (const auto& e : a.entries()) {
    tiles += e.second.end - e.second.start;
  }
  return tiles;
}

// The guest's one-tile layout (l122 owner contract): 1280x720 2x, pitch 16.
constexpr uint32_t kGuestPitch = 16;
constexpr uint32_t kGuestDepthBase = 0;
constexpr uint32_t kGuestColorBase = 1472;  // RB_COLOR_INFO base 0x5C0
constexpr uint32_t kGuestLength = 1472;

// A scene draw for the memo projection (as rt_memo2_test.cpp SceneDraw).
RtUpdateInputs SceneDraw(uint32_t color_info, uint32_t depth_info) {
  RtUpdateInputs in;
  in[RtInput::kRasterizationDone] = 1;
  reg::RB_DEPTHCONTROL dc;
  dc.value = 0;
  dc.z_enable = 1;
  dc.z_write_enable = 1;
  in[RtInput::kNormalizedDepthControl] = dc.value;
  in[RtInput::kNormalizedColorMask] = 0xF;
  reg::RB_SURFACE_INFO surface;
  surface.value = 0;
  surface.surface_pitch = 1280;
  surface.msaa_samples = xenos::MsaaSamples::k2X;
  in[RtInput::kRbSurfaceInfo] = surface.value;
  in[RtInput::kRbDepthInfo] = depth_info;
  in[RtInput::kRbColorInfo0] = color_info;
  in[RtInput::kPaScWindowScissorBr] = (720u << 16) | 1280u;
  in[RtInput::kPaScScreenScissorBr] = (720u << 16) | 1280u;
  in[RtInput::kPaClClipCntl] = 0;
  in[RtInput::kPaClVteCntl] = 0x3F;
  in[RtInput::kPaClVportYScale] = 0xC3B40000u;
  in[RtInput::kPaClVportYOffset] = 0x43B40000u;
  in.vertex_shader = 0x1000;
  return in;
}

}  // namespace

// ---------------------------------------------------------------------------
// The tall host render target on demand (cache.cpp Update / resolve clear).
// ---------------------------------------------------------------------------

TEST_CASE("l123 standard-height render target covers the standard EDRAM", "[edram_extended]") {
  // Every pitch a key can hold (8 bits): the standard height (before the
  // clamps) reaches the next 2048-tile period, the tall one the next 4096.
  for (uint32_t pitch = 1; pitch < 256; ++pitch) {
    const uint32_t std_rows = edram_ext::RenderTargetTileRows(pitch, kStd);
    const uint32_t ext_rows = edram_ext::RenderTargetTileRows(pitch, kExt);
    CHECK(edram_ext::RenderTargetCoveredTiles(std_rows, pitch, false) >= kStd);
    CHECK(edram_ext::RenderTargetCoveredTiles(ext_rows, pitch, false) >= kExt);
    // 64bpp: twice the tiles per row, so the standard height already covers
    // the whole extended EDRAM (never tall).
    CHECK(edram_ext::RenderTargetCoveredTiles(std_rows, pitch, true) >= kExt);
    CHECK(ext_rows >= std_rows);
  }
}

TEST_CASE("l123 NeedsTallRenderTarget thresholds", "[edram_extended]") {
  const uint32_t std_rows = edram_ext::RenderTargetTileRows(kGuestPitch, kStd);  // 128
  const uint32_t ext_rows = edram_ext::RenderTargetTileRows(kGuestPitch, kExt);  // 256
  REQUIRE(std_rows == 128);
  REQUIRE(ext_rows == 256);
  REQUIRE(edram_ext::RenderTargetCoveredTiles(std_rows, kGuestPitch, false) == 2048);
  CHECK(!edram_ext::NeedsTallRenderTarget(0, std_rows, ext_rows, kGuestPitch, false));
  CHECK(!edram_ext::NeedsTallRenderTarget(kGuestLength, std_rows, ext_rows, kGuestPitch, false));
  CHECK(!edram_ext::NeedsTallRenderTarget(2048, std_rows, ext_rows, kGuestPitch, false));
  CHECK(edram_ext::NeedsTallRenderTarget(2049, std_rows, ext_rows, kGuestPitch, false));
  CHECK(edram_ext::NeedsTallRenderTarget(4096, std_rows, ext_rows, kGuestPitch, false));
  // 64bpp: the standard render target covers 4096 tiles.
  CHECK(!edram_ext::NeedsTallRenderTarget(4096, std_rows, ext_rows, kGuestPitch, true));
  // Both heights clamped to the same rows: never tall.
  CHECK(!edram_ext::NeedsTallRenderTarget(4096, 100, 100, kGuestPitch, false));
  // A pitch that does not divide 2048 (padding rows): the threshold is the
  // covered tiles, not 2048.
  const uint32_t p = 24;  // 1920 / 80 at 1x
  const uint32_t r = edram_ext::RenderTargetTileRows(p, kStd);  // ceil(2048 / 24) = 86
  REQUIRE(r == 86);
  CHECK(!edram_ext::NeedsTallRenderTarget(86 * 24, r, edram_ext::RenderTargetTileRows(p, kExt), p,
                                          false));
  CHECK(edram_ext::NeedsTallRenderTarget(86 * 24 + 1, r, edram_ext::RenderTargetTileRows(p, kExt),
                                         p, false));
}

TEST_CASE("l123 guest one-tile layout stays at the standard height", "[edram_extended]") {
  // Depth [0, 1472) and colour [1472, 2944): both claims end 1472 tiles after
  // their base, inside the standard render target (2048 tiles at pitch 16),
  // so no tall render target is created although the colour extends past
  // tile 2047.
  const uint32_t std_rows = edram_ext::RenderTargetTileRows(kGuestPitch, kStd);
  const uint32_t ext_rows = edram_ext::RenderTargetTileRows(kGuestPitch, kExt);
  CHECK(!edram_ext::NeedsTallRenderTarget(kGuestLength, std_rows, ext_rows, kGuestPitch, false));
  edram_ext::TileExtent extents[2];
  const uint32_t n =
      edram_ext::SplitWrappedRange(kGuestColorBase, 0, kGuestLength, kExt, extents);
  REQUIRE(n == 1);
  CHECK(edram_ext::HighestTileOfExtents(extents, n) == 2943);
  CHECK(edram_ext::EdramUseBucket(2943) == 11);
  const uint32_t nd = edram_ext::SplitWrappedRange(kGuestDepthBase, 0, kGuestLength, kExt, extents);
  CHECK(edram_ext::HighestTileOfExtents(extents, nd) == 1471);
}

TEST_CASE("l123 highest tile and log bucket", "[edram_extended]") {
  edram_ext::TileExtent extents[2];
  // A wrap at 4096: [3900, 4096) and [0, 204).
  uint32_t n = edram_ext::SplitWrappedRange(3900, 0, 400, kExt, extents);
  REQUIRE(n == 2);
  CHECK(edram_ext::HighestTileOfExtents(extents, n) == 4095);
  // The same at 2048 (standard): highest below 2048.
  n = edram_ext::SplitWrappedRange(1900, 0, 400, kStd, extents);
  REQUIRE(n == 2);
  CHECK(edram_ext::HighestTileOfExtents(extents, n) == 2047);
  CHECK(edram_ext::HighestTileOfExtents(extents, 0) == 0);
  CHECK(edram_ext::EdramUseBucket(0) == 0);
  CHECK(edram_ext::EdramUseBucket(255) == 0);
  CHECK(edram_ext::EdramUseBucket(256) == 1);
  CHECK(edram_ext::EdramUseBucket(2047) == 7);
  CHECK(edram_ext::EdramUseBucket(4095) == 15);
}

// ---------------------------------------------------------------------------
// l110: ExtentTilesBeyond at the runtime tile count.
// ---------------------------------------------------------------------------

TEST_CASE("l123 ExtentTilesBeyond default equals 2048", "[edram_extended]") {
  for (uint32_t base = 0; base < kStd; base += 97) {
    for (uint32_t start = 0; start < kStd; start += 131) {
      for (uint32_t len = 0; len <= kStd; len += 257) {
        const uint32_t end = std::min(kStd, start + 300);
        const ExtentBeyond a = ExtentTilesBeyond(start, end, base, len);
        const ExtentBeyond b = ExtentTilesBeyond(start, end, base, len, kStd);
        CHECK(a.start == b.start);
        CHECK(a.tiles == b.tiles);
      }
    }
  }
}

TEST_CASE("l123 ExtentTilesBeyond matches brute force at both counts", "[edram_extended]") {
  for (const uint32_t count : {kStd, kExt}) {
    for (uint32_t base = 0; base < count; base += 211) {
      for (uint32_t start = 0; start < count; start += 173) {
        for (uint32_t n = 1; n <= 700; n += 233) {
          const uint32_t end = std::min(count, start + n);
          if (start < base && base < end) {
            continue;  // a transfer never crosses its render target's base
          }
          for (uint32_t len = 0; len <= count; len += 389) {
            const ExtentBeyond got = ExtentTilesBeyond(start, end, base, len, count);
            const ExtentBeyond want = BeyondReference(start, end, base, len, count);
            CHECK(got.tiles == want.tiles);
            if (want.tiles) {
              CHECK(got.start == want.start);
            }
          }
        }
      }
    }
  }
  // The guest colour range past tile 2047: bound to 600 tiles from 1472
  // (up to tile 2072), a transfer [2048, 2400) is beyond from 2072 on.
  const ExtentBeyond r = ExtentTilesBeyond(2048, 2400, kGuestColorBase, 600, kExt);
  CHECK(r.start == 2072);
  CHECK(r.tiles == 328);
  // Wrapped at 4096: base 3500, length 600, transfer [0, 100) is at offsets
  // 596..695: tiles 4..99 are beyond.
  const ExtentBeyond w = ExtentTilesBeyond(0, 100, 3500, 600, kExt);
  CHECK(w.start == 4);
  CHECK(w.tiles == 96);
}

// ---------------------------------------------------------------------------
// l112-l114: the below audit at the runtime tile count, 12-bit key bases.
// ---------------------------------------------------------------------------

TEST_CASE("l123 below keys: standard unchanged, bit 11 and tall", "[edram_extended]") {
  for (uint32_t base = 0; base < kStd; base += 37) {
    CHECK(MakeBelowKey(base, 16, 1, false, 3) == MakeBelowKeyL114(base, 16, 1, false, 3));
    CHECK(MakeBelowKey(base, 2, 2, true, 1) == MakeBelowKeyL114(base, 2, 2, true, 1));
    CHECK((MakeBelowBaseReader(base) & ~kBelowResolveReader) == (base & 0x7FF));
  }
  CHECK(FormatBelowKey(MakeBelowKey(1008, 12, 1, false, 3)) == "c3m2p12b1008");
  CHECK(FormatBelowKey(MakeBelowBaseReader(945)) == "res@b945");
  // Extended: bit 11 at bit 26, the 12-bit base printed.
  const uint32_t color = MakeBelowKey(2944, 16, 1, false, 0);
  CHECK(((color >> kBelowKeyBaseBit11Shift) & 1) == 1);
  CHECK((color & 0x7FF) == (2944 & 0x7FF));
  CHECK(FormatBelowKey(color) == "c0m2p16b2944");
  CHECK(FormatBelowKey(MakeBelowBaseReader(2500)) == "res@b2500");
  CHECK(FormatBelowKey(kBelowResolveReader | color) == "res@c0m2p16b2944");
  // A tall render target's raw key (RenderTargetKey bit 27).
  const uint32_t tall = color | (1u << kBelowKeyTallShift);
  CHECK(FormatBelowKey(tall) == "c0m2p16b2944t");
  // Neither bit changes the kind: a tall and a standard render target of the
  // same surface are one kind (the chain through either is exact).
  CHECK(BelowKind(tall) == BelowKind(MakeBelowKey(0, 16, 1, false, 0)));
  CHECK(BelowChainExact(tall, color, MakeBelowKey(5, 3, 0, true, 1)));
  CHECK(tall != color);
}

TEST_CASE("l123 below audit wraps at its tile count", "[edram_extended]") {
  const uint32_t clearer = MakeBelowKey(0, 16, 1, true, 0);
  const uint32_t owner = MakeBelowKey(kGuestColorBase, 16, 1, false, 0);
  // Default and standard: 2048.
  ExtentBelowAudit s;
  CHECK(s.tile_count() == kStd);
  s.Leave(1900, 400, clearer, owner);
  REQUIRE(s.entries().size() == 2);
  CHECK(s.entries().begin()->second.start == 0);
  CHECK(s.entries().begin()->second.end == 252);
  CHECK(std::prev(s.entries().end())->second.start == 1900);
  CHECK(std::prev(s.entries().end())->second.end == 2048);
  // Extended: the same range does not wrap; a range past tile 2047 stays.
  ExtentBelowAudit e;
  e.SetTileCount(kExt);
  e.Leave(1900, 400, clearer, owner);
  REQUIRE(e.entries().size() == 1);
  CHECK(e.entries().begin()->second.start == 1900);
  CHECK(e.entries().begin()->second.end == 2300);
  e.Leave(3900, 400, clearer, owner);
  CHECK(LiveTiles(e) == 800);
  CHECK(e.entries().count(3900) == 1);
  CHECK(e.entries().count(0) == 1);
  CHECK(e.entries().at(0).end == 204);
  // Reset keeps the tile count.
  e.Reset();
  CHECK(e.tile_count() == kExt);
  CHECK(e.empty());
}

TEST_CASE("l123 below audit claim and resolve past tile 2047", "[edram_extended]") {
  const uint32_t clearer = MakeBelowKey(kGuestColorBase, 16, 1, false, 0);
  const uint32_t owner = MakeBelowKey(2048, 16, 1, true, 0);
  ExtentBelowAudit a;
  a.SetTileCount(kExt);
  // The bound leaves [2400, 2944) of the guest colour with another owner
  // (real: deferred claims on, exact).
  a.Leave(2400, 544, clearer, owner, true);
  REQUIRE(a.HasReal());
  // A resolve of the colour reading rows 0..91 of pitch 16 from 1472
  // (row 58 onwards lies in the left range): the deferred claim is completed
  // over the tiles read, with the base-only reader at 12 bits.
  std::vector<rex::graphics::BelowCompletion> completions;
  a.OnResolve(kGuestColorBase, 16, 92, 16, &completions);
  REQUIRE(completions.size() == 1);
  CHECK(completions[0].clearer == clearer);
  CHECK(completions[0].owner == owner);
  CHECK(completions[0].start == 2400);
  CHECK(completions[0].end == 2944);
  CHECK(a.empty());
  const auto events = a.TakeResolveEvents();
  REQUIRE(events.size() == 1);
  CHECK(events[0].reader == MakeBelowBaseReader(kGuestColorBase));
  CHECK(FormatBelowKey(events[0].reader) == "res@b1472");
  // A claim by a third render target over a wrapped range at 4096.
  ExtentBelowAudit b;
  b.SetTileCount(kExt);
  b.Leave(4000, 200, clearer, owner);
  b.OnClaim(MakeBelowKey(3, 4, 0, false, 1), 4090, 20, false);
  // [4090, 4096) and [0, 14): 6 + 14 tiles of the left [4000, 4096) + [0, 104).
  CHECK(b.window().reads[size_t(BelowRead::kTransfer)] == 2);
  CHECK(b.window().read_tiles[size_t(BelowRead::kTransfer)] == 20);
}

// ---------------------------------------------------------------------------
// l118: the memo projection keeps base bit 11 in the extended mode.
// ---------------------------------------------------------------------------

TEST_CASE("l123 memo2 projection with base bit 11", "[edram_extended]") {
  const uint32_t color_5c0 = 0x5C0;                     // base 1472
  const uint32_t color_dc0 = 0x5C0 | (1u << 11);        // base 1472 + 2048 = 3520
  const uint32_t depth_0 = 0;
  const uint32_t depth_800 = 1u << 11;                  // base 2048
  const RtUpdateInputs a = SceneDraw(color_5c0, depth_0);
  const RtUpdateInputs b = SceneDraw(color_dc0, depth_0);
  const RtUpdateInputs c = SceneDraw(color_5c0, depth_800);
  // Standard (the default argument): bit 11 is ignored, as l118 (Update
  // reads 11 bits there).
  CHECK(ProjectRtUpdateInputs(a) == ProjectRtUpdateInputs(a, false));
  CHECK(ProjectRtUpdateInputs(a) == ProjectRtUpdateInputs(b));
  CHECK(ProjectRtUpdateInputs(a) == ProjectRtUpdateInputs(c));
  // Extended: Update reads 12 bits, so the projections differ.
  CHECK(!(ProjectRtUpdateInputs(a, true) == ProjectRtUpdateInputs(b, true)));
  CHECK(!(ProjectRtUpdateInputs(a, true) == ProjectRtUpdateInputs(c, true)));
  // Projection keeps exactly the 12-bit base (and is idempotent).
  reg::RB_COLOR_INFO color;
  color.value = ProjectRtUpdateInputs(b, true)[RtInput::kRbColorInfo0];
  CHECK(color.GetColorBase(kExt) == 3520);
  CHECK(color.GetColorBase(kStd) == 1472);
  const RtUpdateInputs pb = ProjectRtUpdateInputs(b, true);
  CHECK(ProjectRtUpdateInputs(pb, true) == pb);
  // Without bit 11 the extended projection equals the standard one.
  CHECK(ProjectRtUpdateInputs(a, true) == ProjectRtUpdateInputs(a, false));
  // The census: a bit-11 change is relevant only in the extended mode.
  RtCensusCounters cs;
  CountRtInputCensus(a, b, cs);
  CHECK(cs.compared == 1);
  CHECK(cs.rescued == 1);
  RtCensusCounters ce;
  CountRtInputCensus(a, b, ce, true);
  CHECK(ce.compared == 1);
  CHECK(ce.rescued == 0);
}
