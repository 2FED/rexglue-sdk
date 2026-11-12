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

#pragma once

// M11 l96: pure helpers of the command-processor packet census
// (MCLA_PERF_SPLIT l96 fields and the MCLA_CP_PACKETS line) and of the three
// lever-1 switches (cp_fence_poll_interval, cp_draw_packet_tsc,
// shader_im_load_memo / shader_im_load_memo_verify). No globals, no OS calls;
// unit-tested in tests/unit/graphics/cp_packet_census_test.cpp.

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <rex/perf/perf_split.h>

namespace rex::graphics {

// PM4 type-3 opcodes used by the census (rex/graphics/xenos.h; checked with
// static_asserts in command_processor.cpp).
namespace cp_census_opcode {
inline constexpr uint32_t kNop = 0x10;
inline constexpr uint32_t kRegRmw = 0x21;
inline constexpr uint32_t kDrawIndx = 0x22;
inline constexpr uint32_t kVizQuery = 0x23;
inline constexpr uint32_t kWaitForIdle = 0x26;
inline constexpr uint32_t kImLoad = 0x27;
inline constexpr uint32_t kImLoadImmediate = 0x2B;
inline constexpr uint32_t kSetConstant = 0x2D;
inline constexpr uint32_t kLoadAluConstant = 0x2F;
inline constexpr uint32_t kDrawIndx2 = 0x36;
inline constexpr uint32_t kIndirectBufferPfd = 0x37;
inline constexpr uint32_t kInvalidateState = 0x3B;
inline constexpr uint32_t kWaitRegMem = 0x3C;
inline constexpr uint32_t kMemWrite = 0x3D;
inline constexpr uint32_t kRegToMem = 0x3E;
inline constexpr uint32_t kIndirectBuffer = 0x3F;
inline constexpr uint32_t kCondWrite = 0x45;
inline constexpr uint32_t kEventWrite = 0x46;
inline constexpr uint32_t kMeInit = 0x48;
inline constexpr uint32_t kSetBinMask = 0x50;
inline constexpr uint32_t kSetBinSelect = 0x51;
inline constexpr uint32_t kInterrupt = 0x54;
inline constexpr uint32_t kSetConstant2 = 0x55;
inline constexpr uint32_t kSetShaderConstants = 0x56;
inline constexpr uint32_t kEventWriteShd = 0x58;
inline constexpr uint32_t kEventWriteExt = 0x5A;
inline constexpr uint32_t kEventWriteZpd = 0x5B;
inline constexpr uint32_t kContextUpdate = 0x5E;
inline constexpr uint32_t kSetBinMaskLo = 0x60;
inline constexpr uint32_t kSetBinMaskHi = 0x61;
inline constexpr uint32_t kSetBinSelectLo = 0x62;
inline constexpr uint32_t kSetBinSelectHi = 0x63;
inline constexpr uint32_t kXeSwap = 0x64;
}  // namespace cp_census_opcode

constexpr rex::perf::PerfPacketClass ClassifyType3Opcode(uint32_t opcode) {
  using rex::perf::PerfPacketClass;
  namespace op = cp_census_opcode;
  switch (opcode) {
    case op::kDrawIndx:
    case op::kDrawIndx2:
      return PerfPacketClass::kDraw;
    case op::kImLoad:
    case op::kImLoadImmediate:
      return PerfPacketClass::kImLoad;
    case op::kSetConstant:
    case op::kSetConstant2:
    case op::kLoadAluConstant:
    case op::kSetShaderConstants:
      return PerfPacketClass::kConstant;
    case op::kWaitRegMem:
      return PerfPacketClass::kWaitRegMem;
    case op::kEventWrite:
    case op::kEventWriteShd:
    case op::kEventWriteExt:
    case op::kEventWriteZpd:
      return PerfPacketClass::kEventWrite;
    case op::kXeSwap:
      return PerfPacketClass::kSwap;
    case op::kIndirectBuffer:
    case op::kIndirectBufferPfd:
      return PerfPacketClass::kIndirect;
    default:
      return PerfPacketClass::kOther;
  }
}

// Classes timed on every packet (few packets, long or exactly needed);
// the others are timed on a 1-in-16 sample; INDIRECT_BUFFER is not timed.
constexpr bool PacketClassTimedAlways(rex::perf::PerfPacketClass k) {
  using rex::perf::PerfPacketClass;
  return k == PerfPacketClass::kDraw || k == PerfPacketClass::kWaitRegMem ||
         k == PerfPacketClass::kSwap;
}
constexpr bool PacketClassTimed(rex::perf::PerfPacketClass k) {
  return k != rex::perf::PerfPacketClass::kIndirect;
}

inline const char* Pm4OpcodeName(uint32_t opcode) {
  namespace op = cp_census_opcode;
  switch (opcode) {
    case op::kNop:
      return "NOP";
    case op::kRegRmw:
      return "REG_RMW";
    case op::kDrawIndx:
      return "DRAW_INDX";
    case op::kVizQuery:
      return "VIZ_QUERY";
    case op::kWaitForIdle:
      return "WAIT_FOR_IDLE";
    case op::kImLoad:
      return "IM_LOAD";
    case op::kImLoadImmediate:
      return "IM_LOAD_IMMEDIATE";
    case op::kSetConstant:
      return "SET_CONSTANT";
    case op::kLoadAluConstant:
      return "LOAD_ALU_CONSTANT";
    case op::kDrawIndx2:
      return "DRAW_INDX_2";
    case op::kIndirectBufferPfd:
      return "INDIRECT_BUFFER_PFD";
    case op::kInvalidateState:
      return "INVALIDATE_STATE";
    case op::kWaitRegMem:
      return "WAIT_REG_MEM";
    case op::kMemWrite:
      return "MEM_WRITE";
    case op::kRegToMem:
      return "REG_TO_MEM";
    case op::kIndirectBuffer:
      return "INDIRECT_BUFFER";
    case op::kCondWrite:
      return "COND_WRITE";
    case op::kEventWrite:
      return "EVENT_WRITE";
    case op::kMeInit:
      return "ME_INIT";
    case op::kSetBinMask:
      return "SET_BIN_MASK";
    case op::kSetBinSelect:
      return "SET_BIN_SELECT";
    case op::kInterrupt:
      return "INTERRUPT";
    case op::kSetConstant2:
      return "SET_CONSTANT2";
    case op::kSetShaderConstants:
      return "SET_SHADER_CONSTANTS";
    case op::kEventWriteShd:
      return "EVENT_WRITE_SHD";
    case op::kEventWriteExt:
      return "EVENT_WRITE_EXT";
    case op::kEventWriteZpd:
      return "EVENT_WRITE_ZPD";
    case op::kContextUpdate:
      return "CONTEXT_UPDATE";
    case op::kSetBinMaskLo:
      return "SET_BIN_MASK_LO";
    case op::kSetBinMaskHi:
      return "SET_BIN_MASK_HI";
    case op::kSetBinSelectLo:
      return "SET_BIN_SELECT_LO";
    case op::kSetBinSelectHi:
      return "SET_BIN_SELECT_HI";
    case op::kXeSwap:
      return "XE_SWAP";
    default:
      return "?";
  }
}

// 1-in-16 packet sampler (xorshift32, as PerfSplitAccumulator::SampleNext).
struct CpPacketSampler {
  uint32_t state = 0x2545F491u;
  bool Next() {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return (state & (rex::perf::kPerfSplitSampleDivisor - 1)) == 0;
  }
};

// ---------------------------------------------------------------------------
// cp_fence_poll_interval
// ---------------------------------------------------------------------------

// Where the command processor services its deferred fence writes. kPacket
// (every PM4 packet boundary) and kDraw (every draw) are optional poll
// points that the interval may skip; the others always poll.
enum class FencePollPoint : uint8_t {
  kPacket,
  kDraw,
  kWaitRegMem,  // every WAIT_REG_MEM poll iteration
  kIdle,        // the ring-idle loop
  kFrame,       // the guest swap (frame boundary)
};

constexpr bool FencePollRequired(FencePollPoint point) {
  return point != FencePollPoint::kPacket && point != FencePollPoint::kDraw;
}

// Rate limit of the optional poll points. Interval 0: every point polls
// (the behaviour before l96). Interval N: an optional point polls when N
// optional points have passed since the last poll, or when at least
// `max_ticks` TSC ticks have passed (checked on every 8th skipped point, so
// the clock is read at most once per 8 packets); every required point polls
// and restarts the count. Skipping only delays the completed-value read: a
// deferred fence write is stored at the next poll that sees its submission
// complete, never before.
class FencePollGate {
 public:
  void Configure(uint32_t interval, uint64_t max_ticks) {
    interval_ = interval;
    max_ticks_ = max_ticks;
    since_ = 0;
  }
  // Recalibrated time bound; keeps the count.
  void SetMaxTicks(uint64_t max_ticks) { max_ticks_ = max_ticks; }
  uint32_t interval() const { return interval_; }
  uint64_t max_ticks() const { return max_ticks_; }

