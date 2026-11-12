/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l96 command-processor census and lever 1
 */

#include <catch2/catch_approx.hpp>
#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/cp_packet_census.h>
#include <rex/graphics/util/deferred_fence_writes.h>
#include <rex/perf/perf_split.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace {

using Catch::Approx;
using rex::graphics::ClassifyType3Opcode;
using rex::graphics::CpPacketSampler;
using rex::graphics::CpPacketsLineOptions;
using rex::graphics::CpSchedstat;
using rex::graphics::DeferredFenceWrite;
using rex::graphics::DeferredFenceWriteQueue;
using rex::graphics::DrawIdentityTracker;
using rex::graphics::DrawStateDirty;
using rex::graphics::FencePollGate;
using rex::graphics::FencePollPoint;
using rex::graphics::ShaderLoadMemo;
using rex::perf::PerfPacketClass;
using rex::perf::PerfPacketCounters;

size_t Index(PerfPacketClass k) {
  return size_t(k);
}

uint32_t Swap(uint32_t v) {
  return rex::graphics::CensusByteSwap32(v);
}

}  // namespace

TEST_CASE("l96 census classifies the type-3 opcodes", "[l96][cp-census]") {
  namespace op = rex::graphics::cp_census_opcode;
  CHECK(ClassifyType3Opcode(op::kDrawIndx) == PerfPacketClass::kDraw);
  CHECK(ClassifyType3Opcode(op::kDrawIndx2) == PerfPacketClass::kDraw);
  CHECK(ClassifyType3Opcode(op::kImLoad) == PerfPacketClass::kImLoad);
  CHECK(ClassifyType3Opcode(op::kImLoadImmediate) == PerfPacketClass::kImLoad);
  CHECK(ClassifyType3Opcode(op::kSetConstant) == PerfPacketClass::kConstant);
  CHECK(ClassifyType3Opcode(op::kSetConstant2) == PerfPacketClass::kConstant);
  CHECK(ClassifyType3Opcode(op::kLoadAluConstant) == PerfPacketClass::kConstant);
  CHECK(ClassifyType3Opcode(op::kSetShaderConstants) == PerfPacketClass::kConstant);
  CHECK(ClassifyType3Opcode(op::kWaitRegMem) == PerfPacketClass::kWaitRegMem);
  CHECK(ClassifyType3Opcode(op::kEventWrite) == PerfPacketClass::kEventWrite);
  CHECK(ClassifyType3Opcode(op::kEventWriteShd) == PerfPacketClass::kEventWrite);
  CHECK(ClassifyType3Opcode(op::kEventWriteExt) == PerfPacketClass::kEventWrite);
  CHECK(ClassifyType3Opcode(op::kEventWriteZpd) == PerfPacketClass::kEventWrite);
  CHECK(ClassifyType3Opcode(op::kXeSwap) == PerfPacketClass::kSwap);
  CHECK(ClassifyType3Opcode(op::kIndirectBuffer) == PerfPacketClass::kIndirect);
  CHECK(ClassifyType3Opcode(op::kIndirectBufferPfd) == PerfPacketClass::kIndirect);
  CHECK(ClassifyType3Opcode(op::kNop) == PerfPacketClass::kOther);
  CHECK(ClassifyType3Opcode(op::kMemWrite) == PerfPacketClass::kOther);
  CHECK(ClassifyType3Opcode(0x7F) == PerfPacketClass::kOther);
  CHECK(rex::graphics::PacketClassTimedAlways(PerfPacketClass::kDraw));
  CHECK(rex::graphics::PacketClassTimedAlways(PerfPacketClass::kWaitRegMem));
  CHECK(rex::graphics::PacketClassTimedAlways(PerfPacketClass::kSwap));
  CHECK_FALSE(rex::graphics::PacketClassTimedAlways(PerfPacketClass::kType0));
  CHECK_FALSE(rex::graphics::PacketClassTimed(PerfPacketClass::kIndirect));
  CHECK(rex::graphics::PacketClassTimed(PerfPacketClass::kOther));
  CHECK(std::string(rex::graphics::Pm4OpcodeName(op::kDrawIndx)) == "DRAW_INDX");
  CHECK(std::string(rex::graphics::Pm4OpcodeName(op::kXeSwap)) == "XE_SWAP");
  CHECK(std::string(rex::graphics::Pm4OpcodeName(0x01)) == "?");
  // Every name of the table is distinct and ASCII.
  for (size_t i = 0; i < size_t(PerfPacketClass::kCount); ++i) {
    for (size_t j = i + 1; j < size_t(PerfPacketClass::kCount); ++j) {
      CHECK(std::string(rex::perf::kPerfPacketClassNames[i]) !=
            std::string(rex::perf::kPerfPacketClassNames[j]));
    }
  }
}

