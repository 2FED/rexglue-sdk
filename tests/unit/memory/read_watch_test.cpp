#include <catch2/catch_test_macros.hpp>

#include <atomic>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <vector>

#include <rex/logging.h>
#include <rex/memory/read_watch.h>
#include <rex/memory/utils.h>
#include <rex/system/xmemory.h>

using namespace rex::memory;

TEST_CASE("l92 read watch key state: deliver, armed, first access, disarmed",
          "[memory][read_watch]") {
  ReadWatchKeyState s;
  CHECK_FALSE(ReadWatchOnFault(s));
  CHECK(ReadWatchOnDeliver(s, 10, 100, true) == ReadWatchDeliverAction::kArm);
  CHECK(s.armed);
  CHECK(s.frame == 10);
  // Still armed: only the clock moves.
  CHECK(ReadWatchOnDeliver(s, 11, 104, true) == ReadWatchDeliverAction::kRefresh);
  CHECK(s.frame == 11);
  CHECK(s.submission == 104);
  // The first access disarms; a second one is not a hit.
  CHECK(ReadWatchOnFault(s));
  CHECK_FALSE(s.armed);
  CHECK_FALSE(ReadWatchOnFault(s));
  CHECK(s.faults == 1);
  // Over the cap: not armed, only counted; a refresh is unaffected.
  CHECK(ReadWatchOnDeliver(s, 12, 108, false) == ReadWatchDeliverAction::kSuppressed);
  CHECK_FALSE(s.armed);
  CHECK(ReadWatchOnDeliver(s, 13, 112, true) == ReadWatchDeliverAction::kArm);
  CHECK(ReadWatchOnDeliver(s, 14, 116, false) == ReadWatchDeliverAction::kRefresh);
  CHECK(s.deliveries == 5);
  CHECK(ReadWatchAge(14, 11) == 3);
  CHECK(ReadWatchAge(3, 11) == 0);
}

TEST_CASE("l92 read watch budget caps lines and arming per minute", "[memory][read_watch]") {
  ReadWatchBudget b;
  b.line_cap = 2;
  b.fault_cap = 3;
  CHECK(b.TakeLine());
  CHECK(b.TakeLine());
  CHECK_FALSE(b.TakeLine());
  CHECK(b.lines_dropped == 1);
  CHECK(b.ArmAllowed());
  b.NoteFaults(2);
  CHECK(b.ArmAllowed());
  b.NoteFaults(1);
  CHECK_FALSE(b.ArmAllowed());
  b.ResetMinute();
  CHECK(b.ArmAllowed());
  CHECK(b.TakeLine());
  ReadWatchBudget defaults;
  CHECK(defaults.line_cap == kReadWatchLineCapPerMinute);
  CHECK(defaults.fault_cap == kReadWatchFaultCapPerMinute);
}

TEST_CASE("l92 read watch page ownership and registry", "[memory][read_watch]") {
  ReadWatchPageOwnership o;
  const uint64_t p = ReadWatchPageId(2, 77);
  CHECK(p == ((uint64_t(2) << 32) | 77));
  CHECK(o.Acquire(p));
  CHECK_FALSE(o.Acquire(p));
  CHECK(o.Held(p));
  CHECK_FALSE(o.Release(p));
  CHECK(o.Release(p));
  CHECK_FALSE(o.Held(p));
  CHECK_FALSE(o.Release(p));

  ReadWatchRegistry r(2);
  ReadWatchEntry* a = r.GetOrAdd(1, 0x1000, 0x800);
  ReadWatchEntry* b = r.GetOrAdd(2, 0x1800, 0x1000);
  REQUIRE(a);
  REQUIRE(b);
  a->state.armed = true;
  b->state.armed = true;
  // Full of armed keys.
  CHECK(r.GetOrAdd(3, 0x9000, 0x10) == nullptr);
  // In-range key first, then a key sharing the page.
  CHECK(r.at(r.FindHit(0x1900)).key == 2);
  CHECK(r.at(r.FindHit(0x1100)).key == 1);
  CHECK(r.ArmedOnPage(0x1FFF).size() == 2);
  CHECK(r.ArmedOnPage(0x2000).size() == 1);
  CHECK(r.FindHit(0x5000) == SIZE_MAX);
  CHECK(r.armed_count() == 2);
  // A disarmed key is recycled.
  r.Find(1)->state.armed = false;
  ReadWatchEntry* c = r.GetOrAdd(3, 0x9000, 0x10);
  REQUIRE(c);
  CHECK(r.Find(1) == nullptr);
  CHECK(r.Find(3)->base == 0x9000);
  CHECK(r.size() == 2);

  std::unordered_map<uint64_t, uint64_t> counts = {{5, 2}, {7, 9}, {3, 2}};
  CHECK(FormatReadWatchTop(counts, 2, [](uint64_t k) { return std::to_string(k); }) == "7:9,3:2");
  CHECK(FormatReadWatchTop(std::unordered_map<uint64_t, uint64_t>{}, 2,
                           [](uint64_t k) { return std::to_string(k); }) == "-");
}

