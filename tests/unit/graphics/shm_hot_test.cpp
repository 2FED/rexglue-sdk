// M11 l120 (a2): compare-before-copy for hot shared-memory pages
// (util/shm_hot.h and SharedMemory with shared_memory_hot_compare / _verify).

#include <catch2/catch_test_macros.hpp>

#include <algorithm>
#include <chrono>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/shared_memory.h>
#include <rex/graphics/util/shm_hot.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/xmemory.h>

namespace rex::graphics::test {
namespace {

using shm_hot::ExitReason;
using shm_hot::HotPageTable;
using shm_hot::Mode;
using shm_hot::Options;
using shm_hot::State;

constexpr uint32_t kPage = shm_hot::kPageSize;

// One frame of the table: the touched pages, then the frame end.
void Frame(HotPageTable& table, const Options& o, const std::vector<uint32_t>& touched,
           std::vector<uint32_t>& candidates) {
  for (uint32_t page : touched) {
    table.NoteActivity(page);
  }
  table.AdvanceFrame(o, candidates);
}

// A host-buffer model of a guest window: UploadRanges marks the runs valid
// (and arms them) before the copy, as D3D12SharedMemory does, and copies guest
// memory; UploadShadowPages copies the shadows and marks nothing.
class HotModelSharedMemory final : public SharedMemory {
 public:
  HotModelSharedMemory(memory::Memory& memory, uint32_t base, uint32_t size)
      : SharedMemory(memory), host(size, 0), base_(base) {}
  void Initialize() { InitializeCommon(); }
  void Shutdown() { ShutdownCommon(); }
  std::vector<uint8_t> host;
  uint64_t upload_pages = 0;
  uint64_t shadow_pages = 0;
  bool shadow_supported = true;

 protected:
  bool SupportsShadowUploads() const override { return shadow_supported; }
  bool UploadShadowPages(const std::vector<uint32_t>& pages,
                         const std::vector<const uint8_t*>& sources) override {
    for (size_t i = 0; i < pages.size(); ++i) {
      const uint32_t address = pages[i] << page_size_log2();
      if (address >= base_ && address - base_ + kPage <= host.size()) {
        std::memcpy(&host[address - base_], sources[i], kPage);
      }
      ++shadow_pages;
    }
    return true;
  }

 private:
  bool UploadRanges(const std::vector<std::pair<uint32_t, uint32_t>>& runs) override {
    for (const auto& run : runs) {
      const uint32_t start = run.first << page_size_log2();
      const uint32_t length = run.second << page_size_log2();
      MakeRangeValid(start, length, false);
      for (uint32_t offset = 0; offset < length; offset += kPage) {
        const uint32_t address = start + offset;
        if (address >= base_ && address - base_ + kPage <= host.size()) {
          std::memcpy(&host[address - base_], memory().TranslatePhysical(address), kPage);
        }
      }
      upload_pages += run.second;
    }
    return true;
  }
  uint32_t base_;
};

template <typename T>
class ScopedCvar {
 public:
  ScopedCvar(T& cvar, T value) : cvar_(cvar), previous_(cvar) { cvar_ = value; }
  ~ScopedCvar() { cvar_ = previous_; }

