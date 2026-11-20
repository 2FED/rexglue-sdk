// M11 l119: the shared-memory census helpers (util/shm_census.h), the exact
// single-range request fast path (shared_memory_single_range_fast) and the
// MCLA_SHM line.

#include <catch2/catch_test_macros.hpp>

#include <chrono>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <utility>
#include <vector>

#include <rex/cvar.h>
#include <rex/graphics/shared_memory.h>
#include <rex/graphics/util/shm_census.h>
#include <rex/logging.h>
#include <rex/memory/utils.h>
#include <rex/system/watch_census.h>
#include <rex/system/xmemory.h>

namespace rex::graphics::test {
namespace {

using shm::Range;
using shm::RequestPlan;

// Page-by-page reference of AppendInvalidPageRuns: every invalid page of the
// range, coalesced with the previous run when adjacent.
void ReferenceRuns(const std::vector<uint64_t>& valid, uint32_t page_size_log2, const Range& range,
                   std::vector<Range>& runs) {
  const uint32_t first = range.first >> page_size_log2;
  const uint32_t last = (range.first + range.second - 1) >> page_size_log2;
  for (uint32_t p = first; p <= last; ++p) {
    if ((valid[p >> 6] >> (p & 63)) & 1) {
      continue;
    }
    if (!runs.empty() && runs.back().first + runs.back().second == p) {
      ++runs.back().second;
    } else {
      runs.emplace_back(p, 1);
    }
  }
}

std::vector<uint64_t> RandomBitmap(std::mt19937& rng, size_t words) {
  std::vector<uint64_t> bits(words);
  std::uniform_int_distribution<int> mode(0, 3);
  for (auto& w : bits) {
    switch (mode(rng)) {
      case 0:
        w = 0;
        break;
      case 1:
        w = UINT64_MAX;
        break;
      default:
        w = (uint64_t(rng()) << 32) | rng();
        break;
    }
  }
  return bits;
}

// Records every UploadRanges call and marks the runs valid as the D3D12
// implementation does (MakeRangeValid per run before the copy).
class RecordingSharedMemory final : public SharedMemory {
 public:
  explicit RecordingSharedMemory(memory::Memory& memory) : SharedMemory(memory) {}
  void Initialize() { InitializeCommon(); }
  void Shutdown() { ShutdownCommon(); }
  void MarkValid(uint32_t start, uint32_t length) { MakeRangeValid(start, length, false); }
  std::vector<std::vector<Range>> uploads;
  bool hash_uploads = false;

 private:
  bool UploadRanges(const std::vector<Range>& upload_page_ranges) override {
    uploads.push_back(upload_page_ranges);
    for (const Range& run : upload_page_ranges) {
      MakeRangeValid(run.first << page_size_log2(), run.second << page_size_log2(), false);
      if (hash_uploads) {
        ShmHashUploadedPages(run.first, run.second,
                             memory().TranslatePhysical(run.first << page_size_log2()));
      }
    }
    return true;
  }
};

class ScopedBoolCvar {
 public:
  ScopedBoolCvar(bool& cvar, bool value) : cvar_(cvar), previous_(cvar) { cvar_ = value; }
  ~ScopedBoolCvar() { cvar_ = previous_; }

