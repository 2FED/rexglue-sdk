/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <chrono>
#include <cstdlib>
#include <cstring>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/bit.h>
#include <rex/dbg.h>
#include <rex/graphics/shared_memory.h>
#include <rex/graphics/util/shm_census.h>
#include <rex/graphics/util/vb_slot_check.h>
#include <rex/hash.h>
#include <rex/math.h>
#include <rex/memory.h>
#include <rex/thread.h>

#include <rex/logging.h>

#include <fmt/format.h>

REXCVAR_DEFINE_INT32(shared_memory_upload_ahead_pages, 0, "GPU",
                     "M10 step 2 upload-ahead: when a request uploads an invalid run, also "
                     "upload (and watch) the contiguous invalid, CPU-owned, committed "
                     "guest-writable pages around it inside the same 256 KiB block, up to this "
                     "many pages in the run. 0 = off; only 16 and 64 are accepted")
    .validator([](std::string_view value) {
      return value == "0" || value == "16" || value == "64";
    })
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(shared_memory_single_range_fast, true, "GPU",
                    "M11 l119: a request of one range skips the per-thread vector, the sort "
                    "and the merge of the general path (exact: the same ranges, validity "
                    "check and uploads; tests/unit/graphics/shm_census_test.cpp). false = the "
                    "general path for every request (A/B)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(
    shared_memory_hot_compare, false, "GPU",
    "M11 l120 (a2): pages the CPU rewrites in at least shared_memory_hot_compare_k "
    "of the last 8 frames (vertex / index data only: no texture or range watch, no "
    "GPU-written data) are no longer write-protected; each request compares the "
    "requested guest bytes with a CPU shadow of the bytes last copied and copies the "
    "page (guest -> shadow -> upload) only when they differ. Saves the arm, the write "
    "fault and the disarm of those pages. MCLA_SHM_HOT. Latched at the frame end")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(
    shared_memory_hot_compare_verify, false, "GPU",
    "M11 l120: verify of shared_memory_hot_compare without changing behaviour (wins "
    "over it): arming, validity and uploads stay as without the lever; the hot "
    "classification, the shadows and the compares run in parallel and are checked "
    "against the protection (cmp_diff_valid must be 0; MCLA_SHM_HOT_BAD lines). "
    "Latched at the frame end")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(
    shared_memory_hot_compare_k, 6, "GPU",
    "M11 l120: a page enters the hot set when it was uploaded (or, while hot, found "
    "changed) in at least this many of the last 8 frames (1-8); it leaves at 2 or "
    "fewer")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(shared_memory_hot_compare_exit_equal, 32, "GPU",
                     "M11 l120: a hot page is protected again after this many consecutive equal "
                     "compares (static data; 1-255)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(
    shared_memory_hot_compare_max_mb, 16, "GPU",
    "M11 l120: shadow budget of the hot set in MiB (1-256, 4 KiB per hot page); when "
    "it is full the hot page changed longest ago is evicted")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(
    shared_memory_hot_compare_span, false, "GPU",
    "M11 l121 (KI-090 A/B only): true = the l120 behaviour of shared_memory_hot_compare: "
    "compare only the requested bytes of a hot page and fire the global watches for the "
    "page alone. false (default) = compare the whole page and treat a difference as the "
    "write fault it replaces (the same invalidation and watch callbacks over the 256 KiB "
    "block). Latched at the frame end")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics {

namespace wc = rex::memory::watch_census;

namespace {
// Write-tracking statistics, reported once a minute. All members are only
// touched with the global critical region held.
struct WatchStats {
  std::vector<uint32_t> page_valid_count;
  uint64_t valid_calls = 0;
  uint64_t valid_pages = 0;
  uint64_t gpu_valid_calls = 0;
  uint64_t gpu_valid_pages = 0;
  uint64_t invalidate_calls = 0;
  uint64_t invalidate_pages = 0;
  uint64_t invalidate_exact_calls = 0;
  std::chrono::steady_clock::time_point next_report{};
  runtime::MemoryAccessDiagnosticSnapshot last_memory{};
};
WatchStats g_watch_stats;

void CountValidPagesLocked(memory::Memory& memory, uint32_t page_first, uint32_t page_last,
                           bool written_by_gpu, uint32_t page_count_total,
                           uint32_t page_size_log2) {
  WatchStats& s = g_watch_stats;
  if (s.page_valid_count.size() != page_count_total) {
    s.page_valid_count.assign(page_count_total, 0);
  }
  ++s.valid_calls;
  s.valid_pages += page_last - page_first + 1;
  if (written_by_gpu) {
    ++s.gpu_valid_calls;
    s.gpu_valid_pages += page_last - page_first + 1;
  } else {
    // The per-page histogram covers CPU-to-GPU uploads only.
    for (uint32_t i = page_first; i <= page_last && i < page_count_total; ++i) {
      ++s.page_valid_count[i];
    }
  }
  if ((s.valid_calls & 1023) != 0) {
    return;
  }
  const auto now = std::chrono::steady_clock::now();
  if (s.next_report.time_since_epoch().count() == 0) {
    s.next_report = now + std::chrono::seconds(60);
    return;
  }
  if (now < s.next_report) {
    return;
  }
  s.next_report = now + std::chrono::seconds(60);
  uint64_t distinct = 0, hot60 = 0, hot600 = 0, hot1800 = 0;
  uint64_t arms600 = 0, arms1800 = 0;
  uint32_t top_block[3] = {0, 0, 0};
  uint64_t top_block_count[3] = {0, 0, 0};
  uint64_t block_sum = 0;
  for (uint32_t i = 0; i < page_count_total; ++i) {
    const uint32_t c = s.page_valid_count[i];
    block_sum += c;
    if (c) {
      ++distinct;
      if (c >= 60) ++hot60;
      if (c >= 600) { ++hot600; arms600 += c; }
      if (c >= 1800) { ++hot1800; arms1800 += c; }
    }
    if ((i & 63) == 63) {
      for (int k = 0; k < 3; ++k) {
        if (block_sum > top_block_count[k]) {
          for (int m = 2; m > k; --m) {
            top_block_count[m] = top_block_count[m - 1];
            top_block[m] = top_block[m - 1];
          }
          top_block_count[k] = block_sum;
          top_block[k] = (i >> 6) << (6 + page_size_log2);
          break;
        }
      }
      block_sum = 0;
    }
  }
  REXGPU_INFO(
      "MCLA watch stats/min: valid calls {} (gpu {}, gpu pages {}) pages {}; invalidations {} (exact {}) "
      "pages {}; distinct pages {}, >=60 {}, >=600 {} ({} of page-validations), >=1800 {} ({}); "
      "top 256KB blocks {:08X}:{} {:08X}:{} {:08X}:{}",
      s.valid_calls, s.gpu_valid_calls, s.gpu_valid_pages, s.valid_pages, s.invalidate_calls,
      s.invalidate_exact_calls, s.invalidate_pages, distinct, hot60, hot600, arms600, hot1800,
      arms1800, top_block[0], top_block_count[0], top_block[1], top_block_count[1], top_block[2],
      top_block_count[2]);
  const runtime::MemoryAccessDiagnosticSnapshot m = memory.GetAccessDiagnosticSnapshot();
  const runtime::MemoryAccessDiagnosticSnapshot& p = s.last_memory;
  REXGPU_INFO(
      "MCLA watch protect/min: arm calls {} ({} us, lock wait {} us), disarm calls {} ({} us)",
      m.watch_arm_calls - p.watch_arm_calls, m.watch_arm_us - p.watch_arm_us,
      m.watch_arm_lock_wait_us - p.watch_arm_lock_wait_us,
      m.watch_disarm_calls - p.watch_disarm_calls, m.watch_disarm_us - p.watch_disarm_us);
  s.last_memory = m;
  std::fill(s.page_valid_count.begin(), s.page_valid_count.end(), 0);
  s.valid_calls = s.valid_pages = s.gpu_valid_calls = s.gpu_valid_pages = 0;
  s.invalidate_calls = s.invalidate_pages = s.invalidate_exact_calls = 0;
}
uint32_t InvalidateWidenPages() {
  static const uint32_t pages = [] {
    const char* value = std::getenv("MCLA_INVALIDATE_WIDEN_PAGES");
    uint32_t parsed = value ? uint32_t(std::strtoul(value, nullptr, 10)) : 64;
    if (parsed < 1 || parsed > 64 || (parsed & (parsed - 1)) != 0) {
      parsed = 64;
    }
    REXGPU_INFO("MCLA shared memory: invalidation widening {} pages", parsed);
    return parsed;
  }();
  return pages;
}
}  // namespace

SharedMemory::SharedMemory(memory::Memory& memory) : memory_(memory) {
  page_size_log2_ = rex::log2_ceil(uint32_t(rex::memory::page_size()));
}

SharedMemory::~SharedMemory() {
  ShutdownCommon();
}

void SharedMemory::InitializeCommon() {
  num_system_page_flags_ = ((kBufferSize >> page_size_log2_) + 63) / 64;
  valid_buffer_a_.assign(num_system_page_flags_, 0);
  valid_buffer_b_.assign(num_system_page_flags_, 0);
  system_page_flags_valid_and_gpu_written_.assign(num_system_page_flags_, 0);
  active_valid_flags_.store(valid_buffer_a_.data(), std::memory_order_relaxed);
  staging_valid_flags_.store(valid_buffer_b_.data(), std::memory_order_relaxed);
  gpu_written_data_dirty_.store(false, std::memory_order_relaxed);
  dirty_blocks_.store(0, std::memory_order_relaxed);

  // M11 l120 (a2): the hot-set bitmaps (the table is sized when the mode is
  // first switched on).
  hot_words_ = 0;
  hot_bits_.reset(new std::atomic<uint64_t>[num_system_page_flags_]);
  hot_stale_bits_.reset(new std::atomic<uint64_t>[num_system_page_flags_]);
  hot_faulted_bits_.reset(new std::atomic<uint64_t>[num_system_page_flags_]);
  for (uint32_t i = 0; i < num_system_page_flags_; ++i) {
    hot_bits_[i].store(0, std::memory_order_relaxed);
    hot_stale_bits_[i].store(0, std::memory_order_relaxed);
    hot_faulted_bits_[i].store(0, std::memory_order_relaxed);
  }
  // M11 l121: the shadow and verify bitmaps and the per-page fault records.
  hot_shadow_bits_.reset(new std::atomic<uint64_t>[num_system_page_flags_]);
  hot_covered_bits_.reset(new std::atomic<uint64_t>[num_system_page_flags_]);
  for (uint32_t i = 0; i < num_system_page_flags_; ++i) {
    hot_shadow_bits_[i].store(0, std::memory_order_relaxed);
    hot_covered_bits_[i].store(0, std::memory_order_relaxed);
  }
  {
    const size_t pages = size_t(num_system_page_flags_) * 64;
    hot_fault_watches_.reset(new std::atomic<uint32_t>[pages]);
    hot_fault_watch_page_.reset(new std::atomic<uint32_t>[pages]);
    for (size_t i = 0; i < pages; ++i) {
      hot_fault_watches_[i].store(0, std::memory_order_relaxed);
      hot_fault_watch_page_[i].store(UINT32_MAX, std::memory_order_relaxed);
    }
  }
  hot_words_ = num_system_page_flags_;
  hot_total_.store(0, std::memory_order_relaxed);
  census_.history.assign(num_system_page_flags_, 0);
  census_.faulted.assign((num_system_page_flags_ + 63) / 64, 0);
  census_.history_next.assign(num_system_page_flags_, 0);
  census_.faulted_closed.assign((num_system_page_flags_ + 63) / 64, 0);
  census_.shadow[0].assign(num_system_page_flags_, 0);
  census_.shadow[1].assign(num_system_page_flags_, 0);

  memory_invalidation_callback_handle_ =
      memory_.RegisterPhysicalMemoryInvalidationCallback(MemoryInvalidationCallbackThunk, this);
}

void SharedMemory::InitializeSparseHostGpuMemory(uint32_t granularity_log2) {
  assert_true(granularity_log2 <= kBufferSizeLog2);
  assert_true(host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX);
  host_gpu_memory_sparse_granularity_log2_ = granularity_log2;
  host_gpu_memory_sparse_allocated_.resize(
      size_t(1) << (std::max(kBufferSizeLog2 - granularity_log2, uint32_t(6)) - 6));
}

void SharedMemory::ShutdownCommon() {
  ReleaseTraceDownloadRanges();
  // M11 l120 (a2): nothing is hot any more (the bitmaps stay allocated).
  hot_total_.store(0, std::memory_order_relaxed);
  hot_words_ = 0;
  hot_emul_deferred_.clear();

  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, false);
  assert_true(global_watches_.empty());
  // No watches now, so no references to the pools accessible by guest threads -
  // safe not to enter the global critical region.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  for (WatchNode* pool : watch_node_pools_) {
    delete[] pool;
  }
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  for (WatchRange* pool : watch_range_pools_) {
    delete[] pool;
  }
  watch_range_pools_.clear();

  if (memory_invalidation_callback_handle_ != nullptr) {
    memory_.UnregisterPhysicalMemoryInvalidationCallback(memory_invalidation_callback_handle_);
    memory_invalidation_callback_handle_ = nullptr;
  }

  if (host_gpu_memory_sparse_used_bytes_) {
    host_gpu_memory_sparse_used_bytes_ = 0;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_used_mb", 0);
  }
  if (host_gpu_memory_sparse_allocations_) {
    host_gpu_memory_sparse_allocations_ = 0;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_allocations", 0);
  }
  host_gpu_memory_sparse_allocated_.clear();
  host_gpu_memory_sparse_allocated_.shrink_to_fit();
  host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;

  active_valid_flags_.store(nullptr, std::memory_order_relaxed);
  staging_valid_flags_.store(nullptr, std::memory_order_relaxed);
  valid_buffer_a_.clear();
  valid_buffer_a_.shrink_to_fit();
  valid_buffer_b_.clear();
  valid_buffer_b_.shrink_to_fit();
  system_page_flags_valid_and_gpu_written_.clear();
  system_page_flags_valid_and_gpu_written_.shrink_to_fit();
  num_system_page_flags_ = 0;
  gpu_written_data_dirty_.store(false, std::memory_order_relaxed);
  dirty_blocks_.store(0, std::memory_order_relaxed);
}

