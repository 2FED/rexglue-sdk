/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - l122 extended EDRAM (opt-in gpu_edram_extended;
 *              idea and resolve wrap ported from Xenia Canary 4ae7c9f5,
 *              BSD-3-Clause)
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/util/edram_extended.h>
#include <rex/graphics/util/transfer_census.h>
#include <rex/graphics/xenos.h>

#include <algorithm>
#include <cstdint>

namespace {

namespace edram_ext = rex::graphics::edram_ext;
namespace reg = rex::graphics::reg;
namespace xenos = rex::graphics::xenos;
using rex::graphics::XferRecord;
using rex::graphics::XferRtDesc;
using rex::graphics::XferSignatureKey;
using rex::graphics::draw_util::ResolveCoordinateInfo;
using rex::graphics::draw_util::ResolveEdramInfo;

constexpr uint32_t kStd = xenos::kEdramTileCount;          // 2048
constexpr uint32_t kExt = xenos::kEdramTileCountExtended;  // 4096

// The l121 ChangeOwnership / WouldOwnershipChangeRequireTransfers split,
// verbatim, as the reference for SplitWrappedRange in the standard mode.
uint32_t L121Split(uint32_t base, uint32_t rel, uint32_t length, edram_ext::TileExtent* out) {
  if (!length) {
    return 0;
  }
  uint32_t start_tiles = (base + rel) & (kStd - 1);
  uint32_t end_tiles = start_tiles + length;
  uint32_t n = 0;
  out[n++] = {start_tiles, std::min(end_tiles, kStd)};
  if (end_tiles > kStd) {
    out[n++] = {0, std::min(end_tiles & (kStd - 1), start_tiles)};
  }
  return n;
}

// The l121 DumpOffsets bitfield layout.
union L121DumpOffsets {
  uint32_t offsets;
  struct {
    uint32_t dispatch_first_tile : xenos::kEdramBaseTilesBits + 1;
    uint32_t source_base_tiles : xenos::kEdramBaseTilesBits;
  };
};

// The l121 TransferAddressConstant::source_to_dest field.
struct L121SourceToDest {
  int32_t source_to_dest : xenos::kEdramBaseTilesBits + 1;
};

}  // namespace

TEST_CASE("edram_ext constants", "[graphics][edram_extended]") {
  REQUIRE(kStd == 2048);
  REQUIRE(kExt == 4096);
  REQUIRE(edram_ext::BaseTilesBits(kStd) == 11);
  REQUIRE(edram_ext::BaseTilesBits(kExt) == 12);
  REQUIRE(edram_ext::TileCountLog2(kStd) == 11);
  REQUIRE(edram_ext::TileCountLog2(kExt) == 12);
  REQUIRE(edram_ext::SizeBytes(kStd) == xenos::kEdramSizeBytes);
  REQUIRE(edram_ext::SizeBytes(kExt) == 2 * xenos::kEdramSizeBytes);
  REQUIRE_FALSE(edram_ext::IsExtended(kStd));
  REQUIRE(edram_ext::IsExtended(kExt));
  REQUIRE(edram_ext::IsSupportedTileCount(kStd));
  REQUIRE(edram_ext::IsSupportedTileCount(kExt));
  REQUIRE_FALSE(edram_ext::IsSupportedTileCount(8192));
}

TEST_CASE("edram_ext register base decoding with bits 11 and 12", "[graphics][edram_extended]") {
  // Bits 0-11 are the R400 base field; bit 12+ are padding / other fields.
  const uint32_t values[] = {0x000, 0x5C0, 0x7FF, 0x800, 0x9C0, 0xFFF,
                             0x1FFF, 0x15C0 | (6u << 16) | (5u << 20)};
  for (uint32_t v : values) {
    reg::RB_COLOR_INFO color;
    color.value = v;
    reg::RB_DEPTH_INFO depth;
    depth.value = v;
    // Standard: the pre-l122 11-bit field (bit 11 ignored).
    REQUIRE(color.GetColorBase(kStd) == uint32_t(color.color_base));
    REQUIRE(depth.GetDepthBase(kStd) == uint32_t(depth.depth_base));
    REQUIRE(color.GetColorBase(kStd) == (v & 0x7FF));
    REQUIRE(edram_ext::DecodeBaseFromRegister(v, kStd) == (v & 0x7FF));
    // Extended: bits 0-11, never bit 12.
    REQUIRE(color.GetColorBase(kExt) == (v & 0xFFF));
    REQUIRE(depth.GetDepthBase(kExt) == (v & 0xFFF));
    REQUIRE(edram_ext::DecodeBaseFromRegister(v, kExt) == (v & 0xFFF));
  }
  // The guest contract (B = 0): colour at 0x5C0 = 1472 with format and bias.
  reg::RB_COLOR_INFO color;
  color.value = 0x5C0 | (6u << 16) | (5u << 20);
  REQUIRE(color.GetColorBase(kExt) == 1472);
  REQUIRE(color.GetColorBase(kStd) == 1472);
}