#if REX_PLATFORM_WIN32
namespace {

constexpr uint32_t kReadWrite = kMemoryProtectRead | kMemoryProtectWrite;

struct ReadWatchedMemory {
  Memory memory;
  PhysicalHeap* heap = nullptr;
  uint32_t address = 0;
  uint32_t physical = 0;
  uint32_t page_size = uint32_t(rex::memory::page_size());

  explicit ReadWatchedMemory(uint32_t pages) {
    rex::InitLogging();
    REQUIRE(memory.Initialize());
    heap = static_cast<PhysicalHeap*>(memory.LookupHeap(0xE0000000));
    REQUIRE(heap != nullptr);
    REQUIRE(heap->Alloc(page_size * pages, page_size,
                        kMemoryAllocationReserve | kMemoryAllocationCommit, kReadWrite, false,
                        &address));
    physical = memory.GetPhysicalAddress(address);
    REQUIRE(physical != UINT32_MAX);
  }

  PageAccess HostAccess(uint32_t page) {
    size_t length = page_size;
    PageAccess access;
    REQUIRE(QueryProtect(memory.TranslateVirtual(address + page * page_size), length, access));
    return access;
  }
  volatile uint8_t* Byte(uint32_t offset) {
    return memory.TranslateVirtual<volatile uint8_t*>(address + offset);
  }
  uint64_t Key(uint32_t offset, uint32_t length) const {
    return (uint64_t(physical + offset) << 32) | length;
  }
  void Deliver(uint32_t offset, uint32_t length) {
    memory.ReadWatchDeliver(Key(offset, length), physical + offset, length, true);
  }
  std::vector<ReadWatchHit> Hits() {
    std::vector<ReadWatchHit> hits;
    memory.ReadWatchTakeHits(hits);
    return hits;
  }
};

std::pair<uint32_t, uint32_t> CountInvalidation(void* context, uint32_t first, uint32_t length,
                                                bool) {
  static_cast<std::atomic<uint64_t>*>(context)->fetch_add(1, std::memory_order_relaxed);
  return {first, length};
}

}  // namespace

TEST_CASE("l92 read watch faults once per delivery and restores the protection",
          "[memory][read_watch]") {
  ReadWatchedMemory f(2);
  *f.Byte(16) = 0x42;
  f.memory.ReadWatchSetClock(5, 50);
  f.Deliver(0, 64);
  CHECK(f.memory.ReadWatchActive());
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  CHECK(f.HostAccess(1) == PageAccess::kReadWrite);
  f.memory.ReadWatchSetClock(7, 53);
  CHECK(*f.Byte(16) == 0x42);
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  // No second fault until the next delivery.
  CHECK(*f.Byte(17) == 0);
  std::vector<ReadWatchHit> hits = f.Hits();
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].key == f.Key(0, 64));
  CHECK(hits[0].fault_guest == f.address + 16);
  CHECK(hits[0].fault_physical == f.physical + 16);
  CHECK(hits[0].in_range);
  CHECK_FALSE(hits[0].is_write);
  CHECK(hits[0].host_pc != 0);
  CHECK(hits[0].guest_lr == 0);
  CHECK(hits[0].collateral == 0);
  CHECK(ReadWatchAge(hits[0].fault_frame, hits[0].deliver_frame) == 2);
  CHECK(ReadWatchAge(hits[0].fault_submission, hits[0].deliver_submission) == 3);
  // A write hit outside the key's bytes on the same page.
  f.Deliver(0, 64);
  *f.Byte(1000) = 0x11;
  CHECK(*f.Byte(1000) == 0x11);
  hits = f.Hits();
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].is_write);
  CHECK_FALSE(hits[0].in_range);
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  ReadWatchCounters c = f.memory.ReadWatchTakeCounters();
  CHECK(c.deliveries == 2);
  CHECK(c.arms == 2);
  CHECK(c.faults == 2);
  CHECK(c.write_faults == 1);
  CHECK(c.protect_failures == 0);
  CHECK(c.arm_mismatch_pages == 0);
  CHECK(f.memory.ReadWatchArmedKeys() == 0);
}