 private:
  T& cvar_;
  T previous_;
};

// Guest pages in the 4 KiB physical heap (writable, committed), so the
// shared memory really arms them and guest stores really fault.
struct GuestWindow {
  memory::Memory memory;
  memory::PhysicalHeap* heap = nullptr;
  uint32_t virtual_address = 0;
  uint32_t physical = 0;
  uint32_t pages = 0;
  explicit GuestWindow(uint32_t page_count) : pages(page_count) {
    rex::InitLogging();
    REQUIRE(memory.Initialize());
    heap = static_cast<memory::PhysicalHeap*>(memory.LookupHeap(0xE0000000));
    REQUIRE(heap != nullptr);
    REQUIRE(
        heap->Alloc(kPage * page_count, kPage,
                    rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
                    rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite, false,
                    &virtual_address));
    physical = memory.GetPhysicalAddress(virtual_address);
    REQUIRE(physical != UINT32_MAX);
    for (uint32_t p = 0; p < page_count; ++p) {
      REQUIRE(memory.GetPhysicalAddress(virtual_address + p * kPage) == physical + p * kPage);
    }
  }
  uint8_t* guest(uint32_t page) {
    return memory.TranslateVirtual<uint8_t*>(virtual_address + page * kPage);
  }
  const uint8_t* phys(uint32_t page) { return memory.TranslatePhysical(physical + page * kPage); }
  uint64_t faults() { return memory.GetAccessDiagnosticSnapshot().non_mmio_write_fault_count; }
  uint64_t arms() { return memory.GetAccessDiagnosticSnapshot().watch_arm_calls; }
};

struct ModeCvars {
  ScopedCvar<bool> on;
  ScopedCvar<bool> verify;
  ScopedCvar<int32_t> k;
  ScopedCvar<int32_t> exit_equal;
  ScopedCvar<int32_t> max_mb;
  ModeCvars(Mode mode, int32_t k_value = 6, int32_t exit_equal_value = 32, int32_t mb = 16)
      : on(REXCVAR_GET(shared_memory_hot_compare), mode == Mode::kOn),
        verify(REXCVAR_GET(shared_memory_hot_compare_verify), mode == Mode::kVerify),
        k(REXCVAR_GET(shared_memory_hot_compare_k), k_value),
        exit_equal(REXCVAR_GET(shared_memory_hot_compare_exit_equal), exit_equal_value),
        max_mb(REXCVAR_GET(shared_memory_hot_compare_max_mb), mb) {}
};

bool RequestVb(SharedMemory& shared, uint32_t start, uint32_t length) {
  SharedMemory::ScopedRequestSource source(shared, SharedMemory::RequestSource::kVertex);
  return shared.RequestRange(start, length);
}

}  // namespace

TEST_CASE("l120 hot table: classification, hysteresis and cooldown", "[l120][shm_hot]") {
  HotPageTable table(64);
  Options o;
  o.mode = Mode::kOn;
  std::vector<uint32_t> candidates;
  std::vector<std::pair<uint32_t, ExitReason>> exits;
  // Touched in 5 of 8 frames: not enough; one more touched frame makes 6 of the last 8.
  const bool pattern[8] = {false, true, true, false, true, true, false, true};
  for (bool touched : pattern) {
    Frame(table, o, touched ? std::vector<uint32_t>{7} : std::vector<uint32_t>{}, candidates);
    CHECK(candidates.empty());
  }
  Frame(table, o, {7}, candidates);
  REQUIRE(candidates == std::vector<uint32_t>{7});
  table.Enter(7);
  CHECK(table.state(7) == State::kPending);
  CHECK(table.pending_count() == 1);
  std::vector<uint8_t> guest(kPage, 0x5A);
  REQUIRE(table.TakeShadow(7, guest.data(), o.MaxSlots()));
  CHECK(table.state(7) == State::kHot);
  CHECK(table.hot_count() == 1);
  CHECK(table.shadow_bytes() == kPage);
  // A hot page is never a candidate again; while it keeps changing it stays.
  for (int f = 0; f < 6; ++f) {
    Frame(table, o, {7}, candidates);
    CHECK(candidates.empty());
    table.CollectExits(o, exits);
    CHECK(exits.empty());
  }
  // Hysteresis: no change for 6 frames leaves 2 of 8 bits: it exits as cold.
  for (int f = 0; f < 5; ++f) {
    Frame(table, o, {}, candidates);
    table.CollectExits(o, exits);
    CHECK(exits.empty());
  }
  Frame(table, o, {}, candidates);
  table.CollectExits(o, exits);
  REQUIRE(exits.size() == 1);
  CHECK(exits[0] == std::make_pair(uint32_t(7), ExitReason::kCold));
  table.Exit(7, o.cooldown);
  CHECK(table.state(7) == State::kCold);
  CHECK(table.hot_count() == 0);
  CHECK(table.shadow_bytes() == 0);
  CHECK(table.cooldown(7) == o.cooldown);
  // The cooldown blocks a re-entry for 8 frames even when touched every frame.
  for (uint32_t f = 0; f < o.cooldown; ++f) {
    Frame(table, o, {7}, candidates);
    if (f + 1 < o.cooldown) {
      CHECK(candidates.empty());
    }
  }
  Frame(table, o, {7}, candidates);
  CHECK(candidates == std::vector<uint32_t>{7});
  // Static data: exit_equal consecutive equal compares.
  table.Enter(7);
  REQUIRE(table.TakeShadow(7, guest.data(), o.MaxSlots()));
  for (uint32_t i = 0; i < o.exit_equal; ++i) {
    CHECK(table.CompareEqual(7, guest.data(), 0, 16));
  }
  table.CollectExits(o, exits);
  REQUIRE(exits.size() == 1);
  CHECK(exits[0].second == ExitReason::kStatic);
  // A difference resets the run.
  guest[3] = 1;
  CHECK(!table.CompareEqual(7, guest.data(), 0, 16));
  CHECK(table.equal_run(7) == 0);
  // Taint: another source keeps the page out.
  HotPageTable t2(8);
  t2.Taint(2, 64);
  for (int f = 0; f < 10; ++f) {
    Frame(t2, o, {2}, candidates);
    CHECK(candidates.empty());
  }
  CHECK(shm_hot::ModeFromCvars(true, true) == Mode::kVerify);
  CHECK(shm_hot::ModeFromCvars(true, false) == Mode::kOn);
  CHECK(shm_hot::ModeFromCvars(false, false) == Mode::kOff);
  CHECK(shm_hot::SanitizeK(0) == 1);
  CHECK(shm_hot::SanitizeK(9) == 8);
  CHECK(shm_hot::SanitizeMaxMb(0) == 1);
  CHECK(shm_hot::SanitizeExitEqual(1000) == 255);
}

TEST_CASE("l120 hot table: shadow budget, eviction and slot reuse", "[l120][shm_hot]") {
  HotPageTable table(1024);
  Options o;
  o.mode = Mode::kOn;
  o.max_mb = 1;  // 256 slots
  REQUIRE(o.MaxSlots() == 256);
  std::vector<uint8_t> guest(kPage, 1);
  for (uint32_t p = 0; p < 256; ++p) {
    table.Enter(p);
    REQUIRE(table.TakeShadow(p, guest.data(), o.MaxSlots()));
  }
  CHECK(table.shadow_bytes() == 256u * kPage);
  CHECK(!table.HasFreeSlot(o.MaxSlots()));
  table.Enter(300);
  CHECK(!table.TakeShadow(300, guest.data(), o.MaxSlots()));
  CHECK(table.state(300) == State::kPending);
  // Every page changed this frame: nothing old enough to evict.
  std::vector<uint32_t> candidates;
  CHECK(table.EvictionCandidate(2) == UINT32_MAX);
  // Page 5 changes in later frames, the others do not: the oldest is not 5.
  for (int f = 0; f < 3; ++f) {
    Frame(table, o, {5, 300}, candidates);
  }
  const uint32_t victim = table.EvictionCandidate(2);
  REQUIRE(victim != UINT32_MAX);
  CHECK(victim != 5);
  table.Exit(victim, o.cooldown);
  CHECK(table.HasFreeSlot(o.MaxSlots()));
  std::vector<uint8_t> other(kPage, 9);
  REQUIRE(table.TakeShadow(300, other.data(), o.MaxSlots()));
  CHECK(table.Shadow(300)[0] == 9);
  CHECK(table.shadow_bytes() == 256u * kPage);
  CHECK(table.Shadow(5)[0] == 1);
}

TEST_CASE("l120 compare and copy order: the upload always equals the shadow", "[l120][shm_hot]") {
  HotPageTable table(4);
  Options o;
  std::vector<uint8_t> guest(kPage, 0);
  for (uint32_t i = 0; i < kPage; ++i) {
    guest[i] = uint8_t(i * 7);
  }
  table.Enter(1);
  REQUIRE(table.TakeShadow(1, guest.data(), o.MaxSlots()));
  // Only the requested bytes are compared.
  guest[100] ^= 0xFF;
  CHECK(table.CompareEqual(1, guest.data(), 200, 1000));
  CHECK(!table.CompareEqual(1, guest.data(), 64, 64));
  // The copy: guest -> shadow first; a guest write "during the upload" (after
  // the snapshot) does not reach the upload, which reads the shadow ...
  const uint8_t* source = table.CopyToShadow(1, guest.data());
  guest[2000] ^= 0x55;
  std::vector<uint8_t> upload(source, source + kPage);
  CHECK(std::memcmp(upload.data(), table.Shadow(1), kPage) == 0);
  // ... and the next compare of those bytes sees it.
  CHECK(!table.CompareEqual(1, guest.data(), 1990, 20));
  // RequestedSpan edges.
  CHECK(shm_hot::RequestedSpan(1, kPage, kPage).offset == 0);
  CHECK(shm_hot::RequestedSpan(1, kPage, kPage).length == kPage);
  CHECK(shm_hot::RequestedSpan(1, kPage - 10, 20).offset == 0);
  CHECK(shm_hot::RequestedSpan(1, kPage - 10, 20).length == 10);
  CHECK(shm_hot::RequestedSpan(1, 2 * kPage - 4, 100).offset == kPage - 4);
  CHECK(shm_hot::RequestedSpan(1, 2 * kPage - 4, 100).length == 4);
  CHECK(shm_hot::RequestedSpan(1, 2 * kPage, 100).length == 0);
  CHECK(shm_hot::RequestedSpan(1, 0, kPage).length == 0);
  CHECK(shm_hot::RequestedSpan(0xFFFFF, 0xFFFFF000u, 0x1000).length == kPage);
}

TEST_CASE("l120 SharedMemory on: a hot page is no longer armed, the compare decides",
          "[l120][shm_hot]") {
  GuestWindow w(8);
  HotModelSharedMemory shared(w.memory, w.physical, 8 * kPage);
  shared.Initialize();
  ModeCvars cvars(Mode::kOn);
  shared.WatchCensusFrameEnd();
  REQUIRE(shared.HotOptions().mode == Mode::kOn);
  const uint32_t page = 2;
  const uint32_t address = w.physical + page * kPage;
  // The guest rewrites page 2 every frame (a fault on the armed page), the
  // draw requests 256 bytes of it.
  uint8_t value = 1;
  int frame = 0;
  for (; frame < 12 && shared.HotSnapshot().hot_pages == 0; ++frame) {
    std::memset(w.guest(page) + 512, value++, 256);
    REQUIRE(RequestVb(shared, address + 512, 256));
    CHECK(std::memcmp(&shared.host[page * kPage + 512], w.phys(page) + 512, 256) == 0);
    shared.WatchCensusFrameEnd();
    // Pending: the next request takes the shadow.
    if (shared.HotSnapshot().pending_pages) {
      std::memset(w.guest(page) + 512, value++, 256);
      REQUIRE(RequestVb(shared, address + 512, 256));
    }
  }
  REQUIRE(shared.HotSnapshot().hot_pages == 1);
  const shm_hot::Counters c0 = shared.HotSnapshot();
  CHECK(c0.entries == 1);
  CHECK(c0.shadows_taken == 1);
  CHECK(!shared.IsRangeValidLockFree(address, kPage));  // the valid bit stays clear
  // From now on: no fault, no arm for page 2; equal requests copy nothing,
  // changed bytes are copied from the shadow.
  const uint64_t faults0 = w.faults();
  const uint64_t arms0 = w.arms();
  const uint64_t shadow0 = shared.shadow_pages;
  REQUIRE(RequestVb(shared, address + 512, 256));  // unchanged
  CHECK(shared.shadow_pages == shadow0);
  std::memset(w.guest(page) + 512, 0xEE, 256);  // no fault: not armed
  CHECK(w.faults() == faults0);
  REQUIRE(RequestVb(shared, address + 512, 256));
  CHECK(shared.shadow_pages == shadow0 + 1);
  CHECK(std::memcmp(&shared.host[page * kPage], w.phys(page), kPage) == 0);
  CHECK(w.arms() == arms0);
  const shm_hot::Counters c1 = shared.HotSnapshot();
  CHECK(c1.cmp == c0.cmp + 2);
  CHECK(c1.cmp_same == c0.cmp_same + 1);
  CHECK(c1.cmp_diff == c0.cmp_diff + 1);
  CHECK(c1.copies == c0.copies + 1);
  CHECK(c1.arms_skipped == c0.arms_skipped + 1);
  CHECK(c1.faults_hot[0] + c1.faults_hot[1] + c1.faults_hot[2] ==
        c0.faults_hot[0] + c0.faults_hot[1] + c0.faults_hot[2]);
  // A cold neighbour in the same 256 KiB block faults and the widened
  // invalidation covers page 2: the compare still decides (equal: no copy).
  REQUIRE(RequestVb(shared, w.physical + 5 * kPage, 64));
  std::memset(w.guest(5), 0x11, 64);  // fault on page 5 (armed)
  CHECK(w.faults() == faults0 + 1);
  REQUIRE(RequestVb(shared, address + 512, 256));
  CHECK(shared.shadow_pages == shadow0 + 1);
  CHECK(std::memcmp(&shared.host[page * kPage + 512], w.phys(page) + 512, 256) == 0);
  // Switching off drops the hot set; the page is uploaded and armed again.
  REXCVAR_GET(shared_memory_hot_compare) = false;
  shared.WatchCensusFrameEnd();
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().exits[uint32_t(ExitReason::kMode)] == 1);
  std::memset(w.guest(page), 0x22, 16);  // not armed: no fault, and invalid anyway
  REQUIRE(RequestVb(shared, address, 16));
  CHECK(shared.IsRangeValidLockFree(address, kPage));
  CHECK(shared.host[page * kPage] == 0x22);
  const uint64_t faults1 = w.faults();
  std::memset(w.guest(page), 0x23, 16);  // armed again: faults
  CHECK(w.faults() == faults1 + 1);
  CHECK(!shared.IsRangeValidLockFree(address, kPage));
  shared.Shutdown();
}

