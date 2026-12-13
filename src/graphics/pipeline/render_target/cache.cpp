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

#include <algorithm>
#include <cmath>
#include <cstring>
#include <iterator>
#include <tuple>
#include <unordered_set>
#include <utility>

#include <rex/assert.h>
#include <rex/cvar.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/pipeline/render_target/cache.h>
#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/logging.h>
#include <rex/math.h>

REXCVAR_DEFINE_BOOL(mrt_edram_used_range_clamp_to_min, true, "GPU",
                    "Clamp MRT EDRAM used range to minimum");

REXCVAR_DEFINE_BOOL(execute_unclipped_draw_vs_on_cpu_for_psi_render_backend, true, "GPU",
                    "Execute unclipped draw VS on CPU for PSI render backend");

REXCVAR_DEFINE_BOOL(snorm16_render_target_full_range, true, "GPU",
                    "Use full range for SNORM16 render targets");

REXCVAR_DEFINE_BOOL(direct_host_resolve, true, "GPU",
                    "Resolve from host render targets directly to shared memory when possible")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics {

void RenderTargetCache::GetPSIColorFormatInfo(xenos::ColorRenderTargetFormat format,
                                              uint32_t write_mask, float& clamp_rgb_low,
                                              float& clamp_alpha_low, float& clamp_rgb_high,
                                              float& clamp_alpha_high, uint32_t& keep_mask_low,
                                              uint32_t& keep_mask_high) {
  keep_mask_low = keep_mask_high = 0;
  switch (format) {
    case xenos::ColorRenderTargetFormat::k_8_8_8_8:
    case xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = clamp_alpha_high = 1.0f;
      for (uint32_t i = 0; i < 4; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= uint32_t(0xFF) << (i * 8);
        }
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_AS_10_10_10_10: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = clamp_alpha_high = 1.0f;
      for (uint32_t i = 0; i < 3; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= uint32_t(0x3FF) << (i * 10);
        }
      }
      if (!(write_mask & 0b1000)) {
        keep_mask_low |= uint32_t(3) << 30;
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT:
    case xenos::ColorRenderTargetFormat::k_2_10_10_10_FLOAT_AS_16_16_16_16: {
      clamp_rgb_low = clamp_alpha_low = 0.0f;
      clamp_rgb_high = 31.875f;
      clamp_alpha_high = 1.0f;
      for (uint32_t i = 0; i < 3; ++i) {
        if (!(write_mask & (1 << i))) {
          keep_mask_low |= uint32_t(0x3FF) << (i * 10);
        }
      }
      if (!(write_mask & 0b1000)) {
        keep_mask_low |= uint32_t(3) << 30;
      }
    } break;
    case xenos::ColorRenderTargetFormat::k_16_16:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16:
      // Alpha clamping affects blending source, so it's non-zero for alpha for
      // k_16_16 (the render target is fixed-point). There's one deviation from
      // how Direct3D 11.3 functional specification defines SNorm conversion
      // (NaN should be 0, not the lowest negative number), and that needs to be
      // handled separately.
      clamp_rgb_low = clamp_alpha_low = -32.0f;
      clamp_rgb_high = clamp_alpha_high = 32.0f;
      if (!(write_mask & 0b0001)) {
        keep_mask_low |= 0xFFFFu;
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_low |= 0xFFFF0000u;
      }
      if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16) {
        if (!(write_mask & 0b0100)) {
          keep_mask_high |= 0xFFFFu;
        }
        if (!(write_mask & 0b1000)) {
          keep_mask_high |= 0xFFFF0000u;
        }
      } else {
        write_mask &= 0b0011;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_16_16_FLOAT:
    case xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT:
      // No NaNs on the Xbox 360 GPU, though can't use the extended range with
      // Direct3D and Vulkan conversions.
      // TODO(Triang3l): Use the extended-range encoding in all implementations.
      clamp_rgb_low = clamp_alpha_low = -65504.0f;
      clamp_rgb_high = clamp_alpha_high = 65504.0f;
      if (!(write_mask & 0b0001)) {
        keep_mask_low |= 0xFFFFu;
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_low |= 0xFFFF0000u;
      }
      if (format == xenos::ColorRenderTargetFormat::k_16_16_16_16_FLOAT) {
        if (!(write_mask & 0b0100)) {
          keep_mask_high |= 0xFFFFu;
        }
        if (!(write_mask & 0b1000)) {
          keep_mask_high |= 0xFFFF0000u;
        }
      } else {
        write_mask &= 0b0011;
      }
      break;
    case xenos::ColorRenderTargetFormat::k_32_FLOAT:
      // No clamping - let min/max always pick the original value.
      clamp_rgb_low = clamp_alpha_low = clamp_rgb_high = clamp_alpha_high = std::nanf("");
      write_mask &= 0b0001;
      if (!(write_mask & 0b0001)) {
        keep_mask_low = ~uint32_t(0);
      }
      break;
    case xenos::ColorRenderTargetFormat::k_32_32_FLOAT:
      // No clamping - let min/max always pick the original value.
      clamp_rgb_low = clamp_alpha_low = clamp_rgb_high = clamp_alpha_high = std::nanf("");
      write_mask &= 0b0011;
      if (!(write_mask & 0b0001)) {
        keep_mask_low = ~uint32_t(0);
      }
      if (!(write_mask & 0b0010)) {
        keep_mask_high = ~uint32_t(0);
      }
      break;
    default:
      assert_unhandled_case(format);
      // Disable invalid render targets.
      write_mask = 0;
      break;
  }
  // Special case handled in the shaders for empty write mask to completely skip
  // a disabled render target: all keep bits are set.
  if (!write_mask) {
    keep_mask_low = keep_mask_high = ~uint32_t(0);
  }
}

uint32_t RenderTargetCache::Transfer::GetRangeRectangles(uint32_t start_tiles, uint32_t end_tiles,
                                                         uint32_t base_tiles, uint32_t pitch_tiles,
                                                         xenos::MsaaSamples msaa_samples,
                                                         bool is_64bpp, uint32_t edram_tile_count,
                                                         Rectangle* rectangles_out,
                                                         const Rectangle* cutout) {
  // EDRAM addressing wrapping must be handled by doing GetRangeRectangles for
  // two clamped ranges, in this case start_tiles == end_tiles will also
  // unambiguously mean an empty range rather than the entire EDRAM.
  // MCLA-R l122: the runtime EDRAM tile count (2048 in the standard mode).
  assert_true(start_tiles < edram_tile_count);
  assert_true(end_tiles <= edram_tile_count);
  assert_true(start_tiles <= end_tiles);
  // If start_tiles < base_tiles, this is the tail after EDRAM addressing
  // wrapping.
  assert_true(start_tiles >= base_tiles || end_tiles <= base_tiles);
  assert_not_zero(pitch_tiles);
  if (start_tiles == end_tiles) {
    return 0;
  }
  uint32_t tile_width = xenos::kEdramTileWidthSamples >>
                        (uint32_t(msaa_samples >= xenos::MsaaSamples::k4X) + uint32_t(is_64bpp));
  uint32_t tile_height =
      xenos::kEdramTileHeightSamples >> uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  // If the first and / or the last rows have the same X spans as the middle
  // part, merge them with it.
  uint32_t rectangle_count = 0;
  // If start_tiles < base_tiles, this is the tail after EDRAM addressing
  // wrapping.
  uint32_t local_offset = start_tiles < base_tiles ? edram_tile_count : 0;
  uint32_t local_start = local_offset + start_tiles - base_tiles;
  uint32_t local_end = local_offset + end_tiles - base_tiles;
  // Inclusive.
  uint32_t rows_start = local_start / pitch_tiles;
  // Exclusive.
  uint32_t rows_end = (local_end + (pitch_tiles - 1)) / pitch_tiles;
  uint32_t row_first_start = local_start - rows_start * pitch_tiles;
  uint32_t row_last_end = pitch_tiles - (rows_end * pitch_tiles - local_end);
  uint32_t rows = rows_end - rows_start;
  if (rows == 1 || row_first_start) {
    Rectangle rectangle_first;
    rectangle_first.x_pixels = row_first_start * tile_width;
    rectangle_first.y_pixels = rows_start * tile_height;
    rectangle_first.width_pixels =
        ((rows == 1 ? row_last_end : pitch_tiles) - row_first_start) * tile_width;
    rectangle_first.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_first, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
    if (rows == 1) {
      return rectangle_count;
    }
  }
  uint32_t mid_rows_start = rows_start + 1;
  uint32_t mid_rows = rows - 2;
  if (!row_first_start) {
    --mid_rows_start;
    ++mid_rows;
  }
  if (row_last_end == pitch_tiles) {
    ++mid_rows;
  }
  if (mid_rows) {
    Rectangle rectangle_mid;
    rectangle_mid.x_pixels = 0;
    rectangle_mid.y_pixels = mid_rows_start * tile_height;
    rectangle_mid.width_pixels = pitch_tiles * tile_width;
    rectangle_mid.height_pixels = mid_rows * tile_height;
    rectangle_count += AddRectangle(
        rectangle_mid, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  if (row_last_end != pitch_tiles) {
    Rectangle rectangle_last;
    rectangle_last.x_pixels = 0;
    rectangle_last.y_pixels = (rows_end - 1) * tile_height;
    rectangle_last.width_pixels = row_last_end * tile_width;
    rectangle_last.height_pixels = tile_height;
    rectangle_count += AddRectangle(
        rectangle_last, rectangles_out ? rectangles_out + rectangle_count : nullptr, cutout);
  }
  assert_true(rectangle_count <= (cutout ? kMaxRectanglesWithCutout : kMaxRectanglesWithoutCutout));
  return rectangle_count;
}

uint32_t RenderTargetCache::Transfer::AddRectangle(const Rectangle& rectangle,
                                                   Rectangle* rectangles_out,
                                                   const Rectangle* cutout) {
  uint32_t rectangle_right = rectangle.x_pixels + rectangle.width_pixels;
  uint32_t rectangle_bottom = rectangle.y_pixels + rectangle.height_pixels;
  // If nothing to cut out (no region specified, or no intersection - if the
  // cutout region is in the middle on Y, but completely to the left / right on
  // X, don't split), add the whole rectangle.
  if (!cutout || !cutout->width_pixels || !cutout->height_pixels ||
      cutout->x_pixels >= rectangle_right ||
      cutout->x_pixels + cutout->width_pixels <= rectangle.x_pixels ||
      cutout->y_pixels >= rectangle_bottom ||
      cutout->y_pixels + cutout->height_pixels <= rectangle.y_pixels) {
    if (rectangles_out) {
      rectangles_out[0] = rectangle;
    }
    return 1;
  }
  uint32_t rectangle_count = 0;
  uint32_t cutout_right = cutout->x_pixels + cutout->width_pixels;
  uint32_t cutout_bottom = cutout->y_pixels + cutout->height_pixels;
  // Upper part after cutout.
  if (cutout->y_pixels > rectangle.y_pixels) {
    // The completely outside case has already been checked.
    assert_true(cutout->y_pixels < rectangle_bottom);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = rectangle.y_pixels;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      // cutout->y_pixels is already known to be < rectangle_bottom, no need for
      // min(cutout->y_pixels - rectangle.y_pixels, rectangle.height_pixels).
      rectangle_upper.height_pixels = cutout->y_pixels - rectangle.y_pixels;
    }
    ++rectangle_count;
  }
  // Middle part after cutout.
  uint32_t middle_top = std::max(cutout->y_pixels, rectangle.y_pixels);
  uint32_t middle_height = std::min(cutout_bottom, rectangle_bottom) - middle_top;
  // Middle left.
  if (cutout->x_pixels > rectangle.x_pixels) {
    assert_true(cutout->x_pixels < rectangle_right);
    if (rectangles_out) {
      Rectangle& rectangle_middle_left = rectangles_out[rectangle_count];
      rectangle_middle_left.x_pixels = rectangle.x_pixels;
      rectangle_middle_left.y_pixels = middle_top;
      rectangle_middle_left.width_pixels = cutout->x_pixels - rectangle.x_pixels;
      rectangle_middle_left.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  // Middle right.
  if (cutout_right < rectangle_right) {
    assert_true(cutout_right > rectangle.x_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_middle_right = rectangles_out[rectangle_count];
      rectangle_middle_right.x_pixels = cutout_right;
      rectangle_middle_right.y_pixels = middle_top;
      rectangle_middle_right.width_pixels = rectangle_right - cutout_right;
      rectangle_middle_right.height_pixels = middle_height;
    }
    ++rectangle_count;
  }
  // Lower part after cutout.
  if (cutout_bottom < rectangle_bottom) {
    assert_true(cutout_bottom > rectangle.y_pixels);
    if (rectangles_out) {
      Rectangle& rectangle_upper = rectangles_out[rectangle_count];
      rectangle_upper.x_pixels = rectangle.x_pixels;
      rectangle_upper.y_pixels = cutout_bottom;
      rectangle_upper.width_pixels = rectangle.width_pixels;
      rectangle_upper.height_pixels = rectangle_bottom - cutout_bottom;
    }
    ++rectangle_count;
  }
  assert_true(rectangle_count <= kMaxCutoutBorderRectangles);
  return rectangle_count;
}

RenderTargetCache::~RenderTargetCache() {
  ShutdownCommon();
}

void RenderTargetCache::InitializeCommon() {
  assert_true(ownership_ranges_.empty());
  // MCLA-R l123: the raw RenderTargetKey bits the below audit and
  // edram_extended.h name (debug builds).
  RenderTargetKey key_layout_probe;
  key_layout_probe.edram_tall = 1;
  assert_true(key_layout_probe.key == (uint32_t(1) << edram_ext::kRenderTargetKeyTallBit));
  key_layout_probe.edram_tall = 0;
  key_layout_probe.SetBaseTiles(uint32_t(1) << xenos::kEdramBaseTilesBits);
  assert_true(key_layout_probe.key == (uint32_t(1) << kBelowKeyBaseBit11Shift));
  (void)key_layout_probe;
  BumpUpdateEpoch();
  ownership_ranges_.emplace(std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
                            std::forward_as_tuple(edram_tile_count_, RenderTargetKey(),
                                                  RenderTargetKey(), RenderTargetKey()));
}

void RenderTargetCache::DestroyAllRenderTargets(bool shutting_down) {
  BumpUpdateEpoch();
  // M11 l112: no owners left. l113: nothing owed, nothing to perform (the
  // render targets are destroyed).
  below_audit_.Reset();
  deferred_claim_transfers_.clear();
  ownership_ranges_.clear();
  if (!shutting_down) {
    ownership_ranges_.emplace(std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
                              std::forward_as_tuple(edram_tile_count_, RenderTargetKey(),
                                                    RenderTargetKey(), RenderTargetKey()));
  }

  for (const auto& render_target_pair : render_targets_) {
    if (render_target_pair.second) {
      delete render_target_pair.second;
    }
  }
  render_targets_.clear();
}

void RenderTargetCache::ShutdownCommon() {
  DestroyAllRenderTargets(true);
}

void RenderTargetCache::ClearCache() {
  BumpUpdateEpoch();
  // Keep only render targets currently owning any EDRAM data.
  if (!render_targets_.empty()) {
    std::unordered_set<RenderTargetKey, RenderTargetKey::Hasher> used_render_targets;
    for (const auto& ownership_range_pair : ownership_ranges_) {
      const OwnershipRange& ownership_range = ownership_range_pair.second;
      if (!ownership_range.render_target.IsEmpty()) {
        used_render_targets.emplace(ownership_range.render_target);
      }
      if (!ownership_range.host_depth_render_target_unorm24.IsEmpty()) {
        used_render_targets.emplace(ownership_range.host_depth_render_target_unorm24);
      }
      if (!ownership_range.host_depth_render_target_float24.IsEmpty()) {
        used_render_targets.emplace(ownership_range.host_depth_render_target_float24);
      }
    }
    // M11 l113: the clearers owed a deferred claim own those tiles under the
    // unbounded semantics; the render targets of queued completion transfers
    // are still to be read and written.
    below_audit_.ForEachRealClearer([&](uint32_t clearer) {
      RenderTargetKey key;
      key.key = clearer;
      used_render_targets.emplace(key);
    });
    for (const DeferredClaimTransfers& pending : deferred_claim_transfers_) {
      if (pending.render_target) {
        used_render_targets.emplace(pending.render_target->key());
      }
      for (const Transfer& transfer : pending.transfers) {
        if (transfer.source) {
          used_render_targets.emplace(transfer.source->key());
        }
        if (transfer.host_depth_source) {
          used_render_targets.emplace(transfer.host_depth_source->key());
        }
      }
    }
    if (render_targets_.size() != used_render_targets.size()) {
      typename decltype(render_targets_)::iterator it_next;
      for (auto it = render_targets_.begin(); it != render_targets_.end(); it = it_next) {
        it_next = std::next(it);
        if (!it->second) {
          render_targets_.erase(it);
          continue;
        }
        if (used_render_targets.find(it->second->key()) == used_render_targets.end()) {
          delete it->second;
          render_targets_.erase(it);
        }
      }
    }
  }
}

void RenderTargetCache::BeginFrame() {
  ResetAccumulatedRenderTargets();
}

// M11 l112: extent_below_audit.h decodes raw RenderTargetKey values.
static_assert(xenos::kEdramBaseTilesBits == kBelowKeyBaseBits &&
                  xenos::kMsaaSamplesBits == kBelowKeyMsaaBits &&
                  xenos::kRenderTargetFormatBits == kBelowKeyFormatBits &&
                  xenos::kEdramTileCount == kBelowEdramTiles,
              "the below audit's key layout");
// MCLA-R l123: base bit 11 (l122) and the tall bit in the raw key; the
// layout itself is checked in InitializeCommon (bit-field positions).
static_assert(kBelowKeyBaseBit11Shift == kBelowKeyBaseBits + kBelowKeyPitchBits +
                                             kBelowKeyMsaaBits + 1 + kBelowKeyFormatBits &&
                  kBelowKeyTallShift == kBelowKeyBaseBit11Shift + 1 &&
                  kBelowKeyTallShift == edram_ext::kRenderTargetKeyTallBit,
              "the l123 key bits");

bool RenderTargetCache::Update(bool is_rasterization_done,
                               reg::RB_DEPTHCONTROL normalized_depth_control,
                               uint32_t normalized_color_mask, const Shader& vertex_shader) {
  const RegisterFile& regs = register_file();
  bool interlock_barrier_only = GetPath() == Path::kPixelShaderInterlock;

  // M11 l110 (d3d12_draw_extent_from_rect): the bound is for this Update only.
  const uint32_t extent_bound_rows = next_extent_bound_rows_;
  const bool extent_bound_apply = next_extent_bound_apply_ && !interlock_barrier_only;
  // M11 l113: the ranges this bound leaves are owed to their clearer.
  const bool extent_bound_deferred = extent_bound_apply && next_extent_bound_deferred_;
  const bool extent_bound_exact = next_extent_bound_exact_;
  next_extent_bound_rows_ = UINT32_MAX;
  next_extent_bound_apply_ = false;
  next_extent_bound_deferred_ = false;
  next_extent_bound_exact_ = true;
  last_update_height_estimated_ = 0;
  last_update_height_bounded_ = 0;
  std::memset(last_update_rt_length_tiles_, 0, sizeof(last_update_rt_length_tiles_));
  std::memset(last_update_rt_length_bounded_tiles_, 0,
              sizeof(last_update_rt_length_bounded_tiles_));

  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  xenos::MsaaSamples msaa_samples = rb_surface_info.msaa_samples;
  assert_true(msaa_samples <= xenos::MsaaSamples::k4X);
  if (msaa_samples > xenos::MsaaSamples::k4X) {
    // Safety check because a lot of code assumes up to 4x.
    assert_always();
    REXGPU_ERROR("{}x MSAA requested by the guest, Xenos only supports up to 4x",
                 uint32_t(1) << uint32_t(msaa_samples));
    return false;
  }
  uint32_t msaa_samples_x_log2 = uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pitch_pixels = rb_surface_info.surface_pitch;
  // surface_pitch 0 should be handled in disabling rasterization (hopefully
  // it's safe to assume that).
  assert_true(pitch_pixels || !is_rasterization_done);
  if (!pitch_pixels) {
    is_rasterization_done = false;
  } else if (pitch_pixels > xenos::kTexture2DCubeMaxWidthHeight) {
    REXGPU_ERROR(
        "Surface pitch {} larger than the maximum texture width {} specified "
        "by the guest",
        pitch_pixels, xenos::kTexture2DCubeMaxWidthHeight);
    return false;
  }
  uint32_t pitch_tiles_at_32bpp =
      ((pitch_pixels << msaa_samples_x_log2) + (xenos::kEdramTileWidthSamples - 1)) /
      xenos::kEdramTileWidthSamples;
  if (!interlock_barrier_only) {
    uint32_t pitch_pixels_tile_aligned_scaled =
        pitch_tiles_at_32bpp * (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2) *
        draw_resolution_scale_x();
    uint32_t max_render_target_width = GetMaxRenderTargetWidth();
    if (pitch_pixels_tile_aligned_scaled > max_render_target_width) {
      // TODO(Triang3l): If really needed for some game on some device, clamp
      // the pitch and generate multiple ranges (each for every row of tiles)
      // with gaps for padding. Very few PowerVR GPUs have 4096, not 8192, as
      // the limit, though with 8192 (on Mali) the actual limit for Xenia is
      // 8160 because tile padding is stored - but 8192 should be extremely rare
      // anyway.
      REXGPU_ERROR(
          "Surface pitch aligned to EDRAM tiles and resolution-scaled {} "
          "larger than the maximum host render target width {}",
          pitch_pixels_tile_aligned_scaled, max_render_target_width);
      return false;
    }
  }

  // Get used render targets.
  // [0] is depth / stencil where relevant, [1...4] is color.
  // Depth / stencil testing / writing is before color in the pipeline.
  uint32_t depth_and_color_rts_used_bits = 0;
  // depth_and_color_rts_used_bits -> EDRAM base.
  uint32_t edram_bases[1 + xenos::kMaxColorRenderTargets];
  uint32_t resource_formats[1 + xenos::kMaxColorRenderTargets];
  uint32_t rts_are_64bpp = 0;
  if (is_rasterization_done) {
    if (normalized_depth_control.z_enable || normalized_depth_control.stencil_enable) {
      depth_and_color_rts_used_bits |= 1;
      auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
      // MCLA-R l122: = depth_base in the standard mode (bit 11 ignored).
      edram_bases[0] = rb_depth_info.GetDepthBase(edram_tile_count_);
      // With pixel shader interlock, always the same addressing disregarding
      // the format.
      resource_formats[0] = interlock_barrier_only ? 0 : uint32_t(rb_depth_info.depth_format);
    }
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (!(normalized_color_mask & (uint32_t(0b1111) << (4 * i)))) {
        continue;
      }
      auto color_info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
      uint32_t rt_bit_index = 1 + i;
      depth_and_color_rts_used_bits |= uint32_t(1) << rt_bit_index;
      edram_bases[rt_bit_index] = color_info.GetColorBase(edram_tile_count_);
      xenos::ColorRenderTargetFormat color_format =
          regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]).color_format;
      bool is_64bpp = xenos::IsColorRenderTargetFormat64bpp(color_format);
      if (is_64bpp) {
        rts_are_64bpp |= uint32_t(1) << rt_bit_index;
      }
      xenos::ColorRenderTargetFormat color_resource_format;
      if (interlock_barrier_only) {
        // Only changes in mapping between coordinates and addresses are
        // interesting (along with access overlap between draw calls), thus only
        // pixel size is relevant.
        color_resource_format = is_64bpp ? xenos::ColorRenderTargetFormat::k_16_16_16_16
                                         : xenos::ColorRenderTargetFormat::k_8_8_8_8;
      } else {
        color_resource_format = GetColorResourceFormat(xenos::GetStorageColorFormat(color_format));
      }
      resource_formats[rt_bit_index] = uint32_t(color_resource_format);
    }
  }

  uint32_t rts_remaining;
  uint32_t rt_index;

  // Eliminate other bound render targets if their EDRAM base conflicts with
  // another render target - it's an error in most host implementations to bind
  // the same render target into multiple slots, also the behavior would be
  // unpredictable if that happens.
  // Depth is considered the least important as it's earlier in the pipeline
  // (issues caused by color and depth render target collisions haven't been
  // found yet), but render targets with smaller index are considered more
  // important - specifically, because of the usage in the lighting pass of
  // 4D5307E6, which can be checked in the vertical look calibration sequence in
  // the beginning of the game: if render target 0 is removed in favor of 1, the
  // characters and the world will be too dark, like fully in shadow -
  // especially prominent on the helmet. This happens because the shader picks
  // between two render targets to write dynamically (though with a static, bool
  // constant condition), but all other state is set up in a way that implies
  // the same render target being bound twice. On Direct3D 9, if you don't write
  // to a color pixel shader output on the control flow that was taken, the
  // render target will not be written to. However, this has been relaxed in
  // Direct3D 10, where if the shader declares an output, it's assumed to be
  // always written (or with an undefined value otherwise).
  rts_remaining = depth_and_color_rts_used_bits & ~(uint32_t(1));
  while (rex::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(uint32_t(1) << rt_index);
    uint32_t edram_base = edram_bases[rt_index];
    uint32_t rts_other_remaining =
        depth_and_color_rts_used_bits & (~((uint32_t(1) << (rt_index + 1)) - 1) | uint32_t(1));
    uint32_t rt_other_index;
    while (rex::bit_scan_forward(rts_other_remaining, &rt_other_index)) {
      rts_other_remaining &= ~(uint32_t(1) << rt_other_index);
      if (edram_bases[rt_other_index] == edram_base) {
        depth_and_color_rts_used_bits &= ~(uint32_t(1) << rt_other_index);
      }
    }
  }

  // Clear ownership transfers before adding any.
  if (!interlock_barrier_only) {
    for (size_t i = 0; i < rex::countof(last_update_transfers_); ++i) {
      last_update_transfers_[i].clear();
    }
  }

  if (!depth_and_color_rts_used_bits) {
    // Nothing to bind, don't waste time on things like memexport-only draws -
    // just check if old bindings can still be used.
    std::memset(last_update_used_render_targets_, 0, sizeof(last_update_used_render_targets_));
    if (are_accumulated_render_targets_valid_) {
      for (size_t i = 0; i < rex::countof(last_update_accumulated_render_targets_); ++i) {
        const RenderTarget* render_target = last_update_accumulated_render_targets_[i];
        if (!render_target) {
          continue;
        }
        RenderTargetKey rt_key = render_target->key();
        if (rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            rt_key.msaa_samples != msaa_samples) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    if (!are_accumulated_render_targets_valid_) {
      std::memset(last_update_accumulated_render_targets_, 0,
                  sizeof(last_update_accumulated_render_targets_));
    }
    return true;
  }

  // Estimate height used by render targets (for color for writes, for depth /
  // stencil for both reads and writes) from various sources.
  uint32_t height_used =
      std::min(GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples),
               draw_extent_estimator_.EstimateMaxY(
                   interlock_barrier_only
                       ? REXCVAR_GET(execute_unclipped_draw_vs_on_cpu_for_psi_render_backend)
                       : true,
                   vertex_shader));
  // M11 l110 (d3d12_draw_extent_from_rect): the rectangle of a rectangle-list
  // draw bounds the rows it can write (draw_extent_rect.h); rows below stay
  // with their previous owner, as for any draw with a smaller scissor.
  last_update_height_estimated_ = height_used;
  const uint32_t height_bounded = std::min(height_used, extent_bound_rows);
  last_update_height_bounded_ = height_bounded;
  if (extent_bound_apply) {
    height_used = height_bounded;
  }

  // Sorted by EDRAM base and then by index in the pipeline - for simplicity,
  // treat render targets placed closer to the end of the EDRAM as truncating
  // the previous one (and in case multiple render targets are placed at the
  // same EDRAM base, though normally this shouldn't happen, treat the color
  // ones as more important than the depth one, which may be not needed and just
  // a leftover if the draw, for instance, has depth / stencil happening to be
  // always passing and never writing with the current state, and also because
  // depth testing has to happen before the color is written). Overall it's
  // normal for estimated EDRAM ranges of render targets to intersect if drawing
  // without a viewport (as there's nothing to clamp the estimated height) and
  // multiple render targets are bound.
  std::pair<uint32_t, uint32_t> edram_bases_sorted[1 + xenos::kMaxColorRenderTargets];
  uint32_t edram_bases_sorted_count = 0;
  rts_remaining = depth_and_color_rts_used_bits;
  while (rex::bit_scan_forward(rts_remaining, &rt_index)) {
    rts_remaining &= ~(uint32_t(1) << rt_index);
    edram_bases_sorted[edram_bases_sorted_count++] =
        std::make_pair(edram_bases[rt_index], rt_index);
  }
  std::sort(edram_bases_sorted, edram_bases_sorted + edram_bases_sorted_count);
  // "As if it was 64bpp" (contribution of 32bpp render targets multiplied by 2,
  // and clamping for 32bpp render targets divides this by 2) because 32bpp
  // render targets can be combined with twice as long 64bpp render targets. An
  // example is the 4541099D menu background (1-sample 1152x720, or 1200x720
  // after rounding to tiles, with a 32bpp depth buffer at 0 requiring 675
  // tiles, and a 64bpp color buffer at 675 requiring 1350 tiles, but the
  // smallest distance between two render target bases is 675 tiles).
  uint32_t rt_max_distance_tiles_at_64bpp = edram_tile_count_ * 2;
  if (REXCVAR_GET(mrt_edram_used_range_clamp_to_min) && edram_bases_sorted_count >= 2) {
    for (uint32_t i = 1; i < edram_bases_sorted_count; ++i) {
      const std::pair<uint32_t, uint32_t>& rt_base_prev = edram_bases_sorted[i - 1];
      rt_max_distance_tiles_at_64bpp =
          std::min(rt_max_distance_tiles_at_64bpp,
                   (edram_bases_sorted[i].first - rt_base_prev.first)
                       << (((rts_are_64bpp >> rt_base_prev.second) & 1) ^ 1));
    }
    // Clamp to the distance from the last render target to the first with
    // EDRAM addressing wrapping.
    const std::pair<uint32_t, uint32_t>& rt_base_last =
        edram_bases_sorted[edram_bases_sorted_count - 1];
    rt_max_distance_tiles_at_64bpp =
        std::min(rt_max_distance_tiles_at_64bpp,
                 (edram_tile_count_ + edram_bases_sorted[0].first - rt_base_last.first)
                     << (((rts_are_64bpp >> rt_base_last.second) & 1) ^ 1));
  }

  // Make sure all the needed render targets are created, and gather lengths of
  // ranges used by each render target.
  RenderTargetKey rt_keys[1 + xenos::kMaxColorRenderTargets];
  RenderTarget* rts[1 + xenos::kMaxColorRenderTargets];
  uint32_t rt_lengths_tiles[1 + xenos::kMaxColorRenderTargets];
  uint32_t length_used_tiles_at_32bpp =
      ((height_used << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X)) +
       (xenos::kEdramTileHeightSamples - 1)) /
      xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp;
  const uint32_t length_bounded_tiles_at_32bpp =
      ((height_bounded << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X)) +
       (xenos::kEdramTileHeightSamples - 1)) /
      xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp;
  // M11 l112: the length without the bound (as without d3d12_draw_extent_from_rect).
  const uint32_t length_estimated_tiles_at_32bpp =
      ((last_update_height_estimated_ << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X)) +
       (xenos::kEdramTileHeightSamples - 1)) /
      xenos::kEdramTileHeightSamples * pitch_tiles_at_32bpp;
  below_pending_.clear();
  // MCLA-R l123: the lengths first, then the keys and the render targets: in
  // the extended mode the lengths decide whether the draw's render targets
  // are the tall ones (edram_extended.h NeedsTallRenderTarget). In the
  // standard mode the keys, lengths and render-target creation order are
  // those of l122 (draw_edram_tall stays false, nothing is clamped).
  uint32_t rt_estimated_tiles[1 + xenos::kMaxColorRenderTargets] = {};
  const bool extent_below_gather = extent_bound_rows != UINT32_MAX && !interlock_barrier_only;
  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
    uint32_t rt_base = rt_base_index.first;
    uint32_t rt_bit_index = rt_base_index.second;
    RenderTargetKey& rt_key = rt_keys[rt_bit_index];
    rt_key.SetBaseTiles(rt_base);
    rt_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    rt_key.msaa_samples = msaa_samples;
    rt_key.is_depth = rt_bit_index == 0;
    rt_key.resource_format = resource_formats[rt_bit_index];
    uint32_t rt_is_64bpp = (rts_are_64bpp >> rt_bit_index) & 1;
    // The last render target can occupy the EDRAM until the base of the first
    // render target (itself in case of 1 render target) with EDRAM addressing
    // wrapping.
    rt_lengths_tiles[i] = std::min(std::min(length_used_tiles_at_32bpp << rt_is_64bpp,
                                            rt_max_distance_tiles_at_64bpp >> (rt_is_64bpp ^ 1)),
                                   ((i + 1 < edram_bases_sorted_count)
                                        ? edram_bases_sorted[i + 1].first
                                        : (edram_tile_count_ + edram_bases_sorted[0].first)) -
                                       rt_base);
    // M11 l112 (KI-084, extent_below_audit.h): the estimated (unbounded)
    // length, for the tiles the bound leaves (gathered below).
    if (extent_below_gather) {
      rt_estimated_tiles[i] =
          std::min(std::min(length_estimated_tiles_at_32bpp << rt_is_64bpp,
                            rt_max_distance_tiles_at_64bpp >> (rt_is_64bpp ^ 1)),
                   ((i + 1 < edram_bases_sorted_count)
                        ? edram_bases_sorted[i + 1].first
                        : (edram_tile_count_ + edram_bases_sorted[0].first)) -
                       rt_base);
    }
  }
  // MCLA-R l123 (extended EDRAM): the draw's render targets are tall when a
  // claim (the bounded one or, for the deferred claims, the estimated one)
  // goes past what the standard-height render target covers and the height
  // estimate is a real bound (below the render-target height cap: an estimate
  // at the cap, such as a scissor of 8192 rows without a viewport, does not
  // make a surface tall), or when a tall render target of one of them already
  // exists (sticky). All of a draw's render targets get the same height, as
  // in the standard mode. Without tall render targets every length is clamped
  // to the standard coverage: a draw cannot write past the host render target
  // it is bound to, so claiming beyond it would only move ownership of tiles
  // the draw cannot write (in the standard mode the coverage is never below
  // the length, the tile count is 2048).
  bool draw_edram_tall = false;
  if (IsEdramExtended() && !interlock_barrier_only) {
    const bool height_estimate_bounded =
        last_update_height_estimated_ < GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples);
    for (uint32_t i = 0; i < edram_bases_sorted_count && !draw_edram_tall; ++i) {
      const RenderTargetKey rt_key = rt_keys[edram_bases_sorted[i].second];
      draw_edram_tall =
          (height_estimate_bounded &&
           KeyNeedsEdramTall(rt_key, std::max(rt_lengths_tiles[i], rt_estimated_tiles[i]))) ||
          EdramTallRenderTargetExists(rt_key);
    }
    const uint32_t standard_rows =
        GetRenderTargetTileRows(pitch_tiles_at_32bpp, msaa_samples, xenos::kEdramTileCount);
    // When the guest / host height clamps make both heights equal, nothing is
    // clamped (the l122 lengths, the render target is the same size).
    const bool clamp_to_standard =
        !draw_edram_tall &&
        GetRenderTargetTileRows(pitch_tiles_at_32bpp, msaa_samples, edram_tile_count_) >
            standard_rows;
    for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
      const uint32_t rt_bit_index = edram_bases_sorted[i].second;
      rt_keys[rt_bit_index].edram_tall = uint32_t(draw_edram_tall);
      if (clamp_to_standard) {
        const uint32_t covered = edram_ext::RenderTargetCoveredTiles(
            standard_rows, pitch_tiles_at_32bpp, ((rts_are_64bpp >> rt_bit_index) & 1) != 0);
        rt_lengths_tiles[i] = std::min(rt_lengths_tiles[i], covered);
        rt_estimated_tiles[i] = std::min(rt_estimated_tiles[i], covered);
      }
    }
  }
  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
    uint32_t rt_bit_index = rt_base_index.second;
    const RenderTargetKey& rt_key = rt_keys[rt_bit_index];
    if (!interlock_barrier_only) {
      RenderTarget* render_target = GetOrCreateRenderTarget(rt_key);
      if (!render_target) {
        return false;
      }
      rts[rt_bit_index] = render_target;
    }
    uint32_t rt_is_64bpp = (rts_are_64bpp >> rt_bit_index) & 1;
    // M11 l110: the claimed and the bounded lengths (verify counters).
    last_update_rt_length_tiles_[rt_bit_index] = rt_lengths_tiles[i];
    last_update_rt_length_bounded_tiles_[rt_bit_index] =
        std::min(rt_lengths_tiles[i], length_bounded_tiles_at_32bpp << rt_is_64bpp);
    // M11 l112 (KI-084, extent_below_audit.h): the tiles between the bounded
    // and the estimated length whose owner is another render target are left
    // with it by the bound (applied) or would be (verify). Gathered before the
    // ownership changes below, recorded after them.
    if (extent_below_gather) {
      const uint32_t estimated_tiles = rt_estimated_tiles[i];
      const uint32_t bounded_tiles =
          std::min(estimated_tiles, length_bounded_tiles_at_32bpp << rt_is_64bpp);
      if (bounded_tiles < estimated_tiles) {
        GatherBelowPending(rt_key, bounded_tiles, estimated_tiles - bounded_tiles);
      }
    }
  }

  if (interlock_barrier_only) {
    // Because a full pixel shader interlock barrier may clear the ownership map
    // (since it flushes all previous writes, and there's no need for another
    // barrier if an overlap is encountered later between pre-barrier and
    // post-barrier usages), check if any overlap requiring a barrier happens,
    // and then insert the barrier if needed.
    bool interlock_barrier_needed = false;
    for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
      const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
      if (WouldOwnershipChangeRequireTransfers(rt_keys[rt_base_index.second], 0,
                                               rt_lengths_tiles[i])) {
        interlock_barrier_needed = true;
        break;
      }
    }
    if (interlock_barrier_needed) {
      RequestPixelShaderInterlockBarrier();
    }
  }

  // From now on ownership transfers should succeed for simplicity and
  // consistency, even if they fail in the implementation (just ignore that and
  // draw with whatever contents currently are in the render target in this
  // case).

  for (uint32_t i = 0; i < edram_bases_sorted_count; ++i) {
    const std::pair<uint32_t, uint32_t>& rt_base_index = edram_bases_sorted[i];
    uint32_t rt_bit_index = rt_base_index.second;
    ChangeOwnership(rt_keys[rt_bit_index], 0, rt_lengths_tiles[i],
                    interlock_barrier_only ? nullptr : &last_update_transfers_[rt_bit_index]);
  }
  // M11 l112: after this Update's own claims (with the verify they cover the
  // ranges themselves). l113: with the bound applied and deferred claims on,
  // the ranges are owed to the clearer (real); a newer leave over a real range
  // of another clearer, or the capacity, may complete older ones first.
  if (!below_pending_.empty()) {
    const bool below_real = extent_bound_deferred;
    std::vector<BelowCompletion> completions;
    for (const BelowPending& pending : below_pending_) {
      below_audit_.Leave(pending.start, pending.length, pending.clearer, pending.owner, below_real,
                         &completions, extent_bound_exact);
    }
    below_pending_.clear();
    PerformBelowCompletions(completions);
  }

  if (interlock_barrier_only) {
    // No copying transfers or render target bindings - only needed the barrier.
    return true;
  }

  // If everything succeeded, update the used render targets.
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    last_update_used_render_targets_[i] =
        (depth_and_color_rts_used_bits & (uint32_t(1) << i)) ? rts[i] : nullptr;
  }
  if (are_accumulated_render_targets_valid_) {
    // Check if the only re-enabling a previously bound render target.
    for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      RenderTarget* current_rt =
          (depth_and_color_rts_used_bits & (uint32_t(1) << i)) ? rts[i] : nullptr;
      const RenderTarget* accumulated_rt = last_update_accumulated_render_targets_[i];
      if (!accumulated_rt) {
        if (current_rt) {
          // Binding a totally new render target - won't keep the existing
          // render pass anyway, no much need to try to re-enable previously
          // disabled render targets in other slots as well, even though that
          // would be valid.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
        // Append the new render target.
        last_update_accumulated_render_targets_[i] = current_rt;
        continue;
      }
      if (current_rt) {
        if (current_rt != accumulated_rt) {
          // Changing a render target in a slot.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      } else {
        RenderTargetKey accumulated_rt_key = accumulated_rt->key();
        // MCLA-R l123: nor a render target of the other height (the bound
        // render targets keep one size, as in the standard mode; always equal
        // there).
        if (accumulated_rt_key.pitch_tiles_at_32bpp != pitch_tiles_at_32bpp ||
            accumulated_rt_key.msaa_samples != msaa_samples ||
            accumulated_rt_key.edram_tall != uint32_t(draw_edram_tall)) {
          // The previously bound render target is incompatible with the
          // current surface info.
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
    // Make sure the same render target isn't bound into two different slots
    // over time.
    for (uint32_t i = 1;
         are_accumulated_render_targets_valid_ && i < 1 + xenos::kMaxColorRenderTargets; ++i) {
      const RenderTarget* render_target = last_update_accumulated_render_targets_[i];
      if (!render_target) {
        continue;
      }
      for (uint32_t j = 0; j < i; ++j) {
        if (last_update_accumulated_render_targets_[j] == render_target) {
          are_accumulated_render_targets_valid_ = false;
          break;
        }
      }
    }
  }
  if (!are_accumulated_render_targets_valid_) {
    std::memcpy(last_update_accumulated_render_targets_, last_update_used_render_targets_,
                sizeof(last_update_accumulated_render_targets_));
    are_accumulated_render_targets_valid_ = true;
  }

  return true;
}

uint32_t RenderTargetCache::GetLastUpdateBoundRenderTargets(
    uint32_t* depth_and_color_formats_out) const {
  if (GetPath() != Path::kHostRenderTargets) {
    if (depth_and_color_formats_out) {
      std::memset(depth_and_color_formats_out, 0,
                  sizeof(uint32_t) * (1 + xenos::kMaxColorRenderTargets));
    }
    return 0;
  }
  uint32_t rts_used = 0;
  for (uint32_t i = 0; i < 1 + xenos::kMaxColorRenderTargets; ++i) {
    const RenderTarget* render_target = last_update_accumulated_render_targets_[i];
    if (!render_target) {
      if (depth_and_color_formats_out) {
        depth_and_color_formats_out[i] = 0;
      }
      continue;
    }
    rts_used |= uint32_t(1) << i;
    if (depth_and_color_formats_out) {
      depth_and_color_formats_out[i] = render_target->key().resource_format;
    }
  }
  return rts_used;
}

uint32_t RenderTargetCache::GetRenderTargetTileRows(uint32_t pitch_tiles_at_32bpp,
                                                    xenos::MsaaSamples msaa_samples,
                                                    uint32_t tile_count) const {
  if (!pitch_tiles_at_32bpp) {
    return 0;
  }
  // Down to the beginning of the render target in the next 11-bit EDRAM
  // addressing period (MCLA-R l122: of the runtime tile count; MCLA-R l123: of
  // tile_count, 2048 for a standard-height key in either mode).
  uint32_t tile_rows = edram_ext::RenderTargetTileRows(pitch_tiles_at_32bpp, tile_count);
  // Clamp to the guest limit (tile padding should exceed it) and to the host
  // limit (tile padding mustn't exceed it).
  static_assert(!(xenos::kTexture2DCubeMaxWidthHeight % xenos::kEdramTileHeightSamples),
                "Maximum guest render target height is assumed to always be a multiple "
                "of an EDRAM tile height");
  uint32_t max_height_scaled = std::min(
      xenos::kTexture2DCubeMaxWidthHeight * draw_resolution_scale_y(), GetMaxRenderTargetHeight());
  uint32_t msaa_samples_y_log2 = uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  uint32_t tile_height_samples_scaled = xenos::kEdramTileHeightSamples * draw_resolution_scale_y();
  tile_rows =
      std::min(tile_rows, (max_height_scaled << msaa_samples_y_log2) / tile_height_samples_scaled);
  assert_not_zero(tile_rows);
  return tile_rows;
}

uint32_t RenderTargetCache::GetRenderTargetHeight(uint32_t pitch_tiles_at_32bpp,
                                                  xenos::MsaaSamples msaa_samples) const {
  // MCLA-R l123: the largest height (all of the runtime tile count).
  uint32_t msaa_samples_y_log2 = uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  return GetRenderTargetTileRows(pitch_tiles_at_32bpp, msaa_samples, edram_tile_count_) *
         (xenos::kEdramTileHeightSamples >> msaa_samples_y_log2);
}

uint32_t RenderTargetCache::GetRenderTargetHeight(RenderTargetKey key) const {
  // MCLA-R l123: the standard height unless the key is tall (the standard
  // mode never sets the bit: then this equals the function above).
  uint32_t msaa_samples_y_log2 = uint32_t(key.msaa_samples >= xenos::MsaaSamples::k2X);
  return GetRenderTargetTileRows(key.pitch_tiles_at_32bpp, key.msaa_samples,
                                 key.edram_tall ? edram_tile_count_ : xenos::kEdramTileCount) *
         (xenos::kEdramTileHeightSamples >> msaa_samples_y_log2);
}

bool RenderTargetCache::KeyNeedsEdramTall(RenderTargetKey key,
                                          uint32_t end_tiles_base_relative) const {
  if (!IsEdramExtended() || !key.pitch_tiles_at_32bpp) {
    return false;
  }
  return edram_ext::NeedsTallRenderTarget(
      end_tiles_base_relative,
      GetRenderTargetTileRows(key.pitch_tiles_at_32bpp, key.msaa_samples, xenos::kEdramTileCount),
      GetRenderTargetTileRows(key.pitch_tiles_at_32bpp, key.msaa_samples, edram_tile_count_),
      key.pitch_tiles_at_32bpp, key.Is64bpp());
}

bool RenderTargetCache::EdramTallRenderTargetExists(RenderTargetKey key) const {
  if (!IsEdramExtended()) {
    return false;
  }
  key.edram_tall = 1;
  auto it = render_targets_.find(key);
  return it != render_targets_.end() && it->second != nullptr;
}

void RenderTargetCache::NoteEdramUse(const char* reason) {
  // MCLA-R l123 (MCLA_EDRAM_USE v=1): on change only, when the session's
  // highest claimed tile enters a new 256-tile bucket or a tall render target
  // was created; a log proves whether the tall path is exercised and how far
  // into the EDRAM the guest goes.
  const uint32_t bucket = edram_ext::EdramUseBucket(edram_use_highest_tile_);
  if (bucket == edram_use_logged_bucket_ && edram_use_tall_created_ == edram_use_logged_tall_) {
    return;
  }
  edram_use_logged_bucket_ = bucket;
  edram_use_logged_tall_ = edram_use_tall_created_;
  uint32_t tall_live = 0;
  uint32_t rts_live = 0;
  for (const auto& render_target_pair : render_targets_) {
    if (!render_target_pair.second) {
      continue;
    }
    ++rts_live;
    tall_live += render_target_pair.first.edram_tall;
  }
  REXGPU_INFO(
      "MCLA_EDRAM_USE v=1 reason={} mode={} tiles={} max_tile={} claims_beyond_2047={} "
      "tall_rts_created={} tall_rts_live={} rts_live={}",
      reason, IsEdramExtended() ? "extended" : "standard", edram_tile_count_,
      edram_use_highest_tile_, edram_use_claims_beyond_standard_, edram_use_tall_created_,
      tall_live, rts_live);
}

void RenderTargetCache::GetHostDepthStoreRectangleInfo(
    const Transfer::Rectangle& transfer_rectangle, xenos::MsaaSamples msaa_samples,
    HostDepthStoreRectangleConstant& rectangle_constant_out, uint32_t& group_count_x_out,
    uint32_t& group_count_y_out) const {
  // Initialize to all bits zeroed.
  HostDepthStoreRectangleConstant rectangle_constant;
  // 8 pixels is the resolve granularity, both clearing and tile size are
  // aligned to 8.
  assert_zero(transfer_rectangle.x_pixels & 7);
  assert_zero(transfer_rectangle.y_pixels & 7);
  assert_zero(transfer_rectangle.width_pixels & 7);
  assert_zero(transfer_rectangle.height_pixels & 7);
  assert_not_zero(transfer_rectangle.width_pixels);
  rectangle_constant.x_pixels_div_8 = transfer_rectangle.x_pixels >> 3;
  rectangle_constant.y_pixels_div_8 = transfer_rectangle.y_pixels >> 3;
  rectangle_constant.width_pixels_div_8_minus_1 = (transfer_rectangle.width_pixels >> 3) - 1;
  rectangle_constant_out = rectangle_constant;
  // 1 thread group = 64x8 host samples.
  uint32_t pixel_size_x = draw_resolution_scale_x()
                          << uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t pixel_size_y = draw_resolution_scale_y()
                          << uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  group_count_x_out = (transfer_rectangle.width_pixels * pixel_size_x + 63) >> 6;
  group_count_y_out = (transfer_rectangle.height_pixels * pixel_size_y) >> 3;
}

void RenderTargetCache::GetResolveCopyRectanglesToDump(
    uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch,
    std::vector<ResolveCopyDumpRectangle>& rectangles_out) const {
  rectangles_out.clear();
  assert_true(row_length <= pitch);
  row_length = std::min(row_length, pitch);
  if (!row_length || !rows) {
    return;
  }
  auto get_rectangles_in_extent = [&](uint32_t extent_start, uint32_t extent_end,
                                      uint32_t range_local_offset) {
    // Collect render targets owning ranges within the specified rectangle. The
    // first render target in the range may be before the lower_bound, only
    // being in the range with its tail.
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.cbegin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.cend(); ++it) {
      uint32_t range_global_start = std::max(it->first, extent_start);
      if (range_global_start >= extent_end) {
        break;
      }
      RenderTargetKey rt_key = it->second.render_target;
      if (rt_key.IsEmpty()) {
        continue;
      }
      // Merge with other render target ranges with the same current ownership,
      // but different depth ownership, since it's not relevant to resolving.
      while (it != ownership_ranges_.cend()) {
        auto it_next = std::next(it);
        if (it_next == ownership_ranges_.cend() || it_next->first >= extent_end ||
            it_next->second.render_target != rt_key) {
          break;
        }
        it = it_next;
      }

      uint32_t range_local_start =
          range_local_offset + std::max(range_global_start, extent_start) - base;
      uint32_t range_local_end =
          range_local_offset + std::min(it->second.end_tiles, extent_end) - base;
      assert_true(range_local_start < range_local_end);

      uint32_t rows_start = range_local_start / pitch;
      uint32_t rows_end = (range_local_end + (pitch - 1)) / pitch;
      uint32_t row_first_start = range_local_start - rows_start * pitch;
      if (row_first_start >= row_length) {
        // The first row starts within the pitch padding.
        if (rows_start + 1 < rows_end) {
          // Multiple rows - start at the second.
          ++rows_start;
          row_first_start = 0;
        } else {
          // Single row - nothing to dump.
          continue;
        }
      }

      auto it_rt = render_targets_.find(rt_key);
      assert_true(it_rt != render_targets_.cend());
      assert_not_null(it_rt->second);
      // Don't include pitch padding in the last row.
      rectangles_out.emplace_back(
          it_rt->second, rows_start, rows_end - rows_start, row_first_start,
          std::min(pitch - (rows_end * pitch - range_local_end), row_length));
    }
  };
  uint32_t resolve_area_end = base + (rows - 1) * pitch + row_length;
  get_rectangles_in_extent(base, std::min(resolve_area_end, edram_tile_count_), 0);
  if (resolve_area_end > edram_tile_count_) {
    // The resolve area goes to the next EDRAM addressing period.
    get_rectangles_in_extent(0, std::min(resolve_area_end & (edram_tile_count_ - 1), base),
                             edram_tile_count_);
  }
}

void RenderTargetCache::GetResolveCopyDispatchesToDump(
    uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch,
    std::vector<ResolveCopyDumpRectangle>& rectangles_out,
    std::vector<ResolveCopyDispatch>& dispatches_out) const {
  GetResolveCopyRectanglesToDump(base, row_length, rows, pitch, rectangles_out);
  dispatches_out.clear();
  for (uint32_t rectangle_index = 0; rectangle_index < uint32_t(rectangles_out.size());
       ++rectangle_index) {
    const ResolveCopyDumpRectangle& rectangle = rectangles_out[rectangle_index];
    ResolveCopyDumpRectangle::Dispatch
        rectangle_dispatches[ResolveCopyDumpRectangle::kMaxDispatches];
    uint32_t dispatch_count = rectangle.GetDispatches(pitch, row_length, rectangle_dispatches);
    for (uint32_t i = 0; i < dispatch_count; ++i) {
      dispatches_out.emplace_back(rectangle_index, rectangle_dispatches[i]);
    }
  }
}

bool RenderTargetCache::PrepareHostRenderTargetsResolveClear(
    const draw_util::ResolveInfo& resolve_info, Transfer::Rectangle& clear_rectangle_out,
    RenderTarget*& depth_render_target_out, std::vector<Transfer>& depth_transfers_out,
    RenderTarget*& color_render_target_out, std::vector<Transfer>& color_transfers_out) {
  assert_true(GetPath() == Path::kHostRenderTargets);

  uint32_t pitch_tiles_at_32bpp;
  uint32_t base_offset_tiles_at_32bpp;
  xenos::MsaaSamples msaa_samples;
  if (resolve_info.IsClearingDepth()) {
    pitch_tiles_at_32bpp = resolve_info.depth_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp =
        resolve_info.depth_edram_info.GetBaseTiles() - resolve_info.depth_original_base;
    msaa_samples = resolve_info.depth_edram_info.msaa_samples;
  } else if (resolve_info.IsClearingColor()) {
    pitch_tiles_at_32bpp = resolve_info.color_edram_info.pitch_tiles;
    base_offset_tiles_at_32bpp =
        resolve_info.color_edram_info.GetBaseTiles() - resolve_info.color_original_base;
    if (resolve_info.color_edram_info.format_is_64bpp) {
      assert_zero(pitch_tiles_at_32bpp & 1);
      pitch_tiles_at_32bpp >>= 1;
      assert_zero(base_offset_tiles_at_32bpp & 1);
      base_offset_tiles_at_32bpp >>= 1;
    }
    msaa_samples = resolve_info.color_edram_info.msaa_samples;
  } else {
    return false;
  }
  assert_true(msaa_samples <= xenos::MsaaSamples::k4X);
  if (!pitch_tiles_at_32bpp) {
    return false;
  }
  uint32_t msaa_samples_x_log2 = uint32_t(msaa_samples >= xenos::MsaaSamples::k4X);
  uint32_t msaa_samples_y_log2 = uint32_t(msaa_samples >= xenos::MsaaSamples::k2X);
  if (pitch_tiles_at_32bpp > ((xenos::kTexture2DCubeMaxWidthHeight << msaa_samples_x_log2) +
                              (xenos::kEdramTileWidthSamples - 1)) /
                                 xenos::kEdramTileWidthSamples) {
    REXGPU_ERROR(
        "Surface pitch in 80-sample groups {} at {}x MSAA larger than the "
        "maximum texture width {} specified by the guest in a resolve",
        pitch_tiles_at_32bpp, uint32_t(1) << uint32_t(msaa_samples),
        xenos::kTexture2DCubeMaxWidthHeight);
    return false;
  }
  uint32_t pitch_pixels =
      pitch_tiles_at_32bpp * (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2);
  uint32_t pitch_pixels_scaled = pitch_pixels * draw_resolution_scale_x();
  uint32_t max_render_target_width = GetMaxRenderTargetWidth();
  if (pitch_pixels_scaled > max_render_target_width) {
    // TODO(Triang3l): If really needed for some game on some device, clamp the
    // pitch the same way as explained in the comment in Update.
    REXGPU_ERROR(
        "Surface pitch aligned to EDRAM tiles and resolution-scaled {} larger "
        "than the maximum host render target width {} in a resolve",
        pitch_pixels_scaled, max_render_target_width);
    return false;
  }

  uint32_t render_target_height_pixels = GetRenderTargetHeight(pitch_tiles_at_32bpp, msaa_samples);
  uint32_t base_offset_rows_at_32bpp = base_offset_tiles_at_32bpp / pitch_tiles_at_32bpp;
  Transfer::Rectangle clear_rectangle;
  clear_rectangle.x_pixels =
      std::min((base_offset_tiles_at_32bpp - base_offset_rows_at_32bpp * pitch_tiles_at_32bpp) *
                       (xenos::kEdramTileWidthSamples >> msaa_samples_x_log2) +
                   (uint32_t(resolve_info.coordinate_info.edram_offset_x_div_8) << 3),
               pitch_pixels);
  clear_rectangle.y_pixels =
      std::min(base_offset_rows_at_32bpp * (xenos::kEdramTileHeightSamples >> msaa_samples_y_log2) +
                   (uint32_t(resolve_info.coordinate_info.edram_offset_y_div_8) << 3),
               render_target_height_pixels);
  clear_rectangle.width_pixels = std::min(uint32_t(resolve_info.coordinate_info.width_div_8) << 3,
                                          pitch_pixels - clear_rectangle.x_pixels);
  clear_rectangle.height_pixels = std::min(uint32_t(resolve_info.height_div_8) << 3,
                                           render_target_height_pixels - clear_rectangle.y_pixels);
  if (!clear_rectangle.width_pixels || !clear_rectangle.height_pixels) {
    // Outside the pitch / height (or initially specified as 0).
    return false;
  }

  // Change ownership of the tiles containing the area to be cleared, so the
  // up-to-date host render target for the cleared range will be the cleared
  // one.
  uint32_t clear_start_tiles_at_32bpp =
      ((clear_rectangle.y_pixels << msaa_samples_y_log2) / xenos::kEdramTileHeightSamples) *
          pitch_tiles_at_32bpp +
      (clear_rectangle.x_pixels << msaa_samples_x_log2) / xenos::kEdramTileWidthSamples;
  uint32_t clear_length_tiles_at_32bpp =
      (((clear_rectangle.y_pixels + clear_rectangle.height_pixels - 1) << msaa_samples_y_log2) /
       xenos::kEdramTileHeightSamples) *
          pitch_tiles_at_32bpp +
      ((clear_rectangle.x_pixels + clear_rectangle.width_pixels - 1) << msaa_samples_x_log2) /
          xenos::kEdramTileWidthSamples +
      1 - clear_start_tiles_at_32bpp;
  // Up to the range from the base in the current 11 tile index bits to the base
  // in the next 11 tile index bits after wrapping can be cleared.
  uint32_t depth_clear_start_tiles_base_relative = 0;
  uint32_t depth_clear_length_tiles = 0;
  if (resolve_info.IsClearingDepth()) {
    depth_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp, edram_tile_count_);
    depth_clear_length_tiles =
        std::min(clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp, edram_tile_count_) -
        depth_clear_start_tiles_base_relative;
  }
  uint32_t color_clear_start_tiles_base_relative = 0;
  uint32_t color_clear_length_tiles = 0;
  if (resolve_info.IsClearingColor()) {
    color_clear_start_tiles_base_relative =
        std::min(clear_start_tiles_at_32bpp << resolve_info.color_edram_info.format_is_64bpp,
                 edram_tile_count_);
    color_clear_length_tiles = std::min((clear_start_tiles_at_32bpp + clear_length_tiles_at_32bpp)
                                            << resolve_info.color_edram_info.format_is_64bpp,
                                        edram_tile_count_) -
                               color_clear_start_tiles_base_relative;
  }
  if (depth_clear_length_tiles && color_clear_length_tiles) {
    // Prevent overlap - clear the depth only until the color, the color only
    // until the depth, in the current or the next 11 bits of the tile index.
    uint32_t depth_clear_start_tiles_wrapped =
        (resolve_info.depth_original_base + depth_clear_start_tiles_base_relative) &
        (edram_tile_count_ - 1);
    uint32_t color_clear_start_tiles_wrapped =
        (resolve_info.color_original_base + color_clear_start_tiles_base_relative) &
        (edram_tile_count_ - 1);
    depth_clear_length_tiles =
        std::min(depth_clear_length_tiles,
                 ((color_clear_start_tiles_wrapped < depth_clear_start_tiles_wrapped)
                      ? edram_tile_count_
                      : 0) +
                     color_clear_start_tiles_wrapped - depth_clear_start_tiles_wrapped);
    color_clear_length_tiles =
        std::min(color_clear_length_tiles,
                 ((depth_clear_start_tiles_wrapped < color_clear_start_tiles_wrapped)
                      ? edram_tile_count_
                      : 0) +
                     depth_clear_start_tiles_wrapped - color_clear_start_tiles_wrapped);
  }

  // MCLA-R l123 (extended EDRAM): the cleared render target is the tall one
  // when the clear goes past the standard height (the rectangle is the
  // guest's own, not an estimate) or a tall one of the surface exists. A
  // standard-height clear rectangle lies inside the standard render target:
  // its last tile row is below the covered rows. Never tall in the standard
  // mode.
  RenderTargetKey depth_render_target_key;
  RenderTarget* depth_render_target = nullptr;
  if (depth_clear_length_tiles) {
    depth_render_target_key.SetBaseTiles(resolve_info.depth_original_base);
    depth_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    depth_render_target_key.msaa_samples = msaa_samples;
    depth_render_target_key.is_depth = 1;
    depth_render_target_key.resource_format = resolve_info.depth_edram_info.format;
    depth_render_target_key.edram_tall = uint32_t(
        KeyNeedsEdramTall(depth_render_target_key,
                          depth_clear_start_tiles_base_relative + depth_clear_length_tiles) ||
        EdramTallRenderTargetExists(depth_render_target_key));
    depth_render_target = GetOrCreateRenderTarget(depth_render_target_key);
    if (!depth_render_target) {
      // Failed to create the depth render target, don't clear it.
      depth_render_target_key = RenderTargetKey();
      depth_clear_length_tiles = 0;
    }
  }
  RenderTargetKey color_render_target_key;
  RenderTarget* color_render_target = nullptr;
  if (color_clear_length_tiles) {
    color_render_target_key.SetBaseTiles(resolve_info.color_original_base);
    color_render_target_key.pitch_tiles_at_32bpp = pitch_tiles_at_32bpp;
    color_render_target_key.msaa_samples = msaa_samples;
    color_render_target_key.is_depth = 0;
    color_render_target_key.resource_format = uint32_t(GetColorResourceFormat(
        xenos::ColorRenderTargetFormat(resolve_info.color_edram_info.format)));
    color_render_target_key.edram_tall = uint32_t(
        KeyNeedsEdramTall(color_render_target_key,
                          color_clear_start_tiles_base_relative + color_clear_length_tiles) ||
        EdramTallRenderTargetExists(color_render_target_key));
    color_render_target = GetOrCreateRenderTarget(color_render_target_key);
    if (!color_render_target) {
      // Failed to create the color render target, don't clear it.
      color_render_target_key = RenderTargetKey();
      color_clear_length_tiles = 0;
    }
  }
  if (!depth_clear_length_tiles && !color_clear_length_tiles) {
    // Complete overlap, or failed to create all the render targets.
    return false;
  }

  clear_rectangle_out = clear_rectangle;
  depth_render_target_out = depth_render_target;
  depth_transfers_out.clear();
  // M11 l112: resolve-clear claims (the below audit).
  below_claim_resolve_clear_ = true;
  if (depth_render_target) {
    ChangeOwnership(depth_render_target_key, depth_clear_start_tiles_base_relative,
                    depth_clear_length_tiles, &depth_transfers_out, &clear_rectangle);
  }
  color_render_target_out = color_render_target;
  color_transfers_out.clear();
  if (color_render_target) {
    ChangeOwnership(color_render_target_key, color_clear_start_tiles_base_relative,
                    color_clear_length_tiles, &color_transfers_out, &clear_rectangle);
  }
  below_claim_resolve_clear_ = false;
  return true;
}

RenderTargetCache::RenderTarget*
RenderTargetCache::PrepareFullEdram1280xRenderTargetForSnapshotRestoration(
    xenos::ColorRenderTargetFormat color_format) {
  assert_true(GetPath() == Path::kHostRenderTargets);
  constexpr uint32_t kPitchTilesAt32bpp = 16;
  constexpr uint32_t kWidth = kPitchTilesAt32bpp * xenos::kEdramTileWidthSamples;
  if (kWidth * draw_resolution_scale_x() > GetMaxRenderTargetWidth()) {
    return nullptr;
  }
  // Same render target height is used for 32bpp and 64bpp to allow mixing them.
  // MCLA-R l122: of the runtime tile count (traces are disabled in the
  // extended mode, but the arithmetic holds for both counts).
  static_assert(xenos::kEdramTileCountMax % kPitchTilesAt32bpp == 0 &&
                    xenos::kEdramTileCount % kPitchTilesAt32bpp == 0,
                "Using width of the render target for EDRAM snapshot restoration that is "
                "expected to result in the last row being fully utilized.");
  static_assert(xenos::kEdramTileCountMax / kPitchTilesAt32bpp * xenos::kEdramTileHeightSamples <=
                    xenos::kTexture2DCubeMaxWidthHeight,
                "Using width of the render target for EDRAM snapshot restoration that is "
                "expect to fully cover the EDRAM without exceeding the maximum guest "
                "render target height.");
  const uint32_t kHeightTileRows = edram_tile_count_ / kPitchTilesAt32bpp;
  const uint32_t kHeight = kHeightTileRows * xenos::kEdramTileHeightSamples;
  if (kHeight * draw_resolution_scale_y() > GetMaxRenderTargetHeight()) {
    return nullptr;
  }
  RenderTargetKey render_target_key;
  render_target_key.pitch_tiles_at_32bpp = kPitchTilesAt32bpp;
  render_target_key.resource_format = uint32_t(GetColorResourceFormat(color_format));
  // MCLA-R l123: it covers the whole runtime EDRAM (kHeight above).
  render_target_key.edram_tall = uint32_t(IsEdramExtended());
  RenderTarget* render_target = GetOrCreateRenderTarget(render_target_key);
  if (!render_target) {
    return nullptr;
  }
  // Change ownership, but don't transfer the contents - they will be replaced
  // anyway.
  BumpUpdateEpoch();
  // M11 l113: every tile is overwritten by the snapshot: no deferred claim is
  // owed, and queued completion transfers must not overwrite the restored
  // data.
  below_audit_.Restore();
  deferred_claim_transfers_.clear();
  ownership_ranges_.clear();
  ownership_ranges_.emplace(std::piecewise_construct, std::forward_as_tuple(uint32_t(0)),
                            std::forward_as_tuple(edram_tile_count_, render_target_key,
                                                  RenderTargetKey(), RenderTargetKey()));
  return render_target;
}

void RenderTargetCache::PixelShaderInterlockFullEdramBarrierPlaced() {
  assert_true(GetPath() == Path::kPixelShaderInterlock);
  BumpUpdateEpoch();
  // Clear ownership - any overlap of data written before the barrier is safe.
  OwnershipRange empty_range(edram_tile_count_, RenderTargetKey(), RenderTargetKey(),
                             RenderTargetKey());
  if (ownership_ranges_.size() == 1) {
    // Do not reallocate map elements if not needed (either nothing drawn since
    // the last barrier, or all of the EDRAM is owned by one render target).
    // The ownership map contains no gaps - the first element should always be
    // at 0.
    assert_true(!ownership_ranges_.begin()->first);
    OwnershipRange& all_edram_range = ownership_ranges_.begin()->second;
    assert_true(all_edram_range.end_tiles == edram_tile_count_);
    all_edram_range = empty_range;
    return;
  }
  ownership_ranges_.clear();
  ownership_ranges_.emplace(0, empty_range);
}

RenderTargetCache::RenderTarget* RenderTargetCache::GetOrCreateRenderTarget(RenderTargetKey key) {
  assert_true(GetPath() == Path::kHostRenderTargets);
  auto it_rt = render_targets_.find(key);
  RenderTarget* render_target;
  if (it_rt != render_targets_.end()) {
    render_target = it_rt->second;
  } else {
    render_target = CreateRenderTarget(key);
    uint32_t width = key.GetWidth();
    // MCLA-R l123: the key's own height.
    uint32_t height = GetRenderTargetHeight(key);
    if (render_target) {
      REXGPU_DEBUG(
          "Created a {}x{} {}xMSAA {} render target with guest format {} at "
          "EDRAM base {}",
          width, height, uint32_t(1) << uint32_t(key.msaa_samples),
          key.is_depth ? "depth" : "color", static_cast<uint32_t>(key.resource_format),
          key.GetBaseTiles());
    } else {
      REXGPU_ERROR(
          "Failed to create a {}x{} {}xMSAA {} render target with guest format "
          "{} at EDRAM base {}",
          width, height, uint32_t(1) << uint32_t(key.msaa_samples),
          key.is_depth ? "depth" : "color", static_cast<uint32_t>(key.resource_format),
          key.GetBaseTiles());
    }
    // Insert even if failed to create, not to try to create again.
    render_targets_.emplace(key, render_target);
    BumpUpdateEpoch();
    // MCLA-R l123 (MCLA_EDRAM_USE): a tall render target (extended EDRAM).
    if (render_target && key.edram_tall) {
      ++edram_use_tall_created_;
      NoteEdramUse("tall_rt");
    }
  }
  return render_target;
}

bool RenderTargetCache::WouldOwnershipChangeRequireTransfers(RenderTargetKey dest,
                                                             uint32_t start_tiles_base_relative,
                                                             uint32_t length_tiles) const {
  // The tile count with length 0 is fine if both the start and the end are
  // clamped to the tile count (MCLA-R l122: the runtime edram_tile_count_).
  assert_true(start_tiles_base_relative <= (edram_tile_count_ - uint32_t(length_tiles != 0)));
  assert_true(length_tiles <= edram_tile_count_);
  if (length_tiles == 0) {
    return false;
  }
  bool host_depth_encoding_different = dest.is_depth && GetPath() == Path::kHostRenderTargets &&
                                       IsHostDepthEncodingDifferent(dest.GetDepthFormat());
  auto would_require_transfers_in_extent = [&](uint32_t extent_start, uint32_t extent_end) -> bool {
    // The map contains consecutive ranges, merged if the adjacent ones are the
    // same. Find the range starting at >= the start. A portion of the range
    // preceding it may be intersecting the render target's range (or even fully
    // contain it).
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start) {
        it = it_pre;
      }
    }
    for (; it != ownership_ranges_.end(); ++it) {
      if (it->first >= extent_end) {
        // Outside the touched extent already.
        break;
      }
      if (it->second.IsOwnedBy(dest, host_depth_encoding_different)) {
        // Already owned by the needed render target - no need to transfer
        // anything.
        continue;
      }
      RenderTargetKey transfer_source = it->second.render_target;
      // Only perform the transfer when actually changing the latest owner, not
      // just the latest host depth owner - the transfer source is expected to
      // be different than the destination.
      if (!transfer_source.IsEmpty() && transfer_source != dest) {
        return true;
      }
    }
    return false;
  };
  // start_tiles_base_relative may already be in the next period - wrap the
  // start tile index to use the same code as if that was not the case; the
  // second extent is the part in the next EDRAM addressing period (MCLA-R
  // l122: edram_ext::SplitWrappedRange, the l121 split at the runtime count).
  edram_ext::TileExtent extents[2];
  const uint32_t extent_count = edram_ext::SplitWrappedRange(
      dest.GetBaseTiles(), start_tiles_base_relative, length_tiles, edram_tile_count_, extents);
  for (uint32_t i = 0; i < extent_count; ++i) {
    if (would_require_transfers_in_extent(extents[i].start, extents[i].end)) {
      return true;
    }
  }
  return false;
}

