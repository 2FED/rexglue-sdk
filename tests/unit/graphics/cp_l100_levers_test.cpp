/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l100 command-processor levers
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/bulk_register_writes.h>
#include <rex/graphics/util/cp_l100_levers.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <random>
#include <string>
#include <vector>

namespace {

using namespace rex::graphics;  // the XE_GPU_REG_* register names
using rex::graphics::BulkRegisterWriteTable;
using rex::graphics::CbKind;
using rex::graphics::CbKindBit;
using rex::graphics::ClassifyRegisterSkip;
using rex::graphics::ConstantSkipVerifier;
using rex::graphics::CpL100Counters;
using rex::graphics::CpL100Options;
using rex::graphics::DrawFastInputs;
using rex::graphics::DrawFastMismatch;
using rex::graphics::DrawFastOutcome;
using rex::graphics::DrawFastReject;
using rex::graphics::DrawFastVerifier;
using rex::graphics::FormatCpL100ConfigLine;
using rex::graphics::FormatCpL100Line;
using rex::graphics::IsBaseSpecialRegisterWrite;
using rex::graphics::RegisterFile;
using rex::graphics::RegisterSkipTable;
using rex::graphics::RegisterWriteSkippable;
using rex::graphics::RegSkipClass;
using rex::graphics::StoreConstantsCompare;

uint32_t Swap(uint32_t v) {
  return (v >> 24) | ((v >> 8) & 0xFF00u) | ((v << 8) & 0xFF0000u) | (v << 24);
}

bool Known(uint32_t i) {
  return RegisterFile::GetRegisterInfo(i) != nullptr;
}

}  // namespace

TEST_CASE("l100 skip classification", "[l100]") {
  // Never: control / config registers, side-effect registers, fetch
  // constants, past the constants, extended indices.
  for (uint32_t i = 0; i < 0x2000; ++i) {
    REQUIRE(ClassifyRegisterSkip(i, true, false) == RegSkipClass::kNever);
    REQUIRE(ClassifyRegisterSkip(i, false, false) == RegSkipClass::kNever);
  }
  for (uint32_t i = 0; i < RegisterFile::kRegisterCount + 16; ++i) {
    if (IsBaseSpecialRegisterWrite(i)) {
      REQUIRE(ClassifyRegisterSkip(i, true, false) == RegSkipClass::kNever);
      REQUIRE(ClassifyRegisterSkip(i, true, true) == RegSkipClass::kNever);
    }
  }
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_SCRATCH_REG0, true, false) == RegSkipClass::kNever);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_COHER_STATUS_HOST, true, false) == RegSkipClass::kNever);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_DC_LUT_SEQ_COLOR, true, false) == RegSkipClass::kNever);
  for (uint32_t i = XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0;
       i <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5; ++i) {
    REQUIRE(ClassifyRegisterSkip(i, true, false) == RegSkipClass::kNever);
  }
  for (uint32_t i = XE_GPU_REG_SHADER_CONSTANT_LOOP_31 + 1; i < RegisterFile::kRegisterCount; ++i) {
    REQUIRE(ClassifyRegisterSkip(i, true, false) == RegSkipClass::kNever);
  }
  REQUIRE(ClassifyRegisterSkip(uint32_t(RegisterFile::kRegisterCount), true, false) ==
          RegSkipClass::kNever);
  REQUIRE(ClassifyRegisterSkip(0xFFFFFFFFu, true, false) == RegSkipClass::kNever);
  // Constants.
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_SHADER_CONSTANT_000_X, true, false) ==
          RegSkipClass::kAluConstant);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_SHADER_CONSTANT_511_W, false, true) ==
          RegSkipClass::kAluConstant);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031, true, false) ==
          RegSkipClass::kBoolLoopConstant);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_SHADER_CONSTANT_LOOP_31, false, true) ==
          RegSkipClass::kBoolLoopConstant);
  // Context registers: plain, unless unknown while the debug log is on.
  REQUIRE(ClassifyRegisterSkip(0x2000, true, true) == RegSkipClass::kPlain);
  REQUIRE(ClassifyRegisterSkip(0x2000, false, false) == RegSkipClass::kPlain);
  REQUIRE(ClassifyRegisterSkip(0x2000, false, true) == RegSkipClass::kNever);
  REQUIRE(ClassifyRegisterSkip(0x3FFF, true, false) == RegSkipClass::kPlain);
  REQUIRE(ClassifyRegisterSkip(XE_GPU_REG_VGT_DRAW_INITIATOR, true, false) == RegSkipClass::kPlain);
}