TEST_CASE("l120 hot pages with watches, GPU writes and other sources", "[l120][shm_hot]") {
  GuestWindow w(8);
  HotModelSharedMemory shared(w.memory, w.physical, 8 * kPage);
  shared.Initialize();
  ModeCvars cvars(Mode::kOn, 2);  // two of eight frames: quick entries
  shared.WatchCensusFrameEnd();
  int global_fires = 0;
  const auto global =
      shared.RegisterGlobalWatch([](const std::unique_lock<std::recursive_mutex>&, void* context,
                                    uint32_t, uint32_t, bool) { ++*static_cast<int*>(context); },
                                 &global_fires);
  const auto make_hot = [&](uint32_t page) {
    for (int f = 0; f < 10 && shared.HotSnapshot().hot_pages == 0; ++f) {
      std::memset(w.guest(page), uint8_t(f + 1), 64);
      REQUIRE(RequestVb(shared, w.physical + page * kPage, 64));
      shared.WatchCensusFrameEnd();
    }
    REQUIRE(RequestVb(shared, w.physical + page * kPage, 64));
  };
  // A page with a range watch is refused at entry (texture). A watch is
  // cancelled when it fires, so it is registered again after every upload
  // (as the texture cache does after a reload); one live watch at a time.
  int watch_fired = 0;
  const auto count_watch = [](const std::unique_lock<std::recursive_mutex>&, void* context, void*,
                              uint64_t, bool) { ++*static_cast<int*>(context); };
  SharedMemory::WatchHandle watch = nullptr;
  for (int f = 0; f < 6; ++f) {
    std::memset(w.guest(6), uint8_t(f + 1), 64);
    REQUIRE(RequestVb(shared, w.physical + 6 * kPage, 64));
    watch =
        shared.WatchMemoryRange(w.physical + 6 * kPage, 16, count_watch, &watch_fired, nullptr, 0);
    shared.WatchCensusFrameEnd();
  }
  CHECK(shared.HotSnapshot().refused[uint32_t(shm_hot::Refusal::kTexture)] >= 1);
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().pending_pages == 0);
  CHECK(watch_fired >= 4);
  shared.UnwatchMemoryRange(watch);
  // A hot page: a change found by the compare fires the global watches.
  make_hot(1);
  REQUIRE(shared.HotSnapshot().hot_pages == 1);
  const int fires0 = global_fires;
  std::memset(w.guest(1), 0x77, 64);
  REQUIRE(RequestVb(shared, w.physical + kPage, 64));
  CHECK(global_fires == fires0 + 1);
  // A watch registered over it: the page leaves and is armed at its next
  // request, so the watch fires on the next write.
  watch_fired = 0;
  const auto watch2 =
      shared.WatchMemoryRange(w.physical + kPage, 64, count_watch, &watch_fired, nullptr, 0);
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().exits[uint32_t(ExitReason::kWatch)] == 1);
  REQUIRE(RequestVb(shared, w.physical + kPage, 64));
  CHECK(shared.IsRangeValidLockFree(w.physical + kPage, kPage));
  std::memset(w.guest(1), 0x78, 8);
  CHECK(watch_fired == 1);
  (void)watch2;
  // GPU writes take a page out before the GPU data becomes valid.
  make_hot(3);
  REQUIRE(shared.HotSnapshot().hot_pages == 1);
  shared.RangeWrittenByGpu(w.physical + 3 * kPage, 32);
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().exits[uint32_t(ExitReason::kGpu)] == 1);
  CHECK(shared.IsRangeValidLockFree(w.physical + 3 * kPage, kPage));
  // A page that qualifies but holds GPU-written data at the frame end is
  // refused (gpu): page 7 uploaded in two frames, GPU-written in the second.
  for (int f = 0; f < 2; ++f) {
    std::memset(w.guest(7), uint8_t(f + 1), 64);
    REQUIRE(RequestVb(shared, w.physical + 7 * kPage, 64));
    if (f == 1) {
      shared.RangeWrittenByGpu(w.physical + 7 * kPage, 64);
    }
    shared.WatchCensusFrameEnd();
  }
  CHECK(shared.HotSnapshot().refused[uint32_t(shm_hot::Refusal::kGpu)] == 1);
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().pending_pages == 0);
  // A texture request takes a hot page out; the page is uploaded and armed.
  make_hot(4);
  REQUIRE(shared.HotSnapshot().hot_pages == 1);
  std::memset(w.guest(4), 0x44, 64);
  {
    SharedMemory::ScopedRequestSource source(shared, SharedMemory::RequestSource::kTexture);
    REQUIRE(shared.RequestRange(w.physical + 4 * kPage, kPage));
  }
  CHECK(shared.HotSnapshot().hot_pages == 0);
  CHECK(shared.HotSnapshot().exits[uint32_t(ExitReason::kSource)] == 1);
  CHECK(shared.IsRangeValidLockFree(w.physical + 4 * kPage, kPage));
  CHECK(shared.host[4 * kPage] == 0x44);
  // A reset (ClearCache / InvalidateAllPages) drops the hot set.
  make_hot(0);
  REQUIRE(shared.HotSnapshot().hot_pages == 1);
  shared.InvalidateAllPages();
  shared.WatchCensusFrameEnd();
  CHECK(shared.HotSnapshot().hot_pages == 0);
  shared.UnregisterGlobalWatch(global);
  shared.Shutdown();
}

