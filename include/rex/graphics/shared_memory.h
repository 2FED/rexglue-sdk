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

#include <atomic>
#include <chrono>
#include <cstdint>
#include <memory>
#include <mutex>
#include <string>
#include <string_view>
#include <utility>
#include <vector>

#include <rex/graphics/util/shm_census.h>
#include <rex/graphics/util/shm_hot.h>
#include <rex/memory.h>
#include <rex/perf/perf_split.h>
#include <rex/system/watch_census.h>
#include <rex/thread.h>
#include <rex/thread/mutex.h>

// M11 l119 (shared_memory.cpp): the exact single-range request fast path.
REXCVAR_DECLARE(bool, shared_memory_single_range_fast);
// M11 l120 (a2, shared_memory.cpp): compare-before-copy for hot pages.
REXCVAR_DECLARE(bool, shared_memory_hot_compare);
REXCVAR_DECLARE(bool, shared_memory_hot_compare_verify);
REXCVAR_DECLARE(int32_t, shared_memory_hot_compare_k);
REXCVAR_DECLARE(int32_t, shared_memory_hot_compare_exit_equal);
REXCVAR_DECLARE(int32_t, shared_memory_hot_compare_max_mb);
// M11 l121 (KI-090): true = the l120 span-only compare (A/B).
REXCVAR_DECLARE(bool, shared_memory_hot_compare_span);

namespace rex::graphics {

// Manages memory for unconverted textures, resolve targets, vertex and index
// buffers that can be accessed from shaders with Xenon physical addresses, with
// system page size granularity.
class SharedMemory {
 public:
  // M10-001 (d3d12_perf_split): the command processor sets this while the
  // split is on; only calls on owner_thread_id are timed.
  void SetPerfSplitAccumulator(rex::perf::PerfSplitAccumulator* accumulator,
                               uint32_t owner_thread_id) {
    perf_split_ = accumulator;
    perf_split_thread_id_ = owner_thread_id;
  }

  static constexpr uint32_t kBufferSizeLog2 = 29;
  static constexpr uint32_t kBufferSize = 1 << kBufferSizeLog2;

  // M10 watch census (memory_watch_census): who asked for the data. Set by
  // the caller around RequestRange(s) on the command processor thread;
  // RangeWrittenByGpu is always kGpuWritten.
  enum class RequestSource : uint8_t {
    kOther,
    kVertex,
    kIndex,
    kTexture,
    kResolve,
    kMemexport,
    kGpuWritten,
  };
  static constexpr uint32_t kRequestSourceCount = 7;
  class ScopedRequestSource {
   public:
    ScopedRequestSource(SharedMemory& shared_memory, RequestSource source)
        : shared_memory_(shared_memory),
          previous_(shared_memory.request_source_.load(std::memory_order_relaxed)) {
      shared_memory.request_source_.store(source, std::memory_order_relaxed);
    }
    ~ScopedRequestSource() {
      shared_memory_.request_source_.store(previous_, std::memory_order_relaxed);
    }
    ScopedRequestSource(const ScopedRequestSource&) = delete;
    ScopedRequestSource& operator=(const ScopedRequestSource&) = delete;

   private:
    SharedMemory& shared_memory_;
    RequestSource previous_;
  };

  // M10 watch census, command processor thread: advances the per-block
  // hotness history at each frame end (and follows memory_watch_census).
  void WatchCensusFrameEnd();
  // The fields after "MCLA_WATCH v=1 " for a minute (reset = true) or F10 mark
  // line, or an empty string when the census was off for the whole window.
  std::string WatchCensusReport(std::string_view kind, std::string_view reason, uint64_t frame,
                                bool reset);
  // memory_watch_probes at an F10 mark: the fields of the probe line.
  std::string WatchCensusProbes();