void RenderTargetCache::GatherBelowPending(RenderTargetKey clearer,
                                           uint32_t start_tiles_base_relative,
                                           uint32_t length_tiles) {
  // M11 l112: the owners of [base + start, base + start + length) other than
  // the clearer (EDRAM wrap included), one pending range per owner range.
  if (!length_tiles) {
    return;
  }
  // MCLA-R l122 / l123: at the runtime tile count (the bound feeding this
  // works in the extended mode since l123).
  length_tiles = std::min(length_tiles, edram_tile_count_);
  const uint32_t start_tiles =
      (clearer.GetBaseTiles() + start_tiles_base_relative) & (edram_tile_count_ - 1);
  auto gather = [&](uint32_t extent_start, uint32_t extent_end) {
    auto it = ownership_ranges_.upper_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      --it;
    }
    for (; it != ownership_ranges_.end() && it->first < extent_end; ++it) {
      const uint32_t s = std::max(it->first, extent_start);
      const uint32_t e = std::min(it->second.end_tiles, extent_end);
      const RenderTargetKey owner = it->second.render_target;
      if (s >= e || owner.IsEmpty() || owner == clearer) {
        continue;
      }
      below_pending_.push_back(BelowPending{s, e - s, clearer.key, owner.key});
    }
  };
  const uint32_t end_tiles = start_tiles + length_tiles;
  gather(start_tiles, std::min(end_tiles, edram_tile_count_));
  if (end_tiles > edram_tile_count_) {
    gather(0, end_tiles - edram_tile_count_);
  }
}

