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

#pragma once

// M11 l100: pure helpers of two command-processor levers and their verify
// modes. No globals, no OS calls; unit-tested in
// tests/unit/graphics/cp_l100_levers_test.cpp.
//
// A. cp_reg_write_skip_unchanged: a register write that leaves the stored
//    value unchanged skips the per-register path when the register's write
//    has no effect beyond the store (RegisterSkipTable), and the bulk
//    shader-constant branches mark a constant buffer out of date only for the
//    dwords whose value changed. The float (ALU) and bool/loop constant
//    buffers are copies of register values selected by the shaders' constant
//    maps (D3D12CommandProcessor::UpdateBindings); a map change, a frame start
//    and every changed write still mark them, so an unchanged write cannot be
//    the only reason a buffer has to be rebuilt. cp_reg_write_skip_verify
//    keeps the normal path and proves it at every upload
//    (ConstantSkipVerifier): an upload that the skip would have avoided must
//    have the same bytes as the previous upload of that buffer.
//
// B. cp_draw_const_only_verify (verify only; no fast path ships in l100):
//    DrawFastVerifier counts the draws a constants-only fast path could take
//    under strict invariants (DrawFastReject) and, for those, compares what
//    the full path produced with the previous draw (DrawFastMismatch).

#include <algorithm>
#include <array>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>

#include <fmt/format.h>

#include <rex/graphics/register_file.h>
#include <rex/graphics/util/bulk_register_writes.h>
#include <rex/perf/perf_split.h>

namespace rex::graphics {

// ---------------------------------------------------------------------------
// A. Register write skip
// ---------------------------------------------------------------------------

// Register ranges (checked against the XE_GPU_REG_* names with static_asserts
// in d3d12/command_processor.cpp).
inline constexpr uint32_t kRegSkipContextFirst = 0x2000;
inline constexpr uint32_t kRegSkipContextEnd = 0x4000;
inline constexpr uint32_t kRegSkipAluFirst = 0x4000;
inline constexpr uint32_t kRegSkipAluLast = 0x47FF;
inline constexpr uint32_t kRegSkipFetchFirst = 0x4800;
inline constexpr uint32_t kRegSkipFetchLast = 0x48BF;
inline constexpr uint32_t kRegSkipBoolLoopFirst = 0x4900;
inline constexpr uint32_t kRegSkipBoolLoopLast = 0x4927;

enum class RegSkipClass : uint8_t {
  // Always the per-register path: indices past the register file (extended
  // registers), the config / control registers below 0x2000 (scratch
  // write-back, the COHER dirty bit, the gamma LUT ports, CP registers that
  // the guest CPU also writes through MMIO), the fetch constants (their
  // unchanged writes are the M11-016 d3d12_fetch_identity_cache switch, which
  // also guards the texture and vertex-buffer residency bits), everything
  // above the shader constants, and, while GPU debug logging is enabled,
  // registers unknown to the register table (the per-register path logs
  // them).
  kNever = 0,
  // Context register 0x2000..0x3FFF: the per-register path stores it and
  // notes the draw identity census, nothing else.
  kPlain = 1,
  // Float constant 0x4000..0x47FF: store, census and the float constant
  // buffer of the stage whose constant map uses it marked out of date.
  kAluConstant = 2,
  // Bool / loop constant 0x4900..0x4927: store and the bool/loop constant
  // buffer marked out of date.
  kBoolLoopConstant = 3,
};

constexpr RegSkipClass ClassifyRegisterSkip(uint32_t index, bool known, bool unknown_logged) {
  if (index >= RegisterFile::kRegisterCount) {
    return RegSkipClass::kNever;
  }
  if (index >= kRegSkipAluFirst && index <= kRegSkipAluLast) {
    return RegSkipClass::kAluConstant;
  }
  if (index >= kRegSkipBoolLoopFirst && index <= kRegSkipBoolLoopLast) {
    return RegSkipClass::kBoolLoopConstant;
  }
  if (index < kRegSkipContextFirst || index >= kRegSkipContextEnd) {
    return RegSkipClass::kNever;
  }
  if (IsBaseSpecialRegisterWrite(index) || (!known && unknown_logged)) {
    return RegSkipClass::kNever;
  }
  return RegSkipClass::kPlain;
}

// One byte per register: whether an unchanged write may skip the
// per-register path. Built once per GPU debug-log state.
class RegisterSkipTable {
 public:
  static constexpr uint32_t kRegisterCount = uint32_t(RegisterFile::kRegisterCount);