TEST_CASE("l100 skip table agrees with the l82 side-effect table", "[l100]") {
  for (bool logged : {false, true}) {
    const RegisterSkipTable table(logged, Known);
    // The l82 table with the D3D12 constant ranges as backend single ranges.
    const BulkRegisterWriteTable bulk(
        {
            {XE_GPU_REG_SHADER_CONSTANT_000_X, XE_GPU_REG_SHADER_CONSTANT_511_W},
            {XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5},
            {XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031, XE_GPU_REG_SHADER_CONSTANT_LOOP_31},
        },
        logged);
    uint32_t plain = 0, alu = 0, bool_loop = 0;
    for (uint32_t i = 0; i < RegisterSkipTable::kRegisterCount; ++i) {
      const RegSkipClass k = table.get(i);
      REQUIRE(table.skippable(i) == (k != RegSkipClass::kNever));
      REQUIRE((table.data()[i] != 0) == table.skippable(i));
      if (k == RegSkipClass::kPlain) {
        // A plain skippable register has no side effect in the l82 sense.
        REQUIRE_FALSE(bulk.single(i));
        ++plain;
      } else if (k == RegSkipClass::kAluConstant) {
        ++alu;
      } else if (k == RegSkipClass::kBoolLoopConstant) {
        ++bool_loop;
      }
      if (bulk.single(i) && k != RegSkipClass::kAluConstant &&
          k != RegSkipClass::kBoolLoopConstant) {
        REQUIRE(k == RegSkipClass::kNever);
      }
    }
    REQUIRE(alu == 0x800);
    REQUIRE(bool_loop == 0x28);
    if (logged) {
      REQUIRE(plain < 0x2000);
    } else {
      REQUIRE(plain == 0x2000);
    }
    REQUIRE_FALSE(table.skippable(uint32_t(RegisterFile::kRegisterCount)));
  }
}

TEST_CASE("l100 skip predicate", "[l100]") {
  const RegisterSkipTable table(false, Known);
  std::vector<uint32_t> values(RegisterFile::kRegisterCount, 0);
  values[0x2100] = 7;
  values[XE_GPU_REG_SCRATCH_REG0] = 7;
  REQUIRE(RegisterWriteSkippable(table.data(), values.data(), 0x2100, 7));
  REQUIRE_FALSE(RegisterWriteSkippable(table.data(), values.data(), 0x2100, 8));
  REQUIRE_FALSE(RegisterWriteSkippable(nullptr, values.data(), 0x2100, 7));
  REQUIRE_FALSE(RegisterWriteSkippable(table.data(), values.data(), XE_GPU_REG_SCRATCH_REG0, 7));
  REQUIRE_FALSE(RegisterWriteSkippable(table.data(), values.data(),
                                       uint32_t(RegisterFile::kRegisterCount), 0));
  REQUIRE(RegisterWriteSkippable(table.data(), values.data(), XE_GPU_REG_SHADER_CONSTANT_000_X, 0));
  REQUIRE_FALSE(RegisterWriteSkippable(table.data(), values.data(),
                                       XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, 0));
}