  // M11 l119 (MCLA_SHM v=1): the cumulative shared-memory counters (requests,
  // uploads, invalidations, the memory side's protection calls and faults, the
  // census). Command processor thread (the request counters are its own).
  shm::Counters ShmSnapshot() const;
  // Whether the census (mcla_shm_census) is on, as latched at the last frame
  // end.
  bool ShmCensusOn() const { return shm_census_on_.load(std::memory_order_relaxed); }
  // M11 l120 (a2, util/shm_hot.h): compare-before-copy for hot pages
  // (shared_memory_hot_compare / _verify, latched at the frame end): the
  // cumulative MCLA_SHM_HOT counters and the latched options. Command
  // processor thread.
  shm_hot::Counters HotSnapshot() const;
  const shm_hot::Options& HotOptions() const { return hot_options_; }
  // M11 l121: the first shm_hot::kWindowPages hot pages requested since the
  // last call, and how many more distinct entries did not fit (cleared).
  // Command processor thread.
  void HotTakeWindowPages(std::vector<shm_hot::WindowPage>& pages, uint64_t* more);
  // M11 l121: the vertex fetch slot of the next vertex request (command
  // processor thread; -1: none), for the MCLA_SHM_HOT_PAGES consumer list.
  void SetHotRequestSlot(int32_t slot) { hot_request_slot_ = slot; }
  // M11 l121: whether a range holds scaled-resolve pages (the texture cache
  // registers it while the draw resolution is scaled), for the
  // global_fire_cleared and gpu_exit_after_mark counters. Command processor
  // thread or under the global lock.
  typedef bool (*HotScaledProbe)(void* context, uint32_t start, uint32_t length);
  void SetHotScaledProbe(HotScaledProbe probe, void* context) {
    hot_scaled_probe_context_ = context;
    hot_scaled_probe_ = probe;
  }

  virtual ~SharedMemory();
  // Call in the implementation-specific ClearCache.
  virtual void ClearCache();
  void SetSystemPageBlocksValidWithGpuDataWritten();
  void InvalidateAllPages();

  typedef void (*GlobalWatchCallback)(const std::unique_lock<std::recursive_mutex>& global_lock,
                                      void* context, uint32_t address_first, uint32_t address_last,
                                      bool invalidated_by_gpu);
  typedef void* GlobalWatchHandle;
  // Registers a callback invoked when something is invalidated in the GPU
  // memory copy by the CPU or (if triggered explicitly - such as by a resolve)
  // by the GPU. It will be fired for writes to pages previously requested, but
  // may also be fired regardless of whether it was used by GPU emulation - for
  // example, if the game changes protection level of a memory range containing
  // the watched range.
  //
  // The callback is called within the global critical region.
  GlobalWatchHandle RegisterGlobalWatch(GlobalWatchCallback callback, void* callback_context);
  void UnregisterGlobalWatch(GlobalWatchHandle handle);
  typedef void (*WatchCallback)(const std::unique_lock<std::recursive_mutex>& global_lock,
                                void* context, void* data, uint64_t argument,
                                bool invalidated_by_gpu);
  typedef void* WatchHandle;
  // Registers a callback invoked when the specified memory range is invalidated
  // in the GPU memory copy by the CPU or (if triggered explicitly - such as by
  // a resolve) by the GPU. It will be fired for writes to pages previously
  // requested, but may also be fired regardless of whether it was used by GPU
  // emulation - for example, if the game changes protection level of a memory
  // range containing the watched range.
  //
  // Generally the context is the subsystem pointer (for example, the texture
  // cache), the data is the object (such as a texture), and the argument is
  // additional subsystem/object-specific data (such as whether the range
  // belongs to the base mip level or to the rest of the mips).
  //
  // Called with the global critical region locked. Do NOT watch or unwatch
  // ranges from within it! The watch for the callback is cancelled after the
  // callback - the handle becomes invalid.
  WatchHandle WatchMemoryRange(uint32_t start, uint32_t length, WatchCallback callback,
                               void* callback_context, void* callback_data,
                               uint64_t callback_argument);
  // Unregisters previously registered watched memory range.
  void UnwatchMemoryRange(WatchHandle handle);

  // Checks if the range has been updated, uploads new data if needed and
  // ensures the host GPU memory backing the range are resident. Returns true if
  // the range has been fully updated and is usable.
  bool RequestRanges(const std::pair<uint32_t, uint32_t>* ranges, size_t count);
  bool RequestRange(uint32_t start, uint32_t length);

  // M11 l118: whether every page of [start, start + length) is valid in the
  // active valid-page bitmap, without locking (the scan of the RequestRanges
  // fast path; util/vb_slot_check.h IsPageRangeValidInBitmap). true for length
  // 0; false for a range outside the buffer or when no bitmap is active (the
  // caller then requests the range, which decides). A page invalidated right
  // after the check is the same race the RequestRanges fast path has.
  bool IsRangeValidLockFree(uint32_t start, uint32_t length) const;