TEST_CASE("l96 packet sampler takes about one packet in 16", "[l96][cp-census]") {
  CpPacketSampler sampler;
  uint32_t taken = 0;
  constexpr uint32_t kN = 160000;
  for (uint32_t i = 0; i < kN; ++i) {
    taken += sampler.Next() ? 1 : 0;
  }
  CHECK(taken > kN / 16 * 9 / 10);
  CHECK(taken < kN / 16 * 11 / 10);
}

TEST_CASE("l96 fence poll gate: interval 0 polls at every point", "[l96][fence-gate]") {
  FencePollGate gate;
  uint32_t clock_reads = 0;
  auto now = [&] {
    ++clock_reads;
    return uint64_t(0);
  };
  for (int i = 0; i < 100; ++i) {
    CHECK(gate.ShouldPoll(FencePollPoint::kPacket, now));
    CHECK(gate.ShouldPoll(FencePollPoint::kDraw, now));
  }
  CHECK(clock_reads == 0);
}

TEST_CASE("l96 fence poll gate: never more than N-1 optional points skipped", "[l96][fence-gate]") {
  for (const uint32_t interval : {1u, 2u, 7u, 8u, 64u, 100u}) {
    FencePollGate gate;
    gate.Configure(interval, UINT64_MAX);  // time rule off
    uint64_t tsc = 0;
    uint32_t clock_reads = 0;
    auto now = [&] {
      ++clock_reads;
      return tsc;
    };
    uint32_t skipped_run = 0;
    uint32_t max_run = 0;
    uint32_t polls = 0;
    std::mt19937 rng(interval);
    for (int i = 0; i < 20000; ++i) {
      const FencePollPoint point = (rng() % 3) ? FencePollPoint::kPacket : FencePollPoint::kDraw;
      if (gate.ShouldPoll(point, now)) {
        ++polls;
        skipped_run = 0;
      } else {
        ++skipped_run;
        max_run = std::max(max_run, skipped_run);
      }
    }
    CHECK(max_run == interval - 1);
    CHECK(polls == 20000 / interval);
    // The clock is read at a poll and on every 8th skipped point at most.
    CHECK(clock_reads <= polls + 20000 / 8 + 1);
  }
}

TEST_CASE("l96 fence poll gate: required points always poll and restart the count",
          "[l96][fence-gate]") {
  FencePollGate gate;
  gate.Configure(64, UINT64_MAX);
  auto now = [] { return uint64_t(5); };
  for (const FencePollPoint required :
       {FencePollPoint::kWaitRegMem, FencePollPoint::kIdle, FencePollPoint::kFrame}) {
    CHECK(rex::graphics::FencePollRequired(required));
    for (int i = 0; i < 10; ++i) {
      CHECK_FALSE(gate.ShouldPoll(FencePollPoint::kPacket, now));
    }
    CHECK(gate.ShouldPoll(required, now));
    // The count restarted: 63 optional points are skipped again.
    for (int i = 0; i < 63; ++i) {
      CHECK_FALSE(gate.ShouldPoll(FencePollPoint::kPacket, now));
    }
    CHECK(gate.ShouldPoll(FencePollPoint::kPacket, now));
  }
  CHECK_FALSE(rex::graphics::FencePollRequired(FencePollPoint::kPacket));
  CHECK_FALSE(rex::graphics::FencePollRequired(FencePollPoint::kDraw));
}

