/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l107 ownership-transfer census and stencil
 *              transfer pruning
 */

#pragma once

// M11 l107: pure helpers of the render-target ownership-transfer census
// (MCLA_XFER v=1) and of the uniform-stencil transfer pruning
// (d3d12_stencil_transfer_uniform). No globals, no OS or D3D12 calls;
// unit-tested in tests/unit/graphics/transfer_census_test.cpp.
//
// Census. Every ownership transfer (one Transfer entry: a source render
// target, a destination render target, an EDRAM tile range) is recorded with
// its signature: the source and destination keys (colour or depth, format,
// guest MSAA, pitch, EDRAM base), the trigger (the draw kind that needed it, or
// a resolve clear) and whether it carries a separate host depth source. The
// cause is derived from the two keys (the first difference of: colour <->
// depth, pitch, MSAA, format, base). Per transfer the census also records the
// destination host samples transferred, whether the triggering draw is an
// overwrite candidate for that destination, whether it is the second half of
// a round trip (the range came from the destination shortly before) and
// whether that round trip was clean (neither render target written since), and
// whether the source had been resolved (dumped) and not written since.
//
// Uniform stencil. On adapters without a pixel-shader stencil reference a
// depth transfer writes the destination stencil with 8 per-bit passes. A
// depth render target remembers the rectangle and value of its last resolve
// clear and the stencil bits that draws may have written since (the union of
// the stencil write masks of every draw with stencil enabled that had it
// bound). A transfer whose source rectangles lie inside that rectangle has a
// source stencil that equals the clear value in every bit outside the dirty
// mask, so the destination is cleared to (value & ~dirty) and only the bit
// passes of the dirty bits run (none when nothing was written). Any transfer
// into the render target, an EDRAM snapshot restore (epoch) and a new clear
// replace or drop the state.

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

namespace rex::graphics {

// A render-target key in plain fields (the RenderTargetKey bit fields).
struct XferRtDesc {
  uint32_t base_tiles = 0;            // 11 bits (12 in the l122 extended EDRAM)
  uint32_t pitch_tiles_at_32bpp = 0;  // 8 bits
  uint32_t msaa_log2 = 0;             // 2 bits (0 = 1x, 1 = 2x, 2 = 4x)
  uint32_t is_depth = 0;              // 1 bit
  uint32_t format = 0;                // 4 bits (Depth- or ColorRenderTargetFormat)

