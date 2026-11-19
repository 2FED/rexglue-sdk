/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l117 per-draw CP levers
 */

#pragma once

// M11 l117: pure helpers of the per-draw command-processor levers (no
// globals, no OS calls); unit-tested in
// tests/unit/graphics/cp_l117_levers_test.cpp. Every lever is default off and
// has a verify mode that does the full work and compares it with what the
// lever would have reused (MCLA_CP_L117 v=1).
//
// L1 (d3d12_cb_reuse): constant buffers.
//  - Fetch constants: the fetch constant buffer (32 x 6 dwords) is read by
//    the translated shaders only through vertex fetches (the DXBC translator
//    allocates the fetch constant cbuffer in its vfetch path only). Today any
//    changed fetch dword (in practice texture fetch constants, about 5 dwords
//    per draw) marks the whole buffer out of date and the next draw uploads
//    768 bytes and sets the root CBV again. FetchCbTracker keeps the vertex
//    fetch slots (2 dwords each, 96 slots) changed since the last upload of
//    the current frame; a draw whose shaders read none of them keeps the bound
//    buffer: every dword the draw reads is the same in the bound buffer and
//    in the registers.
//  - System, float vertex, float pixel and bool / loop constants: when a
//    buffer is out of date its packed bytes are hashed (XXH3-64 with the
//    size); CbContentMemo keeps the last 4 uploads of each kind in the
//    current frame (hash, size, GPU address). A hit reuses the earlier upload
//    (no request, no copy; the root CBV is set only if the address differs
//    from the bound one).
//  - Invalidation: every entry is tagged with the frame of its upload and is
//    used only in the same frame (the constant buffer pool reclaims a frame's
//    pages only after that frame completed on the GPU, so an upload of the
//    current frame stays alive while the frame is recorded; submissions inside
//    a frame do not matter: root arguments are reset at every new command list
//    and set again from the binding's address). A switch of the lever, a pool
//    clear (ClearCaches) and the frame open invalidate everything. A root
//    signature change only clears the root bits (root arguments do not survive
//    SetGraphicsRootSignature); the buffer stays alive and is set again.
//
// L2 (d3d12_ib_view_cache): the index buffer view. Viewport, scissor, blend
//    factor, stencil reference, topology, pipeline, root signature and the
//    root CBVs / tables are already cached per command list in the command
//    processor; IASetIndexBuffer is the only binding call issued at every
//    indexed draw. The IA index buffer is command-list state that survives
//    SetPipelineState and SetGraphicsRootSignature (only root arguments are
//    lost on a root signature change); the cache is reset when a new deferred
//    command list starts (every submission) and whenever anything else would
//    set the index buffer (none today; the verify compares with the command
//    list's own record of the last view written).
//
// L3 (d3d12_tex_outdated_narrow): when any texture became outdated (a CPU
//    write or a resolve into a watched range), RequestTextures resets all 32
//    texture bindings, so every bound slot is decoded, looked up and given new
//    descriptors again. Narrow: only the valid bindings whose textures are
//    outdated (or miss a texture they need, to keep the retry on failures) are
//    reset; the others keep their texture, swizzle, signs and descriptors,
//    which are what the full path would compute again for them (same fetch
//    constant, same textures, same descriptor keys).

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <cstring>
#include <string>
#include <string_view>
#include <utility>

#include <fmt/format.h>

namespace rex::graphics {

// ---------------------------------------------------------------------------
// L1: constant buffers
// ---------------------------------------------------------------------------

// The constant buffer kinds of UpdateBindings (the bindless descriptor index
// buffers are not covered).
enum class CbL117Kind : uint32_t {
  kSystem = 0,
  kFloatVertex,
  kFloatPixel,
  kBoolLoop,
  kFetch,
  kCount
};
inline constexpr size_t kCbL117KindCount = size_t(CbL117Kind::kCount);
inline constexpr std::array<const char*, kCbL117KindCount> kCbL117KindNames = {"sys", "vf", "pf",
                                                                               "bl", "fe"};

// Why an out-of-date buffer was not (or would not have been) reused.
enum class CbL117Refuse : uint32_t {
  kNew = 0,  // no live entry with these bytes (memo kinds)
  kFrame,    // an entry with these bytes is from an earlier frame / the fetch
             // buffer was not uploaded yet in this frame
  kEmpty,    // float map without constants (a placeholder buffer; never reused)
  kUsed,     // fetch: a vertex fetch slot the shaders read changed since
  kCount
};
inline constexpr size_t kCbL117RefuseCount = size_t(CbL117Refuse::kCount);
inline constexpr std::array<const char*, kCbL117RefuseCount> kCbL117RefuseNames = {"new", "frame",
                                                                                   "empty", "used"};

struct CbMemoEntry {
  uint64_t hash = 0;
  uint64_t frame = 0;
  uint64_t address = 0;
  uint32_t size = 0;
  bool valid = false;
};

enum class CbMemoResult : uint32_t { kHit, kNew, kOldFrame };

// The last kWays uploads of one kind. Round-robin replacement; an entry of
// another frame never hits.
template <size_t kWays = 4>
class CbContentMemo {
 public:
  static constexpr size_t kWayCount = kWays;