TEST_CASE("l96 fence poll gate: polls when the time bound elapsed", "[l96][fence-gate]") {
  FencePollGate gate;
  // 20 us at 3000 MHz.
  CHECK(rex::graphics::FencePollMaxTicks(3000.0) == 60000);
  CHECK(rex::graphics::FencePollMaxTicks(0.0) == 60000);
  gate.Configure(1000, 60000);
  uint64_t tsc = 1000000;
  auto now = [&] { return tsc; };
  CHECK(gate.ShouldPoll(FencePollPoint::kIdle, now));  // last = 1000000
  for (int i = 0; i < 7; ++i) {
    tsc += 10000;
    CHECK_FALSE(gate.ShouldPoll(FencePollPoint::kPacket, now));
  }
  // 8th point: 80000 ticks since the last poll >= 60000.
  tsc += 10000;
  CHECK(gate.ShouldPoll(FencePollPoint::kPacket, now));
  // Slow clock: not before the interval.
  for (int i = 0; i < 999; ++i) {
    tsc += 1;
    CHECK_FALSE(gate.ShouldPoll(FencePollPoint::kPacket, now));
  }
  CHECK(gate.ShouldPoll(FencePollPoint::kPacket, now));
  gate.SetMaxTicks(5);
  CHECK(gate.max_ticks() == 5);
  CHECK(gate.interval() == 1000);
}

TEST_CASE("l96 fence poll gate model: a fence is stored late, never early", "[l96][fence-gate]") {
  // Model of the command processor: packets in submissions, a GPU that
  // completes submissions at random times, fence writes deferred to their
  // submission, polls at packet boundaries through the gate and at random
  // WAIT_REG_MEM packets. Every store must see its submission completed; with
  // interval N (time rule off) a completed fence is stored within N optional
  // points.
  for (const uint32_t interval : {0u, 1u, 16u, 64u}) {
    FencePollGate gate;
    gate.Configure(interval, UINT64_MAX);
    DeferredFenceWriteQueue queue;
    std::mt19937 rng(1234 + interval);
    uint64_t submission_current = 1;
    uint64_t completed = 0;
    uint64_t gpu_target = 0;
    uint32_t stores = 0;
    bool early = false;
    uint64_t max_delay = 0;
    uint64_t packet = 0;
    // Packet index at which each submission was first seen completed.
    std::vector<uint64_t> first_complete(100000, UINT64_MAX);
    auto poll = [&] {
      queue.Flush(completed, 0, 0, false, [&](const DeferredFenceWrite& w, uint64_t, uint64_t) {
        ++stores;
        if (w.submission > completed) {
          early = true;
        }
        const uint64_t seen = first_complete[w.submission];
        if (seen != UINT64_MAX && packet >= seen) {
          max_delay = std::max(max_delay, packet - seen);
        }
      });
    };
    for (packet = 0; packet < 100000; ++packet) {
      // The GPU progresses.
      if (gpu_target > completed && (rng() % 7) == 0) {
        ++completed;
        if (first_complete[completed] == UINT64_MAX) {
          first_complete[completed] = packet;
        }
      }
      const uint32_t roll = rng() % 100;
      if (roll < 2) {
        // Submission boundary.
        gpu_target = submission_current;
        ++submission_current;
      } else if (roll < 5) {
        DeferredFenceWrite w;
        w.address = 0x1000;
        w.value = uint32_t(packet);
        w.submission = submission_current;
        queue.Push(w, completed);
      }
      if (roll == 99) {
        // WAIT_REG_MEM: always polls.
        CHECK(gate.ShouldPoll(FencePollPoint::kWaitRegMem, [] { return uint64_t(0); }));
        poll();
      } else if (!queue.empty() &&
                 gate.ShouldPoll(FencePollPoint::kPacket, [] { return uint64_t(0); })) {
        poll();
      }
    }
    CHECK_FALSE(early);
    CHECK(stores > 100);
    // A completed fence waits at most N-1 skipped points (interval 0 and 1:
    // it is stored at the packet that sees it complete).
    CHECK(max_delay <= (interval ? interval - 1 : 0));
  }
}

