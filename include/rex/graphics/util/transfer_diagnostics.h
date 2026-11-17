/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l109 ownership-transfer diagnostics
 */

#pragma once

// M11 l109: pure helpers of three ownership-transfer diagnostics. No globals,
// no OS or D3D12 calls; unit-tested in
// tests/unit/graphics/transfer_diagnostics_test.cpp.
//
// 1. MCLA_XFER_REFUSE v=1 (while d3d12_transfer_elide_full_overwrite or its
//    verify is on): every rectangle-list draw the full-overwrite proof
//    evaluated, as a signature (reason, detail, MSAA, scale, the planes the
//    draw writes at all, for coverage the four edge buckets and the l108
//    criterion, for the vertex shader its hash) with a count and a first
//    example.
// 2. MCLA_XFER_TRIG v=1 (d3d12_transfer_trigger_profile): every transfer by
//    (transfer signature of MCLA_XFER, class of the triggering draw), with the
//    first later event on the transferred plane of the destination
//    (XferNext: tested / read, written, transferred out, resolved, cleared,
//    proven overwritten, the source written, another transfer, an EDRAM
//    restore).
// 3. MCLA_XFER_LAZY v=1 (d3d12_stencil_transfer_lazy_verify): the stencil
//    plane of the same tracking seen as a deferred ("lazy") stencil
//    transfer: how many stencil transfers a lazy scheme could have deferred
//    (the triggering draw does not use stencil), and how each would have
//    ended: never needed (cleared or proven overwritten first) or flushed
//    (and why). Counting only: every transfer is performed as before.
//
// Tracking granularity: one pending entry per destination render target and
// plane with the bounding rectangle of its transferred rectangles (guest
// pixels of the destination); a draw counts for an entry only when its
// scissor intersects that rectangle; resolves of a kind count for every
// pending entry of that kind (conservative: more flushes, fewer "never").

#include <algorithm>
#include <array>
#include <bit>
#include <cstddef>
#include <cstdint>
#include <map>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <rex/graphics/util/transfer_census.h>
#include <rex/graphics/util/transfer_elision.h>