  // The RenderTargetKey layout: 26 bits (base bits 0-10 only; MCLA-R l122:
  // XferSignatureKey carries base bit 11 of the extended EDRAM separately).
  constexpr uint32_t Pack() const {
    return (base_tiles & 0x7FF) | ((pitch_tiles_at_32bpp & 0xFF) << 11) | ((msaa_log2 & 3) << 19) |
           ((is_depth & 1) << 21) | ((format & 0xF) << 22);
  }
  static constexpr XferRtDesc Unpack(uint32_t packed) {
    XferRtDesc d;
    d.base_tiles = packed & 0x7FF;
    d.pitch_tiles_at_32bpp = (packed >> 11) & 0xFF;
    d.msaa_log2 = (packed >> 19) & 3;
    d.is_depth = (packed >> 21) & 1;
    d.format = (packed >> 22) & 0xF;
    return d;
  }
};

enum class XferCause : uint8_t {
  kReinterpret,  // colour <-> depth
  kPitch,        // a different surface pitch over the same EDRAM (tiling, other surface width)
  kMsaa,         // same pitch, a different guest MSAA
  kFormat,       // same pitch and MSAA, a different format (depth format, colour format)
  kBase,         // only the EDRAM base differs (overlapping surfaces)
  kSame,         // identical keys (not expected)
  kCount,
};
inline constexpr size_t kXferCauseCount = size_t(XferCause::kCount);
inline constexpr std::array<std::string_view, kXferCauseCount> kXferCauseNames = {
    "reinterp", "pitch", "msaa", "fmt", "base", "same"};

constexpr XferCause ClassifyXferCause(const XferRtDesc& s, const XferRtDesc& d) {
  if (s.is_depth != d.is_depth) {
    return XferCause::kReinterpret;
  }
  if (s.pitch_tiles_at_32bpp != d.pitch_tiles_at_32bpp) {
    return XferCause::kPitch;
  }
  if (s.msaa_log2 != d.msaa_log2) {
    return XferCause::kMsaa;
  }
  if (s.format != d.format) {
    return XferCause::kFormat;
  }
  if (s.base_tiles != d.base_tiles) {
    return XferCause::kBase;
  }
  return XferCause::kSame;
}

enum class XferTrigger : uint8_t {
  kDraw,          // a guest draw that is not a rectangle list
  kRect,          // a rectangle-list draw narrower than the surface pitch
  kRectFull,      // a rectangle-list draw whose scissor is at least the surface pitch wide
  kResolveClear,  // the ring around a resolve clear
  kCount,
};
inline constexpr size_t kXferTriggerCount = size_t(XferTrigger::kCount);
inline constexpr std::array<std::string_view, kXferTriggerCount> kXferTriggerNames = {
    "draw", "rect", "rectfull", "rclear"};

// The trigger of a guest draw: rectangle lists split by the scissor width
// (guest pixels) against the surface pitch (guest pixels).
constexpr XferTrigger XferDrawTrigger(bool rectangle_list, uint32_t scissor_width,
                                      uint32_t surface_pitch) {
  if (!rectangle_list) {
    return XferTrigger::kDraw;
  }
  return scissor_width >= surface_pitch ? XferTrigger::kRectFull : XferTrigger::kRect;
}

// "a=<desc>" of the line: c|d, format, samples, pitch, base.
inline std::string FormatXferRtDesc(const XferRtDesc& d) {
  return fmt::format("{}{}m{}p{}b{}", d.is_depth ? 'd' : 'c', d.format, 1u << d.msaa_log2,
                     d.pitch_tiles_at_32bpp, d.base_tiles);
}

// Guest-pixel rectangle in a render target (Transfer::Rectangle layout).
struct XferRect {
  uint32_t x = 0;
  uint32_t y = 0;
  uint32_t width = 0;
  uint32_t height = 0;
};

constexpr bool XferRectContains(const XferRect& outer, const XferRect& inner) {
  if (!inner.width || !inner.height) {
    return true;
  }
  return inner.x >= outer.x && inner.y >= outer.y &&
         uint64_t(inner.x) + inner.width <= uint64_t(outer.x) + outer.width &&
         uint64_t(inner.y) + inner.height <= uint64_t(outer.y) + outer.height;
}

constexpr XferRect XferRectClip(const XferRect& r, uint32_t width, uint32_t height) {
  XferRect c;
  c.x = std::min(r.x, width);
  c.y = std::min(r.y, height);
  c.width = uint32_t(std::min(uint64_t(r.x) + r.width, uint64_t(width)) - c.x);
  c.height = uint32_t(std::min(uint64_t(r.y) + r.height, uint64_t(height)) - c.y);
  return c;
}

// ---------------------------------------------------------------------------
// Uniform stencil tracking (one per depth render target).
// ---------------------------------------------------------------------------

struct StencilUniformState {
  bool valid = false;
  uint8_t value = 0;       // the stencil clear value
  uint8_t dirty_bits = 0;  // bits that draws may have written since the clear
  uint64_t epoch = 0;      // the cache's epoch when the clear happened
  XferRect rect;           // the cleared rectangle (guest pixels, clipped to the texture)