void RenderTargetCache::AuditResolveRead(uint32_t base, uint32_t row_length, uint32_t rows,
                                         uint32_t pitch) {
  // M11 l112 / l113 (KI-084): a resolve copy reading tiles a bounded draw
  // left; real ranges are completed before the copy.
  std::vector<BelowCompletion> completions;
  below_audit_.OnResolve(base, row_length, rows, pitch, &completions);
  PerformBelowCompletions(completions);
}

void RenderTargetCache::CompleteAllDeferredClaims() {
  std::vector<BelowCompletion> completions;
  below_audit_.CompleteAll(&completions);
  PerformBelowCompletions(completions);
}

void RenderTargetCache::PerformBelowCompletions(std::vector<BelowCompletion>& completions) {
  // M11 l113 (KI-084): what the unbounded Update did at the bounded draw: the
  // clearer claims the range, with the transfer from the owner now (which is
  // the owner left then: every later claim of those tiles ended the range).
  // The claims are not reads of other ranges (below_completing_).
  if (completions.empty()) {
    return;
  }
  for (const BelowCompletion& completion : completions) {
    if (completion.end <= completion.start) {
      continue;
    }
    RenderTargetKey clearer;
    clearer.key = completion.clearer;
    auto it_rt = render_targets_.find(clearer);
    if (it_rt == render_targets_.end() || !it_rt->second) {
      below_audit_.NoteMissing(completion.end - completion.start);
      continue;
    }
    DeferredClaimTransfers* pending = nullptr;
    for (DeferredClaimTransfers& existing : deferred_claim_transfers_) {
      if (existing.render_target == it_rt->second) {
        pending = &existing;
        break;
      }
    }
    if (!pending) {
      deferred_claim_transfers_.push_back(DeferredClaimTransfers{it_rt->second, {}});
      pending = &deferred_claim_transfers_.back();
    }
    const size_t transfers_before = pending->transfers.size();
    const uint32_t start_tiles_base_relative =
        (completion.start - clearer.GetBaseTiles()) & (edram_tile_count_ - 1);
    const bool completing_before = below_completing_;
    below_completing_ = true;
    ChangeOwnership(clearer, start_tiles_base_relative, completion.end - completion.start,
                    &pending->transfers);
    below_completing_ = completing_before;
    below_audit_.NoteDeferredXfers(pending->transfers.size() - transfers_before);
  }
  completions.clear();
}