void SharedMemory::InvalidateAllPages() {
  auto global_lock = global_critical_region_.Acquire();
  // M11 l120 (a2): the command processor drops every hot page at its next
  // request or frame end.
  hot_reset_requested_.store(true, std::memory_order_relaxed);

  uint64_t* active = active_valid_flags_.load(std::memory_order_relaxed);
  uint64_t* staging = staging_valid_flags_.load(std::memory_order_relaxed);
  if (active && num_system_page_flags_) {
    std::memset(active, 0, num_system_page_flags_ * sizeof(uint64_t));
  }
  if (staging && num_system_page_flags_) {
    std::memset(staging, 0, num_system_page_flags_ * sizeof(uint64_t));
  }
  if (!system_page_flags_valid_and_gpu_written_.empty()) {
    std::memset(system_page_flags_valid_and_gpu_written_.data(), 0,
                num_system_page_flags_ * sizeof(uint64_t));
  }

  // Force a refresh on the next frame-end sync.
  dirty_blocks_.store(UINT32_MAX, std::memory_order_relaxed);
  gpu_written_data_dirty_.store(true, std::memory_order_relaxed);
  if (census_enabled_.load(std::memory_order_relaxed)) {
    ClearCensusShadowsLocked();
  }
}

void SharedMemory::SetSystemPageBlocksValidWithGpuDataWritten() {
  if (!gpu_written_data_dirty_.load(std::memory_order_relaxed)) {
    return;
  }

  uint64_t* staging = staging_valid_flags_.load(std::memory_order_acquire);
  if (!staging || !num_system_page_flags_) {
    gpu_written_data_dirty_.store(false, std::memory_order_relaxed);
    dirty_blocks_.store(0, std::memory_order_relaxed);
    return;
  }

  uint32_t dirty_mask = dirty_blocks_.exchange(0, std::memory_order_relaxed);
  uint32_t dirty_count = rex::bit_count(dirty_mask);
  if (dirty_count == 0 || dirty_count > 16) {
    std::memcpy(staging, system_page_flags_valid_and_gpu_written_.data(),
                num_system_page_flags_ * sizeof(uint64_t));
  } else {
    while (dirty_mask) {
      uint32_t block_index;
      rex::bit_scan_forward(dirty_mask, &block_index);
      dirty_mask &= ~(uint32_t(1) << block_index);
      uint32_t entry_offset = block_index * 64;
      if (entry_offset >= num_system_page_flags_) {
        continue;
      }
      uint32_t entry_count = std::min(uint32_t(64), num_system_page_flags_ - entry_offset);
      std::memcpy(staging + entry_offset,
                  system_page_flags_valid_and_gpu_written_.data() + entry_offset,
                  entry_count * sizeof(uint64_t));
    }
  }

  uint64_t* old_active = active_valid_flags_.exchange(staging, std::memory_order_acq_rel);
  staging_valid_flags_.store(old_active, std::memory_order_release);
  gpu_written_data_dirty_.store(false, std::memory_order_relaxed);
  // Valid is now GPU-written only: no CPU upload stays in the step 2 shadow.
  // The shadow is kept only while the census is on (switching the census on
  // clears it), so without the census nothing is locked or cleared here.
  if (census_enabled_.load(std::memory_order_relaxed)) {
    auto global_lock = global_critical_region_.Acquire();
    ClearCensusShadowsLocked();
  }
}

void SharedMemory::ClearCache() {
  // M11 l120 (a2): the command processor drops every hot page at its next
  // request or frame end.
  hot_reset_requested_.store(true, std::memory_order_relaxed);
  // Keeping GPU-written data, so "invalidated by GPU".
  FireWatches(0, (kBufferSize - 1) >> page_size_log2_, true);
  // No watches now, so no references to the pools accessible by guest threads -
  // safe not to enter the global critical region.
  watch_node_first_free_ = nullptr;
  watch_node_current_pool_allocated_ = 0;
  for (WatchNode* pool : watch_node_pools_) {
    delete[] pool;
  }
  watch_node_pools_.clear();
  watch_range_first_free_ = nullptr;
  watch_range_current_pool_allocated_ = 0;
  for (WatchRange* pool : watch_range_pools_) {
    delete[] pool;
  }
  watch_range_pools_.clear();
  SetSystemPageBlocksValidWithGpuDataWritten();
}

SharedMemory::GlobalWatchHandle SharedMemory::RegisterGlobalWatch(GlobalWatchCallback callback,
                                                                  void* callback_context) {
  GlobalWatch* watch = new GlobalWatch;
  watch->callback = callback;
  watch->callback_context = callback_context;

  auto global_lock = global_critical_region_.Acquire();
  global_watches_.push_back(watch);

  return reinterpret_cast<GlobalWatchHandle>(watch);
}

void SharedMemory::UnregisterGlobalWatch(GlobalWatchHandle handle) {
  auto watch = reinterpret_cast<GlobalWatch*>(handle);

  {
    auto global_lock = global_critical_region_.Acquire();
    auto it = std::find(global_watches_.begin(), global_watches_.end(), watch);
    assert_false(it == global_watches_.end());
    if (it != global_watches_.end()) {
      global_watches_.erase(it);
    }
  }

  delete watch;
}

SharedMemory::WatchHandle SharedMemory::WatchMemoryRange(uint32_t start, uint32_t length,
                                                         WatchCallback callback,
                                                         void* callback_context,
                                                         void* callback_data,
                                                         uint64_t callback_argument) {
  if (length == 0 || start >= kBufferSize) {
    return nullptr;
  }
  length = std::min(length, kBufferSize - start);
  uint32_t watch_page_first = start >> page_size_log2_;
  uint32_t watch_page_last = (start + length - 1) >> page_size_log2_;
  uint32_t bucket_first = watch_page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  uint32_t bucket_last = watch_page_last << page_size_log2_ >> kWatchBucketSizeLog2;

  auto global_lock = global_critical_region_.Acquire();

  // Allocate the range.
  WatchRange* range = watch_range_first_free_;
  if (range != nullptr) {
    watch_range_first_free_ = range->next_free;
  } else {
    if (watch_range_pools_.empty() || watch_range_current_pool_allocated_ >= kWatchRangePoolSize) {
      watch_range_pools_.push_back(new WatchRange[kWatchRangePoolSize]);
      watch_range_current_pool_allocated_ = 0;
    }
    range = &(watch_range_pools_.back()[watch_range_current_pool_allocated_++]);
  }
  range->callback = callback;
  range->callback_context = callback_context;
  range->callback_data = callback_data;
  range->callback_argument = callback_argument;
  range->page_first = watch_page_first;
  range->page_last = watch_page_last;

  // Allocate and link the nodes.
  WatchNode* node_previous = nullptr;
  for (uint32_t i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_node_first_free_;
    if (node != nullptr) {
      watch_node_first_free_ = node->next_free;
    } else {
      if (watch_node_pools_.empty() || watch_node_current_pool_allocated_ >= kWatchNodePoolSize) {
        watch_node_pools_.push_back(new WatchNode[kWatchNodePoolSize]);
        watch_node_current_pool_allocated_ = 0;
      }
      node = &(watch_node_pools_.back()[watch_node_current_pool_allocated_++]);
    }
    node->range = range;
    node->range_node_next = nullptr;
    if (node_previous != nullptr) {
      node_previous->range_node_next = node;
    } else {
      range->node_first = node;
    }
    node_previous = node;
    node->bucket_node_previous = nullptr;
    node->bucket_node_next = watch_buckets_[i];
    if (watch_buckets_[i] != nullptr) {
      watch_buckets_[i]->bucket_node_previous = node;
    }
    watch_buckets_[i] = node;
  }

  // M11 l120 (a2): a watched page must fault again so that the watch fires:
  // it leaves the hot set (entries also refuse pages with a watch).
  if (hot_total_.load(std::memory_order_relaxed)) {
    if (census_thread_id_.load(std::memory_order_relaxed) ==
        rex::thread::current_thread_system_id()) {
      HotExitRange(start, length, shm_hot::ExitReason::kWatch);
    } else {
      HotMarkStaleInRange(watch_page_first, watch_page_last);
    }
  }
  return reinterpret_cast<WatchHandle>(range);
}

void SharedMemory::UnwatchMemoryRange(WatchHandle handle) {
  auto global_lock = global_critical_region_.Acquire();
  UnlinkWatchRange(reinterpret_cast<WatchRange*>(handle));
}

uint32_t SharedMemory::FireWatches(uint32_t page_first, uint32_t page_last,
                                   bool invalidated_by_gpu) {
  uint32_t address_first = page_first << page_size_log2_;
  uint32_t address_last = (page_last << page_size_log2_) + ((1 << page_size_log2_) - 1);
  uint32_t bucket_first = address_first >> kWatchBucketSizeLog2;
  uint32_t bucket_last = address_last >> kWatchBucketSizeLog2;

  auto global_lock = global_critical_region_.Acquire();

  // Fire global watches.
  for (const auto global_watch : global_watches_) {
    global_watch->callback(global_lock, global_watch->callback_context, address_first, address_last,
                           invalidated_by_gpu);
  }

  // Fire per-range watches.
  uint32_t fired = 0;
  for (uint32_t i = bucket_first; i <= bucket_last; ++i) {
    WatchNode* node = watch_buckets_[i];
    while (node != nullptr) {
      WatchRange* range = node->range;
      // Store the next node now since when the callback is triggered, the links
      // will be broken.
      node = node->bucket_node_next;
      if (page_first <= range->page_last && page_last >= range->page_first) {
        range->callback(global_lock, range->callback_context, range->callback_data,
                        range->callback_argument, invalidated_by_gpu);
        UnlinkWatchRange(range);
        ++fired;
      }
    }
  }
  return fired;
}

void SharedMemory::RangeWrittenByGpu(uint32_t start, uint32_t length) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  uint32_t end = start + length - 1;
  uint32_t page_first = start >> page_size_log2_;
  uint32_t page_last = end >> page_size_log2_;

  // M11 l120 (a2): GPU data makes a shadow stale: the pages leave the hot set
  // before the GPU-written range becomes valid (MakeRangeValid below).
  if (hot_total_.load(std::memory_order_relaxed)) {
    if (census_thread_id_.load(std::memory_order_relaxed) ==
        rex::thread::current_thread_system_id()) {
      HotExitRange(start, length, shm_hot::ExitReason::kGpu);
    } else {
      HotMarkStaleInRange(page_first, page_last);
    }
  }
  // Trigger modification callbacks so, for instance, resolved data is loaded to
  // the texture.
  FireWatches(page_first, page_last, true);

  // M11 l119 (MCLA_SHM census, command processor thread): GPU-written in this
  // submission, and the host copy no longer holds the pages' last upload.
  if (shm_census_on_.load(std::memory_order_relaxed) &&
      census_thread_id_.load(std::memory_order_relaxed) ==
          rex::thread::current_thread_system_id()) {
    ShmStampPages(shm_gpu_, start, length, shm::SubmissionStamp(ShmCensusSubmission()));
    if (shm_page_hash_.size() == (kBufferSize >> page_size_log2_)) {
      std::fill(shm_page_hash_.begin() + page_first, shm_page_hash_.begin() + page_last + 1,
                uint64_t(0));
    }
  }

  // Mark the range as valid (so pages are not reuploaded until modified by the
  // CPU) and watch it so the CPU can reuse it and this will be caught.
  MakeRangeValid(start, length, true);
}

bool SharedMemory::AllocateSparseHostGpuMemoryRange(uint32_t offset_allocations,
                                                    uint32_t length_allocations) {
  assert_always(
      "Sparse host GPU memory allocation has been initialized, but the "
      "implementation doesn't provide AllocateSparseHostGpuMemoryRange");
  return false;
}

void SharedMemory::MakeRangeValid(uint32_t start, uint32_t length, bool written_by_gpu) {
  if (length == 0 || start >= kBufferSize) {
    return;
  }
  length = std::min(length, kBufferSize - start);
  uint32_t last = start + length - 1;
  uint32_t valid_page_first = start >> page_size_log2_;
  uint32_t valid_page_last = last >> page_size_log2_;
  uint32_t valid_block_first = valid_page_first >> 6;
  uint32_t valid_block_last = valid_page_last >> 6;
  // M10 watch census: attribution of this range's arm calls, and the step 2
  // shadow (whether upload-ahead would already have uploaded this range).
  const bool census = CensusCounting();
  bool shadow_covered[2] = {false, false};
  // M11 l119 (MCLA_SHM census): arm calls of hot blocks.
  const bool shm_census =
      shm_census_on_.load(std::memory_order_relaxed) &&
      census_thread_id_.load(std::memory_order_relaxed) == rex::thread::current_thread_system_id();
  bool shm_hot = false;

  {
    auto global_lock = global_critical_region_.Acquire();
    uint64_t* valid_flags = active_valid_flags_.load(std::memory_order_relaxed);
    // M11 l120 (a2, on): another path made hot pages valid (an upload off the
    // command processor, GPU data): their shadows may no longer equal the host
    // buffer; the command processor drops them at the next touch.
    if (hot_total_.load(std::memory_order_relaxed) &&
        hot_mode_shared_.load(std::memory_order_relaxed) == uint8_t(shm_hot::Mode::kOn)) {
      HotMarkStaleInRange(valid_page_first, valid_page_last);
    }
    if (census && !written_by_gpu &&
        !wc::SanitizeUploadAheadPages(REXCVAR_GET(shared_memory_upload_ahead_pages))) {
      ShadowUploadAheadLocked(valid_page_first, valid_page_last, valid_flags, shadow_covered);
    }

    for (uint32_t i = valid_block_first; i <= valid_block_last; ++i) {
      uint64_t valid_bits = UINT64_MAX;
      if (i == valid_block_first) {
        valid_bits &= ~((uint64_t(1) << (valid_page_first & 63)) - 1);
      }
      if (i == valid_block_last && (valid_page_last & 63) != 63) {
        valid_bits &= (uint64_t(1) << ((valid_page_last & 63) + 1)) - 1;
      }
      if (valid_flags) {
        valid_flags[i] |= valid_bits;
      }
      uint64_t old_gpu_written = system_page_flags_valid_and_gpu_written_[i];
      uint64_t new_gpu_written =
          written_by_gpu ? (old_gpu_written | valid_bits) : (old_gpu_written & ~valid_bits);
      if (new_gpu_written != old_gpu_written) {
        system_page_flags_valid_and_gpu_written_[i] = new_gpu_written;
        gpu_written_data_dirty_.store(true, std::memory_order_relaxed);
        dirty_blocks_.fetch_or(uint32_t(1) << (i >> 6), std::memory_order_relaxed);
      }
    }
    CountValidPagesLocked(memory(), valid_page_first, valid_page_last, written_by_gpu,
                          kBufferSize >> page_size_log2_, page_size_log2_);
    if (shm_census) {
      shm_hot = ShmHotBlock(valid_block_first);
    }
  }

  memory::WatchArmResult arm;
  if (memory_invalidation_callback_handle_) {
    memory().EnablePhysicalMemoryAccessCallbacks(
        valid_page_first << page_size_log2_,
        (valid_page_last - valid_page_first + 1) << page_size_log2_, true, false,
        (census || shm_hot) ? &arm : nullptr);
  }
  if (shm_hot) {
    shm_.hot_arms += arm.calls;
  }
  if (census) {
    const uint32_t source =
        uint32_t(written_by_gpu ? RequestSource::kGpuWritten
                                : request_source_.load(std::memory_order_relaxed));
    ++census_.valid_calls[source];
    census_.arm_calls[source] += arm.calls;
    census_.arm_ticks[source] += arm.ticks;
    census_.class_arm_calls[CensusBlockClass(valid_page_first)] += arm.calls;
    for (uint32_t c = 0; c < 2; ++c) {
      if (shadow_covered[c]) {
        census_.shadow_saved_arms[c] += arm.calls;
      }
    }
  }
}