TEST_CASE("l120 static exit re-arms; verify counts without changing behaviour", "[l120][shm_hot]") {
  {
    GuestWindow w(4);
    HotModelSharedMemory shared(w.memory, w.physical, 4 * kPage);
    shared.Initialize();
    ModeCvars cvars(Mode::kOn, 2, 4);
    shared.WatchCensusFrameEnd();
    for (int f = 0; f < 10 && shared.HotSnapshot().hot_pages == 0; ++f) {
      std::memset(w.guest(1), uint8_t(f + 1), 64);
      REQUIRE(RequestVb(shared, w.physical + kPage, 64));
      shared.WatchCensusFrameEnd();
      REQUIRE(RequestVb(shared, w.physical + kPage, 64));
    }
    REQUIRE(shared.HotSnapshot().hot_pages == 1);
    for (int i = 0; i < 4; ++i) {
      REQUIRE(RequestVb(shared, w.physical + kPage, 64));
    }
    shared.WatchCensusFrameEnd();
    CHECK(shared.HotSnapshot().hot_pages == 0);
    CHECK(shared.HotSnapshot().exits[uint32_t(ExitReason::kStatic)] == 1);
    REQUIRE(RequestVb(shared, w.physical + kPage, 64));
    CHECK(shared.IsRangeValidLockFree(w.physical + kPage, kPage));
    const uint64_t faults = w.faults();
    std::memset(w.guest(1), 0x99, 4);
    CHECK(w.faults() == faults + 1);
    shared.Shutdown();
  }
  {
    GuestWindow w(4);
    HotModelSharedMemory shared(w.memory, w.physical, 4 * kPage);
    shared.Initialize();
    ModeCvars cvars(Mode::kVerify, 2);
    shared.WatchCensusFrameEnd();
    REQUIRE(shared.HotOptions().mode == Mode::kVerify);
    for (int f = 0; f < 10 && shared.HotSnapshot().hot_pages == 0; ++f) {
      std::memset(w.guest(1), uint8_t(f + 1), 64);
      REQUIRE(RequestVb(shared, w.physical + kPage, 64));
      shared.WatchCensusFrameEnd();
      std::memset(w.guest(1), uint8_t(f + 20), 64);
      REQUIRE(RequestVb(shared, w.physical + kPage, 64));
    }
    REQUIRE(shared.HotSnapshot().hot_pages == 1);
    // Verify keeps the old path: the page is valid and armed, writes fault.
    CHECK(shared.IsRangeValidLockFree(w.physical + kPage, kPage));
    const shm_hot::Counters c0 = shared.HotSnapshot();
    const uint64_t faults0 = w.faults();
    std::memset(w.guest(1), 0x31, 64);
    CHECK(w.faults() == faults0 + 1);
    REQUIRE(RequestVb(shared, w.physical + kPage, 64));  // invalid, changed
    REQUIRE(RequestVb(shared, w.physical + kPage, 64));  // valid, same
    std::memset(w.guest(1) + 2048, 0x31, 4);             // fault, other bytes
    REQUIRE(RequestVb(shared, w.physical + kPage, 64));  // invalid, same (false invalidation)
    std::memset(w.guest(1), 0x31, 64);                   // fault, the same bytes again
    REQUIRE(RequestVb(shared, w.physical + kPage, 64));  // invalid, same, faulted
    const shm_hot::Counters c1 = shared.HotSnapshot();
    CHECK(c1.cmp_diff_invalid == c0.cmp_diff_invalid + 1);
    CHECK(c1.cmp_same_valid == c0.cmp_same_valid + 1);
    CHECK(c1.cmp_same_invalid == c0.cmp_same_invalid + 2);
    CHECK(c1.cmp_same_but_faulted == c0.cmp_same_but_faulted + 2);
    CHECK(c1.cmp_diff_valid == 0);
    CHECK(c1.faults_hot[0] + c1.faults_hot[1] + c1.faults_hot[2] >=
          c0.faults_hot[0] + c0.faults_hot[1] + c0.faults_hot[2] + 3);
    CHECK(std::memcmp(&shared.host[kPage], w.phys(1), kPage) == 0);
    shared.Shutdown();
  }
}

