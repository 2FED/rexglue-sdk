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

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/cp_l117_levers.h>

#include <array>
#include <cstdint>
#include <cstring>
#include <map>
#include <random>
#include <string>
#include <vector>

namespace {

using rex::graphics::CbContentMemo;
using rex::graphics::CbL117Kind;
using rex::graphics::CbL117Refuse;
using rex::graphics::CbMemoResult;
using rex::graphics::CompareTexBindingSnapshots;
using rex::graphics::CpL117Counters;
using rex::graphics::CpL117Options;
using rex::graphics::FetchCbTracker;
using rex::graphics::FormatCpL117ConfigLine;
using rex::graphics::FormatCpL117Line;
using rex::graphics::IbL117Refuse;
using rex::graphics::IbViewCache;
using rex::graphics::IbViewL117;
using rex::graphics::TexBindingL117;
using rex::graphics::TexBindingSnapshotL117;
using rex::graphics::TexL117Mismatch;
using rex::graphics::TexNarrowResetMask;
using rex::graphics::TexValidMask;
using rex::graphics::UsedVfetchDwordsEqual;
using rex::graphics::VfetchMask;
using rex::graphics::VfetchMaskFromBitmaps;
using rex::graphics::VfetchMaskFromDwords;

// FNV-1a 64 (the memo takes any 64-bit content hash; the SDK uses XXH3).
uint64_t Hash64(const std::vector<uint8_t>& b) {
  uint64_t h = 1469598103934665603ull;
  for (uint8_t x : b) {
    h = (h ^ x) * 1099511628211ull;
  }
  return h;
}

bool SlotSet(const VfetchMask& m, uint32_t s) {
  return s < 64 ? ((m.lo >> s) & 1) != 0 : ((m.hi >> (s - 64)) & 1) != 0;
}

}  // namespace

TEST_CASE("l117 L1 constant memo: find, store, frames, ways", "[l117]") {
  CbContentMemo<4> memo;
  size_t way = 99;
  CHECK(memo.Find(1, 16, 5, &way) == CbMemoResult::kNew);
  memo.Store(1, 16, 5, 0x1000);
  CHECK(memo.Find(1, 16, 5, &way) == CbMemoResult::kHit);
  CHECK(memo.entry(way).address == 0x1000);
  // The size is part of the key.
  CHECK(memo.Find(1, 32, 5, &way) == CbMemoResult::kNew);
  // Another frame never hits.
  CHECK(memo.Find(1, 16, 6, &way) == CbMemoResult::kOldFrame);
  // Storing the same key again replaces it in place (new frame and address).
  memo.Store(1, 16, 6, 0x2000);
  CHECK(memo.Find(1, 16, 6, &way) == CbMemoResult::kHit);
  CHECK(memo.entry(way).address == 0x2000);
  CHECK(memo.Find(1, 16, 5, &way) == CbMemoResult::kOldFrame);
  // Round-robin: 4 more keys push the oldest out.
  memo.Store(2, 16, 6, 0x3000);
  memo.Store(3, 16, 6, 0x4000);
  memo.Store(4, 16, 6, 0x5000);
  CHECK(memo.Find(1, 16, 6, &way) == CbMemoResult::kHit);
  memo.Store(5, 16, 6, 0x6000);
  CHECK(memo.Find(1, 16, 6, &way) == CbMemoResult::kNew);
  CHECK(memo.Find(5, 16, 6, &way) == CbMemoResult::kHit);
  CHECK(memo.entry(way).address == 0x6000);
  memo.Invalidate();
  for (uint64_t k = 1; k <= 5; ++k) {
    CHECK(memo.Find(k, 16, 6, &way) == CbMemoResult::kNew);
  }
}

TEST_CASE("l117 L1 constant memo: a hit is an upload of the same bytes in this frame", "[l117]") {
  // Model: buffers are drawn from a small pool of contents; an upload gets a
  // fresh address whose bytes are recorded; frames advance at random. A hit
  // must return an address uploaded in the current frame with these bytes.
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    std::mt19937 rng(seed);
    CbContentMemo<4> memo;
    std::map<uint64_t, std::vector<uint8_t>> address_bytes;
    std::map<uint64_t, uint64_t> address_frame;
    uint64_t next_address = 0x10000;
    uint64_t frame = 1;
    std::vector<std::vector<uint8_t>> pool;
    for (int i = 0; i < 8; ++i) {
      std::vector<uint8_t> b(16 * (1 + (rng() % 4)));
      for (auto& x : b) {
        x = uint8_t(rng());
      }
      pool.push_back(b);
    }
    uint32_t hits = 0;
    for (int step = 0; step < 20000; ++step) {
      if (rng() % 64 == 0) {
        ++frame;
      }
      const std::vector<uint8_t>& b = pool[rng() % pool.size()];
      const uint64_t hash = Hash64(b);
      size_t way = 0;
      if (memo.Find(hash, uint32_t(b.size()), frame, &way) == CbMemoResult::kHit) {
        ++hits;
        const uint64_t a = memo.entry(way).address;
        REQUIRE(address_frame[a] == frame);
        REQUIRE(address_bytes[a] == b);
      } else {
        const uint64_t a = next_address;
        next_address += 256;
        address_bytes[a] = b;
        address_frame[a] = frame;
        memo.Store(hash, uint32_t(b.size()), frame, a);
      }
    }
    CHECK(hits > 0);
  }
}

