/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l118 vertex-slot skip validation
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/vb_slot_check.h>

#include <cstdint>
#include <random>
#include <string>
#include <vector>

namespace {

using rex::graphics::DecideVbSkip;
using rex::graphics::FormatVbConfigLine;
using rex::graphics::FormatVbLine;
using rex::graphics::FormatVbStaleLine;
using rex::graphics::IsPageRangeValidInBitmap;
using rex::graphics::VbSkipKind;
using rex::graphics::VbSlotCounters;

constexpr uint32_t kPageLog2 = 12;  // 4 KiB pages
constexpr uint32_t kPages = 64 * 8;

struct Bitmap {
  std::vector<uint64_t> words = std::vector<uint64_t>(kPages / 64, UINT64_MAX);
  void Clear(uint32_t page) { words[page >> 6] &= ~(uint64_t(1) << (page & 63)); }
  bool Page(uint32_t page) const { return (words[page >> 6] >> (page & 63)) & 1; }
  // The reference: every page of the range, one by one.
  bool Reference(uint32_t start, uint32_t length) const {
    if (!length) {
      return true;
    }
    for (uint32_t p = start >> kPageLog2; p <= (start + length - 1) >> kPageLog2; ++p) {
      if (!Page(p)) {
        return false;
      }
    }
    return true;
  }
  bool Check(uint32_t start, uint32_t length) const {
    return IsPageRangeValidInBitmap(words.data(), kPageLog2, start, length);
  }
};

}  // namespace

TEST_CASE("l118 valid bitmap: partial first and last pages", "[l118]") {
  Bitmap b;
  CHECK(b.Check(0, 0));
  CHECK(b.Check(123, 1));
  CHECK(b.Check(0, kPages << kPageLog2));
  b.Clear(5);
  // The range touches page 5 only by its last byte / its first byte.
  CHECK(!b.Check((5 << kPageLog2) - 10, 11));
  CHECK(b.Check((5 << kPageLog2) - 10, 10));
  CHECK(!b.Check((6 << kPageLog2) - 1, 2));
  CHECK(b.Check(6 << kPageLog2, 100));
  // Inside page 5 only.
  CHECK(!b.Check((5 << kPageLog2) + 100, 1));
  // An empty range in an invalid page is valid (nothing to read).
  CHECK(b.Check((5 << kPageLog2) + 100, 0));
}

TEST_CASE("l118 valid bitmap: ranges crossing 64-page words", "[l118]") {
  Bitmap b;
  b.Clear(64);                                       // the first page of word 1
  CHECK(!b.Check(63 << kPageLog2, 2 << kPageLog2));  // pages 63..64
  CHECK(b.Check(0, 64 << kPageLog2));                // pages 0..63
  CHECK(b.Check(65 << kPageLog2, 63 << kPageLog2));  // pages 65..127
  b = Bitmap();
  b.Clear(127);                                         // the last page of word 1
  CHECK(!b.Check(100 << kPageLog2, 100 << kPageLog2));  // pages 100..199
  CHECK(b.Check(128 << kPageLog2, 200 << kPageLog2));   // pages 128..327
  CHECK(b.Check(0, 127 << kPageLog2));                  // pages 0..126
  // A range ending exactly at a word end (last page & 63 == 63).
  CHECK(b.Check(64 << kPageLog2, 63 << kPageLog2));
  CHECK(!b.Check(64 << kPageLog2, 64 << kPageLog2));
}

TEST_CASE("l118 valid bitmap against a page-by-page reference", "[l118]") {
  std::mt19937 rng(118);
  for (int round = 0; round < 200; ++round) {
    Bitmap b;
    const int clears = int(rng() % 6);
    for (int i = 0; i < clears; ++i) {
      b.Clear(rng() % kPages);
    }
    for (int n = 0; n < 200; ++n) {
      const uint32_t start = rng() % (kPages << kPageLog2);
      const uint32_t room = (kPages << kPageLog2) - start;
      const uint32_t length = rng() % 3 == 0 ? rng() % 64 : rng() % (room < 400000 ? room : 400000);
      CHECK(b.Check(start, length) == b.Reference(start, length));
    }
  }
}

TEST_CASE("l118 vertex slot skip decision and counters", "[l118]") {
  VbSlotCounters c;
  // Valid: both skips happen with and without the validation.
  CHECK(DecideVbSkip(VbSkipKind::kInSync, true, true, c));
  CHECK(DecideVbSkip(VbSkipKind::kSame, true, false, c));
  CHECK(c.insync_skip == 1);
  CHECK(c.same_skip == 1);
  CHECK(c.insync_skip_invalid == 0);
  CHECK(c.same_skip_invalid == 0);
  // Invalid with the validation (the default): no skip, counted as invalid.
  CHECK(!DecideVbSkip(VbSkipKind::kInSync, false, true, c));
  CHECK(!DecideVbSkip(VbSkipKind::kSame, false, true, c));
  CHECK(c.insync_skip == 1);
  CHECK(c.same_skip == 1);
  CHECK(c.insync_skip_invalid == 1);
  CHECK(c.same_skip_invalid == 1);
  // Invalid without it (the old behaviour): the stale skip happens.
  CHECK(DecideVbSkip(VbSkipKind::kSame, false, false, c));
  CHECK(c.same_skip == 2);
  CHECK(c.same_skip_invalid == 2);
}

TEST_CASE("l118 MCLA_VB lines", "[l118]") {
  CHECK(FormatVbConfigLine(true, 7) == "MCLA_VB v=1 kind=config validate=1 frame=7");
  VbSlotCounters p, c;
  c.slots = 100;
  c.insync_skip = 50;
  c.same_skip = 30;
  c.insync_skip_invalid = 2;
  c.same_skip_invalid = 3;
  c.requests = 25;
  p.slots = 40;
  p.requests = 30;  // goes back: 0
  CHECK(FormatVbLine("minute", 4, p, c, true) ==
        "MCLA_VB v=1 reason=minute seq=4 validate=1 vb_slots=60 vb_insync_skip=50 "
        "vb_same_skip=30 vb_insync_skip_invalid=2 vb_same_skip_invalid=3 vb_requests=0");
  CHECK(FormatVbStaleLine(3, 0x1A2B3C40, 4096, VbSkipKind::kSame, false, 900, 12345) ==
        "MCLA_VB_STALE v=1 slot=3 addr=0x1A2B3C40 size=4096 kind=same validate=0 frame=900 "
        "draw=12345");
  CHECK(FormatVbStaleLine(0, 0, 4, VbSkipKind::kInSync, true, 1, 2).find("kind=insync") !=
        std::string::npos);
}