TEST_CASE("edram_ext SplitWrappedRange matches l121 at 2048", "[graphics][edram_extended]") {
  const uint32_t bases[] = {0, 1, 1000, 1472, 2000, 2047};
  const uint32_t rels[] = {0, 1, 47, 600, 2047, 2048};
  const uint32_t lengths[] = {0, 1, 48, 1472, 2047, 2048};
  for (uint32_t base : bases) {
    for (uint32_t rel : rels) {
      for (uint32_t length : lengths) {
        if (rel > kStd - uint32_t(length != 0)) {
          continue;  // the callers' precondition
        }
        edram_ext::TileExtent expected[2] = {}, actual[2] = {};
        const uint32_t n_expected = L121Split(base, rel, length, expected);
        const uint32_t n_actual = edram_ext::SplitWrappedRange(base, rel, length, kStd, actual);
        REQUIRE(n_actual == n_expected);
        for (uint32_t i = 0; i < n_actual; ++i) {
          REQUIRE(actual[i].start == expected[i].start);
          REQUIRE(actual[i].end == expected[i].end);
        }
      }
    }
  }
}

TEST_CASE("edram_ext guest one-tile layout does not wrap at 4096", "[graphics][edram_extended]") {
  // Depth at B = 0: [0, 1472); colour at 1472: [1472, 2944).
  edram_ext::TileExtent e[2] = {};
  REQUIRE(edram_ext::SplitWrappedRange(0, 0, 1472, kExt, e) == 1);
  REQUIRE(e[0].start == 0);
  REQUIRE(e[0].end == 1472);
  REQUIRE(edram_ext::SplitWrappedRange(1472, 0, 1472, kExt, e) == 1);
  REQUIRE(e[0].start == 1472);
  REQUIRE(e[0].end == 2944);
  // The same colour range wraps in the standard 2048-tile EDRAM (the bug).
  REQUIRE(edram_ext::SplitWrappedRange(1472, 0, 1472, kStd, e) == 2);
  REQUIRE(e[0].start == 1472);
  REQUIRE(e[0].end == 2048);
  REQUIRE(e[1].start == 0);
  REQUIRE(e[1].end == 896);
  // A wrap in the extended EDRAM: base 3000, 1472 tiles.
  REQUIRE(edram_ext::SplitWrappedRange(3000, 0, 1472, kExt, e) == 2);
  REQUIRE(e[0].start == 3000);
  REQUIRE(e[0].end == 4096);
  REQUIRE(e[1].start == 0);
  REQUIRE(e[1].end == 376);
  // A 12-bit base (bit 11 set) with a base-relative start past the end.
  REQUIRE(edram_ext::SplitWrappedRange(0x9C0, 3000, 100, kExt, e) == 1);
  REQUIRE(e[0].start == ((0x9C0 + 3000) & (kExt - 1)));
  REQUIRE(e[0].end == e[0].start + 100);
}

TEST_CASE("edram_ext render target tile rows", "[graphics][edram_extended]") {
  REQUIRE(edram_ext::RenderTargetTileRows(0, kStd) == 0);
  // 1280 x 2x MSAA: 16 tiles at 32bpp.
  REQUIRE(edram_ext::RenderTargetTileRows(16, kStd) == 128);
  REQUIRE(edram_ext::RenderTargetTileRows(16, kExt) == 256);
  // The guest 736-row surface: 92 tile rows fit only in the extended count.
  REQUIRE(edram_ext::RenderTargetTileRows(16, kExt) * 16 >= 2944);
  // Non-dividing pitch: rounded up (the l121 formula).
  REQUIRE(edram_ext::RenderTargetTileRows(80, kStd) == (2048 + 79) / 80);
  REQUIRE(edram_ext::RenderTargetTileRows(80, kExt) == (4096 + 79) / 80);
}

TEST_CASE("edram_ext ResolveEdramInfo base packing", "[graphics][edram_extended]") {
  ResolveEdramInfo info;
  info.pitch_tiles = 16;
  info.msaa_samples = xenos::MsaaSamples::k2X;
  info.format = 6;
  // Standard bases leave bit 30 clear: the packed value is the l121 one.
  for (uint32_t base : {0u, 1u, 1472u, 2047u}) {
    ResolveEdramInfo a = info;
    a.SetBaseTiles(base);
    REQUIRE(a.GetBaseTiles() == base);
    REQUIRE(a.base_tiles_low == base);
    REQUIRE(((a.packed >> 30) & 1) == 0);
  }
  // Extended: bit 11 goes to bit 30; the low 11 bits stay in place.
  ResolveEdramInfo b = info;
  b.SetBaseTiles(0x9C0);
  REQUIRE(b.GetBaseTiles() == 0x9C0);
  REQUIRE(b.base_tiles_low == 0x1C0);
  REQUIRE(((b.packed >> 30) & 1) == 1);
  ResolveEdramInfo c = info;
  c.SetBaseTiles(0x1C0);
  REQUIRE((b.packed & ~(uint32_t(1) << 30)) == c.packed);
  // The resolve shader decode (resolve.xesli: base at bit 13 = pitch 10 +
  // msaa 2 + is_depth 1, bit 11 at bit 30 with XE_EDRAM_EXTENDED).
  const uint32_t shader_base = ((b.packed >> 13) & 0x7FF) | (((b.packed >> 30) & 1) << 11);
  REQUIRE(shader_base == 0x9C0);
}

