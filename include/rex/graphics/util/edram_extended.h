#pragma once
/**
 * MCLA-R l122: extended EDRAM (opt-in, cvar gpu_edram_extended, default off).
 *
 * The pure tile arithmetic shared by RenderTargetCache, the D3D12 render target
 * cache and draw_util, kept here so that unit tests cover the code that runs.
 * Every function returns, for tile_count == xenos::kEdramTileCount (2048, the
 * standard mode), exactly what the l121 code computed at the same site; the
 * extended mode uses xenos::kEdramTileCountExtended (4096) tiles and 12-bit
 * bases.
 *
 * The extended EDRAM idea and the resolve shader change are ported from Xenia
 * Canary commit 4ae7c9f538a1e0dc758be29d1d8f8df69e47cb37 ("[GPU] Extended 40MB
 * EDRAM path", BSD-3-Clause, Copyright Ben Vanik and the Xenia developers);
 * Canary uses 8192 tiles and 13-bit bases and moves resolve constant fields,
 * MCLA-R uses 4096 / 12 bits (the R400 register field width) and adds the
 * extra bits in unused positions so the standard packing is unchanged.
 */

#include <cstdint>

#include <rex/graphics/xenos.h>

namespace rex::graphics::edram_ext {

constexpr bool IsSupportedTileCount(uint32_t tile_count) {
  return tile_count == xenos::kEdramTileCount || tile_count == xenos::kEdramTileCountExtended;
}

constexpr bool IsExtended(uint32_t tile_count) {
  return tile_count != xenos::kEdramTileCount;
}

// Width of an EDRAM base in tiles (11 standard, 12 extended).
constexpr uint32_t BaseTilesBits(uint32_t tile_count) {
  return tile_count == xenos::kEdramTileCountExtended ? xenos::kEdramBaseTilesBitsExtended
                                                      : xenos::kEdramBaseTilesBits;
}

constexpr uint32_t TileCountLog2(uint32_t tile_count) {
  uint32_t log2 = 0;
  while ((uint32_t(1) << log2) < tile_count) {
    ++log2;
  }
  return log2;
}

// The EDRAM size in bytes at 1x resolution scale.
constexpr uint32_t SizeBytes(uint32_t tile_count) {
  return tile_count * xenos::kEdramTileSizeBytes;
}

// Base from a raw RB_COLOR_INFO / RB_DEPTH_INFO value (bits 0-11 are the R400
// base field): standard = bits 0-10 (bit 11 ignored, as on the Xenos),
// extended = bits 0-11. Same as reg::RB_COLOR_INFO::GetColorBase.
constexpr uint32_t DecodeBaseFromRegister(uint32_t register_value, uint32_t tile_count) {
  return register_value & 0xFFFu & (tile_count - 1);
}

constexpr uint32_t WrapTiles(uint32_t tiles, uint32_t tile_count) {
  return tiles & (tile_count - 1);
}

// A tile range [start, end) inside [0, tile_count].
struct TileExtent {
  uint32_t start;
  uint32_t end;
};

// The extents a range of length_tiles starting start_tiles_base_relative
// tiles after base covers, with EDRAM addressing wrapping, exactly as
// RenderTargetCache::ChangeOwnership and WouldOwnershipChangeRequireTransfers
// split it: [start, min(end, count)) and, when the range goes past the end,
// [0, min(end & (count - 1), start)) (the second may be empty only in the
// degenerate case the l121 code also produced). Returns 0 for length 0, else
// 1 or 2. Preconditions (asserted by the callers): start_tiles_base_relative
// <= count, length_tiles <= count.
constexpr uint32_t SplitWrappedRange(uint32_t base, uint32_t start_tiles_base_relative,
                                     uint32_t length_tiles, uint32_t tile_count,
                                     TileExtent* extents_out) {
  if (!length_tiles) {
    return 0;
  }
  const uint32_t start_tiles = (base + start_tiles_base_relative) & (tile_count - 1);
  const uint32_t end_tiles = start_tiles + length_tiles;
  extents_out[0].start = start_tiles;
  extents_out[0].end = end_tiles < tile_count ? end_tiles : tile_count;
  if (end_tiles <= tile_count) {
    return 1;
  }
  const uint32_t wrapped_end = end_tiles & (tile_count - 1);
  extents_out[1].start = 0;
  extents_out[1].end = wrapped_end < start_tiles ? wrapped_end : start_tiles;
  return 2;
}

// Host render target height in EDRAM tile rows: down to the beginning of the
// render target in the next addressing period (RenderTargetCache::
// GetRenderTargetHeight before its clamps). 0 for pitch 0. MCLA-R l123: in
// the extended mode a standard key uses tile_count 2048 here, a tall key
// (kRenderTargetKeyTallBit) 4096.
constexpr uint32_t RenderTargetTileRows(uint32_t pitch_tiles_at_32bpp, uint32_t tile_count) {
  if (!pitch_tiles_at_32bpp) {
    return 0;
  }
  return (tile_count + (pitch_tiles_at_32bpp - 1)) / pitch_tiles_at_32bpp;
}

// ---------------------------------------------------------------------------
// MCLA-R l123: the host render-target height in the extended mode.
//
// A host render target holds the EDRAM tiles [base, base + covered) of its
// key, covered = tile rows * pitch (in tiles of the key's bpp). l122 sized
// every render target for the whole extended period (RenderTargetTileRows at
// 4096), which doubles the VRAM of every 32bpp render target. l123 keeps the
// standard height (RenderTargetTileRows at 2048, the l121 render target) for
// every key and gives the taller one only to a key whose claims need it: the
// RenderTargetKey bit kRenderTargetKeyTallBit (never set in the standard mode,
// so standard keys, hashes and heights are bit-identical to l122 / l121). A
// tall and a standard key of the same surface are two render targets; data
// moves between them through the ordinary ownership transfers.
// ---------------------------------------------------------------------------

// The RenderTargetKey bit (cache.h, static_assert'ed in cache.cpp) that marks
// a render target of the full extended height. Bits 0-10 base, 11-18 pitch,
// 19-20 MSAA, 21 depth, 22-25 format, 26 base bit 11 (l122), 27 tall (l123).
inline constexpr uint32_t kRenderTargetKeyTallBit = 27;

// EDRAM tiles (in tiles of the key's bpp, relative to the base) a host render
// target of tile_rows rows covers. A 64bpp key has twice the tiles per row.
constexpr uint32_t RenderTargetCoveredTiles(uint32_t tile_rows, uint32_t pitch_tiles_at_32bpp,
                                            bool is_64bpp) {
  return tile_rows * (pitch_tiles_at_32bpp << uint32_t(is_64bpp));
}

// Whether a claim ending end_tiles_base_relative tiles after the base (in the
// key's tiles) needs the tall render target: only when it goes past what the
// standard-height render target covers and the tall one is really taller
// (after the guest / host height clamps both may be equal: then the standard
// one is used). standard_rows / tall_rows are the clamped tile rows of the
// two heights (RenderTargetCache::GetRenderTargetTileRows).
constexpr bool NeedsTallRenderTarget(uint32_t end_tiles_base_relative, uint32_t standard_rows,
                                     uint32_t tall_rows, uint32_t pitch_tiles_at_32bpp,
                                     bool is_64bpp) {
  return tall_rows > standard_rows &&
         end_tiles_base_relative >
             RenderTargetCoveredTiles(standard_rows, pitch_tiles_at_32bpp, is_64bpp);
}

// MCLA-R l123 (MCLA_EDRAM_USE): the highest absolute tile of a claim (after
// the wrap split, so it is below tile_count), and the bucket the on-change
// log line compares (a line when the session maximum enters a new 256-tile
// bucket: at most 16 lines in the extended mode, 8 in the standard mode).
inline constexpr uint32_t kEdramUseLogBucketTiles = 256;
constexpr uint32_t HighestTileOfExtents(const TileExtent* extents, uint32_t extent_count) {
  uint32_t highest = 0;
  for (uint32_t i = 0; i < extent_count; ++i) {
    if (extents[i].end > extents[i].start && extents[i].end - 1 > highest) {
      highest = extents[i].end - 1;
    }
  }
  return highest;
}
constexpr uint32_t EdramUseBucket(uint32_t highest_tile) {
  return highest_tile / kEdramUseLogBucketTiles;
}

// D3D12 TransferAddressConstant::source_to_dest (a signed
// kEdramBaseTilesBits + 1 = 12-bit field; the transfer shader adds it to the
// destination-relative tile index and masks with count - 1). Standard: the
// plain difference as before l122 (-2047..2047). Extended: the representative
// of (dest - source) mod 4096 in [-2048, 2047], so it still fits the 12 bits
// and the masked sum is the same.
constexpr int32_t TransferSourceToDest(uint32_t dest_base_tiles, uint32_t source_base_tiles,
                                       uint32_t tile_count) {
  if (!IsExtended(tile_count)) {
    return int32_t(dest_base_tiles) - int32_t(source_base_tiles);
  }
  const uint32_t difference = (dest_base_tiles - source_base_tiles) & (tile_count - 1);
  return difference >= (tile_count >> 1) ? int32_t(difference) - int32_t(tile_count)
                                         : int32_t(difference);
}

// The value the transfer shader reads from the 12-bit field (ibfe: sign
// extension of the low 12 bits).
constexpr int32_t TransferSourceToDestAsRead(int32_t source_to_dest) {
  const uint32_t field = uint32_t(source_to_dest) & 0xFFFu;
  return (field & 0x800u) ? int32_t(field) - 0x1000 : int32_t(field);
}

// D3D12 DumpOffsets packing: dispatch_first_tile (base_bits + 1 bits, may be
// beyond the tile count with wrapping) then source_base_tiles (base_bits). For
// the standard 11 bits this is the l121 bitfield {12, 11}; the C++-generated
// dump shader extracts the fields with the same widths.
constexpr uint32_t PackDumpOffsets(uint32_t dispatch_first_tile, uint32_t source_base_tiles,
                                   uint32_t base_bits) {
  return (dispatch_first_tile & ((uint32_t(1) << (base_bits + 1)) - 1)) |
         ((source_base_tiles & ((uint32_t(1) << base_bits) - 1)) << (base_bits + 1));
}

}  // namespace rex::graphics::edram_ext