  // is_known(index): the register table knows the register.
  template <typename IsKnown>
  RegisterSkipTable(bool unknown_logged, IsKnown&& is_known) {
    for (uint32_t i = 0; i < kRegisterCount; ++i) {
      classes_[i] = uint8_t(ClassifyRegisterSkip(i, is_known(i), unknown_logged));
    }
  }

  RegSkipClass get(uint32_t index) const {
    return index < kRegisterCount ? RegSkipClass(classes_[index]) : RegSkipClass::kNever;
  }
  bool skippable(uint32_t index) const { return get(index) != RegSkipClass::kNever; }
  // The table bytes (non-zero = skippable), for the base command processor.
  const uint8_t* data() const { return classes_.data(); }

 private:
  std::array<uint8_t, kRegisterCount> classes_{};
};

// The skip decision of one write: skippable class and unchanged value.
inline bool RegisterWriteSkippable(const uint8_t* table, const uint32_t* values, uint32_t index,
                                   uint32_t value) {
  return table && index < RegisterSkipTable::kRegisterCount && table[index] != 0 &&
         values[index] == value;
}

// Constant dwords of a bulk range: stores `count` big-endian dwords and
// reports the unchanged count and the first / last changed dword.
struct ConstantStoreResult {
  bool changed = false;
  uint32_t first_changed = 0;
  uint32_t last_changed = 0;
  uint32_t unchanged = 0;
};

inline ConstantStoreResult StoreConstantsCompare(uint32_t* destination, const uint32_t* source_be,
                                                 uint32_t count) {
  ConstantStoreResult result;
  for (uint32_t i = 0; i < count; ++i) {
    const uint32_t s = source_be[i];
    const uint32_t value = (s >> 24) | ((s >> 8) & 0xFF00u) | ((s << 8) & 0xFF0000u) | (s << 24);
    if (destination[i] == value) {
      ++result.unchanged;
      continue;
    }
    destination[i] = value;
    if (!result.changed) {
      result.changed = true;
      result.first_changed = i;
    }
    result.last_changed = i;
  }
  return result;
}

// The constant buffers the skip affects.
enum class CbKind : uint8_t { kFloatVertex, kFloatPixel, kBoolLoop, kCount };
inline constexpr size_t kCbKindCount = size_t(CbKind::kCount);
inline constexpr uint32_t CbKindBit(CbKind kind) {
  return uint32_t(1) << uint32_t(kind);
}

// l101: the size class of a cb_mismatch (an upload the skip would have
// avoided whose bytes differ from the previous upload of that buffer).
//   kNewSizeZero: the new upload is empty (the stage reads no float
//     constants: its map became empty without marking the buffer, which the
//     normal path does too, D3D12CommandProcessor::UpdateBindings; the upload
//     only happened because a write the skip would have skipped marked the
//     real buffer). With the skip the old buffer stays bound and the draw
//     reads none of it: not a stale draw. Only the float kinds can have it.
//   kSizeChangedNonzero: both non-empty, other size (a constant-map change
//     marks the shadow too, so this should not happen; a real error if seen).
//   kSameSizeDiffBytes: same size, other bytes: the skip would have drawn
//     with stale constants (the only class that is a real stale draw).
enum class CbMismatchClass : uint8_t {
  kNewSizeZero,
  kSizeChangedNonzero,
  kSameSizeDiffBytes,
  kCount
};
inline constexpr size_t kCbMismatchClassCount = size_t(CbMismatchClass::kCount);
inline constexpr std::array<const char*, kCbMismatchClassCount> kCbMismatchClassNames = {
    "new_size_zero", "size_changed_nonzero", "same_size_diff_bytes"};
inline constexpr std::array<const char*, 3> kCbKindShortNames = {"vf", "pf", "bl"};

constexpr CbMismatchClass ClassifyCbMismatch(size_t previous_size, size_t new_size) {
  if (new_size == 0) {
    return CbMismatchClass::kNewSizeZero;
  }
  return previous_size != new_size ? CbMismatchClass::kSizeChangedNonzero
                                   : CbMismatchClass::kSameSizeDiffBytes;
}

// cp_reg_write_skip_verify: a shadow of the "out of date" state the constant
// buffers would have with the skip on. Every reason the normal path marks a
// buffer out of date also marks the shadow, except the writes the skip would
// have skipped (and, in the bulk branches, the dwords that did not change).
// At an upload, a shadow that is still up to date means the skip would not
// have uploaded: the bytes must equal the previous upload of that buffer
// (kSaved), otherwise the skip would have drawn with stale constants
// (kMismatch).
class ConstantSkipVerifier {
 public:
  static constexpr size_t kMaxBytes = 256 * 4 * sizeof(float);
  enum class Upload : uint8_t { kNeeded, kSaved, kMismatch };

