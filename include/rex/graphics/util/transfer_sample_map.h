#pragma once
/**
 * M11 l114 (KI-084, the MSAA-hop question): the sample addressing of the D3D12
 * ownership transfer pixel shader for transfers between render targets of the
 * same bits per sample and 1x <-> 4x (src/graphics/d3d12/render_target_cache.cpp,
 * the DXBC of GetOrCreateTransferPipelines: "Same BPP, 4x -> 1x" and the common
 * "1x -> 4x" source Y / sample code), transcribed instruction by instruction.
 * Coordinates are host pixels within the 32bpp EDRAM tile (resolution scale
 * included); the shader loads that one source sample (Load / Texture2DMS.Load,
 * no filtering, no averaging) and writes it to the destination sample.
 *
 * Unit-tested in transfer_sample_map_test.cpp: both maps are bijections
 * between the host samples of a tile and inverse to each other, so a chain
 * 4x -> 1x -> 4x or 1x -> 4x -> 1x returns every sample to its place. This is
 * the addressing only: whether the copied VALUE is exact depends on the format
 * path (colour formats of 16-bit and 32-bit channels are copied through UINT
 * views; depth goes through the depth output and the 24-bit conversions).
 */

#include <cstdint>

namespace rex::graphics {

struct TransferSamplePos {
  uint32_t x;
  uint32_t y;
  uint32_t sample;
};

// Destination 1x pixel (x, y) <- source 4x pixel and sample:
//   and r1.z, r0.x, 1; bfi r1.z, 1, 1, r0.y, r1.z; ushr r1.xy, r0.xy, 1
inline TransferSamplePos TransferSource4xFor1x(uint32_t x, uint32_t y) {
  return TransferSamplePos{x >> 1, y >> 1, (x & 1) | ((y & 1) << 1)};
}

// Destination 4x pixel (x, y), sample s <- source 1x pixel:
//   bfi r1.x, 31, 1, r0.x, s; ushr r1.y, s, 1; bfi r1.y, 31, 1, r0.y, r1.y
inline TransferSamplePos TransferSource1xFor4x(uint32_t x, uint32_t y, uint32_t sample) {
  return TransferSamplePos{(x << 1) | (sample & 1), (y << 1) | ((sample >> 1) & 1), 0};
}

}  // namespace rex::graphics