uint32_t SharedMemory::CensusBlockClass(uint32_t page) const {
  const uint32_t block = page >> 6;
  return block < census_.history.size() ? wc::HotnessClass(census_.history[block])
                                        : wc::kHotnessClassCount - 1;
}

void SharedMemory::ClearCensusShadowsLocked() {
  for (auto& shadow : census_.shadow) {
    std::fill(shadow.begin(), shadow.end(), uint64_t(0));
  }
}

void SharedMemory::ShadowUploadAheadLocked(uint32_t page_first, uint32_t page_last,
                                           const uint64_t* valid_flags, bool covered[2]) {
  if (census_.shadow[0].size() != num_system_page_flags_ || page_size_log2_ != 12) {
    return;
  }
  const uint32_t page_count = page_last - page_first + 1;
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;
  // Not yet marked valid: the shadow extension sees the same valid and
  // GPU-written state the real one would (without the writable-page check).
  const uint64_t blocked_first = (valid_flags ? valid_flags[block_first] : 0) |
                                 system_page_flags_valid_and_gpu_written_[block_first];
  const uint64_t blocked_last = (valid_flags ? valid_flags[block_last] : 0) |
                                system_page_flags_valid_and_gpu_written_[block_last];
  static constexpr uint32_t kCaps[2] = {16, 64};
  for (uint32_t c = 0; c < 2; ++c) {
    uint64_t* bits = census_.shadow[c].data();
    if (wc::AllPagesSet(bits, page_first, page_last)) {
      covered[c] = true;
      ++census_.shadow_saved_uploads[c];
      census_.shadow_saved_pages[c] += page_count;
      continue;
    }
    const wc::PageRun run = wc::ExtendUploadRun(page_first, page_last, blocked_first, blocked_last,
                                                0, (kBufferSize >> page_size_log2_) - 1, kCaps[c]);
    wc::SetPages(bits, run.first, run.last);
    census_.shadow_ext_pages[c] += run.count() - page_count;
  }
}

void SharedMemory::ExtendUploadRangesLocked(uint32_t ahead_pages, const uint64_t* valid_flags) {
  // Blocks are 64 system pages; the canonical physical heap has 4 KiB pages.
  if (page_size_log2_ != 12 || upload_ranges_.empty()) {
    return;
  }
  const uint32_t total_pages = kBufferSize >> page_size_log2_;
  const size_t count = upload_ranges_.size();
  for (size_t i = 0; i < count; ++i) {
    std::pair<uint32_t, uint32_t>& range = upload_ranges_[i];
    if (range.second >= ahead_pages) {
      continue;
    }
    const uint32_t page_first = range.first;
    const uint32_t page_last = range.first + range.second - 1;
    const uint32_t min_page =
        i ? upload_ranges_[i - 1].first + upload_ranges_[i - 1].second : uint32_t(0);
    const uint32_t max_page = i + 1 < count ? upload_ranges_[i + 1].first - 1 : total_pages - 1;
    // A page may be added only when it is invalid, not GPU-written and
    // committed guest-writable in the physical heap (so it is watched by
    // the arm). Its state is read under the heap try-lock; on a miss the run
    // is uploaded exactly as requested.
    uint64_t blocked[2] = {};
    const uint32_t blocks[2] = {page_first >> 6, page_last >> 6};
    bool known = true;
    for (uint32_t b = 0; b < 2 && known; ++b) {
      if (b == 1 && blocks[1] == blocks[0]) {
        blocked[1] = blocked[0];
        break;
      }
      uint64_t writable = 0;
      if (!memory().TryQueryPhysicalWritablePages(blocks[b] << (6 + 12), 64, &writable)) {
        known = false;
        break;
      }
      blocked[b] = (valid_flags ? valid_flags[blocks[b]] : 0) |
                   system_page_flags_valid_and_gpu_written_[blocks[b]] | ~writable;
    }
    if (!known) {
      ++census_.ahead_lock_misses;
      continue;
    }
    const wc::PageRun run = wc::ExtendUploadRun(page_first, page_last, blocked[0], blocked[1],
                                                min_page, max_page, ahead_pages);
    if (run.first != page_first || run.last != page_last) {
      ++census_.ahead_extended_runs;
      census_.ahead_extra_pages += run.count() - range.second;
      range.first = run.first;
      range.second = run.count();
    }
  }
  // Coalesce runs that now touch (they never overlap).
  size_t write = 0;
  for (size_t i = 1; i < count; ++i) {
    std::pair<uint32_t, uint32_t>& previous = upload_ranges_[write];
    if (previous.first + previous.second == upload_ranges_[i].first) {
      previous.second += upload_ranges_[i].second;
    } else {
      upload_ranges_[++write] = upload_ranges_[i];
    }
  }
  upload_ranges_.resize(write + 1);
}

void SharedMemory::UnlinkWatchRange(WatchRange* range) {
  uint32_t bucket = range->page_first << page_size_log2_ >> kWatchBucketSizeLog2;
  WatchNode* node = range->node_first;
  while (node != nullptr) {
    WatchNode* node_next = node->range_node_next;
    if (node->bucket_node_previous != nullptr) {
      node->bucket_node_previous->bucket_node_next = node->bucket_node_next;
    } else {
      watch_buckets_[bucket] = node->bucket_node_next;
    }
    if (node->bucket_node_next != nullptr) {
      node->bucket_node_next->bucket_node_previous = node->bucket_node_previous;
    }
    node->next_free = watch_node_first_free_;
    watch_node_first_free_ = node;
    node = node_next;
    ++bucket;
  }
  range->next_free = watch_range_first_free_;
  watch_range_first_free_ = range;
}

bool SharedMemory::RequestRanges(const std::pair<uint32_t, uint32_t>* ranges, size_t count) {
  if (ranges == nullptr || !count) {
    return true;
  }
  const uint32_t thread_id = rex::thread::current_thread_system_id();
  const bool perf_cp = perf_split_ && perf_split_thread_id_ == thread_id;
  if (perf_cp) {
    ++perf_split_->counters.request_calls;
  }
  const bool census = CensusCounting();
  const uint32_t census_source = uint32_t(request_source_.load(std::memory_order_relaxed));
  // M11 l119 (MCLA_SHM): always-on counters of the command processor thread
  // (plain increments); the census parts only while mcla_shm_census is on.
  const bool shm_cp = census_thread_id_.load(std::memory_order_relaxed) == thread_id;
  const bool shm_census = shm_cp && shm_census_on_.load(std::memory_order_relaxed);
  if (shm_cp) {
    ++shm_.req_calls;
    shm_.req_ranges += count;
    if (census_source < shm::kSourceCount) {
      ++shm_.req_src[census_source];
    }
  } else {
    shm_req_offthread_.fetch_add(1, std::memory_order_relaxed);
  }

  // Some texture or buffer is empty, for example - safe to draw in this case.
  // Called for every draw and texture request: reuse per-thread storage
  // instead of allocating a new vector each time.
  //
  // M11 l119 (M4): a single range (the vertex and index buffer case) needs no
  // vector, sort or merge; shm::NormalizeSingleRequestRange gives the result
  // of the general shm::NormalizeRequestRanges for one range
  // (tests/unit/graphics/shm_census_test.cpp runs both).
  thread_local std::vector<std::pair<uint32_t, uint32_t>> merged_ranges;
  std::pair<uint32_t, uint32_t> single_range;
  const std::pair<uint32_t, uint32_t>* merged = &single_range;
  size_t merged_count = 1;
  const bool single = count == 1 && REXCVAR_GET(shared_memory_single_range_fast);
  shm::RequestPlan plan;
  if (single) {
    plan = shm::NormalizeSingleRequestRange(ranges[0], kBufferSize, &single_range);
  } else {
    plan = shm::NormalizeRequestRanges(ranges, count, kBufferSize, merged_ranges);
    merged = merged_ranges.data();
    merged_count = merged_ranges.size();
  }
  if (plan == shm::RequestPlan::kOutOfRange) {
    return false;
  }
  if (plan == shm::RequestPlan::kEmpty) {
    return true;
  }
  if (shm_cp && single) {
    ++shm_.single;
  }

  SCOPE_profile_cpu_f("gpu");

  uint64_t requested_bytes = 0;
  for (size_t i = 0; i < merged_count; ++i) {
    if (!EnsureHostGpuMemoryAllocated(merged[i].first, merged[i].second)) {
      return false;
    }
    requested_bytes += merged[i].second;
  }
  if (shm_cp) {
    shm_.req_bytes += requested_bytes;
  }
  // M11 l120 (a2): the hot set, command processor thread only. A request from
  // another source than vertex / index data takes its hot pages out first (on:
  // they are then invalid and unarmed, so the normal path below uploads and
  // arms them).
  const bool hot_track = shm_cp && hot_options_.mode != shm_hot::Mode::kOff;
  bool hot_touch = false;
  // M11 l121: the emulated faults of pages that left with a difference are
  // made here (a vertex / index request is outside any texture-cache or
  // watch-registration context) or at the frame end.
  if (shm_cp && !hot_emul_deferred_.empty() &&
      (census_source == uint32_t(RequestSource::kVertex) ||
       census_source == uint32_t(RequestSource::kIndex))) {
    HotDrainDeferred();
  }
  if (hot_track && hot_total_.load(std::memory_order_relaxed)) {
    if (hot_reset_requested_.exchange(false, std::memory_order_relaxed)) {
      HotExitAll(shm_hot::ExitReason::kStale);
    }
    const bool vbib = census_source == uint32_t(RequestSource::kVertex) ||
                      census_source == uint32_t(RequestSource::kIndex);
    const shm_hot::ExitReason exit_reason = (census_source == uint32_t(RequestSource::kResolve) ||
                                             census_source == uint32_t(RequestSource::kMemexport))
                                                ? shm_hot::ExitReason::kGpu
                                                : shm_hot::ExitReason::kSource;
    for (size_t i = 0; i < merged_count; ++i) {
      if (!vbib) {
        HotExitRange(merged[i].first, merged[i].second, exit_reason);
      } else if (!hot_touch && HotAnyInRange(merged[i].first, merged[i].second)) {
        hot_touch = true;
      }
    }
  }
  // Census: the request's hotness is that of its first page's 256 KiB block
  // (as the M10 census classes), and its stamp marks every requested page as
  // referenced in this submission after the upload was classified.
  bool shm_hot = false;
  uint32_t shm_stamp = 0;
  if (shm_census) {
    shm_hot = ShmHotBlock((merged[0].first >> page_size_log2_) >> 6);
    shm_stamp = shm::SubmissionStamp(ShmCensusSubmission());
    if (shm_hot) {
      ++shm_.hot_req;
      shm_.hot_req_bytes += requested_bytes;
    }
  }
  const auto shm_stamp_request = [&]() {
    if (shm_census) {
      for (size_t i = 0; i < merged_count; ++i) {
        ShmStampPages(shm_touch_, merged[i].first, merged[i].second, shm_stamp);
      }
    }
  };

  uint64_t* valid_flags = active_valid_flags_.load(std::memory_order_acquire);
  if (valid_flags) {
    bool all_valid = true;
    for (size_t i = 0; i < merged_count; ++i) {
      // M11 l118: the scan is shared with IsRangeValidLockFree.
      if (!IsPageRangeValidInBitmap(valid_flags, page_size_log2_, merged[i].first,
                                    merged[i].second)) {
        all_valid = false;
        break;
      }
    }
    if (all_valid) {
      if (census) {
        ++census_.requests[census_source];
        ++census_.fast[census_source];
        ++census_.class_fast[CensusBlockClass(merged[0].first >> page_size_log2_)];
      }
      if (shm_cp) {
        ++shm_.fast;
        shm_.hot_fast += shm_hot ? 1 : 0;
      }
      shm_stamp_request();
      COUNT_profile_set("gpu/shared_memory/request_ranges_count", uint32_t(count));
      COUNT_profile_set("gpu/shared_memory/request_ranges_merged_count", uint32_t(merged_count));
      COUNT_profile_set("gpu/shared_memory/request_ranges_upload_count", 0);
      // M11 l120 (a2, verify): the compares of the hot pages of a valid range.
      if (hot_touch && hot_options_.mode == shm_hot::Mode::kVerify) {
        upload_ranges_.clear();  // nothing uploaded by this request
        HotVerifyAfterRequest(merged, merged_count, census_source);
      }
      return true;
    }
  }

  // M11 l119: one locked request in four is timed while the perf split is on
  // (the sampled upload split of MCLA_SHM).
  const bool timed = perf_cp && (shm_upload_sample_++ & 3) == 0;
  const uint64_t build_begin = timed ? rex::perf::ReadTsc() : 0;
  if (shm_cp) {
    ++shm_.locked;
  }
  upload_ranges_.clear();
  {
    auto global_lock = global_critical_region_.Acquire();
    valid_flags = active_valid_flags_.load(std::memory_order_relaxed);
    for (size_t i = 0; i < merged_count; ++i) {
      // M11 l119: the run building, moved to shm::AppendInvalidPageRuns.
      shm::AppendInvalidPageRuns(valid_flags, page_size_log2_, merged[i], upload_ranges_);
    }
    // M10 step 2: upload-ahead inside the 256 KiB block.
    if (const uint32_t ahead_pages =
            wc::SanitizeUploadAheadPages(REXCVAR_GET(shared_memory_upload_ahead_pages))) {
      ExtendUploadRangesLocked(ahead_pages, valid_flags);
    }
  }
  const uint64_t build_ticks = timed ? rex::perf::ReadTsc() - build_begin : 0;
  // M11 l120 (a2, on): the hot pages of the runs are compared and, when
  // changed, copied from their shadows; upload_ranges_ keeps the cold pages.
  hot_copy_pages_.clear();
  hot_copy_sources_.clear();
  if (hot_touch && hot_options_.mode == shm_hot::Mode::kOn) {
    HotSplitAndCompare(merged, merged_count, census_source);
  }
  if (hot_track) {
    HotNoteColdUploads(census_source);
  }
  if (census) {
    ++census_.requests[census_source];
    ++census_.class_requests[CensusBlockClass(merged[0].first >> page_size_log2_)];
    for (const auto& upload_range : upload_ranges_) {
      const uint32_t upload_class = CensusBlockClass(upload_range.first);
      ++census_.uploads[census_source];
      census_.upload_pages[census_source] += upload_range.second;
      ++census_.class_uploads[upload_class];
      census_.class_upload_pages[upload_class] += upload_range.second;
    }
  }

  COUNT_profile_set("gpu/shared_memory/request_ranges_count", uint32_t(count));
  COUNT_profile_set("gpu/shared_memory/request_ranges_merged_count", uint32_t(merged_count));
  COUNT_profile_set("gpu/shared_memory/request_ranges_upload_count",
                    uint32_t(upload_ranges_.size()));

  if (upload_ranges_.empty() && hot_copy_pages_.empty()) {
    shm_stamp_request();
    if (hot_touch && hot_options_.mode == shm_hot::Mode::kVerify) {
      HotVerifyAfterRequest(merged, merged_count, census_source);
    }
    return true;
  }

  uint64_t pages = 0;
  for (const auto& upload_range : upload_ranges_) {
    pages += upload_range.second;
  }
  if (shm_cp && !upload_ranges_.empty()) {
    ++shm_.up_calls;
    shm_.up_runs += upload_ranges_.size();
    shm_.up_pages += pages;
  }
  if (shm_census) {
    if (shm_touch_.size() == (kBufferSize >> page_size_log2_)) {
      for (const auto& upload_range : upload_ranges_) {
        switch (shm::ClassifyUploadRun(shm_touch_.data(), shm_gpu_.data(), upload_range.first,
                                       upload_range.second, shm_stamp)) {
          case shm::UploadTouch::kFirst:
            ++shm_.up_first_sub;
            break;
          case shm::UploadTouch::kRetouch:
            ++shm_.up_retouch_sub;
            break;
          case shm::UploadTouch::kGpu:
            ++shm_.up_gpu_sub;
            break;
        }
      }
    }
    if (shm_hot) {
      shm_.hot_up += upload_ranges_.size();
      shm_.hot_up_pages += pages;
    }
    shm_stamp_request();
  }
  if (timed) {
    ++shm_.up_timed;
    shm_.build_ticks += build_ticks;
  }
  shm_upload_timed_ = timed;
  shm_hashing_ = shm_census;
  bool uploaded;
  // M11 l120 (a2, on): the cold runs as before, then the shadow copies.
  const auto upload_all = [&]() {
    bool ok = upload_ranges_.empty() || UploadRanges(upload_ranges_);
    if (ok && !hot_copy_pages_.empty()) {
      ok = UploadShadowPages(hot_copy_pages_, hot_copy_sources_);
    }
    return ok;
  };
  if (perf_cp) {
    perf_split_->counters.upload_bytes += (pages + hot_copy_pages_.size()) << page_size_log2_;
    rex::perf::ScopedPerfRegion region(perf_split_, rex::perf::PerfRegion::kUpload);
    uploaded = upload_all();
  } else {
    uploaded = upload_all();
  }
  shm_upload_timed_ = false;
  shm_hashing_ = false;
  // M11 l120 (a2, verify): the compares after the old path decided.
  if (hot_touch && hot_options_.mode == shm_hot::Mode::kVerify) {
    HotVerifyAfterRequest(merged, merged_count, census_source);
  }
  return uploaded;
}

