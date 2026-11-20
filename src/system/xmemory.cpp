/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2020 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 * @modified    MCLA-R, 2026 - M11 l119: unwatched invalidation on guest
 *              protect-to-writable (write or write-combine), decommit and
 *              release (memory_invalidate_unwatched), ported from Xenia Canary
 *              commit aed81ca93a1f3e8dd043107babd33438379f379d "[Memory] Rework
 *              guest access resolution and unwatched invalidation" (the
 *              unwatched-invalidation part; adapted, not copied verbatim):
 *                Copyright 2026 Xenia Canary. All rights reserved.
 *                Released under the BSD license (BSD-3-Clause), see
 *                https://github.com/xenia-canary/xenia-canary/blob/canary_experimental/LICENSE
 */

#include <algorithm>
#include <chrono>
#include <cstring>
#include <utility>

#include <fmt/format.h>

#include <rex/assert.h>
#include <rex/chrono/clock.h>
#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/stream.h>
#include <rex/system/function_dispatcher.h>
#include <rex/perf/perf_split.h>
#include <rex/system/mmio_handler.h>
#include <rex/system/thread_state.h>
#include <rex/system/watch_census.h>
#include <rex/system/xmemory.h>
#include <rex/thread.h>

// TODO(benvanik): move xbox.h out
#include <rex/system/xtypes.h>

REXCVAR_DEFINE_BOOL(protect_zero, true, "Memory", "Protect the zero page from reads and writes")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(protect_on_release, false, "Memory",
                    "Protect released memory to prevent accesses");

REXCVAR_DEFINE_BOOL(scribble_heap, false, "Memory", "Scribble 0xCD into all allocated heap memory");

// M11 l119 M3: port of Xenia Canary aed81ca9 (BSD-3; "[Memory] Rework guest
// access resolution and unwatched invalidation", the unwatched-invalidation
// part).
REXCVAR_DEFINE_BOOL(memory_invalidate_unwatched, true, "Memory",
                    "M11 l119 (correctness, port of Xenia Canary aed81ca9): a guest "
                    "protect-to-writable (write or write-combine), decommit or release of "
                    "physical memory invalidates the GPU copy of the range even when no write "
                    "watch is armed on it (a page made valid while read-only gets no watch). "
                    "false = before l119: only watched ranges, write flag only (A/B)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::memory {

uint32_t get_page_count(uint32_t value, uint32_t page_size, uint32_t page_size_shift) {
  return rex::round_up(value, page_size) >> page_size_shift;
}

/**
 * Memory map:
 * 0x00000000 - 0x3FFFFFFF (1024mb) - virtual 4k pages
 * 0x40000000 - 0x7FFFFFFF (1024mb) - virtual 64k pages
 * 0x80000000 - 0x8BFFFFFF ( 192mb) - xex 64k pages
 * 0x8C000000 - 0x8FFFFFFF (  64mb) - xex 64k pages (encrypted)
 * 0x90000000 - 0x9FFFFFFF ( 256mb) - xex 4k pages
 * 0xA0000000 - 0xBFFFFFFF ( 512mb) - physical 64k pages
 * 0xC0000000 - 0xDFFFFFFF          - physical 16mb pages
 * 0xE0000000 - 0xFFFFFFFF          - physical 4k pages
 *
 * We use the host OS to create an entire addressable range for this. That way
 * we don't have to emulate a TLB. It'd be really cool to pass through page
 * sizes or use madvice to let the OS know what to expect.
 *
 * We create our own heap of committed memory that lives at
 * memory_HEAP_LOW to memory_HEAP_HIGH - all normal user allocations
 * come from there. Since the Xbox has no paging, we know that the size of
 * this heap will never need to be larger than ~512MB (realistically, smaller
 * than that). We place it far away from the XEX data and keep the memory
 * around it uncommitted so that we have some warning if things go astray.
 *
 * For XEX/GPU/etc data we allow placement allocations (base_address != 0) and
 * commit the requested memory as needed. This bypasses the standard heap, but
 * XEXs should never be overwriting anything so that's fine. We can also query
 * for previous commits and assert that we really isn't committing twice.
 *
 * GPU memory is mapped onto the lower 512mb of the virtual 4k range (0).
 * So 0xA0000000 = 0x00000000. A more sophisticated allocator could handle
 * this.
 */

static memory::Memory* active_memory_ = nullptr;

void CrashDump() {
  static std::atomic<int> in_crash_dump(0);
  if (in_crash_dump.fetch_add(1)) {
    // rex::FatalError(
    //     "Hard crash: the memory system crashed while dumping a crash dump.");
    return;
  }
  active_memory_->DumpMap();
  --in_crash_dump;
}

Memory::Memory() {
  tsc_base_ = rex::perf::ReadTsc();
  steady_base_ = std::chrono::steady_clock::now();
  system_page_size_ = uint32_t(rex::memory::page_size());
  system_allocation_granularity_ = uint32_t(rex::memory::allocation_granularity());
  assert_zero(active_memory_);
  active_memory_ = this;
}

Memory::~Memory() {
  assert_true(active_memory_ == this);
  active_memory_ = nullptr;

  // Uninstall the MMIO handler, as we won't be able to service more requests.
  mmio_handler_.reset();

  for (auto invalidation_callback : physical_memory_invalidation_callbacks_) {
    delete invalidation_callback;
  }

  heaps_.v00000000.Dispose();
  heaps_.v40000000.Dispose();
  heaps_.v80000000.Dispose();
  heaps_.v90000000.Dispose();
  heaps_.vA0000000.Dispose();
  heaps_.vC0000000.Dispose();
  heaps_.vE0000000.Dispose();
  heaps_.physical.Dispose();

  // Unmap all views and close mapping.
  ReleaseMappings();
}

void Memory::ReleaseMappings() {
  UnmapViews();
  if (mapping_ != rex::memory::kFileMappingHandleInvalid) {
    rex::memory::CloseFileMappingHandle(mapping_, file_name_);
    mapping_ = rex::memory::kFileMappingHandleInvalid;
  }
  if (physical_mapping_ != rex::memory::kFileMappingHandleInvalid) {
    rex::memory::CloseFileMappingHandle(physical_mapping_, physical_file_name_);
    physical_mapping_ = rex::memory::kFileMappingHandleInvalid;
  }
  mapping_base_ = nullptr;
  virtual_membase_ = nullptr;
  physical_membase_ = nullptr;
}

bool Memory::Initialize() {
  file_name_ = fmt::format("xenia_memory_{}", chrono::Clock::QueryHostTickCount());

  // Create main page file-backed mapping. This is all reserved but
  // uncommitted (so it shouldn't expand page file).
  mapping_ =
      rex::memory::CreateFileMappingHandle(file_name_,
                                           // entire 4gb space + 512mb physical:
                                           0x11FFFFFFF, rex::memory::PageAccess::kReadWrite, false);
  if (mapping_ == rex::memory::kFileMappingHandleInvalid) {
    REXSYS_ERROR("Unable to reserve the 4gb guest address space.");
    assert_always();
    return false;
  }

#if REX_PLATFORM_WIN32
  // Physical RAM was already pre-committed in full below. Use a separate
  // committed section rather than SEC_RESERVE + MEM_COMMIT: in Proton 9.0-4
  // get_committed_size queries wineserver for every SEC_RESERVE protect/query,
  // even for fully committed pages. All physical views still share one
  // backing and retain their independent page protections and write watches.
  // Keep the POSIX view layout unchanged (its E alias may have a 4 KiB offset).
  physical_file_name_ = file_name_;
  physical_file_name_ += "_physical";
  physical_mapping_ = rex::memory::CreateFileMappingHandle(
      physical_file_name_, 0x20000000, rex::memory::PageAccess::kReadWrite, true);
  if (physical_mapping_ == rex::memory::kFileMappingHandleInvalid) {
    REXSYS_ERROR("Unable to commit the 512mb physical backing.");
    ReleaseMappings();
    return false;
  }
#endif

  // Attempt to create our views. This may fail at the first address
  // we pick, so try a few times.
  mapping_base_ = 0;
  for (size_t n = 32; n < 64; n++) {
    auto mapping_base = reinterpret_cast<uint8_t*>(1ull << n);
    int map_result = MapViews(mapping_base);
    if (!map_result) {
      mapping_base_ = mapping_base;
      break;
    }
    if (map_result == 2) {
      // A failed unmap must not be hidden by retrying with stale view pointers.
      break;
    }
  }
  if (!mapping_base_) {
    REXSYS_ERROR("Unable to find a continuous block in the 64bit address space.");
    ReleaseMappings();
    assert_always();
    return false;
  }
  virtual_membase_ = mapping_base_;
  physical_membase_ = mapping_base_ + 0x100000000ull;

  // Prepare virtual heaps.
  heaps_.v00000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestVirtual, 0x00000000,
                              0x40000000, 4096);
  heaps_.v40000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestVirtual, 0x40000000,
                              0x40000000 - 0x01000000, 64 * 1024);
  heaps_.v80000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestXex, 0x80000000,
                              0x10000000, 64 * 1024);
  heaps_.v90000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestXex, 0x90000000,
                              0x10000000, 4096);

  // Prepare physical heaps.
  heaps_.physical.Initialize(this, physical_membase_, memory::HeapType::kGuestPhysical, 0x00000000,
                             0x20000000, 4096);
  heaps_.vA0000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestPhysical, 0xA0000000,
                              0x20000000, 64 * 1024, &heaps_.physical);
  heaps_.vC0000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestPhysical, 0xC0000000,
                              0x20000000, 16 * 1024 * 1024, &heaps_.physical);
  heaps_.vE0000000.Initialize(this, virtual_membase_, memory::HeapType::kGuestPhysical, 0xE0000000,
                              0x1FD00000, 4096, &heaps_.physical);

  // Protect the first and last 64kb of memory.
  heaps_.v00000000.AllocFixed(0x00000000, 0x10000, 0x10000,
                              memory::kMemoryAllocationReserve | memory::kMemoryAllocationCommit,
                              !REXCVAR_GET(protect_zero)
                                  ? memory::kMemoryProtectRead | memory::kMemoryProtectWrite
                                  : memory::kMemoryProtectNoAccess);
  heaps_.physical.AllocFixed(0x1FFF0000, 0x10000, 0x10000, memory::kMemoryAllocationReserve,
                             memory::kMemoryProtectNoAccess);

  // GPU writeback.
  // 0xC... is physical, 0x7F... is virtual. We may need to overlay these.
  heaps_.vC0000000.AllocFixed(0xC0000000, 0x01000000, 32,
                              memory::kMemoryAllocationReserve | memory::kMemoryAllocationCommit,
                              memory::kMemoryProtectRead | memory::kMemoryProtectWrite);

  // Pre-commit the physical memory range so the GPU can access it
  // without page faults. Reference: xenia-canary 5f5be0668.
  rex::memory::AllocFixed(heaps_.physical.TranslateRelative(0), heaps_.physical.heap_size(),
                          rex::memory::AllocationType::kCommit,
                          rex::memory::PageAccess::kReadWrite);

  // Install MMIO handler for physical address translation and MMIO ranges
  mmio_handler_ = runtime::MMIOHandler::Install(
      virtual_membase_, physical_membase_, physical_membase_ + 0x1FFFFFFF, HostToGuestVirtualThunk,
      this, AccessViolationCallbackThunk, this);
  if (!mmio_handler_) {
    REXSYS_ERROR("Unable to install MMIO handlers");
    assert_always();
    return false;
  }
  REXSYS_DEBUG("Installed MMIO handler for physical address translation");

  // ?
  uint32_t unk_phys_alloc;
  heaps_.vA0000000.Alloc(0x340000, 64 * 1024, memory::kMemoryAllocationReserve,
                         memory::kMemoryProtectNoAccess, true, &unk_phys_alloc);

  // Allocate region at start of XEX range. Title 544307D5 explicitly
  // accesses 0x8000001C and expects a specific constant value.
  // Reference: xenia-canary 78f97f8ff.
  uint32_t unknown_xex_range;
  heaps_.v80000000.Alloc(0x40000, 4 * 1024, memory::kMemoryAllocationCommit,
                         memory::kMemoryProtectRead | memory::kMemoryProtectWrite, false,
                         &unknown_xex_range);

  uint32_t value_to_write = rex::byte_swap(uint32_t(0x2a6e3f38));
  std::memcpy(TranslateVirtual(0x80000000 + 0x1C), &value_to_write, sizeof(uint32_t));

  return true;
}

static const struct {
  uint64_t virtual_address_start;
  uint64_t virtual_address_end;
  uint64_t target_address;
} map_info[] = {
    // (1024mb) - virtual 4k pages
    {
        0x00000000,
        0x3FFFFFFF,
        0x0000000000000000ull,
    },
    // (1024mb) - virtual 64k pages (cont)
    {
        0x40000000,
        0x7EFFFFFF,
        0x0000000040000000ull,
    },
    //   (16mb) - GPU writeback + 15mb of XPS?
    {
        0x7F000000,
        0x7FFFFFFF,
        0x0000000100000000ull,
    },
    //  (256mb) - xex 64k pages
    {
        0x80000000,
        0x8FFFFFFF,
        0x0000000080000000ull,
    },
    //  (256mb) - xex 4k pages
    {
        0x90000000,
        0x9FFFFFFF,
        0x0000000080000000ull,
    },
    //  (512mb) - physical 64k pages
    {
        0xA0000000,
        0xBFFFFFFF,
        0x0000000100000000ull,
    },
    //          - physical 16mb pages
    {
        0xC0000000,
        0xDFFFFFFF,
        0x0000000100000000ull,
    },
    //          - physical 4k pages
    {
        0xE0000000,
        0xFFFFFFFF,
        0x0000000100001000ull,
    },
    //          - physical raw
    {
        0x100000000,
        0x11FFFFFFF,
        0x0000000100000000ull,
    },
};
int Memory::MapViews(uint8_t* mapping_base) {
  assert_true(rex::countof(map_info) == rex::countof(views_.all_views));
  // 0xE0000000 4 KB offset is emulated via host_address_offset and on the CPU
  // side if system allocation granularity is bigger than 4 KB.
  uint64_t granularity_mask = ~uint64_t(system_allocation_granularity_ - 1);
  for (size_t n = 0; n < rex::countof(map_info); n++) {
    auto mapping = mapping_;
    uint64_t target_address = map_info[n].target_address;
    if (physical_mapping_ != rex::memory::kFileMappingHandleInvalid &&
        target_address >= 0x100000000ull) {
      mapping = physical_mapping_;
      target_address -= 0x100000000ull;
    }
    views_.all_views[n] = reinterpret_cast<uint8_t*>(rex::memory::MapFileView(
        mapping, mapping_base + map_info[n].virtual_address_start,
        map_info[n].virtual_address_end - map_info[n].virtual_address_start + 1,
        rex::memory::PageAccess::kReadWrite, target_address & granularity_mask));
    if (!views_.all_views[n]) {
      // Failed, so bail and try again.
      return UnmapViews() ? 1 : 2;
    }
  }
  return 0;
}