  // A resolve clear of the depth and stencil over rect (the host clears both
  // planes together).
  void OnClear(const XferRect& cleared, uint8_t clear_value, uint64_t current_epoch) {
    valid = cleared.width != 0 && cleared.height != 0;
    value = clear_value;
    dirty_bits = 0;
    epoch = current_epoch;
    rect = cleared;
  }
  // A guest draw with stencil enabled while this render target was bound:
  // the union of the front and back write masks (the host uses one of them).
  void OnStencilDraw(uint8_t write_mask) { dirty_bits |= write_mask; }
  // An ownership transfer into this render target (all of its stencil writes
  // are untracked), or anything else that may write the texture.
  void Invalidate() { valid = false; }
  bool IsValid(uint64_t current_epoch) const { return valid && epoch == current_epoch; }
};

struct StencilTransferPlan {
  // Bits whose per-bit passes must run (0xFF: all, the normal path).
  uint8_t pass_mask = 0xFF;
  // The destination stencil clear value before the passes (0 normally).
  uint8_t clear_value = 0;
  // The source is uniform outside the dirty bits (a candidate).
  bool uniform = false;
};

// The plan of one depth -> depth stencil transfer from the source state and
// the source rectangles of its tile range (in the source render target).
inline StencilTransferPlan PlanStencilTransfer(const StencilUniformState& source,
                                               uint64_t current_epoch, const XferRect* source_rects,
                                               uint32_t count) {
  StencilTransferPlan plan;
  if (!count || !source.IsValid(current_epoch)) {
    return plan;
  }
  for (uint32_t i = 0; i < count; ++i) {
    if (!XferRectContains(source.rect, source_rects[i])) {
      return plan;
    }
  }
  plan.uniform = true;
  plan.pass_mask = source.dirty_bits;
  plan.clear_value = uint8_t(source.value & ~source.dirty_bits);
  return plan;
}

// ---------------------------------------------------------------------------
// Round trips: A -> B, then B -> A over the same range.
// ---------------------------------------------------------------------------

class XferRoundTripTracker {
 public:
  static constexpr uint32_t kEntries = 64;

  struct Result {
    bool round_trip = false;  // B -> A overlaps a recent A -> B
    bool clean = false;       // and neither was written since, and the range is contained
  };

  // A transfer source -> dest over [start, end); source_seq / dest_seq are the
  // write sequences of the two render targets before this transfer.
  Result Query(uint32_t source_key, uint32_t dest_key, uint32_t start, uint32_t end,
               uint64_t source_seq, uint64_t dest_seq) const {
    Result result;
    for (uint32_t n = 0; n < count_; ++n) {
      const Entry& e = entries_[(head_ + kEntries - 1 - n) % kEntries];
      if (e.source_key != dest_key || e.dest_key != source_key) {
        continue;
      }
      if (e.end <= start || e.start >= end) {
        continue;
      }
      result.round_trip = true;
      if (e.start <= start && e.end >= end && e.dest_seq_after == source_seq &&
          e.source_seq == dest_seq) {
        result.clean = true;
      }
      return result;
    }
    return result;
  }
  // dest_seq_after: the destination's write sequence after the transfer.
  void Add(uint32_t source_key, uint32_t dest_key, uint32_t start, uint32_t end,
           uint64_t source_seq, uint64_t dest_seq_after) {
    Entry& e = entries_[head_];
    e.source_key = source_key;
    e.dest_key = dest_key;
    e.start = start;
    e.end = end;
    e.source_seq = source_seq;
    e.dest_seq_after = dest_seq_after;
    head_ = (head_ + 1) % kEntries;
    count_ = std::min(count_ + 1, kEntries);
  }
  void Reset() { count_ = 0; }
  uint32_t size() const { return count_; }