TEST_CASE("l96 shader load memo: hit, miss and invalidation", "[l96][im-memo]") {
  ShaderLoadMemo memo;
  std::vector<uint32_t> ucode(200);
  for (uint32_t i = 0; i < ucode.size(); ++i) {
    ucode[i] = i * 2654435761u;
  }
  int dummy_a = 0;
  int dummy_b = 0;
  PerfPacketCounters c;
  int hashes = 0;
  const void* result_value = &dummy_a;
  auto hash_load = [&]() -> const void* {
    ++hashes;
    return result_value;
  };
  auto load = [&](uint32_t type, uint32_t address, uint32_t dwords, bool verify) {
    return rex::graphics::MemoizedShaderLoad(memo, verify, type, address, ucode.data(), dwords,
                                             hash_load, c);
  };
  // The keys of this test use distinct slots of the direct-mapped table.
  const uint32_t slot = ShaderLoadMemo::Slot(0, 0x1000, 200);
  REQUIRE(slot != ShaderLoadMemo::Slot(1, 0x1000, 200));
  REQUIRE(slot != ShaderLoadMemo::Slot(0, 0x2000, 200));
  REQUIRE(slot != ShaderLoadMemo::Slot(0, 0x1000, 199));
  CHECK(load(0, 0x1000, 200, false) == &dummy_a);
  CHECK(c.im_memo_miss == 1);
  CHECK(hashes == 1);
  CHECK(load(0, 0x1000, 200, false) == &dummy_a);
  CHECK(c.im_memo_hit == 1);
  CHECK(hashes == 1);  // no hash on a hit
  // Another type, address or length: a different key.
  load(1, 0x1000, 200, false);
  load(0, 0x2000, 200, false);
  load(0, 0x1000, 199, false);
  CHECK(c.im_memo_miss == 4);
  // A guard dword changes (the last one): invalidated, rehashed.
  ucode[199] ^= 1;
  result_value = &dummy_b;
  CHECK(load(0, 0x1000, 200, false) == &dummy_b);
  CHECK(c.im_memo_inval == 1);
  CHECK(load(0, 0x1000, 200, false) == &dummy_b);
  CHECK(c.im_memo_hit == 2);
  // Clear: a miss again.
  memo.Clear();
  load(0, 0x1000, 200, false);
  CHECK(c.im_memo_miss == 5);
  // Zero-length ucode is handled.
  load(0, 0x3000, 0, false);
  CHECK(load(0, 0x3000, 0, false) == &dummy_b);
}

TEST_CASE("l96 shader load memo: guard positions and the missed case", "[l96][im-memo]") {
  uint32_t guard[ShaderLoadMemo::kGuardDwords];
  std::vector<uint32_t> ucode(64);
  for (uint32_t i = 0; i < ucode.size(); ++i) {
    ucode[i] = i;
  }
  ShaderLoadMemo::Guard(ucode.data(), 64, guard);
  CHECK(guard[0] == 0);
  CHECK(guard[ShaderLoadMemo::kGuardDwords - 1] == 63);
  CHECK(guard[1] == 9);
  // A change outside the guard positions is not detected without verify ...
  ShaderLoadMemo memo;
  PerfPacketCounters c;
  int a = 0;
  int b = 0;
  const void* value = &a;
  int hashes = 0;
  auto hash_load = [&]() -> const void* {
    ++hashes;
    return value;
  };
  rex::graphics::MemoizedShaderLoad(memo, false, 0, 0x100, ucode.data(), 64, hash_load, c);
  ucode[5] = 12345;
  value = &b;  // the real hash lookup would now return another shader
  CHECK(rex::graphics::MemoizedShaderLoad(memo, false, 0, 0x100, ucode.data(), 64, hash_load, c) ==
        &a);
  CHECK(c.im_memo_mismatch == 0);
  // ... and verify mode finds it, returns the hashed result and fixes the entry.
  CHECK(rex::graphics::MemoizedShaderLoad(memo, true, 0, 0x100, ucode.data(), 64, hash_load, c) ==
        &b);
  CHECK(c.im_memo_mismatch == 1);
  CHECK(rex::graphics::MemoizedShaderLoad(memo, true, 0, 0x100, ucode.data(), 64, hash_load, c) ==
        &b);
  CHECK(c.im_memo_mismatch == 1);
  CHECK(c.im_memo_hit == 3);
  CHECK(hashes == 3);  // first miss + two verified hits
}