bool Memory::UnmapViews() {
  bool success = true;
  for (size_t n = 0; n < rex::countof(views_.all_views); n++) {
    if (views_.all_views[n]) {
      size_t length = map_info[n].virtual_address_end - map_info[n].virtual_address_start + 1;
      auto mapping = physical_mapping_ != rex::memory::kFileMappingHandleInvalid &&
                             map_info[n].target_address >= 0x100000000ull
                         ? physical_mapping_
                         : mapping_;
      if (rex::memory::UnmapFileView(mapping, views_.all_views[n], length)) {
        views_.all_views[n] = nullptr;
      } else {
        REXSYS_ERROR("Unable to unmap guest memory view {}.", n);
        success = false;
      }
    }
  }
  return success;
}

void Memory::Reset() {
  heaps_.v00000000.Reset();
  heaps_.v40000000.Reset();
  heaps_.v80000000.Reset();
  heaps_.v90000000.Reset();
  heaps_.physical.Reset();
}

const BaseHeap* Memory::LookupHeap(uint32_t address) const {
  if (address < 0x40000000) {
    return &heaps_.v00000000;
  } else if (address < 0x7F000000) {
    return &heaps_.v40000000;
  } else if (address < 0x80000000) {
    return nullptr;
  } else if (address < 0x90000000) {
    return &heaps_.v80000000;
  } else if (address < 0xA0000000) {
    return &heaps_.v90000000;
  } else if (address < 0xC0000000) {
    return &heaps_.vA0000000;
  } else if (address < 0xE0000000) {
    return &heaps_.vC0000000;
  } else if (address < 0xFFD00000) {
    return &heaps_.vE0000000;
  } else {
    return nullptr;
  }
}

BaseHeap* Memory::LookupHeapByType(bool physical, uint32_t page_size) {
  if (physical) {
    if (page_size <= 4096) {
      return &heaps_.vE0000000;
    } else if (page_size <= 64 * 1024) {
      return &heaps_.vA0000000;
    } else {
      return &heaps_.vC0000000;
    }
  } else {
    if (page_size <= 4096) {
      return &heaps_.v00000000;
    } else {
      return &heaps_.v40000000;
    }
  }
}

VirtualHeap* Memory::GetPhysicalHeap() {
  return &heaps_.physical;
}

uint32_t Memory::HostToGuestVirtual(const void* host_address) const {
  size_t virtual_address =
      reinterpret_cast<size_t>(host_address) - reinterpret_cast<size_t>(virtual_membase_);
  uint32_t vE0000000_host_offset = heaps_.vE0000000.host_address_offset();
  size_t vE0000000_host_base = size_t(heaps_.vE0000000.heap_base()) + vE0000000_host_offset;
  if (virtual_address >= vE0000000_host_base &&
      virtual_address <= (vE0000000_host_base + (heaps_.vE0000000.heap_size() - 1))) {
    virtual_address -= vE0000000_host_offset;
  }
  return uint32_t(virtual_address);
}

uint32_t Memory::HostToGuestVirtualThunk(const void* context, const void* host_address) {
  return reinterpret_cast<const memory::Memory*>(context)->HostToGuestVirtual(host_address);
}

uint32_t Memory::GetPhysicalAddress(uint32_t address) const {
  const BaseHeap* heap = LookupHeap(address);
  if (!heap || heap->heap_type() != memory::HeapType::kGuestPhysical) {
    return UINT32_MAX;
  }
  return static_cast<const PhysicalHeap*>(heap)->GetPhysicalAddress(address);
}

void Memory::Zero(uint32_t address, uint32_t size) {
  std::memset(TranslateVirtual(address), 0, size);
}

void Memory::Fill(uint32_t address, uint32_t size, uint8_t value) {
  std::memset(TranslateVirtual(address), value, size);
}

void Memory::Copy(uint32_t dest, uint32_t src, uint32_t size) {
  uint8_t* pdest = TranslateVirtual(dest);
  const uint8_t* psrc = TranslateVirtual(src);
  std::memcpy(pdest, psrc, size);
}

uint32_t Memory::SearchAligned(uint32_t start, uint32_t end, const uint32_t* values,
                               size_t value_count) {
  assert_true(start <= end);
  auto p = TranslateVirtual<const uint32_t*>(start);
  auto pe = TranslateVirtual<const uint32_t*>(end);
  while (p != pe) {
    if (*p == values[0]) {
      const uint32_t* pc = p + 1;
      size_t matched = 1;
      for (size_t n = 1; n < value_count; n++, pc++) {
        if (*pc != values[n]) {
          break;
        }
        matched++;
      }
      if (matched == value_count) {
        return HostToGuestVirtual(p);
      }
    }
    p++;
  }
  return 0;
}

bool Memory::AddVirtualMappedRange(uint32_t virtual_address, uint32_t mask, uint32_t size,
                                   void* context, runtime::MMIOReadCallback read_callback,
                                   runtime::MMIOWriteCallback write_callback) {
  if (!rex::memory::AllocFixed(TranslateVirtual(virtual_address), size,
                               rex::memory::AllocationType::kCommit,
                               rex::memory::PageAccess::kNoAccess)) {
    REXSYS_ERROR("Unable to map range; commit/protect failed");
    return false;
  }
  return mmio_handler_->RegisterRange(virtual_address, mask, size, context, read_callback,
                                      write_callback);
}

runtime::MMIORange* Memory::LookupVirtualMappedRange(uint32_t virtual_address) {
  return mmio_handler_->LookupRange(virtual_address);
}

runtime::MemoryAccessDiagnosticSnapshot Memory::GetAccessDiagnosticSnapshot() const {
  auto snapshot = mmio_handler_ ? mmio_handler_->GetAccessDiagnosticSnapshot()
                                : runtime::MemoryAccessDiagnosticSnapshot{};
  // M11 l119: microseconds from TSC ticks (not truncated per call).
  const double mhz = TscMhzSinceCreation();
  const auto ticks_us = [mhz](uint64_t ticks) {
    return mhz > 0.0 ? uint64_t(double(ticks) / mhz) : uint64_t(0);
  };
  snapshot.watch_arm_calls = watch_arm_calls_.load(std::memory_order_relaxed);
  snapshot.watch_arm_ticks = watch_arm_ticks_.load(std::memory_order_relaxed);
  snapshot.watch_arm_pages = watch_arm_pages_.load(std::memory_order_relaxed);
  snapshot.watch_arm_us = ticks_us(snapshot.watch_arm_ticks);
  snapshot.watch_arm_lock_wait_us =
      ticks_us(watch_arm_lock_wait_ticks_.load(std::memory_order_relaxed));
  snapshot.watch_disarm_calls = watch_disarm_calls_.load(std::memory_order_relaxed);
  snapshot.watch_disarm_ticks = watch_disarm_ticks_.load(std::memory_order_relaxed);
  snapshot.watch_disarm_pages = watch_disarm_pages_.load(std::memory_order_relaxed);
  snapshot.watch_disarm_us = ticks_us(snapshot.watch_disarm_ticks);
  snapshot.unwatched_invalidation_calls =
      unwatched_invalidation_calls_.load(std::memory_order_relaxed);
  snapshot.unwatched_invalidation_pages =
      unwatched_invalidation_pages_.load(std::memory_order_relaxed);
  snapshot.watch_protect_failures = watch_protect_failures_.load(std::memory_order_relaxed);
  snapshot.watch_arm_gap_splits = watch_arm_gap_splits_.load(std::memory_order_relaxed);
  snapshot.watch_disarm_safe_gap_splits =
      watch_disarm_safe_gap_splits_.load(std::memory_order_relaxed);
  snapshot.watch_disarm_gap_lock_misses =
      watch_disarm_gap_lock_misses_.load(std::memory_order_relaxed);
  return snapshot;
}

double Memory::TscMhzSinceCreation() const {
  const uint64_t ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - steady_base_)
                                   .count());
  return rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_base_, ns);
}

bool Memory::ProtectWatchRange(void* host_address, size_t length, rex::memory::PageAccess access,
                               uint64_t* out_ticks) {
  // Time only actual protection calls, never individual page-loop iterations.
  // M11 l119: TSC only (the steady_clock pair before l119 cost two clock calls
  // per protection call and truncated each call to whole microseconds).
  const uint64_t begin_ticks = rex::perf::ReadTsc();
  const bool protected_range = rex::memory::Protect(host_address, length, access);
  const uint64_t ticks = rex::perf::ReadTsc() - begin_ticks;
  const bool arm = access != rex::memory::PageAccess::kReadWrite;
  const uint64_t pages = length / rex::memory::page_size();
  if (watch_census::Enabled()) {
    watch_census::RecordProtect(arm, pages, ticks);
  }
  if (out_ticks) {
    *out_ticks += ticks;
  }
  (arm ? watch_arm_calls_ : watch_disarm_calls_).fetch_add(1, std::memory_order_relaxed);
  (arm ? watch_arm_ticks_ : watch_disarm_ticks_).fetch_add(ticks, std::memory_order_relaxed);
  (arm ? watch_arm_pages_ : watch_disarm_pages_).fetch_add(pages, std::memory_order_relaxed);
  if (!protected_range) {
    watch_protect_failures_.fetch_add(1, std::memory_order_relaxed);
  }
  return protected_range;
}

bool Memory::AccessViolationCallback(std::unique_lock<std::recursive_mutex> global_lock_locked_once,
                                     void* host_address, bool is_write) {
  // Access via physical_membase_ is special, when need to bypass everything
  // (for instance, for a data provider to actually write the data) so only
  // triggering callbacks on virtual memory regions.
  if (reinterpret_cast<size_t>(host_address) < reinterpret_cast<size_t>(virtual_membase_) ||
      reinterpret_cast<size_t>(host_address) >= reinterpret_cast<size_t>(physical_membase_)) {
    return false;
  }
  // l92 (KI-074): a page armed by the read watch (no access) is restored and
  // the access re-executes; a write to a write-watched page then faults again
  // into the write-watch path below.
  if (read_watch_active_.load(std::memory_order_relaxed) &&
      ReadWatchHandleFault(host_address, is_write)) {
    return true;
  }
  uint32_t virtual_address = HostToGuestVirtual(host_address);
  BaseHeap* heap = LookupHeap(virtual_address);
  if (!heap) {
    return false;
  }
  if (heap->heap_type() != memory::HeapType::kGuestPhysical) {
    return false;
  }

  // Access violation callbacks from the guest are triggered when the global
  // critical region mutex is locked once.
  //
  // Will be rounded to physical page boundaries internally, so just pass 1 as
  // the length - guranteed not to cross page boundaries also.
  auto physical_heap = static_cast<PhysicalHeap*>(heap);
  if (physical_heap->TriggerCallbacks(std::move(global_lock_locked_once), virtual_address, 1,
                                      is_write, false)) {
    return true;
  }

  // Recovery path for stale host protection state in physical memory:
  // if guest metadata says the page is writable but host protection is still
  // read-only / no-access, restore write access and resume execution.
  if (is_write) {
    constexpr uint32_t kWriteProtectMask =
        memory::kMemoryProtectWrite | memory::kMemoryProtectWriteCombine;
    uint32_t guest_protect = 0;
    bool allow_write = false;
    if (heap->QueryProtect(virtual_address, &guest_protect) &&
        (guest_protect & kWriteProtectMask)) {
      allow_write = true;
    } else {
      // If write-watch left current protect stale, trust committed allocation
      // metadata first for this alias.
      HeapAllocationInfo guest_info{};
      if (heap->QueryRegionInfo(virtual_address, &guest_info) &&
          (guest_info.state & memory::kMemoryAllocationCommit) &&
          (guest_info.allocation_protect & kWriteProtectMask)) {
        guest_protect = guest_info.protect;
        allow_write = true;
      } else {
        // Alias-aware fallback: consult canonical 0x00000000 physical heap
        // metadata when this alias has stale tracking.
        uint32_t physical_address = GetPhysicalAddress(virtual_address);
        if (physical_address != UINT32_MAX) {
          uint32_t physical_protect = 0;
          if (heaps_.physical.QueryProtect(physical_address, &physical_protect) &&
              (physical_protect & kWriteProtectMask)) {
            guest_protect = physical_protect;
            allow_write = true;
          } else {
            HeapAllocationInfo physical_info{};
            if (heaps_.physical.QueryRegionInfo(physical_address, &physical_info) &&
                (physical_info.state & memory::kMemoryAllocationCommit) &&
                (physical_info.allocation_protect & kWriteProtectMask)) {
              guest_protect = physical_info.protect;
              allow_write = true;
            }
          }
        }
      }
    }
    if (allow_write) {
      size_t host_page_size = rex::memory::page_size();
      uintptr_t page_base =
          reinterpret_cast<uintptr_t>(host_address) & ~(uintptr_t(host_page_size - 1));
      if (rex::memory::Protect(reinterpret_cast<void*>(page_base), host_page_size,
                               rex::memory::PageAccess::kReadWrite, nullptr)) {
        REXSYS_WARN(
            "Recovered stale physical page protection for guest {:08X} (host {:016X}, "
            "guest_protect {:08X})",
            virtual_address, static_cast<uint64_t>(page_base), guest_protect);
        return true;
      }
    }

    uint32_t current_guest_protect = 0;
    heap->QueryProtect(virtual_address, &current_guest_protect);
    uint32_t physical_address = GetPhysicalAddress(virtual_address);
    uint32_t physical_protect = 0;
    if (physical_address != UINT32_MAX) {
      heaps_.physical.QueryProtect(physical_address, &physical_protect);
    }
    REXSYS_ERROR(
        "Unhandled guest physical write fault: guest={:08X} host={:016X} phys={:08X} "
        "guest_protect={:08X} physical_protect={:08X}",
        virtual_address, static_cast<uint64_t>(reinterpret_cast<uintptr_t>(host_address)),
        physical_address, current_guest_protect, physical_protect);
  }

  return false;
}