TEST_CASE("l117 L1 fetch: vertex fetch slot masks", "[l117]") {
  VfetchMask m = VfetchMaskFromDwords(0, 1);
  CHECK(m.lo == 1);
  CHECK(m.hi == 0);
  m = VfetchMaskFromDwords(1, 2);  // dword 1 = slot 0, dword 2 = slot 1
  CHECK(m.lo == 3);
  m = VfetchMaskFromDwords(191, 191);
  CHECK(m.lo == 0);
  CHECK(m.hi == (uint64_t(1) << 31));  // slot 95
  m = VfetchMaskFromDwords(20, 10);    // swapped: dwords 10..20 = slots 5..10
  for (uint32_t s = 0; s < 96; ++s) {
    CHECK(SlotSet(m, s) == (s >= 5 && s <= 10));
  }
  m = VfetchMaskFromDwords(127, 129);  // slots 63..64 across the words
  CHECK(SlotSet(m, 63));
  CHECK(SlotSet(m, 64));
  CHECK_FALSE(SlotSet(m, 62));
  CHECK(VfetchMaskFromDwords(192, 300).empty());
  m = VfetchMaskFromDwords(190, 400);  // clamped to slot 95
  CHECK(m.hi == (uint64_t(1) << 31));
  // A texture fetch constant (6 dwords) covers 3 vertex fetch slots.
  m = VfetchMaskFromDwords(6 * 2, 6 * 2 + 5);
  CHECK(m.lo == (uint64_t(7) << 6));

  const uint32_t vs[3] = {0x1, 0x80000000u, 0x2};
  const uint32_t ps[3] = {0x4, 0, 0x80000000u};
  m = VfetchMaskFromBitmaps(vs, nullptr);
  CHECK(m.lo == (uint64_t(1) | (uint64_t(0x80000000u) << 32)));
  CHECK(m.hi == 2);
  m = VfetchMaskFromBitmaps(vs, ps);
  CHECK(m.lo == (uint64_t(5) | (uint64_t(0x80000000u) << 32)));
  CHECK(m.hi == (2 | uint64_t(0x80000000u)));
  CHECK(m.Intersects(VfetchMaskFromDwords(2 * 95, 2 * 95)));
  CHECK_FALSE(m.Intersects(VfetchMaskFromDwords(2 * 94, 2 * 94 + 1)));
}

TEST_CASE("l117 L1 fetch: tracker rules", "[l117]") {
  FetchCbTracker t;
  VfetchMask used;
  used.lo = 1;  // slot 0
  CbL117Refuse r = CbL117Refuse::kCount;
  // Nothing uploaded yet in this frame.
  CHECK(t.Decide(used, 3, &r) == CbMemoResult::kNew);
  CHECK(r == CbL117Refuse::kFrame);
  t.OnUpload(3);
  CHECK(t.Decide(used, 3, &r) == CbMemoResult::kHit);
  // A texture fetch constant (dwords 6..11 = slots 3..5) changes: still a hit.
  t.NoteChanged(6, 11);
  CHECK(t.Decide(used, 3, &r) == CbMemoResult::kHit);
  // The used slot changes.
  t.NoteChanged(1, 1);
  CHECK(t.Decide(used, 3, &r) == CbMemoResult::kNew);
  CHECK(r == CbL117Refuse::kUsed);
  t.OnUpload(3);
  CHECK(t.changed().empty());
  CHECK(t.Decide(used, 3, &r) == CbMemoResult::kHit);
  // The next frame: refused until an upload of that frame.
  CHECK(t.Decide(used, 4, &r) == CbMemoResult::kNew);
  CHECK(r == CbL117Refuse::kFrame);
  // A shader pair reading no vertex fetch slot always hits after an upload.
  t.OnUpload(4);
  t.NoteChanged(0, 191);
  CHECK(t.Decide(VfetchMask{}, 4, &r) == CbMemoResult::kHit);
  t.Invalidate();
  CHECK(t.Decide(VfetchMask{}, 4, &r) == CbMemoResult::kNew);
  CHECK(r == CbL117Refuse::kFrame);
}