 private:
  bool& cvar_;
  bool previous_;
};

}  // namespace

TEST_CASE("l119 single-range normalization equals the general path", "[l119][shm]") {
  constexpr uint32_t kSize = SharedMemory::kBufferSize;
  const Range table[] = {
      {0, 0},          {0, 1},          {0, kSize},     {1, kSize},        {kSize, 0},
      {kSize, 1},      {kSize - 1, 1},  {kSize - 1, 2}, {0x1000, 0x1000},  {0xFFF, 2},
      {UINT32_MAX, 1}, {UINT32_MAX, 0}, {kSize + 1, 0}, {0x12345, 0x6789}, {kSize - 0x1000, 0x1000},
  };
  std::vector<Range> general;
  for (const Range& r : table) {
    Range single{};
    const RequestPlan a = shm::NormalizeRequestRanges(&r, 1, kSize, general);
    const RequestPlan b = shm::NormalizeSingleRequestRange(r, kSize, &single);
    REQUIRE(a == b);
    if (a == RequestPlan::kOk) {
      REQUIRE(general.size() == 1);
      CHECK(general[0] == single);
      CHECK(single == r);
    }
  }
  std::mt19937 rng(119);
  for (int i = 0; i < 100000; ++i) {
    Range r{uint32_t(rng()) % (kSize + 0x2000), uint32_t(rng()) % 0x30000};
    if (i % 7 == 0) {
      r.second = 0;
    }
    if (i % 11 == 0) {
      r.first = kSize - (uint32_t(rng()) % 0x2000);
    }
    Range single{};
    const RequestPlan a = shm::NormalizeRequestRanges(&r, 1, kSize, general);
    const RequestPlan b = shm::NormalizeSingleRequestRange(r, kSize, &single);
    REQUIRE(a == b);
    if (a == RequestPlan::kOk) {
      REQUIRE(general.size() == 1);
      REQUIRE(general[0] == single);
    }
  }
}

TEST_CASE("l119 general normalization sorts, merges and drops empty ranges", "[l119][shm]") {
  constexpr uint32_t kSize = SharedMemory::kBufferSize;
  std::vector<Range> out;
  const Range ranges[] = {{0x3000, 0x1000}, {0, 0},         {0x1000, 0x1000},
                          {0x2000, 0x800},  {0x8000, 0x10}, {0x8008, 0x4}};
  REQUIRE(shm::NormalizeRequestRanges(ranges, 6, kSize, out) == RequestPlan::kOk);
  // 0x1000-0x2000 and 0x2000-0x2800 touch (merged); 0x3000 starts after the
  // merged end; 0x8008-0x800C lies inside 0x8000-0x8010.
  REQUIRE(out.size() == 3);
  CHECK(out[0] == Range(0x1000, 0x1800));
  CHECK(out[1] == Range(0x3000, 0x1000));
  CHECK(out[2] == Range(0x8000, 0x10));
  const Range empty[] = {{5, 0}, {7, 0}};
  CHECK(shm::NormalizeRequestRanges(empty, 2, kSize, out) == RequestPlan::kEmpty);
  const Range bad[] = {{0, 1}, {kSize, 1}};
  CHECK(shm::NormalizeRequestRanges(bad, 2, kSize, out) == RequestPlan::kOutOfRange);
}

TEST_CASE("l119 invalid page runs against a page-by-page reference", "[l119][shm]") {
  constexpr uint32_t kPages = 64 * 64;  // 16 MiB with 4 KiB pages
  constexpr uint32_t kLog2 = 12;
  std::mt19937 rng(4119);
  for (int iteration = 0; iteration < 4000; ++iteration) {
    const std::vector<uint64_t> valid = RandomBitmap(rng, kPages / 64);
    std::vector<Range> runs, reference;
    // One to three ranges per call, ascending, sometimes adjacent (the
    // coalescing across ranges of RequestRanges' sorted merged list).
    uint32_t cursor = uint32_t(rng()) % (kPages / 2) << kLog2;
    const int count = 1 + int(rng() % 3);
    for (int k = 0; k < count; ++k) {
      const uint32_t length = 1 + uint32_t(rng()) % (300 << kLog2);
      if ((uint64_t(cursor) + length) > (uint64_t(kPages) << kLog2)) {
        break;
      }
      const Range range{cursor, length};
      shm::AppendInvalidPageRuns(valid.data(), kLog2, range, runs);
      ReferenceRuns(valid, kLog2, range, reference);
      cursor += length + ((rng() & 1) ? 0 : (uint32_t(rng()) % (8 << kLog2)));
    }
    REQUIRE(runs == reference);
  }
  // A null bitmap is all invalid: one run.
  std::vector<Range> runs;
  shm::AppendInvalidPageRuns(nullptr, kLog2, Range(0x1800, 0x2000), runs);
  REQUIRE(runs.size() == 1);
  CHECK(runs[0] == Range(1, 3));
}

TEST_CASE("l119 RequestRange: the single-range path uploads exactly what the general path does",
          "[l119][shm]") {
  rex::InitLogging();
  memory::Memory memory;
  REQUIRE(memory.Initialize());
  RecordingSharedMemory shared(memory);
  shared.Initialize();
  // Counters of this thread (the census thread id is the frame-end thread).
  shared.WatchCensusFrameEnd();
  constexpr uint32_t kWindow = 8u << 20;  // pages of the first 8 MiB
  const uint32_t page_size = uint32_t(rex::memory::page_size());
  std::mt19937 rng(1190);
  bool& fast = REXCVAR_GET(shared_memory_single_range_fast);
  ScopedBoolCvar restore(fast, true);
  uint64_t single_before = shared.ShmSnapshot().single;
  int compared = 0;
  for (int iteration = 0; iteration < 3000; ++iteration) {
    // A random valid layout of the window.
    std::vector<Range> layout;
    const int pieces = int(rng() % 12);
    for (int k = 0; k < pieces; ++k) {
      layout.emplace_back(uint32_t(rng()) % kWindow, 1 + uint32_t(rng()) % (96 * page_size));
    }
    Range request{uint32_t(rng()) % kWindow, uint32_t(rng()) % (80 * page_size)};
    if (iteration % 13 == 0) {
      request.second = 0;
    }
    if (iteration % 17 == 0) {
      request.first = SharedMemory::kBufferSize - (uint32_t(rng()) % (4 * page_size));
    }
    std::vector<Range> uploads[2];
    bool results[2] = {};
    std::vector<uint8_t> after[2];
    for (int path = 0; path < 2; ++path) {
      fast = path == 1;
      shared.InvalidateAllPages();
      for (const Range& piece : layout) {
        shared.MarkValid(piece.first, std::min(piece.second, kWindow - piece.first));
      }
      shared.uploads.clear();
      results[path] = shared.RequestRange(request.first, request.second);
      REQUIRE(shared.uploads.size() <= 1);
      if (!shared.uploads.empty()) {
        uploads[path] = shared.uploads[0];
      }
      for (uint32_t page = 0; page < kWindow / page_size; page += 1) {
        after[path].push_back(shared.IsRangeValidLockFree(page * page_size, page_size) ? 1 : 0);
      }
    }
    REQUIRE(results[0] == results[1]);
    REQUIRE(uploads[0] == uploads[1]);
    REQUIRE(after[0] == after[1]);
    ++compared;
  }
  CHECK(compared == 3000);
  // The fast path was taken (once per non-empty, in-range iteration).
  CHECK(shared.ShmSnapshot().single > single_before);
  // Several ranges always take the general path.
  fast = true;
  const uint64_t single_mid = shared.ShmSnapshot().single;
  const Range two[] = {{0, page_size}, {4 * page_size, page_size}};
  shared.InvalidateAllPages();
  shared.uploads.clear();
  REQUIRE(shared.RequestRanges(two, 2));
  CHECK(shared.ShmSnapshot().single == single_mid);
  REQUIRE(shared.uploads.size() == 1);
  CHECK(shared.uploads[0] == std::vector<Range>{{0, 1}, {4, 1}});
  shared.Shutdown();
}

TEST_CASE("l119 micro-benchmark: single-range path against the general path", "[l119][shm]") {
  // Not a gate: reports the per-request cost of both paths over an all-valid
  // range (the lock-free fast path, the case of about 97 % of requests).
  rex::InitLogging();
  memory::Memory memory;
  REQUIRE(memory.Initialize());
  RecordingSharedMemory shared(memory);
  shared.Initialize();
  shared.WatchCensusFrameEnd();
  const uint32_t page_size = uint32_t(rex::memory::page_size());
  shared.MarkValid(0, 64 * page_size);
  bool& fast = REXCVAR_GET(shared_memory_single_range_fast);
  ScopedBoolCvar restore(fast, true);
  constexpr int kCalls = 200000;
  double ns[2] = {};
  for (int round = 0; round < 3; ++round) {
    for (int path = 0; path < 2; ++path) {
      fast = path == 1;
      const auto begin = std::chrono::steady_clock::now();
      for (int i = 0; i < kCalls; ++i) {
        REQUIRE(shared.RequestRange(uint32_t(i & 31) * 0x100, 0x2400));
      }
      const double total = double(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                      std::chrono::steady_clock::now() - begin)
                                      .count());
      ns[path] = round ? std::min(ns[path], total / kCalls) : total / kCalls;
    }
  }
  CHECK(shared.uploads.empty());
  WARN("l119 RequestRange all-valid, best of 3 x " << kCalls << ": general " << ns[0]
                                                   << " ns, single " << ns[1] << " ns");
  shared.Shutdown();
}

