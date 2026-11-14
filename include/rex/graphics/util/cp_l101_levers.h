/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l101 per-draw levers
 */

#pragma once

// M11 l101: pure helpers of the per-draw levers (no globals, no OS calls);
// unit-tested in tests/unit/graphics/cp_l101_levers_test.cpp.
//
// 1. MCLA_TEXMEMO v=1: the texture fetch memo (v1 direct-mapped, or v2 2-way
//    with d3d12_fetch_identity_v2) per perf-split window: lookups, hits, the
//    miss reasons (fetch_identity.h TexMemoMiss), verify mismatches and the
//    generation bumps by reason.
//
// 2. Render-target Update memo (d3d12_rt_update_memo, with
//    d3d12_rt_update_memo_verify): RenderTargetCache::Update (and the D3D12
//    part: transfers, resolve clears, render-target binding) is skipped for a
//    draw when it would be a no-op: every input it reads equals the previous
//    draw's (RtUpdateInputs, compared bit for bit), the render-target cache
//    has not changed since that Update (its update epoch), the draw is in the
//    same submission and frame, the previous Update succeeded and produced no
//    ownership transfers, the path is host render targets and the draw does
//    not run its vertex shader on the CPU for the extent (clip_disable).
//    Why that is a no-op: with the same inputs, Update computes the same
//    render-target keys and EDRAM ranges; GetOrCreateRenderTarget finds the
//    render targets the previous Update created; ChangeOwnership finds every
//    range already owned by the same key (no split, no claim, no transfer);
//    the used / accumulated render-target arrays are rebuilt identical; the
//    D3D12 part has no transfer and no clear, every resource state is
//    already the draw state (nothing else changed a render target's state:
//    every such path bumps the epoch) and the command-list bindings are still
//    valid (only a new submission or a transfer clears them).

#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <iterator>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/graphics/util/fetch_identity.h>
#include <rex/perf/perf_split.h>

namespace rex::graphics {

// ---------------------------------------------------------------------------
// 1. MCLA_TEXMEMO v=1
// ---------------------------------------------------------------------------

inline constexpr std::array<const char*, kTexMemoMissCount> kTexMemoMissNames = {
    "generation", "empty", "conflict", "new_dwords"};
inline constexpr std::array<const char*, kFetchBumpReasonCount> kFetchBumpReasonNames = {
    "create", "destroy", "resolve", "other"};

inline std::string FormatTexMemoConfigLine(const TexMemoOptions& o, uint64_t frame) {
  return fmt::format(
      "MCLA_TEXMEMO v=1 kind=config enabled={} v2={} verify={} entries={} ways={} "
      "frame={}",
      int(o.enabled), int(o.v2), int(o.verify), o.v2 ? kTexMemoV2Entries : kTexMemoV1Entries,
      o.v2 ? 2 : 1, frame);
}

// Deltas of the cumulative counters of one perf-split window (same reason and
// seq as MCLA_PERF_SPLIT); counters that go back print 0.
inline std::string FormatTexMemoLine(std::string_view reason, uint64_t seq,
                                     const TexMemoCounters& previous,
                                     const TexMemoCounters& current, const TexMemoOptions& o) {
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  std::string line = fmt::format(
      "MCLA_TEXMEMO v=1 reason={} seq={} enabled={} v2={} verify={} entries={} ways={} "
      "lookups={} hits={}",
      rex::perf::SanitizePerfSplitReason(reason), seq, int(o.enabled), int(o.v2), int(o.verify),
      o.v2 ? kTexMemoV2Entries : kTexMemoV1Entries, o.v2 ? 2 : 1,
      d(current.lookups, previous.lookups), d(current.hits, previous.hits));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < kTexMemoMissCount; ++i) {
    fmt::format_to(out, " miss_{}={}", kTexMemoMissNames[i], d(current.miss[i], previous.miss[i]));
  }
  fmt::format_to(out, " mismatch={}", d(current.mismatch, previous.mismatch));
  for (size_t i = 0; i < kFetchBumpReasonCount; ++i) {
    fmt::format_to(out, " bumps_{}={}", kFetchBumpReasonNames[i],
                   d(current.bumps[i], previous.bumps[i]));
  }
  fmt::format_to(out, " creates_nobump={}", d(current.creates_nobump, previous.creates_nobump));
  return line;
}