TEST_CASE("l117 L1 fetch: a reuse never reads a changed dword (model)", "[l117]") {
  // Registers change at random (single dwords and ranges, also to the same
  // value); the tracker is told about every changed range, as
  // InvalidateFetchDwords is. On a hit the bound buffer (the shadow of the
  // last upload) must hold every dword of the used slots.
  for (uint32_t seed = 1; seed <= 30; ++seed) {
    std::mt19937 rng(seed);
    std::array<uint32_t, 192> regs{};
    std::array<uint32_t, 192> bound{};
    FetchCbTracker t;
    uint64_t frame = 1;
    uint32_t hits = 0, uploads = 0;
    for (int step = 0; step < 20000; ++step) {
      const uint32_t op = rng() % 16;
      if (op == 0) {
        ++frame;
      } else if (op < 8) {
        // Mostly texture fetch constants (slots 0..47 of dwords 0..95), some
        // vertex fetch constants.
        const uint32_t first = rng() % 192;
        const uint32_t last = std::min<uint32_t>(191, first + (rng() % 6));
        bool changed = false;
        uint32_t first_changed = 0, last_changed = 0;
        for (uint32_t d = first; d <= last; ++d) {
          const uint32_t v = (rng() % 3 == 0) ? regs[d] : uint32_t(rng());
          if (v != regs[d]) {
            if (!changed) {
              first_changed = d;
            }
            last_changed = d;
            changed = true;
          }
          regs[d] = v;
        }
        if (changed) {
          t.NoteChanged(first_changed, last_changed);
        }
      } else {
        VfetchMask used;
        const uint32_t s = 48 + rng() % 48;  // vertex buffers in slots 48..95
        if (s < 64) {
          used.lo |= uint64_t(1) << s;
        } else {
          used.hi |= uint64_t(1) << (s - 64);
        }
        if (rng() % 4 == 0) {
          used = VfetchMask{};
        }
        CbL117Refuse r;
        if (t.Decide(used, frame, &r) == CbMemoResult::kHit) {
          ++hits;
          REQUIRE(UsedVfetchDwordsEqual(regs.data(), bound.data(), used));
        } else {
          ++uploads;
          bound = regs;
          t.OnUpload(frame);
        }
      }
    }
    CHECK(hits > 0);
    CHECK(uploads > 0);
  }
}

TEST_CASE("l117 L1 fetch: verify comparison", "[l117]") {
  std::array<uint32_t, 192> regs{};
  std::array<uint32_t, 192> shadow{};
  VfetchMask used;
  used.hi = uint64_t(1) << 31;  // slot 95 = dwords 190, 191
  CHECK(UsedVfetchDwordsEqual(regs.data(), shadow.data(), used));
  regs[189] = 7;  // slot 94: not used
  CHECK(UsedVfetchDwordsEqual(regs.data(), shadow.data(), used));
  regs[191] = 7;
  CHECK_FALSE(UsedVfetchDwordsEqual(regs.data(), shadow.data(), used));
  CHECK(UsedVfetchDwordsEqual(regs.data(), shadow.data(), VfetchMask{}));
}

TEST_CASE("l117 L2 index buffer view cache", "[l117]") {
  IbViewCache c;
  IbViewL117 a{0x1000, 600, 57};
  IbViewL117 b{0x1000, 600, 42};
  IbL117Refuse r = IbL117Refuse::kCount;
  CHECK_FALSE(c.Matches(a, &r));
  CHECK(r == IbL117Refuse::kFirst);
  c.Set(a);
  CHECK(c.Matches(a, &r));
  CHECK_FALSE(c.Matches(b, &r));  // format differs
  CHECK(r == IbL117Refuse::kChanged);
  IbViewL117 d = a;
  d.size = 602;
  CHECK_FALSE(c.Matches(d, &r));
  d = a;
  d.location += 2;
  CHECK_FALSE(c.Matches(d, &r));
  c.Reset();  // a new command list
  CHECK_FALSE(c.Matches(a, &r));
  CHECK(r == IbL117Refuse::kFirst);
}

TEST_CASE("l117 L3 narrow reset set", "[l117]") {
  std::array<TexBindingL117, 32> b{};
  // 0: invalid: never reset.
  // 1: valid, texture fine: kept.
  b[1].valid = true;
  b[1].needs_unsigned = true;
  b[1].has_unsigned = true;
  // 2: valid, unsigned texture outdated: reset.
  b[2] = b[1];
  b[2].unsigned_outdated = true;
  // 3: separate signed, the signed version outdated: reset.
  b[3].valid = true;
  b[3].needs_signed = true;
  b[3].has_signed = true;
  b[3].signed_outdated = true;
  // 4: needs a texture that does not exist (failed creation): reset (retry).
  b[4].valid = true;
  b[4].needs_unsigned = true;
  // 5: an outdated texture it does not need (not bound): kept.
  b[5] = b[1];
  b[5].signed_outdated = true;
  // 31: valid, both versions fine: kept.
  b[31].valid = true;
  b[31].needs_unsigned = b[31].needs_signed = true;
  b[31].has_unsigned = b[31].has_signed = true;
  CHECK(TexValidMask(b.data(), b.size()) ==
        ((1u << 1) | (1u << 2) | (1u << 3) | (1u << 4) | (1u << 5) | (1u << 31)));
  CHECK(TexNarrowResetMask(b.data(), b.size()) == ((1u << 2) | (1u << 3) | (1u << 4)));
}