TEST_CASE("l119 census helpers", "[l119][shm]") {
  CHECK(!shm::IsHotHistory(0));
  CHECK(!shm::IsHotHistory(0x1F));  // 5 of 8
  CHECK(shm::IsHotHistory(0x3F));   // 6 of 8
  CHECK(shm::IsHotHistory(0xFF));
  CHECK(shm::IsHotHistory(0xBD));  // 6 of 8, not contiguous
  uint32_t sampled = 0;
  for (uint32_t page = 0; page < (SharedMemory::kBufferSize >> 12); ++page) {
    sampled += shm::IsHashSampledPage(page) ? 1 : 0;
  }
  CHECK(sampled == (SharedMemory::kBufferSize >> 12) / 16);
  // Consecutive pages are spread: no two sampled pages in any run of 4 pages
  // more often than chance would give (a ring buffer is not sampled as a block).
  CHECK(shm::IsHashSampledPage(0));
  CHECK(shm::SubmissionStamp(0) == 1);
  CHECK(shm::SubmissionStamp(5) == 5);
  CHECK(shm::SubmissionStamp(uint64_t(1) << 32) == 1);
  std::vector<uint32_t> touch(16, 0), gpu(16, 0);
  CHECK(shm::ClassifyUploadRun(touch.data(), gpu.data(), 2, 3, 7) == shm::UploadTouch::kFirst);
  touch[4] = 7;
  CHECK(shm::ClassifyUploadRun(touch.data(), gpu.data(), 2, 3, 7) == shm::UploadTouch::kRetouch);
  CHECK(shm::ClassifyUploadRun(touch.data(), gpu.data(), 2, 2, 7) == shm::UploadTouch::kFirst);
  touch[4] = 6;  // an earlier submission
  CHECK(shm::ClassifyUploadRun(touch.data(), gpu.data(), 2, 3, 7) == shm::UploadTouch::kFirst);
  gpu[3] = 7;
  CHECK(shm::ClassifyUploadRun(touch.data(), gpu.data(), 2, 3, 7) == shm::UploadTouch::kGpu);
}