void SharedMemory::ShmStampPages(std::vector<uint32_t>& stamps, uint32_t start, uint32_t length,
                                 uint32_t stamp) {
  if (!length || stamps.size() != (kBufferSize >> page_size_log2_)) {
    return;
  }
  const uint32_t page_first = start >> page_size_log2_;
  const uint32_t page_last = std::min(uint32_t((uint64_t(start) + length - 1) >> page_size_log2_),
                                      uint32_t(stamps.size() - 1));
  std::fill(stamps.begin() + page_first, stamps.begin() + page_last + 1, stamp);
}

void SharedMemory::ShmHashUploadedPages(uint32_t page_first, uint32_t page_count,
                                        const uint8_t* source) {
  if (!shm_hashing_ || !source || shm_page_hash_.size() != (kBufferSize >> page_size_log2_)) {
    return;
  }
  const size_t page_size = size_t(1) << page_size_log2_;
  for (uint32_t i = 0; i < page_count; ++i) {
    const uint32_t page = page_first + i;
    if (page >= shm_page_hash_.size() || !shm::IsHashSampledPage(page)) {
      continue;
    }
    uint64_t hash = XXH3_64bits(source + size_t(i) * page_size, page_size);
    hash = hash ? hash : 1;
    const uint64_t previous = shm_page_hash_[page];
    ++shm_.hash_pages;
    if (!previous) {
      ++shm_.hash_new;
    } else if (previous == hash) {
      ++shm_.hash_same;
    }
    shm_page_hash_[page] = hash;
  }
}

void SharedMemory::ShmCensusFrameEnd() {
  const bool enabled = REXCVAR_GET(mcla_shm_census);
  const uint32_t block_count = num_system_page_flags_;
  if (enabled != shm_census_on_.load(std::memory_order_relaxed)) {
    const size_t pages = size_t(kBufferSize >> page_size_log2_);
    if (enabled && block_count) {
      // Clean state: nothing was tracked while off.
      shm_touch_.assign(pages, 0);
      shm_gpu_.assign(pages, 0);
      shm_page_hash_.assign(pages, 0);
    }
    auto global_lock = global_critical_region_.Acquire();
    if (enabled && block_count) {
      if (!shm_history_ || shm_history_blocks_ != block_count) {
        shm_history_blocks_ = 0;
        shm_history_.reset(new std::atomic<uint8_t>[block_count]);
        shm_history_blocks_ = block_count;
      }
      for (uint32_t block = 0; block < block_count; ++block) {
        shm_history_[block].store(0, std::memory_order_relaxed);
      }
      shm_faulted_.assign((block_count + 63) / 64, 0);
    }
    shm_census_on_.store(enabled && block_count != 0, std::memory_order_relaxed);
  }
  if (!shm_census_on_.load(std::memory_order_relaxed)) {
    return;
  }
  // 2048 blocks: the advance is a few microseconds, done under the lock so the
  // fault path always reads a consistent history.
  uint64_t hot = 0;
  {
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t block = 0; block < shm_history_blocks_; ++block) {
      const uint8_t history =
          wc::AdvanceHistory(shm_history_[block].load(std::memory_order_relaxed),
                             ((shm_faulted_[block >> 6] >> (block & 63)) & 1) != 0);
      shm_history_[block].store(history, std::memory_order_relaxed);
      hot += shm::IsHotHistory(history) ? 1 : 0;
    }
    std::fill(shm_faulted_.begin(), shm_faulted_.end(), uint64_t(0));
  }
  ++shm_.census_frames;
  shm_.hot_block_frames += hot;
}

shm::Counters SharedMemory::ShmSnapshot() const {
  shm::Counters c = shm_;
  c.req_offthread = shm_req_offthread_.load(std::memory_order_relaxed);
  c.inval_calls = shm_inval_calls_.load(std::memory_order_relaxed);
  c.inval_req_pages = shm_inval_req_pages_.load(std::memory_order_relaxed);
  c.inval_pages = shm_inval_pages_.load(std::memory_order_relaxed);
  c.inval_exact_calls = shm_inval_exact_calls_.load(std::memory_order_relaxed);
  c.inval_exact_pages = shm_inval_exact_pages_.load(std::memory_order_relaxed);
  c.hot_faults = shm_hot_faults_.load(std::memory_order_relaxed);
  const runtime::MemoryAccessDiagnosticSnapshot m = memory().GetAccessDiagnosticSnapshot();
  c.arm_calls = m.watch_arm_calls;
  c.arm_pages = m.watch_arm_pages;
  c.arm_ticks = m.watch_arm_ticks;
  c.disarm_calls = m.watch_disarm_calls;
  c.disarm_pages = m.watch_disarm_pages;
  c.disarm_ticks = m.watch_disarm_ticks;
  c.protect_failures = m.watch_protect_failures;
  c.faults = m.non_mmio_write_fault_count;
  for (uint32_t t = 0; t < shm::kThreadClassCount; ++t) {
    c.fault_class[t] = m.write_fault_class_count[t];
    c.fault_class_ticks[t] = m.write_fault_class_ticks[t];
  }
  c.unwatched_calls = m.unwatched_invalidation_calls;
  c.unwatched_pages = m.unwatched_invalidation_pages;
  return c;
}

bool SharedMemory::RequestRange(uint32_t start, uint32_t length) {
  std::pair<uint32_t, uint32_t> range(start, length);
  return RequestRanges(&range, 1);
}

bool SharedMemory::IsRangeValidLockFree(uint32_t start, uint32_t length) const {
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }
  const uint64_t* valid_flags = active_valid_flags_.load(std::memory_order_acquire);
  if (!valid_flags) {
    return false;
  }
  return IsPageRangeValidInBitmap(valid_flags, page_size_log2_, start, length);
}

void SharedMemory::WidenInvalidationLocked(uint32_t& page_first, uint32_t& page_last) const {
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;
  const uint32_t widen_pages = InvalidateWidenPages();
  const uint32_t requested_page_first = page_first;
  const uint32_t requested_page_last = page_last;
  // Check if a somewhat wider range (up to 256 KB with 4 KB pages) can be
  // invalidated - if no GPU-written data nearby that was not intended to be
  // invalidated since it's not in sync with CPU memory and can't be
  // reuploaded. It's a lot cheaper to upload some excess data than to catch
  // access violations - with 4 KB callbacks, 58410824 (being a
  // software-rendered game) runs at 4 FPS on Intel Core i7-3770, with 64 KB,
  // the CPU game code takes 3 ms to run per frame, but with 256 KB, it's
  // 0.7 ms.
  if (page_first & 63) {
    uint64_t gpu_written_start = system_page_flags_valid_and_gpu_written_[block_first];
    gpu_written_start &= (uint64_t(1) << (page_first & 63)) - 1;
    page_first = (page_first & ~uint32_t(63)) + (64 - rex::lzcnt(gpu_written_start));
  }
  if ((page_last & 63) != 63) {
    uint64_t gpu_written_end = system_page_flags_valid_and_gpu_written_[block_last];
    gpu_written_end &= ~((uint64_t(1) << ((page_last & 63) + 1)) - 1);
    page_last =
        (page_last & ~uint32_t(63)) + (std::max(rex::tzcnt(gpu_written_end), uint8_t(1)) - 1);
  }
  if (widen_pages < 64) {
    page_first = std::max(page_first, requested_page_first & ~(widen_pages - 1));
    page_last = std::min(page_last, requested_page_last | (widen_pages - 1));
  }
}

void SharedMemory::InvalidatePageRangeLocked(uint32_t page_first, uint32_t page_last) {
  const uint32_t block_first = page_first >> 6;
  const uint32_t block_last = page_last >> 6;
  uint32_t dirty_blocks_mask = 0;
  uint64_t* valid_flags = active_valid_flags_.load(std::memory_order_relaxed);
  for (uint32_t i = block_first; i <= block_last; ++i) {
    uint64_t invalidate_bits = UINT64_MAX;
    if (i == block_first) {
      invalidate_bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
    }
    if (i == block_last && (page_last & 63) != 63) {
      invalidate_bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
    }
    if (valid_flags) {
      valid_flags[i] &= ~invalidate_bits;
    }
    system_page_flags_valid_and_gpu_written_[i] &= ~invalidate_bits;
    dirty_blocks_mask |= uint32_t(1) << (i >> 6);
  }
  gpu_written_data_dirty_.store(true, std::memory_order_relaxed);
  dirty_blocks_.fetch_or(dirty_blocks_mask, std::memory_order_relaxed);

  // Step 2 shadow: only while the census is on (switching it on clears it).
  if (census_enabled_.load(std::memory_order_relaxed) &&
      census_.shadow[0].size() == num_system_page_flags_) {
    for (auto& shadow : census_.shadow) {
      wc::ClearPages(shadow.data(), page_first, page_last);
    }
  }
}

std::pair<uint32_t, uint32_t> SharedMemory::MemoryInvalidationCallbackThunk(
    void* context_ptr, uint32_t physical_address_start, uint32_t length, bool exact_range) {
  return reinterpret_cast<SharedMemory*>(context_ptr)
      ->MemoryInvalidationCallback(physical_address_start, length, exact_range);
}