  // Marks the range and, if not exact_range, potentially its surroundings
  // (to up to the first GPU-written page, as an access violation exception
  // count optimization) as modified by the CPU, also invalidating GPU-written
  // pages directly in the range.
  std::pair<uint32_t, uint32_t> MemoryInvalidationCallback(uint32_t physical_address_start,
                                                           uint32_t length, bool exact_range);

  // Marks the range as containing GPU-generated data (such as resolves),
  // triggering modification callbacks, making it valid (so pages are not
  // copied from the main memory until they're modified by the CPU) and
  // protecting it. Before writing anything from the GPU side, RequestRange must
  // be called, to make sure, if the GPU writes don't overwrite *everything* in
  // the pages they touch, the CPU data is properly loaded to the unmodified
  // regions in those pages.
  void RangeWrittenByGpu(uint32_t start, uint32_t length);

 protected:
  SharedMemory(memory::Memory& memory);
  // Call in implementation-specific initialization.
  void InitializeCommon();
  void InitializeSparseHostGpuMemory(uint32_t granularity_log2);
  // Call last in implementation-specific shutdown, also callable from the
  // destructor.
  void ShutdownCommon();

  // Sparse allocations are 4 MB, so not too many of them are allocated, but
  // also not to waste too much memory for padding (with 16 MB there's too
  // much).
  static constexpr uint32_t kHostGpuMemoryOptimalSparseAllocationLog2 = 22;
  static_assert(kHostGpuMemoryOptimalSparseAllocationLog2 <= kBufferSizeLog2);
  // M10 upload-ahead (shared_memory_upload_ahead_pages) extends runs inside
  // their 256 KiB block (64 pages of 4 KiB) after EnsureHostGpuMemoryAllocated
  // ran on the unextended ranges: every sparse allocation unit must cover and
  // align to whole blocks.
  static_assert(kHostGpuMemoryOptimalSparseAllocationLog2 >= 6 + 12,
                "the sparse allocation unit must cover a 256 KiB upload-ahead block");

  memory::Memory& memory() const { return memory_; }

  uint32_t page_size_log2() const { return page_size_log2_; }

  uint32_t host_gpu_memory_sparse_granularity_log2() const {
    return host_gpu_memory_sparse_granularity_log2_;
  }

  // Allocations in the host buffer are aligned the same way as in the guest
  // physical memory (for instance, if an allocation is 64 KB, it can represent
  // 0-64 KB, 64-128 KB, 128-192 KB in the guest memory, and so on, but not
  // something like 16-80 KB. This is assumed by the rules for texture data
  // access in the texture cache.
  virtual bool AllocateSparseHostGpuMemoryRange(uint32_t offset_allocations,
                                                uint32_t length_allocations);

  // Mark the memory range as updated and protect it.
  void MakeRangeValid(uint32_t start, uint32_t length, bool written_by_gpu);

  // Uploads a range of host pages - only called if host GPU sparse memory
  // allocation succeeded if needed. While uploading, MakeRangeValid must be
  // called for each successfully uploaded range as early as possible, before
  // the memcpy, to make sure invalidation that happened during the CPU -> GPU
  // memcpy isn't missed (upload_page_ranges is in pages because of this -
  // MakeRangeValid has page granularity). upload_page_ranges are sorted in
  // ascending address order, so front and back can be used to determine the
  // overall bounds of pages to be uploaded.
  virtual bool UploadRanges(
      const std::vector<std::pair<uint32_t, uint32_t>>& upload_page_ranges) = 0;

  // M11 l119 (MCLA_SHM) hooks for the implementation's UploadRanges, valid
  // during the call on the command processor thread: the sampled timing
  // counters (null when this call is not timed) and the census hashing of
  // the uploaded bytes (no-op unless the census is on).
  shm::Counters* ShmUploadTiming() { return shm_upload_timed_ ? &shm_ : nullptr; }
  void ShmHashUploadedPages(uint32_t page_first, uint32_t page_count, const uint8_t* source);
  // The current submission for the census's first-touch stamps (0: none).
  virtual uint64_t ShmCensusSubmission() const { return 0; }
  // M11 l120 (a2): uploads the shadow copies of changed hot pages (pages
  // ascending, sources[i] the 4 KiB shadow of pages[i], i.e. exactly the bytes
  // the host buffer must hold) WITHOUT MakeRangeValid: no valid bit, no arm.
  // Called only when SupportsShadowUploads(); otherwise the on mode is off.
  virtual bool SupportsShadowUploads() const { return false; }
  virtual bool UploadShadowPages(const std::vector<uint32_t>& pages,
                                 const std::vector<const uint8_t*>& sources) {
    return pages.empty() && sources.empty();
  }