bool Memory::AccessViolationCallbackThunk(
    std::unique_lock<std::recursive_mutex> global_lock_locked_once, void* context,
    void* host_address, bool is_write) {
  return reinterpret_cast<memory::Memory*>(context)->AccessViolationCallback(
      std::move(global_lock_locked_once), host_address, is_write);
}

PhysicalHeap* Memory::ReadWatchAlias(uint32_t alias) {
  switch (alias) {
    case 0:
      return &heaps_.vA0000000;
    case 1:
      return &heaps_.vC0000000;
    case 2:
      return &heaps_.vE0000000;
    default:
      return nullptr;
  }
}

void Memory::ReadWatchArmEntry(ReadWatchEntry& entry) {
  std::vector<uint32_t> pages;
  for (uint32_t alias = 0; alias < 3; ++alias) {
    PhysicalHeap* heap = ReadWatchAlias(alias);
    heap->ReadWatchSystemPages(entry.base, entry.length, pages);
    const size_t system_page_size = heap->system_page_size();
    uint32_t run_first = 0;
    uint32_t run_count = 0;
    const auto flush = [&]() {
      if (!run_count) {
        return;
      }
      ++read_watch_counters_.protect_calls;
      if (!rex::memory::Protect(heap->ReadWatchSystemPageHost(run_first),
                                size_t(run_count) * system_page_size,
                                rex::memory::PageAccess::kNoAccess, nullptr)) {
        // The pages keep their (canonical) protection; releasing them later
        // sets the same protection again.
        ++read_watch_counters_.protect_failures;
      }
      run_count = 0;
    };
    // Host protection as VirtualQuery reports it, walked region by region.
    uint8_t* query_begin = nullptr;
    uint8_t* query_end = nullptr;
    rex::memory::PageAccess query_access = rex::memory::PageAccess::kNoAccess;
    for (uint32_t system_page : pages) {
      const uint64_t id = ReadWatchPageId(alias, system_page);
      if (read_watch_pages_.Held(id)) {
        // Already no access for another armed key on the same page.
        flush();
        read_watch_pages_.Acquire(id);
        entry.held.push_back(id);
        ++read_watch_counters_.arm_shared_pages;
        continue;
      }
      const rex::memory::PageAccess canonical = heap->ReadWatchCanonicalAccess(system_page);
      if (canonical == rex::memory::PageAccess::kNoAccess) {
        flush();
        continue;
      }
      uint8_t* host = heap->ReadWatchSystemPageHost(system_page);
      if (host < query_begin || host >= query_end) {
        size_t region_length = system_page_size;
        if (!rex::memory::QueryProtect(host, region_length, query_access)) {
          query_begin = query_end = nullptr;
          flush();
          ++read_watch_counters_.arm_mismatch_pages;
          continue;
        }
        query_begin = host;
        query_end = host + std::max(region_length, system_page_size);
      }
      if (query_access != canonical) {
        // Stale or foreign protection: never touched, never restored.
        flush();
        ++read_watch_counters_.arm_mismatch_pages;
        continue;
      }
      read_watch_pages_.Acquire(id);
      entry.held.push_back(id);
      ++read_watch_counters_.arm_pages;
      if (run_count && run_first + run_count == system_page) {
        ++run_count;
      } else {
        flush();
        run_first = system_page;
        run_count = 1;
      }
    }
    flush();
  }
}

void Memory::ReadWatchDisarmEntry(ReadWatchEntry& entry) {
  std::vector<uint64_t> release;
  release.reserve(entry.held.size());
  for (uint64_t id : entry.held) {
    if (read_watch_pages_.Release(id)) {
      release.push_back(id);
    }
  }
  entry.held.clear();
  std::sort(release.begin(), release.end());
  // Runs of consecutive pages of one alias with the same canonical
  // protection, recomputed now (it may have changed while armed).
  size_t i = 0;
  while (i < release.size()) {
    const uint32_t alias = uint32_t(release[i] >> 32);
    PhysicalHeap* heap = ReadWatchAlias(alias);
    const uint32_t first = uint32_t(release[i]);
    const rex::memory::PageAccess access = heap->ReadWatchCanonicalAccess(first);
    size_t count = 1;
    while (i + count < release.size() && uint32_t(release[i + count] >> 32) == alias &&
           uint32_t(release[i + count]) == first + count &&
           heap->ReadWatchCanonicalAccess(first + uint32_t(count)) == access) {
      ++count;
    }
    ++read_watch_counters_.restore_calls;
    if (!rex::memory::Protect(heap->ReadWatchSystemPageHost(first),
                              count * heap->system_page_size(), access, nullptr)) {
      ++read_watch_counters_.protect_failures;
    }
    i += count;
  }
}

void Memory::ReadWatchDeliver(uint64_t key, uint32_t physical_address, uint32_t length,
                              bool arm_allowed) {
  if (!length) {
    return;
  }
  auto lock = global_critical_region_.Acquire();
  read_watch_active_.store(true, std::memory_order_relaxed);
  ++read_watch_counters_.deliveries;
  ReadWatchEntry* entry = read_watch_registry_.GetOrAdd(key, physical_address, length);
  if (!entry) {
    ++read_watch_counters_.full;
    return;
  }
  const uint64_t frame = read_watch_frame_.load(std::memory_order_relaxed);
  const uint64_t submission = read_watch_submission_.load(std::memory_order_relaxed);
  switch (ReadWatchOnDeliver(entry->state, frame, submission, arm_allowed)) {
    case ReadWatchDeliverAction::kArm:
      ++read_watch_counters_.arms;
      ReadWatchArmEntry(*entry);
      if (entry->held.empty()) {
        // Nothing could be protected: try again on the next delivery.
        entry->state.armed = false;
      }
      break;
    case ReadWatchDeliverAction::kRefresh: {
      ++read_watch_counters_.refreshes;
      // A write-watch change may have replaced the no access of a page; then
      // arm the key again (one query per refresh).
      if (!entry->held.empty()) {
        const uint64_t id = entry->held.front();
        PhysicalHeap* heap = ReadWatchAlias(uint32_t(id >> 32));
        size_t region_length = heap->system_page_size();
        rex::memory::PageAccess access;
        if (rex::memory::QueryProtect(heap->ReadWatchSystemPageHost(uint32_t(id)), region_length,
                                      access) &&
            access != rex::memory::PageAccess::kNoAccess) {
          ReadWatchDisarmEntry(*entry);
          ReadWatchArmEntry(*entry);
          if (entry->held.empty()) {
            entry->state.armed = false;
          }
        }
      }
      break;
    }
    case ReadWatchDeliverAction::kSuppressed:
      ++read_watch_counters_.suppressed;
      break;
  }
}

bool Memory::ReadWatchHandleFault(void* host_address, bool is_write) {
  if (reinterpret_cast<size_t>(host_address) < reinterpret_cast<size_t>(virtual_membase_) ||
      reinterpret_cast<size_t>(host_address) >= reinterpret_cast<size_t>(physical_membase_)) {
    return false;
  }
  const uint32_t virtual_address = HostToGuestVirtual(host_address);
  BaseHeap* base_heap = LookupHeap(virtual_address);
  if (!base_heap || base_heap->heap_type() != memory::HeapType::kGuestPhysical) {
    return false;
  }
  uint32_t alias = UINT32_MAX;
  for (uint32_t a = 0; a < 3; ++a) {
    if (ReadWatchAlias(a) == base_heap) {
      alias = a;
    }
  }
  if (alias == UINT32_MAX) {
    return false;
  }
  PhysicalHeap* heap = ReadWatchAlias(alias);
  const uintptr_t host_base = reinterpret_cast<uintptr_t>(heap->ReadWatchSystemPageHost(0));
  const uintptr_t host = reinterpret_cast<uintptr_t>(host_address);
  if (host < host_base) {
    return false;
  }
  const uint64_t id =
      ReadWatchPageId(alias, uint32_t((host - host_base) / heap->system_page_size()));
  if (!read_watch_pages_.Held(id)) {
    return false;
  }
  const uint32_t physical = heap->GetPhysicalAddress(virtual_address);
  std::vector<size_t> holders;
  size_t hit = SIZE_MAX;
  for (size_t i = 0; i < read_watch_registry_.size(); ++i) {
    const ReadWatchEntry& e = read_watch_registry_.at(i);
    if (!e.state.armed || std::find(e.held.begin(), e.held.end(), id) == e.held.end()) {
      continue;
    }
    holders.push_back(i);
    if (hit == SIZE_MAX && e.ContainsPhysical(physical)) {
      hit = i;
    }
  }
  if (holders.empty()) {
    // Held without an armed holder (cannot happen): give the page back.
    ReadWatchEntry orphan;
    orphan.held.push_back(id);
    read_watch_pages_.Acquire(id);
    ReadWatchDisarmEntry(orphan);
    return true;
  }
  const bool in_range = hit != SIZE_MAX;
  if (!in_range) {
    hit = holders.front();
  }
  ReadWatchHit record;
  {
    const ReadWatchEntry& e = read_watch_registry_.at(hit);
    record.key = e.key;
    record.deliver_frame = e.state.frame;
    record.deliver_submission = e.state.submission;
  }
  record.fault_guest = virtual_address;
  record.fault_physical = physical;
  record.is_write = is_write;
  record.in_range = in_range;
  record.collateral = uint32_t(holders.size() - 1);
  record.host_pc = runtime::MMIOHandler::CurrentFaultPc();
  if (runtime::ThreadState* thread_state = runtime::ThreadState::Get()) {
    record.guest_lr = thread_state->context()->lr;
    record.guest_thread = thread_state->thread_id();
  }
  record.host_thread = rex::thread::current_thread_system_id();
  record.fault_frame = read_watch_frame_.load(std::memory_order_relaxed);
  record.fault_submission = read_watch_submission_.load(std::memory_order_relaxed);
  for (size_t i : holders) {
    ReadWatchEntry& e = read_watch_registry_.at(i);
    ReadWatchOnFault(e.state);
    ReadWatchDisarmEntry(e);
  }
  ++read_watch_counters_.faults;
  read_watch_counters_.write_faults += is_write ? 1 : 0;
  read_watch_counters_.collateral += holders.size() - 1;
  if (read_watch_hits_.size() < kReadWatchHitRing) {
    read_watch_hits_.push_back(record);
  } else {
    ++read_watch_counters_.hits_dropped;
  }
  return true;
}

void Memory::ReadWatchDisarmAll() {
  auto lock = global_critical_region_.Acquire();
  for (size_t i = 0; i < read_watch_registry_.size(); ++i) {
    ReadWatchEntry& e = read_watch_registry_.at(i);
    if (e.state.armed) {
      e.state.armed = false;
      ReadWatchDisarmEntry(e);
    }
  }
  read_watch_registry_.Clear();
  read_watch_pages_.Clear();
  read_watch_active_.store(false, std::memory_order_relaxed);
}

size_t Memory::ReadWatchTakeHits(std::vector<ReadWatchHit>& out) {
  auto lock = global_critical_region_.Acquire();
  const size_t count = read_watch_hits_.size();
  out.insert(out.end(), read_watch_hits_.begin(), read_watch_hits_.end());
  read_watch_hits_.clear();
  return count;
}

ReadWatchCounters Memory::ReadWatchTakeCounters() {
  auto lock = global_critical_region_.Acquire();
  ReadWatchCounters counters = read_watch_counters_;
  read_watch_counters_ = {};
  return counters;
}

size_t Memory::ReadWatchArmedKeys() {
  auto lock = global_critical_region_.Acquire();
  return read_watch_registry_.armed_count();
}

bool Memory::NearestGuestFunction(uint64_t host_address, uint32_t* guest_function,
                                  uint64_t* host_offset) {
  std::lock_guard<std::mutex> lock(nearest_function_mutex_);
  if (!nearest_function_built_) {
    nearest_function_built_ = true;
    std::vector<FunctionTableEntry> tables;
    {
      std::lock_guard<std::mutex> tables_lock(function_tables_mutex_);
      tables = function_tables_;
    }
    for (const FunctionTableEntry& table : tables) {
      for (uint32_t offset = 0; offset < table.code_size; offset += 4) {
        PPCFunc* host = *TranslateVirtual<PPCFunc**>(table.table_base + offset * 2);
        if (host) {
          nearest_function_map_.emplace_back(uint64_t(reinterpret_cast<uintptr_t>(host)),
                                             table.code_base + offset);
        }
      }
    }
    // Lowest guest address first among equal host starts (folded code).
    std::sort(nearest_function_map_.begin(), nearest_function_map_.end());
    if (!nearest_function_map_.empty()) {
      nearest_function_host_min_ = nearest_function_map_.front().first;
      nearest_function_host_max_ = nearest_function_map_.back().first;
    }
  }
  // At most 1 MiB past the last function start (a host address in another
  // module is not attributed).
  if (nearest_function_map_.empty() || host_address < nearest_function_host_min_ ||
      host_address > nearest_function_host_max_ + (1u << 20)) {
    return false;
  }
  auto it = std::upper_bound(nearest_function_map_.begin(), nearest_function_map_.end(),
                             std::pair<uint64_t, uint32_t>(host_address, UINT32_MAX));
  --it;
  // Step back to the first entry with this host start (lowest guest).
  while (it != nearest_function_map_.begin() && std::prev(it)->first == it->first) {
    --it;
  }
  *guest_function = it->second;
  *host_offset = host_address - it->first;
  return true;
}