  template <typename NowTsc>
  bool ShouldPoll(FencePollPoint point, NowTsc&& now_tsc) {
    if (!interval_) {
      return true;
    }
    if (FencePollRequired(point)) {
      since_ = 0;
      last_tsc_ = now_tsc();
      return true;
    }
    ++since_;
    if (since_ >= interval_) {
      since_ = 0;
      last_tsc_ = now_tsc();
      return true;
    }
    if ((since_ & 7) == 0) {
      const uint64_t now = now_tsc();
      if (now - last_tsc_ >= max_ticks_) {
        since_ = 0;
        last_tsc_ = now;
        return true;
      }
    }
    return false;
  }

 private:
  uint32_t interval_ = 0;
  uint64_t max_ticks_ = 0;
  uint32_t since_ = 0;
  uint64_t last_tsc_ = 0;
};

// The time bound of the gate: 20 us.
inline constexpr uint32_t kFencePollMaxUs = 20;

constexpr uint64_t FencePollMaxTicks(double tsc_mhz) {
  // 3 GHz when the rate is not known yet.
  return uint64_t((tsc_mhz > 0.0 ? tsc_mhz : 3000.0) * double(kFencePollMaxUs));
}

// ---------------------------------------------------------------------------
// Draw identity (draws_state_same and neighbours)
// ---------------------------------------------------------------------------

// Draw state registers: the context registers 0x2000..0x3FFF, without the
// four that the draw and event packets write themselves (VGT_EVENT_INITIATOR
// 0x21F9, VGT_DMA_BASE 0x21FA, VGT_DMA_SIZE 0x21FB, VGT_DRAW_INITIATOR
// 0x21FC). Shader constants: 0x4000..0x4927 (float 0x4000..0x47FF, fetch
// 0x4800..0x48BF, bool 0x4900..0x4907, loop 0x4908..0x4927). Everything else
// (config and control registers below 0x2000: scratch, coherency, gamma,
// CP registers) does not count.
inline constexpr uint32_t kDrawStateRegisterFirst = 0x2000;
inline constexpr uint32_t kDrawStateRegisterEnd = 0x4000;
inline constexpr uint32_t kDrawPacketRegisterFirst = 0x21F9;
inline constexpr uint32_t kDrawPacketRegisterLast = 0x21FC;
inline constexpr uint32_t kShaderConstantRegisterFirst = 0x4000;
inline constexpr uint32_t kShaderConstantRegisterLast = 0x4927;
inline constexpr uint32_t kAluConstantRegisterLast = 0x47FF;

constexpr bool IsDrawStateRegister(uint32_t index) {
  return index >= kDrawStateRegisterFirst && index < kDrawStateRegisterEnd &&
         !(index >= kDrawPacketRegisterFirst && index <= kDrawPacketRegisterLast);
}
constexpr bool IsShaderConstantRegister(uint32_t index) {
  return index >= kShaderConstantRegisterFirst && index <= kShaderConstantRegisterLast;
}

// What was written since the previous identity-counted draw. Starts dirty so
// the first draw is never "same".
struct DrawStateDirty {
  bool state_written = true;
  bool state_changed = true;
  bool const_written = true;

