// M11 l119: the port of Xenia Canary aed81ca9 (BSD-3; unwatched invalidation
// on protect-to-writable, decommit and release; memory_invalidate_unwatched),
// the TSC-only protection timing, the write faults by thread class and the
// start-up fault round-trip probe (MCLA_FAULT_PROBE).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>
#include <vector>

#include <rex/cvar.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/perf/perf_split.h>
#include <rex/system/watch_census.h>
#include <rex/system/xmemory.h>
#include <rex/thread.h>

namespace {

constexpr uint32_t kRead = rex::memory::kMemoryProtectRead;
constexpr uint32_t kReadWrite = rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWrite;
constexpr uint32_t kReadWriteCombine =
    rex::memory::kMemoryProtectRead | rex::memory::kMemoryProtectWriteCombine;

class ScopedBool {
 public:
  ScopedBool(bool& cvar, bool value) : cvar_(cvar), previous_(cvar) { cvar_ = value; }
  ~ScopedBool() { cvar_ = previous_; }

 private:
  bool& cvar_;
  bool previous_;
};

struct Fixture {
  rex::memory::Memory memory;
  rex::memory::PhysicalHeap* heap = nullptr;
  uint32_t address = 0;
  uint32_t physical = 0;
  uint32_t page_size = uint32_t(rex::memory::page_size());
  struct Call {
    uint32_t first;
    uint32_t length;
    bool exact;
  };
  std::vector<Call> calls;
  void* handle = nullptr;

  explicit Fixture(uint32_t pages, uint32_t protect = kReadWrite) {
    rex::InitLogging();
    REQUIRE(memory.Initialize());
    heap = static_cast<rex::memory::PhysicalHeap*>(memory.LookupHeap(0xE0000000));
    REQUIRE(heap != nullptr);
    REQUIRE(
        heap->Alloc(page_size * pages, page_size,
                    rex::memory::kMemoryAllocationReserve | rex::memory::kMemoryAllocationCommit,
                    protect, false, &address));
    physical = memory.GetPhysicalAddress(address);
    REQUIRE(physical != UINT32_MAX);
    handle = memory.RegisterPhysicalMemoryInvalidationCallback(
        [](void* context, uint32_t first, uint32_t length, bool exact) {
          static_cast<Fixture*>(context)->calls.push_back({first, length, exact});
          return std::pair<uint32_t, uint32_t>{first, length};
        },
        this);
  }
  ~Fixture() { memory.UnregisterPhysicalMemoryInvalidationCallback(handle); }

  void Arm(uint32_t first, uint32_t count = 1) {
    heap->EnableAccessCallbacks(physical + first * page_size, count * page_size, true, false);
  }
};

}  // namespace

TEST_CASE("l119 M3: protect-to-writable invalidates an unwatched range (Canary aed81ca9)",
          "[l119][memory]") {
  bool& on = REXCVAR_GET(memory_invalidate_unwatched);
  for (const bool enabled : {true, false}) {
    ScopedBool scoped(on, enabled);
    // Read-only when it was made valid: the arm skips it (no watch).
    Fixture f(4, kRead);
    f.Arm(0, 4);
    const auto before = f.memory.GetAccessDiagnosticSnapshot();
    CHECK(before.watch_arm_calls == 0);
    REQUIRE(f.heap->Protect(f.address + f.page_size, 2 * f.page_size, kReadWrite));
    const auto after = f.memory.GetAccessDiagnosticSnapshot();
    if (enabled) {
      REQUIRE(f.calls.size() == 1);
      CHECK(f.calls[0].exact);
      CHECK(f.calls[0].first == f.physical + f.page_size);
      CHECK(f.calls[0].length == 2 * f.page_size);
      CHECK(after.unwatched_invalidation_calls == before.unwatched_invalidation_calls + 1);
      CHECK(after.unwatched_invalidation_pages == before.unwatched_invalidation_pages + 2);
    } else {
      CHECK(f.calls.empty());
      CHECK(after.unwatched_invalidation_calls == before.unwatched_invalidation_calls);
    }
    // Making it read-only again never invalidates.
    f.calls.clear();
    REQUIRE(f.heap->Protect(f.address, 4 * f.page_size, kRead));
    CHECK(f.calls.empty());
  }
}

TEST_CASE("l119 M3: write-combine counts as writable only with the port", "[l119][memory]") {
  bool& on = REXCVAR_GET(memory_invalidate_unwatched);
  for (const bool enabled : {true, false}) {
    ScopedBool scoped(on, enabled);
    Fixture f(2, kRead);
    REQUIRE(f.heap->Protect(f.address, 2 * f.page_size, kReadWriteCombine));
    CHECK(f.calls.size() == (enabled ? 1u : 0u));
  }
}

TEST_CASE("l119 M3: decommit and release invalidate unwatched ranges", "[l119][memory]") {
  bool& on = REXCVAR_GET(memory_invalidate_unwatched);
  for (const bool enabled : {true, false}) {
    ScopedBool scoped(on, enabled);
    Fixture f(4);
    // No watch armed anywhere.
    REQUIRE(f.heap->Decommit(f.address, f.page_size));
    CHECK(f.calls.size() == (enabled ? 1u : 0u));
    if (enabled) {
      CHECK(f.calls[0].exact);
      CHECK(f.calls[0].first == f.physical);
      CHECK(f.calls[0].length == f.page_size);
    }
    f.calls.clear();
    REQUIRE(f.heap->Release(f.address));
    CHECK(f.calls.size() == (enabled ? 1u : 0u));
  }
}