  const std::vector<std::pair<uint32_t, uint32_t>>& trace_download_ranges() {
    return trace_download_ranges_;
  }
  uint32_t trace_download_page_count() const { return trace_download_page_count_; }
  // Fills trace_download_ranges() and trace_download_page_count() with
  // GPU-written ranges that need to be downloaded, and also invalidates
  // non-GPU-written ranges so only the needed data - not the all the collected
  // data - will be written in the trace. trace_download_page_count() will be 0
  // if nothing to download.
  void PrepareForTraceDownload();
  // Release memory used for trace download ranges, to be called after
  // downloading or in cases when download is dropped.
  void ReleaseTraceDownloadRanges();

 private:
  memory::Memory& memory_;

  // Log2 of invalidation granularity (the system page size, but the dependency
  // on it is not hard - the access callback takes a range as an argument, and
  // touched pages of the buffer of this size will be invalidated).
  uint32_t page_size_log2_;

  bool EnsureHostGpuMemoryAllocated(uint32_t start, uint32_t length);
  uint32_t host_gpu_memory_sparse_granularity_log2_ = UINT32_MAX;
  std::vector<uint64_t> host_gpu_memory_sparse_allocated_;
  uint32_t host_gpu_memory_sparse_allocations_ = 0;
  uint32_t host_gpu_memory_sparse_used_bytes_ = 0;

  void* memory_invalidation_callback_handle_ = nullptr;
  void* memory_data_provider_handle_ = nullptr;

  // Ranges that need to be uploaded, generated by GetRangesToUpload (a
  // persistently allocated vector).
  std::vector<std::pair<uint32_t, uint32_t>> upload_ranges_;

  rex::perf::PerfSplitAccumulator* perf_split_ = nullptr;
  uint32_t perf_split_thread_id_ = 0;

  // M10 watch census and upload-ahead (shared_memory_upload_ahead_pages).
  // Relaxed atomics: written by the command processor thread, read by any
  // thread that requests or validates ranges.
  std::atomic<RequestSource> request_source_{RequestSource::kOther};
  std::atomic<bool> census_enabled_{false};
  std::atomic<uint32_t> census_thread_id_{0};
  bool CensusCounting() const {
    return census_enabled_.load(std::memory_order_relaxed) &&
           census_thread_id_.load(std::memory_order_relaxed) ==
               rex::thread::current_thread_system_id();
  }
  uint32_t CensusBlockClass(uint32_t page) const;
  struct WatchCensus {
    // Command processor thread only.
    uint64_t requests[kRequestSourceCount] = {};
    uint64_t fast[kRequestSourceCount] = {};
    uint64_t uploads[kRequestSourceCount] = {};
    uint64_t upload_pages[kRequestSourceCount] = {};
    uint64_t valid_calls[kRequestSourceCount] = {};
    uint64_t arm_calls[kRequestSourceCount] = {};
    uint64_t arm_ticks[kRequestSourceCount] = {};
    uint64_t class_requests[memory::watch_census::kHotnessClassCount] = {};
    uint64_t class_fast[memory::watch_census::kHotnessClassCount] = {};
    uint64_t class_uploads[memory::watch_census::kHotnessClassCount] = {};
    uint64_t class_upload_pages[memory::watch_census::kHotnessClassCount] = {};
    uint64_t class_arm_calls[memory::watch_census::kHotnessClassCount] = {};
    uint64_t frames = 0;
    bool active_in_window = false;
    uint64_t base_tsc = 0;
    std::chrono::steady_clock::time_point base_time{};
    memory::watch_census::Snapshot memory_base{};
    // Global critical region.
    uint64_t cpu_faults = 0;
    uint64_t class_faults[memory::watch_census::kHotnessClassCount] = {};
    // history is written only by the command processor thread (swapped in
    // under the lock); other threads read it under the lock.
    std::vector<uint8_t> history;   // per 256 KiB block
    std::vector<uint64_t> faulted;  // per block bit, this frame
    // Command processor thread only: the closed frame's fault bits and the
    // next history, built outside the lock (swapped with the two above).
    std::vector<uint64_t> faulted_closed;
    std::vector<uint8_t> history_next;
    // Step 2 shadow at 16 and 64 pages (upload-ahead off only).
    std::vector<uint64_t> shadow[2];
    uint64_t shadow_saved_uploads[2] = {};
    uint64_t shadow_saved_pages[2] = {};
    uint64_t shadow_saved_arms[2] = {};
    uint64_t shadow_ext_pages[2] = {};
    // Step 2 actual (upload-ahead on).
    uint64_t ahead_extended_runs = 0;
    uint64_t ahead_extra_pages = 0;
    uint64_t ahead_lock_misses = 0;
  };
  WatchCensus census_;