  CbMemoResult Find(uint64_t hash, uint32_t size, uint64_t frame, size_t* way_out) const {
    bool old_frame = false;
    for (size_t i = 0; i < kWays; ++i) {
      const CbMemoEntry& e = entries_[i];
      if (!e.valid || e.hash != hash || e.size != size) {
        continue;
      }
      if (e.frame == frame) {
        if (way_out) {
          *way_out = i;
        }
        return CbMemoResult::kHit;
      }
      old_frame = true;
    }
    return old_frame ? CbMemoResult::kOldFrame : CbMemoResult::kNew;
  }
  const CbMemoEntry& entry(size_t way) const { return entries_[way]; }
  // Stores an upload; an entry with the same hash and size is replaced in
  // place (no duplicates), else the next way in round-robin order.
  size_t Store(uint64_t hash, uint32_t size, uint64_t frame, uint64_t address) {
    size_t way = kWays;
    for (size_t i = 0; i < kWays; ++i) {
      if (entries_[i].valid && entries_[i].hash == hash && entries_[i].size == size) {
        way = i;
        break;
      }
    }
    if (way == kWays) {
      way = next_;
      next_ = (next_ + 1) % kWays;
    }
    CbMemoEntry& e = entries_[way];
    e.hash = hash;
    e.size = size;
    e.frame = frame;
    e.address = address;
    e.valid = true;
    return way;
  }
  void Invalidate() {
    entries_ = {};
    next_ = 0;
  }

 private:
  std::array<CbMemoEntry, kWays> entries_{};
  size_t next_ = 0;
};

// The vertex fetch slots (0..95) a shader pair reads, as two 64-bit words.
struct VfetchMask {
  uint64_t lo = 0;  // slots 0..63
  uint64_t hi = 0;  // slots 64..95
  bool Intersects(const VfetchMask& o) const { return (lo & o.lo) || (hi & o.hi); }
  bool empty() const { return !lo && !hi; }
};

inline VfetchMask VfetchMaskFromBitmaps(const uint32_t* vertex_bitmap,
                                        const uint32_t* pixel_bitmap) {
  // vertex_fetch_bitmap[3] of Shader::ConstantRegisterMap (bit = slot).
  uint32_t w[3];
  for (uint32_t i = 0; i < 3; ++i) {
    w[i] = vertex_bitmap[i] | (pixel_bitmap ? pixel_bitmap[i] : 0);
  }
  VfetchMask m;
  m.lo = uint64_t(w[0]) | (uint64_t(w[1]) << 32);
  m.hi = uint64_t(w[2]);
  return m;
}

// Vertex fetch slots covering fetch dwords [first_dword, last_dword] (slot s
// is dwords 2s and 2s+1 of the 192-dword fetch block).
inline VfetchMask VfetchMaskFromDwords(uint32_t first_dword, uint32_t last_dword) {
  VfetchMask m;
  if (first_dword > last_dword) {
    std::swap(first_dword, last_dword);
  }
  if (first_dword >= 192) {
    return m;
  }
  last_dword = std::min(last_dword, uint32_t(191));
  const uint32_t first = first_dword >> 1;
  const uint32_t last = last_dword >> 1;
  for (uint32_t s = first; s <= last; ++s) {
    if (s < 64) {
      m.lo |= uint64_t(1) << s;
    } else {
      m.hi |= uint64_t(1) << (s - 64);
    }
  }
  return m;
}

// L1 fetch buffer: the vertex fetch slots changed since the last upload of
// the current frame.
class FetchCbTracker {
 public:
  void NoteChanged(uint32_t first_dword, uint32_t last_dword) {
    const VfetchMask m = VfetchMaskFromDwords(first_dword, last_dword);
    changed_.lo |= m.lo;
    changed_.hi |= m.hi;
  }
  // kHit = the bound (last uploaded) buffer holds every dword the shaders
  // read; else the refusal reason.
  CbMemoResult Decide(const VfetchMask& used, uint64_t frame, CbL117Refuse* refuse) const {
    if (!uploaded_ || frame_ != frame) {
      *refuse = CbL117Refuse::kFrame;
      return CbMemoResult::kNew;
    }
    if (used.Intersects(changed_)) {
      *refuse = CbL117Refuse::kUsed;
      return CbMemoResult::kNew;
    }
    return CbMemoResult::kHit;
  }
  void OnUpload(uint64_t frame) {
    changed_ = {};
    uploaded_ = true;
    frame_ = frame;
  }
  void Invalidate() {
    changed_ = {};
    uploaded_ = false;
    frame_ = 0;
  }
  const VfetchMask& changed() const { return changed_; }

