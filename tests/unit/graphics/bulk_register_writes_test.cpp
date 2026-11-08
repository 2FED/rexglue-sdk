#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/register_file.h>
#include <rex/graphics/util/bulk_register_writes.h>
#include <rex/graphics/xenos.h>
#include <rex/perf/perf_split.h>

#include <algorithm>
#include <cstdint>
#include <map>
#include <string>
#include <vector>

// M11 l82 (cp_bulk_register_writes): model test of the bulk register range
// write path against the per-register path. Synthetic PM4 streams (type-0
// ranges and SET_CONSTANT packets) are executed through both paths; the
// register files, the extended registers and the recorded side-effect calls
// (with a hash of the register file each call observes) must be identical.

namespace rex::graphics::test {

namespace {

constexpr uint32_t kCount = uint32_t(RegisterFile::kRegisterCount);

uint32_t Be(uint32_t value) {
  return rex::byte_swap(value);
}

// Registers with a side effect, written independently of the header from the
// cases of CommandProcessor::WriteRegister (base) and
// D3D12CommandProcessor::WriteRegister (shader constants), plus the indices
// past the register file (stored as extended registers) and, with
// log_unknown (GPU debug logging enabled), the registers unknown to the
// register table (the per-register path logs them).
bool ReferenceSideEffect(uint32_t index, bool log_unknown) {
  if (index >= kCount) {
    return true;
  }
  // The base scratch write-back covers SCRATCH_REG0..SCRATCH_REG7 by index
  // (the register table names only some of them).
  if (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) {
    return true;
  }
  switch (index) {
    case XE_GPU_REG_COHER_STATUS_HOST:
    case XE_GPU_REG_DC_LUT_RW_INDEX:
    case XE_GPU_REG_DC_LUT_SEQ_COLOR:
    case XE_GPU_REG_DC_LUT_PWL_DATA:
    case XE_GPU_REG_DC_LUT_30_COLOR:
      return true;
    default:
      break;
  }
  if (index >= XE_GPU_REG_SHADER_CONSTANT_000_X && index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
    return true;
  }
  if (index >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
      index <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) {
    return true;
  }
  if (index >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 &&
      index <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31) {
    return true;
  }
  return log_unknown && RegisterFile::GetRegisterInfo(index) == nullptr;
}

// The tables the D3D12 command processor builds.
BulkRegisterWriteTable MakeD3D12Table(bool unknown_single) {
  return BulkRegisterWriteTable(
      {
          {XE_GPU_REG_SHADER_CONSTANT_000_X, XE_GPU_REG_SHADER_CONSTANT_511_W},
          {XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5},
          {XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031, XE_GPU_REG_SHADER_CONSTANT_LOOP_31},
      },
      unknown_single);
}

const BulkRegisterWriteTable& D3D12Table(bool log_unknown) {
  static const BulkRegisterWriteTable table = MakeD3D12Table(false);
  static const BulkRegisterWriteTable table_logged = MakeD3D12Table(true);
  return log_unknown ? table_logged : table;
}

struct SideEffectCall {
  uint32_t index = 0;
  uint32_t value = 0;
  uint32_t previous = 0;
  uint64_t file_hash = 0;
  bool operator==(const SideEffectCall&) const = default;
};

// Model command processor. PerRegisterWrite stands for the virtual
// WriteRegister: store, then (test hook) record the side effect with the
// register file it observes; some side effects mutate the register file like
// the real ones (COHER dirty bit, the gamma LUT index advance through a
// nested write).
struct ModelProcessor {
  std::vector<uint32_t> values = std::vector<uint32_t>(kCount, 0);
  std::map<uint32_t, uint32_t> extended;
  std::vector<SideEffectCall> calls;
  BulkRegisterWriteCounters counters;
  bool bulk = false;
  bool log_unknown = false;

  uint64_t Hash() const {
    uint64_t h = 1469598103934665603ull;
    for (uint32_t v : values) {
      h = (h ^ v) * 1099511628211ull;
    }
    return h;
  }