std::pair<uint32_t, uint32_t> SharedMemory::MemoryInvalidationCallback(
    uint32_t physical_address_start, uint32_t length, bool exact_range) {
  if (length == 0 || physical_address_start >= kBufferSize) {
    return std::make_pair(uint32_t(0), UINT32_MAX);
  }
  length = std::min(length, kBufferSize - physical_address_start);
  uint32_t physical_address_last = physical_address_start + (length - 1);

  uint32_t page_first = physical_address_start >> page_size_log2_;
  uint32_t page_last = physical_address_last >> page_size_log2_;

  auto global_lock = global_critical_region_.Acquire();

  // M11 l119 (MCLA_SHM): always-on counters of the invalidations; with the
  // census, the CPU write faults per block for the hot history.
  const uint32_t shm_requested_pages = page_last - page_first + 1;
  if (!exact_range && shm_census_on_.load(std::memory_order_relaxed) &&
      (page_first >> 6) < shm_history_blocks_) {
    shm_hot_faults_.fetch_add(ShmHotBlock(page_first >> 6) ? 1 : 0, std::memory_order_relaxed);
    for (uint32_t block = page_first >> 6; block <= (page_last >> 6) && block < shm_history_blocks_;
         ++block) {
      shm_faulted_[block >> 6] |= uint64_t(1) << (block & 63);
    }
  }

  // M10 watch census: CPU write faults per 256 KiB block (the non-exact
  // invalidations come from the write-fault path).
  if (!exact_range && census_enabled_.load(std::memory_order_relaxed) &&
      (page_first >> 6) < census_.history.size()) {
    ++census_.cpu_faults;
    ++census_.class_faults[CensusBlockClass(page_first)];
    for (uint32_t block = page_first >> 6;
         block <= (page_last >> 6) && block < census_.history.size(); ++block) {
      census_.faulted[block >> 6] |= uint64_t(1) << (block & 63);
    }
  }

  // M11 l120 (a2): CPU write faults on hot pages, by thread class (in the on
  // mode only where another subsystem armed the page), and the
  // faulted-since-shadow bits of verify; an exact invalidation (guest
  // protect, decommit, release) drops hot pages.
  if (hot_total_.load(std::memory_order_relaxed)) {
    if (exact_range) {
      HotMarkStaleInRange(page_first, page_last);
    } else {
      const uint32_t thread_class = uint32_t(
          wc::ClassifyThread(rex::thread::current_thread_system_id(), wc::CommandProcessorThread(),
                             rex::perf::PerfSplitRenderThreadId()));
      for (uint32_t page = page_first; page <= page_last; ++page) {
        if (HotBit(hot_bits_, page)) {
          hot_faults_class_[thread_class < shm_hot::kThreadClassCount ? thread_class : 2].fetch_add(
              1, std::memory_order_relaxed);
          HotSetBit(hot_faulted_bits_, page, true);
        }
      }
    }
  }
  const uint32_t fault_page_first = page_first;
  const uint32_t fault_page_last = page_last;
  if (!exact_range) {
    // M11 l121: moved to WidenInvalidationLocked (unchanged), shared with the
    // emulated faults of the hot-page lever.
    WidenInvalidationLocked(page_first, page_last);
  }

  // M11 l121 (verify, KI-090): the old path's view of the hot pages with a
  // shadow. The range watches this fault fires are recorded on its faulting
  // hot pages (tex_watch_missed if the page's next compare finds it equal),
  // and every hot page of the widened range is covered (global_fire_extra).
  if (!exact_range && hot_total_.load(std::memory_order_relaxed) &&
      hot_mode_shared_.load(std::memory_order_relaxed) == uint8_t(shm_hot::Mode::kVerify)) {
    bool any_shadow = false;
    for (uint32_t page = fault_page_first; page <= fault_page_last && !any_shadow; ++page) {
      any_shadow = HotBit(hot_shadow_bits_, page);
    }
    if (any_shadow) {
      uint32_t first_watch_page = UINT32_MAX;
      const uint32_t watches = HotCountRangeWatchesLocked(page_first, page_last, &first_watch_page);
      if (watches) {
        for (uint32_t page = fault_page_first; page <= fault_page_last; ++page) {
          if (HotBit(hot_shadow_bits_, page)) {
            hot_fault_watches_[page].fetch_add(watches, std::memory_order_relaxed);
            uint32_t expected = UINT32_MAX;
            hot_fault_watch_page_[page].compare_exchange_strong(expected, first_watch_page,
                                                                std::memory_order_relaxed);
          }
        }
      }
    }
    for (uint32_t word = page_first >> 6; word <= (page_last >> 6) && word < hot_words_; ++word) {
      uint64_t bits = hot_shadow_bits_[word].load(std::memory_order_relaxed);
      if (word == (page_first >> 6)) {
        bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
      }
      if (word == (page_last >> 6) && (page_last & 63) != 63) {
        bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
      }
      if (bits) {
        hot_covered_bits_[word].fetch_or(bits, std::memory_order_relaxed);
      }
    }
  }

  InvalidatePageRangeLocked(page_first, page_last);

  ++g_watch_stats.invalidate_calls;
  g_watch_stats.invalidate_pages += page_last - page_first + 1;
  if (exact_range) {
    ++g_watch_stats.invalidate_exact_calls;
    shm_inval_exact_calls_.fetch_add(1, std::memory_order_relaxed);
    shm_inval_exact_pages_.fetch_add(page_last - page_first + 1, std::memory_order_relaxed);
  } else {
    shm_inval_calls_.fetch_add(1, std::memory_order_relaxed);
    shm_inval_req_pages_.fetch_add(shm_requested_pages, std::memory_order_relaxed);
    shm_inval_pages_.fetch_add(page_last - page_first + 1, std::memory_order_relaxed);
  }

  FireWatches(page_first, page_last, false);

  return std::make_pair(page_first << page_size_log2_, (page_last - page_first + 1)
                                                           << page_size_log2_);
}

void SharedMemory::WatchCensusFrameEnd() {
  const uint32_t tid = rex::thread::current_thread_system_id();
  census_thread_id_.store(tid, std::memory_order_relaxed);
  wc::SetCommandProcessorThread(tid);
  // M11 l119: the MCLA_SHM census follows mcla_shm_census at every frame end.
  ShmCensusFrameEnd();
  // M11 l120 (a2): the hot set follows its cvars at every frame end.
  HotFrameEnd();
  const bool enabled = wc::Enabled();
  if (enabled != census_enabled_.load(std::memory_order_relaxed)) {
    auto global_lock = global_critical_region_.Acquire();
    if (enabled) {
      // Start from a clean history and shadow: nothing was tracked while off.
      std::fill(census_.history.begin(), census_.history.end(), uint8_t(0));
      std::fill(census_.faulted.begin(), census_.faulted.end(), uint64_t(0));
      ClearCensusShadowsLocked();
    }
    census_enabled_.store(enabled, std::memory_order_relaxed);
  }
  if (!enabled) {
    return;
  }
  // The global lock is held only for O(1) swaps: the closed frame's fault
  // bits are taken out under it (faulted_closed is all zero here), the next
  // history is built outside it (history is written only by this thread, so
  // reading it here needs no lock), and swapped in under it again.
  {
    auto global_lock = global_critical_region_.Acquire();
    if (census_.base_tsc == 0) {
      // The first window starts with the first counted frame.
      ResetCensusWindow(true);
    }
    census_.active_in_window = true;
    ++census_.frames;
    census_.faulted.swap(census_.faulted_closed);
  }
  const size_t block_count = std::min(census_.history.size(), census_.history_next.size());
  wc::AdvanceHistories(census_.history_next.data(), census_.history.data(),
                       census_.faulted_closed.data(), block_count);
  std::fill(census_.faulted_closed.begin(), census_.faulted_closed.end(), uint64_t(0));
  {
    auto global_lock = global_critical_region_.Acquire();
    census_.history.swap(census_.history_next);
  }
}

void SharedMemory::ResetCensusWindow(bool clear_lock_counters) {
  WatchCensus& c = census_;
  for (uint32_t s = 0; s < kRequestSourceCount; ++s) {
    c.requests[s] = c.fast[s] = c.uploads[s] = c.upload_pages[s] = 0;
    c.valid_calls[s] = c.arm_calls[s] = c.arm_ticks[s] = 0;
  }
  for (uint32_t h = 0; h < wc::kHotnessClassCount; ++h) {
    c.class_requests[h] = c.class_fast[h] = c.class_uploads[h] = 0;
    c.class_upload_pages[h] = c.class_arm_calls[h] = 0;
  }
  c.frames = 0;
  c.active_in_window = census_enabled_.load(std::memory_order_relaxed);
  c.base_tsc = rex::perf::ReadTsc();
  c.base_time = std::chrono::steady_clock::now();
  c.memory_base = wc::GetSnapshot();
  if (clear_lock_counters) {
    c.cpu_faults = 0;
    for (uint32_t h = 0; h < wc::kHotnessClassCount; ++h) {
      c.class_faults[h] = 0;
    }
    for (uint32_t k = 0; k < 2; ++k) {
      c.shadow_saved_uploads[k] = c.shadow_saved_pages[k] = 0;
      c.shadow_saved_arms[k] = c.shadow_ext_pages[k] = 0;
    }
    c.ahead_extended_runs = c.ahead_extra_pages = c.ahead_lock_misses = 0;
  }
}

std::string SharedMemory::WatchCensusReport(std::string_view kind, std::string_view reason,
                                            uint64_t frame, bool reset) {
  WatchCensus& c = census_;
  if (c.base_tsc == 0) {
    // No frame was counted yet.
    return {};
  }
  if (!c.active_in_window && !census_enabled_.load(std::memory_order_relaxed)) {
    if (reset) {
      auto global_lock = global_critical_region_.Acquire();
      ResetCensusWindow(true);
    }
    return {};
  }
  const uint64_t tsc_delta = rex::perf::ReadTsc() - c.base_tsc;
  const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - c.base_time)
                                   .count());
  const double tsc_mhz = rex::perf::TscMhz(tsc_delta, ns);
  const auto ms = [&](uint64_t ticks) {
    return tsc_mhz > 0.0 ? double(ticks) / (tsc_mhz * 1000.0) : 0.0;
  };
  const wc::Snapshot memory_window = wc::Difference(wc::GetSnapshot(), c.memory_base);

  std::string out = fmt::format(
      "kind={} reason={} frame={} frames={} secs={:.1f} tsc_mhz={:.0f} census={} bridge={} "
      "ahead={} ",
      kind, reason, frame, c.frames, double(ns) / 1e9, tsc_mhz,
      census_enabled_.load(std::memory_order_relaxed) ? 1 : 0,
      REXCVAR_GET(memory_watch_disarm_bridge_safe_gaps) ? 1 : 0,
      wc::SanitizeUploadAheadPages(REXCVAR_GET(shared_memory_upload_ahead_pages)));
  out += wc::FormatMemoryFields(memory_window, tsc_mhz);

  static constexpr std::string_view kSourceNames[kRequestSourceCount] = {
      "other", "vb", "ib", "tex", "resolve", "memexport", "gpuwritten"};
  for (uint32_t s = 0; s < kRequestSourceCount; ++s) {
    fmt::format_to(std::back_inserter(out),
                   " src_{}=req:{},fast:{},up:{},up_kb:{},valid:{},arms:{},arm_ms:{:.1f}",
                   kSourceNames[s], c.requests[s], c.fast[s], c.uploads[s],
                   (c.upload_pages[s] << page_size_log2_) >> 10, c.valid_calls[s], c.arm_calls[s],
                   ms(c.arm_ticks[s]));
  }

  // Under the global lock only the block walk and copies of the lock-side
  // counters (no allocation, no formatting); everything is formatted after
  // the lock is released.
  // Blocks by hotness class (faulted in K of the last 8 closed frames), with
  // texture/range watches and GPU-written pages.
  uint64_t hot_blocks[wc::kHotnessClassCount] = {};
  uint64_t hot_tex[wc::kHotnessClassCount] = {};
  uint64_t hot_gpu[wc::kHotnessClassCount] = {};
  uint64_t cpu_faults = 0;
  uint64_t class_faults[wc::kHotnessClassCount] = {};
  uint64_t shadow_saved_uploads[2] = {};
  uint64_t shadow_saved_pages[2] = {};
  uint64_t shadow_saved_arms[2] = {};
  uint64_t shadow_ext_pages[2] = {};
  uint64_t ahead_extended_runs = 0;
  uint64_t ahead_extra_pages = 0;
  uint64_t ahead_lock_misses = 0;
  // The command-processor-thread counters, copied before a reset.
  uint64_t class_requests[wc::kHotnessClassCount] = {};
  uint64_t class_fast[wc::kHotnessClassCount] = {};
  uint64_t class_uploads[wc::kHotnessClassCount] = {};
  uint64_t class_upload_pages[wc::kHotnessClassCount] = {};
  uint64_t class_arm_calls[wc::kHotnessClassCount] = {};
  std::copy(std::begin(c.class_requests), std::end(c.class_requests), class_requests);
  std::copy(std::begin(c.class_fast), std::end(c.class_fast), class_fast);
  std::copy(std::begin(c.class_uploads), std::end(c.class_uploads), class_uploads);
  std::copy(std::begin(c.class_upload_pages), std::end(c.class_upload_pages), class_upload_pages);
  std::copy(std::begin(c.class_arm_calls), std::end(c.class_arm_calls), class_arm_calls);
  {
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t block = 0; block < c.history.size(); ++block) {
      if (!c.history[block]) {
        continue;
      }
      const uint32_t h = wc::HotnessClass(c.history[block]);
      ++hot_blocks[h];
      if (block < system_page_flags_valid_and_gpu_written_.size() &&
          system_page_flags_valid_and_gpu_written_[block]) {
        ++hot_gpu[h];
      }
      const uint32_t page_first = block << 6;
      const uint32_t page_last = page_first + 63;
      const uint32_t bucket = (page_first << page_size_log2_) >> kWatchBucketSizeLog2;
      for (const WatchNode* node = bucket < kWatchBucketCount ? watch_buckets_[bucket] : nullptr;
           node != nullptr; node = node->bucket_node_next) {
        if (node->range->page_first <= page_last && node->range->page_last >= page_first) {
          ++hot_tex[h];
          break;
        }
      }
    }
    cpu_faults = c.cpu_faults;
    std::copy(std::begin(c.class_faults), std::end(c.class_faults), class_faults);
    for (uint32_t k = 0; k < 2; ++k) {
      shadow_saved_uploads[k] = c.shadow_saved_uploads[k];
      shadow_saved_pages[k] = c.shadow_saved_pages[k];
      shadow_saved_arms[k] = c.shadow_saved_arms[k];
      shadow_ext_pages[k] = c.shadow_ext_pages[k];
    }
    ahead_extended_runs = c.ahead_extended_runs;
    ahead_extra_pages = c.ahead_extra_pages;
    ahead_lock_misses = c.ahead_lock_misses;
    if (reset) {
      ResetCensusWindow(true);
    }
  }
  const auto classes = [&](std::string_view name, const uint64_t* values, uint32_t count) {
    fmt::format_to(std::back_inserter(out), " {}=", name);
    for (uint32_t h = 0; h < count; ++h) {
      fmt::format_to(std::back_inserter(out), "{}{}:{}", h ? "," : "", wc::kHotnessClassNames[h],
                     values[h]);
    }
  };
  classes("hot_blocks", hot_blocks, wc::kHotnessClassCount - 1);
  classes("hot_blocks_tex", hot_tex, wc::kHotnessClassCount - 1);
  classes("hot_blocks_gpu", hot_gpu, wc::kHotnessClassCount - 1);
  fmt::format_to(std::back_inserter(out), " cpu_faults={}", cpu_faults);
  classes("by_hot_faults", class_faults, wc::kHotnessClassCount);
  classes("by_hot_requests", class_requests, wc::kHotnessClassCount);
  classes("by_hot_fast", class_fast, wc::kHotnessClassCount);
  classes("by_hot_uploads", class_uploads, wc::kHotnessClassCount);
  classes("by_hot_upload_pages", class_upload_pages, wc::kHotnessClassCount);
  classes("by_hot_arms", class_arm_calls, wc::kHotnessClassCount);
  static constexpr uint32_t kCaps[2] = {16, 64};
  for (uint32_t k = 0; k < 2; ++k) {
    fmt::format_to(std::back_inserter(out),
                   " ahead_shadow{}=saved_uploads:{},saved_pages:{},saved_arms:{},ext_pages:{}",
                   kCaps[k], shadow_saved_uploads[k], shadow_saved_pages[k], shadow_saved_arms[k],
                   shadow_ext_pages[k]);
  }
  fmt::format_to(std::back_inserter(out),
                 " ahead_extended_runs={} ahead_extra_pages={} ahead_lock_misses={}",
                 ahead_extended_runs, ahead_extra_pages, ahead_lock_misses);
  return out;
}