bool Memory::TriggerPhysicalMemoryCallbacks(
    std::unique_lock<std::recursive_mutex> global_lock_locked_once, uint32_t virtual_address,
    uint32_t length, bool is_write, bool unwatch_exact_range, bool unprotect) {
  BaseHeap* heap = LookupHeap(virtual_address);
  if (!heap) {
    return false;
  }
  if (heap->heap_type() == memory::HeapType::kGuestPhysical) {
    auto physical_heap = static_cast<PhysicalHeap*>(heap);
    return physical_heap->TriggerCallbacks(std::move(global_lock_locked_once), virtual_address,
                                           length, is_write, unwatch_exact_range, unprotect);
  }
  return false;
}

void* Memory::RegisterPhysicalMemoryInvalidationCallback(
    PhysicalMemoryInvalidationCallback callback, void* callback_context) {
  auto entry = new std::pair<PhysicalMemoryInvalidationCallback, void*>(callback, callback_context);
  auto lock = global_critical_region_.Acquire();
  physical_memory_invalidation_callbacks_.push_back(entry);
  return entry;
}

void Memory::UnregisterPhysicalMemoryInvalidationCallback(void* callback_handle) {
  auto entry =
      reinterpret_cast<std::pair<PhysicalMemoryInvalidationCallback, void*>*>(callback_handle);
  {
    auto lock = global_critical_region_.Acquire();
    auto it = std::find(physical_memory_invalidation_callbacks_.begin(),
                        physical_memory_invalidation_callbacks_.end(), entry);
    assert_true(it != physical_memory_invalidation_callbacks_.end());
    if (it != physical_memory_invalidation_callbacks_.end()) {
      physical_memory_invalidation_callbacks_.erase(it);
    }
  }
  delete entry;
}

void Memory::EnablePhysicalMemoryAccessCallbacks(uint32_t physical_address, uint32_t length,
                                                 bool enable_invalidation_notifications,
                                                 bool enable_data_providers,
                                                 WatchArmResult* result) {
  heaps_.vA0000000.EnableAccessCallbacks(
      physical_address, length, enable_invalidation_notifications, enable_data_providers, result);
  heaps_.vC0000000.EnableAccessCallbacks(
      physical_address, length, enable_invalidation_notifications, enable_data_providers, result);
  heaps_.vE0000000.EnableAccessCallbacks(
      physical_address, length, enable_invalidation_notifications, enable_data_providers, result);
}

bool Memory::TryQueryPhysicalWritablePages(uint32_t physical_address, uint32_t page_count,
                                           uint64_t* out_mask) {
  return heaps_.physical.TryQueryWritablePages(physical_address, page_count, out_mask);
}

uint32_t Memory::SystemHeapAlloc(uint32_t size, uint32_t alignment, uint32_t system_heap_flags) {
  // TODO(benvanik): lightweight pool.
  bool is_physical = !!(system_heap_flags & memory::kSystemHeapPhysical);
  auto heap = LookupHeapByType(is_physical, 4096);
  uint32_t address;
  if (!heap->AllocSystemHeap(
          size, alignment, memory::kMemoryAllocationReserve | memory::kMemoryAllocationCommit,
          memory::kMemoryProtectRead | memory::kMemoryProtectWrite, false, &address)) {
    return 0;
  }
  Zero(address, size);
  return address;
}

void Memory::SystemHeapFree(uint32_t address, uint32_t* out_region_size) {
  if (!address) {
    return;
  }
  // TODO(benvanik): lightweight pool.
  auto heap = LookupHeap(address);
  heap->Release(address, out_region_size);
}

void Memory::GetHeapsPageStatsSummary(const BaseHeap* const* provided_heaps, size_t heaps_count,
                                      uint32_t& unreserved_pages, uint32_t& reserved_pages,
                                      uint32_t& used_pages, uint32_t& reserved_bytes) {
  // Heap array is fixed after init; page counts are approximate statistics.
  for (size_t i = 0; i < heaps_count; i++) {
    const BaseHeap* heap = provided_heaps[i];
    uint32_t heap_unreserved = heap->unreserved_page_count();
    uint32_t heap_reserved = heap->reserved_page_count();

    unreserved_pages += heap_unreserved;
    reserved_pages += heap_reserved;
    used_pages += ((heap->total_page_count() - heap_unreserved) * heap->page_size()) / 4096;
    reserved_bytes += heap_reserved * heap->page_size();
  }
}

void Memory::DumpMap() {
  REXSYS_ERROR("==================================================================");
  REXSYS_ERROR("Memory Dump");
  REXSYS_ERROR("==================================================================");
  REXSYS_ERROR("               System Page Size: {0} ({0:08X})", system_page_size_);
  REXSYS_ERROR("  System Allocation Granularity: {0} ({0:08X})", system_allocation_granularity_);
  REXSYS_ERROR("                Virtual Membase: {}", fmt::ptr(virtual_membase_));
  REXSYS_ERROR("               Physical Membase: {}", fmt::ptr(physical_membase_));
  REXSYS_ERROR("");
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("Virtual Heaps");
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("");
  heaps_.v00000000.DumpMap();
  heaps_.v40000000.DumpMap();
  heaps_.v80000000.DumpMap();
  heaps_.v90000000.DumpMap();
  REXSYS_ERROR("");
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("Physical Heaps");
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("");
  heaps_.physical.DumpMap();
  heaps_.vA0000000.DumpMap();
  heaps_.vC0000000.DumpMap();
  heaps_.vE0000000.DumpMap();
  REXSYS_ERROR("");
}

bool Memory::Save(stream::ByteStream* stream) {
  REXSYS_DEBUG("Serializing memory...");
  heaps_.v00000000.Save(stream);
  heaps_.v40000000.Save(stream);
  heaps_.v80000000.Save(stream);
  heaps_.v90000000.Save(stream);
  heaps_.physical.Save(stream);

  return true;
}

bool Memory::Restore(stream::ByteStream* stream) {
  REXSYS_DEBUG("Restoring memory...");
  heaps_.v00000000.Restore(stream);
  heaps_.v40000000.Restore(stream);
  heaps_.v80000000.Restore(stream);
  heaps_.v90000000.Restore(stream);
  heaps_.physical.Restore(stream);

  return true;
}

//=============================================================================
// Recompiled Code Function Table
//=============================================================================

bool Memory::InitializeFunctionTable(uint32_t code_base, uint32_t code_size, uint32_t image_base,
                                     uint32_t image_size) {
  constexpr uint32_t kThunkReserveSize = runtime::FunctionDispatcher::kThunkReserveSize;
  uint32_t table_base = image_base + image_size;
  uint32_t table_size = (code_size + kThunkReserveSize) * 2;

  REXSYS_DEBUG(
      "Initializing function table at {:08X}, size {:08X} for code {:08X}-{:08X} "
      "(+{:08X} thunk reserve)",
      table_base, table_size, code_base, code_base + code_size, kThunkReserveSize);

  if (!heaps_.v80000000.AllocFixed(
          table_base, table_size, 0x10000,
          memory::kMemoryAllocationReserve | memory::kMemoryAllocationCommit,
          memory::kMemoryProtectRead | memory::kMemoryProtectWrite)) {
    REXSYS_ERROR("Failed to allocate function table at {:08X}", table_base);
    return false;
  }

  Zero(table_base, table_size);

  std::lock_guard lock(function_tables_mutex_);
  function_tables_.push_back({
      .table_base = table_base,
      .code_base = code_base,
      .code_size = code_size,
      .thunk_reserve = kThunkReserveSize,
  });

  return true;
}

bool Memory::DestroyFunctionTable(uint32_t code_base) {
  uint32_t table_base = 0;
  uint32_t table_size = 0;
  uint32_t logged_code_base = 0;
  uint32_t logged_code_size = 0;
  {
    std::lock_guard lock(function_tables_mutex_);
    auto it = std::find_if(
        function_tables_.begin(), function_tables_.end(),
        [code_base](const FunctionTableEntry& entry) { return entry.code_base == code_base; });
    if (it == function_tables_.end()) {
      return false;
    }
    table_base = it->table_base;
    table_size = (it->code_size + it->thunk_reserve) * 2;
    logged_code_base = it->code_base;
    logged_code_size = it->code_size;
    function_tables_.erase(it);
  }

  REXSYS_DEBUG("Destroying function table at {:08X}, size {:08X} for code {:08X}-{:08X}",
               table_base, table_size, logged_code_base, logged_code_base + logged_code_size);

  heaps_.v80000000.Release(table_base);
  return true;
}

bool Memory::SetFunction(uint32_t guest_address, PPCFunc* host_function) {
  uint32_t table_address = 0;
  {
    std::lock_guard lock(function_tables_mutex_);
    for (const auto& entry : function_tables_) {
      uint32_t range_end = entry.code_base + entry.code_size + entry.thunk_reserve;
      if (guest_address >= entry.code_base && guest_address < range_end) {
        uint64_t offset = (uint64_t(guest_address) - entry.code_base) * 2;
        table_address = entry.table_base + uint32_t(offset);
        break;
      }
    }
  }
  if (!table_address) {
    return false;
  }
  auto* slot = TranslateVirtual<PPCFunc**>(table_address);
  *slot = host_function;
  return true;
}

bool Memory::HasAnyFunctionTable() const {
  std::lock_guard lock(function_tables_mutex_);
  return !function_tables_.empty();
}

rex::memory::PageAccess ToPageAccess(uint32_t protect) {
  bool is_writable =
      (protect & memory::kMemoryProtectWrite) || (protect & memory::kMemoryProtectWriteCombine);

  if ((protect & memory::kMemoryProtectRead) && !is_writable) {
    return rex::memory::PageAccess::kReadOnly;
  } else if ((protect & memory::kMemoryProtectRead) && is_writable) {
    return rex::memory::PageAccess::kReadWrite;
  } else {
    return rex::memory::PageAccess::kNoAccess;
  }
}

uint32_t FromPageAccess(rex::memory::PageAccess protect) {
  switch (protect) {
    case memory::PageAccess::kNoAccess:
      return memory::kMemoryProtectNoAccess;
    case memory::PageAccess::kReadOnly:
      return memory::kMemoryProtectRead;
    case memory::PageAccess::kReadWrite:
      return memory::kMemoryProtectRead | memory::kMemoryProtectWrite;
    case memory::PageAccess::kExecuteReadOnly:
      // Guest memory cannot be executable - this should never happen :)
      assert_always();
      return memory::kMemoryProtectRead;
    case memory::PageAccess::kExecuteReadWrite:
      // Guest memory cannot be executable - this should never happen :)
      assert_always();
      return memory::kMemoryProtectRead | memory::kMemoryProtectWrite;
  }

  return memory::kMemoryProtectNoAccess;
}

BaseHeap::BaseHeap() : membase_(nullptr), heap_base_(0), heap_size_(0), page_size_(0) {}

BaseHeap::~BaseHeap() = default;

void BaseHeap::Initialize(memory::Memory* memory, uint8_t* membase, HeapType heap_type,
                          uint32_t heap_base, uint32_t heap_size, uint32_t page_size,
                          uint32_t host_address_offset) {
  memory_ = memory;
  membase_ = membase;
  heap_type_ = heap_type;
  heap_base_ = heap_base;
  heap_size_ = heap_size;
  page_size_ = page_size;
  assert_true(rex::is_pow2(page_size_));
  page_size_shift_ = rex::log2_floor(page_size_);
  host_address_offset_ = host_address_offset;
  page_table_.resize(heap_size / page_size);
  unreserved_page_count_ = uint32_t(page_table_.size());
}

void BaseHeap::Dispose() {
  // Walk table and release all regions.
  for (uint32_t page_number = 0; page_number < page_table_.size(); ++page_number) {
    auto& page_entry = page_table_[page_number];
    if (page_entry.state) {
      rex::memory::DeallocFixed(TranslateRelative(page_number << page_size_shift_), 0,
                                rex::memory::DeallocationType::kRelease);
      page_number += page_entry.region_page_count;
    }
  }
}

void BaseHeap::DumpMap() {
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("Heap: {:08X}-{:08X}", heap_base_, heap_base_ + (heap_size_ - 1));
  REXSYS_ERROR("------------------------------------------------------------------");
  REXSYS_ERROR("            Heap Base: {:08X}", heap_base_);
  REXSYS_ERROR("            Heap Size: {0} ({0:08X})", heap_size_);
  REXSYS_ERROR("            Page Size: {0} ({0:08X})", page_size_);
  REXSYS_ERROR("           Page Count: {}", page_table_.size());
  REXSYS_ERROR("  Host Address Offset: {0} ({0:08X})", host_address_offset_);
  bool is_empty_span = false;
  uint32_t empty_span_start = 0;
  for (uint32_t i = 0; i < uint32_t(page_table_.size()); ++i) {
    auto& page = page_table_[i];
    if (!page.state) {
      if (!is_empty_span) {
        is_empty_span = true;
        empty_span_start = i;
      }
      continue;
    }
    if (is_empty_span) {
      REXSYS_ERROR("  {:08X}-{:08X} {:6d}p {:10d}b unreserved",
                   heap_base_ + (empty_span_start << page_size_shift_),
                   heap_base_ + (i << page_size_shift_), i - empty_span_start,
                   (i - empty_span_start) << page_size_shift_);
      is_empty_span = false;
    }
    const char* state_name = "   ";
    if (page.state & memory::kMemoryAllocationCommit) {
      state_name = "COM";
    } else if (page.state & memory::kMemoryAllocationReserve) {
      state_name = "RES";
    }
    char access_r = (page.current_protect & memory::kMemoryProtectRead) ? 'R' : ' ';
    char access_w = (page.current_protect & memory::kMemoryProtectWrite) ? 'W' : ' ';
    uint32_t region_pages = page.region_page_count;
    REXSYS_ERROR("  {:08X}-{:08X} {:6d}p {:10d}b {} {}{}", heap_base_ + (i << page_size_shift_),
                 heap_base_ + ((i + region_pages) << page_size_shift_), region_pages,
                 region_pages << page_size_shift_, state_name, access_r, access_w);
    i += region_pages - 1;
  }
  if (is_empty_span) {
    REXSYS_ERROR("  {:08X}-{:08X} - {} unreserved pages)",
                 heap_base_ + (empty_span_start << page_size_shift_), heap_base_ + (heap_size_ - 1),
                 page_table_.size() - empty_span_start);
  }
}

