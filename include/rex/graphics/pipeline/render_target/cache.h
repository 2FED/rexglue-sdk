#pragma once
/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <cmath>
#include <cstdint>
#include <functional>
#include <map>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/graphics/pipeline/shader/shader.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/util/draw_extent_estimator.h>
#include <rex/graphics/util/edram_extended.h>
#include <rex/graphics/util/extent_below_audit.h>
#include <rex/graphics/xenos.h>

namespace rex::graphics {

class RenderTargetCache {
 public:
  // High-level emulation logic implementation path.
  enum class Path {
    // Approximate method using conventional host render targets and copying
    // ("transferring ownership" of tiles) between render targets to support
    // aliasing.
    //
    // May be irreparably inaccurate, completely at the mercy of the host API's
    // fixed-function output-merger, primarily because it has to perform
    // blending - and when using a different pixel format, it will behave
    // differently (the most important factor here is the range - it's clamped
    // for normalized formats, but not for floating-point ones).
    //
    // On a Direct3D 11-level device, formats which can be mapped directly
    // (disregarding things like blending internal precision details):
    // - 8_8_8_8
    // - 2_10_10_10
    // - 32_FLOAT
    // - 32_32_FLOAT
    // - D24S8
    // Can be mapped directly, but require handling in shaders:
    // - D24FS8 with truncated SV_DepthLessEqual output (or SV_Depth, which is
    //   suboptimal, as it prevents early depth / stencil from working). To
    //   support bit-exact reinterpretation to and from D24F for unmodified
    //   areas using pixel shader depth output without unrestricted depth range,
    //   0...1 of the guest depth should be mapped to 0...0.5 on the host in the
    //   viewport and conversion.
    // Can be mapped directly, but not supporting rare edge cases:
    // - 16_16_FLOAT, k_16_16_16_16_FLOAT - the Xenos float16 doesn't have
    //   special values.
    // Significant differences:
    // - 8_8_8_8_GAMMA - the piecewise linear gamma curve is very different than
    //   sRGB, one possible path is conversion in shaders (resulting in
    //   incorrect blending, especially visible on decals in 4D5307E6), another
    //   is using sRGB render targets and either conversion on resolve or
    //   reading the resolved data as a true sRGB texture (incorrect when the
    //   game accesses the data directly, like 4541080F).
    // - 2_10_10_10_FLOAT - ranges significantly different than in float16, much
    //   smaller RGB range, and alpha is fixed-point and has only 2 bits.
    // - 16_16, 16_16_16_16 - has -32 to 32 range, not -1 to 1 - need either to
    //   truncate the range for blending to work correctly, or divide by 32 in
    //   shaders breaking multiplication in blending.
    kHostRenderTargets,

    // Custom output-merger implementation, with full per-pixel and per-sample
    // control, however, only available on hosts with raster-ordered writes from
    // pixel shaders.
    kPixelShaderInterlock,
  };

  // Pixel shader interlock implementation helpers.

  // Appended to the format in the format constant via bitwise OR.
  enum : uint32_t {
    kPSIColorFormatFlag_64bpp_Shift = xenos::kColorRenderTargetFormatBits,
    // Requires clamping of blending sources and factors.
    kPSIColorFormatFlag_FixedPointColor_Shift,
    kPSIColorFormatFlag_FixedPointAlpha_Shift,

    kPSIColorFormatFlag_64bpp = uint32_t(1) << kPSIColorFormatFlag_64bpp_Shift,
    kPSIColorFormatFlag_FixedPointColor = uint32_t(1) << kPSIColorFormatFlag_FixedPointColor_Shift,
    kPSIColorFormatFlag_FixedPointAlpha = uint32_t(1) << kPSIColorFormatFlag_FixedPointAlpha_Shift,
  };