  void PerRegisterWrite(uint32_t index, uint32_t value) {
    if (index >= kCount) {
      calls.push_back({index, value, extended[index], 0});
      extended[index] = value;
      return;
    }
    const uint32_t previous = values[index];
    values[index] = value;
    if (!ReferenceSideEffect(index, log_unknown)) {
      return;
    }
    calls.push_back({index, value, previous, Hash()});
    if (index == XE_GPU_REG_COHER_STATUS_HOST) {
      values[index] |= UINT32_C(0x80000000);
    } else if (index == XE_GPU_REG_DC_LUT_SEQ_COLOR || index == XE_GPU_REG_DC_LUT_30_COLOR) {
      PerRegisterWrite(XE_GPU_REG_DC_LUT_RW_INDEX, (values[XE_GPU_REG_DC_LUT_RW_INDEX] + 1) & 0xFF);
    }
  }

  void WriteRange(uint32_t base, const uint32_t* source, uint32_t count) {
    if (bulk) {
      WriteRegisterRunsBulk(
          values.data(), D3D12Table(log_unknown), base, source, count,
          [this](uint32_t index, uint32_t value) { PerRegisterWrite(index, value); }, counters);
      return;
    }
    counters.regs_single += count;
    for (uint32_t i = 0; i < count; ++i) {
      PerRegisterWrite(base + i, Be(source[i]));
    }
  }

