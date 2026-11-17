/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l105 GPU time by category
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/gpu_category_timing.h>

#include <array>
#include <cstdint>
#include <string>
#include <vector>

namespace {

using rex::graphics::ClassifyGpuBarrier;
using rex::graphics::FormatGpuCapsLine;
using rex::graphics::FormatGpuCatConfigLine;
using rex::graphics::FormatGpuCatLine;
using rex::graphics::FormatGpuOutputLine;
using rex::graphics::FormatGpuSurfKey;
using rex::graphics::FormatGpuSurfLine;
using rex::graphics::GpuBarrierCallClass;
using rex::graphics::GpuBarrierClass;
using rex::graphics::GpuCapsInfo;
using rex::graphics::GpuCat;
using rex::graphics::GpuCatCounters;
using rex::graphics::GpuCatForDrawMsaa;
using rex::graphics::GpuCatLineOptions;
using rex::graphics::GpuCatRecorder;
using rex::graphics::GpuCatTimes;
using rex::graphics::GpuOutputInfo;
using rex::graphics::GpuSurfaceAudit;
using rex::graphics::GpuSurfCounters;
using rex::graphics::MakeGpuSurfKey;

constexpr size_t Cat(GpuCat c) {
  return size_t(c);
}

// A fake GPU: every timestamp slot gets a time.
struct FakeGpu {
  std::vector<uint64_t> ticks;
  explicit FakeGpu(uint32_t capacity) : ticks(capacity, 0) {}
};

bool Contains(const std::string& s, const std::string& part) {
  return s.find(part) != std::string::npos;
}

}  // namespace

TEST_CASE("l105 gpu cat: names and the draw category by MSAA", "[l105]") {
  REQUIRE(rex::graphics::kGpuCatNames.size() == rex::graphics::kGpuCatCount);
  REQUIRE(rex::graphics::kGpuCatNames[Cat(GpuCat::kTransferStencilBit)] == "xfer_stencil");
  REQUIRE(GpuCatForDrawMsaa(0) == GpuCat::kDraw1x);
  REQUIRE(GpuCatForDrawMsaa(1) == GpuCat::kDraw2x);
  REQUIRE(GpuCatForDrawMsaa(2) == GpuCat::kDraw4x);
  REQUIRE(GpuCatForDrawMsaa(3) == GpuCat::kDraw4x);
}

TEST_CASE("l105 gpu cat: barrier classes", "[l105]") {
  using namespace rex::graphics;
  REQUIRE(ClassifyGpuBarrier(false, true, kGpuStateCopyDest, 0) == GpuBarrierClass::kOther);
  REQUIRE(ClassifyGpuBarrier(true, true, kGpuStateCopyDest, kGpuStateNonPixelShaderResource) ==
          GpuBarrierClass::kSharedMemoryCopyDest);
  REQUIRE(ClassifyGpuBarrier(true, true, kGpuStatePixelShaderResource, kGpuStateCopyDest) ==
          GpuBarrierClass::kSharedMemoryCopyDest);
  // Another buffer to COPY_DEST is not the shared-memory class.
  REQUIRE(ClassifyGpuBarrier(true, false, kGpuStateCopyDest, kGpuStatePixelShaderResource) ==
          GpuBarrierClass::kOther);
  REQUIRE(ClassifyGpuBarrier(true, false, kGpuStateRenderTarget, kGpuStatePixelShaderResource) ==
          GpuBarrierClass::kRenderTargetShaderResource);
  REQUIRE(ClassifyGpuBarrier(true, false, kGpuStateNonPixelShaderResource, kGpuStateDepthWrite) ==
          GpuBarrierClass::kRenderTargetShaderResource);
  REQUIRE(ClassifyGpuBarrier(true, false, kGpuStateRenderTarget, kGpuStateDepthWrite) ==
          GpuBarrierClass::kOther);
  REQUIRE(GpuBarrierCallClass(true, true) == GpuBarrierClass::kSharedMemoryCopyDest);
  REQUIRE(GpuBarrierCallClass(false, true) == GpuBarrierClass::kRenderTargetShaderResource);
  REQUIRE(GpuBarrierCallClass(false, false) == GpuBarrierClass::kOther);
}