 private:
  struct Entry {
    uint32_t source_key = 0;
    uint32_t dest_key = 0;
    uint32_t start = 0;
    uint32_t end = 0;
    uint64_t source_seq = 0;
    uint64_t dest_seq_after = 0;
  };
  std::array<Entry, kEntries> entries_{};
  uint32_t head_ = 0;
  uint32_t count_ = 0;
};

// ---------------------------------------------------------------------------
// Census accumulation (one window).
// ---------------------------------------------------------------------------

struct XferRecord {
  XferRtDesc source;
  XferRtDesc dest;
  XferTrigger trigger = XferTrigger::kDraw;
  bool host_depth = false;  // a separate host depth source
  uint64_t samples = 0;     // destination host samples (pixels x scale x host samples)
  bool overwrite = false;   // the triggering draw is an overwrite candidate for the dest
  bool round_trip = false;  // second half of a round trip
  bool round_trip_clean = false;
  bool after_resolve = false;  // the source was dumped by a resolve and not written since
  // Depth -> depth on an adapter without PS stencil reference.
  bool stencil = false;
  bool stencil_uniform = false;         // the plan found the source uniform (candidate)
  uint32_t stencil_bits_skippable = 0;  // 8 - popcount(pass_mask) of the plan
  uint32_t stencil_bits_skipped = 0;    // bit passes actually not run
};

constexpr uint64_t XferSignatureKey(const XferRecord& r) {
  // MCLA-R l122: bits 57 / 58 hold base bit 11 of the source / destination
  // (extended EDRAM only; 0 in the standard mode, so standard keys and their
  // order are unchanged).
  return uint64_t(r.source.Pack()) | (uint64_t(r.dest.Pack()) << 26) | (uint64_t(r.trigger) << 52) |
         (uint64_t(r.host_depth) << 55) | (uint64_t(1) << 56) |
         (uint64_t((r.source.base_tiles >> 11) & 1) << 57) |
         (uint64_t((r.dest.base_tiles >> 11) & 1) << 58);
}

struct XferSigStats {
  uint64_t key = 0;  // 0 = free slot
  uint64_t count = 0;
  uint64_t samples = 0;
  uint64_t overwrite = 0;
  uint64_t round_trip = 0;
  uint64_t round_trip_clean = 0;
  uint64_t after_resolve = 0;
  uint64_t stencil_uniform = 0;
  uint64_t stencil_bits_skipped = 0;
};

struct XferTotals {
  uint64_t transfers = 0;
  uint64_t color = 0;
  uint64_t depth = 0;
  uint64_t samples_color = 0;
  uint64_t samples_depth = 0;
  std::array<uint64_t, kXferCauseCount> causes{};
  std::array<uint64_t, kXferTriggerCount> triggers{};
  uint64_t overwrite = 0;
  uint64_t round_trip = 0;
  uint64_t round_trip_clean = 0;
  uint64_t after_resolve = 0;
  uint64_t host_depth = 0;
  uint64_t stencil_transfers = 0;
  uint64_t stencil_uniform = 0;
  uint64_t stencil_bits_skippable = 0;
  uint64_t stencil_bits_skipped = 0;
  uint64_t overflow = 0;  // records whose signature found no free slot
  // Resolves (valid resolve info) with the half-pixel fill, and with the fill
  // suppressed by resolve_fill_half_pixel_only_at_origin (KI-083).
  uint64_t resolves = 0;
  uint64_t resolves_filled = 0;
  uint64_t resolves_fill_suppressed = 0;
};

// Verify counters of d3d12_stencil_transfer_uniform_verify.
struct XferVerifyCounters {
  uint64_t checks = 0;  // per-bit occlusion counts compared
  uint64_t bad = 0;     // counts that differ from the uniform assumption
  uint64_t lost = 0;    // checks not made (query ring full, no pipeline)
};

class XferCensus {
 public:
  static constexpr uint32_t kSlots = 64;