TEST_CASE("l100 constant store compare", "[l100]") {
  std::mt19937 rng(100);
  for (int round = 0; round < 500; ++round) {
    const uint32_t count = 1 + rng() % 64;
    std::vector<uint32_t> dest(count), reference(count), source(count);
    for (uint32_t i = 0; i < count; ++i) {
      dest[i] = rng() % 4;
      reference[i] = dest[i];
      source[i] = Swap(rng() % 4);
    }
    const auto result = StoreConstantsCompare(dest.data(), source.data(), count);
    uint32_t unchanged = 0;
    int first = -1, last = -1;
    for (uint32_t i = 0; i < count; ++i) {
      const uint32_t v = Swap(source[i]);
      if (reference[i] == v) {
        ++unchanged;
      } else {
        if (first < 0) {
          first = int(i);
        }
        last = int(i);
      }
      REQUIRE(dest[i] == v);
    }
    REQUIRE(result.unchanged == unchanged);
    REQUIRE(result.changed == (first >= 0));
    if (first >= 0) {
      REQUIRE(result.first_changed == uint32_t(first));
      REQUIRE(result.last_changed == uint32_t(last));
    }
  }
}

TEST_CASE("l100 constant verifier states", "[l100]") {
  ConstantSkipVerifier v;
  const uint8_t a[16] = {1, 2, 3, 4};
  const uint8_t b[16] = {1, 2, 3, 5};
  using U = ConstantSkipVerifier::Upload;
  REQUIRE(v.stale(CbKind::kFloatVertex));
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, a, 16) == U::kNeeded);
  REQUIRE_FALSE(v.stale(CbKind::kFloatVertex));
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, a, 16) == U::kSaved);
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, b, 16) == U::kMismatch);
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, b, 12) == U::kMismatch);
  v.MarkStale(CbKindBit(CbKind::kFloatVertex));
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, a, 16) == U::kNeeded);
  // Kinds are independent.
  REQUIRE(v.OnUpload(CbKind::kBoolLoop, a, 16) == U::kNeeded);
  v.MarkStale(CbKindBit(CbKind::kFloatPixel));
  REQUIRE(v.OnUpload(CbKind::kBoolLoop, a, 16) == U::kSaved);
  REQUIRE(v.OnUpload(CbKind::kFloatVertex, a, 16) == U::kSaved);
  v.MarkAllStale();
  REQUIRE(v.stale(CbKind::kFloatVertex));
  REQUIRE(v.stale(CbKind::kFloatPixel));
  REQUIRE(v.stale(CbKind::kBoolLoop));
  // Zero-size uploads (no constants used) compare equal.
  REQUIRE(v.OnUpload(CbKind::kFloatPixel, a, 0) == U::kNeeded);
  REQUIRE(v.OnUpload(CbKind::kFloatPixel, b, 0) == U::kSaved);
  CpL100Counters c;
  rex::graphics::NoteConstantUpload(U::kSaved, c);
  rex::graphics::NoteConstantUpload(U::kMismatch, c);
  rex::graphics::NoteConstantUpload(U::kNeeded, c);
  REQUIRE(c.cb_saved == 1);
  REQUIRE(c.cb_mismatch == 1);
}

namespace {

// Model of one float constant buffer: 64 constants of one dword, a 64-bit
// constant map, the per-register write path and the draw-time upload, in the
// normal, the skip and the verify modes.
struct CbModel {
  enum class Mode { kNormal, kSkip, kVerify };
  Mode mode;
  std::array<uint32_t, 64> regs{};
  uint64_t map = 0;
  bool up_to_date = false;
  std::vector<uint32_t> bound;
  uint64_t uploads = 0;
  ConstantSkipVerifier verifier;
  CpL100Counters counters;

  explicit CbModel(Mode m) : mode(m) {}