uint32_t BaseHeap::GetTotalPageCount() {
  return uint32_t(page_table_.size());
}

uint32_t BaseHeap::GetUnreservedPageCount() {
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
  uint32_t count = 0;
  bool is_empty_span = false;
  uint32_t empty_span_start = 0;
  uint32_t size = uint32_t(page_table_.size());
  for (uint32_t i = 0; i < size; ++i) {
    auto& page = page_table_[i];
    if (!page.state) {
      if (!is_empty_span) {
        is_empty_span = true;
        empty_span_start = i;
      }
      continue;
    }
    if (is_empty_span) {
      is_empty_span = false;
      count += i - empty_span_start;
    }
    i += page.region_page_count - 1;
  }
  if (is_empty_span) {
    count += size - empty_span_start;
  }
  return count;
}

bool BaseHeap::Save(stream::ByteStream* stream) {
  REXSYS_DEBUG("Heap {:08X}-{:08X}", heap_base_, heap_base_ + (heap_size_ - 1));

  for (size_t i = 0; i < page_table_.size(); i++) {
    auto& page = page_table_[i];
    stream->Write(page.qword);
    if (!page.state) {
      // Unallocated.
      continue;
    }

    // TODO(DrChat): write compressed with snappy.
    if (page.state & memory::kMemoryAllocationCommit) {
      void* addr = TranslateRelative(i << page_size_shift_);

      memory::PageAccess old_access;
      memory::Protect(addr, page_size_, memory::PageAccess::kReadWrite, &old_access);

      stream->Write(addr, page_size_);

      memory::Protect(addr, page_size_, old_access, nullptr);
    }
  }

  return true;
}

bool BaseHeap::Restore(stream::ByteStream* stream) {
  REXSYS_DEBUG("Heap {:08X}-{:08X}", heap_base_, heap_base_ + (heap_size_ - 1));

  for (size_t i = 0; i < page_table_.size(); i++) {
    auto& page = page_table_[i];
    page.qword = stream->Read<uint64_t>();
    if (!page.state) {
      // Unallocated.
      continue;
    }

    memory::PageAccess page_access = memory::PageAccess::kNoAccess;
    if ((page.current_protect & memory::kMemoryProtectRead) &&
        (page.current_protect & memory::kMemoryProtectWrite)) {
      page_access = memory::PageAccess::kReadWrite;
    } else if (page.current_protect & memory::kMemoryProtectRead) {
      page_access = memory::PageAccess::kReadOnly;
    }

    // Commit the memory if it isn't already. We do not need to reserve any
    // memory, as the mapping has already taken care of that.
    if (page.state & memory::kMemoryAllocationCommit) {
      rex::memory::AllocFixed(TranslateRelative(i << page_size_shift_), page_size_,
                              memory::AllocationType::kCommit, memory::PageAccess::kReadWrite);
    }

    // Now read into memory. We'll set R/W protection first, then set the
    // protection back to its previous state.
    // TODO(DrChat): read compressed with snappy.
    if (page.state & memory::kMemoryAllocationCommit) {
      void* addr = TranslateRelative(i << page_size_shift_);
      rex::memory::Protect(addr, page_size_, memory::PageAccess::kReadWrite, nullptr);

      stream->Read(addr, page_size_);

      rex::memory::Protect(addr, page_size_, page_access, nullptr);
    }
  }

  return true;
}

void BaseHeap::Reset() {
  // TODO(DrChat): protect pages.
  std::memset(page_table_.data(), 0, sizeof(PageEntry) * page_table_.size());
  // TODO(Triang3l): Remove access callbacks from pages if this is a physical
  // memory heap.
}

bool BaseHeap::Alloc(uint32_t size, uint32_t alignment, uint32_t allocation_type, uint32_t protect,
                     bool top_down, uint32_t* out_address) {
  *out_address = 0;
  size = rex::round_up(size, page_size_);
  alignment = rex::round_up(alignment, page_size_);

  // Reserve address space at the top for thread stacks.
  // 0x3XXXXXXX is for system threads, 0x7XXXXXXX is for title threads.
  uint32_t heap_virtual_guest_offset = 0;
  if (heap_type_ == memory::HeapType::kGuestVirtual) {
    heap_virtual_guest_offset = 0x10000000;
    if (page_size_ == 0x10000) {
      heap_virtual_guest_offset = 0x0F000000;
    }
  }

  uint32_t low_address = heap_base_;
  uint32_t high_address = heap_base_ + (heap_size_ - 1) - heap_virtual_guest_offset;
  return AllocRange(low_address, high_address, size, alignment, allocation_type, protect, top_down,
                    out_address);
}

bool BaseHeap::AllocSystemHeap(uint32_t size, uint32_t alignment, uint32_t allocation_type,
                               uint32_t protect, bool top_down, uint32_t* out_address) {
  *out_address = 0;
  size = rex::round_up(size, page_size_);
  alignment = rex::round_up(alignment, page_size_);

  uint32_t low_address = heap_base_;
  if (heap_type_ == memory::HeapType::kGuestVirtual) {
    low_address = heap_base_ + heap_size_ - 0x10000000;
  }
  uint32_t high_address = heap_base_ + (heap_size_ - 1);
  return AllocRange(low_address, high_address, size, alignment, allocation_type, protect, top_down,
                    out_address);
}

bool BaseHeap::AllocFixed(uint32_t base_address, uint32_t size, uint32_t alignment,
                          uint32_t allocation_type, uint32_t protect) {
  alignment = rex::round_up(alignment, page_size_);
  if (base_address % alignment != 0) {
    if (base_address % page_size_ != 0) {
      REXSYS_ERROR(
          "BaseHeap::AllocFixed invalid base alignment: base={:08X} page_size={:08X} "
          "requested_alignment={:08X} heap={:08X}-{:08X}",
          base_address, page_size_, alignment, heap_base_, heap_base_ + (heap_size_ - 1));
      return false;
    }
    // Fixed allocations can only be guaranteed page-aligned. If callers provide
    // a stricter alignment for an already-fixed address, fall back to page size.
    REXSYS_WARN(
        "BaseHeap::AllocFixed clamping alignment from {:08X} to page size {:08X} for "
        "base={:08X}",
        alignment, page_size_, base_address);
    alignment = page_size_;
  }
  size = rex::align(size, alignment);
  uint32_t page_count = get_page_count(size, page_size_, page_size_shift_);
  uint32_t start_page_number = (base_address - heap_base_) >> page_size_shift_;
  uint32_t end_page_number = start_page_number + page_count - 1;
  if (start_page_number >= page_table_.size() || end_page_number > page_table_.size()) {
    REXSYS_ERROR("BaseHeap::AllocFixed passed out of range address range");
    return false;
  }

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // - If we are reserving the entire range requested must not be already
  //   reserved.
  // - If we are committing it's ok for pages within the range to already be
  //   committed.
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    uint32_t state = page_table_[page_number].state;
    if ((allocation_type == memory::kMemoryAllocationReserve) && state) {
      // Already reserved.
      REXSYS_ERROR(
          "BaseHeap::AllocFixed attempting to reserve an already reserved "
          "range");
      return false;
    }
    if ((allocation_type == memory::kMemoryAllocationCommit) &&
        !(state & memory::kMemoryAllocationReserve)) {
      // Attempting a commit-only op on an unreserved page.
      // This may be OK.
      REXSYS_WARN("BaseHeap::AllocFixed attempting commit on unreserved page");
      allocation_type |= memory::kMemoryAllocationReserve;
      break;
    }
  }

  // Allocate from host.
  if (allocation_type == memory::kMemoryAllocationReserve) {
    // Reserve is not needed, as we are mapped already.
  } else {
    auto alloc_type = (allocation_type & memory::kMemoryAllocationCommit)
                          ? rex::memory::AllocationType::kCommit
                          : rex::memory::AllocationType::kReserve;
    void* result =
        rex::memory::AllocFixed(TranslateRelative(start_page_number << page_size_shift_),
                                page_count << page_size_shift_, alloc_type, ToPageAccess(protect));
    if (!result) {
      REXSYS_ERROR("BaseHeap::AllocFixed failed to alloc range from host");
      return false;
    }

    if (REXCVAR_GET(scribble_heap) && protect & memory::kMemoryProtectWrite) {
      std::memset(result, 0xCD, page_count << page_size_shift_);
    }
  }

  // Set page state.
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    auto& page_entry = page_table_[page_number];
    if (allocation_type & memory::kMemoryAllocationReserve) {
      if (!page_entry.state) {
        unreserved_page_count_--;
      }
      // Region is based on reservation.
      page_entry.base_address = start_page_number;
      page_entry.region_page_count = page_count;
    }
    page_entry.allocation_protect = protect;
    page_entry.current_protect = protect;
    page_entry.state = memory::kMemoryAllocationReserve | allocation_type;
  }

  return true;
}

bool BaseHeap::AllocRange(uint32_t low_address, uint32_t high_address, uint32_t size,
                          uint32_t alignment, uint32_t allocation_type, uint32_t protect,
                          bool top_down, uint32_t* out_address) {
  *out_address = 0;

  alignment = rex::round_up(alignment, page_size_);
  uint32_t page_count = get_page_count(size, page_size_, page_size_shift_);
  low_address = std::max(heap_base_, rex::align(low_address, alignment));
  high_address = std::min(heap_base_ + (heap_size_ - 1), rex::align(high_address, alignment));
  if (high_address < low_address) {
    REXSYS_ERROR("BaseHeap::Alloc invalid requested range");
    return false;
  }
  uint32_t low_page_number = (low_address - heap_base_) >> page_size_shift_;
  uint32_t high_page_number = (high_address - heap_base_) >> page_size_shift_;
  low_page_number = std::min(uint32_t(page_table_.size()) - 1, low_page_number);
  high_page_number = std::min(uint32_t(page_table_.size()) - 1, high_page_number);
  if (high_page_number < low_page_number) {
    REXSYS_ERROR("BaseHeap::Alloc invalid requested page range");
    return false;
  }

  uint32_t available_page_count = high_page_number - low_page_number + 1;
  if (!page_count || page_count > available_page_count) {
    REXSYS_ERROR("BaseHeap::Alloc page count too big for requested range");
    return false;
  }

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Find a free page range.
  // The base page must match the requested alignment, so we first scan for
  // a free aligned page and only then check for continuous free pages.
  // TODO(benvanik): optimized searching (free list buckets, bitmap, etc).
  uint32_t start_page_number = UINT_MAX;
  uint32_t end_page_number = UINT_MAX;
  uint32_t page_scan_stride = alignment >> page_size_shift_;
  uint32_t max_base_page_number = high_page_number + 1 - page_count;
  if (top_down) {
    max_base_page_number -= max_base_page_number % page_scan_stride;
    for (int64_t base_page_number = max_base_page_number; base_page_number >= low_page_number;
         base_page_number -= page_scan_stride) {
      if (page_table_[base_page_number].state != 0) {
        // Base page not free, skip to next usable page.
        continue;
      }
      // Check requested range to ensure free.
      start_page_number = uint32_t(base_page_number);
      end_page_number = uint32_t(base_page_number) + page_count - 1;
      assert_true(end_page_number < page_table_.size());
      bool any_taken = false;
      for (uint32_t page_number = uint32_t(base_page_number);
           !any_taken && page_number <= end_page_number; ++page_number) {
        bool is_free = page_table_[page_number].state == 0;
        if (!is_free) {
          // At least one page in the range is used, skip to next.
          // We know we'll be starting at least before this page.
          any_taken = true;
          if (page_count > page_number) {
            // Not enough space left to fit entire page range. Breaks outer
            // loop.
            base_page_number = -1;
          } else {
            base_page_number = page_number - page_count;
            base_page_number -= base_page_number % page_scan_stride;
            base_page_number += page_scan_stride;  // cancel out loop logic
          }
          break;
        }
      }
      if (!any_taken) {
        // Found our place.
        break;
      }
      // Retry.
      start_page_number = end_page_number = UINT_MAX;
    }
  } else {
    for (uint32_t base_page_number = low_page_number; base_page_number <= max_base_page_number;
         base_page_number += page_scan_stride) {
      if (page_table_[base_page_number].state != 0) {
        // Base page not free, skip to next usable page.
        continue;
      }
      // Check requested range to ensure free.
      start_page_number = base_page_number;
      end_page_number = base_page_number + page_count - 1;
      bool any_taken = false;
      for (uint32_t page_number = base_page_number; !any_taken && page_number <= end_page_number;
           ++page_number) {
        bool is_free = page_table_[page_number].state == 0;
        if (!is_free) {
          // At least one page in the range is used, skip to next.
          // We know we'll be starting at least after this page.
          any_taken = true;
          base_page_number = rex::round_up(page_number + 1, page_scan_stride);
          base_page_number -= page_scan_stride;  // cancel out loop logic
          break;
        }
      }
      if (!any_taken) {
        // Found our place.
        break;
      }
      // Retry.
      start_page_number = end_page_number = UINT_MAX;
    }
  }
  if (start_page_number == UINT_MAX || end_page_number == UINT_MAX) {
    // Out of memory.
    REXSYS_ERROR("BaseHeap::Alloc failed to find contiguous range");
    assert_always("Heap exhausted!");
    return false;
  }

  // Allocate from host.
  if (allocation_type == memory::kMemoryAllocationReserve) {
    // Reserve is not needed, as we are mapped already.
  } else {
    auto alloc_type = (allocation_type & memory::kMemoryAllocationCommit)
                          ? rex::memory::AllocationType::kCommit
                          : rex::memory::AllocationType::kReserve;
    void* result =
        rex::memory::AllocFixed(TranslateRelative(start_page_number << page_size_shift_),
                                page_count << page_size_shift_, alloc_type, ToPageAccess(protect));
    if (!result) {
      REXSYS_ERROR("BaseHeap::Alloc failed to alloc range from host");
      return false;
    }

    if (REXCVAR_GET(scribble_heap) && (protect & memory::kMemoryProtectWrite)) {
      std::memset(result, 0xCD, page_count << page_size_shift_);
    }
  }

  // Set page state.
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    auto& page_entry = page_table_[page_number];
    if (!page_entry.state) {
      unreserved_page_count_--;
    }
    page_entry.base_address = start_page_number;
    page_entry.region_page_count = page_count;
    page_entry.allocation_protect = protect;
    page_entry.current_protect = protect;
    page_entry.state = memory::kMemoryAllocationReserve | allocation_type;
  }

  *out_address = heap_base_ + (start_page_number << page_size_shift_);
  return true;
}