TEST_CASE("l120 randomized model: the host buffer equals the old path's", "[l120][shm_hot]") {
  constexpr uint32_t kPages = 24;
  struct Result {
    std::vector<std::vector<uint8_t>> requested;  // host bytes of each request
    uint64_t faults = 0;
    uint64_t arms = 0;
    shm_hot::Counters hot;
  };
  const auto run = [&](Mode mode) {
    Result result;
    GuestWindow w(kPages);
    HotModelSharedMemory shared(w.memory, w.physical, kPages * kPage);
    shared.Initialize();
    ModeCvars cvars(mode, 3, 24);
    shared.WatchCensusFrameEnd();
    std::mt19937 rng(120);
    const uint64_t faults0 = w.faults();
    const uint64_t arms0 = w.arms();
    for (int frame = 0; frame < 60; ++frame) {
      const int ops = 20 + int(rng() % 30);
      for (int op = 0; op < ops; ++op) {
        const uint32_t kind = rng() % 10;
        // Pages 0-7 are a ring rewritten often, 8-15 sometimes, 16-23 rarely.
        const uint32_t band = rng() % 10 < 6 ? 0 : (rng() % 10 < 7 ? 1 : 2);
        const uint32_t page = band * 8 + rng() % 8;
        const uint32_t offset = rng() % kPage;
        const uint32_t length = 1 + rng() % std::min<uint32_t>(kPage - offset + kPage, 2 * kPage);
        if (kind < 4 && (band == 0 || rng() % 4 == 0)) {
          // A guest write: new bytes, or the same bytes again.
          const uint32_t n = std::min<uint32_t>(length, (kPages - page) * kPage - offset);
          if (rng() % 5 == 0) {
            std::vector<uint8_t> same(w.guest(page) + offset, w.guest(page) + offset + n);
            std::memcpy(w.guest(page) + offset, same.data(), n);
          } else {
            const uint8_t v = uint8_t(rng());
            std::memset(w.guest(page) + offset, v, n);
          }
        } else if (kind == 9 && rng() % 8 == 0) {
          // Another source now and then.
          SharedMemory::ScopedRequestSource source(shared, SharedMemory::RequestSource::kTexture);
          REQUIRE(shared.RequestRange(w.physical + page * kPage, kPage));
        } else {
          const uint32_t start = page * kPage + offset;
          const uint32_t n = std::min<uint32_t>(length, kPages * kPage - start);
          REQUIRE(RequestVb(shared, w.physical + start, n));
          // What the GPU reads right after the request: the host bytes of the
          // requested range must equal the guest bytes.
          REQUIRE(std::memcmp(&shared.host[start], w.phys(0) + start, n) == 0);
          result.requested.emplace_back(shared.host.begin() + start,
                                        shared.host.begin() + start + n);
        }
      }
      shared.WatchCensusFrameEnd();
    }
    result.faults = w.faults() - faults0;
    result.arms = w.arms() - arms0;
    result.hot = shared.HotSnapshot();
    shared.Shutdown();
    return result;
  };
  const Result off = run(Mode::kOff);
  const Result verify = run(Mode::kVerify);
  const Result on = run(Mode::kOn);
  REQUIRE(off.requested.size() == on.requested.size());
  REQUIRE(off.requested == on.requested);
  REQUIRE(off.requested == verify.requested);
  // Verify changes nothing: the same protection traffic as off.
  CHECK(verify.faults == off.faults);
  CHECK(verify.arms == off.arms);
  CHECK(verify.hot.cmp_diff_valid == 0);
  CHECK(verify.hot.entries > 0);
  CHECK(verify.hot.cmp > 0);
  // On saves protection traffic once pages are hot.
  CHECK(on.hot.entries > 0);
  CHECK(on.hot.cmp > 0);
  CHECK(on.faults < off.faults);
  CHECK(on.arms < off.arms);
  WARN("faults off " << off.faults << " on " << on.faults << " arms off " << off.arms << " on "
                     << on.arms);
}

