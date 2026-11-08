#pragma once

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <initializer_list>
#include <utility>

#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/memory/utils.h>

namespace rex::graphics {

// M11 l82 (cp_bulk_register_writes): bulk path for PM4 register range writes
// (SET_CONSTANT type 4 "REGISTERS", type-0 range packets and any other range
// that is not wholly inside one shader-constant block, which already had a
// bulk path). Before l82 every such range fell back to one virtual
// WriteRegister call per dword.
//
// The approach follows Xenia Canary (BSD-3, xenia-canary/xenia-canary,
// src/xenia/gpu/d3d12/d3d12_command_processor.cc
// WriteRegisterRangeFromMem_WithKnownBound / WritePossiblySpecialRegistersFromMem
// and src/xenia/gpu/command_processor.cc HandleSpecialRegisterWrite, Copyright
// 2022 Ben Vanik, chrispy): split the range into runs, copy-and-swap the runs
// of registers whose write has no side effect straight into the register file,
// and send only the registers with a side effect through the per-register
// path. Unlike Canary the classification is a precomputed per-register table,
// and every register that is not provably side-effect free (the base command
// processor's special registers, the backend's constant ranges inside a mixed
// range, indices past the register file and, while GPU debug logging is
// enabled, the registers unknown to the register table, whose write the
// per-register path logs at debug level) takes the unchanged per-register
// path, so the side effects, their order and the register file each of them
// observes are identical to the per-register path. Most context registers
// (0x2000-0x27FF) are not in the register table (171 of 2048 are), so the
// caller keeps one table for each logging state. Pure building blocks,
// unit-tested in tests/unit/graphics/bulk_register_writes_test.cpp.

// Registers with a side effect in CommandProcessor::WriteRegister (scratch
// write-back, the COHER dirty bit and the gamma LUT ports).
constexpr bool IsBaseSpecialRegisterWrite(uint32_t index) {
  return (index >= XE_GPU_REG_SCRATCH_REG0 && index <= XE_GPU_REG_SCRATCH_REG7) ||
         index == XE_GPU_REG_COHER_STATUS_HOST ||
         (index >= XE_GPU_REG_DC_LUT_RW_INDEX && index <= XE_GPU_REG_DC_LUT_30_COLOR);
}

// Cumulative counters (CP thread, plain integers): dwords of range writes
// stored by the bulk copy, dwords of range writes that went through the
// per-register path (all of them when the bulk path is off), and the number
// of bulk copies.
struct BulkRegisterWriteCounters {
  uint64_t regs_bulk = 0;
  uint64_t regs_single = 0;
  uint64_t bulk_runs = 0;
};

class BulkRegisterWriteTable {
 public:
  static constexpr uint32_t kRegisterCount = uint32_t(RegisterFile::kRegisterCount);

  // single_ranges: inclusive [first, last] register ranges with a
  // backend-specific side effect (always written one by one). unknown_single:
  // registers unknown to the register table are written one by one (needed
  // while the per-register path's debug log for them is enabled).
  BulkRegisterWriteTable(std::initializer_list<std::pair<uint32_t, uint32_t>> single_ranges,
                         bool unknown_single) {
    for (uint32_t i = 0; i < kRegisterCount; ++i) {
      const bool unknown = RegisterFile::GetRegisterInfo(i) == nullptr;
      single_[i] = IsBaseSpecialRegisterWrite(i) || (unknown_single && unknown) ? 1 : 0;
    }
    for (const auto& range : single_ranges) {
      const uint32_t last = std::min(range.second, kRegisterCount - 1);
      for (uint32_t i = range.first; i <= last; ++i) {
        single_[i] = 1;
      }
    }
  }

  // True if a write to the register must take the per-register path.
  bool single(uint32_t index) const { return index >= kRegisterCount || single_[index] != 0; }

 private:
  std::array<uint8_t, kRegisterCount> single_{};
};

// Writes count big-endian dwords from source to registers start_index... in
// order: runs of side-effect-free registers are byte-swapped into values in
// one copy, every other register is passed to single_write(index, value)
// (the per-register WriteRegister path) at its position in the sequence.
template <typename SingleWrite>
void WriteRegisterRunsBulk(uint32_t* values, const BulkRegisterWriteTable& table,
                           uint32_t start_index, const uint32_t* source, uint32_t count,
                           SingleWrite&& single_write, BulkRegisterWriteCounters& counters) {
  constexpr uint32_t kRegisterCount = BulkRegisterWriteTable::kRegisterCount;
  uint32_t i = 0;
  while (i < count) {
    const uint32_t index = start_index + i;
    if (table.single(index)) {
      single_write(index, memory::load_and_swap<uint32_t>(source + i));
      ++counters.regs_single;
      ++i;
      continue;
    }
    // index < kRegisterCount here, so the run stays inside the register file.
    const uint32_t limit = std::min(count, kRegisterCount - start_index);
    uint32_t end = i + 1;
    while (end < limit && !table.single(start_index + end)) {
      ++end;
    }
    const uint32_t run = end - i;
    memory::copy_and_swap(values + index, source + i, run);
    counters.regs_bulk += run;
    ++counters.bulk_runs;
    i = end;
  }
}

}  // namespace rex::graphics