  void MarkStale(uint32_t kind_bits) {
    for (size_t i = 0; i < kCbKindCount; ++i) {
      if (kind_bits & (uint32_t(1) << i)) {
        stale_[i] = true;
      }
    }
  }
  void MarkAllStale() { MarkStale((uint32_t(1) << kCbKindCount) - 1); }
  bool stale(CbKind kind) const { return stale_[size_t(kind)]; }

  Upload OnUpload(CbKind kind, const void* data, size_t size) {
    return OnUploadClassified(kind, data, size).upload;
  }

  // l101: a kMismatch with its size class (CbMismatchClass).
  struct Classified {
    Upload upload = Upload::kNeeded;
    CbMismatchClass mismatch_class = CbMismatchClass::kCount;  // kCount unless kMismatch
  };
  Classified OnUploadClassified(CbKind kind, const void* data, size_t size) {
    const size_t k = size_t(kind);
    size = std::min(size, kMaxBytes);
    Classified result;
    if (!stale_[k] && have_[k]) {
      if (size == size_[k] && std::memcmp(bytes_[k].data(), data, size) == 0) {
        result.upload = Upload::kSaved;
      } else {
        result.upload = Upload::kMismatch;
        result.mismatch_class = ClassifyCbMismatch(size_[k], size);
      }
    }
    std::memcpy(bytes_[k].data(), data, size);
    size_[k] = size;
    have_[k] = true;
    stale_[k] = false;
    return result;
  }