TEST_CASE("l120 micro-benchmark: compare and copy of a hot page", "[l120][shm_hot]") {
  // Not a gate: the cost per compare on this machine (the shadow and the guest
  // page in cache, as for repeated requests of a hot page).
  HotPageTable table(2);
  Options o;
  std::vector<uint8_t> guest(kPage, 0x3C);
  table.Enter(1);
  REQUIRE(table.TakeShadow(1, guest.data(), o.MaxSlots()));
  const auto best_ns = [&](uint32_t length, bool copy) {
    double best = 1e30;
    for (int round = 0; round < 3; ++round) {
      constexpr int kCalls = 200000;
      uint64_t equal = 0;
      const auto begin = std::chrono::steady_clock::now();
      for (int i = 0; i < kCalls; ++i) {
        if (copy) {
          equal += table.CopyToShadow(1, guest.data())[i & 63];
        } else {
          equal += table.CompareEqual(1, guest.data(), 0, length) ? 1 : 0;
        }
      }
      const double ns = double(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                   std::chrono::steady_clock::now() - begin)
                                   .count()) /
                        kCalls;
      CHECK(equal > 0);
      best = std::min(best, ns);
    }
    return best;
  };
  const double full = best_ns(kPage, false);
  const double span = best_ns(256, false);
  const double copy = best_ns(kPage, true);
  WARN("l120 compare 4 KiB " << full << " ns, compare 256 B " << span
                             << " ns, guest->shadow copy 4 KiB " << copy << " ns");
  CHECK(full > 0.0);
}
TEST_CASE("l120 MCLA_SHM_HOT lines", "[l120][shm_hot]") {
  Options o;
  o.mode = Mode::kVerify;
  const std::string config = shm_hot::FormatConfigLine(o, 42);
  CHECK(config ==
        "MCLA_SHM_HOT v=1 kind=config mode=verify k=6 m=8 exit_k=2 exit_equal=32 max_mb=16 "
        "cooldown=8 frame=42");
  shm_hot::Counters p, c;
  c.frames = 10;
  c.hot_page_frames = 50;
  c.hot_pages = 5;
  c.shadow_bytes = 5 * kPage;
  c.shadow_bytes_peak = 6 * kPage;
  c.entries = 6;
  c.exits[uint32_t(ExitReason::kCold)] = 1;
  c.refused[uint32_t(shm_hot::Refusal::kTexture)] = 2;
  c.cmp = 100;
  c.cmp_bytes = 4096 * 10;
  c.cmp_same = 90;
  c.cmp_diff = 10;
  c.cmp_same_invalid = 30;
  c.copies = 10;
  c.faults_hot[1] = 7;
  const std::string line = shm_hot::FormatLine("minute", 3, p, c, 1000.0, o);
  CHECK(line.rfind("MCLA_SHM_HOT v=1 reason=minute seq=3 mode=verify k=6 frames=10 hot_pages=5 "
                   "pending=0 hot_pages_avg=5.0 shadow_mb=0.02 shadow_mb_peak=0.02 entries=6 "
                   "shadows=0 exits=static:0,cold:1,watch:0,gpu:0,src:0,budget:0,stale:0,mode:0 "
                   "refused=texture:2,gpu:0,cap:0,other:0 cmp=100 cmp_kb=40 cmp_same=90 "
                   "cmp_diff=10 ",
                   0) == 0);
  CHECK(line.find(" cmp_diff_valid=0 ") != std::string::npos);
  CHECK(line.find(" copies=10 copies_kb=40 ") != std::string::npos);
  CHECK(line.find(" faults_hot=cp:0,render:7,other:0 bad=0") != std::string::npos);
  CHECK(shm_hot::FormatBadLine(1, 0x123, 16, 32, "vb", Mode::kVerify, 9) ==
        "MCLA_SHM_HOT_BAD v=1 n=1 kind=diff_valid page=0x00123000 off=16 len=32 src=vb "
        "mode=verify frame=9");
}

}  // namespace rex::graphics::test