  // Executes type-0 and type-3 SET_CONSTANT / SET_CONSTANT2 packets the way
  // CommandProcessor does.
  void Execute(const std::vector<uint32_t>& stream) {
    size_t p = 0;
    while (p < stream.size()) {
      const uint32_t packet = Be(stream[p++]);
      const uint32_t type = packet >> 30;
      const uint32_t count = ((packet >> 16) & 0x3FFF) + 1;
      REQUIRE(p + count <= stream.size());
      if (type == 0) {
        const uint32_t base = packet & 0x7FFF;
        if ((packet >> 15) & 1) {
          for (uint32_t m = 0; m < count; ++m) {
            PerRegisterWrite(base, Be(stream[p + m]));
          }
        } else {
          WriteRange(base, stream.data() + p, count);
        }
        p += count;
        continue;
      }
      REQUIRE(type == 3);
      const uint32_t opcode = (packet >> 8) & 0x7F;
      const uint32_t offset_type = Be(stream[p]);
      const uint32_t* data = stream.data() + p + 1;
      if (opcode == xenos::PM4_SET_CONSTANT) {
        static const uint32_t kBases[] = {0x4000, 0x4800, 0x4900, 0x4908, 0x2000};
        const uint32_t kind = (offset_type >> 16) & 0xFF;
        REQUIRE(kind < 5);
        WriteRange(kBases[kind] + (offset_type & 0x7FF), data, count - 1);
      } else {
        REQUIRE(opcode == xenos::PM4_SET_CONSTANT2);
        WriteRange(offset_type & 0xFFFF, data, count - 1);
      }
      p += count;
    }
  }
};

struct Rng {
  uint32_t state;
  uint32_t Next() {
    state ^= state << 13;
    state ^= state >> 17;
    state ^= state << 5;
    return state;
  }
  uint32_t Below(uint32_t n) { return Next() % n; }
};

void AppendType0(std::vector<uint32_t>& s, Rng& rng, uint32_t base, uint32_t count,
                 bool one_reg = false) {
  uint32_t header = xenos::MakePacketType0(uint16_t(base), uint16_t(count));
  if (one_reg) {
    header |= UINT32_C(1) << 15;
  }
  s.push_back(Be(header));
  for (uint32_t i = 0; i < count; ++i) {
    s.push_back(Be(rng.Next()));
  }
}

void AppendSetConstant(std::vector<uint32_t>& s, Rng& rng, uint32_t kind, uint32_t index,
                       uint32_t count) {
  s.push_back(Be(xenos::MakePacketType3(xenos::PM4_SET_CONSTANT, uint16_t(count + 1))));
  s.push_back(Be((kind << 16) | index));
  for (uint32_t i = 0; i < count; ++i) {
    s.push_back(Be(rng.Next()));
  }
}

void AppendSetConstant2(std::vector<uint32_t>& s, Rng& rng, uint32_t index, uint32_t count) {
  s.push_back(Be(xenos::MakePacketType3(xenos::PM4_SET_CONSTANT2, uint16_t(count + 1))));
  s.push_back(Be(index));
  for (uint32_t i = 0; i < count; ++i) {
    s.push_back(Be(rng.Next()));
  }
}

// Runs the stream through both paths from the same initial register file and
// checks that they agree. Returns the bulk path's counters.
BulkRegisterWriteCounters CheckBothPaths(const std::vector<uint32_t>& stream, uint32_t seed,
                                         bool log_unknown = false) {
  ModelProcessor single;
  ModelProcessor bulk;
  bulk.bulk = true;
  single.log_unknown = log_unknown;
  bulk.log_unknown = log_unknown;
  Rng init{seed | 1};
  for (uint32_t i = 0; i < kCount; ++i) {
    single.values[i] = bulk.values[i] = init.Next();
  }
  single.Execute(stream);
  bulk.Execute(stream);
  CHECK(single.values == bulk.values);
  CHECK(single.extended == bulk.extended);
  REQUIRE(single.calls.size() == bulk.calls.size());
  for (size_t i = 0; i < single.calls.size(); ++i) {
    INFO("call " << i << " register " << single.calls[i].index);
    CHECK(single.calls[i] == bulk.calls[i]);
  }
  // Every dword of a range goes through exactly one of the two counters.
  CHECK(bulk.counters.regs_bulk + bulk.counters.regs_single == single.counters.regs_single);
  CHECK(single.counters.regs_bulk == 0);
  CHECK(single.counters.bulk_runs == 0);
  return bulk.counters;
}

// First register at or after from that starts a run of n registers without a
// side effect.
uint32_t FindPlainRun(uint32_t from, uint32_t n) {
  for (uint32_t start = from; start + n <= kCount; ++start) {
    bool plain = true;
    for (uint32_t i = 0; i < n && plain; ++i) {
      plain = !ReferenceSideEffect(start + i, false);
    }
    if (plain) {
      return start;
    }
  }
  return UINT32_MAX;
}

}  // namespace

TEST_CASE("Bulk register table covers every register with a side effect", "[graphics][bulk-regs]") {
  for (bool log_unknown : {false, true}) {
    INFO("log_unknown " << log_unknown);
    const BulkRegisterWriteTable& table = D3D12Table(log_unknown);
    uint32_t plain = 0;
    uint32_t plain_context = 0;
    for (uint32_t i = 0; i < kCount + 64; ++i) {
      if (ReferenceSideEffect(i, log_unknown)) {
        INFO("register " << i);
        CHECK(table.single(i));
      } else if (table.single(i)) {
        // The only conservative extras: the registers between the gamma LUT
        // ports (Canary treats the whole range as possibly special).
        CHECK(i > XE_GPU_REG_DC_LUT_RW_INDEX);
        CHECK(i < XE_GPU_REG_DC_LUT_30_COLOR);
      } else {
        ++plain;
        plain_context += (i >= 0x2000 && i < 0x2800) ? 1 : 0;
      }
    }
    CHECK(!table.single(XE_GPU_REG_PA_SC_WINDOW_OFFSET));
    CHECK(!table.single(XE_GPU_REG_RB_COLOR_INFO));
    CHECK(table.single(XE_GPU_REG_COHER_STATUS_HOST));
    CHECK(table.single(XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0));
    CHECK(table.single(kCount));
    if (log_unknown) {
      // Only the context registers named in the register table stay plain.
      CHECK(plain_context > 100);
      CHECK(plain_context < 0x800);
    } else {
      // Every context register is plain.
      CHECK(plain_context == 0x800);
      CHECK(plain > 0x2000);
    }
  }
}

TEST_CASE("Bulk register writes match the per-register path for SET_CONSTANT registers",
          "[graphics][bulk-regs]") {
  Rng rng{0x1234567u};
  std::vector<uint32_t> stream;
  for (int n = 0; n < 300; ++n) {
    const uint32_t index = rng.Below(0x800);
    const uint32_t count = 1 + rng.Below(std::min<uint32_t>(64, 0x800 - index));
    AppendSetConstant(stream, rng, 4, index, count);
  }
  // Debug log off: every context register is bulk, one run per packet.
  const BulkRegisterWriteCounters c = CheckBothPaths(stream, 77);
  CHECK(c.regs_single == 0);
  CHECK(c.bulk_runs == 300);
  // Debug log on: the unknown registers take the per-register path.
  const BulkRegisterWriteCounters logged = CheckBothPaths(stream, 77, true);
  CHECK(logged.regs_bulk > 0);
  CHECK(logged.regs_single > 0);
  CHECK(logged.bulk_runs <= logged.regs_bulk);
}

TEST_CASE("Bulk register writes match the per-register path across special registers",
          "[graphics][bulk-regs]") {
  Rng rng{0xBADC0DEu};
  std::vector<uint32_t> stream;
  const uint32_t scratch_umsk_and_addr[] = {XE_GPU_REG_SCRATCH_UMSK, XE_GPU_REG_SCRATCH_ADDR};
  for (uint32_t r : scratch_umsk_and_addr) {
    AppendType0(stream, rng, r, 1);
  }
  // Ranges straddling the scratch registers, COHER, the gamma LUT, the
  // shader-constant blocks and the end of the register file.
  AppendType0(stream, rng, XE_GPU_REG_SCRATCH_REG0 - 6, 20);
  AppendType0(stream, rng, XE_GPU_REG_COHER_STATUS_HOST - 9, 19);
  AppendType0(stream, rng, XE_GPU_REG_DC_LUT_RW_INDEX - 4, 40);
  AppendType0(stream, rng, XE_GPU_REG_SHADER_CONSTANT_000_X - 8, 24);
  AppendType0(stream, rng, XE_GPU_REG_SHADER_CONSTANT_511_W - 3, 16);
  AppendType0(stream, rng, XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 - 2, 0x50);
  AppendType0(stream, rng, XE_GPU_REG_SHADER_CONSTANT_LOOP_31 - 2, 12);
  AppendType0(stream, rng, kCount - 7, 16);
  AppendType0(stream, rng, 0x7FF0, 16);
  AppendType0(stream, rng, XE_GPU_REG_COHER_STATUS_HOST, 3, true);
  AppendSetConstant2(stream, rng, XE_GPU_REG_DC_LUT_RW_INDEX - 1, 8);
  // Pure constant blocks through SET_CONSTANT (in the command processor
  // these keep their existing bulk path; here they must stay single).
  AppendSetConstant(stream, rng, 0, 0x100, 64);
  AppendSetConstant(stream, rng, 1, 0, 0xC0);
  AppendSetConstant(stream, rng, 2, 0, 8);
  AppendSetConstant(stream, rng, 3, 0, 32);
  for (bool log_unknown : {false, true}) {
    INFO("log_unknown " << log_unknown);
    const BulkRegisterWriteCounters c = CheckBothPaths(stream, 99, log_unknown);
    CHECK(c.regs_bulk > 0);
    CHECK(c.regs_single > 0);
  }
}

TEST_CASE("Bulk register writes match the per-register path on random streams",
          "[graphics][bulk-regs]") {
  for (uint32_t seed = 1; seed <= 4; ++seed) {
    Rng rng{0x9E3779B9u * seed};
    std::vector<uint32_t> stream;
    for (int n = 0; n < 150; ++n) {
      switch (rng.Below(5)) {
        case 0: {
          const uint32_t base = rng.Below(kCount + 16);
          AppendType0(stream, rng, base, 1 + rng.Below(48));
        } break;
        case 1:
          AppendType0(stream, rng, rng.Below(0x1000), 1 + rng.Below(8), rng.Below(4) == 0);
          break;
        case 2: {
          const uint32_t index = rng.Below(0x800);
          AppendSetConstant(stream, rng, 4, index,
                            1 + rng.Below(std::min<uint32_t>(96, 0x800 - index)));
        } break;
        case 3:
          AppendSetConstant(stream, rng, rng.Below(4), rng.Below(0x40), 1 + rng.Below(16));
          break;
        default:
          AppendSetConstant2(stream, rng, rng.Below(kCount), 1 + rng.Below(32));
          break;
      }
    }
    INFO("seed " << seed);
    CheckBothPaths(stream, seed * 31, (seed & 1) != 0);
  }
}

TEST_CASE("Bulk register writes count runs and single registers", "[graphics][bulk-regs]") {
  Rng rng{0xC0FFEEu};
  const uint32_t start = FindPlainRun(0x2000, 32);
  REQUIRE(start != UINT32_MAX);
  std::vector<uint32_t> stream;
  AppendType0(stream, rng, start, 32);
  BulkRegisterWriteCounters c = CheckBothPaths(stream, 5);
  CHECK(c.regs_bulk == 32);
  CHECK(c.regs_single == 0);
  CHECK(c.bulk_runs == 1);

  // Plain, COHER, plain: two runs and one single register (the neighbours of
  // COHER are checked to be plain first).
  const uint32_t coher = XE_GPU_REG_COHER_STATUS_HOST;
  if (FindPlainRun(coher - 2, 2) == coher - 2 && FindPlainRun(coher + 1, 2) == coher + 1) {
    stream.clear();
    AppendType0(stream, rng, coher - 2, 5);
    c = CheckBothPaths(stream, 6);
    CHECK(c.regs_bulk == 4);
    CHECK(c.regs_single == 1);
    CHECK(c.bulk_runs == 2);
  }

  // A range past the register file is single throughout.
  stream.clear();
  AppendType0(stream, rng, kCount, 4);
  c = CheckBothPaths(stream, 7);
  CHECK(c.regs_bulk == 0);
  CHECK(c.regs_single == 4);
}

TEST_CASE("Perf split appends the bulk register fields", "[graphics][bulk-regs][perf]") {
  rex::perf::PerfSplitInputs previous;
  rex::perf::PerfSplitInputs current;
  previous.counters.regs_bulk = 100;
  current.counters.regs_bulk = 5100;
  current.counters.regs_single = 700;
  current.counters.bulk_runs = 260;
  current.counters.smp_memo_miss = 5;
  const rex::perf::PerfSplitWindow w = rex::perf::ComputePerfSplitWindow(previous, current, 1);
  CHECK(w.regs_bulk == 5000);
  CHECK(w.regs_single == 700);
  CHECK(w.bulk_runs == 260);

  const std::string line = rex::perf::FormatPerfSplitLine(w);
  const size_t smp = line.find(" smp_memo_miss=5 ");
  const size_t bulk = line.find(" regs_bulk=5000 ");
  const size_t single = line.find(" regs_single=700 ");
  const size_t runs = line.find(" bulk_runs=260 ");
  const size_t tid = line.find(" render_tid=");
  REQUIRE(smp != std::string::npos);
  REQUIRE(bulk != std::string::npos);
  REQUIRE(single != std::string::npos);
  REQUIRE(runs != std::string::npos);
  REQUIRE(tid != std::string::npos);
  CHECK(smp < bulk);
  CHECK(bulk < single);
  CHECK(single < runs);
  CHECK(runs < tid);
}

}  // namespace rex::graphics::test