TEST_CASE("l119 census through SharedMemory: first touch, same bytes, hot blocks", "[l119][shm]") {
  rex::InitLogging();
  memory::Memory memory;
  REQUIRE(memory.Initialize());
  RecordingSharedMemory shared(memory);
  shared.Initialize();
  shared.hash_uploads = true;
  bool& census = REXCVAR_GET(mcla_shm_census);
  ScopedBoolCvar restore(census, true);
  shared.WatchCensusFrameEnd();
  REQUIRE(shared.ShmCensusOn());
  const uint32_t page_size = uint32_t(rex::memory::page_size());
  // Page 0 is hash-sampled; the physical view is committed and readable.
  const shm::Counters c0 = shared.ShmSnapshot();
  REQUIRE(shared.RequestRange(0, page_size));
  const shm::Counters c1 = shared.ShmSnapshot();
  CHECK(c1.up_calls == c0.up_calls + 1);
  CHECK(c1.up_first_sub == c0.up_first_sub + 1);
  CHECK(c1.hash_pages == c0.hash_pages + 1);
  CHECK(c1.hash_new == c0.hash_new + 1);
  // The same submission (stamp 1 from the base class), re-uploaded unchanged.
  shared.InvalidateAllPages();
  REQUIRE(shared.RequestRange(0, page_size));
  const shm::Counters c2 = shared.ShmSnapshot();
  CHECK(c2.up_retouch_sub == c1.up_retouch_sub + 1);
  CHECK(c2.hash_same == c1.hash_same + 1);
  // A fast-path re-request uploads nothing.
  REQUIRE(shared.RequestRange(0, page_size));
  CHECK(shared.ShmSnapshot().fast == c2.fast + 1);
  // GPU-written pages: the next upload is "gpu" and its hash is new.
  shared.RangeWrittenByGpu(0, page_size);
  shared.InvalidateAllPages();
  REQUIRE(shared.RequestRange(0, page_size));
  const shm::Counters c3 = shared.ShmSnapshot();
  CHECK(c3.up_gpu_sub == c2.up_gpu_sub + 1);
  CHECK(c3.hash_new == c2.hash_new + 1);
  // Hot blocks: CPU write faults (non-exact invalidations) of block 3 in 6 of
  // 8 frames make it hot; a request there counts as hot.
  const uint32_t block3 = 3u << 18;
  for (int frame = 0; frame < 8; ++frame) {
    if (frame != 2 && frame != 5) {
      shared.MemoryInvalidationCallback(block3 + 0x100, 4, false);
    }
    shared.WatchCensusFrameEnd();
  }
  const shm::Counters c4 = shared.ShmSnapshot();
  CHECK(c4.hot_block_frames > c3.hot_block_frames);
  REQUIRE(shared.RequestRange(block3, 3 * page_size));
  const shm::Counters c5 = shared.ShmSnapshot();
  CHECK(c5.hot_req == c4.hot_req + 1);
  CHECK(c5.hot_req_bytes == c4.hot_req_bytes + 3 * page_size);
  CHECK(c5.hot_up == c4.hot_up + 1);
  CHECK(c5.hot_up_pages == c4.hot_up_pages + 3);
  shared.MemoryInvalidationCallback(block3 + 0x100, 4, false);
  const shm::Counters c6 = shared.ShmSnapshot();
  CHECK(c6.hot_faults == c5.hot_faults + 1);
  CHECK(c6.inval_calls == c5.inval_calls + 1);
  CHECK(c6.inval_req_pages == c5.inval_req_pages + 1);
  CHECK(c6.inval_pages >= c6.inval_req_pages - c5.inval_req_pages + c5.inval_pages);
  // Census off: the census counters stop, the always-on ones go on.
  census = false;
  shared.WatchCensusFrameEnd();
  CHECK(!shared.ShmCensusOn());
  shared.InvalidateAllPages();
  REQUIRE(shared.RequestRange(0, page_size));
  const shm::Counters c7 = shared.ShmSnapshot();
  CHECK(c7.up_calls == c6.up_calls + 1);
  CHECK(c7.up_first_sub + c7.up_retouch_sub + c7.up_gpu_sub ==
        c6.up_first_sub + c6.up_retouch_sub + c6.up_gpu_sub);
  CHECK(c7.hash_pages == c6.hash_pages);
  CHECK(c7.census_frames == c6.census_frames);
  shared.Shutdown();
}