TEST_CASE("l96 draw identity: state registers and constants", "[l96][draw-ident]") {
  using rex::graphics::IsDrawStateRegister;
  using rex::graphics::IsShaderConstantRegister;
  CHECK_FALSE(IsDrawStateRegister(0x1FFF));
  CHECK(IsDrawStateRegister(0x2000));
  CHECK(IsDrawStateRegister(0x21F8));
  CHECK_FALSE(IsDrawStateRegister(0x21F9));
  CHECK_FALSE(IsDrawStateRegister(0x21FA));
  CHECK_FALSE(IsDrawStateRegister(0x21FB));
  CHECK_FALSE(IsDrawStateRegister(0x21FC));
  CHECK(IsDrawStateRegister(0x21FD));
  CHECK(IsDrawStateRegister(0x3FFF));
  CHECK_FALSE(IsDrawStateRegister(0x4000));
  CHECK(IsShaderConstantRegister(0x4000));
  CHECK(IsShaderConstantRegister(0x4927));
  CHECK_FALSE(IsShaderConstantRegister(0x4928));
  CHECK_FALSE(IsShaderConstantRegister(0x3FFF));
}

TEST_CASE("l96 draw identity: counts same-state draws", "[l96][draw-ident]") {
  DrawIdentityTracker t;
  PerfPacketCounters c;
  int vs = 0;
  int ps = 0;
  int ps2 = 0;
  t.Evaluate(1, 10, &vs, &ps, c);
  CHECK(c.draws_ident == 1);
  CHECK(c.draws_state_same == 0);  // the first draw is never "same"
  CHECK(c.draws_pso_same == 0);
  // Nothing written: everything same.
  t.Evaluate(1, 10, &vs, &ps, c);
  CHECK(c.draws_state_same == 1);
  CHECK(c.draws_value_same == 1);
  CHECK(c.draws_pso_same == 1);
  CHECK(c.draws_rt_same == 1);
  CHECK(c.draws_tex_same == 1);
  CHECK(c.draws_const_only == 0);
  // Only constants and the draw packet's own registers written.
  t.dirty.NoteWrite(0x4010, 1, 2);
  t.dirty.NoteWrite(0x21FC, 1, 2);
  t.dirty.NoteWrite(0x0578, 1, 2);  // a scratch register: does not count
  t.Evaluate(1, 10, &vs, &ps, c);
  CHECK(c.draws_state_same == 2);
  CHECK(c.draws_const_only == 1);
  // A state register rewritten with its value: written, not changed.
  t.dirty.NoteWrite(0x2100, 7, 7);
  t.Evaluate(1, 10, &vs, &ps, c);
  CHECK(c.draws_state_same == 2);
  CHECK(c.draws_value_same == 3);
  // A changed state register, another pipeline, render targets, bindings.
  t.dirty.NoteWrite(0x2100, 7, 8);
  t.bindings_written = true;
  t.Evaluate(2, 11, &vs, &ps, c);
  CHECK(c.draws_value_same == 3);
  CHECK(c.draws_pso_same == 3);
  CHECK(c.draws_rt_same == 3);
  CHECK(c.draws_tex_same == 3);
  // A shader change breaks state identity.
  t.Evaluate(2, 11, &vs, &ps2, c);
  CHECK(c.draws_state_same == 2);
  CHECK(c.draws_value_same == 3);
  CHECK(c.draws_pso_same == 4);
  CHECK(c.draws_ident == 6);
}