bool BaseHeap::Decommit(uint32_t address, uint32_t size) {
  uint32_t page_count = get_page_count(size, page_size_, page_size_shift_);
  uint32_t start_page_number = (address - heap_base_) >> page_size_shift_;
  uint32_t end_page_number = start_page_number + page_count - 1;
  start_page_number = std::min(uint32_t(page_table_.size()) - 1, start_page_number);
  end_page_number = std::min(uint32_t(page_table_.size()) - 1, end_page_number);

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Release from host.
  // TODO(benvanik): find a way to actually decommit memory;
  //     mapped memory cannot be decommitted.
  /*BOOL result =
      VirtualFree(TranslateRelative(start_page_number << page_size_shift_),
                  page_count << page_size_shift_, MEM_DECOMMIT);
  if (!result) {
    PLOGW("BaseHeap::Decommit failed due to host VirtualFree failure");
    return false;
  }*/

  // Perform table change.
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    auto& page_entry = page_table_[page_number];
    page_entry.state &= ~memory::kMemoryAllocationCommit;
  }

  return true;
}

bool BaseHeap::Release(uint32_t base_address, uint32_t* out_region_size) {
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Given address must be a region base address.
  uint32_t base_page_number = (base_address - heap_base_) >> page_size_shift_;
  auto base_page_entry = page_table_[base_page_number];
  if (base_page_entry.base_address != base_page_number) {
    REXSYS_ERROR("BaseHeap::Release failed because address is not a region start");
    return false;
  }

  if (heap_base_ == 0x00000000 && base_page_number == 0) {
    REXSYS_ERROR("BaseHeap::Release: Attempt to free 0!");
    return false;
  }

  if (out_region_size) {
    *out_region_size = (base_page_entry.region_page_count << page_size_shift_);
  }

  // Release from host not needed as mapping reserves the range for us.
  // TODO(benvanik): protect with NOACCESS?
  /*BOOL result = VirtualFree(
      TranslateRelative(base_page_number << page_size_shift_), 0, MEM_RELEASE);
  if (!result) {
    PLOGE("BaseHeap::Release failed due to host VirtualFree failure");
    return false;
  }*/
  // Instead, we just protect it, if we can.
  if (page_size_ == rex::memory::page_size() ||
      ((base_page_entry.region_page_count << page_size_shift_) % rex::memory::page_size() == 0 &&
       ((base_page_number << page_size_shift_) % rex::memory::page_size() == 0))) {
    // TODO(benvanik): figure out why games are using memory after releasing
    // it. It's possible this is some virtual/physical stuff where the GPU
    // still can access it.
    if (REXCVAR_GET(protect_on_release)) {
      if (!rex::memory::Protect(TranslateRelative(base_page_number << page_size_shift_),
                                base_page_entry.region_page_count << page_size_shift_,
                                rex::memory::PageAccess::kNoAccess, nullptr)) {
        REXSYS_WARN("BaseHeap::Release failed due to host VirtualProtect failure");
      }
    }
  }

  // Perform table change.
  uint32_t end_page_number = base_page_number + base_page_entry.region_page_count - 1;
  for (uint32_t page_number = base_page_number; page_number <= end_page_number; ++page_number) {
    auto& page_entry = page_table_[page_number];
    page_entry.qword = 0;
    unreserved_page_count_++;
  }

  return true;
}

bool BaseHeap::Protect(uint32_t address, uint32_t size, uint32_t protect, uint32_t* old_protect) {
  if (!size) {
    REXSYS_ERROR("BaseHeap::Protect failed due to zero size");
    return false;
  }

  // From the VirtualProtect MSDN page:
  //
  // "The region of affected pages includes all pages containing one or more
  //  bytes in the range from the lpAddress parameter to (lpAddress+dwSize).
  //  This means that a 2-byte range straddling a page boundary causes the
  //  protection attributes of both pages to be changed."
  //
  // "The access protection value can be set only on committed pages. If the
  //  state of any page in the specified region is not committed, the function
  //  fails and returns without modifying the access protection of any pages in
  //  the specified region."

  uint32_t start_page_number = (address - heap_base_) >> page_size_shift_;
  if (start_page_number >= page_table_.size()) {
    REXSYS_ERROR("BaseHeap::Protect failed due to out-of-bounds base address {:08X}", address);
    return false;
  }
  uint32_t end_page_number =
      uint32_t((uint64_t(address) + size - 1 - heap_base_) >> page_size_shift_);
  if (end_page_number >= page_table_.size()) {
    REXSYS_ERROR(
        "BaseHeap::Protect failed due to out-of-bounds range ({:08X} bytes "
        "from {:08x})",
        size, address);
    return false;
  }

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Ensure all pages are in the same reserved region and all are committed.
  uint32_t first_base_address = UINT_MAX;
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    auto page_entry = page_table_[page_number];
    if (first_base_address == UINT_MAX) {
      first_base_address = page_entry.base_address;
    } else if (first_base_address != page_entry.base_address) {
      REXSYS_ERROR("BaseHeap::Protect failed due to request spanning regions");
      return false;
    }
    if (!(page_entry.state & memory::kMemoryAllocationCommit)) {
      REXSYS_ERROR("BaseHeap::Protect failed due to uncommitted page");
      return false;
    }
  }

  // Attempt host change (hopefully won't fail).
  // We can only do this if our size matches system page granularity.
  uint32_t page_count = end_page_number - start_page_number + 1;
  if (page_size_ == rex::memory::page_size() ||
      (((page_count << page_size_shift_) % rex::memory::page_size() == 0) &&
       ((start_page_number << page_size_shift_) % rex::memory::page_size() == 0))) {
    memory::PageAccess old_protect_access;
    if (!rex::memory::Protect(TranslateRelative(start_page_number << page_size_shift_),
                              page_count << page_size_shift_, ToPageAccess(protect),
                              old_protect ? &old_protect_access : nullptr)) {
      REXSYS_ERROR("BaseHeap::Protect failed due to host VirtualProtect failure");
      return false;
    }

    if (old_protect) {
      *old_protect = FromPageAccess(old_protect_access);
    }
  } else {
    REXSYS_WARN("BaseHeap::Protect: ignoring request as not 4k page aligned");
    return false;
  }

  // Perform table change.
  for (uint32_t page_number = start_page_number; page_number <= end_page_number; ++page_number) {
    auto& page_entry = page_table_[page_number];
    page_entry.current_protect = protect;
  }

  return true;
}

bool BaseHeap::QueryRegionInfo(uint32_t base_address, HeapAllocationInfo* out_info) {
  uint32_t start_page_number = (base_address - heap_base_) >> page_size_shift_;
  if (start_page_number > page_table_.size()) {
    REXSYS_ERROR("BaseHeap::QueryRegionInfo base page out of range");
    return false;
  }

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  auto start_page_entry = page_table_[start_page_number];
  out_info->base_address = base_address;
  out_info->allocation_base = 0;
  out_info->allocation_protect = 0;
  out_info->region_size = 0;
  out_info->state = 0;
  out_info->protect = 0;
  if (start_page_entry.state) {
    // Committed/reserved region.
    out_info->allocation_base = heap_base_ + (start_page_entry.base_address << page_size_shift_);
    out_info->allocation_protect = start_page_entry.allocation_protect;
    out_info->allocation_size = start_page_entry.region_page_count << page_size_shift_;
    out_info->state = start_page_entry.state;
    out_info->protect = start_page_entry.current_protect;

    // Scan forward and report the size of the region matching the initial
    // base address's attributes.
    for (uint32_t page_number = start_page_number;
         page_number < start_page_entry.base_address + start_page_entry.region_page_count;
         ++page_number) {
      auto page_entry = page_table_[page_number];
      if (page_entry.base_address != start_page_entry.base_address ||
          page_entry.state != start_page_entry.state ||
          page_entry.current_protect != start_page_entry.current_protect) {
        // Different region or different properties within the region; done.
        break;
      }
      out_info->region_size += page_size_;
    }
  } else {
    // Free region.
    for (uint32_t page_number = start_page_number; page_number < page_table_.size();
         ++page_number) {
      auto page_entry = page_table_[page_number];
      if (page_entry.state) {
        // First non-free page; done with region.
        break;
      }
      out_info->region_size += page_size_;
    }
  }
  return true;
}

bool BaseHeap::QuerySize(uint32_t address, uint32_t* out_size) {
  uint32_t page_number = (address - heap_base_) >> page_size_shift_;
  if (page_number > page_table_.size()) {
    REXSYS_ERROR("BaseHeap::QuerySize base page out of range");
    *out_size = 0;
    return false;
  }
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
  auto page_entry = page_table_[page_number];
  *out_size = (page_entry.region_page_count << page_size_shift_);
  return true;
}

bool BaseHeap::QueryBaseAndSize(uint32_t* in_out_address, uint32_t* out_size) {
  uint32_t page_number = (*in_out_address - heap_base_) >> page_size_shift_;
  if (page_number > page_table_.size()) {
    REXSYS_ERROR("BaseHeap::QuerySize base page out of range");
    *out_size = 0;
    return false;
  }
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
  auto page_entry = page_table_[page_number];
  *in_out_address = (page_entry.base_address << page_size_shift_);
  *out_size = (page_entry.region_page_count << page_size_shift_);
  return true;
}

bool BaseHeap::QueryProtect(uint32_t address, uint32_t* out_protect) {
  uint32_t page_number = (address - heap_base_) >> page_size_shift_;
  if (page_number > page_table_.size()) {
    REXSYS_ERROR("BaseHeap::QueryProtect base page out of range");
    *out_protect = 0;
    return false;
  }
  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
  auto page_entry = page_table_[page_number];
  *out_protect = page_entry.current_protect;
  return true;
}

rex::memory::PageAccess BaseHeap::QueryRangeAccess(uint32_t low_address, uint32_t high_address) {
  if (low_address > high_address || low_address < heap_base_ ||
      (high_address - heap_base_) >= heap_size_) {
    return rex::memory::PageAccess::kNoAccess;
  }
  uint32_t low_page_number = (low_address - heap_base_) >> page_size_shift_;
  uint32_t high_page_number = (high_address - heap_base_) >> page_size_shift_;
  bool all_readable = true;
  bool all_writable = true;
  {
    std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);
    for (uint32_t i = low_page_number; i <= high_page_number; ++i) {
      uint32_t page_protect = page_table_[i].current_protect;
      if (!(page_protect & memory::kMemoryProtectRead)) {
        all_readable = false;
      }
      if (!(page_protect & memory::kMemoryProtectWrite) &&
          !(page_protect & memory::kMemoryProtectWriteCombine)) {
        all_writable = false;
      }
    }
  }
  if (all_readable && all_writable) {
    return rex::memory::PageAccess::kReadWrite;
  } else if (all_readable) {
    return rex::memory::PageAccess::kReadOnly;
  } else {
    return rex::memory::PageAccess::kNoAccess;
  }
}

bool BaseHeap::TryQueryWritablePages(uint32_t address, uint32_t page_count, uint64_t* out_mask) {
  *out_mask = 0;
  if (page_count == 0 || page_count > 64 || address < heap_base_ ||
      (address - heap_base_) >= heap_size_) {
    return false;
  }
  const uint32_t first_page = (address - heap_base_) >> page_size_shift_;
  if (first_page + page_count > page_table_.size()) {
    return false;
  }
  std::unique_lock<std::recursive_mutex> heap_lock(heap_mutex_, std::try_to_lock);
  if (!heap_lock.owns_lock()) {
    return false;
  }
  uint64_t mask = 0;
  for (uint32_t i = 0; i < page_count; ++i) {
    const PageEntry& page = page_table_[first_page + i];
    if ((page.state & memory::kMemoryAllocationCommit) &&
        ToPageAccess(page.current_protect) == rex::memory::PageAccess::kReadWrite) {
      mask |= uint64_t(1) << i;
    }
  }
  *out_mask = mask;
  return true;
}

VirtualHeap::VirtualHeap() = default;

VirtualHeap::~VirtualHeap() = default;

void VirtualHeap::Initialize(memory::Memory* memory, uint8_t* membase, HeapType heap_type,
                             uint32_t heap_base, uint32_t heap_size, uint32_t page_size) {
  BaseHeap::Initialize(memory, membase, heap_type, heap_base, heap_size, page_size);
}

PhysicalHeap::PhysicalHeap() : parent_heap_(nullptr) {}

PhysicalHeap::~PhysicalHeap() = default;

void PhysicalHeap::Initialize(memory::Memory* memory, uint8_t* membase, HeapType heap_type,
                              uint32_t heap_base, uint32_t heap_size, uint32_t page_size,
                              VirtualHeap* parent_heap) {
  uint32_t host_address_offset;
  if (heap_base >= 0xE0000000 && rex::memory::allocation_granularity() > 0x1000) {
    host_address_offset = 0x1000;
  } else {
    host_address_offset = 0;
  }

  BaseHeap::Initialize(memory, membase, heap_type, heap_base, heap_size, page_size,
                       host_address_offset);
  parent_heap_ = parent_heap;
  system_page_size_ = uint32_t(rex::memory::page_size());

  system_page_count_ =
      (size_t(heap_size_) + host_address_offset + (system_page_size_ - 1)) / system_page_size_;
  system_page_flags_.resize((system_page_count_ + 63) / 64);
}

