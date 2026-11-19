/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l113 (KI-085) admission of the verify
 *              occlusion queries
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/verify_query_budget.h>

#include <cstdint>

using rex::graphics::FormatVerifyQueryFields;
using rex::graphics::VerifyQueryBudget;

TEST_CASE("verify queries: every candidate by default, the ring never wraps", "[l113]") {
  VerifyQueryBudget b;
  b.Configure(1, 0);
  for (uint32_t i = 0; i < 100; ++i) {
    CHECK(b.Request(1, i, 1024));
  }
  // A full ring (every slot allocated and not yet collected) refuses.
  CHECK_FALSE(b.Request(1, 1024, 1024));
  CHECK_FALSE(b.Request(1, 2000, 1024));
  CHECK(b.Request(1, 1023, 1024));
  CHECK(b.counters().granted == 101);
  CHECK(b.counters().ring == 2);
  CHECK(b.counters().candidates == 103);
}

TEST_CASE("verify queries: every Nth candidate", "[l113]") {
  VerifyQueryBudget b;
  b.Configure(4, 0);
  uint32_t granted = 0;
  for (uint32_t i = 0; i < 12; ++i) {
    if (b.Request(7, 0, 1024)) {
      ++granted;
      CHECK(i % 4 == 0);
    }
  }
  CHECK(granted == 3);
  CHECK(b.counters().sampled_out == 9);
  // 0 is clamped to 1, and a huge value to the maximum.
  b.Configure(0, 0);
  CHECK(b.every() == 1);
  b.Configure(1u << 30, 0);
  CHECK(b.every() == VerifyQueryBudget::kMaxEvery);
}

TEST_CASE("verify queries: the per-frame budget", "[l113]") {
  VerifyQueryBudget b;
  b.Configure(1, 2);
  CHECK(b.Request(10, 0, 1024));
  CHECK(b.Request(10, 1, 1024));
  CHECK_FALSE(b.Request(10, 2, 1024));
  CHECK_FALSE(b.Request(10, 2, 1024));
  CHECK(b.frame_used() == 2);
  // The next frame has its budget again.
  CHECK(b.Request(11, 2, 1024));
  CHECK(b.frame_used() == 1);
  const auto c = b.TakeCounters();
  CHECK(c.granted == 3);
  CHECK(c.budget == 2);
  CHECK(b.counters().candidates == 0);
  CHECK(FormatVerifyQueryFields("vq", b, c) ==
        " vq=every:1,budget:2,cand:5,granted:3,sampled_out:0,over_budget:2,ring_full:0");
}

TEST_CASE("verify queries: a race frame with the l112 load", "[l113]") {
  // pc/extent-verify2 in a race: about 28 bounded draws per frame. With the
  // light arm (every 4th, at most 16 per frame) a frame issues 7 queries.
  VerifyQueryBudget b;
  b.Configure(4, 16);
  uint32_t granted = 0;
  for (uint32_t i = 0; i < 28; ++i) {
    granted += b.Request(100, granted, 1024) ? 1 : 0;
  }
  CHECK(granted == 7);
  // The default budget (64) never limits that load.
  VerifyQueryBudget d;
  d.Configure(1, 64);
  granted = 0;
  for (uint32_t i = 0; i < 28; ++i) {
    granted += d.Request(100, granted, 1024) ? 1 : 0;
  }
  CHECK(granted == 28);
}