TEST_CASE("l105 gpu cat: segments follow category changes, empty scopes cost nothing", "[l105]") {
  GpuCatRecorder r(64, 32);
  FakeGpu gpu(64);
  GpuCatTimes times;
  REQUIRE(r.BeginFrame(true, 1));
  r.BeginSubmission();
  r.SetPending(GpuCat::kDraw1x);
  const uint32_t s0 = r.OnCommand();
  REQUIRE(s0 == 0);
  REQUIRE(r.OnCommand() == GpuCatRecorder::kNoSlot);  // same category
  // A scope that records nothing: no slot.
  r.SetPending(GpuCat::kTextureLoad);
  r.SetPending(GpuCat::kDraw1x);
  REQUIRE(r.OnCommand() == GpuCatRecorder::kNoSlot);
  // A nested upload between draws.
  r.SetPending(GpuCat::kSharedMemoryUpload);
  const uint32_t s1 = r.OnCommand();
  r.SetPending(GpuCat::kDraw1x);
  const uint32_t s2 = r.OnCommand();
  REQUIRE(s1 == 1);
  REQUIRE(s2 == 2);
  const GpuCatRecorder::Batch b = r.EndSubmission(true, 7);
  REQUIRE(b.count == 4);
  REQUIRE(b.closing == 3);
  REQUIRE(b.frame_end);
  REQUIRE(b.sampled);
  REQUIRE_FALSE(b.overflow);
  gpu.ticks = {100, 110, 115, 140};
  gpu.ticks.resize(64, 0);
  r.Collect(b, gpu.ticks.data(), times);
  REQUIRE(times.ticks[Cat(GpuCat::kDraw1x)] == 35);
  REQUIRE(times.ticks[Cat(GpuCat::kSharedMemoryUpload)] == 5);
  REQUIRE(times.segments[Cat(GpuCat::kDraw1x)] == 2);
  REQUIRE(times.segments[Cat(GpuCat::kSharedMemoryUpload)] == 1);
  REQUIRE(times.ticks[Cat(GpuCat::kTextureLoad)] == 0);
  REQUIRE(times.sampled_frames == 1);
  REQUIRE(times.timestamps == 4);
  REQUIRE(times.submissions == 1);
  REQUIRE(r.used() == 0);
}

TEST_CASE("l105 gpu cat: a frame of several submissions is added at its end", "[l105]") {
  GpuCatRecorder r(64, 32);
  std::vector<uint64_t> ticks(64, 0);
  GpuCatTimes times;
  r.BeginFrame(true, 1);
  r.BeginSubmission();
  r.SetPending(GpuCat::kResolveDump);
  r.OnCommand();
  const auto b1 = r.EndSubmission(false, 1);
  r.BeginSubmission();
  r.SetPending(GpuCat::kGuestOutput);
  r.OnCommand();
  const auto b2 = r.EndSubmission(true, 2);
  ticks[b1.first] = 0;
  ticks[b1.closing] = 30;
  ticks[b2.first] = 50;
  ticks[b2.closing] = 54;
  r.Collect(b1, ticks.data(), times);
  REQUIRE(times.sampled_frames == 0);  // the frame is still open
  REQUIRE(times.ticks[Cat(GpuCat::kResolveDump)] == 0);
  r.Collect(b2, ticks.data(), times);
  REQUIRE(times.sampled_frames == 1);
  REQUIRE(times.ticks[Cat(GpuCat::kResolveDump)] == 30);
  REQUIRE(times.ticks[Cat(GpuCat::kGuestOutput)] == 4);
  REQUIRE(times.submissions == 2);
  // The gap between the submissions is not counted.
  uint64_t sum = 0;
  for (uint64_t t : times.ticks) {
    sum += t;
  }
  REQUIRE(sum == 34);
}