  void NoteWrite(uint32_t index, uint32_t old_value, uint32_t new_value) {
    if (IsShaderConstantRegister(index)) {
      const_written = true;
    } else if (IsDrawStateRegister(index)) {
      state_written = true;
      if (old_value != new_value) {
        state_changed = true;
      }
    }
  }
};

inline uint32_t CensusByteSwap32(uint32_t value) {
  return (value >> 24) | ((value >> 8) & 0xFF00u) | ((value << 8) & 0xFF0000u) | (value << 24);
}

// A register range about to be stored from guest (big-endian) memory without
// the per-register path: notes its draw-state and constant writes, comparing
// the draw-state registers with their current values.
inline void NoteDrawStateRange(DrawStateDirty& dirty, const uint32_t* registers,
                               uint32_t register_count, uint32_t start, const uint32_t* source_be,
                               uint32_t count) {
  if (!count) {
    return;
  }
  const uint64_t end = uint64_t(start) + count;
  if (start <= kShaderConstantRegisterLast && end > kShaderConstantRegisterFirst) {
    dirty.const_written = true;
  }
  const uint32_t first = std::max(start, kDrawStateRegisterFirst);
  const uint32_t last_end = uint32_t(
      std::min<uint64_t>(std::min<uint64_t>(end, kDrawStateRegisterEnd), uint64_t(register_count)));
  for (uint32_t index = first; index < last_end; ++index) {
    if (!IsDrawStateRegister(index)) {
      continue;
    }
    dirty.state_written = true;
    if (registers[index] != CensusByteSwap32(source_be[index - start])) {
      dirty.state_changed = true;
      return;
    }
  }
}

class DrawIdentityTracker {
 public:
  DrawStateDirty dirty;
  // A texture or sampler descriptor of the draw was (re)written.
  bool bindings_written = true;