std::string SharedMemory::WatchCensusProbes() {
  const uint64_t tsc_begin = rex::perf::ReadTsc();
  const auto time_begin = std::chrono::steady_clock::now();
  // Calibrate the TSC over about 20 ms before the timed probes.
  while (std::chrono::steady_clock::now() - time_begin < std::chrono::milliseconds(20)) {}
  const double tsc_mhz =
      rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_begin,
                        uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                     std::chrono::steady_clock::now() - time_begin)
                                     .count()));
  return fmt::format("tsc_mhz={:.0f} {}", tsc_mhz,
                     wc::RunProbes(memory().WatchProbeSectionPage(), tsc_mhz));
}

void SharedMemory::PrepareForTraceDownload() {
  ReleaseTraceDownloadRanges();
  assert_true(trace_download_ranges_.empty());
  assert_zero(trace_download_page_count_);

  // Invalidate the entire memory CPU->GPU memory copy so all the history
  // doesn't have to be written into every frame trace, and collect the list of
  // ranges with data modified on the GPU.

  uint32_t fire_watches_range_start = UINT32_MAX;
  uint32_t gpu_written_range_start = UINT32_MAX;
  auto global_lock = global_critical_region_.Acquire();
  uint64_t* valid_flags = active_valid_flags_.load(std::memory_order_relaxed);
  for (uint32_t i = 0; i < num_system_page_flags_; ++i) {
    uint64_t previously_valid_block = valid_flags ? valid_flags[i] : 0;
    uint64_t gpu_written_block = system_page_flags_valid_and_gpu_written_[i];
    if (valid_flags) {
      valid_flags[i] = gpu_written_block;
    }

    // Fire watches on the invalidated pages.
    uint64_t fire_watches_block = previously_valid_block & ~gpu_written_block;
    uint64_t fire_watches_break_block = ~fire_watches_block;
    while (true) {
      uint32_t fire_watches_block_page;
      if (!rex::bit_scan_forward(fire_watches_range_start == UINT32_MAX ? fire_watches_block
                                                                        : fire_watches_break_block,
                                 &fire_watches_block_page)) {
        break;
      }
      uint32_t fire_watches_page = (i << 6) + fire_watches_block_page;
      if (fire_watches_range_start == UINT32_MAX) {
        fire_watches_range_start = fire_watches_page;
      } else {
        FireWatches(fire_watches_range_start, fire_watches_page - 1, false);
        fire_watches_range_start = UINT32_MAX;
      }
      uint64_t fire_watches_block_mask = ~((uint64_t(1) << fire_watches_block_page) - 1);
      fire_watches_block &= fire_watches_block_mask;
      fire_watches_break_block &= fire_watches_block_mask;
    }

    // Add to the GPU-written ranges.
    uint64_t gpu_written_break_block = ~gpu_written_block;
    while (true) {
      uint32_t gpu_written_block_page;
      if (!rex::bit_scan_forward(
              gpu_written_range_start == UINT32_MAX ? gpu_written_block : gpu_written_break_block,
              &gpu_written_block_page)) {
        break;
      }
      uint32_t gpu_written_page = (i << 6) + gpu_written_block_page;
      if (gpu_written_range_start == UINT32_MAX) {
        gpu_written_range_start = gpu_written_page;
      } else {
        uint32_t gpu_written_range_length = gpu_written_page - gpu_written_range_start;
        // Call EnsureHostGpuMemoryAllocated in case the page was marked as
        // GPU-written not as a result to an actual write to the shared memory
        // buffer, but, for instance, by resolving with resolution scaling (to a
        // separate buffer).
        if (EnsureHostGpuMemoryAllocated(gpu_written_range_start << page_size_log2_,
                                         gpu_written_range_length << page_size_log2_)) {
          trace_download_ranges_.push_back(
              std::make_pair(gpu_written_range_start << page_size_log2_,
                             gpu_written_range_length << page_size_log2_));
          trace_download_page_count_ += gpu_written_range_length;
        }
        gpu_written_range_start = UINT32_MAX;
      }
      uint64_t gpu_written_block_mask = ~((uint64_t(1) << gpu_written_block_page) - 1);
      gpu_written_block &= gpu_written_block_mask;
      gpu_written_break_block &= gpu_written_block_mask;
    }
  }
  uint32_t page_count = kBufferSize >> page_size_log2_;
  if (fire_watches_range_start != UINT32_MAX) {
    FireWatches(fire_watches_range_start, page_count - 1, false);
  }
  if (gpu_written_range_start != UINT32_MAX) {
    uint32_t gpu_written_range_length = page_count - gpu_written_range_start;
    if (EnsureHostGpuMemoryAllocated(gpu_written_range_start << page_size_log2_,
                                     gpu_written_range_length << page_size_log2_)) {
      trace_download_ranges_.push_back(std::make_pair(gpu_written_range_start << page_size_log2_,
                                                      gpu_written_range_length << page_size_log2_));
      trace_download_page_count_ += gpu_written_range_length;
    }
  }
}

void SharedMemory::ReleaseTraceDownloadRanges() {
  trace_download_ranges_.clear();
  trace_download_ranges_.shrink_to_fit();
  trace_download_page_count_ = 0;
}

bool SharedMemory::EnsureHostGpuMemoryAllocated(uint32_t start, uint32_t length) {
  if (host_gpu_memory_sparse_granularity_log2_ == UINT32_MAX) {
    return true;
  }
  if (!length) {
    return true;
  }
  if (start > kBufferSize || (kBufferSize - start) < length) {
    return false;
  }
  uint32_t page_first = start >> page_size_log2_;
  uint32_t page_last = (start + length - 1) >> page_size_log2_;
  uint32_t allocation_first =
      page_first << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  uint32_t allocation_last =
      page_last << page_size_log2_ >> host_gpu_memory_sparse_granularity_log2_;
  while (true) {
    std::pair<size_t, size_t> allocation_range =
        rex::bit::GetNextRangeUnset(host_gpu_memory_sparse_allocated_.data(), allocation_first,
                                    allocation_last - allocation_first + 1);
    if (!allocation_range.second) {
      break;
    }
    if (!AllocateSparseHostGpuMemoryRange(uint32_t(allocation_range.first),
                                          uint32_t(allocation_range.second))) {
      return false;
    }
    rex::bit::SetRange(host_gpu_memory_sparse_allocated_.data(), allocation_range.first,
                       allocation_range.second);
    ++host_gpu_memory_sparse_allocations_;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_allocations",
                      host_gpu_memory_sparse_allocations_);
    host_gpu_memory_sparse_used_bytes_ += uint32_t(allocation_range.second)
                                          << host_gpu_memory_sparse_granularity_log2_;
    COUNT_profile_set("gpu/shared_memory/host_gpu_memory_sparse_used_mb",
                      (host_gpu_memory_sparse_used_bytes_ + ((1 << 20) - 1)) >> 20);
    allocation_first = uint32_t(allocation_range.first + allocation_range.second);
  }
  return true;
}

// ---------------------------------------------------------------------------
// M11 l120 (a2): compare-before-copy for hot pages (util/shm_hot.h).
// ---------------------------------------------------------------------------

void SharedMemory::HotSetBit(const std::unique_ptr<std::atomic<uint64_t>[]>& bits, uint32_t page,
                             bool value) {
  if ((page >> 6) >= hot_words_) {
    return;
  }
  const uint64_t mask = uint64_t(1) << (page & 63);
  if (value) {
    bits[page >> 6].fetch_or(mask, std::memory_order_relaxed);
  } else {
    bits[page >> 6].fetch_and(~mask, std::memory_order_relaxed);
  }
}

bool SharedMemory::HotAnyInRange(uint32_t start, uint32_t length) const {
  if (!length || !hot_words_) {
    return false;
  }
  const uint32_t page_first = start >> page_size_log2_;
  const uint32_t page_last = uint32_t((uint64_t(start) + length - 1) >> page_size_log2_);
  for (uint32_t word = page_first >> 6; word <= (page_last >> 6) && word < hot_words_; ++word) {
    uint64_t bits = hot_bits_[word].load(std::memory_order_relaxed);
    if (word == (page_first >> 6)) {
      bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
    }
    if (word == (page_last >> 6) && (page_last & 63) != 63) {
      bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
    }
    if (bits) {
      return true;
    }
  }
  return false;
}

void SharedMemory::HotMarkStaleInRange(uint32_t page_first, uint32_t page_last) {
  for (uint32_t word = page_first >> 6; word <= (page_last >> 6) && word < hot_words_; ++word) {
    uint64_t bits = hot_bits_[word].load(std::memory_order_relaxed);
    if (word == (page_first >> 6)) {
      bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
    }
    if (word == (page_last >> 6) && (page_last & 63) != 63) {
      bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
    }
    if (bits) {
      hot_stale_bits_[word].fetch_or(bits, std::memory_order_relaxed);
      hot_stale_marks_.fetch_add(uint64_t(std::popcount(bits)), std::memory_order_relaxed);
    }
  }
}

void SharedMemory::HotExitPage(uint32_t page, shm_hot::ExitReason reason) {
  if (page >= hot_.page_count() || !hot_.IsHotOrPending(page)) {
    return;
  }
  const bool had_shadow = hot_.state(page) == shm_hot::State::kHot;
  const bool refused = reason == shm_hot::ExitReason::kWatch ||
                       reason == shm_hot::ExitReason::kGpu ||
                       reason == shm_hot::ExitReason::kSource;
  // M11 l121 (KI-090): what the old path did for the writes since the page's
  // last compare, decided before the shadow is freed.
  bool fire_page = false;
  if (had_shadow && hot_options_.mode != shm_hot::Mode::kOff) {
    if (reason == shm_hot::ExitReason::kGpu) {
      // F2: GPU data supersedes the CPU bytes. The non-hot path makes exactly
      // the callbacks of RangeWrittenByGpu (watches fired with
      // invalidated_by_gpu = true, after the resolve set its scaled bits), so
      // the exit fires nothing: a CPU-style fire here would clear the scaled
      // bits of a resolve that has just set them.
      if (HotScaled(page, page)) {
        ++hot_counters_.gpu_exit_after_mark;
        HotBad(shm_hot::BadKind::kGpuExitAfterMark, page, "");
      }
    } else {
      const uint8_t* guest = memory().TranslatePhysical(page << page_size_log2_);
      const bool verify = hot_options_.mode == shm_hot::Mode::kVerify;
      if (hot_options_.span) {
        // The l120 behaviour: a conservative global fire for the page.
        if (verify) {
          HotVerifyWouldEmulate(page);
          HotResolveFaultRecord(page);
        } else {
          fire_page = true;
        }
      } else if (!hot_.PageEqual(page, guest)) {
        // F3: the page changed since its last compare: the old path took a
        // write fault for it. On: the same invalidation and callbacks, made at
        // the next vertex / index request or frame end (an exit can happen
        // inside WatchMemoryRange or a texture request, where no watch may
        // fire).
        if (verify) {
          HotVerifyWouldEmulate(page);
        } else {
          hot_emul_deferred_.push_back(page);
        }
      } else if (verify) {
        HotResolveFaultRecord(page);
      }
    }
  }
  hot_.Exit(page, refused ? hot_options_.cooldown_refused : hot_options_.cooldown);
  HotSetBit(hot_bits_, page, false);
  HotSetBit(hot_stale_bits_, page, false);
  HotSetBit(hot_shadow_bits_, page, false);
  HotClearVerifyRecord(page);
  ++hot_counters_.exits[uint32_t(reason)];
  hot_total_.store(hot_.hot_or_pending(), std::memory_order_relaxed);
  // On: the page is invalid and unarmed now, so its next request uploads and
  // arms it as any cold page.
  if (fire_page) {
    hot_changed_pages_.push_back(page);
    HotFireGlobalWatches();
  }
}

