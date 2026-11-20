/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l118 vertex-slot skip validation
 */

#pragma once

// M11 l118: pure helpers of the vertex-buffer slot skip validation
// (d3d12_vb_skip_validate, MCLA_VB v=1, MCLA_VB_STALE v=1); no globals, no OS
// calls; unit-tested in tests/unit/graphics/vb_slot_check_test.cpp.
//
// D3D12CommandProcessor::IssueDraw skips SharedMemory::RequestRange for a
// vertex fetch slot (A) while its in-sync bit is set and (B) when the slot's
// fetch constant has the same address and size as its last request. Neither
// skip looked at the shared-memory valid bitmap, so a buffer the guest CPU
// rewrote in place (the write watch cleared its valid bits) could be drawn
// with the stale host copy (docs/evidence/M11-vertex-slot-cache-check-20261120.md).
// Upstream Xenia requests every slot on every draw. The fix lets a skip
// happen only while every page of the range is still valid.

#include <cstdint>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/perf/perf_split.h>

namespace rex::graphics {

// Whether every page of [start, start + length) has its bit set in the
// valid-page bitmap (bit p & 63 of word p >> 6 for page p = address >>
// page_size_log2). Bits of the first and last word outside the range are
// ignored. length 0 is valid. The caller keeps the range inside the bitmap.
// This is the lock-free scan of SharedMemory::RequestRanges (its fast path,
// shared_memory.cpp before l118), moved here so SharedMemory::IsRangeValidLockFree and
// RequestRanges share one implementation.
inline bool IsPageRangeValidInBitmap(const uint64_t* valid_flags, uint32_t page_size_log2,
                                     uint32_t start, uint32_t length) {
  if (!length) {
    return true;
  }
  const uint32_t page_first = start >> page_size_log2;
  const uint32_t page_last = uint32_t((uint64_t(start) + length - 1) >> page_size_log2);
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;
  for (uint32_t i = block_first; i <= block_last; ++i) {
    uint64_t block_valid = valid_flags[i];
    if (i == block_first) {
      const uint64_t block_before = (uint64_t(1) << (page_first & 63)) - 1;
      block_valid |= block_before;
    }
    if (i == block_last && (page_last & 63) != 63) {
      const uint64_t block_inside = (uint64_t(1) << ((page_last & 63) + 1)) - 1;
      block_valid |= ~block_inside;
    }
    if (block_valid != UINT64_MAX) {
      return false;
    }
  }
  return true;
}

// Cumulative counters (command-processor thread only).
struct VbSlotCounters {
  uint64_t slots = 0;                // vertex fetch slots visited by draws
  uint64_t insync_skip = 0;          // skip A taken
  uint64_t same_skip = 0;            // skip B taken
  uint64_t insync_skip_invalid = 0;  // skip A taken or refused with an invalid page
  uint64_t same_skip_invalid = 0;    // skip B taken or refused with an invalid page
  uint64_t requests = 0;             // RequestRange calls of the loop
};

enum class VbSkipKind : uint8_t { kInSync, kSame };

// Whether the skip happens: always when the range is valid; with an invalid
// page only when the validation is off (the old behaviour). Counts it.
inline bool DecideVbSkip(VbSkipKind kind, bool range_valid, bool validate, VbSlotCounters& c) {
  const bool skip = range_valid || !validate;
  if (kind == VbSkipKind::kInSync) {
    c.insync_skip += skip ? 1 : 0;
    c.insync_skip_invalid += range_valid ? 0 : 1;
  } else {
    c.same_skip += skip ? 1 : 0;
    c.same_skip_invalid += range_valid ? 0 : 1;
  }
  return skip;
}

inline constexpr uint32_t kVbStaleLinesPerSession = 16;

inline std::string FormatVbConfigLine(bool validate, uint64_t frame) {
  return fmt::format("MCLA_VB v=1 kind=config validate={} frame={}", int(validate), frame);
}

// The per-window line next to MCLA_PERF_SPLIT (same reason and seq); counters
// that go back print 0.
inline std::string FormatVbLine(std::string_view reason, uint64_t seq, const VbSlotCounters& p,
                                const VbSlotCounters& c, bool validate) {
  auto d = [](uint64_t a, uint64_t b) { return a >= b ? a - b : 0; };
  return fmt::format(
      "MCLA_VB v=1 reason={} seq={} validate={} vb_slots={} vb_insync_skip={} vb_same_skip={} "
      "vb_insync_skip_invalid={} vb_same_skip_invalid={} vb_requests={}",
      rex::perf::SanitizePerfSplitReason(reason), seq, int(validate), d(c.slots, p.slots),
      d(c.insync_skip, p.insync_skip), d(c.same_skip, p.same_skip),
      d(c.insync_skip_invalid, p.insync_skip_invalid), d(c.same_skip_invalid, p.same_skip_invalid),
      d(c.requests, p.requests));
}

// address and size in bytes.
inline std::string FormatVbStaleLine(uint32_t slot, uint32_t address, uint32_t size,
                                     VbSkipKind kind, bool validate, uint64_t frame,
                                     uint64_t draw) {
  return fmt::format(
      "MCLA_VB_STALE v=1 slot={} addr=0x{:08X} size={} kind={} validate={} frame={} draw={}", slot,
      address, size, kind == VbSkipKind::kInSync ? "insync" : "same", int(validate), frame, draw);
}

}  // namespace rex::graphics