void RenderTargetCache::ChangeOwnership(RenderTargetKey dest, uint32_t start_tiles_base_relative,
                                        uint32_t length_tiles,
                                        std::vector<Transfer>* transfers_append_out,
                                        const Transfer::Rectangle* resolve_clear_cutout) {
  // The tile count with length 0 is fine if both the start and the end are
  // clamped to the tile count (MCLA-R l122: the runtime edram_tile_count_).
  assert_true(start_tiles_base_relative <= (edram_tile_count_ - uint32_t(length_tiles != 0)));
  assert_true(length_tiles <= edram_tile_count_);
  if (length_tiles == 0) {
    return;
  }
  // M11 l112 (KI-084): a claim of tiles a bounded draw left with another owner.
  // l113: a lossy chain through the clearer is completed first (the claim then
  // takes the tiles from the clearer, as without the bound).
  if (!below_completing_ && !below_audit_.empty()) {
    std::vector<BelowCompletion> completions;
    below_audit_.OnClaim(dest.key, dest.GetBaseTiles() + start_tiles_base_relative, length_tiles,
                         below_claim_resolve_clear_, &completions);
    PerformBelowCompletions(completions);
  }
  // M11 l101: conservative, also when the range is already owned.
  BumpUpdateEpoch();
  uint32_t dest_pitch_tiles = dest.GetPitchTiles();
  bool dest_is_64bpp = dest.Is64bpp();
  bool host_depth_encoding_different = dest.is_depth && GetPath() == Path::kHostRenderTargets &&
                                       IsHostDepthEncodingDifferent(dest.GetDepthFormat());
  auto change_ownership_in_extent = [&](uint32_t extent_start, uint32_t extent_end) {
    // The map contains consecutive ranges, merged if the adjacent ones are the
    // same. Find the range starting at >= the start. A portion of the range
    // preceding it may be intersecting the render target's range (or even fully
    // contain it) - split it into the untouched head and the claimed tail if
    // needed.
    auto it = ownership_ranges_.lower_bound(extent_start);
    if (it != ownership_ranges_.begin()) {
      auto it_pre = std::prev(it);
      if (it_pre->second.end_tiles > extent_start &&
          !it_pre->second.IsOwnedBy(dest, host_depth_encoding_different)) {
        // Different render target overlapping the range - split the head.
        ownership_ranges_.emplace(extent_start, it_pre->second);
        it_pre->second.end_tiles = extent_start;
        // Let the next loop do the transfer and needed merging and splitting
        // starting from the added tail.
        it = std::next(it_pre);
      }
    }
    while (it != ownership_ranges_.end()) {
      if (it->first >= extent_end) {
        // Outside the touched extent already.
        break;
      }
      if (it->second.IsOwnedBy(dest, host_depth_encoding_different)) {
        // Already owned by the needed render target - no need to transfer
        // anything.
        ++it;
        continue;
      }
      // Take over the current range. Handle the tail - may be outside the range
      // (split in this case) or within it.
      if (it->second.end_tiles > extent_end) {
        // Split the tail.
        ownership_ranges_.emplace(extent_end, it->second);
        it->second.end_tiles = extent_end;
      }
      if (transfers_append_out) {
        RenderTargetKey transfer_source = it->second.render_target;
        // Only perform the copying when actually changing the latest owner, not
        // just the latest host depth owner - the transfer source is expected to
        // be different than the destination.
        if (!transfer_source.IsEmpty() && transfer_source != dest) {
          uint32_t transfer_end_tiles = std::min(it->second.end_tiles, extent_end);
          if (!resolve_clear_cutout ||
              Transfer::GetRangeRectangles(it->first, transfer_end_tiles, dest.GetBaseTiles(),
                                           dest_pitch_tiles, dest.msaa_samples, dest_is_64bpp,
                                           edram_tile_count_, nullptr, resolve_clear_cutout)) {
            RenderTargetKey transfer_host_depth_source =
                host_depth_encoding_different
                    ? it->second.GetHostDepthRenderTarget(dest.GetDepthFormat())
                    : RenderTargetKey();
            if (transfer_host_depth_source == transfer_source) {
              // Same render target, don't provide a separate host depth source.
              transfer_host_depth_source = RenderTargetKey();
            }
            if (!transfers_append_out->empty() &&
                transfers_append_out->back().end_tiles == it->first &&
                transfers_append_out->back().source->key() == transfer_source &&
                ((transfers_append_out->back().host_depth_source == nullptr) ==
                 transfer_host_depth_source.IsEmpty()) &&
                (transfer_host_depth_source.IsEmpty() ||
                 transfers_append_out->back().host_depth_source->key() ==
                     transfer_host_depth_source)) {
              // Extend the last transfer if, for example, transferring color,
              // but host depth is different.
              transfers_append_out->back().end_tiles = transfer_end_tiles;
            } else {
              auto transfer_source_rt_it = render_targets_.find(transfer_source);
              if (transfer_source_rt_it != render_targets_.end()) {
                assert_not_null(transfer_source_rt_it->second);
                auto transfer_host_depth_source_rt_it =
                    !transfer_host_depth_source.IsEmpty()
                        ? render_targets_.find(transfer_host_depth_source)
                        : render_targets_.end();
                if (transfer_host_depth_source.IsEmpty() ||
                    transfer_host_depth_source_rt_it != render_targets_.end()) {
                  assert_false(transfer_host_depth_source_rt_it != render_targets_.end() &&
                               !transfer_host_depth_source_rt_it->second);
                  transfers_append_out->emplace_back(
                      it->first, transfer_end_tiles, transfer_source_rt_it->second,
                      transfer_host_depth_source_rt_it != render_targets_.end()
                          ? transfer_host_depth_source_rt_it->second
                          : nullptr);
                }
              }
            }
          }
        }
      }
      // Claim the current range.
      it->second.render_target = dest;
      if (host_depth_encoding_different) {
        it->second.GetHostDepthRenderTarget(dest.GetDepthFormat()) = dest;
      }
      // Check if can merge with the next range after claiming.
      std::map<uint32_t, OwnershipRange>::iterator it_next;
      if (it != ownership_ranges_.end()) {
        it_next = std::next(it);
        if (it_next != ownership_ranges_.end() && it_next->second.AreOwnersSame(it->second)) {
          // Merge with the next range.
          it->second.end_tiles = it_next->second.end_tiles;
          auto it_after = std::next(it_next);
          ownership_ranges_.erase(it_next);
          it_next = it_after;
        }
      } else {
        it_next = ownership_ranges_.end();
      }
      // Check if can merge with the previous range after claiming and merging
      // with the next (thus obtaining the correct end pointer).
      if (it != ownership_ranges_.begin()) {
        auto it_prev = std::prev(it);
        if (it_prev->second.AreOwnersSame(it->second)) {
          it_prev->second.end_tiles = it->second.end_tiles;
          ownership_ranges_.erase(it);
        }
      }
      it = it_next;
    }
  };
  // start_tiles_base_relative may already be in the next period - wrap the
  // start tile index to use the same code as if that was not the case; the
  // second extent is the part in the next EDRAM addressing period (MCLA-R
  // l122: edram_ext::SplitWrappedRange, the l121 split at the runtime count).
  edram_ext::TileExtent extents[2];
  const uint32_t extent_count = edram_ext::SplitWrappedRange(
      dest.GetBaseTiles(), start_tiles_base_relative, length_tiles, edram_tile_count_, extents);
  for (uint32_t i = 0; i < extent_count; ++i) {
    change_ownership_in_extent(extents[i].start, extents[i].end);
  }
  // MCLA-R l123 (MCLA_EDRAM_USE): the highest tile claimed this session.
  const uint32_t highest_tile = edram_ext::HighestTileOfExtents(extents, extent_count);
  if (highest_tile >= xenos::kEdramTileCount) {
    ++edram_use_claims_beyond_standard_;
  }
  if (highest_tile > edram_use_highest_tile_) {
    edram_use_highest_tile_ = highest_tile;
    NoteEdramUse("claim");
  }
}

}  // namespace rex::graphics