 private:
  std::array<bool, kCbKindCount> stale_{true, true, true};
  std::array<bool, kCbKindCount> have_{};
  std::array<size_t, kCbKindCount> size_{};
  std::array<std::array<uint8_t, kMaxBytes>, kCbKindCount> bytes_{};
};

// ---------------------------------------------------------------------------
// B. Constants-only draw (verify only)
// ---------------------------------------------------------------------------

// Why a draw could not take a constants-only fast path (first reason in this
// order).
enum class DrawFastReject : uint8_t {
  kFirst,       // no previous identity draw
  kState,       // a draw-state register (0x2000..0x3FFF without the draw
                // packet registers) changed value since the previous draw
  kShader,      // other active vertex or pixel shader
  kFetch,       // a fetch constant was invalidated (texture / vertex binding)
  kCopy,        // a resolve (IssueCopy) ran since the previous draw
  kSubmission,  // a new submission (command list) began
  kInitiator,   // primitive type, index size, source select or major mode
  kMemexport,   // this or the previous draw uses memexport (read-back paths)
  kTextures,    // a texture became outdated or a used binding is out of sync
  kCount,
};
inline constexpr size_t kDrawFastRejectCount = size_t(DrawFastReject::kCount);
inline constexpr std::array<const char*, kDrawFastRejectCount> kDrawFastRejectNames = {
    "first",      "state",     "shader",    "fetch",   "copy",
    "submission", "initiator", "memexport", "textures"};

// For a qualifying draw: which result of the full path differed from the
// previous draw. pso / root / rt / vs / ps / prim must stay 0 for a fast path
// that reuses them; tex_desc counts draws whose bindings phase still wrote a
// texture or sampler descriptor (a fast path keeps that part).
enum class DrawFastMismatch : uint8_t {
  kPipeline,
  kRootSignature,
  kRenderTargets,
  kVertexTranslation,
  kPixelTranslation,
  kPrimitive,
  kTextureDescriptors,
  kCount,
};
inline constexpr size_t kDrawFastMismatchCount = size_t(DrawFastMismatch::kCount);
inline constexpr std::array<const char*, kDrawFastMismatchCount> kDrawFastMismatchNames = {
    "pso", "root", "rt", "vs", "ps", "prim", "tex_desc"};

struct DrawFastInputs {
  bool state_changed = true;
  bool fetch_changed = true;
  uint64_t copy_epoch = 0;
  uint64_t submission = 0;
  uint32_t initiator = 0;
  const void* vertex_shader = nullptr;
  const void* pixel_shader = nullptr;
  bool memexport = false;
  bool textures_out_of_sync = true;
};

struct DrawFastOutcome {
  uint64_t pipeline = 0;
  uint64_t root_signature = 0;
  uint64_t render_targets = 0;
  uint64_t vertex_translation = 0;
  uint64_t pixel_translation = 0;
  uint64_t primitive = 0;
  bool texture_descriptors = false;
};

// Cumulative counters (CP thread, plain integers).
struct CpL100Counters {
  // A
  uint64_t regs_skipped = 0;       // per-register writes skipped
  uint64_t const_dw_skipped = 0;   // constant dwords that did not mark a buffer
  uint64_t reg_would_skip = 0;     // verify: writes the skip would have skipped
  uint64_t reg_side_mismatch = 0;  // verify: such a write changed other state
  uint64_t cb_saved = 0;           // verify: uploads the skip avoids, same bytes
  uint64_t cb_mismatch = 0;        // verify: uploads the skip avoids, other bytes
  // l101: cb_mismatch split by buffer kind and size class (sums to it).
  std::array<std::array<uint64_t, kCbMismatchClassCount>, kCbKindCount> cb_mm{};
  // B
  uint64_t draws_eval = 0;
  uint64_t draws_qualify = 0;
  std::array<uint64_t, kDrawFastRejectCount> rejected{};
  std::array<uint64_t, kDrawFastMismatchCount> mismatch{};
};

inline void NoteConstantUpload(ConstantSkipVerifier::Upload upload, CpL100Counters& c) {
  if (upload == ConstantSkipVerifier::Upload::kSaved) {
    ++c.cb_saved;
  } else if (upload == ConstantSkipVerifier::Upload::kMismatch) {
    ++c.cb_mismatch;
  }
}

// l101: the same with the mismatch split by kind and class.
inline void NoteConstantUpload(CbKind kind, const ConstantSkipVerifier::Classified& upload,
                               CpL100Counters& c) {
  NoteConstantUpload(upload.upload, c);
  if (upload.upload == ConstantSkipVerifier::Upload::kMismatch &&
      upload.mismatch_class < CbMismatchClass::kCount && kind < CbKind::kCount) {
    ++c.cb_mm[size_t(kind)][size_t(upload.mismatch_class)];
  }
}

class DrawFastVerifier {
 public:
  // One identity draw: returns whether it qualifies; counts the rejection
  // reason or, for a qualifying draw, each result that differs from the
  // previous draw.
  bool Evaluate(const DrawFastInputs& in, const DrawFastOutcome& out, CpL100Counters& c) {
    ++c.draws_eval;
    const DrawFastReject reject = Reject(in);
    const bool qualify = reject == DrawFastReject::kCount;
    if (!qualify) {
      ++c.rejected[size_t(reject)];
    } else {
      ++c.draws_qualify;
      auto note = [&](bool differs, DrawFastMismatch kind) {
        if (differs) {
          ++c.mismatch[size_t(kind)];
        }
      };
      note(out.pipeline != previous_out_.pipeline, DrawFastMismatch::kPipeline);
      note(out.root_signature != previous_out_.root_signature, DrawFastMismatch::kRootSignature);
      note(out.render_targets != previous_out_.render_targets, DrawFastMismatch::kRenderTargets);
      note(out.vertex_translation != previous_out_.vertex_translation,
           DrawFastMismatch::kVertexTranslation);
      note(out.pixel_translation != previous_out_.pixel_translation,
           DrawFastMismatch::kPixelTranslation);
      note(out.primitive != previous_out_.primitive, DrawFastMismatch::kPrimitive);
      note(out.texture_descriptors, DrawFastMismatch::kTextureDescriptors);
    }
    have_previous_ = true;
    previous_in_ = in;
    previous_out_ = out;
    return qualify;
  }

  void Reset() { have_previous_ = false; }