  // Called once per draw that reached the end of the bindings phase.
  // `pipeline` is the pipeline handle, `render_targets` a key of the bound
  // render targets, `vertex_shader` / `pixel_shader` the active shaders.
  void Evaluate(uint64_t pipeline, uint64_t render_targets, const void* vertex_shader,
                const void* pixel_shader, rex::perf::PerfPacketCounters& c) {
    ++c.draws_ident;
    if (have_previous_) {
      const bool shaders_same =
          vertex_shader == previous_vertex_shader_ && pixel_shader == previous_pixel_shader_;
      if (!dirty.state_written && shaders_same) {
        ++c.draws_state_same;
      }
      if (!dirty.state_changed && shaders_same) {
        ++c.draws_value_same;
        if (dirty.const_written) {
          ++c.draws_const_only;
        }
      }
      if (pipeline == previous_pipeline_) {
        ++c.draws_pso_same;
      }
      if (render_targets == previous_render_targets_) {
        ++c.draws_rt_same;
      }
      if (!bindings_written) {
        ++c.draws_tex_same;
      }
    }
    have_previous_ = true;
    previous_pipeline_ = pipeline;
    previous_render_targets_ = render_targets;
    previous_vertex_shader_ = vertex_shader;
    previous_pixel_shader_ = pixel_shader;
    dirty.state_written = false;
    dirty.state_changed = false;
    dirty.const_written = false;
    bindings_written = false;
  }

 private:
  bool have_previous_ = false;
  uint64_t previous_pipeline_ = 0;
  uint64_t previous_render_targets_ = 0;
  const void* previous_vertex_shader_ = nullptr;
  const void* previous_pixel_shader_ = nullptr;
};

// Mixes 64-bit values into a key (render-target identity).
constexpr uint64_t CensusMixKey(uint64_t key, uint64_t value) {
  key ^= value + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2);
  return key;
}

// Stores `count` big-endian dwords (as memory::copy_and_swap) and returns how
// many of them left the stored value unchanged.
inline uint32_t StoreSwappedCountUnchanged(uint32_t* destination, const uint32_t* source_be,
                                           uint32_t count) {
  uint32_t unchanged = 0;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t value = CensusByteSwap32(source_be[i]);
    unchanged += destination[i] == value ? 1u : 0u;
    destination[i] = value;
  }
  return unchanged;
}

// ---------------------------------------------------------------------------
// shader_im_load_memo
// ---------------------------------------------------------------------------

// Memo of pointer-based IM_LOAD packets: (shader type, guest address, dword
// count) -> the shader the ucode hash lookup returned, guarded by 8 ucode
// dwords at fixed positions (the first, the last and 6 spread between them).
// A hit skips the XXH3 hash of the whole ucode and the map lookup. There is
// no write tracking of the guest memory: ucode rewritten in place with the
// same length and the same 8 guard dwords would be missed, which is what
// shader_im_load_memo_verify measures (it still hashes on every hit and
// counts differences). IM_LOAD_IMMEDIATE is never memoised (its address is
// a ring-buffer position).
class ShaderLoadMemo {
 public:
  static constexpr uint32_t kEntries = 4096;
  static constexpr uint32_t kGuardDwords = 8;

  enum class Result : uint8_t { kHit, kMiss, kInvalidated };
  struct Lookup {
    Result result = Result::kMiss;
    const void* value = nullptr;
  };

  ShaderLoadMemo() : entries_(kEntries) {}

  void Clear() {
    for (Entry& entry : entries_) {
      entry.valid = false;
    }
  }