// ---------------------------------------------------------------------------
// 2. Render-target Update memo
// ---------------------------------------------------------------------------

// Every value RenderTargetCache::Update and DrawExtentEstimator::EstimateMaxY
// read on the memoised path (host render targets, PA_CL_CLIP_CNTL.clip_disable
// = 0), in this order (src/graphics/pipeline/render_target/cache.cpp Update,
// src/graphics/util/draw_extent_estimator.cpp EstimateMaxY):
enum class RtInput : uint8_t {
  kRasterizationDone,       // Update argument is_rasterization_done
  kNormalizedDepthControl,  // Update argument (RB_DEPTHCONTROL normalized)
  kNormalizedColorMask,     // Update argument
  kMrtClampToMin,           // cvar mrt_edram_used_range_clamp_to_min (Update)
  kRbSurfaceInfo,           // RB_SURFACE_INFO: pitch, MSAA (Update)
  kRbDepthInfo,             // RB_DEPTH_INFO: base, format (Update)
  kRbColorInfo0,            // RB_COLOR_INFO .. RB_COLOR3_INFO: base, format
  kRbColorInfo1,
  kRbColorInfo2,
  kRbColorInfo3,
  kPaScWindowOffset,     // PA_SC_WINDOW_OFFSET (EstimateMaxY)
  kPaScWindowScissorTl,  // PA_SC_WINDOW_SCISSOR_TL.window_offset_disable
  kPaScWindowScissorBr,  // PA_SC_WINDOW_SCISSOR_BR
  kPaScScreenScissorBr,  // PA_SC_SCREEN_SCISSOR_BR
  kPaClClipCntl,         // PA_CL_CLIP_CNTL (clip_disable selects the branch)
  kPaClVteCntl,          // PA_CL_VTE_CNTL (viewport y scale / offset enables)
  kPaSuScModeCntl,       // PA_SU_SC_MODE_CNTL.vtx_window_offset_enable
  kPaSuVtxCntl,          // PA_SU_VTX_CNTL.pix_center
  kPaClVportYScale,      // PA_CL_VPORT_YSCALE
  kPaClVportYOffset,     // PA_CL_VPORT_YOFFSET
  kCount,
};
inline constexpr size_t kRtInputCount = size_t(RtInput::kCount);

// Constant for a render-target cache's lifetime and not compared: the path,
// the resolution scale, the maximum render-target width, the gamma storage
// choice (GetColorResourceFormat) and the host depth encoding (cvars read at
// initialisation). Not read on the memoised path: the CPU vertex-shader
// extent cvars (execute_unclipped_draw_vs_on_cpu*, clip_disable only) and the
// pixel-shader-interlock cvar (not the host render-target path).
struct RtUpdateInputs {
  std::array<uint32_t, kRtInputCount> values{};
  uint64_t vertex_shader = 0;  // Update argument (read only for clip_disable)

  uint32_t& operator[](RtInput i) { return values[size_t(i)]; }
  uint32_t operator[](RtInput i) const { return values[size_t(i)]; }
  bool operator==(const RtUpdateInputs& o) const {
    return vertex_shader == o.vertex_shader &&
           std::memcmp(values.data(), o.values.data(), sizeof(values)) == 0;
  }
};

// The rest of a draw's context.
struct RtUpdateContext {
  bool host_render_targets = false;  // RenderTargetCache::Path::kHostRenderTargets
  bool cpu_vertex_extent = false;    // PA_CL_CLIP_CNTL.clip_disable (CPU VS extent)
  uint64_t epoch = 0;                // RenderTargetCache::update_epoch()
  uint64_t copy_epoch = 0;           // resolves (IssueCopy) of the command processor
  uint64_t submission = 0;
  uint64_t frame = 0;
};

