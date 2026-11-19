/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l114 the 1x <-> 4x sample addressing of the
 *              ownership transfers (the MSAA-hop question of KI-084)
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/transfer_sample_map.h>

#include <cstdint>
#include <vector>

using rex::graphics::TransferSource1xFor4x;
using rex::graphics::TransferSource4xFor1x;

TEST_CASE("transfer sample map: 1x <-> 4x is a bijection and round-trips", "[l114]") {
  for (uint32_t scale = 1; scale <= 3; ++scale) {
    // A 32bpp tile: 80x16 samples; at 1x 80x16 pixels, at 4x 40x8 pixels of
    // 4 samples; times the resolution scale.
    const uint32_t w1 = 80 * scale, h1 = 16 * scale;
    const uint32_t w4 = 40 * scale, h4 = 8 * scale;
    std::vector<uint8_t> hit4(size_t(w4) * h4 * 4, 0);
    for (uint32_t y = 0; y < h1; ++y) {
      for (uint32_t x = 0; x < w1; ++x) {
        const auto s = TransferSource4xFor1x(x, y);
        REQUIRE(s.x < w4);
        REQUIRE(s.y < h4);
        REQUIRE(s.sample < 4);
        ++hit4[(size_t(s.y) * w4 + s.x) * 4 + s.sample];
        // 1x -> 4x -> 1x.
        const auto back = TransferSource1xFor4x(s.x, s.y, s.sample);
        CHECK(back.x == x);
        CHECK(back.y == y);
      }
    }
    for (const uint8_t n : hit4) {
      CHECK(n == 1);  // every 4x sample is the source of exactly one 1x pixel
    }
    std::vector<uint8_t> hit1(size_t(w1) * h1, 0);
    for (uint32_t y = 0; y < h4; ++y) {
      for (uint32_t x = 0; x < w4; ++x) {
        for (uint32_t sample = 0; sample < 4; ++sample) {
          const auto p = TransferSource1xFor4x(x, y, sample);
          REQUIRE(p.x < w1);
          REQUIRE(p.y < h1);
          ++hit1[size_t(p.y) * w1 + p.x];
          // 4x -> 1x -> 4x.
          const auto back = TransferSource4xFor1x(p.x, p.y);
          CHECK(back.x == x);
          CHECK(back.y == y);
          CHECK(back.sample == sample);
        }
      }
    }
    for (const uint8_t n : hit1) {
      CHECK(n == 1);
    }
  }
}