  // M11 l119 (MCLA_SHM). Command processor thread only, except where noted.
  shm::Counters shm_;
  bool shm_upload_timed_ = false;
  bool shm_hashing_ = false;
  uint32_t shm_upload_sample_ = 0;
  // Written under the global lock by any thread (fault and kernel paths).
  std::atomic<uint64_t> shm_inval_calls_{0};
  std::atomic<uint64_t> shm_inval_req_pages_{0};
  std::atomic<uint64_t> shm_inval_pages_{0};
  std::atomic<uint64_t> shm_inval_exact_calls_{0};
  std::atomic<uint64_t> shm_inval_exact_pages_{0};
  std::atomic<uint64_t> shm_hot_faults_{0};
  std::atomic<uint64_t> shm_req_offthread_{0};
  // Census state: allocated when the census is first switched on, never freed
  // before shutdown. history and faulted are read and written under the global
  // lock; touch, gpu and page_hash only by the command processor thread.
  std::atomic<bool> shm_census_on_{false};
  std::vector<uint32_t> shm_touch_;
  std::vector<uint32_t> shm_gpu_;
  std::vector<uint64_t> shm_page_hash_;
  // Per 256 KiB block: the faulted-in-frame bits of the last 8 closed frames.
  // Relaxed atomics so the command processor classifies requests without the
  // lock; advanced under the lock at each frame end.
  std::unique_ptr<std::atomic<uint8_t>[]> shm_history_;
  uint32_t shm_history_blocks_ = 0;
  std::vector<uint64_t> shm_faulted_;  // per block bit, the open frame (global lock)
  void ShmCensusFrameEnd();
  bool ShmHotBlock(uint32_t block) const {
    return block < shm_history_blocks_ &&
           shm::IsHotHistory(shm_history_[block].load(std::memory_order_relaxed));
  }
  void ShmStampPages(std::vector<uint32_t>& stamps, uint32_t start, uint32_t length,
                     uint32_t stamp);
  void ResetCensusWindow(bool clear_lock_counters);
  void ClearCensusShadowsLocked();
  // M11 l120 (a2). hot_, the options and the counters belong to the command
  // processor thread (no lock needed for them). The bitmaps mirror the table
  // for other threads (relaxed atomics): hot_bits_ = hot or pending (written
  // by the command processor only); hot_stale_bits_ = another path made a hot
  // page valid, invalidated it exactly or watched it off the command processor
  // (any thread; the command processor then drops the page); hot_faulted_bits_
  // = a CPU write fault on the page since its shadow (any thread; verify).
  shm_hot::HotPageTable hot_;
  shm_hot::Options hot_options_;
  shm_hot::Counters hot_counters_;
  bool hot_options_latched_ = false;
  std::unique_ptr<std::atomic<uint64_t>[]> hot_bits_;
  std::unique_ptr<std::atomic<uint64_t>[]> hot_stale_bits_;
  std::unique_ptr<std::atomic<uint64_t>[]> hot_faulted_bits_;
  uint32_t hot_words_ = 0;
  std::atomic<uint8_t> hot_mode_shared_{0};
  std::atomic<uint32_t> hot_total_{0};
  std::atomic<bool> hot_reset_requested_{false};
  std::atomic<uint64_t> hot_faults_class_[shm_hot::kThreadClassCount]{};
  std::atomic<uint64_t> hot_stale_marks_{0};
  std::vector<uint32_t> hot_candidates_;
  std::vector<std::pair<uint32_t, shm_hot::ExitReason>> hot_exits_;
  std::vector<uint32_t> hot_copy_pages_;
  std::vector<const uint8_t*> hot_copy_sources_;
  std::vector<uint32_t> hot_changed_pages_;
  std::vector<std::pair<uint32_t, uint32_t>> hot_cold_runs_;
  // M11 l121 (KI-090). hot_shadow_bits_ = hot with a shadow (written by the
  // command processor; read by the fault path). Verify only (any thread under
  // the global lock, read by the command processor): hot_covered_bits_ = a CPU
  // invalidation covered the page since its shadow; hot_fault_watches_ = the
  // range watches the old path fired from write faults on the page since its
  // shadow, hot_fault_watch_page_ = the first page of the first of them.
  std::unique_ptr<std::atomic<uint64_t>[]> hot_shadow_bits_;
  std::unique_ptr<std::atomic<uint64_t>[]> hot_covered_bits_;
  std::unique_ptr<std::atomic<uint32_t>[]> hot_fault_watches_;
  std::unique_ptr<std::atomic<uint32_t>[]> hot_fault_watch_page_;
  // On: hot pages that left with a whole-page difference; their emulated
  // fault is made at the next vertex / index request or frame end (never
  // inside WatchMemoryRange or a texture request).
  std::vector<uint32_t> hot_emul_deferred_;
  std::vector<shm_hot::WindowPage> hot_window_pages_;
  uint64_t hot_window_more_ = 0;
  int32_t hot_request_slot_ = -1;
  uint32_t hot_bad_kind_lines_[shm_hot::kBadKindCount] = {};
  HotScaledProbe hot_scaled_probe_ = nullptr;
  void* hot_scaled_probe_context_ = nullptr;
  // The widening of a non-exact (write-fault) invalidation to the 256 KiB
  // block (stops at GPU-written pages); shared by MemoryInvalidationCallback
  // and the emulated faults. Under the global lock.
  void WidenInvalidationLocked(uint32_t& page_first, uint32_t& page_last) const;
  // Clears the valid and GPU-written bits of the pages (the invalidation
  // itself). Under the global lock.
  void InvalidatePageRangeLocked(uint32_t page_first, uint32_t page_last);
  bool HotScaled(uint32_t page_first, uint32_t page_last) const;
  void HotEmulateFault(uint32_t page);
  void HotVerifyWouldEmulate(uint32_t page);
  void HotResolveFaultRecord(uint32_t page);
  void HotClearVerifyRecord(uint32_t page);
  void HotDrainDeferred();
  void HotNoteWindowPage(uint32_t page, uint32_t source, uint64_t bytes, bool diff);
  void HotBad(shm_hot::BadKind kind, uint32_t page, std::string_view detail);
  uint32_t HotCountRangeWatchesLocked(uint32_t page_first, uint32_t page_last,
                                      uint32_t* first_watch_page) const;
  bool HotBit(const std::unique_ptr<std::atomic<uint64_t>[]>& bits, uint32_t page) const {
    return (page >> 6) < hot_words_ &&
           ((bits[page >> 6].load(std::memory_order_relaxed) >> (page & 63)) & 1) != 0;
  }
  void HotSetBit(const std::unique_ptr<std::atomic<uint64_t>[]>& bits, uint32_t page, bool value);
  bool HotAnyInRange(uint32_t start, uint32_t length) const;
  void HotMarkStaleInRange(uint32_t page_first, uint32_t page_last);
  void HotFrameEnd();
  void HotExitPage(uint32_t page, shm_hot::ExitReason reason);
  void HotExitRange(uint32_t start, uint32_t length, shm_hot::ExitReason reason);
  void HotExitAll(shm_hot::ExitReason reason);
  bool HotEligibleLocked(uint32_t page, shm_hot::Refusal* refusal) const;
  bool HotTakeShadow(uint32_t page, const uint8_t* guest);
  // M11 l121: the compare of one hot page against its shadow: the requested
  // bytes (the l120 span compare) and / or the whole page; `equal` is the one
  // that decides (whole page unless shared_memory_hot_compare_span).
  struct HotCompareResult {
    bool any_span = false;
    bool span_equal = true;
    bool page_equal = true;
    bool equal = true;
    uint32_t span_offset = 0;  // the first requested span in the page
    uint32_t span_length = 0;
    uint32_t span_bytes = 0;  // all requested bytes of the page
  };
  HotCompareResult HotCompare(uint32_t page, const uint8_t* guest,
                              const std::pair<uint32_t, uint32_t>* merged, size_t merged_count,
                              bool need_span, bool need_page);
  void HotSplitAndCompare(const std::pair<uint32_t, uint32_t>* merged, size_t merged_count,
                          uint32_t source);
  void HotVerifyAfterRequest(const std::pair<uint32_t, uint32_t>* merged, size_t merged_count,
                             uint32_t source);
  void HotNoteColdUploads(uint32_t source);
  void HotFireGlobalWatches();
  // Step 2 under the global lock: extends upload_ranges_ in place.
  void ExtendUploadRangesLocked(uint32_t ahead_pages, const uint64_t* valid_flags);
  // Step 2 shadow under the global lock, before the range is marked valid.
  void ShadowUploadAheadLocked(uint32_t page_first, uint32_t page_last, const uint64_t* valid_flags,
                               bool covered[2]);