namespace rex::graphics {

// ---------------------------------------------------------------------------
// 1. Refusal signatures.
// ---------------------------------------------------------------------------

// The shortfall of one rectangle edge against the scissor edge, host pixels
// (positive: the rectangle stops inside the scissor).
enum class XferEdgeBucket : uint8_t {
  kLarger,      // L: the rectangle extends beyond the scissor by more than 1/256
  kExact,       // E: within 1/256 host pixel
  kHalf,        // h: short by at most half a host pixel
  kHostPixel,   // p: short by at most one host pixel
  kGuestPixel,  // g: short by at most one guest pixel (scale host pixels)
  kPartial,     // P: short by more (a partial clear)
  kCount,
};
inline constexpr std::array<char, size_t(XferEdgeBucket::kCount)> kXferEdgeBucketChars = {
    'L', 'E', 'h', 'p', 'g', 'P'};

constexpr XferEdgeBucket ClassifyEdgeShortfall(double shortfall, uint32_t scale) {
  constexpr double tol = 1.0 / 256.0;
  if (shortfall < -tol) {
    return XferEdgeBucket::kLarger;
  }
  if (shortfall <= tol) {
    return XferEdgeBucket::kExact;
  }
  if (shortfall <= 0.5 + tol) {
    return XferEdgeBucket::kHalf;
  }
  if (shortfall <= 1.0 + tol) {
    return XferEdgeBucket::kHostPixel;
  }
  if (shortfall <= double(scale) + tol) {
    return XferEdgeBucket::kGuestPixel;
  }
  return XferEdgeBucket::kPartial;
}

struct XferRefuseKey {
  uint8_t reason = 0;  // ElideRefusal
  uint8_t sub = 0;     // ElideSub
  uint8_t msaa_log2 = 0;
  uint8_t scale_x = 1;
  uint8_t scale_y = 1;
  uint8_t writes = 0;    // kElideWrites*
  uint16_t edges = 0;    // 4 x 3 bits (left, top, right, bottom), 0xFFFF = none
  uint8_t l108_ok = 0;   // 1 = the l108 criterion passes, 2 = n/a
  uint8_t zplane = 0;    // proven on a clip plane / would be with a trusted reciprocal
  uint64_t vs_hash = 0;  // only for vertex-shader refusals
  auto operator<=>(const XferRefuseKey&) const = default;
};

inline XferRefuseKey MakeRefuseKey(const ElideDrawState& s, const ElideDescriptor& d,
                                   const ElideDiag& g) {
  XferRefuseKey k;
  k.reason = uint8_t(d.refusal);
  k.sub = uint8_t(g.sub);
  k.msaa_log2 = uint8_t(s.msaa_log2);
  k.scale_x = uint8_t(std::min<uint32_t>(s.scale_x, 255));
  k.scale_y = uint8_t(std::min<uint32_t>(s.scale_y, 255));
  k.writes = uint8_t(g.writes);
  k.edges = 0xFFFF;
  k.l108_ok = 2;
  if (g.valid_edges) {
    const uint32_t l =
        uint32_t(ClassifyEdgeShortfall(double(g.left) - double(g.sc_left), s.scale_x));
    const uint32_t t = uint32_t(ClassifyEdgeShortfall(double(g.top) - double(g.sc_top), s.scale_y));
    const uint32_t r =
        uint32_t(ClassifyEdgeShortfall(double(g.sc_right) - double(g.right), s.scale_x));
    const uint32_t b =
        uint32_t(ClassifyEdgeShortfall(double(g.sc_bottom) - double(g.bottom), s.scale_y));
    k.edges = uint16_t(l | (t << 3) | (r << 6) | (b << 9));
    k.l108_ok = g.l108_ok ? 1 : 0;
  }
  k.zplane = d.zplane ? 1 : (g.zplane_needs_reciprocal ? 2 : 0);
  if (d.refusal == ElideRefusal::kVertexShader) {
    k.vs_hash = g.vs_hash;
  }
  return k;
}

inline std::string FormatRefuseKey(const XferRefuseKey& k) {
  const std::string_view reason =
      k.reason < kElideRefusalCount ? kElideRefusalNames[k.reason] : std::string_view("?");
  const std::string_view sub =
      k.sub < kElideSubCount ? kElideSubNames[k.sub] : std::string_view("?");
  std::string w;
  w += (k.writes & kElideWritesColor) ? 'c' : '-';
  w += (k.writes & kElideWritesDepth) ? 'z' : '-';
  w += (k.writes & kElideWritesStencil) ? 's' : '-';
  std::string text =
      fmt::format("{}.{}.m{}s{}x{}.w{}", reason, sub, 1u << k.msaa_log2, k.scale_x, k.scale_y, w);
  if (k.edges != 0xFFFF) {
    text += ".e";
    for (uint32_t i = 0; i < 4; ++i) {
      const uint32_t b = (k.edges >> (3 * i)) & 7;
      text += b < kXferEdgeBucketChars.size() ? kXferEdgeBucketChars[b] : '?';
    }
    text += k.l108_ok == 1 ? ".o1" : ".o0";
  }
  if (k.zplane == 1) {
    text += ".zp";
  } else if (k.zplane == 2) {
    text += ".zr";
  }
  if (k.vs_hash) {
    text += fmt::format(".vs{:016X}", k.vs_hash);
  }
  return text;
}

// The first example of a signature: the rectangle edges and the host
// scissor (l,t,r,b), the host Z range.
inline std::string FormatRefuseExample(const ElideDiag& g) {
  std::string text;
  if (g.valid_edges) {
    text += fmt::format("r={:.4f},{:.4f},{:.4f},{:.4f}", g.left, g.top, g.right, g.bottom);
  }
  if (g.valid_edges || g.sc_right || g.sc_bottom) {
    text += fmt::format("{}sc={},{},{},{}", text.empty() ? "" : ";", g.sc_left, g.sc_top,
                        g.sc_right, g.sc_bottom);
  }
  if (g.valid_z) {
    text += fmt::format("{}z={:.7g}/{:.7g}", text.empty() ? "" : ";", g.z_min, g.z_max);
  }
  return text.empty() ? std::string("-") : text;
}

struct XferRefuseCounters {
  uint64_t evaluated = 0;
  uint64_t proven_full = 0;
  uint64_t proven_partial = 0;
  uint64_t proven_zplane = 0;
  uint64_t l108_would_prove = 0;          // the l108 criterion on the draws that reached it
  uint64_t l108_coverage_now_proven = 0;  // l108 would have refused (coverage), proven now
  // Draws by refusal (index: ElideRefusal, 0 = proven) and written planes.
  std::array<std::array<uint64_t, 8>, kElideRefusalCount> writes{};
};

class XferRefuseTable {
 public:
  static constexpr size_t kMaxSignatures = 256;

  void Record(const ElideDrawState& s, const ElideDescriptor& d, const ElideDiag& g) {
    ++counters_.evaluated;
    if (d.planes) {
      ++(d.partial ? counters_.proven_partial : counters_.proven_full);
      counters_.proven_zplane += d.zplane ? 1 : 0;
    }
    if (g.valid_edges && g.l108_ok) {
      ++counters_.l108_would_prove;
    }
    if (d.planes && g.valid_edges && !g.l108_ok) {
      ++counters_.l108_coverage_now_proven;
    }
    counters_.writes[size_t(d.refusal) % kElideRefusalCount][g.writes & 7] += 1;
    const XferRefuseKey key = MakeRefuseKey(s, d, g);
    auto it = entries_.find(key);
    if (it == entries_.end()) {
      if (entries_.size() >= kMaxSignatures) {
        ++overflow_;
        return;
      }
      it = entries_.emplace(key, Entry{0, FormatRefuseExample(g)}).first;
    }
    ++it->second.count;
  }

  const XferRefuseCounters& counters() const { return counters_; }
  size_t signatures() const { return entries_.size(); }
  uint64_t overflow() const { return overflow_; }