TEST_CASE("l105 gpu cat: off, sampling interval", "[l105]") {
  GpuCatRecorder r(64, 32);
  REQUIRE_FALSE(r.BeginFrame(false, 1));
  r.BeginSubmission();
  r.SetPending(GpuCat::kDraw2x);
  REQUIRE(r.OnCommand() == GpuCatRecorder::kNoSlot);
  const auto b = r.EndSubmission(true, 1);
  REQUIRE(b.count == 0);
  REQUIRE_FALSE(b.sampled);
  std::vector<bool> sampled;
  for (int i = 0; i < 8; ++i) {
    sampled.push_back(r.BeginFrame(true, 4));
    r.EndSubmission(true, uint64_t(i));
  }
  REQUIRE(sampled == std::vector<bool>{true, false, false, false, true, false, false, false});
  REQUIRE(r.every() == 4);
}

TEST_CASE("l105 gpu cat: budget overflow drops the frame and doubles the interval", "[l105]") {
  GpuCatRecorder r(64, 8);
  std::vector<uint64_t> ticks(64, 1);
  GpuCatTimes times;
  REQUIRE(r.BeginFrame(true, 1));
  r.BeginSubmission();
  uint32_t written = 0;
  for (int i = 0; i < 20; ++i) {
    r.SetPending(i % 2 ? GpuCat::kDraw1x : GpuCat::kSharedMemoryUpload);
    written += r.OnCommand() != GpuCatRecorder::kNoSlot ? 1 : 0;
  }
  REQUIRE(written == 7);  // budget 8 keeps one slot for the closing timestamp
  const auto b = r.EndSubmission(true, 1);
  REQUIRE(b.overflow);
  REQUIRE(b.count == 8);
  REQUIRE(r.every() == 2);
  r.Collect(b, ticks.data(), times);
  REQUIRE(times.dropped_frames == 1);
  REQUIRE(times.sampled_frames == 0);
  REQUIRE(times.ticks[Cat(GpuCat::kDraw1x)] == 0);
  REQUIRE(r.used() == 0);
  // Frame index 1 with every 2: not sampled; index 2: sampled.
  REQUIRE_FALSE(r.BeginFrame(true, 1));
  r.EndSubmission(true, 2);
  REQUIRE(r.BeginFrame(true, 1));
  // Interval capped.
  for (int i = 0; i < 10; ++i) {
    r.BeginFrame(true, 1);
    r.BeginSubmission();
    for (int k = 0; k < 20; ++k) {
      r.SetPending(k % 2 ? GpuCat::kDraw1x : GpuCat::kOther);
      r.OnCommand();
    }
    r.Collect(r.EndSubmission(true, 3), ticks.data(), times);
  }
  REQUIRE(r.every() <= GpuCatRecorder::kMaxEvery);
}