bool PhysicalHeap::Alloc(uint32_t size, uint32_t alignment, uint32_t allocation_type,
                         uint32_t protect, bool top_down, uint32_t* out_address) {
  *out_address = 0;

  // Default top-down. Since parent heap is bottom-up this prevents
  // collisions.
  top_down = true;

  // Adjust alignment size our page size differs from the parent.
  size = rex::round_up(size, page_size_);
  alignment = rex::round_up(alignment, page_size_);

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Allocate from parent heap (gets our physical address in 0-512mb).
  uint32_t parent_heap_start = GetPhysicalAddress(heap_base_);
  uint32_t parent_heap_end = GetPhysicalAddress(heap_base_ + (heap_size_ - 1));
  uint32_t parent_address;
  if (!parent_heap_->AllocRange(parent_heap_start, parent_heap_end, size, alignment,
                                allocation_type, protect, top_down, &parent_address)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to alloc physical memory in parent heap");
    return false;
  }

  // Given the address we've reserved in the parent heap, pin that here.
  // Shouldn't be possible for it to be allocated already.
  uint32_t address = heap_base_ + parent_address - parent_heap_start;
  if (!BaseHeap::AllocFixed(address, size, alignment, allocation_type, protect)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to pin physical memory in physical heap");
    // TODO(benvanik): don't leak parent memory.
    return false;
  }
  *out_address = address;
  return true;
}

bool PhysicalHeap::AllocFixed(uint32_t base_address, uint32_t size, uint32_t alignment,
                              uint32_t allocation_type, uint32_t protect) {
  // Adjust alignment size our page size differs from the parent.
  size = rex::round_up(size, page_size_);
  alignment = rex::round_up(alignment, page_size_);

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Allocate from parent heap (gets our physical address in 0-512mb).
  // NOTE: this can potentially overwrite heap contents if there are already
  // committed pages in the requested physical range.
  // TODO(benvanik): flag for ensure-not-committed?
  uint32_t parent_base_address = GetPhysicalAddress(base_address);
  if (!parent_heap_->AllocFixed(parent_base_address, size, alignment, allocation_type, protect)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to alloc physical memory in parent heap");
    return false;
  }

  // Given the address we've reserved in the parent heap, pin that here.
  // Shouldn't be possible for it to be allocated already.
  uint32_t address = heap_base_ + parent_base_address - GetPhysicalAddress(heap_base_);
  if (!BaseHeap::AllocFixed(address, size, page_size_, allocation_type, protect)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to pin physical memory in physical heap");
    // TODO(benvanik): don't leak parent memory.
    return false;
  }

  return true;
}

bool PhysicalHeap::AllocRange(uint32_t low_address, uint32_t high_address, uint32_t size,
                              uint32_t alignment, uint32_t allocation_type, uint32_t protect,
                              bool top_down, uint32_t* out_address) {
  *out_address = 0;

  // Adjust alignment size our page size differs from the parent.
  size = rex::round_up(size, page_size_);
  alignment = rex::round_up(alignment, page_size_);

  std::lock_guard<std::recursive_mutex> heap_lock(heap_mutex_);

  // Allocate from parent heap (gets our physical address in 0-512mb).
  low_address = std::max(heap_base_, low_address);
  high_address = std::min(heap_base_ + (heap_size_ - 1), high_address);
  uint32_t parent_low_address = GetPhysicalAddress(low_address);
  uint32_t parent_high_address = GetPhysicalAddress(high_address);
  uint32_t parent_address;
  if (!parent_heap_->AllocRange(parent_low_address, parent_high_address, size, alignment,
                                allocation_type, protect, top_down, &parent_address)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to alloc physical memory in parent heap");
    return false;
  }

  // Given the address we've reserved in the parent heap, pin that here.
  // Shouldn't be possible for it to be allocated already.
  uint32_t address = heap_base_ + parent_address - GetPhysicalAddress(heap_base_);
  if (!BaseHeap::AllocFixed(address, size, page_size_, allocation_type, protect)) {
    REXSYS_ERROR("PhysicalHeap::Alloc unable to pin physical memory in physical heap");
    // TODO(benvanik): don't leak parent memory.
    return false;
  }
  *out_address = address;
  return true;
}

bool PhysicalHeap::AllocSystemHeap(uint32_t size, uint32_t alignment, uint32_t allocation_type,
                                   uint32_t protect, bool top_down, uint32_t* out_address) {
  return Alloc(size, alignment, allocation_type, protect, top_down, out_address);
}

bool PhysicalHeap::Decommit(uint32_t address, uint32_t size) {
  auto global_lock = global_critical_region_.Acquire();

  uint32_t parent_address = GetPhysicalAddress(address);
  if (!parent_heap_->Decommit(parent_address, size)) {
    REXSYS_ERROR("PhysicalHeap::Decommit failed due to parent heap failure");
    return false;
  }

  // Not caring about the contents anymore. M11 l119 M3 (Canary aed81ca9):
  // also when no watch is armed.
  TriggerCallbacks(std::move(global_lock), address, size, true, true, true,
                   REXCVAR_GET(memory_invalidate_unwatched));

  return BaseHeap::Decommit(address, size);
}

bool PhysicalHeap::Release(uint32_t base_address, uint32_t* out_region_size) {
  auto global_lock = global_critical_region_.Acquire();

  uint32_t parent_base_address = GetPhysicalAddress(base_address);
  if (!parent_heap_->Release(parent_base_address, out_region_size)) {
    REXSYS_ERROR("PhysicalHeap::Release failed due to parent heap failure");
    return false;
  }

  // Must invalidate here because the range being released may be reused in
  // another mapping of physical memory - but callback flags are set in each
  // heap separately (https://github.com/xenia-project/xenia/issues/1559 -
  // dynamic vertices in 4D5307F2 start screen and menu allocated in 0xA0000000
  // at addresses that overlap intro video textures in 0xE0000000, with the
  // state of the allocator as of February 24th, 2020). If memory is invalidated
  // in Alloc instead, Alloc won't be aware of callbacks enabled in other heaps,
  // thus callback handlers will keep considering this range valid forever.
  uint32_t region_size;
  if (QuerySize(base_address, &region_size)) {
    // M11 l119 M3 (Canary aed81ca9): also when no watch is armed.
    TriggerCallbacks(std::move(global_lock), base_address, region_size, true, true, true,
                     REXCVAR_GET(memory_invalidate_unwatched));
  }

  return BaseHeap::Release(base_address, out_region_size);
}

bool PhysicalHeap::Protect(uint32_t address, uint32_t size, uint32_t protect,
                           uint32_t* old_protect) {
  auto global_lock = global_critical_region_.Acquire();

  // Only invalidate if making writable again, for simplicity - not when simply
  // marking some range as immutable, for instance.
  //
  // M11 l119 M3 (port of Xenia Canary aed81ca9, BSD-3): write-combine counts
  // as writable (as in ToPageAccess), and the guest is announcing a write
  // rather than reacting to a fault, so invalidate even with no watch armed:
  // a range that was read-only when it was last uploaded never got one, and
  // would otherwise stay stale while the guest writes it.
  const bool invalidate_unwatched = REXCVAR_GET(memory_invalidate_unwatched);
  const bool making_writable =
      (protect & memory::kMemoryProtectWrite) ||
      (invalidate_unwatched && (protect & memory::kMemoryProtectWriteCombine));
  if (making_writable) {
    TriggerCallbacks(std::move(global_lock), address, size, true, true, false,
                     invalidate_unwatched);
  }

  if (!parent_heap_->Protect(GetPhysicalAddress(address), size, protect, old_protect)) {
    REXSYS_ERROR("PhysicalHeap::Protect failed due to parent heap failure");
    return false;
  }

  return BaseHeap::Protect(address, size, protect);
}

void PhysicalHeap::EnableAccessCallbacks(uint32_t physical_address, uint32_t length,
                                         bool enable_invalidation_notifications,
                                         bool enable_data_providers, WatchArmResult* result) {
  // TODO(Triang3l): Implement data providers.
  assert_false(enable_data_providers);
  if (!enable_invalidation_notifications && !enable_data_providers) {
    return;
  }
  uint32_t physical_address_offset = GetPhysicalAddress(heap_base_);
  if (physical_address < physical_address_offset) {
    if (physical_address_offset - physical_address >= length) {
      return;
    }
    length -= physical_address_offset - physical_address;
    physical_address = physical_address_offset;
  }
  uint32_t heap_relative_address = physical_address - physical_address_offset;
  if (heap_relative_address >= heap_size_) {
    return;
  }
  length = std::min(length, heap_size_ - heap_relative_address);
  if (length == 0) {
    return;
  }

  uint32_t system_page_first = (heap_relative_address + host_address_offset()) / system_page_size_;
  uint32_t system_page_last =
      (heap_relative_address + length - 1 + host_address_offset()) / system_page_size_;
  system_page_last = std::min(system_page_last, system_page_count_ - 1);
  assert_true(system_page_first <= system_page_last);

  // Update callback flags for system pages and make their protection stricter
  // if needed.
  rex::memory::PageAccess protect_access = enable_data_providers
                                               ? rex::memory::PageAccess::kNoAccess
                                               : rex::memory::PageAccess::kReadOnly;
  uint8_t* protect_base = membase_ + heap_base_;
  uint32_t protect_system_page_first = UINT32_MAX;
  bool pending_safe_gap = false;
  // M11 l119: TSC only (see ProtectWatchRange).
  const uint64_t lock_begin_ticks = rex::perf::ReadTsc();
  auto global_lock = global_critical_region_.Acquire();
  memory_->watch_arm_lock_wait_ticks_.fetch_add(rex::perf::ReadTsc() - lock_begin_ticks,
                                                std::memory_order_relaxed);
  // M10 watch census: global-lock hold of this walk (page loop and protection
  // calls), and the walk's protection calls for the caller's attribution.
  const bool census = watch_census::Enabled();
  const uint64_t hold_begin_ticks = census ? rex::perf::ReadTsc() : 0;
  uint64_t arm_ticks = 0;
  uint32_t arm_calls = 0;
  for (uint32_t i = system_page_first; i <= system_page_last; ++i) {
    // Check if need to enable callbacks for the page and raise its protection.
    //
    // If enabling invalidation notifications:
    // - Page writable and not watched for changes yet - protect and enable
    //   invalidation notifications.
    // - Page seen as writable by the guest, but only needs data providers -
    //   just set the bits to enable invalidation notifications (already has
    //   even stricter protection than needed).
    // - Page not writable as requested by the game - don't do anything (need
    //   real access violations here).
    // If enabling data providers:
    // - Page accessible (either read/write or read-only) and didn't need data
    //   providers initially - protect and enable data providers.
    // - Otherwise - do nothing.
    //
    // It's safe not to await data provider completion here before protecting as
    // this never makes protection lighter, so it can't interfere with page
    // faults that await data providers.
    //
    // Enabling data providers doesn't need to be deferred - providers will be
    // polled for the last time without releasing the lock.
    SystemPageFlagsBlock& page_flags_block = system_page_flags_[i >> 6];
    uint64_t page_flags_bit = uint64_t(1) << (i & 63);
    uint32_t guest_page_number =
        rex::sat_sub(i * system_page_size_, host_address_offset()) >> page_size_shift_;
    rex::memory::PageAccess current_page_access =
        ToPageAccess(page_table_[guest_page_number].current_protect);
    const bool safe_watched_gap =
        !enable_data_providers && current_page_access == rex::memory::PageAccess::kReadWrite &&
        (page_table_[guest_page_number].state & memory::kMemoryAllocationCommit) != 0 &&
        (page_flags_block.notify_on_invalidation & page_flags_bit) != 0;
    bool protect_system_page = false;
    // Don't do anything with inaccessible pages - don't protect, don't enable
    // callbacks - because real access violations are needed there. And don't
    // enable invalidation notifications for read-only pages for the same
    // reason.
    if (current_page_access != rex::memory::PageAccess::kNoAccess) {
      // TODO(Triang3l): Enable data providers.
      if (enable_invalidation_notifications) {
        if (current_page_access != rex::memory::PageAccess::kReadOnly &&
            (page_flags_block.notify_on_invalidation & page_flags_bit) == 0) {
          // TODO(Triang3l): Check if data providers are already enabled.
          // If data providers are already enabled for the page, it has even
          // stricter protection.
          protect_system_page = true;
          page_flags_block.notify_on_invalidation |= page_flags_bit;
        }
      }
    }
    if (protect_system_page) {
      if (pending_safe_gap) {
        memory_->watch_arm_gap_splits_.fetch_add(1, std::memory_order_relaxed);
        pending_safe_gap = false;
      }
      if (protect_system_page_first == UINT32_MAX) {
        protect_system_page_first = i;
      }
    } else {
      if (!safe_watched_gap) {
        pending_safe_gap = false;
      } else if (protect_system_page_first != UINT32_MAX) {
        pending_safe_gap = true;
      }
      if (protect_system_page_first != UINT32_MAX) {
        memory_->ProtectWatchRange(protect_base + protect_system_page_first * system_page_size_,
                                   (i - protect_system_page_first) * system_page_size_,
                                   protect_access, &arm_ticks);
        ++arm_calls;
        protect_system_page_first = UINT32_MAX;
      }
    }
  }
  if (protect_system_page_first != UINT32_MAX) {
    memory_->ProtectWatchRange(
        protect_base + protect_system_page_first * system_page_size_,
        (system_page_last + 1 - protect_system_page_first) * system_page_size_, protect_access,
        &arm_ticks);
    ++arm_calls;
  }
  if (census) {
    watch_census::RecordArmHold(rex::perf::ReadTsc() - hold_begin_ticks);
  }
  if (result) {
    result->calls += arm_calls;
    result->ticks += arm_ticks;
  }
}