TEST_CASE("l96 draw identity: bulk range notes compare swapped values", "[l96][draw-ident]") {
  std::vector<uint32_t> regs(0x5000, 0);
  regs[0x2001] = 0x11223344u;
  DrawStateDirty dirty;
  dirty.state_written = false;
  dirty.state_changed = false;
  dirty.const_written = false;
  // Same value (big-endian source): written, not changed.
  const uint32_t same[2] = {Swap(0u), Swap(0x11223344u)};
  rex::graphics::NoteDrawStateRange(dirty, regs.data(), uint32_t(regs.size()), 0x2000, same, 2);
  CHECK(dirty.state_written);
  CHECK_FALSE(dirty.state_changed);
  CHECK_FALSE(dirty.const_written);
  const uint32_t other[2] = {Swap(0u), Swap(0x11223345u)};
  rex::graphics::NoteDrawStateRange(dirty, regs.data(), uint32_t(regs.size()), 0x2000, other, 2);
  CHECK(dirty.state_changed);
  // Only the draw packet's own registers: nothing.
  DrawStateDirty d2;
  d2.state_written = d2.state_changed = d2.const_written = false;
  const uint32_t four[4] = {1, 2, 3, 4};
  rex::graphics::NoteDrawStateRange(d2, regs.data(), uint32_t(regs.size()), 0x21F9, four, 4);
  CHECK_FALSE(d2.state_written);
  // A range ending in the constants.
  std::vector<uint32_t> src(8, 0);
  rex::graphics::NoteDrawStateRange(d2, regs.data(), uint32_t(regs.size()), 0x3FFC, src.data(), 8);
  CHECK(d2.const_written);
  CHECK(d2.state_written);
  CHECK_FALSE(d2.state_changed);
}

TEST_CASE("l96 constant store counts unchanged dwords", "[l96][cp-census]") {
  uint32_t dst[5] = {1, 2, 3, 4, 5};
  const uint32_t src[5] = {Swap(1), Swap(9), Swap(3), Swap(9), Swap(5)};
  CHECK(rex::graphics::StoreSwappedCountUnchanged(dst, src, 5) == 3);
  CHECK(dst[0] == 1);
  CHECK(dst[1] == 9);
  CHECK(dst[3] == 9);
  CHECK(rex::graphics::StoreSwappedCountUnchanged(dst, src, 5) == 5);
  CHECK(rex::graphics::StoreSwappedCountUnchanged(dst, src, 0) == 0);
  CHECK(Swap(0x11223344u) == 0x44332211u);
}

TEST_CASE("l96 schedstat parse", "[l96][cp-census]") {
  const auto s = rex::graphics::ParseSchedstat("123456789 2345 678\n");
  REQUIRE(s.has_value());
  CHECK(s->run_ns == 123456789u);
  CHECK(s->wait_ns == 2345u);
  CHECK(s->slices == 678u);
  CHECK_FALSE(rex::graphics::ParseSchedstat("").has_value());
  CHECK_FALSE(rex::graphics::ParseSchedstat("1 2").has_value());
  CHECK_FALSE(rex::graphics::ParseSchedstat("a b c").has_value());
  CHECK_FALSE(rex::graphics::ParseSchedstat("1 2 3x").has_value());
  const CpSchedstat d =
      rex::graphics::SchedstatDelta(CpSchedstat{100, 50, 3}, CpSchedstat{400, 70, 10});
  CHECK(d.run_ns == 300);
  CHECK(d.wait_ns == 20);
  CHECK(d.slices == 7);
}