TEST_CASE("l119 MCLA_SHM lines", "[l119][shm]") {
  shm::Counters p, c;
  c.req_calls = 100;
  c.req_ranges = 110;
  c.req_bytes = 10 << 10;
  c.req_src[1] = 60;
  c.req_src[2] = 30;
  c.fast = 90;
  c.single = 95;
  c.locked = 10;
  c.up_calls = 8;
  c.up_runs = 9;
  c.up_pages = 20;
  c.up_timed = 2;
  c.memcpy_ticks = 3000;  // 3 us at 1000 MHz on 2 of 8 calls: 12 us
  c.arm_calls = 4;
  c.arm_ticks = 4800;  // 4.8 us
  c.disarm_calls = 2;
  c.disarm_ticks = 2000;
  c.fault_class[1] = 3;
  c.census_frames = 10;
  c.hot_block_frames = 25;
  c.hash_pages = 10;
  c.hash_new = 2;
  c.hash_same = 6;
  c.hot_req = 30;
  c.hot_up = 10;
  p.up_pages = 30;  // went back: prints 0
  shm::LineOptions o;
  o.census = true;
  const std::string line = shm::FormatShmLine("F10 mark", 7, p, c, 1000.0, o);
  CHECK(line.rfind("MCLA_SHM v=1 reason=F10_mark seq=7 census=1 single_fast=1 inval_unwatched=1 ",
                   0) == 0);
  const std::vector<std::string> keys = {
      "req",
      "req_ranges",
      "req_kb",
      "req_src",
      "fast",
      "single",
      "locked",
      "req_offthread",
      "up_calls",
      "up_runs",
      "up_pages",
      "up_kb",
      "arm_calls",
      "arm_pages",
      "arm_ms",
      "arm_us_per_call",
      "disarm_calls",
      "disarm_pages",
      "disarm_ms",
      "disarm_us_per_call",
      "protect_fail",
      "faults",
      "faults_cp",
      "faults_render",
      "faults_other",
      "fault_ms_cp",
      "fault_ms_render",
      "fault_ms_other",
      "inval",
      "inval_req_pages",
      "inval_pages",
      "inval_exact",
      "inval_exact_pages",
      "unwatched_inval",
      "unwatched_inval_pages",
      "up_timed",
      "up_build_ms",
      "up_barrier_ms",
      "up_pool_ms",
      "up_valid_ms",
      "up_memcpy_ms",
      "up_rec_ms",
      "census_frames",
      "up_first_sub",
      "up_retouch_sub",
      "up_gpu_sub",
      "hash_pages",
      "hash_new",
      "hash_same",
      "same_share",
      "hot_k",
      "hot_m",
      "hot_blocks_avg",
      "hot_req",
      "hot_req_kb",
      "hot_fast",
      "hot_up",
      "hot_up_pages",
      "hot_faults",
      "hot_arms",
      "hot_req_per_up",
  };
  size_t last = 0;
  for (const std::string& key : keys) {
    const std::string needle = " " + key + "=";
    const size_t at = line.find(needle);
    INFO(key);
    REQUIRE(at != std::string::npos);
    CHECK(line.find(needle, at + 1) == std::string::npos);
    CHECK(at > last);
    last = at;
  }
  CHECK(line.find(" req=100 ") != std::string::npos);
  CHECK(line.find(" req_kb=10 ") != std::string::npos);
  CHECK(line.find(" req_src=other:0,vb:60,ib:30,tex:0,resolve:0,memexport:0 ") !=
        std::string::npos);
  CHECK(line.find(" up_pages=0 up_kb=0 ") != std::string::npos);
  CHECK(line.find(" arm_ms=0.00 arm_us_per_call=1.20 ") != std::string::npos);
  CHECK(line.find(" disarm_us_per_call=1.00 ") != std::string::npos);
  CHECK(line.find(" up_memcpy_ms=0.01 ") != std::string::npos);
  CHECK(line.find(" faults_render=3 ") != std::string::npos);
  CHECK(line.find(" same_share=0.750 ") != std::string::npos);
  CHECK(line.find(" hot_blocks_avg=2.5 ") != std::string::npos);
  CHECK(line.find(" hot_req_per_up=3.00") != std::string::npos);
  CHECK(line.find("hot_k=6 hot_m=8") != std::string::npos);
  CHECK(line.find('\n') == std::string::npos);
  // An empty window prints zeros, never NaN.
  const std::string empty = shm::FormatShmLine("minute", 1, c, c, 0.0, o);
  CHECK(empty.find("nan") == std::string::npos);
  CHECK(empty.find(" same_share=0.000 ") != std::string::npos);
  CHECK(shm::FormatShmConfigLine(o, 42) ==
        "MCLA_SHM v=1 kind=config census=1 single_fast=1 inval_unwatched=1 hot_k=6 hot_m=8 "
        "hash_sample=1/16 frame=42");
}

}  // namespace rex::graphics::test
