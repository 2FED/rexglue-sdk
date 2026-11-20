/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l119 shared-memory census and request fast path
 */

#pragma once

// M11 l119: pure helpers of the shared-memory census (MCLA_SHM v=1, the
// mcla_shm_census switch) and of the exact single-range request fast path
// (shared_memory_single_range_fast); no globals, no OS calls; unit-tested in
// tests/unit/graphics/shm_census_test.cpp.
//
// Request normalization and the invalid-page run building are the code of
// SharedMemory::RequestRanges before l119, moved here unchanged so that the
// general path (any count) and the single-range path (count 1, no vector, no
// sort, no merge) share one implementation and can be compared in a test.

#include <algorithm>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <fmt/format.h>

#include <rex/perf/perf_split.h>

namespace rex::graphics::shm {

using Range = std::pair<uint32_t, uint32_t>;  // (start, length) bytes or pages

// ---------------------------------------------------------------------------
// Request normalization.
// ---------------------------------------------------------------------------
enum class RequestPlan : uint8_t {
  kOk,          // out holds the sorted, merged, non-empty ranges
  kEmpty,       // nothing to request (every length 0): the request succeeds
  kOutOfRange,  // a range leaves the buffer: the request fails
};

// The general path: drops empty ranges, fails on a range outside
// [0, buffer_size), sorts by start and merges overlapping or touching ranges.
inline RequestPlan NormalizeRequestRanges(const Range* ranges, size_t count, uint32_t buffer_size,
                                          std::vector<Range>& out) {
  out.clear();
  out.reserve(count);
  for (size_t i = 0; i < count; ++i) {
    const uint32_t start = ranges[i].first;
    const uint32_t length = ranges[i].second;
    if (!length) {
      continue;
    }
    if (start > buffer_size || (buffer_size - start) < length) {
      return RequestPlan::kOutOfRange;
    }
    out.emplace_back(start, length);
  }
  if (out.empty()) {
    return RequestPlan::kEmpty;
  }
  std::sort(out.begin(), out.end(),
            [](const Range& a, const Range& b) { return a.first < b.first; });
  size_t write = 0;
  for (size_t i = 1; i < out.size(); ++i) {
    Range& previous = out[write];
    const Range& current = out[i];
    const uint64_t previous_end = uint64_t(previous.first) + uint64_t(previous.second);
    const uint64_t current_start = uint64_t(current.first);
    if (current_start <= previous_end) {
      const uint64_t current_end = current_start + uint64_t(current.second);
      if (current_end > previous_end) {
        previous.second = uint32_t(current_end - uint64_t(previous.first));
      }
    } else {
      out[++write] = current;
    }
  }
  out.resize(write + 1);
  return RequestPlan::kOk;
}

// The single-range path: the same result as NormalizeRequestRanges(&range, 1)
// without the vector (a single range needs no sort and no merge).
inline RequestPlan NormalizeSingleRequestRange(const Range& range, uint32_t buffer_size,
                                               Range* out) {
  if (!range.second) {
    return RequestPlan::kEmpty;
  }
  if (range.first > buffer_size || (buffer_size - range.first) < range.second) {
    return RequestPlan::kOutOfRange;
  }
  *out = range;
  return RequestPlan::kOk;
}

// Appends the runs of invalid pages of one byte range (page runs: first page,
// page count) to runs, coalescing with the last run already in runs when it
// ends where the new one starts. Pages of the first and last 64-page word
// outside the range count as valid. valid_flags may be null (nothing valid).
// The run building of the RequestRanges slow path (under the global lock).
inline void AppendInvalidPageRuns(const uint64_t* valid_flags, uint32_t page_size_log2,
                                  const Range& range, std::vector<Range>& runs) {
  const auto append = [&runs](uint32_t page_start, uint32_t page_count) {
    if (!page_count) {
      return;
    }
    if (!runs.empty()) {
      Range& last = runs.back();
      if (last.first + last.second == page_start) {
        last.second += page_count;
        return;
      }
    }
    runs.emplace_back(page_start, page_count);
  };
  const uint32_t page_first = range.first >> page_size_log2;
  const uint32_t page_last = (range.first + range.second - 1) >> page_size_log2;
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;
  uint32_t range_start = UINT32_MAX;
  for (uint32_t i = block_first; i <= block_last; ++i) {
    uint64_t block_valid = valid_flags ? valid_flags[i] : 0;
    // Consider pages in the block outside the requested range valid.
    if (i == block_first) {
      const uint64_t block_before = (uint64_t(1) << (page_first & 63)) - 1;
      block_valid |= block_before;
    }
    if (i == block_last && (page_last & 63) != 63) {
      const uint64_t block_inside = (uint64_t(1) << ((page_last & 63) + 1)) - 1;
      block_valid |= ~block_inside;
    }
    while (true) {
      if (range_start == UINT32_MAX) {
        // Check if need to open a new range.
        const uint64_t invalid = ~block_valid;
        if (!invalid) {
          break;
        }
        range_start = (i << 6) + uint32_t(std::countr_zero(invalid));
      } else {
        // Check if need to close the range. Ignore the valid pages before
        // the beginning of the range.
        uint64_t block_valid_from_start = block_valid;
        if (i == (range_start >> 6)) {
          block_valid_from_start &= ~((uint64_t(1) << (range_start & 63)) - 1);
        }
        if (!block_valid_from_start) {
          break;
        }
        const uint32_t block_page = uint32_t(std::countr_zero(block_valid_from_start));
        append(range_start, (i << 6) + block_page - range_start);
        // In the next iteration within this block, consider this range valid
        // since it has been queued for upload.
        block_valid |= (uint64_t(1) << block_page) - 1;
        range_start = UINT32_MAX;
      }
    }
  }
  if (range_start != UINT32_MAX) {
    append(range_start, page_last + 1 - range_start);
  }
}

// ---------------------------------------------------------------------------
// Census (mcla_shm_census).
// ---------------------------------------------------------------------------
inline constexpr uint32_t kVersion = 1;

// Hot 256 KiB blocks: CPU-write-faulted in at least kHotK of the last kHotM
// closed frames (bit 0 of the 8-bit history = the frame that just closed).
inline constexpr uint32_t kHotK = 6;
inline constexpr uint32_t kHotM = 8;
constexpr bool IsHotHistory(uint8_t history) {
  return uint32_t(std::popcount(history)) >= kHotK;
}

// up_same sampling: a fixed 1/16 of the pages (a multiplicative hash of the
// page index, so ring buffers and strided layouts do not alias with the
// sample). Every upload of a sampled page is hashed and compared with the
// hash of that page's previous upload.
inline constexpr uint32_t kHashSampleLog2 = 4;
constexpr bool IsHashSampledPage(uint32_t page) {
  return ((page * 0x9E3779B1u) >> (32 - kHashSampleLog2)) == 0;
}

// First touch per submission (the (e1) copy prologue's eligibility): touch[p]
// and gpu[p] hold the stamp of the last submission in which a request (any
// request, fast path included) referenced page p, or the GPU wrote it
// (resolve, memexport). Stamp 0 = never.
enum class UploadTouch : uint8_t {
  kFirst,    // no page of the run referenced earlier in this submission
  kRetouch,  // some page referenced earlier in this submission (CPU data only)
  kGpu,      // some page GPU-written earlier in this submission
};
inline UploadTouch ClassifyUploadRun(const uint32_t* touch, const uint32_t* gpu,
                                     uint32_t page_first, uint32_t page_count, uint32_t stamp) {
  bool retouch = false;
  for (uint32_t p = page_first; p < page_first + page_count; ++p) {
    if (gpu[p] == stamp) {
      return UploadTouch::kGpu;
    }
    retouch |= touch[p] == stamp;
  }
  return retouch ? UploadTouch::kRetouch : UploadTouch::kFirst;
}

// A submission number as a non-zero stamp.
constexpr uint32_t SubmissionStamp(uint64_t submission) {
  const uint32_t stamp = uint32_t(submission);
  return stamp ? stamp : 1u;
}

inline constexpr uint32_t kSourceCount = 6;  // request sources (no "gpuwritten")
inline constexpr std::string_view kSourceNames[kSourceCount] = {"other", "vb",      "ib",
                                                                "tex",   "resolve", "memexport"};
inline constexpr uint32_t kThreadClassCount = 3;
inline constexpr std::string_view kThreadClassNames[kThreadClassCount] = {"cp", "render", "other"};

// Cumulative counters; a window is the difference of two snapshots.
struct Counters {
  // Requests (command processor thread).
  uint64_t req_calls = 0;   // RequestRanges calls
  uint64_t req_ranges = 0;  // ranges passed to them
  uint64_t req_bytes = 0;   // requested bytes (after merging)
  uint64_t req_src[kSourceCount] = {};
  uint64_t fast = 0;           // every page valid: lock-free return
  uint64_t single = 0;         // took the single-range path (of req_calls)
  uint64_t locked = 0;         // took the global lock (run building)
  uint64_t req_offthread = 0;  // calls from other threads (not counted above)
  // Uploads (command processor thread).
  uint64_t up_calls = 0;  // UploadRanges calls (requests that upload)
  uint64_t up_runs = 0;   // page runs uploaded
  uint64_t up_pages = 0;  // pages uploaded
  // Sampled upload timing (perf split on): ticks of the sampled calls.
  uint64_t up_timed = 0;
  uint64_t build_ticks = 0;    // lock, run building, upload-ahead
  uint64_t barrier_ticks = 0;  // transition to COPY_DEST and SubmitBarriers
  uint64_t pool_ticks = 0;     // upload buffer pool requests
  uint64_t valid_ticks = 0;    // MakeRangeValid (valid bits and the arm)
  uint64_t memcpy_ticks = 0;   // guest memory to the upload buffer
  uint64_t rec_ticks = 0;      // CopyBufferRegion recording
  // Invalidations (any thread, under the global lock).
  uint64_t inval_calls = 0;        // CPU write faults (widened)
  uint64_t inval_req_pages = 0;    // their pages before the widening
  uint64_t inval_pages = 0;        // their pages after the widening
  uint64_t inval_exact_calls = 0;  // exact (guest protect, decommit, release)
  uint64_t inval_exact_pages = 0;
  // Memory side (rexruntime, any thread).
  uint64_t arm_calls = 0;
  uint64_t arm_pages = 0;
  uint64_t arm_ticks = 0;
  uint64_t disarm_calls = 0;
  uint64_t disarm_pages = 0;
  uint64_t disarm_ticks = 0;
  uint64_t protect_failures = 0;
  uint64_t faults = 0;  // handled non-MMIO write faults
  uint64_t fault_class[kThreadClassCount] = {};
  uint64_t fault_class_ticks[kThreadClassCount] = {};  // census only
  uint64_t unwatched_calls = 0;                        // l119 M3: invalidations with no watch armed
  uint64_t unwatched_pages = 0;
  // Census only.
  uint64_t census_frames = 0;
  uint64_t up_first_sub = 0;
  uint64_t up_retouch_sub = 0;
  uint64_t up_gpu_sub = 0;
  uint64_t hash_pages = 0;        // sampled pages hashed at upload
  uint64_t hash_new = 0;          // of them, no previous hash (first upload or GPU-written since)
  uint64_t hash_same = 0;         // of them, the same bytes as the previous upload
  uint64_t hot_block_frames = 0;  // sum over frames of the hot block count
  uint64_t hot_req = 0;
  uint64_t hot_req_bytes = 0;
  uint64_t hot_fast = 0;
  uint64_t hot_up = 0;
  uint64_t hot_up_pages = 0;
  uint64_t hot_faults = 0;
  uint64_t hot_arms = 0;
};

struct LineOptions {
  bool census = false;
  bool single_fast = true;
  bool invalidate_unwatched = true;
  uint32_t page_size_log2 = 12;
};

inline uint64_t Delta(uint64_t a, uint64_t b) {
  return a >= b ? a - b : 0;
}

// The per-window line next to MCLA_PERF_SPLIT (same reason and seq). tsc_mhz
// is the window's TSC rate. Sampled timings are scaled to all upload calls.
inline std::string FormatShmLine(std::string_view reason, uint64_t seq, const Counters& p,
                                 const Counters& c, double tsc_mhz, const LineOptions& o) {
  const auto d = [](uint64_t a, uint64_t b) { return Delta(a, b); };
  const auto ms = [tsc_mhz](uint64_t ticks) { return rex::perf::TicksToMs(ticks, tsc_mhz); };
  const uint64_t up_calls = d(c.up_calls, p.up_calls);
  const uint64_t up_timed = d(c.up_timed, p.up_timed);
  const double scale = up_timed ? double(up_calls) / double(up_timed) : 0.0;
  const auto sampled_ms = [&](uint64_t a, uint64_t b) { return ms(d(a, b)) * scale; };
  const uint64_t arm_calls = d(c.arm_calls, p.arm_calls);
  const uint64_t disarm_calls = d(c.disarm_calls, p.disarm_calls);
  const double arm_ms = ms(d(c.arm_ticks, p.arm_ticks));
  const double disarm_ms = ms(d(c.disarm_ticks, p.disarm_ticks));
  const uint32_t kb_shift = o.page_size_log2 >= 10 ? o.page_size_log2 - 10 : 0;
  std::string out = fmt::format(
      "MCLA_SHM v={} reason={} seq={} census={} single_fast={} inval_unwatched={} req={} "
      "req_ranges={} req_kb={} req_src=",
      kVersion, rex::perf::SanitizePerfSplitReason(reason), seq, int(o.census), int(o.single_fast),
      int(o.invalidate_unwatched), d(c.req_calls, p.req_calls), d(c.req_ranges, p.req_ranges),
      d(c.req_bytes, p.req_bytes) >> 10);
  for (uint32_t s = 0; s < kSourceCount; ++s) {
    fmt::format_to(std::back_inserter(out), "{}{}:{}", s ? "," : "", kSourceNames[s],
                   d(c.req_src[s], p.req_src[s]));
  }
  fmt::format_to(std::back_inserter(out),
                 " fast={} single={} locked={} req_offthread={} up_calls={} up_runs={} "
                 "up_pages={} up_kb={}",
                 d(c.fast, p.fast), d(c.single, p.single), d(c.locked, p.locked),
                 d(c.req_offthread, p.req_offthread), up_calls, d(c.up_runs, p.up_runs),
                 d(c.up_pages, p.up_pages), d(c.up_pages, p.up_pages) << kb_shift);
  fmt::format_to(std::back_inserter(out),
                 " arm_calls={} arm_pages={} arm_ms={:.2f} arm_us_per_call={:.2f} "
                 "disarm_calls={} disarm_pages={} disarm_ms={:.2f} disarm_us_per_call={:.2f} "
                 "protect_fail={}",
                 arm_calls, d(c.arm_pages, p.arm_pages), arm_ms,
                 arm_calls ? arm_ms * 1000.0 / double(arm_calls) : 0.0, disarm_calls,
                 d(c.disarm_pages, p.disarm_pages), disarm_ms,
                 disarm_calls ? disarm_ms * 1000.0 / double(disarm_calls) : 0.0,
                 d(c.protect_failures, p.protect_failures));
  fmt::format_to(std::back_inserter(out), " faults={}", d(c.faults, p.faults));
  for (uint32_t t = 0; t < kThreadClassCount; ++t) {
    fmt::format_to(std::back_inserter(out), " faults_{}={}", kThreadClassNames[t],
                   d(c.fault_class[t], p.fault_class[t]));
  }
  for (uint32_t t = 0; t < kThreadClassCount; ++t) {
    fmt::format_to(std::back_inserter(out), " fault_ms_{}={:.2f}", kThreadClassNames[t],
                   ms(d(c.fault_class_ticks[t], p.fault_class_ticks[t])));
  }
  fmt::format_to(std::back_inserter(out),
                 " inval={} inval_req_pages={} inval_pages={} inval_exact={} "
                 "inval_exact_pages={} unwatched_inval={} unwatched_inval_pages={}",
                 d(c.inval_calls, p.inval_calls), d(c.inval_req_pages, p.inval_req_pages),
                 d(c.inval_pages, p.inval_pages), d(c.inval_exact_calls, p.inval_exact_calls),
                 d(c.inval_exact_pages, p.inval_exact_pages),
                 d(c.unwatched_calls, p.unwatched_calls), d(c.unwatched_pages, p.unwatched_pages));
  fmt::format_to(std::back_inserter(out),
                 " up_timed={} up_build_ms={:.2f} up_barrier_ms={:.2f} up_pool_ms={:.2f} "
                 "up_valid_ms={:.2f} up_memcpy_ms={:.2f} up_rec_ms={:.2f}",
                 up_timed, sampled_ms(c.build_ticks, p.build_ticks),
                 sampled_ms(c.barrier_ticks, p.barrier_ticks),
                 sampled_ms(c.pool_ticks, p.pool_ticks), sampled_ms(c.valid_ticks, p.valid_ticks),
                 sampled_ms(c.memcpy_ticks, p.memcpy_ticks), sampled_ms(c.rec_ticks, p.rec_ticks));
  const uint64_t frames = d(c.census_frames, p.census_frames);
  const uint64_t hash_pages = d(c.hash_pages, p.hash_pages);
  const uint64_t hash_new = d(c.hash_new, p.hash_new);
  const uint64_t hash_same = d(c.hash_same, p.hash_same);
  const uint64_t hash_compared = hash_pages >= hash_new ? hash_pages - hash_new : 0;
  const uint64_t hot_req = d(c.hot_req, p.hot_req);
  const uint64_t hot_up = d(c.hot_up, p.hot_up);
  fmt::format_to(std::back_inserter(out),
                 " census_frames={} up_first_sub={} up_retouch_sub={} up_gpu_sub={} "
                 "hash_pages={} hash_new={} hash_same={} same_share={:.3f}",
                 frames, d(c.up_first_sub, p.up_first_sub), d(c.up_retouch_sub, p.up_retouch_sub),
                 d(c.up_gpu_sub, p.up_gpu_sub), hash_pages, hash_new, hash_same,
                 hash_compared ? double(hash_same) / double(hash_compared) : 0.0);
  fmt::format_to(std::back_inserter(out),
                 " hot_k={} hot_m={} hot_blocks_avg={:.1f} hot_req={} hot_req_kb={} hot_fast={} "
                 "hot_up={} hot_up_pages={} hot_faults={} hot_arms={} hot_req_per_up={:.2f}",
                 kHotK, kHotM,
                 frames ? double(d(c.hot_block_frames, p.hot_block_frames)) / double(frames) : 0.0,
                 hot_req, d(c.hot_req_bytes, p.hot_req_bytes) >> 10, d(c.hot_fast, p.hot_fast),
                 hot_up, d(c.hot_up_pages, p.hot_up_pages), d(c.hot_faults, p.hot_faults),
                 d(c.hot_arms, p.hot_arms), hot_up ? double(hot_req) / double(hot_up) : 0.0);
  return out;
}

inline std::string FormatShmConfigLine(const LineOptions& o, uint64_t frame) {
  return fmt::format(
      "MCLA_SHM v={} kind=config census={} single_fast={} inval_unwatched={} hot_k={} hot_m={} "
      "hash_sample=1/{} frame={}",
      kVersion, int(o.census), int(o.single_fast), int(o.invalidate_unwatched), kHotK, kHotM,
      1u << kHashSampleLog2, frame);
}

}  // namespace rex::graphics::shm