  static constexpr uint32_t AddPSIColorFormatFlags(xenos::ColorRenderTargetFormat format) {
    uint32_t format_flags = uint32_t(format);
    if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT ||
        format == xenos::ColorRenderTargetFormat::k_32_32_FLOAT) {
      format_flags |= kPSIColorFormatFlag_64bpp;
    }
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8 ||
        format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA ||
        format == xenos::ColorRenderTargetFormat::k_2_10_10_10 ||
        format == xenos::ColorRenderTargetFormat::k_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_16_16_16_16 ||
        format == xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10) {
      format_flags |= kPSIColorFormatFlag_FixedPointColor | kPSIColorFormatFlag_FixedPointAlpha;
    } else if (format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT ||
               format == xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16) {
      format_flags |= kPSIColorFormatFlag_FixedPointAlpha;
    }
    return format_flags;
  }

  static void GetPSIColorFormatInfo(xenos::ColorRenderTargetFormat format, uint32_t write_mask,
                                    float& clamp_rgb_low, float& clamp_alpha_low,
                                    float& clamp_rgb_high, float& clamp_alpha_high,
                                    uint32_t& keep_mask_low, uint32_t& keep_mask_high);

  virtual ~RenderTargetCache();

  virtual Path GetPath() const = 0;

  // Resolution scaling on the EDRAM side is performed by multiplying the EDRAM
  // tile size by the resolution scale.
  // Note: Only integer scaling factors are provided because fractional ones,
  // even with 0.5 granularity, cause significant issues in addition to the ones
  // already present with integer scaling. 1.5 (from 1280x720 to 1920x1080) may
  // be useful, but it would cause pixel coverage issues with odd dimensions of
  // screen-space geometry, most importantly 1x1 that is often the final step in
  // reduction algorithms such as average luminance computation in HDR. A
  // single-pixel quad, either 0...1 without half-pixel offset or 0.5...1.5 with
  // it (covers only the first pixel according the top-left rule), with 1.5x
  // resolution scaling, would become 0...1.5 (only the first pixel covered) or
  // 0.75...2.25 (only the second). The workaround used in Xenia for 2x and 3x
  // resolution scaling for filling the gap caused by the half-pixel offset
  // becoming whole-pixel - stretching the second column / row of pixels into
  // the first - will not work in this case, as for one-pixel primitives without
  // half-pixel offset (covering only the first pixel, but not the second, with
  // 1.5x), it will actually cause the pixel to be erased with 1.5x scaling. As
  // within one pass there can be geometry both with and without the half-pixel
  // offset (not only depending on PA_SU_VTX_CNTL::PIX_CENTER, but also with the
  // half-pixel offset possibly reverted manually), the emulator can't decide
  // whether the stretching workaround actually needs to be used. So, with 1.5x,
  // depending on how the game draws its screen-space effects and on whether the
  // workaround is used, in some cases, nothing will just be drawn to the first
  // pixel, while in other cases, the effect will be drawn to it, but the
  // stretching workaround will replace it with the undefined value in the
  // second pixel. Also, with 1.5x, rounding of integer coordinates becomes
  // complicated, also in part due to the half-pixel offset. Odd texture sizes
  // would need to be rounded down, as according to the top-left rule, a 1.5x1.5
  // quad at the 0 or 0.75 origin (after the scaling) will cover only 1 pixel -
  // so, if the resulting texture was 2x2 rather than 1x1, undefined pixels
  // would participate in filtering. However, 1x1 scissor rounded to 1x1, with
  // the half-pixel offset of vertices, would cause the entire 0.75...2.25 quad
  // to be discarded.
  uint32_t draw_resolution_scale_x() const { return draw_resolution_scale_x_; }
  uint32_t draw_resolution_scale_y() const { return draw_resolution_scale_y_; }
  bool IsDrawResolutionScaled() const {
    return draw_resolution_scale_x() > 1 || draw_resolution_scale_y() > 1;
  }

  // Virtual (both the common code and the implementation may do something
  // here), don't call from destructors (does work not needed for shutdown
  // also).
  virtual void ClearCache();

  virtual void BeginFrame();

  virtual bool Update(bool is_rasterization_done, reg::RB_DEPTHCONTROL normalized_depth_control,
                      uint32_t normalized_color_mask, const Shader& vertex_shader);

  // Returns bits where 0 is whether a depth render target is currently bound on
  // the host and 1... are whether the same applies to color render targets, and
  // formats (resource formats, but if needed, with gamma taken into account) of
  // each.
  uint32_t GetLastUpdateBoundRenderTargets(uint32_t* depth_and_color_formats_out = nullptr) const;

  // M11 l96 draw identity: a key of the render targets bound by the last
  // successful update (their objects, depth first); 0 off the host
  // render-target path, where the render targets are register state.
  uint64_t LastUpdateRenderTargetKey() const {
    if (GetPath() != Path::kHostRenderTargets) {
      return 0;
    }
    uint64_t key = 0;
    for (size_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      key = (key ^
             uint64_t(reinterpret_cast<uintptr_t>(last_update_accumulated_render_targets_[i]))) *
            0x100000001B3ull;
    }
    return key;
  }

  // M11 l101 (d3d12_rt_update_memo): a counter bumped by everything that can
  // change what Update does or what it leaves bound, other than its own
  // inputs: ownership changes (ChangeOwnership, every call, also inside
  // Update), render-target creation and destruction, ownership resets (EDRAM
  // snapshot restore, the interlock barrier), the accumulated render-target
  // reset (BeginFrame), and in the D3D12 implementation a new submission, a
  // resolve, render-target dumps, transfers and resolve clears, trace
  // downloads. The command processor compares it with the value read after
  // the previous Update.
  uint64_t update_epoch() const { return update_epoch_; }

  // MCLA-R l122 (extended EDRAM, cvar gpu_edram_extended, read once by the
  // implementation's Initialize): the EDRAM tile count (xenos::kEdramTileCount
  // = 2048 standard, xenos::kEdramTileCountExtended = 4096 extended) and the
  // base width in bits (11 / 12). Fixed for the lifetime of the cache.
  uint32_t edram_tile_count() const { return edram_tile_count_; }
  uint32_t edram_base_tiles_bits() const { return edram_ext::BaseTilesBits(edram_tile_count_); }
  bool IsEdramExtended() const { return edram_ext::IsExtended(edram_tile_count_); }
  uint32_t edram_size_bytes() const { return edram_ext::SizeBytes(edram_tile_count_); }
  // The base of a render target as read from RB_COLOR_INFO / RB_DEPTH_INFO.
  uint32_t WrapEdramTiles(uint32_t tiles) const {
    return edram_ext::WrapTiles(tiles, edram_tile_count_);
  }
  // Whether the last Update produced no ownership transfer (host render
  // targets).
  bool LastUpdateTransfersEmpty() const {
    for (const auto& transfers : last_update_transfers_) {
      if (!transfers.empty()) {
        return false;
      }
    }
    return true;
  }
  // The render targets used by the last successful Update as opaque values
  // (depth first); the l101 verify compares them.
  void GetLastUpdateUsedRenderTargetIds(uint64_t* ids_out) const {
    for (size_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      ids_out[i] = uint64_t(reinterpret_cast<uintptr_t>(last_update_used_render_targets_[i]));
    }
  }

 protected:
  RenderTargetCache(const RegisterFile& register_file, const memory::Memory& memory,
                    TraceWriter* trace_writer, uint32_t draw_resolution_scale_x,
                    uint32_t draw_resolution_scale_y)
      : register_file_(register_file),
        draw_extent_estimator_(register_file, memory, trace_writer),
        draw_resolution_scale_x_(draw_resolution_scale_x),
        draw_resolution_scale_y_(draw_resolution_scale_y) {
    assert_not_zero(draw_resolution_scale_x);
    assert_not_zero(draw_resolution_scale_y);
  }

  const RegisterFile& register_file() const { return register_file_; }

  // MCLA-R l122: the implementation calls this in Initialize, before
  // InitializeCommon and before sizing anything by the tile count, with
  // whether gpu_edram_extended is requested and supported by its path (the
  // D3D12 host render target path only). Returns the tile count chosen.
  uint32_t ConfigureEdramTileCount(bool extended) {
    assert_true(ownership_ranges_.empty());
    edram_tile_count_ = extended ? xenos::kEdramTileCountExtended : xenos::kEdramTileCount;
    // MCLA-R l123: the below audit wraps at the same count.
    below_audit_.SetTileCount(edram_tile_count_);
    return edram_tile_count_;
  }

  virtual bool IsGammaFormatHostStorageSeparate() const = 0;

  // Call last in implementation-specific initialization (when things like path
  // are initialized by the implementation).
  void InitializeCommon();
  // May be called from the destructor, or from the implementation shutdown to
  // destroy all render targets before destroying what they depend on in the
  // implementation.
  void DestroyAllRenderTargets(bool shutting_down);
  // Call last in implementation-specific shutdown, also callable from the
  // destructor.
  void ShutdownCommon();

  // For host render targets, implemented via transfer of ownership of EDRAM
  // 80x16-sample tiles between host render targets. When a range is
  // transferred, its data is copied, bit-exactly from the guest's perspective
  // (when dangerous, such as because of non-propagated NaN, primarily in the
  // float16 case, by drawing to an integer view of the render target texture),
  // from the previous host render target to the new one, by drawing rectangles
  // with a pixel shader converting the previous host render target to a guest
  // bit pattern, reinterpreting it in the new format. If depth is emulated with
  // float32, this may lead to loss of data - specifically for depth, both guest
  // format ownership and float32 ownership are tracked, and to let color data
  // overwrite depth data, loading during ownership transfer is done from
  // intersections of the current guest ownership ranges and float32 ownership
  // ranges. Ownership transfer happens when a render target is needed - based
  // on the current viewport; or, if no viewport is available, ownership of the
  // rest of the EDRAM is transferred.

  union RenderTargetKey {
    uint32_t key;
    struct {
      // MCLA-R l122: bits 0-10 of the base (renamed from base_tiles so that
      // every reader goes through GetBaseTiles); bit 11 is base_tiles_bit_11.
      uint32_t base_tiles_low : xenos::kEdramBaseTilesBits;  // 11
      // At 4x MSAA (2 horizontal samples), max. align(8192 * 2, 80) / 80 = 205.
      // For pitch at 64bpp, multiply by 2 (or use GetPitchTiles).
      uint32_t pitch_tiles_at_32bpp : 8;                          // 19
      xenos::MsaaSamples msaa_samples : xenos::kMsaaSamplesBits;  // 21
      uint32_t is_depth : 1;                                      // 22
      // Ignoring the blending precision and sRGB.
      uint32_t resource_format : xenos::kRenderTargetFormatBits;  // 26
      // MCLA-R l122 (extended EDRAM): bit 11 of the base, at bit 26 so that
      // standard-mode keys (where it is always 0) keep the l121 values,
      // hashes and the raw layout extent_below_audit.h decodes.
      uint32_t base_tiles_bit_11 : 1;  // 27
      // MCLA-R l123 (extended EDRAM only, edram_extended.h
      // kRenderTargetKeyTallBit): the host render target has the height of
      // the whole extended period (RenderTargetTileRows at 4096) instead of
      // the standard one (at 2048). Set only by Update / the resolve clear
      // when a claim needs it (NeedsTallRenderTarget) or a tall render target
      // of the surface exists; always 0 in the standard mode, so standard
      // keys keep their l121 values.
      uint32_t edram_tall : 1;  // 28
    };

    uint32_t GetBaseTiles() const {
      return uint32_t(base_tiles_low) | (uint32_t(base_tiles_bit_11) << xenos::kEdramBaseTilesBits);
    }
    // The base must already be wrapped to the EDRAM tile count.
    void SetBaseTiles(uint32_t base) {
      base_tiles_low = base & ((uint32_t(1) << xenos::kEdramBaseTilesBits) - 1);
      base_tiles_bit_11 = (base >> xenos::kEdramBaseTilesBits) & 1;
    }

    RenderTargetKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const RenderTargetKey& render_target_key) const {
        return std::hash<uint32_t>{}(render_target_key.key);
      }
    };
    bool operator==(const RenderTargetKey& other_key) const { return key == other_key.key; }
    bool operator!=(const RenderTargetKey& other_key) const { return !(*this == other_key); }

    bool IsEmpty() const {
      // Meaningless when pitch_tiles_at_32bpp == 0, but for comparison
      // purposes, only treat everything being 0 as a special case.
      return key == 0;
    }

    xenos::ColorRenderTargetFormat GetColorFormat() const {
      assert_false(is_depth);
      return xenos::ColorRenderTargetFormat(resource_format);
    }
    xenos::DepthRenderTargetFormat GetDepthFormat() const {
      assert_true(is_depth);
      return xenos::DepthRenderTargetFormat(resource_format);
    }
    bool Is64bpp() const {
      if (is_depth) {
        return false;
      }
      return xenos::IsColorRenderTargetFormat64bpp(GetColorFormat());
    }
    const char* GetFormatName() const {
      return is_depth ? xenos::GetDepthRenderTargetFormatName(GetDepthFormat())
                      : xenos::GetColorRenderTargetFormatName(GetColorFormat());
    }

    uint32_t GetPitchTiles() const { return pitch_tiles_at_32bpp << uint32_t(Is64bpp()); }
    static constexpr uint32_t GetWidth(uint32_t pitch_tiles_at_32bpp,
                                       xenos::MsaaSamples msaa_samples) {
      return pitch_tiles_at_32bpp *
             (xenos::kEdramTileWidthSamples >> uint32_t(msaa_samples >= xenos::MsaaSamples::k4X));
    }
    uint32_t GetWidth() const { return GetWidth(pitch_tiles_at_32bpp, msaa_samples); }

    std::string GetDebugName() const {
      return fmt::format("RT @ {}t, <{}t>, {}xMSAA, {}{}", GetBaseTiles(), GetPitchTiles(),
                         uint32_t(1) << uint32_t(msaa_samples), GetFormatName(),
                         edram_tall ? ", tall" : "");
    }
  };

  class RenderTarget {
   public:
    virtual ~RenderTarget() = default;
    // Exclusive ownership, plus no point in moving (only allocated via new).
    RenderTarget(const RenderTarget& render_target) = delete;
    RenderTarget& operator=(const RenderTarget& render_target) = delete;
    RenderTarget(RenderTarget&& render_target) = delete;
    RenderTarget& operator=(RenderTarget&& render_target) = delete;
    RenderTargetKey key() const { return key_; }

   protected:
    RenderTarget(RenderTargetKey key) : key_(key) {}

   private:
    RenderTargetKey key_;
  };

  struct Transfer {
    uint32_t start_tiles;
    uint32_t end_tiles;
    RenderTarget* source;
    RenderTarget* host_depth_source;
    Transfer(uint32_t start_tiles, uint32_t end_tiles, RenderTarget* source,
             RenderTarget* host_depth_source)
        : start_tiles(start_tiles),
          end_tiles(end_tiles),
          source(source),
          host_depth_source(host_depth_source) {
      assert_true(start_tiles < end_tiles);
    }
    struct Rectangle {
      uint32_t x_pixels;
      uint32_t y_pixels;
      uint32_t width_pixels;
      uint32_t height_pixels;
    };
    static constexpr uint32_t kMaxRectanglesWithoutCutout = 3;
    static constexpr uint32_t kMaxCutoutBorderRectangles = 4;
    static constexpr uint32_t kMaxRectanglesWithCutout =
        kMaxRectanglesWithoutCutout * kMaxCutoutBorderRectangles;
    // Cutout can be specified for resolve clears - not to transfer areas that
    // will be cleared to a single value anyway.
    // MCLA-R l122: edram_tile_count is RenderTargetCache::edram_tile_count()
    // (mandatory: the wrap of the range relative to the base).
    static uint32_t GetRangeRectangles(uint32_t start_tiles, uint32_t end_tiles,
                                       uint32_t base_tiles, uint32_t pitch_tiles,
                                       xenos::MsaaSamples msaa_samples, bool is_64bpp,
                                       uint32_t edram_tile_count, Rectangle* rectangles_out,
                                       const Rectangle* cutout = nullptr);
    uint32_t GetRectangles(uint32_t base_tiles, uint32_t pitch_tiles,
                           xenos::MsaaSamples msaa_samples, bool is_64bpp,
                           uint32_t edram_tile_count, Rectangle* rectangles_out,
                           const Rectangle* cutout = nullptr) const {
      return GetRangeRectangles(start_tiles, end_tiles, base_tiles, pitch_tiles, msaa_samples,
                                is_64bpp, edram_tile_count, rectangles_out, cutout);
    }
    bool AreSourcesSame(const Transfer& other_transfer) const {
      return source == other_transfer.source &&
             host_depth_source == other_transfer.host_depth_source;
    }

   private:
    static uint32_t AddRectangle(const Rectangle& rectangle, Rectangle* rectangles_out,
                                 const Rectangle* cutout = nullptr);
  };

  union HostDepthStoreRectangleConstant {
    uint32_t constant;
    struct {
      // - 1 because the maximum is 0x1FFF / 8, not 0x2000 / 8.
      uint32_t x_pixels_div_8 : xenos::kResolveSizeBits - 1 - xenos::kResolveAlignmentPixelsLog2;
      uint32_t y_pixels_div_8 : xenos::kResolveSizeBits - 1 - xenos::kResolveAlignmentPixelsLog2;
      uint32_t width_pixels_div_8_minus_1 : xenos::kResolveSizeBits - 1 -
                                            xenos::kResolveAlignmentPixelsLog2;
    };
    HostDepthStoreRectangleConstant() : constant(0) { static_assert_size(*this, sizeof(constant)); }
  };

  union HostDepthStoreRenderTargetConstant {
    uint32_t constant;
    struct {
      uint32_t pitch_tiles : xenos::kEdramPitchTilesBits;
      uint32_t resolution_scale_x : 3;
      uint32_t resolution_scale_y : 3;
      // Whether 2x MSAA is supported natively rather than through 4x.
      uint32_t msaa_2x_supported : 1;
    };
    HostDepthStoreRenderTargetConstant() : constant(0) {
      static_assert_size(*this, sizeof(constant));
    }
  };

  struct HostDepthStoreConstants {
    HostDepthStoreRectangleConstant rectangle;
    HostDepthStoreRenderTargetConstant render_target;
  };

  struct ResolveCopyDumpRectangle {
    RenderTarget* render_target;
    // If rows == 1:
    //   Row row_first span:
    //     [row_first_start, row_last_end)
    // If rows > 1:
    //   Row row_first + row span:
    //     [row_first_start, row_length_used)
    //   Rows [row_first + 1, row_first + rows - 1) span:
    //     [row * pitch, row * pitch + row_length_used)
    //   Row row_first + rows - 1 span:
    //     [row * pitch, row * pitch + row_last_end)
    uint32_t row_first;
    uint32_t rows;
    uint32_t row_first_start;
    uint32_t row_last_end;
    ResolveCopyDumpRectangle(RenderTarget* render_target, uint32_t row_first, uint32_t rows,
                             uint32_t row_first_start, uint32_t row_last_end)
        : render_target(render_target),
          row_first(row_first),
          rows(rows),
          row_first_start(row_first_start),
          row_last_end(row_last_end) {}
    struct Dispatch {
      // Base plus offset may exceed the EDRAM tile count in case of EDRAM
      // addressing wrapping.
      uint32_t offset;
      uint32_t width_tiles;
      uint32_t height_tiles;
    };
    static constexpr uint32_t kMaxDispatches = 3;
    uint32_t GetDispatches(uint32_t pitch_tiles, uint32_t row_length_used,
                           Dispatch* dispatches_out) const {
      if (!rows) {
        return 0;
      }
      // If the first and / or the last rows have the same X spans as the middle
      // part, merge them with it.
      uint32_t dispatch_count = 0;
      if (rows == 1 || row_first_start) {
        Dispatch& dispatch_first = dispatches_out[dispatch_count++];
        dispatch_first.offset = row_first * pitch_tiles + row_first_start;
        dispatch_first.width_tiles = (rows == 1 ? row_last_end : row_length_used) - row_first_start;
        dispatch_first.height_tiles = 1;
        if (rows == 1) {
          return dispatch_count;
        }
      }
      uint32_t mid_row_first = row_first + 1;
      uint32_t mid_rows = rows - 2;
      if (!row_first_start) {
        --mid_row_first;
        ++mid_rows;
      }
      if (row_last_end == row_length_used) {
        ++mid_rows;
      }
      if (mid_rows) {
        Dispatch& dispatch_mid = dispatches_out[dispatch_count++];
        dispatch_mid.offset = mid_row_first * pitch_tiles;
        dispatch_mid.width_tiles = row_length_used;
        dispatch_mid.height_tiles = mid_rows;
      }
      if (row_last_end != row_length_used) {
        Dispatch& dispatch_last = dispatches_out[dispatch_count++];
        dispatch_last.offset = (row_first + rows - 1) * pitch_tiles;
        dispatch_last.width_tiles = row_last_end;
        dispatch_last.height_tiles = 1;
      }
      return dispatch_count;
    }
  };

  // A flattened dispatch extracted from ResolveCopyDumpRectangle.
  struct ResolveCopyDispatch {
    uint32_t rectangle_index;
    ResolveCopyDumpRectangle::Dispatch dispatch;
    ResolveCopyDispatch(uint32_t rectangle_index,
                        const ResolveCopyDumpRectangle::Dispatch& dispatch)
        : rectangle_index(rectangle_index), dispatch(dispatch) {}
  };

  virtual uint32_t GetMaxRenderTargetWidth() const = 0;
  virtual uint32_t GetMaxRenderTargetHeight() const = 0;

  // Returns the height of a render target that's needed and can be created,
  // taking guest and host limits into account. EDRAM base and 32bpp/64bpp are
  // not taken into account, the same height is used for all render targets even
  // if the implementation supports mixed-size render targets, so the
  // implementation can freely disable individual render targets and let the
  // other ones use the newly available space without restarting the whole
  // render pass (on Vulkan, the actually used height is specified in
  // VkFramebuffer).
  // MCLA-R l122: of the runtime tile count. MCLA-R l123: this is the largest
  // height (the tall one in the extended mode); a render target's own height
  // is GetRenderTargetHeight(key).
  uint32_t GetRenderTargetHeight(uint32_t pitch_tiles_at_32bpp,
                                 xenos::MsaaSamples msaa_samples) const;
  // MCLA-R l123: the height of the host render target of a key: the standard
  // height (as for 2048 tiles) unless key.edram_tall. In the standard mode
  // equal to GetRenderTargetHeight(pitch, msaa).
  uint32_t GetRenderTargetHeight(RenderTargetKey key) const;
  // MCLA-R l123: the clamped tile rows of a render target addressing
  // tile_count tiles (GetRenderTargetHeight in tile rows).
  uint32_t GetRenderTargetTileRows(uint32_t pitch_tiles_at_32bpp, xenos::MsaaSamples msaa_samples,
                                   uint32_t tile_count) const;

  virtual RenderTarget* CreateRenderTarget(RenderTargetKey key) = 0;

  // Whether depth buffer is encoded differently on the host, thus after
  // aliasing naively, precision may be lost - host depth must only be
  // overwritten if the new guest value is different than the current host depth
  // when converted to the guest format (this catches the usual case of
  // overwriting the depth buffer for clearing it mostly). 534507D6 intro
  // cutscene, for example, has a good example of corruption that happens if
  // this is not handled - the upper 1280x384 pixels are rendered in a very
  // "striped" way if the depth precision is lost (if this is made always return
  // false).
  virtual bool IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat format) const = 0;

  void ResetAccumulatedRenderTargets() {
    are_accumulated_render_targets_valid_ = false;
    BumpUpdateEpoch();
  }
  void BumpUpdateEpoch() { ++update_epoch_; }
  RenderTarget* const* last_update_accumulated_render_targets() const {
    assert_true(GetPath() == Path::kHostRenderTargets);
    return last_update_accumulated_render_targets_;
  }
  const std::vector<Transfer>* last_update_transfers() const {
    assert_true(GetPath() == Path::kHostRenderTargets);
    return last_update_transfers_;
  }
  // M11 l110 (d3d12_draw_extent_from_rect, draw_extent_rect.h): an upper
  // bound for the height (guest pixel rows of the render targets) the next
  // Update may claim, from the draw's interpreted rectangle. With apply false
  // Update only computes the bounded lengths (the verify). Consumed (reset) by
  // the next Update. M11 l113: deferred (with apply): the tiles the bound
  // leaves with another owner are owed to the bounded render target
  // (d3d12_draw_extent_deferred_claims, extent_below_audit.h).
  // M11 l114: exact_claims (deferred mode 2) also completes lossy later claims;
  // false = resolve-only (mode 1).
  void SetNextUpdateExtentBound(uint32_t rows, bool apply, bool deferred = false,
                                bool exact_claims = true) {
    next_extent_bound_rows_ = rows;
    next_extent_bound_apply_ = apply;
    next_extent_bound_deferred_ = apply && deferred;
    next_extent_bound_exact_ = exact_claims;
  }
  // The last Update: the height from the draw extent estimate before the
  // bound, the bounded height (equal without a bound), and per render target
  // (bit index: 0 depth, 1 + i colour i) the claimed length in tiles and the
  // length the bound gives (0 for render targets not used).
  uint32_t last_update_height_estimated() const { return last_update_height_estimated_; }
  uint32_t last_update_height_bounded() const { return last_update_height_bounded_; }
  uint32_t last_update_rt_length_tiles(uint32_t bit_index) const {
    return last_update_rt_length_tiles_[bit_index];
  }
  uint32_t last_update_rt_length_bounded_tiles(uint32_t bit_index) const {
    return last_update_rt_length_bounded_tiles_[bit_index];
  }
  // M11 l112 (KI-084, extent_below_audit.h): the tile ranges a bounded Update
  // leaves (or, with the verify, would leave) with another owner, and the
  // later claims and resolves that read them. A resolve copy reports its EDRAM
  // tile span (ResolveInfo::GetCopyEdramTileSpan) once per resolve.
  // M11 l113 (KI-084): the deferred claims of the ranges the resolve reads are
  // completed first; their transfers are queued in deferred_claim_transfers(),
  // which the implementation must perform before the resolve reads the EDRAM.
  void AuditResolveRead(uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch);
  ExtentBelowAudit& below_audit() { return below_audit_; }
  // M11 l113 (F2): the resolve the next resolve-class reads belong to.
  void SetBelowResolveDetail(const BelowResolveDetail& detail) {
    below_audit_.SetResolveDetail(detail);
  }
  void ClearBelowResolveDetail() { below_audit_.ClearResolveDetail(); }
  // M11 l113: every deferred claim completed (before a full EDRAM dump).
  void CompleteAllDeferredClaims();
  // M11 l113: the transfers of completed deferred claims, per bounded render
  // target, in completion order. The implementation performs and clears them
  // before anything reads those render targets: before the transfers of an
  // Update, before a resolve copy, before a resolve clear's transfers.
  struct DeferredClaimTransfers {
    RenderTarget* render_target;
    std::vector<Transfer> transfers;
  };
  std::vector<DeferredClaimTransfers>& deferred_claim_transfers() {
    return deferred_claim_transfers_;
  }

  HostDepthStoreRenderTargetConstant GetHostDepthStoreRenderTargetConstant(
      uint32_t pitch_tiles, bool msaa_2x_supported) const {
    HostDepthStoreRenderTargetConstant constant;
    constant.pitch_tiles = pitch_tiles;
    // 3 bits for each.
    assert_true(draw_resolution_scale_x() <= 7);
    assert_true(draw_resolution_scale_y() <= 7);
    constant.resolution_scale_x = draw_resolution_scale_x();
    constant.resolution_scale_y = draw_resolution_scale_y();
    constant.msaa_2x_supported = uint32_t(msaa_2x_supported);
    return constant;
  }
  void GetHostDepthStoreRectangleInfo(const Transfer::Rectangle& transfer_rectangle,
                                      xenos::MsaaSamples msaa_samples,
                                      HostDepthStoreRectangleConstant& rectangle_constant_out,
                                      uint32_t& group_count_x_out,
                                      uint32_t& group_count_y_out) const;

  // Returns mappings between ranges within the specified tile rectangle (not
  // render target texture rectangle - textures may have any pitch they need)
  // from ResolveInfo::GetCopyEdramTileSpan and render targets owning them to
  // rectangles_out.
  void GetResolveCopyRectanglesToDump(uint32_t base, uint32_t row_length, uint32_t rows,
                                      uint32_t pitch,
                                      std::vector<ResolveCopyDumpRectangle>& rectangles_out) const;
  void GetResolveCopyDispatchesToDump(uint32_t base, uint32_t row_length, uint32_t rows,
                                      uint32_t pitch,
                                      std::vector<ResolveCopyDumpRectangle>& rectangles_out,
                                      std::vector<ResolveCopyDispatch>& dispatches_out) const;

  // Sets up the needed render targets and transfers to perform a clear in a
  // resolve operation via a host render target clear. resolve_info is expected
  // to be obtained via draw_util::GetResolveInfo. Returns whether any clears
  // need to be done (false in both empty and error cases).
  // TODO(Triang3l): Try to defer clears until the first draw in the next pass
  // (if it uses one or both render targets being cleared) for tile-based GPUs.
  bool PrepareHostRenderTargetsResolveClear(const draw_util::ResolveInfo& resolve_info,
                                            Transfer::Rectangle& clear_rectangle_out,
                                            RenderTarget*& depth_render_target_out,
                                            std::vector<Transfer>& depth_transfers_out,
                                            RenderTarget*& color_render_target_out,
                                            std::vector<Transfer>& color_transfers_out);

  // For restoring EDRAM contents from frame traces, obtains or creates a render
  // target at base 0 with of 1280 (only 1 sample and color because copying
  // between MSAA render targets and buffers is not possible in Direct3D 12, and
  // depth may require additional format conversions, not needed really) and
  // transfers ownership of the entire EDRAM to that render target. If a
  // full-EDRAM render target can't be created (for instance, due to size
  // limitations on the host), nullptr is returned.
  RenderTarget* PrepareFullEdram1280xRenderTargetForSnapshotRestoration(
      xenos::ColorRenderTargetFormat color_format);

  // For pixel shader interlock.

  virtual void RequestPixelShaderInterlockBarrier() {}

  // To be called by the implementation when interlocked writes to all of the
  // EDRAM memory are committed with a memory barrier.
  void PixelShaderInterlockFullEdramBarrierPlaced();

 private:
  const RegisterFile& register_file_;
  // MCLA-R l122: see edram_tile_count().
  uint32_t edram_tile_count_ = xenos::kEdramTileCount;
  // MCLA-R l123 (MCLA_EDRAM_USE v=1, NoteEdramUse): the highest EDRAM tile any
  // claim has covered this session, the claims reaching tile 2048 or above,
  // the tall render targets created, and the bucket / tall count last logged.
  uint32_t edram_use_highest_tile_ = 0;
  uint64_t edram_use_claims_beyond_standard_ = 0;
  uint64_t edram_use_tall_created_ = 0;
  uint32_t edram_use_logged_bucket_ = UINT32_MAX;
  uint64_t edram_use_logged_tall_ = 0;
  void NoteEdramUse(const char* reason);
  // MCLA-R l123: whether, in the extended mode, a claim ending
  // end_tiles_base_relative (in the key's tiles) after the key's base needs
  // the tall render target (edram_ext::NeedsTallRenderTarget); and whether a
  // tall render target of the surface (the key with the tall bit) exists:
  // then the surface keeps using it (sticky, so a surface does not move back
  // and forth between two render targets). Both false in the standard mode.
  bool KeyNeedsEdramTall(RenderTargetKey key, uint32_t end_tiles_base_relative) const;
  bool EdramTallRenderTargetExists(RenderTargetKey key) const;
  uint32_t draw_resolution_scale_x_;
  uint32_t draw_resolution_scale_y_;

  DrawExtentEstimator draw_extent_estimator_;
  // M11 l110: see SetNextUpdateExtentBound.
  uint32_t next_extent_bound_rows_ = UINT32_MAX;
  bool next_extent_bound_apply_ = false;
  bool next_extent_bound_deferred_ = false;
  bool next_extent_bound_exact_ = true;
  uint32_t last_update_height_estimated_ = 0;
  uint32_t last_update_height_bounded_ = 0;
  uint32_t last_update_rt_length_tiles_[1 + xenos::kMaxColorRenderTargets] = {};
  uint32_t last_update_rt_length_bounded_tiles_[1 + xenos::kMaxColorRenderTargets] = {};
  // M11 l112: see AuditResolveRead.
  ExtentBelowAudit below_audit_;
  bool below_claim_resolve_clear_ = false;
  struct BelowPending {
    uint32_t start;
    uint32_t length;
    uint32_t clearer;
    uint32_t owner;
  };
  std::vector<BelowPending> below_pending_;
  // M11 l113: see deferred_claim_transfers(). below_completing_: the claims of
  // a completion are not reads of the ranges.
  std::vector<DeferredClaimTransfers> deferred_claim_transfers_;
  bool below_completing_ = false;

  // For host render targets.

  struct OwnershipRange {
    uint32_t end_tiles;
    // Need to store keys, not pointers to render targets themselves, because
    // ownership transfer is also what's used to determine when to place
    // barriers with pixel shader interlock, and in this case there are no host
    // render targets.
    // Render target this range is last used by.
    RenderTargetKey render_target;
    // Last host-side depth render targets that used this range even if it has
    // been used by a different render target since then, only used if the
    // respective format has a different encoding on the host. They are tracked
    // separately, overwritten if the host value converted to the guest format
    // becomes out of sync with the guest value. Even if the host uses float32
    // to emulate both unorm24 and float24 (Vulkan on AMD), the unorm24 and
    // float24 render targets are tracked separately from each other, so
    // switching between unorm24 and float24 for the same depth data (clearing
    // of most render targets is done through unorm24 without a viewport - very
    // common) is not destructive as well (f32tof24(host_f32) == guest_f24 does
    // not imply f32tou24(host_f32) == guest_u24, thus aliasing float24 with
    // unorm24 through the same float32 buffer will drop the precision of the
    // float32 value to that of an unorm24 with a totally wrong value). If the
    // range hasn't been used yet (render_target.IsEmpty() == true), these are
    // empty too.
    RenderTargetKey host_depth_render_target_unorm24;
    RenderTargetKey host_depth_render_target_float24;
    OwnershipRange(uint32_t end_tiles, RenderTargetKey render_target,
                   RenderTargetKey host_depth_render_target_unorm24,
                   RenderTargetKey host_depth_render_target_float24)
        : end_tiles(end_tiles),
          render_target(render_target),
          host_depth_render_target_unorm24(host_depth_render_target_unorm24),
          host_depth_render_target_float24(host_depth_render_target_float24) {}
    const RenderTargetKey& GetHostDepthRenderTarget(
        xenos::DepthRenderTargetFormat resource_format) const {
      assert_true(resource_format == xenos::DepthRenderTargetFormat::kD24S8 ||
                      resource_format == xenos::DepthRenderTargetFormat::kD24FS8,
                  "Illegal resource format");
      return resource_format == xenos::DepthRenderTargetFormat::kD24S8
                 ? host_depth_render_target_unorm24
                 : host_depth_render_target_float24;
    }
    RenderTargetKey& GetHostDepthRenderTarget(xenos::DepthRenderTargetFormat resource_format) {
      return const_cast<RenderTargetKey&>(
          const_cast<const OwnershipRange*>(this)->GetHostDepthRenderTarget(resource_format));
    }
    bool IsOwnedBy(RenderTargetKey key, bool host_depth_encoding_different) const {
      if (render_target != key) {
        // Last time used for something else. If it's a depth render target with
        // different host depth encoding, might have been overwritten by color,
        // or by a depth render target of a different format.
        return false;
      }
      if (host_depth_encoding_different && !key.is_depth &&
          GetHostDepthRenderTarget(key.GetDepthFormat()) != key) {
        // Depth encoding is the same, but different addressing is needed.
        return false;
      }
      return true;
    }
    bool AreOwnersSame(const OwnershipRange& other_range) const {
      return render_target == other_range.render_target &&
             host_depth_render_target_unorm24 == other_range.host_depth_render_target_unorm24 &&
             host_depth_render_target_float24 == other_range.host_depth_render_target_float24;
    }
  };

  xenos::ColorRenderTargetFormat GetColorResourceFormat(
      xenos::ColorRenderTargetFormat format) const {
    if (format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA &&
        !IsGammaFormatHostStorageSeparate()) {
      return xenos::ColorRenderTargetFormat::k_8_8_8_8;
    }
    return xenos::GetStorageColorFormat(format);
  }

  RenderTarget* GetOrCreateRenderTarget(RenderTargetKey key);

  // Checks if changing ownership of the range to the specified render target
  // would require transferring data - primarily for barrier placement on the
  // pixel shader interlock path (where transfers do not involve copying, but
  // barriers are still needed before accessing ranges written before the
  // barrier and addressed by different target-independent rasterization pixel
  // positions.
  bool WouldOwnershipChangeRequireTransfers(RenderTargetKey dest,
                                            uint32_t start_tiles_base_relative,
                                            uint32_t length_tiles) const;
  // Updates ownership_ranges_, adds the transfers needed for the ownership
  // change to transfers_append_out if it's not null.
  void ChangeOwnership(RenderTargetKey dest, uint32_t start_tiles_base_relative,
                       uint32_t length_tiles, std::vector<Transfer>* transfers_append_out,
                       const Transfer::Rectangle* resolve_clear_cutout = nullptr);
  // M11 l112: below_pending_ for the tiles a bounded Update leaves.
  void GatherBelowPending(RenderTargetKey clearer, uint32_t start_tiles_base_relative,
                          uint32_t length_tiles);
  // M11 l113: completes deferred claims: each range is claimed by its clearer
  // (the transfers from its current owner queued in deferred_claim_transfers_).
  void PerformBelowCompletions(std::vector<BelowCompletion>& completions);

  // If failed to create, may contain nullptr to prevent attempting to create a
  // render target twice.
  std::unordered_map<RenderTargetKey, RenderTarget*, RenderTargetKey::Hasher> render_targets_;

  // Map of host render targets currently containing the most up-to-date version
  // of the tile. Has no gaps, unused parts are represented by empty render
  // target keys.
  // TODO(Triang3l): Pool allocator (or a custom red-black tree with one even),
  // since standard containers use dynamic allocation for elements, though
  // changes to this throughout a frame are pretty rare.
  std::map<uint32_t, OwnershipRange> ownership_ranges_;

  // Render targets actually used by the draw call with the last successful
  // update. 0 is depth, color starting from 1, nullptr if not bound.
  // Only valid for non-pixel-shader-interlock paths.
  RenderTarget* last_update_used_render_targets_[1 + xenos::kMaxColorRenderTargets] = {};
  // Render targets used by the draw call with the last successful update or
  // previous updates, unless a different or a totally new one was bound (or
  // surface info was changed), to avoid unneeded render target switching (which
  // is especially undesirable on tile-based GPUs) in the implementation if
  // simply disabling depth / stencil test or color writes and then re-enabling
  // (58410954 does this often with color). Must also be used to determine
  // whether it's safe to enable depth / stencil or writing to a specific color
  // render target in the pipeline for this draw call.
  // Only valid for non-pixel-shader-interlock paths.
  RenderTarget* last_update_accumulated_render_targets_[1 + xenos::kMaxColorRenderTargets];
  // If false, the next update must copy last_update_used_render_targets_ to
  // last_update_accumulated_render_targets_ - it's not beneficial or even
  // incorrect to keep the previously bound render targets.
  bool are_accumulated_render_targets_valid_ = false;
  // After an update (for simplicity, even an unsuccessful update invalidates
  // this), contains needed ownership transfer sources for each of the current
  // render targets. They are reordered so for one source, all transfers are
  // consecutive in the array.
  std::vector<Transfer> last_update_transfers_[1 + xenos::kMaxColorRenderTargets];
  // M11 l101: see update_epoch().
  uint64_t update_epoch_ = 1;
};

}  // namespace rex::graphics