  // GPU-written memory downloading for traces. <Start address, length>.
  std::vector<std::pair<uint32_t, uint32_t>> trace_download_ranges_;
  uint32_t trace_download_page_count_ = 0;

  // Mutex between the guest memory subsystem and the command processor, to be
  // locked when checking or updating validity of pages/ranges and when firing
  // watches.
  rex::thread::global_critical_region global_critical_region_;

  // ***************************************************************************
  // Things below should be fully protected by global_critical_region.
  // ***************************************************************************

  // Double-buffered valid-page flags for lockless checks in RequestRanges.
  std::vector<uint64_t> valid_buffer_a_;
  std::vector<uint64_t> valid_buffer_b_;
  std::atomic<uint64_t*> active_valid_flags_{nullptr};
  std::atomic<uint64_t*> staging_valid_flags_{nullptr};
  // Subset of valid pages containing data written by the GPU.
  std::vector<uint64_t> system_page_flags_valid_and_gpu_written_;
  // Dirty state tracking for frame-end page-state refresh.
  std::atomic<bool> gpu_written_data_dirty_{false};
  std::atomic<uint32_t> dirty_blocks_{0};
  uint32_t num_system_page_flags_ = 0;

  static std::pair<uint32_t, uint32_t> MemoryInvalidationCallbackThunk(
      void* context_ptr, uint32_t physical_address_start, uint32_t length, bool exact_range);