// Why a draw could not skip Update (the first in this order).
enum class RtMemoMiss : uint8_t {
  kPath,        // not the host render-target path (pixel shader interlock)
  kCpuVs,       // clip_disable: the extent may come from the vertex shader on the CPU
  kFirst,       // no successful previous Update recorded (or after a failure)
  kInputs,      // an input differs from the previous draw's
  kEpoch,       // the render-target cache changed since the previous Update
  kCopy,        // a resolve ran since
  kSubmission,  // other submission
  kFrame,       // other frame
  kTransfers,   // the previous Update produced ownership transfers
  kCount,
};
inline constexpr size_t kRtMemoMissCount = size_t(RtMemoMiss::kCount);
inline constexpr std::array<const char*, kRtMemoMissCount> kRtMemoMissNames = {
    "path", "cpu_vs", "first", "inputs", "epoch", "copy", "submission", "frame", "transfers"};

// Verify (the full Update ran for a draw the memo would have skipped): what
// differs between the state before and after it (a correct skip leaves the
// state before as it is).
enum class RtMemoMismatch : uint8_t {
  kFailed,     // Update returned false
  kBound,      // bound render-target bits (GetLastUpdateBoundRenderTargets)
  kFormats,    // their formats
  kKey,        // the accumulated render-target objects (LastUpdateRenderTargetKey)
  kUsed,       // the used render targets of the last Update
  kDepth,      // the depth render target used
  kTransfers,  // Update produced ownership transfers
  kCommands,   // Update wrote command-list commands or pushed barriers
  kCount,
};
inline constexpr size_t kRtMemoMismatchCount = size_t(RtMemoMismatch::kCount);
inline constexpr std::array<const char*, kRtMemoMismatchCount> kRtMemoMismatchNames = {
    "failed", "bound", "formats", "key", "used", "depth", "transfers", "cmds"};

// The render-target cache state an Update determines (render-target objects as
// opaque values).
struct RtUpdateState {
  uint32_t bound_bits = 0;
  std::array<uint32_t, 5> formats{};
  uint64_t key = 0;
  std::array<uint64_t, 5> used{};
  bool transfers_empty = true;
  uint64_t commands = 0;  // command-list commands written so far
  uint64_t barriers = 0;  // pending barriers
};

struct RtMemoCounters {
  uint64_t lookups = 0;
  uint64_t hits = 0;  // draws whose Update was skipped (or would be, in verify)
  std::array<uint64_t, kRtMemoMissCount> miss{};
  uint64_t verified = 0;  // verify: hits whose full Update ran
  std::array<uint64_t, kRtMemoMismatchCount> mismatch{};
};

// What the full Update changed for a draw the memo would have skipped. (A
// ChangeOwnership that changes nothing still bumps the epoch, so the epoch is
// not compared; an ownership change shows as transfers or other bindings.)
inline std::array<bool, kRtMemoMismatchCount> CompareRtUpdateStates(bool update_ok,
                                                                    const RtUpdateState& before,
                                                                    const RtUpdateState& after) {
  std::array<bool, kRtMemoMismatchCount> m{};
  m[size_t(RtMemoMismatch::kFailed)] = !update_ok;
  m[size_t(RtMemoMismatch::kBound)] = before.bound_bits != after.bound_bits;
  m[size_t(RtMemoMismatch::kFormats)] = before.formats != after.formats;
  m[size_t(RtMemoMismatch::kKey)] = before.key != after.key;
  m[size_t(RtMemoMismatch::kUsed)] = before.used != after.used;
  m[size_t(RtMemoMismatch::kDepth)] = before.used[0] != after.used[0];
  m[size_t(RtMemoMismatch::kTransfers)] = !after.transfers_empty;
  m[size_t(RtMemoMismatch::kCommands)] =
      before.commands != after.commands || before.barriers != after.barriers;
  return m;
}

