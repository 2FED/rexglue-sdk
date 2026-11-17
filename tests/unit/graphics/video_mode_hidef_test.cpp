/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l107 video_mode_force_hidef and the resolve
 *              half-pixel fill at tile boundaries
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/draw.h>
#include <rex/graphics/video_mode_util.h>

using rex::graphics::draw_util::ResolveFillHalfPixelOffset;
using rex::graphics::video_mode_util::DeriveVideoMode;

TEST_CASE("l107 video mode: HiDef derivation and video_mode_force_hidef", "[l107]") {
  // 960x540 (the launcher's 1080p mode at 2x2 draw scale) is SD without the
  // switch; 1280x720 and 1920x1080 are HiDef.
  auto sd = DeriveVideoMode(960, 540, false);
  REQUIRE_FALSE(sd.is_hi_def);
  REQUIRE(sd.is_widescreen);
  REQUIRE(sd.flags == 0x1);
  auto forced = DeriveVideoMode(960, 540, true);
  REQUIRE(forced.is_hi_def);
  REQUIRE(forced.is_widescreen);
  REQUIRE(forced.flags == 0x3);
  REQUIRE(DeriveVideoMode(1280, 720, false).is_hi_def);
  REQUIRE(DeriveVideoMode(1280, 720, false).flags == 0x3);
  REQUIRE(DeriveVideoMode(1920, 1080, false).flags == 0x7);
  REQUIRE(DeriveVideoMode(1024, 600, false).flags == 0x3);
  REQUIRE_FALSE(DeriveVideoMode(1024, 600, false).is_hi_def);
  auto four_three = DeriveVideoMode(640, 480, true);
  REQUIRE(four_three.is_widescreen);  // 640 * 3 >= 480 * 4 (the existing rule)
  REQUIRE(DeriveVideoMode(640, 481, false).is_widescreen == false);
}

TEST_CASE("l107 resolve fill: suppressed only at a window offset with the switch", "[l107]") {
  bool suppressed = true;
  // Default (switch off): the fill applies as before, also at an offset.
  REQUIRE(ResolveFillHalfPixelOffset(true, true, true, true, false, 0, -320, suppressed));
  REQUIRE_FALSE(suppressed);
  // Switch on: tile 1 at (0, 0) keeps the fill, tile 2 at (0, -320) does not.
  REQUIRE(ResolveFillHalfPixelOffset(true, true, true, true, true, 0, 0, suppressed));
  REQUIRE_FALSE(suppressed);
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(true, true, true, true, true, 0, -320, suppressed));
  REQUIRE(suppressed);
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(true, true, true, true, true, 16, 0, suppressed));
  REQUIRE(suppressed);
  // No fill anyway: not suppressed.
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(false, true, true, true, true, 0, -320, suppressed));
  REQUIRE_FALSE(suppressed);
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(true, false, true, true, true, 0, -320, suppressed));
  REQUIRE_FALSE(suppressed);
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(true, true, false, true, true, 0, -320, suppressed));
  REQUIRE_FALSE(ResolveFillHalfPixelOffset(true, true, true, false, true, 0, -320, suppressed));
  REQUIRE_FALSE(suppressed);
}