  void Record(const XferRecord& r) {
    totals_.transfers += 1;
    (r.dest.is_depth ? totals_.depth : totals_.color) += 1;
    (r.dest.is_depth ? totals_.samples_depth : totals_.samples_color) += r.samples;
    totals_.causes[size_t(ClassifyXferCause(r.source, r.dest))] += 1;
    totals_.triggers[size_t(r.trigger)] += 1;
    totals_.overwrite += r.overwrite;
    totals_.round_trip += r.round_trip;
    totals_.round_trip_clean += r.round_trip_clean;
    totals_.after_resolve += r.after_resolve;
    totals_.host_depth += r.host_depth;
    totals_.stencil_transfers += r.stencil;
    totals_.stencil_uniform += r.stencil_uniform;
    totals_.stencil_bits_skippable += r.stencil_bits_skippable;
    totals_.stencil_bits_skipped += r.stencil_bits_skipped;
    XferSigStats* s = Find(XferSignatureKey(r));
    if (!s) {
      totals_.overflow += 1;
      return;
    }
    s->count += 1;
    s->samples += r.samples;
    s->overwrite += r.overwrite;
    s->round_trip += r.round_trip;
    s->round_trip_clean += r.round_trip_clean;
    s->after_resolve += r.after_resolve;
    s->stencil_uniform += r.stencil_uniform;
    s->stencil_bits_skipped += r.stencil_bits_skipped;
  }

  void RecordResolveFill(bool filled, bool suppressed) {
    totals_.resolves += 1;
    totals_.resolves_filled += filled;
    totals_.resolves_fill_suppressed += suppressed;
  }

  const XferTotals& totals() const { return totals_; }
  uint32_t signatures() const { return used_; }
  // The used slots sorted by samples (then count, then key), at most n.
  uint32_t Top(XferSigStats* out, uint32_t n) const {
    std::array<XferSigStats, kSlots> sorted;
    uint32_t used = 0;
    for (const XferSigStats& s : slots_) {
      if (s.key) {
        sorted[used++] = s;
      }
    }
    std::sort(sorted.begin(), sorted.begin() + used,
              [](const XferSigStats& a, const XferSigStats& b) {
                if (a.samples != b.samples) {
                  return a.samples > b.samples;
                }
                if (a.count != b.count) {
                  return a.count > b.count;
                }
                return a.key < b.key;
              });
    uint32_t m = std::min(n, used);
    std::copy(sorted.begin(), sorted.begin() + m, out);
    return m;
  }
  void Reset() {
    totals_ = XferTotals();
    slots_.fill(XferSigStats());
    used_ = 0;
  }

 private:
  XferSigStats* Find(uint64_t key) {
    uint32_t h = uint32_t((key * 0x9E3779B97F4A7C15ull) >> 58);  // 6 bits
    for (uint32_t probe = 0; probe < kSlots; ++probe) {
      XferSigStats& s = slots_[(h + probe) % kSlots];
      if (s.key == key) {
        return &s;
      }
      if (!s.key) {
        s.key = key;
        ++used_;
        return &s;
      }
    }
    return nullptr;
  }