 private:
  VfetchMask changed_;
  bool uploaded_ = false;
  uint64_t frame_ = 0;
};

// Verify helper: the dwords of the used vertex fetch slots are equal in the
// registers and in the copy of the buffer the lever would have kept bound.
inline bool UsedVfetchDwordsEqual(const uint32_t* regs_fetch_block, const uint32_t* shadow,
                                  const VfetchMask& used) {
  for (uint32_t s = 0; s < 96; ++s) {
    const bool bit = s < 64 ? ((used.lo >> s) & 1) != 0 : ((used.hi >> (s - 64)) & 1) != 0;
    if (!bit) {
      continue;
    }
    if (regs_fetch_block[2 * s] != shadow[2 * s] ||
        regs_fetch_block[2 * s + 1] != shadow[2 * s + 1]) {
      return false;
    }
  }
  return true;
}

// ---------------------------------------------------------------------------
// L2: the index buffer view
// ---------------------------------------------------------------------------

struct IbViewL117 {
  uint64_t location = 0;
  uint32_t size = 0;
  uint32_t format = 0;
  bool operator==(const IbViewL117& o) const {
    return location == o.location && size == o.size && format == o.format;
  }
};

enum class IbL117Refuse : uint32_t { kFirst = 0, kChanged, kCount };
inline constexpr size_t kIbL117RefuseCount = size_t(IbL117Refuse::kCount);
inline constexpr std::array<const char*, kIbL117RefuseCount> kIbL117RefuseNames = {"first",
                                                                                   "changed"};

class IbViewCache {
 public:
  // true = the view is the one last set on this command list.
  bool Matches(const IbViewL117& view, IbL117Refuse* refuse) const {
    if (!valid_) {
      *refuse = IbL117Refuse::kFirst;
      return false;
    }
    if (!(last_ == view)) {
      *refuse = IbL117Refuse::kChanged;
      return false;
    }
    return true;
  }
  void Set(const IbViewL117& view) {
    last_ = view;
    valid_ = true;
  }
  void Reset() { valid_ = false; }
  bool valid() const { return valid_; }

