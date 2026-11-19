/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l112 (KI-084) audit of the tile ranges the
 *              draw extent bound leaves with another owner
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/extent_below_audit.h>

#include <cstdint>
#include <string>

namespace {

using rex::graphics::BelowRead;
using rex::graphics::ExtentBelowAudit;
using rex::graphics::FormatBelowEvent;
using rex::graphics::FormatBelowFields;
using rex::graphics::FormatBelowKey;
using rex::graphics::FormatBelowTop;
using rex::graphics::kBelowResolveReader;
using rex::graphics::MakeBelowKey;

// The l111 session keys (MCLA_GPU_SURF / MCLA_XFER of KI-084).
const uint32_t kC945 = MakeBelowKey(945, 2, 0, false, 0);  // minimap colour, 1x
const uint32_t kD945 = MakeBelowKey(945, 2, 2, true, 0);   // its 4x depth alias
const uint32_t kC961 = MakeBelowKey(961, 2, 0, false, 0);
const uint32_t kD961 = MakeBelowKey(961, 2, 2, true, 0);
const uint32_t kS = MakeBelowKey(0, 12, 2, true, 1);         // d1m4p12b0
const uint32_t kScene = MakeBelowKey(960, 24, 2, false, 3);  // c3m4p24b960

uint64_t Reads(const ExtentBelowAudit& a, BelowRead k) {
  return a.window().reads[size_t(k)];
}
uint64_t Tiles(const ExtentBelowAudit& a, BelowRead k) {
  return a.window().read_tiles[size_t(k)];
}

}  // namespace

TEST_CASE("below audit: keys as in MCLA_XFER signatures", "[l112]") {
  CHECK(FormatBelowKey(kC945) == "c0m1p2b945");
  CHECK(FormatBelowKey(kD945) == "d0m4p2b945");
  CHECK(FormatBelowKey(kS) == "d1m4p12b0");
  CHECK(FormatBelowKey(kScene) == "c3m4p24b960");
  CHECK(FormatBelowKey(0) == "-");
  CHECK(FormatBelowKey(kBelowResolveReader | 977) == "res@b977");
  CHECK(FormatBelowKey(MakeBelowKey(1008, 12, 1, false, 3)) == "c3m2p12b1008");
}

TEST_CASE("below audit: the minimap clears leave the EDRAM tail", "[l112]") {
  // Without the bound the 1x minimap clear at 945 (pitch 2) claimed 1024 tiles
  // (8192 rows, the scissor), [945, 1969), from the scene depth; with it 16.
  ExtentBelowAudit a;
  a.Leave(945 + 16, 1024 - 16, kC945, kS);
  REQUIRE(a.size() == 1);
  CHECK(a.window().left == 1);
  CHECK(a.window().left_tiles == 1008);
  // The 4x depth alias at the same base claims only the cleared tiles: no read.
  a.OnClaim(kD945, 945, 16, false);
  CHECK(Reads(a, BelowRead::kTransfer) == 0);
  // The next minimap surface claims [961, 977): with the bound it gets the
  // scene depth's tiles directly; without it they came via C945 and D945.
  a.OnClaim(kC961, 961, 16, false);
  CHECK(Reads(a, BelowRead::kTransfer) == 1);
  CHECK(Tiles(a, BelowRead::kTransfer) == 16);
  REQUIRE(a.size() == 1);
  CHECK(a.entries().begin()->second.start == 977);
  // Its own bounded clear leaves [977, 1985) with... C945's range there is
  // replaced (a newer leave over the same tiles).
  a.Leave(977, 1008, kC961, kS);
  CHECK(a.size() == 1);
  CHECK(a.entries().begin()->second.clearer == kC961);
  // A resolve of the 1x surface at 977 (rows of 2 tiles, 8 rows) reads them.
  a.OnResolve(977, 2, 8, 2);
  CHECK(Reads(a, BelowRead::kResolve) == 1);
  CHECK(Tiles(a, BelowRead::kResolve) == 16);
  CHECK(a.size() == 1);  // a resolve removes nothing
  // The clearer drawing below its bound later.
  a.OnClaim(kC961, 977, 32, false);
  CHECK(Reads(a, BelowRead::kDraw) == 1);
  CHECK(Tiles(a, BelowRead::kDraw) == 32);
  // The owner taking its tiles back.
  a.OnClaim(kS, 1009, 100, false);
  CHECK(Reads(a, BelowRead::kOwner) == 1);
  // A resolve clear.
  a.OnClaim(kScene, 1200, 10, true);
  CHECK(Reads(a, BelowRead::kResolveClear) == 1);
  CHECK(Tiles(a, BelowRead::kResolveClear) == 10);
  // Remaining: [1109, 1200) and [1210, 1985).
  REQUIRE(a.size() == 2);
  uint64_t tiles = 0;
  for (const auto& e : a.entries()) {
    tiles += e.second.end - e.second.start;
  }
  CHECK(tiles == (1200 - 1109) + (1985 - 1210));
}