void SharedMemory::HotExitRange(uint32_t start, uint32_t length, shm_hot::ExitReason reason) {
  if (!length || !hot_words_ || !hot_total_.load(std::memory_order_relaxed)) {
    return;
  }
  const uint32_t page_first = start >> page_size_log2_;
  const uint32_t page_last = uint32_t((uint64_t(start) + length - 1) >> page_size_log2_);
  for (uint32_t word = page_first >> 6; word <= (page_last >> 6) && word < hot_words_; ++word) {
    uint64_t bits = hot_bits_[word].load(std::memory_order_relaxed);
    if (word == (page_first >> 6)) {
      bits &= ~((uint64_t(1) << (page_first & 63)) - 1);
    }
    if (word == (page_last >> 6) && (page_last & 63) != 63) {
      bits &= (uint64_t(1) << ((page_last & 63) + 1)) - 1;
    }
    while (bits) {
      const uint32_t bit = uint32_t(std::countr_zero(bits));
      bits &= bits - 1;
      HotExitPage((word << 6) + bit, reason);
    }
  }
}

void SharedMemory::HotExitAll(shm_hot::ExitReason reason) {
  const std::vector<uint32_t> pages = hot_.hot_list();
  for (uint32_t page : pages) {
    HotExitPage(page, reason);
  }
}

bool SharedMemory::HotEligibleLocked(uint32_t page, shm_hot::Refusal* refusal) const {
  if ((page >> 6) >= system_page_flags_valid_and_gpu_written_.size()) {
    *refusal = shm_hot::Refusal::kOther;
    return false;
  }
  if ((system_page_flags_valid_and_gpu_written_[page >> 6] >> (page & 63)) & 1) {
    *refusal = shm_hot::Refusal::kGpu;
    return false;
  }
  const uint32_t bucket = (page << page_size_log2_) >> kWatchBucketSizeLog2;
  for (const WatchNode* node = bucket < kWatchBucketCount ? watch_buckets_[bucket] : nullptr;
       node != nullptr; node = node->bucket_node_next) {
    if (node->range->page_first <= page && node->range->page_last >= page) {
      *refusal = shm_hot::Refusal::kTexture;
      return false;
    }
  }
  return true;
}

bool SharedMemory::HotTakeShadow(uint32_t page, const uint8_t* guest) {
  const uint32_t max_slots = hot_options_.MaxSlots();
  if (hot_.state(page) == shm_hot::State::kPending && !hot_.HasFreeSlot(max_slots)) {
    const uint32_t victim = hot_.EvictionCandidate(2);
    if (victim != UINT32_MAX) {
      HotExitPage(victim, shm_hot::ExitReason::kBudget);
    }
  }
  const bool first = hot_.state(page) == shm_hot::State::kPending;
  if (!hot_.TakeShadow(page, guest, max_slots)) {
    ++hot_counters_.refused[uint32_t(shm_hot::Refusal::kCap)];
    HotExitPage(page, shm_hot::ExitReason::kBudget);
    return false;
  }
  if (first) {
    ++hot_counters_.shadows_taken;
  }
  HotSetBit(hot_shadow_bits_, page, true);
  HotClearVerifyRecord(page);
  const uint64_t bytes = hot_.shadow_bytes();
  if (bytes > hot_counters_.shadow_bytes_peak) {
    hot_counters_.shadow_bytes_peak = bytes;
  }
  return true;
}

SharedMemory::HotCompareResult SharedMemory::HotCompare(uint32_t page, const uint8_t* guest,
                                                        const std::pair<uint32_t, uint32_t>* merged,
                                                        size_t merged_count, bool need_span,
                                                        bool need_page) {
  HotCompareResult r;
  const uint64_t begin = rex::perf::ReadTsc();
  for (size_t i = 0; i < merged_count; ++i) {
    const shm_hot::PageSpan span = shm_hot::RequestedSpan(page, merged[i].first, merged[i].second);
    if (!span.length) {
      continue;
    }
    if (!r.any_span) {
      r.span_offset = span.offset;
      r.span_length = span.length;
    }
    r.any_span = true;
    r.span_bytes += span.length;
    if (need_span) {
      hot_counters_.cmp_bytes += span.length;
      if (r.span_equal && !hot_.SpanEqual(page, guest, span.offset, span.length)) {
        r.span_equal = false;
      }
    }
  }
  if (need_page) {
    hot_counters_.cmp_bytes += shm_hot::kPageSize;
    r.page_equal = hot_.PageEqual(page, guest);
  }
  hot_counters_.cmp_ticks += rex::perf::ReadTsc() - begin;
  r.equal = hot_options_.span ? r.span_equal : r.page_equal;
  // The span mode compares requested pages only; the whole-page mode also the
  // pages an upload-ahead run covers.
  if (r.any_span || !hot_options_.span) {
    hot_.CountCompare(page, r.equal);
    ++hot_counters_.cmp;
    if (r.equal) {
      ++hot_counters_.cmp_same;
    } else {
      ++hot_counters_.cmp_diff;
    }
  }
  return r;
}

void SharedMemory::HotSplitAndCompare(const std::pair<uint32_t, uint32_t>* merged,
                                      size_t merged_count, uint32_t source) {
  hot_cold_runs_.clear();
  hot_changed_pages_.clear();
  const bool span_mode = hot_options_.span;
  std::vector<uint32_t>& emulate = hot_emul_deferred_;
  uint32_t previous_copy = UINT32_MAX;
  for (const auto& run : upload_ranges_) {
    uint32_t cold_first = UINT32_MAX;
    const uint32_t run_end = run.first + run.second;
    for (uint32_t page = run.first; page < run_end; ++page) {
      bool hot = page < hot_.page_count() && hot_.IsHotOrPending(page);
      if (hot && HotBit(hot_stale_bits_, page)) {
        HotExitPage(page, shm_hot::ExitReason::kStale);
        hot = false;
      }
      if (hot) {
        const uint8_t* guest = memory().TranslatePhysical(page << page_size_log2_);
        const uint8_t* copy_source = nullptr;
        bool requested = false;
        for (size_t i = 0; i < merged_count && !requested; ++i) {
          requested = shm_hot::RequestedSpan(page, merged[i].first, merged[i].second).length != 0;
        }
        if (hot_.state(page) == shm_hot::State::kPending) {
          // Span mode (l120): an upload-ahead page that was not requested stays
          // as it is. Whole-page mode: every page of the runs ends up equal to
          // guest memory, as in the old path.
          if (requested || !span_mode) {
            const uint64_t begin = rex::perf::ReadTsc();
            if (HotTakeShadow(page, guest)) {
              copy_source = hot_.Shadow(page);
              hot_.NoteActivity(page);
            } else {
              hot = false;  // refused (cap): a cold page again, uploaded below
            }
            hot_counters_.copy_ticks += rex::perf::ReadTsc() - begin;
          }
        } else if (requested || !span_mode) {
          const HotCompareResult r =
              HotCompare(page, guest, merged, merged_count, span_mode, !span_mode);
          if (r.any_span) {
            HotNoteWindowPage(page, source, r.span_bytes, !r.equal);
          }
          if (!r.equal) {
            // guest -> shadow (one snapshot), then the upload FROM the shadow.
            const uint64_t begin = rex::perf::ReadTsc();
            copy_source = hot_.CopyToShadow(page, guest);
            hot_counters_.copy_ticks += rex::perf::ReadTsc() - begin;
            hot_.NoteActivity(page);
            if (span_mode) {
              hot_changed_pages_.push_back(page);
            } else {
              // F3: the change is the write fault the old path would have
              // taken: the same invalidation and callbacks after the split.
              emulate.push_back(page);
            }
          }
        }
        if (copy_source) {
          ++hot_counters_.copies;
          if (previous_copy == UINT32_MAX || page != previous_copy + 1) {
            ++hot_counters_.copy_runs;
            ++hot_counters_.arms_skipped;
          }
          previous_copy = page;
          hot_copy_pages_.push_back(page);
          hot_copy_sources_.push_back(copy_source);
        }
      }
      if (!hot) {
        if (cold_first == UINT32_MAX) {
          cold_first = page;
        }
      } else if (cold_first != UINT32_MAX) {
        hot_cold_runs_.emplace_back(cold_first, page - cold_first);
        cold_first = UINT32_MAX;
      }
    }
    if (cold_first != UINT32_MAX) {
      hot_cold_runs_.emplace_back(cold_first, run_end - cold_first);
    }
  }
  upload_ranges_.swap(hot_cold_runs_);
  if (span_mode) {
    HotFireGlobalWatches();
  }
  // The emulated faults: after the run building, before the upload is
  // recorded (the cold runs are final; an invalidation of a cold neighbour
  // only makes its next request upload it again).
  HotDrainDeferred();
}

void SharedMemory::HotFireGlobalWatches() {
  if (hot_changed_pages_.empty()) {
    return;
  }
  auto global_lock = global_critical_region_.Acquire();
  if (!global_watches_.empty()) {
    size_t i = 0;
    while (i < hot_changed_pages_.size()) {
      size_t j = i + 1;
      while (j < hot_changed_pages_.size() &&
             hot_changed_pages_[j] == hot_changed_pages_[j - 1] + 1) {
        ++j;
      }
      const uint32_t address_first = hot_changed_pages_[i] << page_size_log2_;
      const uint32_t address_last = ((hot_changed_pages_[j - 1] + 1) << page_size_log2_) - 1;
      for (const auto global_watch : global_watches_) {
        global_watch->callback(global_lock, global_watch->callback_context, address_first,
                               address_last, false);
        ++hot_counters_.global_fires;
      }
      i = j;
    }
  }
  hot_changed_pages_.clear();
}

void SharedMemory::HotVerifyAfterRequest(const std::pair<uint32_t, uint32_t>* merged,
                                         size_t merged_count, uint32_t source) {
  // The old path decided (and, for invalid pages, uploaded) already; the
  // compare runs after it, then the validity is read, so a write that lands
  // between the old copy and the compare faults (the page is armed) and is
  // seen as invalid, never as "changed while valid".
  const auto uploaded_now = [&](uint32_t page) {
    for (const auto& run : upload_ranges_) {
      if (page >= run.first && page < run.first + run.second) {
        return true;
      }
    }
    return false;
  };
  for (const auto& run : upload_ranges_) {
    for (uint32_t page = run.first; page < run.first + run.second; ++page) {
      if (page < hot_.page_count() && hot_.state(page) == shm_hot::State::kHot) {
        ++hot_counters_.arms_skipped;  // the on mode would not arm this run
        break;
      }
    }
  }
  const bool span_mode = hot_options_.span;
  // One hot page: the compare as the on mode makes it (both compares here),
  // its classification against the old path, and the F4 records.
  const auto verify_page = [&](uint32_t page, bool up, const HotCompareResult& r,
                               const uint8_t* guest) {
    const bool valid_after = IsRangeValidLockFree(page << page_size_log2_, 1u << page_size_log2_);
    const bool faulted = HotBit(hot_faulted_bits_, page);
    if (r.any_span) {
      HotNoteWindowPage(page, source, r.span_bytes, !r.equal);
    }
    if (r.any_span && r.span_equal && !r.page_equal) {
      // What the l120 span compare would have left stale in the host buffer.
      ++hot_counters_.cmp_page_diff_span_same;
      if (hot_counters_.info_lines < shm_hot::kBadLinesPerSession) {
        ++hot_counters_.info_lines;
        const uint8_t* shadow = hot_.Shadow(page);
        uint32_t first_diff = 0;
        while (first_diff < shm_hot::kPageSize && guest[first_diff] == shadow[first_diff]) {
          ++first_diff;
        }
        REXGPU_INFO("{}",
                    shm_hot::FormatSpanInfoLine(
                        hot_counters_.info_lines, page, r.span_offset, r.span_length, first_diff,
                        source < shm::kSourceCount ? shm::kSourceNames[source] : "other",
                        source == uint32_t(RequestSource::kVertex) ? hot_request_slot_ : -1,
                        hot_options_.mode, hot_.frame()));
      }
    }
    if (r.equal) {
      if (up || !valid_after) {
        ++hot_counters_.cmp_same_invalid;
        if (faulted) {
          ++hot_counters_.cmp_same_but_faulted;
        }
      } else {
        ++hot_counters_.cmp_same_valid;
      }
    } else {
      ++hot_counters_.copies;  // the on mode would copy here
      hot_.NoteActivity(page);
      if (!up && valid_after) {
        ++hot_counters_.cmp_diff_valid;
        if (hot_bad_kind_lines_[uint32_t(shm_hot::BadKind::kDiffValid)] <
            shm_hot::kBadLinesPerSession) {
          ++hot_bad_kind_lines_[uint32_t(shm_hot::BadKind::kDiffValid)];
          ++hot_counters_.bad_lines;
          REXGPU_WARN("{}", shm_hot::FormatBadLine(
                                hot_counters_.bad_lines, page, r.span_offset, r.span_length,
                                source < shm::kSourceCount ? shm::kSourceNames[source] : "other",
                                hot_options_.mode, hot_.frame()));
        }
      } else {
        ++hot_counters_.cmp_diff_invalid;
      }
      // F4: the on mode would fire here (whole page: the emulated fault; span:
      // the l120 page fire).
      HotVerifyWouldEmulate(page);
    }
    // The range watches the old path fired for this page's faults: the whole
    // page lever fires them when it finds a change; otherwise (or in span
    // mode, which never fires range watches) they are missed.
    if (r.equal || span_mode) {
      HotResolveFaultRecord(page);
    } else {
      HotClearVerifyRecord(page);
    }
    // The shadow follows the bytes the old path holds in the host buffer:
    // refreshed whenever it uploaded the page (and after a reported miss).
    if (up || (!r.equal && valid_after)) {
      HotTakeShadow(page, guest);
    }
  };
  uint32_t last_page = UINT32_MAX;
  for (size_t m = 0; m < merged_count; ++m) {
    if (!merged[m].second) {
      continue;
    }
    const uint32_t page_first = merged[m].first >> page_size_log2_;
    const uint32_t page_last =
        uint32_t((uint64_t(merged[m].first) + merged[m].second - 1) >> page_size_log2_);
    for (uint32_t page = page_first; page <= page_last && page < hot_.page_count(); ++page) {
      if (page == last_page || !hot_.IsHotOrPending(page)) {
        continue;
      }
      last_page = page;
      const bool up = uploaded_now(page);
      const uint8_t* guest = memory().TranslatePhysical(page << page_size_log2_);
      if (hot_.state(page) == shm_hot::State::kPending) {
        if (up && HotTakeShadow(page, guest)) {
          ++hot_counters_.copies;
          hot_.NoteActivity(page);
        }
        continue;
      }
      const HotCompareResult r = HotCompare(page, guest, merged, merged_count, true, true);
      if (!r.any_span) {
        continue;
      }
      verify_page(page, up, r, guest);
    }
  }
  // Whole-page mode: the hot pages an upload-ahead run covered without a
  // request (the on mode compares them too; the old path uploaded them).
  if (!span_mode) {
    for (const auto& run : upload_ranges_) {
      for (uint32_t page = run.first; page < run.first + run.second && page < hot_.page_count();
           ++page) {
        if (!hot_.IsHotOrPending(page)) {
          continue;
        }
        bool requested = false;
        for (size_t m = 0; m < merged_count && !requested; ++m) {
          requested = shm_hot::RequestedSpan(page, merged[m].first, merged[m].second).length != 0;
        }
        if (requested) {
          continue;
        }
        const uint8_t* guest = memory().TranslatePhysical(page << page_size_log2_);
        if (hot_.state(page) == shm_hot::State::kPending) {
          if (HotTakeShadow(page, guest)) {
            ++hot_counters_.copies;
            hot_.NoteActivity(page);
          }
          continue;
        }
        const HotCompareResult r = HotCompare(page, guest, merged, merged_count, false, true);
        verify_page(page, true, r, guest);
      }
    }
  }
}