  // MCLA_XFER_REFUSE v=1.
  std::string FormatLine(std::string_view reason, uint64_t seq, uint64_t frames,
                         uint32_t top = 24) const {
    std::vector<std::pair<XferRefuseKey, Entry>> sorted(entries_.begin(), entries_.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
      if (a.second.count != b.second.count) {
        return a.second.count > b.second.count;
      }
      return a.first < b.first;
    });
    std::string top_text;
    for (size_t i = 0; i < sorted.size() && i < top; ++i) {
      top_text += fmt::format("{}{}:{}:{}", i ? "|" : "", FormatRefuseKey(sorted[i].first),
                              sorted[i].second.count, sorted[i].second.example);
    }
    if (top_text.empty()) {
      top_text = "none";
    }
    std::string writes;
    for (size_t r = 0; r < kElideRefusalCount; ++r) {
      for (uint32_t w = 0; w < 8; ++w) {
        const uint64_t n = counters_.writes[r][w];
        if (!n) {
          continue;
        }
        writes +=
            fmt::format("{}{}/{}{}{}:{}", writes.empty() ? "" : ",",
                        r ? kElideRefusalNames[r] : std::string_view("proven"),
                        (w & kElideWritesColor) ? 'c' : '-', (w & kElideWritesDepth) ? 'z' : '-',
                        (w & kElideWritesStencil) ? 's' : '-', n);
      }
    }
    if (writes.empty()) {
      writes = "none";
    }
    return fmt::format(
        "MCLA_XFER_REFUSE v=1 reason={} seq={} frames={} n={} proven=full:{},partial:{},zplane:{} "
        "l108=would_prove:{},coverage_now_proven:{} sigs={} overflow={} writes={} top={}",
        reason, seq, frames, counters_.evaluated, counters_.proven_full, counters_.proven_partial,
        counters_.proven_zplane, counters_.l108_would_prove, counters_.l108_coverage_now_proven,
        entries_.size(), overflow_, writes, top_text);
  }

  void Reset() {
    entries_.clear();
    counters_ = XferRefuseCounters();
    overflow_ = 0;
  }

 private:
  struct Entry {
    uint64_t count = 0;
    std::string example;
  };
  std::map<XferRefuseKey, Entry> entries_;
  XferRefuseCounters counters_;
  uint64_t overflow_ = 0;
};

// ---------------------------------------------------------------------------
// 2. The class of a draw (the trigger of transfers, and every later draw for
//    the next-event tracking).
// ---------------------------------------------------------------------------

// Raw register values (xenos::CompareFunction, StencilOp).
inline constexpr uint32_t kXferCompareNever = 0;
inline constexpr uint32_t kXferCompareAlways = 7;
inline constexpr uint32_t kXferStencilKeep = 0;
inline constexpr uint32_t kXferStencilZero = 1;
inline constexpr uint32_t kXferStencilReplace = 2;

struct XferStencilFace {
  uint32_t func = kXferCompareAlways;
  uint32_t fail = kXferStencilKeep;
  uint32_t zfail = kXferStencilKeep;
  uint32_t zpass = kXferStencilKeep;
  uint32_t read_mask = 0xFF;
  uint32_t write_mask = 0xFF;
};

struct XferDrawClass {
  bool valid = false;           // false: a resolve-clear ring (no draw)
  uint32_t primitive_type = 0;  // xenos::PrimitiveType
  uint32_t vertex_count = 0;
  bool rectangle_list = false;
  bool indexed = false;
  bool z_enable = false;  // normalized depth control
  bool z_write = false;
  uint32_t zfunc = kXferCompareAlways;
  bool stencil_enable = false;
  bool stencil_backface = false;
  XferStencilFace front;
  XferStencilFace back;
  uint32_t color_mask = 0;  // normalized, 4 bits per render target
  uint32_t blended = 0;     // bit per render target: written with a blend that reads it
  bool alpha_test = false;
  bool alpha_to_coverage = false;
  uint64_t ps_hash = 0;
  bool ps_writes_depth = false;
  bool ps_kills = false;
  XferRect scissor;  // render-target guest pixels
  uint32_t surface_pitch = 0;
  uint32_t msaa_log2 = 0;
};

constexpr bool XferStencilFuncReads(uint32_t func, uint32_t read_mask) {
  return func != kXferCompareNever && func != kXferCompareAlways && (read_mask & 0xFF) != 0;
}
constexpr bool XferStencilOpReads(uint32_t op) {
  // INCRSAT, DECRSAT, INVERT, INCRWRAP, DECRWRAP.
  return op >= 3;
}
constexpr bool XferStencilFaceWrites(const XferStencilFace& f) {
  return (f.write_mask & 0xFF) != 0 &&
         (f.fail != kXferStencilKeep || f.zfail != kXferStencilKeep || f.zpass != kXferStencilKeep);
}

// What a draw does with the depth or stencil plane of its depth render target.
enum class XferPlaneUse : uint8_t {
  kNone,
  kWrite,  // writes (partially), does not read
  kRmw,    // a stencil operation reads the old value (INCR, DECR, INVERT)
  kTest,   // the test reads the plane
};