class RtUpdateMemo {
 public:
  // Whether this draw's Update may be skipped; counts the lookup and the
  // first miss reason.
  bool Decide(const RtUpdateInputs& in, const RtUpdateContext& ctx, RtMemoCounters& c) const {
    ++c.lookups;
    const RtMemoMiss miss = Miss(in, ctx);
    if (miss != RtMemoMiss::kCount) {
      ++c.miss[size_t(miss)];
      return false;
    }
    ++c.hits;
    return true;
  }

  RtMemoMiss Miss(const RtUpdateInputs& in, const RtUpdateContext& ctx) const {
    if (!ctx.host_render_targets) {
      return RtMemoMiss::kPath;
    }
    if (ctx.cpu_vertex_extent) {
      return RtMemoMiss::kCpuVs;
    }
    if (!valid_) {
      return RtMemoMiss::kFirst;
    }
    if (!(in == inputs_)) {
      return RtMemoMiss::kInputs;
    }
    if (ctx.epoch != context_.epoch) {
      return RtMemoMiss::kEpoch;
    }
    if (ctx.copy_epoch != context_.copy_epoch) {
      return RtMemoMiss::kCopy;
    }
    if (ctx.submission != context_.submission) {
      return RtMemoMiss::kSubmission;
    }
    if (ctx.frame != context_.frame) {
      return RtMemoMiss::kFrame;
    }
    if (!transfers_empty_) {
      return RtMemoMiss::kTransfers;
    }
    return RtMemoMiss::kCount;
  }

  // After a successful full Update: its inputs, the context with the epoch
  // read after it, and whether it produced transfers. A draw whose context is
  // not memoisable (path, cpu_vs) is recorded as invalid.
  void Record(const RtUpdateInputs& in, const RtUpdateContext& ctx_after, bool transfers_empty) {
    valid_ = ctx_after.host_render_targets && !ctx_after.cpu_vertex_extent;
    inputs_ = in;
    context_ = ctx_after;
    transfers_empty_ = transfers_empty;
  }
  // After a failed Update or when the memo is switched on or off.
  void Invalidate() { valid_ = false; }
  bool valid() const { return valid_; }

 private:
  bool valid_ = false;
  RtUpdateInputs inputs_;
  RtUpdateContext context_;
  bool transfers_empty_ = false;
};

struct RtMemoOptions {
  bool memo = false;    // d3d12_rt_update_memo
  bool verify = false;  // d3d12_rt_update_memo_verify (wins: never skips)
};

inline std::string FormatRtMemoConfigLine(const RtMemoOptions& o, uint64_t frame) {
  return fmt::format("MCLA_CP_L101 v=1 kind=config rt_memo={} rt_memo_verify={} frame={}",
                     int(o.memo), int(o.verify), frame);
}

// The per-window line next to MCLA_CP_L100 (same reason and seq).
inline std::string FormatCpL101Line(std::string_view reason, uint64_t seq,
                                    const RtMemoCounters& previous, const RtMemoCounters& current,
                                    const RtMemoOptions& o) {
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  std::string line = fmt::format(
      "MCLA_CP_L101 v=1 reason={} seq={} rt_memo={} rt_memo_verify={} rt_lookups={} "
      "rt_memo_hits={} rt_verified={} rt_miss=",
      rex::perf::SanitizePerfSplitReason(reason), seq, int(o.memo), int(o.verify),
      d(current.lookups, previous.lookups), d(current.hits, previous.hits),
      d(current.verified, previous.verified));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < kRtMemoMissCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kRtMemoMissNames[i],
                   d(current.miss[i], previous.miss[i]));
  }
  line += " rt_mm=";
  for (size_t i = 0; i < kRtMemoMismatchCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kRtMemoMismatchNames[i],
                   d(current.mismatch[i], previous.mismatch[i]));
  }
  return line;
}

}  // namespace rex::graphics