  // A guest write. `hidden` models a store that bypasses the write path
  // (no marking at all), which the skip cannot see.
  void Write(uint32_t index, uint32_t value, bool hidden = false) {
    if (hidden) {
      regs[index] = value;
      return;
    }
    const bool would_skip = regs[index] == value;
    if (mode == Mode::kSkip && would_skip) {
      return;
    }
    regs[index] = value;
    if (map & (uint64_t(1) << index)) {
      up_to_date = false;
      if (mode == Mode::kVerify && !would_skip) {
        verifier.MarkStale(CbKindBit(CbKind::kFloatVertex));
      }
    }
  }
  void SetMap(uint64_t new_map) {
    if (new_map != map) {
      map = new_map;
      up_to_date = false;
      verifier.MarkStale(CbKindBit(CbKind::kFloatVertex));
    }
  }
  void FrameStart() {
    up_to_date = false;
    verifier.MarkAllStale();
  }
  const std::vector<uint32_t>& Draw() {
    if (!up_to_date) {
      bound.clear();
      for (uint32_t i = 0; i < 64; ++i) {
        if (map & (uint64_t(1) << i)) {
          bound.push_back(regs[i]);
        }
      }
      ++uploads;
      if (mode == Mode::kVerify) {
        rex::graphics::NoteConstantUpload(
            verifier.OnUpload(CbKind::kFloatVertex, bound.data(), bound.size() * 4), counters);
      }
      up_to_date = true;
    }
    return bound;
  }
};

}  // namespace

TEST_CASE("l100 constant skip model: same constants at every draw, verify proves it", "[l100]") {
  for (uint32_t seed = 1; seed <= 40; ++seed) {
    std::mt19937 rng(seed);
    CbModel normal(CbModel::Mode::kNormal), skip(CbModel::Mode::kSkip),
        verify(CbModel::Mode::kVerify);
    for (int step = 0; step < 4000; ++step) {
      const uint32_t r = rng() % 100;
      if (r < 70) {
        const uint32_t index = rng() % 64;
        // Mostly the same value (the 66 % unchanged of the Deck census).
        const uint32_t value = rng() % 3 == 0 ? rng() % 5 : normal.regs[index];
        normal.Write(index, value);
        skip.Write(index, value);
        verify.Write(index, value);
      } else if (r < 75) {
        const uint64_t map = (uint64_t(rng()) << 32) | rng();
        normal.SetMap(map);
        skip.SetMap(map);
        verify.SetMap(map);
      } else if (r < 76) {
        normal.FrameStart();
        skip.FrameStart();
        verify.FrameStart();
      } else {
        const auto& n = normal.Draw();
        const auto& s = skip.Draw();
        const auto& v = verify.Draw();
        REQUIRE(n == s);
        REQUIRE(n == v);
      }
    }
    REQUIRE(verify.counters.cb_mismatch == 0);
    REQUIRE(verify.uploads == normal.uploads);
    REQUIRE(skip.uploads <= normal.uploads);
    // Every upload the skip avoided is a saved upload of the verify.
    REQUIRE(verify.counters.cb_saved == normal.uploads - skip.uploads);
  }
}

TEST_CASE("l100 constant skip model: a hidden store is caught by the verify", "[l100]") {
  CbModel skip(CbModel::Mode::kSkip), verify(CbModel::Mode::kVerify);
  for (CbModel* m : {&skip, &verify}) {
    m->SetMap(1);
    m->Write(0, 5);
    m->Draw();
    // A store that bypasses the write path, then a write of the same value:
    // the normal path marks the buffer, the skip does not.
    m->Write(0, 9, true);
    m->Write(0, 9);
  }
  REQUIRE(skip.Draw() == std::vector<uint32_t>{5});
  REQUIRE(verify.Draw() == std::vector<uint32_t>{9});
  REQUIRE(verify.counters.cb_mismatch == 1);
}

namespace {

DrawFastInputs QualifyingInputs() {
  DrawFastInputs in;
  in.state_changed = false;
  in.fetch_changed = false;
  in.copy_epoch = 3;
  in.submission = 10;
  in.initiator = 4;
  in.vertex_shader = reinterpret_cast<const void*>(uintptr_t(0x100));
  in.pixel_shader = reinterpret_cast<const void*>(uintptr_t(0x200));
  in.memexport = false;
  in.textures_out_of_sync = false;
  return in;
}

DrawFastOutcome BaseOutcome() {
  DrawFastOutcome out;
  out.pipeline = 1;
  out.root_signature = 2;
  out.render_targets = 3;
  out.vertex_translation = 4;
  out.pixel_translation = 5;
  out.primitive = 6;
  out.texture_descriptors = false;
  return out;
}

}  // namespace