void SharedMemory::HotNoteColdUploads(uint32_t source) {
  if (!hot_.page_count()) {
    return;
  }
  const bool vbib =
      source == uint32_t(RequestSource::kVertex) || source == uint32_t(RequestSource::kIndex);
  for (const auto& run : upload_ranges_) {
    for (uint32_t page = run.first; page < run.first + run.second && page < hot_.page_count();
         ++page) {
      if (hot_.IsHotOrPending(page)) {
        continue;  // hot pages count their changes (compare differences)
      }
      if (vbib) {
        hot_.NoteActivity(page);
      } else {
        hot_.Taint(page, hot_options_.cooldown_refused);
      }
    }
  }
}

void SharedMemory::HotFrameEnd() {
  shm_hot::Options o;
  o.mode = shm_hot::ModeFromCvars(REXCVAR_GET(shared_memory_hot_compare),
                                  REXCVAR_GET(shared_memory_hot_compare_verify));
  o.enter_k = shm_hot::SanitizeK(REXCVAR_GET(shared_memory_hot_compare_k));
  o.exit_equal = shm_hot::SanitizeExitEqual(REXCVAR_GET(shared_memory_hot_compare_exit_equal));
  o.max_mb = shm_hot::SanitizeMaxMb(REXCVAR_GET(shared_memory_hot_compare_max_mb));
  o.span = REXCVAR_GET(shared_memory_hot_compare_span);
  if (page_size_log2_ != shm_hot::kPageSizeLog2 || !hot_words_) {
    o.mode = shm_hot::Mode::kOff;
  }
  if (o.mode == shm_hot::Mode::kOn && !SupportsShadowUploads()) {
    o.mode = shm_hot::Mode::kOff;
  }
  const bool changed = !hot_options_latched_ || o.mode != hot_options_.mode ||
                       o.enter_k != hot_options_.enter_k ||
                       o.exit_equal != hot_options_.exit_equal || o.max_mb != hot_options_.max_mb ||
                       o.span != hot_options_.span;
  if (changed) {
    // Exits under the options that were in force (HotExitPage reads them).
    if (o.mode != hot_options_.mode || o.span != hot_options_.span) {
      HotExitAll(shm_hot::ExitReason::kMode);
    }
    if (o.mode != shm_hot::Mode::kOff && !hot_.page_count()) {
      hot_.Reset(kBufferSize >> page_size_log2_);
    }
    if (hot_options_latched_ || o.mode != shm_hot::Mode::kOff) {
      REXGPU_INFO("{}", shm_hot::FormatConfigLine(o, hot_.frame()));
    }
    hot_options_latched_ = true;
  }
  hot_options_ = o;
  hot_mode_shared_.store(uint8_t(o.mode), std::memory_order_relaxed);
  if (o.mode == shm_hot::Mode::kOff) {
    HotDrainDeferred();  // the emulated faults of the pages the switch-off took out
    return;
  }
  ++hot_counters_.frames;
  if (hot_reset_requested_.exchange(false, std::memory_order_relaxed)) {
    HotExitAll(shm_hot::ExitReason::kStale);
  }
  {
    const std::vector<uint32_t> pages = hot_.hot_list();
    for (uint32_t page : pages) {
      if (HotBit(hot_stale_bits_, page)) {
        HotExitPage(page, shm_hot::ExitReason::kStale);
      }
    }
  }
  hot_.AdvanceFrame(o, hot_candidates_);
  hot_.CollectExits(o, hot_exits_);
  for (const auto& exit : hot_exits_) {
    HotExitPage(exit.first, exit.second);
  }
  if (!hot_candidates_.empty()) {
    auto global_lock = global_critical_region_.Acquire();
    for (uint32_t page : hot_candidates_) {
      shm_hot::Refusal refusal;
      if (!HotEligibleLocked(page, &refusal)) {
        ++hot_counters_.refused[uint32_t(refusal)];
        hot_.Taint(page, o.cooldown_refused);
        continue;
      }
      if (hot_.hot_or_pending() >= o.MaxSlots()) {
        const uint32_t victim = hot_.EvictionCandidate(2);
        if (victim == UINT32_MAX) {
          ++hot_counters_.refused[uint32_t(shm_hot::Refusal::kCap)];
          hot_.Taint(page, o.cooldown);
          continue;
        }
        HotExitPage(victim, shm_hot::ExitReason::kBudget);
      }
      hot_.Enter(page);
      HotSetBit(hot_stale_bits_, page, false);
      HotSetBit(hot_faulted_bits_, page, false);
      HotSetBit(hot_bits_, page, true);
      ++hot_counters_.entries;
    }
  }
  hot_total_.store(hot_.hot_or_pending(), std::memory_order_relaxed);
  hot_counters_.hot_page_frames += hot_.hot_count();
  HotDrainDeferred();
}

// ---------------------------------------------------------------------------
// M11 l121 (KI-090): the whole-page lever's parity with the old path, and the
// extended verify (docs/evidence/M11-l121-sdk-hot-compare-fixes-20261122.md).
// ---------------------------------------------------------------------------

bool SharedMemory::HotScaled(uint32_t page_first, uint32_t page_last) const {
  return hot_scaled_probe_ &&
         hot_scaled_probe_(hot_scaled_probe_context_, page_first << page_size_log2_,
                           (page_last - page_first + 1) << page_size_log2_);
}

uint32_t SharedMemory::HotCountRangeWatchesLocked(uint32_t page_first, uint32_t page_last,
                                                  uint32_t* first_watch_page) const {
  // As FireWatches selects them; a range linked into several buckets is
  // counted in the first bucket of the walk that holds it.
  const uint32_t bucket_first = (page_first << page_size_log2_) >> kWatchBucketSizeLog2;
  const uint32_t bucket_last =
      ((page_last << page_size_log2_) + ((1u << page_size_log2_) - 1)) >> kWatchBucketSizeLog2;
  uint32_t count = 0;
  for (uint32_t i = bucket_first; i <= bucket_last && i < kWatchBucketCount; ++i) {
    for (const WatchNode* node = watch_buckets_[i]; node != nullptr;
         node = node->bucket_node_next) {
      const WatchRange* range = node->range;
      if (page_first > range->page_last || page_last < range->page_first) {
        continue;
      }
      const uint32_t range_bucket = (range->page_first << page_size_log2_) >> kWatchBucketSizeLog2;
      if (i != std::max(bucket_first, range_bucket)) {
        continue;
      }
      if (!count) {
        *first_watch_page = range->page_first;
      }
      ++count;
    }
  }
  return count;
}

void SharedMemory::HotEmulateFault(uint32_t page) {
  // F3 (on, whole-page mode): exactly what MemoryInvalidationCallback does for
  // a write fault on the page (the widened invalidation, the global and range
  // watches with invalidated_by_gpu = false), without the protection change:
  // the hot page was never armed, an armed cold neighbour stays armed (its
  // next upload re-validates it; arming an armed page is no call).
  uint32_t page_first = page;
  uint32_t page_last = page;
  uint32_t fired = 0;
  bool cleared = false;
  {
    auto global_lock = global_critical_region_.Acquire();
    WidenInvalidationLocked(page_first, page_last);
    InvalidatePageRangeLocked(page_first, page_last);
    cleared = HotScaled(page_first, page_last);
    hot_counters_.global_fires += global_watches_.size();
    fired = FireWatches(page_first, page_last, false);
  }
  ++hot_counters_.emul_faults;
  hot_counters_.emul_pages += page_last - page_first + 1;
  hot_counters_.emul_tex += fired;
  if (cleared) {
    ++hot_counters_.global_fire_cleared;
    HotBad(shm_hot::BadKind::kGlobalFireCleared, page,
           fmt::format("first=0x{:08X} last=0x{:08X}", page_first << page_size_log2_,
                       ((page_last + 1) << page_size_log2_) - 1));
  }
}

void SharedMemory::HotDrainDeferred() {
  if (hot_emul_deferred_.empty()) {
    return;
  }
  std::vector<uint32_t> pages;
  pages.swap(hot_emul_deferred_);
  for (uint32_t page : pages) {
    HotEmulateFault(page);
  }
  if (hot_emul_deferred_.empty()) {
    pages.clear();
    hot_emul_deferred_.swap(pages);  // keep the capacity
  }
}

void SharedMemory::HotVerifyWouldEmulate(uint32_t page) {
  // Verify: the fire the on mode would make now (whole page: the widened
  // emulated fault; span: the l120 fire for the page alone), against what
  // the old path did.
  uint32_t page_first = page;
  uint32_t page_last = page;
  if (!hot_options_.span) {
    auto global_lock = global_critical_region_.Acquire();
    WidenInvalidationLocked(page_first, page_last);
    ++hot_counters_.emul_faults;
    hot_counters_.emul_pages += page_last - page_first + 1;
  }
  if (HotScaled(page_first, page_last)) {
    ++hot_counters_.global_fire_cleared;
    HotBad(shm_hot::BadKind::kGlobalFireCleared, page,
           fmt::format("first=0x{:08X} last=0x{:08X}", page_first << page_size_log2_,
                       ((page_last + 1) << page_size_log2_) - 1));
  }
  if (!HotBit(hot_covered_bits_, page)) {
    ++hot_counters_.global_fire_extra;
    HotBad(shm_hot::BadKind::kGlobalFireExtra, page,
           fmt::format("compare={} faulted={}", hot_options_.span ? "span" : "page",
                       HotBit(hot_faulted_bits_, page) ? 1 : 0));
  }
}

void SharedMemory::HotResolveFaultRecord(uint32_t page) {
  // Verify: the range watches the old path fired from this page's faults
  // since its shadow, which the lever does not fire (the page compares equal,
  // or span mode).
  if (!hot_words_ || (page >> 6) >= hot_words_) {
    return;
  }
  const uint32_t watches = hot_fault_watches_[page].exchange(0, std::memory_order_relaxed);
  const uint32_t watch_page =
      hot_fault_watch_page_[page].exchange(UINT32_MAX, std::memory_order_relaxed);
  if (!watches) {
    return;
  }
  hot_counters_.tex_watch_missed += watches;
  HotBad(shm_hot::BadKind::kTexWatchMissed, page,
         fmt::format("watches={} watch=0x{:08X} compare={}", watches,
                     watch_page == UINT32_MAX ? 0u : (watch_page << page_size_log2_),
                     hot_options_.span ? "span" : "page"));
}

void SharedMemory::HotClearVerifyRecord(uint32_t page) {
  if (!hot_words_ || (page >> 6) >= hot_words_) {
    return;
  }
  HotSetBit(hot_covered_bits_, page, false);
  HotSetBit(hot_faulted_bits_, page, false);
  hot_fault_watches_[page].store(0, std::memory_order_relaxed);
  hot_fault_watch_page_[page].store(UINT32_MAX, std::memory_order_relaxed);
}

void SharedMemory::HotBad(shm_hot::BadKind kind, uint32_t page, std::string_view detail) {
  uint32_t& lines = hot_bad_kind_lines_[uint32_t(kind)];
  if (lines >= shm_hot::kBadLinesPerSession) {
    return;
  }
  ++lines;
  ++hot_counters_.bad_lines;
  REXGPU_WARN("{}", shm_hot::FormatBadEventLine(hot_counters_.bad_lines, kind, page, detail,
                                                hot_options_.mode, hot_.frame()));
}

void SharedMemory::HotNoteWindowPage(uint32_t page, uint32_t source, uint64_t bytes, bool diff) {
  for (shm_hot::WindowPage& w : hot_window_pages_) {
    if (w.page == page) {
      ++w.requests;
      w.bytes += bytes;
      w.diffs += diff ? 1 : 0;
      return;
    }
  }
  if (hot_window_pages_.size() >= shm_hot::kWindowPages) {
    ++hot_window_more_;
    return;
  }
  shm_hot::WindowPage w;
  w.page = page;
  w.source = uint8_t(source < shm::kSourceCount ? source : 0);
  w.slot = source == uint32_t(RequestSource::kVertex) ? hot_request_slot_ : -1;
  w.requests = 1;
  w.bytes = bytes;
  w.diffs = diff ? 1 : 0;
  hot_window_pages_.push_back(w);
}

void SharedMemory::HotTakeWindowPages(std::vector<shm_hot::WindowPage>& pages, uint64_t* more) {
  pages.clear();
  pages.swap(hot_window_pages_);
  *more = hot_window_more_;
  hot_window_more_ = 0;
}

shm_hot::Counters SharedMemory::HotSnapshot() const {
  shm_hot::Counters c = hot_counters_;
  for (uint32_t t = 0; t < shm_hot::kThreadClassCount; ++t) {
    c.faults_hot[t] = hot_faults_class_[t].load(std::memory_order_relaxed);
  }
  c.stale_marks = hot_stale_marks_.load(std::memory_order_relaxed);
  c.hot_pages = hot_.hot_count();
  c.pending_pages = hot_.pending_count();
  c.shadow_bytes = hot_.shadow_bytes();
  return c;
}
}  // namespace rex::graphics