  XferTotals totals_;
  std::array<XferSigStats, kSlots> slots_{};
  uint32_t used_ = 0;
};

// "<cause>.<trigger>[.hd].<source>><dest>"
inline std::string FormatXferSignature(uint64_t key) {
  XferRtDesc s = XferRtDesc::Unpack(uint32_t(key & 0x3FFFFFF));
  XferRtDesc d = XferRtDesc::Unpack(uint32_t((key >> 26) & 0x3FFFFFF));
  s.base_tiles |= uint32_t((key >> 57) & 1) << 11;  // MCLA-R l122
  d.base_tiles |= uint32_t((key >> 58) & 1) << 11;
  const uint32_t trigger = uint32_t((key >> 52) & 7);
  const bool hd = ((key >> 55) & 1) != 0;
  return fmt::format("{}.{}{}.{}>{}", kXferCauseNames[size_t(ClassifyXferCause(s, d))],
                     trigger < kXferTriggerCount ? kXferTriggerNames[trigger] : "?",
                     hd ? ".hd" : "", FormatXferRtDesc(s), FormatXferRtDesc(d));
}

struct XferLineOptions {
  uint64_t frames = 0;
  bool uniform_enabled = false;
  bool verify_enabled = false;
  // GPU ms per measured frame of the transfer categories of the same window
  // (MCLA_GPU_CAT); negative when the category timing measured nothing.
  double color_ms_pf = -1.0;
  double depth_ms_pf = -1.0;  // xfer_depth + xfer_stencil
  uint32_t top = 8;
};

// MCLA_XFER v=1, one per perf-split window.
inline std::string FormatXferLine(std::string_view reason, uint64_t seq, const XferCensus& census,
                                  const XferVerifyCounters& verify, const XferLineOptions& o) {
  const XferTotals& t = census.totals();
  auto ms = [](double v) { return v < 0.0 ? std::string("na") : fmt::format("{:.3f}", v); };
  std::string causes;
  for (size_t i = 0; i < kXferCauseCount; ++i) {
    causes += fmt::format("{}{}:{}", i ? "," : "", kXferCauseNames[i], t.causes[i]);
  }
  std::string triggers;
  for (size_t i = 0; i < kXferTriggerCount; ++i) {
    triggers += fmt::format("{}{}:{}", i ? "," : "", kXferTriggerNames[i], t.triggers[i]);
  }
  std::array<XferSigStats, XferCensus::kSlots> top;
  const uint32_t top_count = census.Top(top.data(), std::min(o.top, XferCensus::kSlots));
  std::string top_text;
  for (uint32_t i = 0; i < top_count; ++i) {
    const XferSigStats& s = top[i];
    const bool depth = ((s.key >> 26 >> 21) & 1) != 0;
    const double cat_ms = depth ? o.depth_ms_pf : o.color_ms_pf;
    const uint64_t cat_samples = depth ? t.samples_depth : t.samples_color;
    const double est =
        (cat_ms < 0.0 || !cat_samples) ? -1.0 : cat_ms * double(s.samples) / double(cat_samples);
    top_text += fmt::format("{}{}:{}:{}:{}:ow{}:rt{}/{}:res{}:su{}", i ? "|" : "",
                            FormatXferSignature(s.key), s.count, s.samples, ms(est), s.overwrite,
                            s.round_trip, s.round_trip_clean, s.after_resolve, s.stencil_uniform);
  }
  if (top_text.empty()) {
    top_text = "none";
  }
  return fmt::format(
      "MCLA_XFER v=1 reason={} seq={} frames={} n={} color={} depth={} samples=color:{},depth:{} "
      "sigs={} overflow={} causes={} trig={} ow={} rt={} rt_clean={} after_res={} hd={} "
      "st=xfers:{},uni:{},bits_skippable:{},bits_skipped:{},on:{} "
      "verify=on:{},checks:{},bad:{},lost:{} "
      "res_fill=n:{},filled:{},suppressed:{} cat_ms_pf=color:{},depth:{} top={}",
      reason, seq, o.frames, t.transfers, t.color, t.depth, t.samples_color, t.samples_depth,
      census.signatures(), t.overflow, causes, triggers, t.overwrite, t.round_trip,
      t.round_trip_clean, t.after_resolve, t.host_depth, t.stencil_transfers, t.stencil_uniform,
      t.stencil_bits_skippable, t.stencil_bits_skipped, o.uniform_enabled ? 1 : 0,
      o.verify_enabled ? 1 : 0, verify.checks, verify.bad, verify.lost, t.resolves,
      t.resolves_filled, t.resolves_fill_suppressed, ms(o.color_ms_pf), ms(o.depth_ms_pf),
      top_text);
}

// The expected occlusion count of one verified stencil bit: every covered
// sample when the assumed bit is 1, none when it is 0.
constexpr uint64_t StencilVerifyExpected(uint8_t assumed_value, uint32_t bit,
                                         uint64_t covered_samples) {
  return ((assumed_value >> bit) & 1) ? covered_samples : 0;
}

}  // namespace rex::graphics