TEST_CASE("edram_ext ResolveCoordinateInfo wrap log2", "[graphics][edram_extended]") {
  ResolveCoordinateInfo info;
  info.edram_offset_x_div_8 = 9;
  info.edram_offset_y_div_8 = 1;
  info.width_div_8 = 2047;
  info.draw_resolution_scale_x = 7;
  info.draw_resolution_scale_y = 7;
  const uint32_t standard_packed = info.packed;
  REQUIRE((standard_packed >> 22) == 0);
  info.edram_tile_count_log2 = edram_ext::TileCountLog2(kExt);
  REQUIRE(((info.packed >> 22) & 15) == 12);
  REQUIRE((info.packed & ((uint32_t(1) << 22) - 1)) == standard_packed);
  // The shader's wrap period.
  REQUIRE((uint32_t(1) << ((info.packed >> 22) & 15)) == kExt);
}

TEST_CASE("edram_ext transfer source_to_dest", "[graphics][edram_extended]") {
  // Standard: the plain difference, as stored by l121 in the 12-bit field.
  for (uint32_t d : {0u, 1u, 1000u, 2047u}) {
    for (uint32_t s : {0u, 1u, 1000u, 2047u}) {
      L121SourceToDest l121;
      l121.source_to_dest = int32_t(d) - int32_t(s);
      const int32_t v = edram_ext::TransferSourceToDest(d, s, kStd);
      REQUIRE(v == int32_t(d) - int32_t(s));
      REQUIRE(edram_ext::TransferSourceToDestAsRead(v) == int32_t(l121.source_to_dest));
    }
  }
  // Extended: whatever the bases, the shader's (rel + field) & (count - 1)
  // is the tile index relative to the source base.
  const uint32_t bases[] = {0, 1, 1472, 2047, 2048, 2944, 3000, 4095};
  for (uint32_t d : bases) {
    for (uint32_t s : bases) {
      const int32_t v = edram_ext::TransferSourceToDest(d, s, kExt);
      REQUIRE(v >= -2048);
      REQUIRE(v <= 2047);
      const int32_t read = edram_ext::TransferSourceToDestAsRead(v);
      REQUIRE(read == v);
      for (uint32_t rel : {0u, 1u, 100u, 1471u, 4095u}) {
        const uint32_t shader = (rel + uint32_t(read)) & (kExt - 1);
        REQUIRE(shader == ((d + rel - s) & (kExt - 1)));
      }
    }
  }
}

TEST_CASE("edram_ext dump offsets packing", "[graphics][edram_extended]") {
  // Standard: the l121 {12, 11} bitfield.
  for (uint32_t first : {0u, 1u, 2047u, 2048u, 4095u}) {
    for (uint32_t base : {0u, 1u, 1472u, 2047u}) {
      L121DumpOffsets l121;
      l121.offsets = 0;
      l121.dispatch_first_tile = first;
      l121.source_base_tiles = base;
      REQUIRE(edram_ext::PackDumpOffsets(first, base, 11) == l121.offsets);
    }
  }
  // Extended: {13, 12}, extracted by the dump shader with the same widths.
  const uint32_t packed = edram_ext::PackDumpOffsets(5000, 0x9C0, 12);
  REQUIRE((packed & 0x1FFF) == 5000);
  REQUIRE(((packed >> 13) & 0xFFF) == 0x9C0);
  REQUIRE((packed >> 25) == 0);
}

TEST_CASE("edram_ext census signature keeps base bit 11", "[graphics][edram_extended]") {
  XferRecord r;
  r.source.base_tiles = 1472;
  r.source.pitch_tiles_at_32bpp = 16;
  r.dest.base_tiles = 0;
  r.dest.pitch_tiles_at_32bpp = 16;
  const uint64_t standard_key = XferSignatureKey(r);
  REQUIRE((standard_key >> 57) == 0);
  // Bases with bit 11: the low 26-bit descriptors are those of the bases
  // without bit 11, plus bits 57 (source) and 58 (destination).
  r.source.base_tiles = 0x9C0;
  r.dest.base_tiles = 0x800;
  const uint64_t extended_key = XferSignatureKey(r);
  XferRecord low = r;
  low.source.base_tiles = 0x1C0;
  low.dest.base_tiles = 0;
  REQUIRE(extended_key ==
          (XferSignatureKey(low) | (uint64_t(1) << 57) | (uint64_t(1) << 58)));
  REQUIRE(XferSignatureKey(low) != standard_key);
}