 private:
  IbViewL117 last_;
  bool valid_ = false;
};

// ---------------------------------------------------------------------------
// L3: narrow reset of texture bindings on an outdated texture
// ---------------------------------------------------------------------------

// One texture binding as the narrow rule sees it.
struct TexBindingL117 {
  bool valid = false;           // key.is_valid
  bool needs_unsigned = false;  // the binding needs the unsigned texture
  bool needs_signed = false;    // the binding needs the separate signed texture
  bool has_unsigned = false;    // texture != nullptr
  bool has_signed = false;      // texture_signed != nullptr
  bool unsigned_outdated = false;
  bool signed_outdated = false;
};

// The bindings the narrow rule resets: valid bindings with an outdated
// texture, or missing a texture they need (the full reset retries those).
inline uint32_t TexNarrowResetMask(const TexBindingL117* b, size_t count) {
  uint32_t mask = 0;
  for (size_t i = 0; i < count && i < 32; ++i) {
    const TexBindingL117& x = b[i];
    if (!x.valid) {
      continue;
    }
    const bool outdated =
        (x.has_unsigned && x.unsigned_outdated) || (x.has_signed && x.signed_outdated);
    const bool missing = (x.needs_unsigned && !x.has_unsigned) || (x.needs_signed && !x.has_signed);
    if (outdated || missing) {
      mask |= uint32_t(1) << i;
    }
  }
  return mask;
}
inline uint32_t TexValidMask(const TexBindingL117* b, size_t count) {
  uint32_t mask = 0;
  for (size_t i = 0; i < count && i < 32; ++i) {
    if (b[i].valid) {
      mask |= uint32_t(1) << i;
    }
  }
  return mask;
}

// Verify: what the narrow rule kept, compared with what the full path rebuilt.
struct TexBindingSnapshotL117 {
  uint64_t key_lo = 0;
  uint64_t key_hi = 0;
  uint32_t host_swizzle = 0;
  uint8_t swizzled_signs = 0;
  uint64_t texture = 0;
  uint64_t texture_signed = 0;
  uint64_t descriptor = 0;  // implementation descriptor identity
};

enum class TexL117Mismatch : uint32_t { kKey = 0, kSwizzle, kSigns, kTexture, kDescriptor, kCount };
inline constexpr size_t kTexL117MismatchCount = size_t(TexL117Mismatch::kCount);
inline constexpr std::array<const char*, kTexL117MismatchCount> kTexL117MismatchNames = {
    "key", "swizzle", "signs", "texture", "descriptor"};

inline std::array<bool, kTexL117MismatchCount> CompareTexBindingSnapshots(
    const TexBindingSnapshotL117& kept, const TexBindingSnapshotL117& rebuilt) {
  std::array<bool, kTexL117MismatchCount> m{};
  m[size_t(TexL117Mismatch::kKey)] = kept.key_lo != rebuilt.key_lo || kept.key_hi != rebuilt.key_hi;
  m[size_t(TexL117Mismatch::kSwizzle)] = kept.host_swizzle != rebuilt.host_swizzle;
  m[size_t(TexL117Mismatch::kSigns)] = kept.swizzled_signs != rebuilt.swizzled_signs;
  m[size_t(TexL117Mismatch::kTexture)] =
      kept.texture != rebuilt.texture || kept.texture_signed != rebuilt.texture_signed;
  m[size_t(TexL117Mismatch::kDescriptor)] = kept.descriptor != rebuilt.descriptor;
  return m;
}

// Texture-cache side counters (cumulative; CP thread).
struct TexL117Counters {
  uint64_t events = 0;          // RequestTextures calls that saw an outdated texture
  uint64_t slots_valid = 0;     // valid bindings at those events (the full reset resets these)
  uint64_t slots_outdated = 0;  // of them, the narrow rule's reset set
  uint64_t kept = 0;            // bindings the narrow rule kept (lever on)
  uint64_t verified = 0;        // kept bindings compared with the full path (verify)
  uint64_t dropped = 0;         // kept bindings whose fetch constant changed before a compare
  std::array<uint64_t, kTexL117MismatchCount> mismatch{};
};

// ---------------------------------------------------------------------------
// Counters and MCLA_CP_L117 v=1
// ---------------------------------------------------------------------------

struct CpL117Options {
  bool cb_reuse = false;
  bool cb_reuse_verify = false;
  bool ib_cache = false;
  bool ib_cache_verify = false;
  bool tex_narrow = false;
  bool tex_narrow_verify = false;
};

struct CpL117Counters {
  // L1, per kind.
  std::array<uint64_t, kCbL117KindCount> cb_uploads{};     // real uploads (always counted)
  std::array<uint64_t, kCbL117KindCount> cb_considered{};  // out-of-date buffers evaluated
  std::array<uint64_t, kCbL117KindCount> cb_reused{};      // reused (lever on)
  std::array<uint64_t, kCbL117KindCount> cb_would{};       // would reuse (lever or verify)
  std::array<uint64_t, kCbL117KindCount> cb_verified{};    // would-reuse compared (verify)
  std::array<uint64_t, kCbL117KindCount> cb_mismatch{};    // compared and different
  std::array<uint64_t, kCbL117RefuseCount> cb_refuse{};    // summed over kinds
  uint64_t cb_root_sets_saved = 0;  // reuses of the bound address (no root CBV set)
  // L2.
  uint64_t ib_considered = 0;
  uint64_t ib_skipped = 0;
  uint64_t ib_would = 0;
  uint64_t ib_verified = 0;
  uint64_t ib_mismatch = 0;  // the command list's last view differs from the cache
  std::array<uint64_t, kIbL117RefuseCount> ib_refuse{};
  // L3 (copied from the texture cache at the snapshot).
  TexL117Counters tex;
};

namespace l117_detail {
template <size_t N>
inline std::array<uint64_t, N> Delta(const std::array<uint64_t, N>& a,
                                     const std::array<uint64_t, N>& b) {
  std::array<uint64_t, N> d{};
  for (size_t i = 0; i < N; ++i) {
    d[i] = b[i] >= a[i] ? b[i] - a[i] : 0;
  }
  return d;
}
inline uint64_t Delta(uint64_t a, uint64_t b) {
  return b >= a ? b - a : 0;
}
template <size_t N>
inline std::string Named(const std::array<uint64_t, N>& v,
                         const std::array<const char*, N>& names) {
  std::string s;
  for (size_t i = 0; i < N; ++i) {
    if (i) {
      s += ',';
    }
    s += fmt::format("{}:{}", names[i], v[i]);
  }
  return s;
}
}  // namespace l117_detail

inline std::string FormatCpL117ConfigLine(const CpL117Options& o, uint64_t frame) {
  return fmt::format(
      "MCLA_CP_L117 v=1 kind=config cb_reuse={} cb_reuse_verify={} ib_cache={} "
      "ib_cache_verify={} tex_narrow={} tex_narrow_verify={} frame={}",
      int(o.cb_reuse), int(o.cb_reuse_verify), int(o.ib_cache), int(o.ib_cache_verify),
      int(o.tex_narrow), int(o.tex_narrow_verify), frame);
}

inline std::string FormatCpL117Line(std::string_view reason, uint64_t seq,
                                    const CpL117Counters& previous, const CpL117Counters& current,
                                    const CpL117Options& o) {
  using l117_detail::Delta;
  using l117_detail::Named;
  const CpL117Counters& a = previous;
  const CpL117Counters& b = current;
  return fmt::format(
      "MCLA_CP_L117 v=1 reason={} seq={} cb_reuse={} cb_reuse_verify={} ib_cache={} "
      "ib_cache_verify={} tex_narrow={} tex_narrow_verify={} cb_up={} cb_cons={} cb_reused={} "
      "cb_would={} cb_ver={} cb_mm={} cb_refuse={} cb_root_saved={} ib_cons={} ib_skipped={} "
      "ib_would={} ib_ver={} ib_mm={} ib_refuse={} tex_events={} tex_slots_valid={} "
      "tex_slots_outdated={} tex_kept={} tex_ver={} tex_dropped={} tex_mm={}",
      reason, seq, int(o.cb_reuse), int(o.cb_reuse_verify), int(o.ib_cache), int(o.ib_cache_verify),
      int(o.tex_narrow), int(o.tex_narrow_verify),
      Named(Delta(a.cb_uploads, b.cb_uploads), kCbL117KindNames),
      Named(Delta(a.cb_considered, b.cb_considered), kCbL117KindNames),
      Named(Delta(a.cb_reused, b.cb_reused), kCbL117KindNames),
      Named(Delta(a.cb_would, b.cb_would), kCbL117KindNames),
      Named(Delta(a.cb_verified, b.cb_verified), kCbL117KindNames),
      Named(Delta(a.cb_mismatch, b.cb_mismatch), kCbL117KindNames),
      Named(Delta(a.cb_refuse, b.cb_refuse), kCbL117RefuseNames),
      Delta(a.cb_root_sets_saved, b.cb_root_sets_saved), Delta(a.ib_considered, b.ib_considered),
      Delta(a.ib_skipped, b.ib_skipped), Delta(a.ib_would, b.ib_would),
      Delta(a.ib_verified, b.ib_verified), Delta(a.ib_mismatch, b.ib_mismatch),
      Named(Delta(a.ib_refuse, b.ib_refuse), kIbL117RefuseNames), Delta(a.tex.events, b.tex.events),
      Delta(a.tex.slots_valid, b.tex.slots_valid),
      Delta(a.tex.slots_outdated, b.tex.slots_outdated), Delta(a.tex.kept, b.tex.kept),
      Delta(a.tex.verified, b.tex.verified), Delta(a.tex.dropped, b.tex.dropped),
      Named(Delta(a.tex.mismatch, b.tex.mismatch), kTexL117MismatchNames));
}

}  // namespace rex::graphics