TEST_CASE("l105 gpu cat: ring wrap ranges and a full ring", "[l105]") {
  GpuCatRecorder r(8, 64);
  std::vector<uint64_t> ticks(8, 0);
  GpuCatTimes times;
  // Five slots used and released, then a batch that wraps.
  r.BeginFrame(true, 1);
  r.BeginSubmission();
  for (int i = 0; i < 4; ++i) {
    r.SetPending(i % 2 ? GpuCat::kDraw1x : GpuCat::kOther);
    r.OnCommand();
  }
  auto b0 = r.EndSubmission(true, 1);
  REQUIRE(b0.count == 5);
  r.Collect(b0, ticks.data(), times);
  r.BeginFrame(true, 1);
  r.BeginSubmission();
  r.SetPending(GpuCat::kResolveCopy);
  r.OnCommand();  // slot 5
  r.SetPending(GpuCat::kResolveClear);
  r.OnCommand();  // slot 6
  r.SetPending(GpuCat::kResolveDump);
  r.OnCommand();                       // slot 7
  auto b1 = r.EndSubmission(true, 2);  // closing slot 0
  REQUIRE(b1.first == 5);
  REQUIRE(b1.count == 4);
  REQUIRE(b1.closing == 0);
  const auto ranges = r.Ranges(b1);
  REQUIRE(ranges[0].first == 5);
  REQUIRE(ranges[0].second == 3);
  REQUIRE(ranges[1].first == 0);
  REQUIRE(ranges[1].second == 1);
  ticks[5] = 10;
  ticks[6] = 13;
  ticks[7] = 20;
  ticks[0] = 21;
  r.Collect(b1, ticks.data(), times);
  REQUIRE(times.ticks[Cat(GpuCat::kResolveCopy)] == 3);
  REQUIRE(times.ticks[Cat(GpuCat::kResolveClear)] == 7);
  REQUIRE(times.ticks[Cat(GpuCat::kResolveDump)] == 1);
  // In-flight batches that are not collected fill the ring: overflow.
  r.BeginFrame(true, 1);
  r.BeginSubmission();
  uint32_t written = 0;
  for (int i = 0; i < 20; ++i) {
    r.SetPending(i % 2 ? GpuCat::kDraw1x : GpuCat::kOther);
    written += r.OnCommand() != GpuCatRecorder::kNoSlot ? 1 : 0;
  }
  REQUIRE(written == 7);
  const auto b2 = r.EndSubmission(true, 3);
  REQUIRE(b2.overflow);
  REQUIRE(r.used() == 8);
}

TEST_CASE("l105 gpu cat: the window line", "[l105]") {
  GpuCatTimes t0, t1;
  t1.sampled_frames = 2;
  t1.timestamps = 1000;
  t1.submissions = 16;
  t1.ticks[Cat(GpuCat::kDraw2x)] = 20000;  // 20 ms at 1 MHz over 2 frames = 10 ms per frame
  t1.ticks[Cat(GpuCat::kResolveDump)] = 3000;
  t1.segments[Cat(GpuCat::kDraw2x)] = 400;
  GpuCatCounters c0, c1;
  c1.transfers_depth = 40;
  c1.stencil_bit_passes = 320;
  c1.barrier_calls[size_t(GpuBarrierClass::kSharedMemoryCopyDest)] = 700;
  c1.draws_msaa[1] = 9000;
  c1.resolve_samples = 123;
  GpuCatLineOptions o;
  o.enabled = true;
  o.every = 2;
  o.frequency = 1000000;
  o.frames = 4;
  o.gpu_busy_us = 72000;
  const std::string line = FormatGpuCatLine("minute", 5, t0, t1, c0, c1, o);
  REQUIRE(line.rfind("MCLA_GPU_CAT v=1 reason=minute seq=5 enabled=1 every=2 frames=4 "
                     "sampled_frames=2 dropped_frames=0 scale=2.00 submissions=16 ts_pf=500.0 "
                     "busy_ms_pf=18.000 sum_ms_pf=11.500 ms_pf=other:0.000,draw1x:0.000,"
                     "draw2x:10.000,draw4x:0.000,res_dump:1.500,",
                     0) == 0);
  REQUIRE(Contains(line, " segs=other:0,draw1x:0,draw2x:400,"));
  REQUIRE(Contains(line, " xfer=color:0,depth:40,draws:0,stencil_bit_passes:320,"));
  REQUIRE(Contains(line, " res=n:0,dump:0,copy:0,clear:0,1x:0,2x:0,4x:0,samples:123"));
  REQUIRE(Contains(line, " bar_calls=shm_copy:700,rt_sr:0,other:0"));
  REQUIRE(Contains(line, " draws=1x:0,2x:9000,4x:0 scissor_samples=0"));
  // No sampled frame: zeros, no division by zero.
  const std::string empty = FormatGpuCatLine("f10", 6, t1, t1, c1, c1, o);
  REQUIRE(Contains(empty, "sampled_frames=0 dropped_frames=0 scale=0.00"));
  REQUIRE(Contains(empty, "sum_ms_pf=0.000"));
  REQUIRE(FormatGpuCatConfigLine(false, 1, 32768, 8192, 1000000000, 3) ==
          "MCLA_GPU_CAT v=1 kind=config enabled=0 min_every=1 capacity=32768 budget=8192 "
          "freq=1000000000 frame=3");
}