TEST_CASE("l100 draw fast verifier: rejection reasons in order", "[l100]") {
  CpL100Counters c;
  DrawFastVerifier v;
  const DrawFastInputs q = QualifyingInputs();
  const DrawFastOutcome o = BaseOutcome();
  REQUIRE_FALSE(v.Evaluate(q, o, c));
  REQUIRE(c.rejected[size_t(DrawFastReject::kFirst)] == 1);
  REQUIRE(v.Evaluate(q, o, c));
  REQUIRE(c.draws_qualify == 1);

  auto expect = [&](DrawFastInputs in, DrawFastReject reason) {
    const uint64_t before = c.rejected[size_t(reason)];
    REQUIRE_FALSE(v.Evaluate(in, o, c));
    REQUIRE(c.rejected[size_t(reason)] == before + 1);
    // Back to the reference.
    v.Evaluate(q, o, c);
  };
  DrawFastInputs in = q;
  in.state_changed = true;
  in.fetch_changed = true;
  in.copy_epoch = 4;
  expect(in, DrawFastReject::kState);  // the first reason wins
  in = q;
  in.pixel_shader = nullptr;
  in.fetch_changed = true;
  expect(in, DrawFastReject::kShader);
  in = q;
  in.fetch_changed = true;
  in.copy_epoch = 9;
  expect(in, DrawFastReject::kFetch);
  in = q;
  in.copy_epoch = 9;
  expect(in, DrawFastReject::kCopy);
  in = q;
  in.submission = 11;
  expect(in, DrawFastReject::kSubmission);
  in = q;
  in.initiator = 5;
  expect(in, DrawFastReject::kInitiator);
  in = q;
  in.memexport = true;
  expect(in, DrawFastReject::kMemexport);
  in = q;
  in.textures_out_of_sync = true;
  expect(in, DrawFastReject::kTextures);
  // The draw after a changed reference compares against the changed draw:
  // a copy-epoch change is rejected once, the next draw qualifies again.
  in = q;
  in.copy_epoch = 20;
  REQUIRE_FALSE(v.Evaluate(in, o, c));
  REQUIRE(v.Evaluate(in, o, c));
  // A memexport draw also rejects the draw after it.
  DrawFastInputs mem = in;
  mem.memexport = true;
  REQUIRE_FALSE(v.Evaluate(mem, o, c));
  const uint64_t before = c.rejected[size_t(DrawFastReject::kMemexport)];
  REQUIRE_FALSE(v.Evaluate(in, o, c));
  REQUIRE(c.rejected[size_t(DrawFastReject::kMemexport)] == before + 1);
  REQUIRE(v.Evaluate(in, o, c));
  v.Reset();
  const uint64_t first = c.rejected[size_t(DrawFastReject::kFirst)];
  REQUIRE_FALSE(v.Evaluate(in, o, c));
  REQUIRE(c.rejected[size_t(DrawFastReject::kFirst)] == first + 1);
  // Totals.
  uint64_t rejected = 0;
  for (uint64_t r : c.rejected) {
    rejected += r;
  }
  REQUIRE(rejected + c.draws_qualify == c.draws_eval);
  for (uint64_t m : c.mismatch) {
    REQUIRE(m == 0);
  }
}