constexpr XferPlaneUse XferStencilUse(const XferDrawClass& c) {
  if (!c.stencil_enable) {
    return XferPlaneUse::kNone;
  }
  const bool test = XferStencilFuncReads(c.front.func, c.front.read_mask) ||
                    (c.stencil_backface && XferStencilFuncReads(c.back.func, c.back.read_mask));
  if (test) {
    return XferPlaneUse::kTest;
  }
  auto face_rmw = [](const XferStencilFace& f) {
    return (f.write_mask & 0xFF) != 0 &&
           (XferStencilOpReads(f.fail) || XferStencilOpReads(f.zfail) ||
            XferStencilOpReads(f.zpass));
  };
  if (face_rmw(c.front) || (c.stencil_backface && face_rmw(c.back))) {
    return XferPlaneUse::kRmw;
  }
  if (XferStencilFaceWrites(c.front) || (c.stencil_backface && XferStencilFaceWrites(c.back))) {
    return XferPlaneUse::kWrite;
  }
  return XferPlaneUse::kNone;
}

constexpr XferPlaneUse XferDepthUse(const XferDrawClass& c) {
  if (!c.z_enable) {
    return XferPlaneUse::kNone;
  }
  if (c.zfunc != kXferCompareAlways && c.zfunc != kXferCompareNever) {
    return XferPlaneUse::kTest;
  }
  return c.z_write ? XferPlaneUse::kWrite : XferPlaneUse::kNone;
}

constexpr XferPlaneUse XferColorUse(const XferDrawClass& c, uint32_t index) {
  if (!((c.color_mask >> (4 * index)) & 0xF)) {
    return XferPlaneUse::kNone;
  }
  return ((c.blended >> index) & 1) ? XferPlaneUse::kTest : XferPlaneUse::kWrite;
}

constexpr uint32_t XferVertexCountBucket(uint32_t n) {
  if (n <= 3) {
    return 0;
  }
  if (n <= 6) {
    return 1;
  }
  if (n <= 32) {
    return 2;
  }
  if (n <= 256) {
    return 3;
  }
  if (n <= 4096) {
    return 4;
  }
  return 5;
}
inline constexpr std::array<std::string_view, 6> kXferVertexBucketNames = {"3",   "6",  "32",
                                                                           "256", "4k", "big"};

struct XferClassKey {
  uint64_t a = 0;
  uint64_t b = 0;
  uint64_t ps_hash = 0;
  auto operator<=>(const XferClassKey&) const = default;
};

inline XferClassKey MakeClassKey(const XferDrawClass& c) {
  XferClassKey k;
  if (!c.valid) {
    return k;
  }
  auto face = [](const XferStencilFace& f) {
    return uint64_t(f.func & 7) | (uint64_t(f.fail & 7) << 3) | (uint64_t(f.zfail & 7) << 6) |
           (uint64_t(f.zpass & 7) << 9);
  };
  const bool scissor_full = c.scissor.width >= c.surface_pitch && c.surface_pitch != 0;
  k.a = 1 | (uint64_t(c.primitive_type & 0x3F) << 1) |
        (uint64_t(XferVertexCountBucket(c.vertex_count)) << 7) |
        (uint64_t(c.rectangle_list) << 10) | (uint64_t(c.indexed) << 11) |
        (uint64_t(c.z_enable) << 12) | (uint64_t(c.z_write) << 13) | (uint64_t(c.zfunc & 7) << 14) |
        (uint64_t(c.stencil_enable) << 17) | (uint64_t(c.stencil_backface) << 18) |
        (face(c.front) << 19) | (c.stencil_backface ? face(c.back) << 31 : 0) |
        (uint64_t(c.alpha_test) << 43) | (uint64_t(c.alpha_to_coverage) << 44) |
        (uint64_t(c.ps_writes_depth) << 45) | (uint64_t(c.ps_kills) << 46) |
        (uint64_t(scissor_full) << 47) | (uint64_t(c.msaa_log2 & 3) << 48);
  k.b = uint64_t(c.color_mask & 0xFFFF) | (uint64_t(c.blended & 0xF) << 16) |
        (c.stencil_enable ? (uint64_t(c.front.read_mask & 0xFF) << 20) |
                                (uint64_t(c.front.write_mask & 0xFF) << 28)
                          : 0) |
        ((c.stencil_enable && c.stencil_backface) ? (uint64_t(c.back.read_mask & 0xFF) << 36) |
                                                        (uint64_t(c.back.write_mask & 0xFF) << 44)
                                                  : 0);
  k.ps_hash = c.ps_hash;
  return k;
}