TEST_CASE("l117 L3 verify comparison", "[l117]") {
  TexBindingSnapshotL117 a;
  a.key_lo = 1;
  a.key_hi = 2;
  a.host_swizzle = 3;
  a.swizzled_signs = 4;
  a.texture = 5;
  a.texture_signed = 6;
  a.descriptor = 7;
  auto none = CompareTexBindingSnapshots(a, a);
  for (bool x : none) {
    CHECK_FALSE(x);
  }
  auto one = [&](auto mutate, TexL117Mismatch kind) {
    TexBindingSnapshotL117 b = a;
    mutate(b);
    const auto m = CompareTexBindingSnapshots(a, b);
    for (size_t k = 0; k < m.size(); ++k) {
      CHECK(m[k] == (k == size_t(kind)));
    }
  };
  one([](TexBindingSnapshotL117& b) { b.key_hi = 9; }, TexL117Mismatch::kKey);
  one([](TexBindingSnapshotL117& b) { b.host_swizzle = 9; }, TexL117Mismatch::kSwizzle);
  one([](TexBindingSnapshotL117& b) { b.swizzled_signs = 9; }, TexL117Mismatch::kSigns);
  one([](TexBindingSnapshotL117& b) { b.texture_signed = 9; }, TexL117Mismatch::kTexture);
  one([](TexBindingSnapshotL117& b) { b.descriptor = 9; }, TexL117Mismatch::kDescriptor);
}

TEST_CASE("l117 MCLA_CP_L117 lines", "[l117]") {
  CpL117Options o;
  o.cb_reuse_verify = true;
  o.tex_narrow = true;
  CHECK(FormatCpL117ConfigLine(o, 12) ==
        "MCLA_CP_L117 v=1 kind=config cb_reuse=0 cb_reuse_verify=1 ib_cache=0 ib_cache_verify=0 "
        "tex_narrow=1 tex_narrow_verify=0 frame=12");
  CpL117Counters a;
  CpL117Counters b;
  b.cb_uploads = {10, 20, 30, 40, 50};
  b.cb_considered = {1, 2, 3, 4, 5};
  b.cb_reused[size_t(CbL117Kind::kFetch)] = 4;
  b.cb_would[size_t(CbL117Kind::kFetch)] = 4;
  b.cb_verified[size_t(CbL117Kind::kSystem)] = 1;
  b.cb_mismatch[size_t(CbL117Kind::kBoolLoop)] = 2;
  b.cb_refuse[size_t(CbL117Refuse::kUsed)] = 1;
  b.cb_root_sets_saved = 3;
  b.ib_considered = 9;
  b.ib_skipped = 5;
  b.ib_would = 5;
  b.ib_refuse = {1, 3};
  b.tex.events = 2;
  b.tex.slots_valid = 8;
  b.tex.slots_outdated = 1;
  b.tex.kept = 7;
  b.tex.mismatch[size_t(TexL117Mismatch::kDescriptor)] = 1;
  a.cb_uploads = {5, 0, 0, 0, 60};  // a counter below the previous one prints 0
  CHECK(FormatCpL117Line("minute", 4, a, b, o) ==
        "MCLA_CP_L117 v=1 reason=minute seq=4 cb_reuse=0 cb_reuse_verify=1 ib_cache=0 "
        "ib_cache_verify=0 tex_narrow=1 tex_narrow_verify=0 cb_up=sys:5,vf:20,pf:30,bl:40,fe:0 "
        "cb_cons=sys:1,vf:2,pf:3,bl:4,fe:5 cb_reused=sys:0,vf:0,pf:0,bl:0,fe:4 "
        "cb_would=sys:0,vf:0,pf:0,bl:0,fe:4 cb_ver=sys:1,vf:0,pf:0,bl:0,fe:0 "
        "cb_mm=sys:0,vf:0,pf:0,bl:2,fe:0 cb_refuse=new:0,frame:0,empty:0,used:1 cb_root_saved=3 "
        "ib_cons=9 ib_skipped=5 ib_would=5 ib_ver=0 ib_mm=0 ib_refuse=first:1,changed:3 "
        "tex_events=2 tex_slots_valid=8 tex_slots_outdated=1 tex_kept=7 tex_ver=0 tex_dropped=0 "
        "tex_mm=key:0,swizzle:0,signs:0,texture:0,descriptor:1");
}