TEST_CASE("l119 M3: watched ranges invalidate in both modes, unprotected as before",
          "[l119][memory]") {
  bool& on = REXCVAR_GET(memory_invalidate_unwatched);
  for (const bool enabled : {true, false}) {
    ScopedBool scoped(on, enabled);
    Fixture f(2);
    f.Arm(0, 2);
    const auto armed = f.memory.GetAccessDiagnosticSnapshot();
    CHECK(armed.watch_arm_calls == 1);
    // Protect to writable on a watched range: exact invalidation, no disarm
    // call (unprotect false; the guest protect itself sets the protection).
    REQUIRE(f.heap->Protect(f.address, 2 * f.page_size, kReadWrite));
    REQUIRE(f.calls.size() == 1);
    CHECK(f.calls[0].exact);
    const auto after = f.memory.GetAccessDiagnosticSnapshot();
    CHECK(after.watch_disarm_calls == armed.watch_disarm_calls);
    CHECK(after.unwatched_invalidation_calls == armed.unwatched_invalidation_calls);
  }
}

TEST_CASE("l119 M3: a write fault on an unwatched page is not a callback", "[l119][memory]") {
  // The fault side is unchanged (the port touches only the three guest calls).
  Fixture f(1);
  auto* byte = f.memory.TranslateVirtual<volatile uint8_t*>(f.address);
  *byte = 1;
  CHECK(f.calls.empty());
  CHECK(f.memory.GetAccessDiagnosticSnapshot().unwatched_invalidation_calls == 0);
}

TEST_CASE("l119 protection timing from the TSC and faults by thread class", "[l119][memory]") {
  Fixture f(2);
  const auto before = f.memory.GetAccessDiagnosticSnapshot();
  f.Arm(0, 2);
  const auto armed = f.memory.GetAccessDiagnosticSnapshot();
  CHECK(armed.watch_arm_calls == before.watch_arm_calls + 1);
  CHECK(armed.watch_arm_pages == before.watch_arm_pages + 2);
  CHECK(armed.watch_arm_ticks > before.watch_arm_ticks);
  CHECK(armed.watch_arm_us >= before.watch_arm_us);
  bool& census = REXCVAR_GET(mcla_shm_census);
  ScopedBool scoped(census, true);
  auto* byte = f.memory.TranslateVirtual<volatile uint8_t*>(f.address);
  *byte = 0x42;
  const auto faulted = f.memory.GetAccessDiagnosticSnapshot();
  CHECK(faulted.non_mmio_write_fault_count == before.non_mmio_write_fault_count + 1);
  CHECK(faulted.watch_disarm_calls == armed.watch_disarm_calls + 1);
  CHECK(faulted.watch_disarm_pages >= armed.watch_disarm_pages + 1);
  CHECK(faulted.watch_disarm_ticks > armed.watch_disarm_ticks);
  // The class of this thread (other tests may have registered it as the
  // command processor or the render thread).
  const uint32_t c = uint32_t(rex::memory::watch_census::ClassifyThread(
      rex::thread::current_thread_system_id(), rex::memory::watch_census::CommandProcessorThread(),
      rex::perf::PerfSplitRenderThreadId()));
  for (uint32_t k = 0; k < 3; ++k) {
    CHECK(faulted.write_fault_class_count[k] == before.write_fault_class_count[k] + (k == c));
  }
  CHECK(faulted.write_fault_class_ticks[c] > before.write_fault_class_ticks[c]);
  CHECK(f.calls.size() == 1);
}

TEST_CASE("l119 MCLA_FAULT_PROBE round trips on a private page", "[l119][memory]") {
  rex::InitLogging();
  const std::string fields = rex::memory::watch_census::RunFaultProbe(64);
  INFO(fields);
#if defined(_WIN32)
  CHECK(fields.rfind("n=64 done=64 ", 0) == 0);
  CHECK(fields.find(" status=ok") != std::string::npos);
  for (const char* key : {" arm_ns=p50:", " dispatch_ns=p50:", " disarm_ns=p50:", " resume_ns=p50:",
                          " dispatch_resume_ns=p50:", " round_trip_ns=p50:", " arm_failures=0 ",
                          " no_fault=0 ", " restore_failures=0 "}) {
    CHECK(fields.find(key) != std::string::npos);
  }
  // A second run works too (the handler was removed and is added again).
  CHECK(rex::memory::watch_census::RunFaultProbe(4).find(" status=ok") != std::string::npos);
  // Exceptions outside the probe page still reach the SDK's handlers: a real
  // watched write after the probe is handled as before.
  Fixture f(1);
  f.Arm(0);
  *f.memory.TranslateVirtual<volatile uint8_t*>(f.address) = 3;
  CHECK(f.calls.size() == 1);
#else
  CHECK(fields.find("status=unsupported") != std::string::npos);
#endif
}

TEST_CASE("l119 probe statistics", "[l119][memory]") {
  std::vector<uint64_t> none;
  CHECK(rex::memory::watch_census::FormatProbeStatsNs(none, 1000.0) == "-");
  std::vector<uint64_t> samples = {5000, 1000, 3000, 2000, 4000};  // ticks at 1000 MHz
  CHECK(rex::memory::watch_census::FormatProbeStatsNs(samples, 1000.0) ==
        "p50:3000,p90:4000,mean:3000,min:1000");
}