TEST_CASE("below audit: ignored leaves, wrap, capacity", "[l112]") {
  ExtentBelowAudit a;
  a.Leave(100, 10, kC945, kC945);  // already the clearer's
  a.Leave(100, 10, kC945, 0);      // never owned
  a.Leave(100, 0, kC945, kS);
  CHECK(a.empty());
  a.OnClaim(kC961, 0, 2048, false);
  CHECK(Reads(a, BelowRead::kTransfer) == 0);
  // EDRAM wrap: [2040, 2048) and [0, 8).
  a.Leave(2040, 16, kC945, kS);
  REQUIRE(a.size() == 2);
  a.OnClaim(kD961, 2046, 6, false);  // [2046, 2048) and [0, 4)
  CHECK(Reads(a, BelowRead::kTransfer) == 2);
  CHECK(Tiles(a, BelowRead::kTransfer) == 6);
  // Resolve spanning the wrap counts each range once.
  a.OnResolve(2044, 8, 2, 8);  // rows [2044, 2052) and [2052, 2060) wrapped
  CHECK(Reads(a, BelowRead::kResolve) == 2);
  CHECK(Tiles(a, BelowRead::kResolve) == 2 + 4);
  // Capacity: the oldest ranges go first.
  ExtentBelowAudit b;
  for (uint32_t i = 0; i < ExtentBelowAudit::kCapacity + 3; ++i) {
    b.Leave(i * 3, 1, kC945, kS);
  }
  CHECK(b.size() == ExtentBelowAudit::kCapacity);
  CHECK(b.window().overflow == 3);
  CHECK(b.entries().begin()->second.start == 9);
}

TEST_CASE("below audit: window, top and event lines", "[l112]") {
  ExtentBelowAudit a;
  a.Leave(961, 1008, kC945, kS);
  a.OnClaim(kC961, 961, 16, false);
  a.OnClaim(kC961, 977, 16, false);
  a.OnResolve(1100, 2, 1, 2);
  const std::string fields = FormatBelowFields(a.window(), a.size());
  CHECK(fields ==
        " below=left:1,tiles:1008,live:1,overflow:0 "
        "below_read=draw:0,owner:0,transfer:2,rclear:0,resolve:1 "
        "below_tiles=draw:0,owner:0,transfer:32,rclear:0,resolve:2");
  CHECK(FormatBelowTop(a.window(), 12) ==
        "transfer.c0m1p2b945>d1m4p12b0>c0m1p2b961:2:32|"
        "resolve.c0m1p2b945>d1m4p12b0>res@b1100:1:2");
  auto events = a.TakeEvents();
  REQUIRE(events.size() == 3);
  CHECK(FormatBelowEvent(events[0]) ==
        "MCLA_XFER_BELOW_READ v=1 read=transfer clearer=c0m1p2b945 owner=d1m4p12b0 "
        "reader=c0m1p2b961 tiles=961+16 age=0");
  CHECK(a.TakeEvents().empty());
  const auto w = a.TakeWindow();
  CHECK(w.reads[size_t(BelowRead::kTransfer)] == 2);
  CHECK(a.window().reads[size_t(BelowRead::kTransfer)] == 0);
  CHECK(a.size() == 1);  // the ranges stay
  CHECK(FormatBelowTop(a.window(), 12) == "-");
  a.Reset();
  CHECK(a.empty());
}