TEST_CASE("l96 clock and packet lines", "[l96][cp-census]") {
  rex::graphics::CpClockBench b;
  b.qpc_ns = 21.04;
  b.steady_ns = 22.5;
  b.rdtsc_ns = 7.26;
  b.tsc_invariant = true;
  b.qpf = 10000000;
  b.tsc_mhz = 2995.04;
  b.calls = 100000;
  b.wine = true;
  CHECK(rex::graphics::FormatCpClockLine(b) ==
        "MCLA_CLOCK v=1 qpc_ns=21.0 steady_ns=22.5 rdtsc_ns=7.3 tsc_invariant=1 qpf=10000000 "
        "tsc_mhz=2995.0 calls=100000 wine=1");

  PerfPacketCounters p;
  PerfPacketCounters c;
  c.type[0] = 10;
  c.type[3] = 30;
  c.zero = 2;
  c.opcode[0x22] = 5;
  c.opcode[0x2D] = 20;
  c.opcode[0x3C] = 5;
  c.class_count[Index(PerfPacketClass::kDraw)] = 5;
  c.class_sampled[Index(PerfPacketClass::kDraw)] = 5;
  c.class_ticks[Index(PerfPacketClass::kDraw)] = 2000000;  // 1 ms at 2000 MHz
  c.class_count[Index(PerfPacketClass::kConstant)] = 32;
  c.class_sampled[Index(PerfPacketClass::kConstant)] = 2;
  c.class_ticks[Index(PerfPacketClass::kConstant)] = 200000;  // 0.1 ms sampled -> 1.6 ms
  CpPacketsLineOptions o;
  o.fence_poll_interval = 64;
  o.im_memo = true;
  const std::string line =
      rex::graphics::FormatCpPacketsLine("minute", 4, p, c, 2000.0, o, std::nullopt);
  CHECK(line.rfind("MCLA_CP_PACKETS v=1 reason=minute seq=4 fence_poll_interval=64 "
                   "draw_packet_tsc=0 im_memo=1 im_memo_verify=0 t0=10 t1=0 t2=0 t3=30 zero=2 "
                   "draw_packet_tsc_packets=0 cls=t0:0:0:0.00,t1:0:0:0.00,draw:5:5:1.00,",
                   0) == 0);
  CHECK(line.find(",const:32:2:1.60,") != std::string::npos);
  CHECK(line.find(" ops=2D:SET_CONSTANT:20,22:DRAW_INDX:5,3C:WAIT_REG_MEM:5 sched=na") !=
        std::string::npos);
  CHECK(line.find('\n') == std::string::npos);
  const std::string with_sched = rex::graphics::FormatCpPacketsLine(
      "f10", 5, c, c, 2000.0, o, CpSchedstat{2500000, 1250000, 42});
  CHECK(with_sched.find(" ops=- sched=2.50:1.25:42") != std::string::npos);
}