bool PhysicalHeap::TriggerCallbacks(std::unique_lock<std::recursive_mutex> global_lock_locked_once,
                                    uint32_t virtual_address, uint32_t length, bool is_write,
                                    bool unwatch_exact_range, bool unprotect,
                                    bool invalidate_unwatched) {
  // TODO(Triang3l): Support read watches.
  assert_true(is_write);
  if (!is_write) {
    return false;
  }

  if (virtual_address < heap_base_) {
    if (heap_base_ - virtual_address >= length) {
      return false;
    }
    length -= heap_base_ - virtual_address;
    virtual_address = heap_base_;
  }
  uint32_t heap_relative_address = virtual_address - heap_base_;
  if (heap_relative_address >= heap_size_) {
    return false;
  }
  length = std::min(length, heap_size_ - heap_relative_address);
  if (length == 0) {
    return false;
  }

  uint32_t system_page_first = (heap_relative_address + host_address_offset()) / system_page_size_;
  uint32_t system_page_last =
      (heap_relative_address + length - 1 + host_address_offset()) / system_page_size_;
  system_page_last = std::min(system_page_last, system_page_count_ - 1);
  assert_true(system_page_first <= system_page_last);
  uint32_t block_index_first = system_page_first >> 6;
  uint32_t block_index_last = system_page_last >> 6;

  // Check if watching any page, whether need to call the callback at all.
  bool any_watched = false;
  for (uint32_t i = block_index_first; i <= block_index_last; ++i) {
    uint64_t block = system_page_flags_[i].notify_on_invalidation;
    if (i == block_index_first) {
      block &= ~((uint64_t(1) << (system_page_first & 63)) - 1);
    }
    if (i == block_index_last && (system_page_last & 63) != 63) {
      block &= (uint64_t(1) << ((system_page_last & 63) + 1)) - 1;
    }
    if (block) {
      any_watched = true;
      break;
    }
  }
  if (!any_watched) {
    if (!invalidate_unwatched) {
      return false;
    }
    // M11 l119 M3 (Canary aed81ca9): the caller (guest protect-to-writable,
    // decommit, release) knows the range is about to change; the callbacks
    // run below with the exact range, and no page needs unprotecting.
    memory_->unwatched_invalidation_calls_.fetch_add(1, std::memory_order_relaxed);
    memory_->unwatched_invalidation_pages_.fetch_add(system_page_last - system_page_first + 1,
                                                     std::memory_order_relaxed);
  }

  // Trigger callbacks.
  if (!unprotect) {
    // If not doing anything with protection, no point in unwatching excess
    // pages.
    unwatch_exact_range = true;
  }
  uint32_t physical_address_offset = GetPhysicalAddress(heap_base_);
  uint32_t physical_address_start =
      rex::sat_sub(system_page_first * system_page_size_, host_address_offset()) +
      physical_address_offset;
  uint32_t physical_length =
      std::min(rex::sat_sub(system_page_last * system_page_size_ + system_page_size_,
                            host_address_offset()) +
                   physical_address_offset - physical_address_start,
               heap_size_ - (physical_address_start - physical_address_offset));
  uint32_t unwatch_first = 0;
  uint32_t unwatch_last = UINT32_MAX;
  for (auto invalidation_callback : memory_->physical_memory_invalidation_callbacks_) {
    std::pair<uint32_t, uint32_t> callback_unwatch_range =
        invalidation_callback->first(invalidation_callback->second, physical_address_start,
                                     physical_length, unwatch_exact_range);
    if (!unwatch_exact_range) {
      unwatch_first = std::max(unwatch_first, callback_unwatch_range.first);
      unwatch_last = std::min(
          unwatch_last, rex::sat_add(callback_unwatch_range.first,
                                     std::max(callback_unwatch_range.second, uint32_t(1)) - 1));
    }
  }
  if (!unwatch_exact_range) {
    // Always unwatch at least the requested pages.
    unwatch_first = std::min(unwatch_first, physical_address_start);
    unwatch_last = std::max(unwatch_last, physical_address_start + physical_length - 1);
    // Don't unprotect too much if not caring much about the region (limit to
    // 4 MB - somewhat random, but max 1024 iterations of the page loop).
    const uint32_t kMaxUnwatchExcess = 4 * 1024 * 1024;
    unwatch_first = std::max(unwatch_first, physical_address_start & ~(kMaxUnwatchExcess - 1));
    unwatch_last = std::min(
        unwatch_last, (physical_address_start + physical_length - 1) | (kMaxUnwatchExcess - 1));
    // Convert to heap-relative addresses.
    unwatch_first = rex::sat_sub(unwatch_first, physical_address_offset);
    unwatch_last = rex::sat_sub(unwatch_last, physical_address_offset);
    // Clamp to the heap upper bound.
    unwatch_first = std::min(unwatch_first, heap_size_ - 1);
    unwatch_last = std::min(unwatch_last, heap_size_ - 1);
    // Convert to system pages and update the range.
    unwatch_first += host_address_offset();
    unwatch_last += host_address_offset();
    assert_true(unwatch_first <= unwatch_last);
    system_page_first = unwatch_first / system_page_size_;
    system_page_last = unwatch_last / system_page_size_;
    block_index_first = system_page_first >> 6;
    block_index_last = system_page_last >> 6;
  }

  // Unprotect ranges that need unprotection.
  if (unprotect) {
    uint8_t* protect_base = membase_ + heap_base_;
    uint32_t unprotect_system_page_first = UINT32_MAX;
    // M10 watch census: the disarm walk's global-lock hold (the caller holds
    // the lock throughout).
    const bool census = watch_census::Enabled();
    const uint64_t hold_begin_ticks = census ? rex::perf::ReadTsc() : 0;
    // Allocation writes page metadata under heap_mutex_ without the global
    // region lock. Never block on that mutex while holding the global lock:
    // an allocating thread may itself fault and need the global lock. Acquire
    // only after callbacks, so arbitrary callback code gains no new lock edge.
    std::unique_lock<std::recursive_mutex> diagnostic_heap_lock(heap_mutex_, std::try_to_lock);
    const bool classify_gaps = diagnostic_heap_lock.owns_lock();
    if (!classify_gaps) {
      memory_->watch_disarm_gap_lock_misses_.fetch_add(1, std::memory_order_relaxed);
      if (census) {
        watch_census::RecordGapLockMiss();
      }
    }
    // Classifies one system page of the window for the run builder. A page
    // whose state is not read (no try-lock) is never a safe gap.
    const auto classify_page = [&](uint32_t i) {
      const bool watched_page =
          (system_page_flags_[i >> 6].notify_on_invalidation & (uint64_t(1) << (i & 63))) != 0;
      if (!watched_page && !classify_gaps) {
        return watch_census::DisarmPage::kBarrier;
      }
      const uint32_t guest_page_number =
          rex::sat_sub(i * system_page_size_, host_address_offset()) >> page_size_shift_;
      const bool guest_read_write = ToPageAccess(page_table_[guest_page_number].current_protect) ==
                                    rex::memory::PageAccess::kReadWrite;
      if (watched_page) {
        return guest_read_write ? watch_census::DisarmPage::kDisarm
                                : watch_census::DisarmPage::kBarrier;
      }
      return guest_read_write &&
                     (page_table_[guest_page_number].state & memory::kMemoryAllocationCommit) != 0
                 ? watch_census::DisarmPage::kSafeGap
                 : watch_census::DisarmPage::kBarrier;
    };
    if (REXCVAR_GET(memory_watch_disarm_bridge_safe_gaps)) {
      // Step 1: one read-write call across gaps whose host protection is
      // known to be read-write already. On a try-lock miss every unwatched
      // page is a barrier, which is the legacy split.
      watch_census::DisarmRunBuilder builder(true);
      watch_census::PageRun run;
      const auto emit = [&](const watch_census::PageRun& r) {
        memory_->ProtectWatchRange(protect_base + r.first * system_page_size_,
                                   r.count() * system_page_size_,
                                   rex::memory::PageAccess::kReadWrite);
      };
      for (uint32_t i = system_page_first; i <= system_page_last; ++i) {
        if (builder.Feed(i, classify_page(i), &run)) {
          emit(run);
        }
      }
      if (builder.Finish(&run)) {
        emit(run);
      }
      if (census) {
        watch_census::RecordBridge(builder.bridged_gaps(), builder.bridged_pages());
        watch_census::RecordDisarmHold(rex::perf::ReadTsc() - hold_begin_ticks);
      }
    } else {
      // Shadow projection of step 1 (census only): the calls bridging would
      // save in this window.
      watch_census::DisarmRunBuilder shadow(true);
      const bool shadow_bridge = census && classify_gaps;
      // Observe gaps without extending any protection call. A bridge is counted
      // only after its entire right-hand run is known to be committed guest-RW;
      // the legacy disarm predicate itself intentionally remains unchanged.
      uint64_t safe_gap_splits = 0;
      bool preceding_run_and_gap_safe = false;
      bool run_has_safe_gap = false;
      bool run_committed_read_write = false;
      for (uint32_t i = system_page_first; i <= system_page_last; ++i) {
        // Check if need to allow writing to this page.
        const bool watched_page =
            (system_page_flags_[i >> 6].notify_on_invalidation & (uint64_t(1) << (i & 63))) != 0;
        bool guest_read_write = false;
        bool committed_read_write = false;
        if (watched_page || classify_gaps) {
          const uint32_t guest_page_number =
              rex::sat_sub(i * system_page_size_, host_address_offset()) >> page_size_shift_;
          guest_read_write = ToPageAccess(page_table_[guest_page_number].current_protect) ==
                             rex::memory::PageAccess::kReadWrite;
          // On lock contention retain exactly the legacy watched-only protection
          // read. No unwatched PageEntry or allocation-state read is added there.
          if (classify_gaps) {
            committed_read_write = guest_read_write && (page_table_[guest_page_number].state &
                                                        memory::kMemoryAllocationCommit) != 0;
          }
        }
        const bool unprotect_page = watched_page && guest_read_write;
        if (shadow_bridge) {
          watch_census::PageRun shadow_run;
          shadow.Feed(i,
                      unprotect_page ? watch_census::DisarmPage::kDisarm
                      : (!watched_page && committed_read_write)
                          ? watch_census::DisarmPage::kSafeGap
                          : watch_census::DisarmPage::kBarrier,
                      &shadow_run);
        }
        if (unprotect_page) {
          if (unprotect_system_page_first == UINT32_MAX) {
            unprotect_system_page_first = i;
            run_has_safe_gap = preceding_run_and_gap_safe;
            run_committed_read_write = true;
          }
          run_committed_read_write &= committed_read_write;
        } else {
          if (unprotect_system_page_first != UINT32_MAX) {
            memory_->ProtectWatchRange(
                protect_base + unprotect_system_page_first * system_page_size_,
                (i - unprotect_system_page_first) * system_page_size_,
                rex::memory::PageAccess::kReadWrite);
            unprotect_system_page_first = UINT32_MAX;
            if (run_has_safe_gap && run_committed_read_write) {
              ++safe_gap_splits;
            }
            preceding_run_and_gap_safe = run_committed_read_write;
          }
          if (watched_page || !committed_read_write) {
            preceding_run_and_gap_safe = false;
          }
        }
      }
      if (unprotect_system_page_first != UINT32_MAX) {
        memory_->ProtectWatchRange(
            protect_base + unprotect_system_page_first * system_page_size_,
            (system_page_last + 1 - unprotect_system_page_first) * system_page_size_,
            rex::memory::PageAccess::kReadWrite);
        if (run_has_safe_gap && run_committed_read_write) {
          ++safe_gap_splits;
        }
      }
      if (safe_gap_splits) {
        memory_->watch_disarm_safe_gap_splits_.fetch_add(safe_gap_splits,
                                                         std::memory_order_relaxed);
      }
      if (census) {
        if (shadow_bridge) {
          watch_census::RecordBridgeShadow(shadow.bridged_gaps(), shadow.bridged_pages());
        }
        watch_census::RecordDisarmHold(rex::perf::ReadTsc() - hold_begin_ticks);
      }
    }
  }

  // Mark pages as not write-watched.
  for (uint32_t i = block_index_first; i <= block_index_last; ++i) {
    uint64_t mask = 0;
    if (i == block_index_first) {
      mask |= (uint64_t(1) << (system_page_first & 63)) - 1;
    }
    if (i == block_index_last && (system_page_last & 63) != 63) {
      mask |= ~((uint64_t(1) << ((system_page_last & 63) + 1)) - 1);
    }
    system_page_flags_[i].notify_on_invalidation &= mask;
  }

  return true;
}

void PhysicalHeap::ReadWatchSystemPages(uint32_t physical_address, uint32_t length,
                                        std::vector<uint32_t>& out) const {
  // The page range of EnableAccessCallbacks.
  out.clear();
  const uint32_t physical_address_offset = GetPhysicalAddress(heap_base_);
  if (physical_address < physical_address_offset) {
    if (physical_address_offset - physical_address >= length) {
      return;
    }
    length -= physical_address_offset - physical_address;
    physical_address = physical_address_offset;
  }
  const uint32_t heap_relative_address = physical_address - physical_address_offset;
  if (heap_relative_address >= heap_size_) {
    return;
  }
  length = std::min(length, heap_size_ - heap_relative_address);
  if (length == 0) {
    return;
  }
  const uint32_t first = (heap_relative_address + host_address_offset()) / system_page_size_;
  const uint32_t last =
      std::min((heap_relative_address + length - 1 + host_address_offset()) / system_page_size_,
               system_page_count_ - 1);
  for (uint32_t i = first; i <= last; ++i) {
    out.push_back(i);
  }
}

rex::memory::PageAccess PhysicalHeap::ReadWatchCanonicalAccess(uint32_t system_page) const {
  const uint32_t guest_page_number =
      rex::sat_sub(system_page * system_page_size_, host_address_offset()) >> page_size_shift_;
  if (guest_page_number >= page_table_.size() || system_page >= system_page_count_) {
    return rex::memory::PageAccess::kNoAccess;
  }
  const PageEntry& page = page_table_[guest_page_number];
  if (!(page.state & memory::kMemoryAllocationCommit)) {
    return rex::memory::PageAccess::kNoAccess;
  }
  const rex::memory::PageAccess access = ToPageAccess(page.current_protect);
  if (access == rex::memory::PageAccess::kNoAccess) {
    return access;
  }
  if (system_page_flags_[system_page >> 6].notify_on_invalidation &
      (uint64_t(1) << (system_page & 63))) {
    return rex::memory::PageAccess::kReadOnly;
  }
  return access;
}

uint32_t PhysicalHeap::GetPhysicalAddress(uint32_t address) const {
  assert_true(address >= heap_base_);
  address -= heap_base_;
  assert_true(address < heap_size_);
  if (heap_base_ >= 0xE0000000) {
    address += 0x1000;
  }
  return address;
}

}  // namespace rex::memory