// "p<prim>v<count bucket>[R][I] z<enable><write><func> s<enable>[b]:<func><fail><zfail><zpass>
//  r<read>w<write>[/back] c<mask>b<blended> a<alpha test><a2c> ps<hash>[D][K] sc<full> m<msaa>"
inline std::string FormatClassKey(const XferClassKey& k) {
  if (!(k.a & 1)) {
    return "rclear";
  }
  const uint64_t a = k.a;
  const uint64_t b = k.b;
  auto bit = [](uint64_t v, uint32_t i) { return uint32_t((v >> i) & 1); };
  auto field = [](uint64_t v, uint32_t i, uint32_t n) {
    return uint32_t((v >> i) & ((uint64_t(1) << n) - 1));
  };
  const uint32_t vb = field(a, 7, 3);
  std::string text = fmt::format(
      "p{}v{}{}{} z{}{}{}", field(a, 1, 6),
      vb < kXferVertexBucketNames.size() ? kXferVertexBucketNames[vb] : std::string_view("?"),
      bit(a, 10) ? "R" : "", bit(a, 11) ? "I" : "", bit(a, 12), bit(a, 13), field(a, 14, 3));
  if (bit(a, 17)) {
    text += fmt::format(" s1{}:{}{}{}{}r{:02X}w{:02X}", bit(a, 18) ? "b" : "", field(a, 19, 3),
                        field(a, 22, 3), field(a, 25, 3), field(a, 28, 3), field(b, 20, 8),
                        field(b, 28, 8));
    if (bit(a, 18)) {
      text += fmt::format("/{}{}{}{}r{:02X}w{:02X}", field(a, 31, 3), field(a, 34, 3),
                          field(a, 37, 3), field(a, 40, 3), field(b, 36, 8), field(b, 44, 8));
    }
  } else {
    text += " s0";
  }
  text += fmt::format(" c{:04X}b{:X} a{}{} ps{:016X}{}{} sc{} m{}", field(b, 0, 16),
                      field(b, 16, 4), bit(a, 43), bit(a, 44), k.ps_hash, bit(a, 45) ? "D" : "",
                      bit(a, 46) ? "K" : "", bit(a, 47) ? "full" : "part", 1u << field(a, 48, 2));
  return text;
}

// ---------------------------------------------------------------------------
// The first event on a transferred plane.
// ---------------------------------------------------------------------------

enum class XferPlane : uint8_t { kColor, kDepth, kStencil, kCount };

enum class XferNext : uint8_t {
  kTest,           // a draw tests or reads the plane (blending for colour)
  kRmw,            // a draw's stencil operation reads it
  kWrite,          // a draw writes it partially without reading
  kXferOut,        // the destination becomes the source of a transfer
  kResolve,        // a resolve of that kind (conservative: any)
  kClear,          // a resolve clear covers the whole pending rectangle (never needed)
  kClearPartial,   // a resolve clear covers part of it
  kOverwrite,      // a proven full overwrite covers it (never needed)
  kSourceWritten,  // the transfer's source was written (a lazy scheme flushes first)
  kMulti,          // another transfer into the same plane in a later update
  kEdram,          // EDRAM snapshot restore
  kCount,
};
inline constexpr size_t kXferNextCount = size_t(XferNext::kCount);
inline constexpr std::array<std::string_view, kXferNextCount> kXferNextNames = {
    "test", "rmw", "write", "out", "resolve", "clear", "pclear", "ow", "src", "multi", "edram"};

constexpr bool XferNextNeverNeeded(XferNext n) {
  return n == XferNext::kClear || n == XferNext::kOverwrite;
}

// ---------------------------------------------------------------------------
// The trigger profile (MCLA_XFER_TRIG).
// ---------------------------------------------------------------------------

struct XferProfileKey {
  uint64_t xfer = 0;  // XferSignatureKey of the MCLA_XFER census
  XferClassKey cls;
  auto operator<=>(const XferProfileKey&) const = default;
};

struct XferProfileEntry {
  uint64_t count = 0;
  uint64_t samples = 0;
  // First event per plane (colour for colour destinations; depth and stencil
  // for depth destinations), counted per transfer.
  std::array<std::array<uint64_t, kXferNextCount>, size_t(XferPlane::kCount)> next{};
};

class XferTriggerProfile {
 public:
  static constexpr size_t kMaxSignatures = 512;

  void Record(const XferProfileKey& key, uint64_t samples, bool dest_depth) {
    (dest_depth ? samples_depth_ : samples_color_) += samples;
    ++transfers_;
    XferProfileEntry* e = Find(key, true);
    if (!e) {
      ++overflow_;
      return;
    }
    ++e->count;
    e->samples += samples;
  }
  void AddNext(const XferProfileKey& key, XferPlane plane, XferNext next, uint64_t n) {
    XferProfileEntry* e = Find(key, true);
    if (!e) {
      ++overflow_;
      return;
    }
    e->next[size_t(plane)][size_t(next)] += n;
  }
  const XferProfileEntry* Get(const XferProfileKey& key) const {
    auto it = entries_.find(key);
    return it == entries_.end() ? nullptr : &it->second;
  }
  uint64_t transfers() const { return transfers_; }