TEST_CASE("l105 gpu surf: the tiling audit", "[l105]") {
  GpuSurfaceAudit a;
  // Frame 1: one surface at two window offsets (a tiled frame), and a second
  // surface.
  const auto k1 = MakeGpuSurfKey(1280, 1, 0, 1024, 0);
  const uint32_t off_y_minus_512 = uint32_t(uint32_t(-512) & 0x7FFF) << 16;
  const auto k2 = MakeGpuSurfKey(1280, 1, 0, 1024, off_y_minus_512);
  const auto k3 = MakeGpuSurfKey(640, 0, 2048, 3072, 0);
  a.OnKeyChange(k1);
  a.OnKeyChange(k3);
  a.OnKeyChange(k1);
  a.OnKeyChange(k2);
  a.OnRectDraw(true);
  a.OnRectDraw(false);
  a.OnSwap(960, 540);
  a.EndFrame();
  // Frame 2: one surface.
  a.OnKeyChange(k3);
  a.EndFrame();
  const GpuSurfCounters& c = a.counters();
  REQUIRE(c.frames == 2);
  REQUIRE(c.keys_sum == 4);
  REQUIRE(c.keys_max == 3);
  REQUIRE(c.offsets_sum == 3);
  REQUIRE(c.offsets_max == 2);
  REQUIRE(c.multi_offset_frames == 1);
  REQUIRE(c.changes == 5);
  REQUIRE(c.rect_draws == 2);
  REQUIRE(c.rect_full == 1);
  REQUIRE(FormatGpuSurfKey(k2) == "p1280m2c0d1024o0,-512");
  REQUIRE(FormatGpuSurfKey(k3) == "p640m1c2048d3072o0,0");
  GpuSurfCounters c0;
  const std::string line = FormatGpuSurfLine("minute", 9, c0, c, a.last_keys(), a.last_key_count());
  REQUIRE(line ==
          "MCLA_GPU_SURF v=1 reason=minute seq=9 frames=2 keys_sum=4 keys_max=3 offsets_sum=3 "
          "offsets_max=2 multi_offset_frames=1 changes=5 overflow=0 rect_draws=2 rect_full=1 "
          "swaps=1 swap=960x540 last_frame_keys=p640m1c2048d3072o0,0");
  a.ResetWindowMaxima();
  REQUIRE(a.counters().keys_max == 0);
  // More distinct keys than kMaxKeys: counted as overflow.
  for (uint32_t i = 0; i < GpuSurfaceAudit::kMaxKeys + 3; ++i) {
    a.OnKeyChange(MakeGpuSurfKey(i + 1, 0, 0, 0, 0));
  }
  a.EndFrame();
  REQUIRE(a.counters().overflow == 3);
  REQUIRE(a.last_key_count() == GpuSurfaceAudit::kMaxKeys);
}