TEST_CASE("l96 perf split window: census fields", "[l96][perf-split]") {
  rex::perf::PerfSplitInputs previous;
  previous.steady_ns = 1000000000ull;
  previous.tsc = 5000000000ull;
  rex::perf::PerfSplitInputs current = previous;
  // 60 s at 2000 MHz.
  current.steady_ns += 60000000000ull;
  current.tsc += 120000000000ull;
  current.wrm_total_us = 3000;  // 3 ms of WAIT_REG_MEM waits
  current.cp_cycles = 5000000000ull;
  auto& c = current.counters;
  c.draws = 1000;
  c.sampled = 1000;
  c.phase_ticks[size_t(rex::perf::PerfPhase::kSetup)] = 20000000;  // 10 ms of phases
  auto& q = c.packets;
  q.type[0] = 100;
  q.type[1] = 2;
  q.type[2] = 3;
  q.type[3] = 4000;
  q.zero = 5;
  q.class_count[Index(PerfPacketClass::kDraw)] = 1000;
  q.class_sampled[Index(PerfPacketClass::kDraw)] = 1000;
  q.class_ticks[Index(PerfPacketClass::kDraw)] = 30000000;  // 15 ms exclusive
  q.draw_packet_ticks = 40000000;                           // 20 ms inclusive
  q.class_count[Index(PerfPacketClass::kConstant)] = 1600;
  q.class_sampled[Index(PerfPacketClass::kConstant)] = 100;
  q.class_ticks[Index(PerfPacketClass::kConstant)] = 2000000;  // 1 ms sampled -> 16 ms
  q.class_count[Index(PerfPacketClass::kWaitRegMem)] = 10;
  q.class_sampled[Index(PerfPacketClass::kWaitRegMem)] = 10;
  q.class_ticks[Index(PerfPacketClass::kWaitRegMem)] = 10000000;  // 5 ms incl. 3 ms waits
  q.fence_polls = 900;
  q.fence_polls_pkt = 800;
  q.fence_polls_draw = 100;
  q.fence_polls_skipped = 7;
  q.fence_poll_pkt_sampled = 50;
  q.fence_poll_pkt_ticks = 200000;  // 0.1 ms sampled -> 1.6 ms
  q.im_loads = 40;
  q.im_load_imm = 2;
  q.im_load_dw = 4200;
  q.im_load_hashes = 32;
  q.im_load_hash_sampled = 2;
  q.im_load_hash_ticks = 2000;  // 1 us -> 16 us
  q.im_memo_hit = 3;
  q.alu_dw_written = 1000;
  q.alu_dw_unchanged = 600;
  q.cb_uploads = 9;
  q.cb_upload_bytes = 4096;
  q.draws_ident = 900;
  q.draws_state_same = 100;
  q.draws_const_only = 50;
  const rex::perf::PerfSplitWindow w = rex::perf::ComputePerfSplitWindow(previous, current, 1);
  CHECK(w.pkt_t0 == 100);
  CHECK(w.pkt_t1 == 2);
  CHECK(w.pkt_t2 == 3);
  CHECK(w.pkt_t3 == 4000);
  CHECK(w.pkt_zero == 5);
  CHECK(w.pkt_sampled == 100);  // draw, wrm and swap are not sampled
  CHECK(w.draw_ms == Approx(10.0));
  CHECK(w.pkt_draw_ms == Approx(15.0));
  CHECK(w.draw_pkt_tsc_ms == Approx(20.0));
  CHECK(w.draw_pkt_outside_ms == Approx(5.0));
  CHECK(w.pkt_const_ms == Approx(16.0));
  CHECK(w.pkt_wrm_ms == Approx(5.0));
  CHECK(w.fence_polls == 900);
  CHECK(w.fence_polls_skipped == 7);
  CHECK(w.fence_poll_pkt_ms == Approx(1.6));
  CHECK(w.fence_poll_draw_ms == Approx(0.0));
  CHECK(w.im_load_hash_ms == Approx(0.016));
  CHECK(w.im_loads == 40);
  CHECK(w.alu_dw_unchanged == 600);
  CHECK(w.cb_upload_kb == 4);
  CHECK(w.draws_state_same == 100);
  CHECK(w.cp_mcycles == 5000);
  // packets_other minus: const 16, draw outside 5, wrm beyond its waits 2,
  // packet fence polls 1.6.
  CHECK(w.packets_unattributed_ms == Approx(w.packets_other_ms - 16.0 - 5.0 - 2.0 - 1.6));

  const std::string line = rex::perf::FormatPerfSplitLine(w);
  const char* const keys[] = {" pkt_t0=",
                              " pkt_t0_ms=",
                              " pkt_draw_ms=",
                              " draw_pkt_tsc_ms=",
                              " draw_pkt_outside_ms=",
                              " pkt_imload_ms=",
                              " pkt_const_ms=",
                              " pkt_wrm_ms=",
                              " pkt_event_ms=",
                              " pkt_swap_ms=",
                              " pkt_other_ms=",
                              " fence_polls=",
                              " fence_polls_pkt=",
                              " fence_polls_draw=",
                              " fence_polls_skipped=",
                              " fence_poll_pkt_ms=",
                              " fence_poll_draw_ms=",
                              " packets_unattributed_ms=",
                              " im_loads=",
                              " im_load_imm=",
                              " im_load_dw=",
                              " im_load_hashes=",
                              " im_load_hash_ms=",
                              " im_memo_hit=",
                              " im_memo_miss=",
                              " im_memo_inval=",
                              " im_memo_mismatch=",
                              " alu_dw_written=",
                              " alu_dw_unchanged=",
                              " cb_uploads=",
                              " cb_upload_kb=",
                              " draws_ident=",
                              " draws_state_same=",
                              " draws_value_same=",
                              " draws_pso_same=",
                              " draws_rt_same=",
                              " draws_tex_same=",
                              " draws_const_only=",
                              " cp_mcycles="};
  for (const char* key : keys) {
    const size_t first = line.find(key);
    REQUIRE(first != std::string::npos);
    CHECK(line.find(key, first + 1) == std::string::npos);
  }
  // Appended after the l82 fields, before the trailer.
  CHECK(line.find(" bulk_runs=") < line.find(" pkt_t0="));
  CHECK(line.find(" cp_mcycles=") < line.find(" render_tid="));

  // Totals add up.
  rex::perf::PerfSplitWindow total;
  rex::perf::AccumulatePerfSplitWindow(total, w);
  rex::perf::AccumulatePerfSplitWindow(total, w);
  CHECK(total.fence_polls == 1800);
  CHECK(total.pkt_const_ms == Approx(32.0));
}