  Lookup Find(uint32_t type, uint32_t address, uint32_t dwords, const uint32_t* ucode) const {
    const Entry& entry = entries_[Slot(type, address, dwords)];
    if (!entry.valid || entry.address != address || entry.dwords != dwords || entry.type != type) {
      return {};
    }
    uint32_t guard[kGuardDwords];
    Guard(ucode, dwords, guard);
    for (uint32_t i = 0; i < kGuardDwords; ++i) {
      if (guard[i] != entry.guard[i]) {
        return {Result::kInvalidated, nullptr};
      }
    }
    return {Result::kHit, entry.value};
  }

  void Store(uint32_t type, uint32_t address, uint32_t dwords, const uint32_t* ucode,
             const void* value) {
    Entry& entry = entries_[Slot(type, address, dwords)];
    entry.valid = true;
    entry.type = type;
    entry.address = address;
    entry.dwords = dwords;
    Guard(ucode, dwords, entry.guard);
    entry.value = value;
  }

  static uint32_t Slot(uint32_t type, uint32_t address, uint32_t dwords) {
    uint32_t h = (address >> 2) * 0x9E3779B1u;
    h ^= dwords * 0x85EBCA77u;
    h ^= type * 0xC2B2AE3Du;
    h ^= h >> 15;
    return h & (kEntries - 1);
  }

  static void Guard(const uint32_t* ucode, uint32_t dwords, uint32_t* out) {
    for (uint32_t i = 0; i < kGuardDwords; ++i) {
      out[i] = dwords ? ucode[uint64_t(dwords - 1) * i / (kGuardDwords - 1)] : 0;
    }
  }

 private:
  struct Entry {
    bool valid = false;
    uint32_t type = 0;
    uint32_t address = 0;
    uint32_t dwords = 0;
    uint32_t guard[kGuardDwords] = {};
    const void* value = nullptr;
  };
  std::vector<Entry> entries_;
};

// One memoised pointer-based IM_LOAD. `hash_load` performs the ucode hash
// and lookup (it counts im_load_hashes itself). With `verify` a hit still
// hashes; a different result is counted in im_memo_mismatch, replaces the
// entry and is returned (the hashed result is always the one used then).
template <typename HashLoad>
const void* MemoizedShaderLoad(ShaderLoadMemo& memo, bool verify, uint32_t type, uint32_t address,
                               const uint32_t* ucode, uint32_t dwords, HashLoad&& hash_load,
                               rex::perf::PerfPacketCounters& c) {
  const ShaderLoadMemo::Lookup found = memo.Find(type, address, dwords, ucode);
  if (found.result == ShaderLoadMemo::Result::kHit) {
    ++c.im_memo_hit;
    if (!verify) {
      return found.value;
    }
    const void* hashed = hash_load();
    if (hashed != found.value) {
      ++c.im_memo_mismatch;
      memo.Store(type, address, dwords, ucode, hashed);
    }
    return hashed;
  }
  if (found.result == ShaderLoadMemo::Result::kInvalidated) {
    ++c.im_memo_inval;
  } else {
    ++c.im_memo_miss;
  }
  const void* hashed = hash_load();
  memo.Store(type, address, dwords, ucode, hashed);
  return hashed;
}

// ---------------------------------------------------------------------------
// Lines
// ---------------------------------------------------------------------------

// Linux schedstat of a thread (/proc/thread-self/schedstat: time on CPU ns,
// time waiting on a run queue ns, timeslices run).
struct CpSchedstat {
  uint64_t run_ns = 0;
  uint64_t wait_ns = 0;
  uint64_t slices = 0;
};

inline std::optional<CpSchedstat> ParseSchedstat(std::string_view text) {
  uint64_t values[3] = {};
  size_t pos = 0;
  for (uint64_t& value : values) {
    while (pos < text.size() && text[pos] == ' ') {
      ++pos;
    }
    if (pos >= text.size() || text[pos] < '0' || text[pos] > '9') {
      return std::nullopt;
    }
    uint64_t v = 0;
    while (pos < text.size() && text[pos] >= '0' && text[pos] <= '9') {
      v = v * 10 + uint64_t(text[pos] - '0');
      ++pos;
    }
    value = v;
  }
  if (pos < text.size() && text[pos] != ' ' && text[pos] != '\n' && text[pos] != '\r') {
    return std::nullopt;
  }
  return CpSchedstat{values[0], values[1], values[2]};
}

inline CpSchedstat SchedstatDelta(const CpSchedstat& previous, const CpSchedstat& current) {
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  return {d(current.run_ns, previous.run_ns), d(current.wait_ns, previous.wait_ns),
          d(current.slices, previous.slices)};
}