TEST_CASE("l105 start-up lines: MCLA_OUTPUT and MCLA_GPUCAPS", "[l105]") {
  GpuOutputInfo o;
  o.adapter = "AMD Radeon(TM) 860M";
  o.vendor = 0x1002;
  o.output = "DISPLAY1";
  o.same_adapter = 0;
  o.refresh_hz = 60;
  o.desktop_width = 3840;
  o.desktop_height = 2160;
  o.render_adapter = "NVIDIA GeForce RTX 5060 Laptop GPU";
  o.render_vendor = 0x10DE;
  o.adapters = 3;
  o.swap_width = 3840;
  o.swap_height = 2160;
  REQUIRE(FormatGpuOutputLine(o) ==
          "MCLA_OUTPUT v=1 adapter=AMD_Radeon(TM)_860M vendor=0x1002 output=DISPLAY1 "
          "same_adapter=0 refresh_hz=60 desktop=3840x2160 "
          "render_adapter=NVIDIA_GeForce_RTX_5060_Laptop_GPU render_vendor=0x10DE "
          "containing_same=na adapters=3 swapchain=3840x2160 event=create");
  o.event = "resize";
  REQUIRE(Contains(FormatGpuOutputLine(o), "swapchain=3840x2160 event=resize"));
  GpuOutputInfo unknown;
  REQUIRE(Contains(FormatGpuOutputLine(unknown),
                   "adapter=unknown vendor=0x0000 output=unknown "
                   "same_adapter=na"));
  GpuCapsInfo c;
  c.vendor = 0x10DE;
  c.dedicated_mb = 8000;
  c.shared_mb = 16000;
  c.gpu_upload_heap = 1;
  c.uma = 0;
  c.cache_coherent_uma = 0;
  c.ps_stencil_ref = 0;
  c.rov = 1;
  c.sample_positions_tier = 2;
  c.msaa[0] = {"rgba8", 1, 1};
  c.msaa[1] = {"d24s8", 1, -1};
  c.msaa_count = 2;
  REQUIRE(FormatGpuCapsLine(c) ==
          "MCLA_GPUCAPS v=1 vendor=0x10DE dedicated_mb=8000 shared_mb=16000 gpu_upload_heap=1 "
          "uma=0 cache_coherent_uma=0 ps_stencil_ref=0 stencil_transfer_passes=8 rov=1 "
          "sample_positions_tier=2 msaa_quality=rgba8:2x=1,4x=1;d24s8:2x=1,4x=na");
  GpuCapsInfo none;
  REQUIRE(Contains(FormatGpuCapsLine(none), "gpu_upload_heap=na uma=na"));
  REQUIRE(Contains(FormatGpuCapsLine(none), "stencil_transfer_passes=na"));
  REQUIRE(Contains(FormatGpuCapsLine(none), "msaa_quality=na"));
}

TEST_CASE("l107 tiling audit: draws per surface key and window offset", "[l107]") {
  rex::graphics::GpuSurfaceAudit audit;
  // Two tiles of the main 4x surface, (0, 0) and (0, -320): offset raw is
  // x | y << 16 with 15-bit signed fields.
  const uint32_t tile2 = uint32_t((-320) & 0x7FFF) << 16;
  const auto main0 = rex::graphics::MakeGpuSurfKey(960, 2, 960, 0, 0);
  const auto main1 = rex::graphics::MakeGpuSurfKey(960, 2, 960, 0, tile2);
  const auto post = rex::graphics::MakeGpuSurfKey(480, 0, 0, 0, 0);
  for (int i = 0; i < 5; ++i) {
    audit.OnDraw(main0);
  }
  audit.OnDraw(post);
  for (int i = 0; i < 4; ++i) {
    audit.OnDraw(main1);
  }
  const std::string field = audit.TakeDrawsByKeyField(2);
  REQUIRE(field ==
          " draws_by_key=p960m4c960d0o0,0:5;p960m4c960d0o0,-320:4 draw_keys=3 draws_overflow=0");
  REQUIRE(audit.TakeDrawsByKeyField(2) == " draws_by_key=none draw_keys=0 draws_overflow=0");
  // More keys than slots are counted as overflow.
  for (uint32_t i = 0; i < rex::graphics::GpuSurfaceAudit::kMaxKeys + 3; ++i) {
    audit.OnDraw(rex::graphics::MakeGpuSurfKey(80 + i, 0, 0, 0, 0));
  }
  REQUIRE(Contains(audit.TakeDrawsByKeyField(1), "draw_keys=32 draws_overflow=3"));
}