TEST_CASE("l100 draw fast verifier: mismatches by kind", "[l100]") {
  CpL100Counters c;
  DrawFastVerifier v;
  const DrawFastInputs q = QualifyingInputs();
  const DrawFastOutcome o = BaseOutcome();
  v.Evaluate(q, o, c);
  auto expect = [&](DrawFastOutcome out, DrawFastMismatch kind) {
    const uint64_t before = c.mismatch[size_t(kind)];
    REQUIRE(v.Evaluate(q, out, c));
    REQUIRE(c.mismatch[size_t(kind)] == before + 1);
    v.Evaluate(q, o, c);
  };
  DrawFastOutcome out = o;
  out.pipeline = 99;
  expect(out, DrawFastMismatch::kPipeline);
  out = o;
  out.root_signature = 99;
  expect(out, DrawFastMismatch::kRootSignature);
  out = o;
  out.render_targets = 99;
  expect(out, DrawFastMismatch::kRenderTargets);
  out = o;
  out.vertex_translation = 99;
  expect(out, DrawFastMismatch::kVertexTranslation);
  out = o;
  out.pixel_translation = 99;
  expect(out, DrawFastMismatch::kPixelTranslation);
  out = o;
  out.primitive = 99;
  expect(out, DrawFastMismatch::kPrimitive);
  // Descriptor writes count on their own, not as a change from the previous.
  out = o;
  out.texture_descriptors = true;
  const uint64_t before = c.mismatch[size_t(DrawFastMismatch::kTextureDescriptors)];
  REQUIRE(v.Evaluate(q, out, c));
  REQUIRE(v.Evaluate(q, out, c));
  REQUIRE(c.mismatch[size_t(DrawFastMismatch::kTextureDescriptors)] == before + 2);
  // A rejected draw never counts a mismatch.
  DrawFastInputs in = q;
  in.state_changed = true;
  DrawFastOutcome other = o;
  other.pipeline = 1234;
  const uint64_t pso = c.mismatch[size_t(DrawFastMismatch::kPipeline)];
  REQUIRE_FALSE(v.Evaluate(in, other, c));
  REQUIRE(c.mismatch[size_t(DrawFastMismatch::kPipeline)] == pso);
}

TEST_CASE("l100 MCLA_CP_L100 lines", "[l100]") {
  CpL100Options o;
  o.reg_skip = true;
  REQUIRE(FormatCpL100ConfigLine(o, 42) ==
          "MCLA_CP_L100 v=1 kind=config reg_skip=1 reg_skip_verify=0 draw_fast_verify=0 "
          "draw_fast=0 frame=42");
  CpL100Counters p, c;
  c.regs_skipped = 10;
  c.const_dw_skipped = 7;
  c.reg_would_skip = 3;
  c.reg_side_mismatch = 0;
  c.cb_saved = 5;
  c.cb_mismatch = 1;
  c.draws_eval = 20;
  c.draws_qualify = 8;
  for (size_t i = 0; i < c.rejected.size(); ++i) {
    c.rejected[i] = i;
  }
  for (size_t i = 0; i < c.mismatch.size(); ++i) {
    c.mismatch[i] = 10 + i;
  }
  p.regs_skipped = 4;
  p.mismatch[0] = 3;
  o.draw_fast_verify = true;
  const std::string line = FormatCpL100Line("minute 3", 7, p, c, 99, o);
  REQUIRE(line ==
          "MCLA_CP_L100 v=1 reason=minute_3 seq=7 reg_skip=1 reg_skip_verify=0 "
          "draw_fast_verify=1 regs_skipped=6 const_dw_skipped=7 cb_uploads=99 reg_would_skip=3 "
          "reg_side_mismatch=0 cb_saved=5 cb_mismatch=1 draws_eval=20 draws_qualify=8 "
          "rej=first:0,state:1,shader:2,fetch:3,copy:4,submission:5,initiator:6,memexport:7,"
          "textures:8 mm=pso:7,root:11,rt:12,vs:13,ps:14,prim:15,tex_desc:16"
          // l101: the cb_mismatch split (all 0 here).
          " cb_mm_new_size_zero=vf:0,pf:0,bl:0 cb_mm_size_changed_nonzero=vf:0,pf:0,bl:0"
          " cb_mm_same_size_diff_bytes=vf:0,pf:0,bl:0");
  // Counters that went backwards (a reset) give 0, not a wrap.
  const std::string back = FormatCpL100Line("f10", 8, c, p, 0, o);
  REQUIRE(back.find("regs_skipped=0 ") != std::string::npos);
}