TEST_CASE("l92 read watch keeps write-watch invalidation exact", "[memory][read_watch]") {
  ReadWatchedMemory f(1);
  std::atomic<uint64_t> callbacks{0};
  void* handle = f.memory.RegisterPhysicalMemoryInvalidationCallback(CountInvalidation, &callbacks);
  f.heap->EnableAccessCallbacks(f.physical, f.page_size, true, false);
  CHECK(f.HostAccess(0) == PageAccess::kReadOnly);
  // Armed over the write watch, a read restores read-only (still watched).
  f.Deliver(0, 32);
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  CHECK(*f.Byte(4) == 0);
  CHECK(f.HostAccess(0) == PageAccess::kReadOnly);
  CHECK(callbacks.load() == 0);
  // The write then takes the write-watch path once.
  f.Deliver(0, 32);
  *f.Byte(8) = 0x5A;
  CHECK(*f.Byte(8) == 0x5A);
  CHECK(callbacks.load() == 1);
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  // A write-watch arm while read-armed replaces the no access; the next
  // delivery notices it and arms again over the write watch.
  f.Deliver(0, 32);
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  f.heap->EnableAccessCallbacks(f.physical, f.page_size, true, false);
  CHECK(f.HostAccess(0) == PageAccess::kReadOnly);
  f.Deliver(0, 32);
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  CHECK(*f.Byte(8) == 0x5A);
  CHECK(f.HostAccess(0) == PageAccess::kReadOnly);
  *f.Byte(9) = 0x6B;
  CHECK(callbacks.load() == 2);
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  // Switching off restores every armed page.
  f.Deliver(0, 32);
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  f.memory.ReadWatchDisarmAll();
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  CHECK_FALSE(f.memory.ReadWatchActive());
  CHECK(f.memory.ReadWatchTakeCounters().protect_failures == 0);
  f.memory.UnregisterPhysicalMemoryInvalidationCallback(handle);
}

TEST_CASE("l92 read watch shares pages between keys and skips foreign protection",
          "[memory][read_watch]") {
  ReadWatchedMemory f(2);
  // Two keys on page 0, the second also covering page 1.
  f.Deliver(0, 0x100);
  f.Deliver(0x800, f.page_size);
  CHECK(f.HostAccess(0) == PageAccess::kNoAccess);
  CHECK(f.HostAccess(1) == PageAccess::kNoAccess);
  CHECK(*f.Byte(0x900) == 0);
  std::vector<ReadWatchHit> hits = f.Hits();
  REQUIRE(hits.size() == 1);
  CHECK(hits[0].key == f.Key(0x800, f.page_size));
  CHECK(hits[0].in_range);
  CHECK(hits[0].collateral == 1);
  // Both keys disarmed: both pages back.
  CHECK(f.HostAccess(0) == PageAccess::kReadWrite);
  CHECK(f.HostAccess(1) == PageAccess::kReadWrite);
  ReadWatchCounters c = f.memory.ReadWatchTakeCounters();
  CHECK(c.arm_shared_pages == 1);
  CHECK(c.collateral == 1);
  // A page whose host protection differs from its canonical one is never
  // touched (and so never restored).
  REQUIRE(
      Protect(f.memory.TranslateVirtual(f.address), f.page_size, PageAccess::kReadOnly, nullptr));
  f.Deliver(0, 0x100);
  CHECK(f.HostAccess(0) == PageAccess::kReadOnly);
  CHECK(f.memory.ReadWatchArmedKeys() == 0);
  c = f.memory.ReadWatchTakeCounters();
  CHECK(c.arm_mismatch_pages == 1);
  CHECK(c.arm_pages == 0);
  REQUIRE(
      Protect(f.memory.TranslateVirtual(f.address), f.page_size, PageAccess::kReadWrite, nullptr));
  f.memory.ReadWatchDisarmAll();
}
#endif