  // MCLA_XFER_TRIG v=1: top signatures by samples; est = the category GPU ms
  // per frame (colour, or depth + stencil) split by samples.
  std::string FormatLine(std::string_view reason, uint64_t seq, uint64_t frames, double color_ms_pf,
                         double depth_ms_pf, uint32_t top = 16) const {
    std::vector<std::pair<XferProfileKey, XferProfileEntry>> sorted(entries_.begin(),
                                                                    entries_.end());
    std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
      if (a.second.samples != b.second.samples) {
        return a.second.samples > b.second.samples;
      }
      if (a.second.count != b.second.count) {
        return a.second.count > b.second.count;
      }
      return a.first < b.first;
    });
    auto ms = [](double v) { return v < 0.0 ? std::string("na") : fmt::format("{:.3f}", v); };
    std::string top_text;
    uint32_t shown = 0;
    for (const auto& [key, e] : sorted) {
      if (shown >= top || !e.count) {
        break;
      }
      const bool depth = ((key.xfer >> 26 >> 21) & 1) != 0;
      const double cat_ms = depth ? depth_ms_pf : color_ms_pf;
      const uint64_t cat_samples = depth ? samples_depth_ : samples_color_;
      const double est =
          (cat_ms < 0.0 || !cat_samples) ? -1.0 : cat_ms * double(e.samples) / double(cat_samples);
      std::string next;
      for (size_t p = 0; p < size_t(XferPlane::kCount); ++p) {
        std::string plane_text;
        for (size_t n = 0; n < kXferNextCount; ++n) {
          if (e.next[p][n]) {
            plane_text += fmt::format("{}{}{}", plane_text.empty() ? "" : ",", kXferNextNames[n],
                                      e.next[p][n]);
          }
        }
        if (!plane_text.empty()) {
          next += fmt::format("{}{}={}", next.empty() ? "" : ";", "cds"[p], plane_text);
        }
      }
      top_text += fmt::format("{}{}~{}:{}:{}:{}:{}", shown ? "|" : "",
                              FormatXferSignature(key.xfer), FormatClassKey(key.cls), e.count,
                              e.samples, ms(est), next.empty() ? std::string("-") : next);
      ++shown;
    }
    if (top_text.empty()) {
      top_text = "none";
    }
    return fmt::format(
        "MCLA_XFER_TRIG v=1 reason={} seq={} frames={} n={} sigs={} overflow={} "
        "samples=color:{},depth:{} cat_ms_pf=color:{},depth:{} top={}",
        reason, seq, frames, transfers_, entries_.size(), overflow_, samples_color_, samples_depth_,
        ms(color_ms_pf), ms(depth_ms_pf), top_text);
  }

  void Reset() {
    entries_.clear();
    transfers_ = 0;
    overflow_ = 0;
    samples_color_ = 0;
    samples_depth_ = 0;
  }

 private:
  XferProfileEntry* Find(const XferProfileKey& key, bool insert) {
    auto it = entries_.find(key);
    if (it != entries_.end()) {
      return &it->second;
    }
    if (!insert || entries_.size() >= kMaxSignatures) {
      return nullptr;
    }
    return &entries_.emplace(key, XferProfileEntry()).first->second;
  }
  std::map<XferProfileKey, XferProfileEntry> entries_;
  uint64_t transfers_ = 0;
  uint64_t overflow_ = 0;
  uint64_t samples_color_ = 0;
  uint64_t samples_depth_ = 0;
};

// ---------------------------------------------------------------------------
// 3. The lazy-stencil counters (MCLA_XFER_LAZY).
// ---------------------------------------------------------------------------

struct XferLazyCounters {
  uint64_t stencil_transfers = 0;  // depth destinations with per-bit stencil passes
  uint64_t candidates = 0;         // the triggering draw does not use stencil (or a clear ring)
  uint64_t eager = 0;              // the triggering draw uses stencil
  std::array<uint64_t, kXferNextCount> next{};  // candidates by first event
  uint64_t never = 0;         // candidates never needed (cleared or proven overwritten)
  uint64_t never_passes = 0;  // their per-bit stencil passes
  uint64_t flushed = 0;       // candidates a lazy scheme would have had to perform
  uint64_t flushed_passes = 0;
};

inline std::string FormatLazyLine(std::string_view reason, uint64_t seq, uint64_t frames,
                                  const XferLazyCounters& c, uint64_t open_entries,
                                  uint64_t open_candidates) {
  std::string next;
  for (size_t n = 0; n < kXferNextCount; ++n) {
    next += fmt::format("{}{}:{}", n ? "," : "", kXferNextNames[n], c.next[n]);
  }
  return fmt::format(
      "MCLA_XFER_LAZY v=1 reason={} seq={} frames={} on=0 verify=1 st_xfers={} cand={} eager={} "
      "next={} never={} never_passes={} flushed={} flushed_passes={} open={} open_cand={}",
      reason, seq, frames, c.stencil_transfers, c.candidates, c.eager, next, c.never,
      c.never_passes, c.flushed, c.flushed_passes, open_entries, open_candidates);
}

// ---------------------------------------------------------------------------
// The pending-plane tracker (the state machine of a deferred transfer, run in
// count mode).
// ---------------------------------------------------------------------------

// A draw as the tracker sees it.
struct XferDrawUse {
  bool has_depth = false;
  uint32_t depth_key = 0;
  std::array<bool, 4> has_color{};
  std::array<uint32_t, 4> color_keys{};
  XferDrawClass cls;
  // The proof of this draw (when evaluated): planes and rectangle.
  uint32_t proven_planes = 0;
  XferRect proven_rect;
};

class XferPendingTracker {
 public:
  static constexpr size_t kMaxKeysPerEntry = 8;
  static constexpr size_t kMaxSourcesPerEntry = 8;
  static constexpr size_t kMaxEntries = 64;