  struct GlobalWatch {
    GlobalWatchCallback callback;
    void* callback_context;
  };
  std::vector<GlobalWatch*> global_watches_;
  struct WatchNode;
  // Watched range placed by other GPU subsystems.
  struct WatchRange {
    union {
      struct {
        WatchCallback callback;
        void* callback_context;
        void* callback_data;
        uint64_t callback_argument;
        WatchNode* node_first;
        uint32_t page_first;
        uint32_t page_last;
      };
      WatchRange* next_free;
    };
  };
  // Node for faster checking of watches when pages have been written to - all
  // 512 MB are split into smaller equally sized buckets, and then ranges are
  // linearly checked.
  struct WatchNode {
    union {
      struct {
        WatchRange* range;
        // Link to another node of this watched range in the next bucket.
        WatchNode* range_node_next;
        // Links to nodes belonging to other watched ranges in the bucket.
        WatchNode* bucket_node_previous;
        WatchNode* bucket_node_next;
      };
      WatchNode* next_free;
    };
  };
  static constexpr uint32_t kWatchBucketSizeLog2 = 22;
  static constexpr uint32_t kWatchBucketCount = 1 << (kBufferSizeLog2 - kWatchBucketSizeLog2);
  WatchNode* watch_buckets_[kWatchBucketCount] = {};
  // Allocation from pools - taking new WatchRanges and WatchNodes from the free
  // list, and if there are none, creating a pool if the current one is fully
  // used, and linearly allocating from the current pool.
  static constexpr uint32_t kWatchRangePoolSize = 8192;
  static constexpr uint32_t kWatchNodePoolSize = 8192;
  std::vector<WatchRange*> watch_range_pools_;
  std::vector<WatchNode*> watch_node_pools_;
  uint32_t watch_range_current_pool_allocated_ = 0;
  uint32_t watch_node_current_pool_allocated_ = 0;
  WatchRange* watch_range_first_free_ = nullptr;
  WatchNode* watch_node_first_free_ = nullptr;
  // Triggers the watches (global and per-range), removing triggered range
  // watches.
  // M11 l121: returns the number of range-watch callbacks fired.
  uint32_t FireWatches(uint32_t page_first, uint32_t page_last, bool invalidated_by_gpu);
  // Unlinks and frees the range and its nodes. Call this in the global critical
  // region.
  void UnlinkWatchRange(WatchRange* range);
};

}  // namespace rex::graphics