// MCLA_CLOCK v=1: cost of one call of each clock source, measured over
// `calls` calls each on the command processor thread at start-up.
struct CpClockBench {
  double qpc_ns = 0.0;
  double steady_ns = 0.0;
  double rdtsc_ns = 0.0;
  bool tsc_invariant = false;
  uint64_t qpf = 0;
  double tsc_mhz = 0.0;
  uint32_t calls = 0;
  bool wine = false;
};

inline std::string FormatCpClockLine(const CpClockBench& b) {
  return fmt::format(
      "MCLA_CLOCK v=1 qpc_ns={:.1f} steady_ns={:.1f} rdtsc_ns={:.1f} tsc_invariant={} qpf={} "
      "tsc_mhz={:.1f} calls={} wine={}",
      b.qpc_ns, b.steady_ns, b.rdtsc_ns, int(b.tsc_invariant), b.qpf, b.tsc_mhz, b.calls,
      int(b.wine));
}

struct CpPacketsLineOptions {
  uint32_t fence_poll_interval = 0;
  bool draw_packet_tsc = false;
  bool im_memo = false;
  bool im_memo_verify = false;
};

// MCLA_CP_PACKETS v=1: the per-window census detail next to each
// MCLA_PERF_SPLIT line (same reason and seq): the switches, packets by type,
// per class count:timed:ms (ms scaled like the split's class fields), every
// type-3 opcode seen in the window as hex:name:count (by count, highest
// first) and the CP thread's run-queue statistics when available.
inline std::string FormatCpPacketsLine(std::string_view reason, uint64_t seq,
                                       const rex::perf::PerfPacketCounters& previous,
                                       const rex::perf::PerfPacketCounters& current, double tsc_mhz,
                                       const CpPacketsLineOptions& options,
                                       const std::optional<CpSchedstat>& sched_delta) {
  using rex::perf::PerfPacketClass;
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  std::string line = fmt::format(
      "MCLA_CP_PACKETS v=1 reason={} seq={} fence_poll_interval={} draw_packet_tsc={} im_memo={} "
      "im_memo_verify={} t0={} t1={} t2={} t3={} zero={} draw_packet_tsc_packets={} cls=",
      rex::perf::SanitizePerfSplitReason(reason), seq, options.fence_poll_interval,
      int(options.draw_packet_tsc), int(options.im_memo), int(options.im_memo_verify),
      d(current.type[0], previous.type[0]), d(current.type[1], previous.type[1]),
      d(current.type[2], previous.type[2]), d(current.type[3], previous.type[3]),
      d(current.zero, previous.zero),
      d(current.draw_packet_tsc_packets, previous.draw_packet_tsc_packets));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < size_t(PerfPacketClass::kCount); ++i) {
    const uint64_t count = d(current.class_count[i], previous.class_count[i]);
    const uint64_t sampled = d(current.class_sampled[i], previous.class_sampled[i]);
    const double ms = rex::perf::ScaleSampled(
        rex::perf::TicksToMs(d(current.class_ticks[i], previous.class_ticks[i]), tsc_mhz), count,
        sampled);
    fmt::format_to(out, "{}{}:{}:{}:{:.2f}", i ? "," : "", rex::perf::kPerfPacketClassNames[i],
                   count, sampled, ms);
  }
  std::vector<std::pair<uint64_t, uint32_t>> ops;
  for (uint32_t opcode = 0; opcode < rex::perf::kPerfPacketOpcodeCount; ++opcode) {
    const uint64_t count = d(current.opcode[opcode], previous.opcode[opcode]);
    if (count) {
      ops.emplace_back(count, opcode);
    }
  }
  std::sort(ops.begin(), ops.end(), [](const auto& a, const auto& b) {
    return a.first != b.first ? a.first > b.first : a.second < b.second;
  });
  line += " ops=";
  if (ops.empty()) {
    line += '-';
  }
  for (size_t i = 0; i < ops.size(); ++i) {
    fmt::format_to(out, "{}{:02X}:{}:{}", i ? "," : "", ops[i].second, Pm4OpcodeName(ops[i].second),
                   ops[i].first);
  }
  if (sched_delta) {
    fmt::format_to(out, " sched={:.2f}:{:.2f}:{}", double(sched_delta->run_ns) / 1e6,
                   double(sched_delta->wait_ns) / 1e6, sched_delta->slices);
  } else {
    line += " sched=na";
  }
  return line;
}

}  // namespace rex::graphics