  XferPendingTracker(XferTriggerProfile* profile, XferLazyCounters* lazy)
      : profile_(profile), lazy_(lazy) {}

  // Transfers of one render-target update (or of one resolve clear) share a
  // batch: entries of the same batch merge.
  void BeginBatch() { ++batch_; }

  // Before a transfer from `source`: a pending plane of that render target is
  // needed now.
  void OnTransferSource(uint32_t source) {
    ResolveIf([source](const Entry& e) { return e.dest == source; }, XferNext::kXferOut);
  }

  // A transfer into `dest`, plane `plane`, bounding rectangle `rect`.
  // `passes`: per-bit stencil passes (stencil plane); `candidate`: the lazy
  // scheme could defer it (stencil plane).
  void OnTransfer(uint32_t dest, XferPlane plane, const XferRect& rect, const XferProfileKey& key,
                  uint32_t source, uint32_t passes, bool candidate) {
    // The destination is written: pending planes whose source it is.
    ResolveIf(
        [dest](const Entry& e) {
          return std::find(e.sources.begin(), e.sources.begin() + e.source_count, dest) !=
                 e.sources.begin() + e.source_count;
        },
        XferNext::kSourceWritten);
    if (plane == XferPlane::kStencil && lazy_) {
      ++lazy_->stencil_transfers;
      ++(candidate ? lazy_->candidates : lazy_->eager);
    }
    Entry* e = FindEntry(dest, plane);
    if (e && e->batch != batch_) {
      Resolve(*e, XferNext::kMulti);
      e = nullptr;
      Compact();
    }
    if (!e) {
      if (entries_.size() >= kMaxEntries) {
        ++dropped_;
        return;
      }
      entries_.emplace_back();
      e = &entries_.back();
      e->dest = dest;
      e->plane = plane;
      e->batch = batch_;
      e->rect = rect;
    } else {
      e->rect = XferRectUnion(e->rect, rect);
    }
    ++e->transfers;
    e->passes += passes;
    if (candidate) {
      ++e->candidates;
      e->candidate_passes += passes;
    }
    if (e->source_count < kMaxSourcesPerEntry &&
        std::find(e->sources.begin(), e->sources.begin() + e->source_count, source) ==
            e->sources.begin() + e->source_count) {
      e->sources[e->source_count++] = source;
    }
    // Per-key transfer counts.
    for (size_t i = 0; i < e->key_count; ++i) {
      if (e->keys[i] == key) {
        ++e->key_transfers[i];
        return;
      }
    }
    if (e->key_count < kMaxKeysPerEntry) {
      e->keys[e->key_count] = key;
      e->key_transfers[e->key_count] = 1;
      ++e->key_count;
    } else {
      ++e->key_transfers[kMaxKeysPerEntry - 1];
    }
  }

  // A draw (after its own transfers).
  void OnDraw(const XferDrawUse& u) {
    for (Entry& e : entries_) {
      if (e.resolved) {
        continue;
      }
      std::optional<XferNext> next;
      if (u.has_depth && e.dest == u.depth_key &&
          (e.plane == XferPlane::kDepth || e.plane == XferPlane::kStencil)) {
        const uint32_t plane_bit =
            e.plane == XferPlane::kDepth ? kElidePlaneDepth : kElidePlaneStencil;
        if ((u.proven_planes & plane_bit) && XferRectContains(u.proven_rect, e.rect)) {
          next = XferNext::kOverwrite;
        } else if (Intersects(u.cls.scissor, e.rect)) {
          next =
              UseToNext(e.plane == XferPlane::kDepth ? XferDepthUse(u.cls) : XferStencilUse(u.cls));
        }
      } else if (e.plane == XferPlane::kColor) {
        for (uint32_t i = 0; i < 4 && !next; ++i) {
          if (!u.has_color[i] || u.color_keys[i] != e.dest) {
            continue;
          }
          if ((u.proven_planes & ElidePlaneColor(i)) && XferRectContains(u.proven_rect, e.rect)) {
            next = XferNext::kOverwrite;
          } else if (Intersects(u.cls.scissor, e.rect)) {
            next = UseToNext(XferColorUse(u.cls, i));
          }
        }
      }
      if (!next) {
        // The source of the pending transfer written by this draw.
        for (size_t s = 0; s < e.source_count && !next; ++s) {
          if (Writes(u, e.sources[s])) {
            next = XferNext::kSourceWritten;
          }
        }
      }
      if (next) {
        Resolve(e, *next);
      }
    }
    Compact();
  }

  // A resolve copying depth (or colour): conservative, every pending plane of
  // that kind.
  void OnResolveCopy(bool depth) {
    ResolveIf(
        [depth](const Entry& e) {
          return depth ? e.plane != XferPlane::kColor : e.plane == XferPlane::kColor;
        },
        XferNext::kResolve);
  }