 private:
  DrawFastReject Reject(const DrawFastInputs& in) const {
    if (!have_previous_) {
      return DrawFastReject::kFirst;
    }
    if (in.state_changed) {
      return DrawFastReject::kState;
    }
    if (in.vertex_shader != previous_in_.vertex_shader ||
        in.pixel_shader != previous_in_.pixel_shader) {
      return DrawFastReject::kShader;
    }
    if (in.fetch_changed) {
      return DrawFastReject::kFetch;
    }
    if (in.copy_epoch != previous_in_.copy_epoch) {
      return DrawFastReject::kCopy;
    }
    if (in.submission != previous_in_.submission) {
      return DrawFastReject::kSubmission;
    }
    if (in.initiator != previous_in_.initiator) {
      return DrawFastReject::kInitiator;
    }
    if (in.memexport || previous_in_.memexport) {
      return DrawFastReject::kMemexport;
    }
    if (in.textures_out_of_sync) {
      return DrawFastReject::kTextures;
    }
    return DrawFastReject::kCount;
  }

  bool have_previous_ = false;
  DrawFastInputs previous_in_;
  DrawFastOutcome previous_out_;
};

// Mixes 64-bit values into an outcome key.
constexpr uint64_t L100MixKey(uint64_t key, uint64_t value) {
  key ^= value + 0x9E3779B97F4A7C15ull + (key << 6) + (key >> 2);
  return key;
}

// ---------------------------------------------------------------------------
// MCLA_CP_L100 v=1
// ---------------------------------------------------------------------------

struct CpL100Options {
  bool reg_skip = false;
  bool reg_skip_verify = false;
  bool draw_fast_verify = false;
};

inline std::string FormatCpL100ConfigLine(const CpL100Options& o, uint64_t frame) {
  return fmt::format(
      "MCLA_CP_L100 v=1 kind=config reg_skip={} reg_skip_verify={} draw_fast_verify={} "
      "draw_fast=0 frame={}",
      int(o.reg_skip), int(o.reg_skip_verify), int(o.draw_fast_verify), frame);
}

// The per-window line next to MCLA_CP_PACKETS (same reason and seq): deltas
// of the cumulative counters; cb_uploads is the window's constant buffer
// upload count (MCLA_PERF_SPLIT cb_uploads).
inline std::string FormatCpL100Line(std::string_view reason, uint64_t seq,
                                    const CpL100Counters& previous, const CpL100Counters& current,
                                    uint64_t cb_uploads, const CpL100Options& o) {
  auto d = [](uint64_t c, uint64_t p) { return c >= p ? c - p : 0; };
  std::string line = fmt::format(
      "MCLA_CP_L100 v=1 reason={} seq={} reg_skip={} reg_skip_verify={} draw_fast_verify={} "
      "regs_skipped={} const_dw_skipped={} cb_uploads={} reg_would_skip={} reg_side_mismatch={} "
      "cb_saved={} cb_mismatch={} draws_eval={} draws_qualify={} rej=",
      rex::perf::SanitizePerfSplitReason(reason), seq, int(o.reg_skip), int(o.reg_skip_verify),
      int(o.draw_fast_verify), d(current.regs_skipped, previous.regs_skipped),
      d(current.const_dw_skipped, previous.const_dw_skipped), cb_uploads,
      d(current.reg_would_skip, previous.reg_would_skip),
      d(current.reg_side_mismatch, previous.reg_side_mismatch),
      d(current.cb_saved, previous.cb_saved), d(current.cb_mismatch, previous.cb_mismatch),
      d(current.draws_eval, previous.draws_eval), d(current.draws_qualify, previous.draws_qualify));
  auto out = std::back_inserter(line);
  for (size_t i = 0; i < kDrawFastRejectCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kDrawFastRejectNames[i],
                   d(current.rejected[i], previous.rejected[i]));
  }
  line += " mm=";
  for (size_t i = 0; i < kDrawFastMismatchCount; ++i) {
    fmt::format_to(out, "{}{}:{}", i ? "," : "", kDrawFastMismatchNames[i],
                   d(current.mismatch[i], previous.mismatch[i]));
  }
  // l101: cb_mismatch by class and kind (vf/pf float vertex/pixel, bl
  // bool/loop; only these three buffers are verified).
  for (size_t m = 0; m < kCbMismatchClassCount; ++m) {
    fmt::format_to(out, " cb_mm_{}=", kCbMismatchClassNames[m]);
    for (size_t k = 0; k < kCbKindCount; ++k) {
      fmt::format_to(out, "{}{}:{}", k ? "," : "", kCbKindShortNames[k],
                     d(current.cb_mm[k][m], previous.cb_mm[k][m]));
    }
  }
  return line;
}

}  // namespace rex::graphics