  // A resolve clear of `dest` (depth: depth and stencil together).
  void OnClear(uint32_t dest, const XferRect& rect) {
    for (Entry& e : entries_) {
      if (e.resolved) {
        continue;
      }
      if (e.dest == dest) {
        if (XferRectContains(rect, e.rect)) {
          Resolve(e, XferNext::kClear);
        } else if (Intersects(rect, e.rect)) {
          Resolve(e, XferNext::kClearPartial);
        }
      } else if (std::find(e.sources.begin(), e.sources.begin() + e.source_count, dest) !=
                 e.sources.begin() + e.source_count) {
        Resolve(e, XferNext::kSourceWritten);
      }
    }
    Compact();
  }

  void OnEdramRestore() {
    ResolveIf([](const Entry&) { return true; }, XferNext::kEdram);
  }

  uint64_t open_entries() const { return entries_.size(); }
  uint64_t open_candidates() const {
    uint64_t n = 0;
    for (const Entry& e : entries_) {
      n += e.candidates;
    }
    return n;
  }
  uint64_t dropped() const { return dropped_; }

 private:
  struct Entry {
    uint32_t dest = 0;
    XferPlane plane = XferPlane::kColor;
    uint64_t batch = 0;
    XferRect rect;
    uint32_t transfers = 0;
    uint32_t passes = 0;
    uint32_t candidates = 0;
    uint32_t candidate_passes = 0;
    std::array<uint32_t, kMaxSourcesPerEntry> sources{};
    size_t source_count = 0;
    std::array<XferProfileKey, kMaxKeysPerEntry> keys{};
    std::array<uint32_t, kMaxKeysPerEntry> key_transfers{};
    size_t key_count = 0;
    bool resolved = false;
  };

  static XferRect XferRectUnion(const XferRect& a, const XferRect& b) {
    if (!a.width || !a.height) {
      return b;
    }
    if (!b.width || !b.height) {
      return a;
    }
    const uint64_t x0 = std::min(a.x, b.x);
    const uint64_t y0 = std::min(a.y, b.y);
    const uint64_t x1 = std::max(uint64_t(a.x) + a.width, uint64_t(b.x) + b.width);
    const uint64_t y1 = std::max(uint64_t(a.y) + a.height, uint64_t(b.y) + b.height);
    XferRect r;
    r.x = uint32_t(x0);
    r.y = uint32_t(y0);
    r.width = uint32_t(x1 - x0);
    r.height = uint32_t(y1 - y0);
    return r;
  }
  static bool Intersects(const XferRect& a, const XferRect& b) {
    if (!a.width || !a.height || !b.width || !b.height) {
      return false;
    }
    return uint64_t(a.x) < uint64_t(b.x) + b.width && uint64_t(b.x) < uint64_t(a.x) + a.width &&
           uint64_t(a.y) < uint64_t(b.y) + b.height && uint64_t(b.y) < uint64_t(a.y) + a.height;
  }
  static std::optional<XferNext> UseToNext(XferPlaneUse use) {
    switch (use) {
      case XferPlaneUse::kTest:
        return XferNext::kTest;
      case XferPlaneUse::kRmw:
        return XferNext::kRmw;
      case XferPlaneUse::kWrite:
        return XferNext::kWrite;
      default:
        return std::nullopt;
    }
  }
  static bool Writes(const XferDrawUse& u, uint32_t key) {
    if (u.has_depth && u.depth_key == key &&
        ((u.cls.z_enable && u.cls.z_write) || XferStencilUse(u.cls) != XferPlaneUse::kNone)) {
      return true;
    }
    for (uint32_t i = 0; i < 4; ++i) {
      if (u.has_color[i] && u.color_keys[i] == key && ((u.cls.color_mask >> (4 * i)) & 0xF)) {
        return true;
      }
    }
    return false;
  }
  Entry* FindEntry(uint32_t dest, XferPlane plane) {
    for (Entry& e : entries_) {
      if (!e.resolved && e.dest == dest && e.plane == plane) {
        return &e;
      }
    }
    return nullptr;
  }
  template <typename Pred>
  void ResolveIf(Pred pred, XferNext next) {
    for (Entry& e : entries_) {
      if (!e.resolved && pred(e)) {
        Resolve(e, next);
      }
    }
    Compact();
  }
  void Resolve(Entry& e, XferNext next) {
    e.resolved = true;
    if (profile_) {
      for (size_t i = 0; i < e.key_count; ++i) {
        profile_->AddNext(e.keys[i], e.plane, next, e.key_transfers[i]);
      }
    }
    if (lazy_ && e.plane == XferPlane::kStencil && e.candidates) {
      lazy_->next[size_t(next)] += e.candidates;
      if (XferNextNeverNeeded(next)) {
        lazy_->never += e.candidates;
        lazy_->never_passes += e.candidate_passes;
      } else {
        lazy_->flushed += e.candidates;
        lazy_->flushed_passes += e.candidate_passes;
      }
    }
  }
  void Compact() {
    entries_.erase(
        std::remove_if(entries_.begin(), entries_.end(), [](const Entry& e) { return e.resolved; }),
        entries_.end());
  }

  XferTriggerProfile* profile_;
  XferLazyCounters* lazy_;
  std::vector<Entry> entries_;
  uint64_t batch_ = 0;
  uint64_t dropped_ = 0;
};

}  // namespace rex::graphics
