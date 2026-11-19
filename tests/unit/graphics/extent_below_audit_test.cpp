/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l112 (KI-084) audit of the tile ranges the
 *              draw extent bound leaves with another owner; l113 the deferred
 *              claims that complete them
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/extent_below_audit.h>

#include <cstdint>
#include <string>
#include <vector>

namespace {

using rex::graphics::BelowChainExact;
using rex::graphics::BelowCompletion;
using rex::graphics::BelowDeferred;
using rex::graphics::BelowRead;
using rex::graphics::BelowResolveDetail;
using rex::graphics::ExtentBelowAudit;
using rex::graphics::FormatBelowEvent;
using rex::graphics::FormatBelowFields;
using rex::graphics::FormatBelowKey;
using rex::graphics::FormatBelowResolveEvent;
using rex::graphics::FormatBelowResolveTop;
using rex::graphics::FormatBelowTop;
using rex::graphics::FormatDeferredFields;
using rex::graphics::kBelowResolveReader;
using rex::graphics::MakeBelowKey;

// The l111 session keys (MCLA_GPU_SURF / MCLA_XFER of KI-084).
const uint32_t kC945 = MakeBelowKey(945, 2, 0, false, 0);  // minimap colour, 1x
const uint32_t kD945 = MakeBelowKey(945, 2, 2, true, 0);   // its 4x depth alias
const uint32_t kC961 = MakeBelowKey(961, 2, 0, false, 0);
const uint32_t kD961 = MakeBelowKey(961, 2, 2, true, 0);
const uint32_t kC977 = MakeBelowKey(977, 2, 0, false, 0);
const uint32_t kS = MakeBelowKey(0, 12, 2, true, 1);         // d1m4p12b0
const uint32_t kS1 = MakeBelowKey(0, 12, 0, true, 1);        // d1m1p12b0
const uint32_t kScene = MakeBelowKey(960, 24, 2, false, 3);  // c3m4p24b960

uint64_t Reads(const ExtentBelowAudit& a, BelowRead k) {
  return a.window().reads[size_t(k)];
}
uint64_t Tiles(const ExtentBelowAudit& a, BelowRead k) {
  return a.window().read_tiles[size_t(k)];
}
uint64_t Deferred(const ExtentBelowAudit& a, BelowDeferred k) {
  return a.window().deferred[size_t(k)];
}
uint64_t DeferredTiles(const ExtentBelowAudit& a, BelowDeferred k) {
  return a.window().deferred_tiles[size_t(k)];
}
uint64_t LiveTiles(const ExtentBelowAudit& a) {
  uint64_t tiles = 0;
  for (const auto& e : a.entries()) {
    tiles += e.second.end - e.second.start;
  }
  return tiles;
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
  // l113: a resolve reader with its source surface.
  CHECK(FormatBelowKey(kBelowResolveReader | kC977) == "res@c0m1p2b977");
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
  CHECK(a.size() == 1);  // a resolve removes nothing (an audit range)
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
  CHECK(LiveTiles(a) == (1200 - 1109) + (1985 - 1210));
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
  // Audit ranges are dropped, nothing is owed.
  CHECK(Deferred(b, BelowDeferred::kOverflow) == 0);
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
  // l113: the resolve-class signatures in their own table.
  CHECK(FormatBelowTop(a.window(), 12) == "transfer.c0m1p2b945>d1m4p12b0>c0m1p2b961:2:32");
  CHECK(FormatBelowResolveTop(a.window(), 16) == "resolve.c0m1p2b945>d1m4p12b0>res@b1100:1:2");
  auto events = a.TakeEvents();
  REQUIRE(events.size() == 2);
  CHECK(FormatBelowEvent(events[0]) ==
        "MCLA_XFER_BELOW_READ v=1 read=transfer clearer=c0m1p2b945 owner=d1m4p12b0 "
        "reader=c0m1p2b961 tiles=961+16 age=0");
  CHECK(a.TakeEvents().empty());
  auto resolve_events = a.TakeResolveEvents();
  REQUIRE(resolve_events.size() == 1);
  CHECK(FormatBelowResolveEvent(resolve_events[0]) ==
        "MCLA_XFER_BELOW_RES v=1 read=resolve clearer=c0m1p2b945 owner=d1m4p12b0 "
        "reader=res@b1100 tiles=1100+2 age=0 deferred=owed");
  const auto w = a.TakeWindow();
  CHECK(w.reads[size_t(BelowRead::kTransfer)] == 2);
  CHECK(a.window().reads[size_t(BelowRead::kTransfer)] == 0);
  CHECK(a.size() == 1);  // the ranges stay
  CHECK(FormatBelowTop(a.window(), 12) == "-");
  CHECK(FormatBelowResolveTop(a.window(), 16) == "-");
  a.Reset();
  CHECK(a.empty());
}

// ---------------------------------------------------------------------------
// M11 l113: the deferred claims
// ---------------------------------------------------------------------------

TEST_CASE("deferred claims: the exact-chain rule", "[l113]") {
  // K has A's kind: A -> K is the identity.
  CHECK(BelowChainExact(kC961, kC945, kS));
  // K has R's kind: K -> R is the identity (A -> R = A -> K).
  CHECK(BelowChainExact(kC945, kS, kC961));
  // Pitch and base do not matter.
  CHECK(BelowChainExact(MakeBelowKey(0, 4, 2, true, 1), kS, kD961) ==
        BelowChainExact(MakeBelowKey(100, 16, 2, true, 1), kS, kD961));
  // A format or MSAA change on both hops is lossy (conservative).
  CHECK_FALSE(BelowChainExact(kC945, kS, kD961));     // colour 1x between depth 4x formats
  CHECK_FALSE(BelowChainExact(kS, kS1, kD945));       // 4x depth 1 between 1x depth 1, 4x depth 0
  CHECK_FALSE(BelowChainExact(kS, kS1, kS1));         // the owner taking back: 1x -> 4x -> 1x
  CHECK_FALSE(BelowChainExact(kD945, kC945, kC945));  // depth between colour (owner class)
  CHECK(BelowChainExact(kS, MakeBelowKey(5, 3, 2, true, 1), kS1));  // same kind as the owner
}

TEST_CASE("deferred claims: a real range is completed before a resolve reads it", "[l113]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  a.Leave(961, 1008, kC945, kS, true, &c);
  CHECK(c.empty());
  REQUIRE(a.size() == 1);
  CHECK(a.entries().begin()->second.real);
  CHECK(a.HasReal());
  BelowResolveDetail detail;
  detail.valid = true;
  detail.source = kC977;
  detail.address = 0x1F0A0000;
  detail.length = 65536;
  detail.width = 128;
  detail.height = 128;
  detail.dest_format = 6;
  a.SetResolveDetail(detail);
  // The 977 minimap surface: 8 rows of 2 tiles, pitch 2 = [977, 993).
  a.OnResolve(977, 2, 8, 2, &c);
  a.ClearResolveDetail();
  REQUIRE(c.size() == 1);
  CHECK(c[0].clearer == kC945);
  CHECK(c[0].owner == kS);
  CHECK(c[0].start == 977);
  CHECK(c[0].end == 993);
  CHECK(c[0].cls == BelowDeferred::kResolve);
  CHECK(Deferred(a, BelowDeferred::kResolve) == 1);
  CHECK(DeferredTiles(a, BelowDeferred::kResolve) == 16);
  // The completed part converged: [961, 977) and [993, 1969) stay owed.
  REQUIRE(a.size() == 2);
  CHECK(LiveTiles(a) == 1008 - 16);
  // A second resolve of the same tiles reads nothing owed.
  c.clear();
  a.OnResolve(977, 2, 8, 2, &c);
  CHECK(c.empty());
  CHECK(Reads(a, BelowRead::kResolve) == 1);
  auto events = a.TakeResolveEvents();
  REQUIRE(events.size() == 1);
  CHECK(FormatBelowResolveEvent(events[0]) ==
        "MCLA_XFER_BELOW_RES v=1 read=resolve clearer=c0m1p2b945 owner=d1m4p12b0 "
        "reader=res@c0m1p2b977 tiles=977+16 age=0 deferred=done src=c0m1p2b977 "
        "addr=0x1F0A0000 len=65536 rect=0,0,128x128 dest_fmt=6");
  CHECK(FormatBelowResolveTop(a.window(), 16) ==
        "resolve.c0m1p2b945>d1m4p12b0>res@c0m1p2b977:1:16");
  // The same with an audit range (the verify): counted, nothing completed or removed.
  ExtentBelowAudit v;
  v.Leave(961, 1008, kC945, kS, false, &c);
  c.clear();
  v.OnResolve(977, 2, 8, 2, &c);
  CHECK(c.empty());
  CHECK(Deferred(v, BelowDeferred::kResolve) == 1);
  CHECK(v.size() == 1);
  CHECK_FALSE(v.HasReal());
}

TEST_CASE("deferred claims: lossy chains complete, exact chains keep the saving", "[l113]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  // K = the 1x minimap colour (c0m1), A = the scene depth (d1m4).
  a.Leave(1000, 400, kC945, kS, true, &c);
  // R = c0m1p2b961 has K's kind: A -> R directly, no completion.
  a.OnClaim(kC961, 1000, 50, false, &c);
  CHECK(c.empty());
  CHECK(Deferred(a, BelowDeferred::kExact) == 1);
  CHECK(DeferredTiles(a, BelowDeferred::kExact) == 50);
  // R = d0m4p2b961: colour 1x between depth 1 4x and depth 0 4x: complete A -> K
  // first (R then claims from K).
  a.OnClaim(kD961, 1100, 50, false, &c);
  REQUIRE(c.size() == 1);
  CHECK(c[0].clearer == kC945);
  CHECK(c[0].start == 1100);
  CHECK(c[0].end == 1150);
  CHECK(c[0].cls == BelowDeferred::kClaim);
  CHECK(Reads(a, BelowRead::kTransfer) == 2);
  // The owner taking tiles back: A -> K -> A (depth 4x through colour 1x).
  a.OnClaim(kS, 1200, 20, false, &c);
  REQUIRE(c.size() == 2);
  CHECK(c[1].start == 1200);
  CHECK(c[1].end == 1220);
  CHECK(Reads(a, BelowRead::kOwner) == 1);
  // The clearer itself: A -> K now equals A -> K at the bounded draw.
  a.OnClaim(kC945, 1300, 10, false, &c);
  CHECK(c.size() == 2);
  CHECK(Reads(a, BelowRead::kDraw) == 1);
  CHECK(Deferred(a, BelowDeferred::kClaim) == 2);
  CHECK(DeferredTiles(a, BelowDeferred::kClaim) == 70);
  // A resolve clear with a lossy chain also completes.
  a.OnClaim(kScene, 1350, 10, true, &c);
  REQUIRE(c.size() == 3);
  CHECK(Reads(a, BelowRead::kResolveClear) == 1);
  // What is left is still owed; the claimed parts are gone (a later claim of
  // them reads nothing).
  CHECK(LiveTiles(a) == 400 - 50 - 50 - 20 - 10 - 10);
  c.clear();
  a.OnClaim(kD961, 1100, 50, false, &c);
  CHECK(c.empty());
  // An audit range counts the same classes without completing.
  ExtentBelowAudit v;
  v.Leave(1000, 400, kC945, kS, false, &c);
  v.OnClaim(kD961, 1100, 50, false, &c);
  CHECK(c.empty());
  CHECK(Deferred(v, BelowDeferred::kClaim) == 1);
}

TEST_CASE("deferred claims: a newer leave over a real range of another clearer", "[l113]") {
  std::vector<BelowCompletion> c;
  // Lossy: K1 = c0m1 (from depth 4x), K2 = d0m4: A -> K1 is completed and the
  // new range is owed by K1 (A -> K1 -> K2 later, as without the bound).
  ExtentBelowAudit a;
  a.Leave(1000, 100, kC945, kS, true, &c);
  a.Leave(1050, 100, kD961, kS, true, &c);
  REQUIRE(c.size() == 1);
  CHECK(c[0].clearer == kC945);
  CHECK(c[0].start == 1050);
  CHECK(c[0].end == 1100);
  CHECK(c[0].cls == BelowDeferred::kLeave);
  CHECK(Deferred(a, BelowDeferred::kLeave) == 1);
  REQUIRE(a.size() == 3);
  auto it = a.entries().begin();
  CHECK(it->second.start == 1000);
  CHECK(it->second.clearer == kC945);
  CHECK(it->second.owner == kS);
  ++it;
  CHECK(it->second.start == 1050);
  CHECK(it->second.end == 1100);
  CHECK(it->second.clearer == kD961);
  CHECK(it->second.owner == kC945);
  ++it;
  CHECK(it->second.start == 1100);
  CHECK(it->second.end == 1150);
  CHECK(it->second.owner == kS);
  // Exact: K2 has K1's kind: one range owed by A, nothing completed.
  c.clear();
  ExtentBelowAudit b;
  b.Leave(1000, 100, kC945, kS, true, &c);
  b.Leave(1050, 100, kC961, kS, true, &c);
  CHECK(c.empty());
  REQUIRE(b.size() == 2);
  CHECK(b.entries().rbegin()->second.start == 1050);
  CHECK(b.entries().rbegin()->second.end == 1150);
  CHECK(b.entries().rbegin()->second.owner == kS);
  // The same clearer again: just renewed.
  b.Leave(1000, 150, kC961, kS, true, &c);
  CHECK(c.empty());
  CHECK(b.size() == 1);
}

TEST_CASE("deferred claims: capacity, flush, snapshot restore", "[l113]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  for (uint32_t i = 0; i < ExtentBelowAudit::kCapacity + 2; ++i) {
    a.Leave(i * 3, 1, kC945, kS, true, &c);
  }
  CHECK(a.size() == ExtentBelowAudit::kCapacity);
  REQUIRE(c.size() == 2);
  CHECK(c[0].start == 0);
  CHECK(c[1].start == 3);
  CHECK(c[0].cls == BelowDeferred::kOverflow);
  CHECK(Deferred(a, BelowDeferred::kOverflow) == 2);
  // Snapshot restore: nothing owed any more.
  a.Restore();
  CHECK(a.empty());
  CHECK(Deferred(a, BelowDeferred::kRestore) == ExtentBelowAudit::kCapacity);
  // A full dump: every real range completed, audit ranges stay.
  c.clear();
  ExtentBelowAudit b;
  b.Leave(100, 10, kC945, kS, true, &c);
  b.Leave(200, 10, kC961, kS, true, &c);
  b.Leave(300, 10, kC977, kS, false, &c);
  b.CompleteAll(&c);
  REQUIRE(c.size() == 2);
  CHECK(c[0].cls == BelowDeferred::kFlush);
  CHECK(c[1].start == 200);
  CHECK(b.size() == 1);
  CHECK_FALSE(b.HasReal());
  uint32_t clearers = 0;
  b.ForEachRealClearer([&](uint32_t) { ++clearers; });
  CHECK(clearers == 0);
  b.NoteMissing(7);
  b.NoteDeferredXfers(3);
  CHECK(FormatDeferredFields(b.window(), true) ==
        " deferred=on:1,resolve:0,claim:0,exact:0,leave:0,overflow:0,flush:2,restore:0,"
        "missing:1,would_claim:0,would_leave:0,xfers:3,mode:2 deferred_tiles=resolve:0,claim:0,"
        "exact:0,leave:0,overflow:0,flush:20,restore:0,missing:7,would_claim:0,would_leave:0");
}

TEST_CASE("deferred claims: resolve-class signatures and events are kept apart", "[l113]") {
  ExtentBelowAudit a;
  // 80 distinct transfer signatures and 40 claim events fill the claim tables.
  for (uint32_t i = 0; i < 80; ++i) {
    a.Leave(i * 10, 10, kC945, kS);
    a.OnClaim(MakeBelowKey(i, 1, 0, false, 2), i * 10, 10, false);
  }
  CHECK(a.window().sigs.size() == ExtentBelowAudit::kSigCapacity);
  CHECK(a.window().sig_overflow == 80 - ExtentBelowAudit::kSigCapacity);
  // A resolve after them is still named.
  a.Leave(1500, 16, kC945, kS);
  a.OnResolve(1500, 2, 8, 2);
  CHECK(FormatBelowResolveTop(a.window(), 16) == "resolve.c0m1p2b945>d1m4p12b0>res@b1500:1:16");
  CHECK(a.TakeEvents().size() == ExtentBelowAudit::kEventCapacity);
  CHECK(a.TakeResolveEvents().size() == 1);
}

// ---------------------------------------------------------------------------
// M11 l114: the resolve-only mode (d3d12_draw_extent_deferred_mode 1)
// ---------------------------------------------------------------------------

TEST_CASE("resolve-only: a resolve completes, a lossy later claim does not", "[l114]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  // K = c0m1p2b945 (1x colour) leaving the scene depth d1m4p12b0 (A).
  a.Leave(1000, 400, kC945, kS, true, &c, false);
  REQUIRE(a.size() == 1);
  CHECK(a.entries().begin()->second.real);
  CHECK_FALSE(a.entries().begin()->second.exact);
  // A lossy transfer claim (d0m4p2b961): the direct path, counted would_claim;
  // the claimed part ends the range as before.
  a.OnClaim(kD961, 1100, 50, false, &c);
  CHECK(c.empty());
  CHECK(Deferred(a, BelowDeferred::kWouldClaim) == 1);
  CHECK(DeferredTiles(a, BelowDeferred::kWouldClaim) == 50);
  CHECK(Deferred(a, BelowDeferred::kClaim) == 0);
  CHECK(Reads(a, BelowRead::kTransfer) == 1);
  // The owner taking tiles back through another sample count: direct too.
  a.OnClaim(kS, 1200, 20, false, &c);
  CHECK(c.empty());
  CHECK(Deferred(a, BelowDeferred::kWouldClaim) == 2);
  CHECK(DeferredTiles(a, BelowDeferred::kWouldClaim) == 70);
  // An exact claim is counted exact in every mode.
  a.OnClaim(kC961, 1000, 50, false, &c);
  CHECK(c.empty());
  CHECK(Deferred(a, BelowDeferred::kExact) == 1);
  CHECK(LiveTiles(a) == 400 - 50 - 20 - 50);
  // A resolve clear with a lossy chain is completed (it reads the tiles).
  a.OnClaim(kScene, 1350, 10, true, &c);
  REQUIRE(c.size() == 1);
  CHECK(c[0].cls == BelowDeferred::kClaim);
  CHECK(c[0].start == 1350);
  CHECK(Deferred(a, BelowDeferred::kClaim) == 1);
  // A resolve copy is completed.
  c.clear();
  a.OnResolve(1300, 2, 8, 2, &c);
  REQUIRE(c.size() == 1);
  CHECK(c[0].cls == BelowDeferred::kResolve);
  CHECK(c[0].start == 1300);
  CHECK(c[0].end == 1316);
  CHECK(Deferred(a, BelowDeferred::kResolve) == 1);
  auto events = a.TakeResolveEvents();
  REQUIRE(events.size() == 2);
  CHECK(FormatBelowResolveEvent(events[1]).find("deferred=done") != std::string::npos);
}

TEST_CASE("resolve-only: a newer leave keeps the direct path", "[l114]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  a.Leave(1000, 100, kC945, kS, true, &c, false);
  // K2 = d0m4p2b961 over K1's range: lossy, but not completed (would_leave);
  // the new range is owed by K2 from A.
  a.Leave(1050, 100, kD961, kS, true, &c, false);
  CHECK(c.empty());
  CHECK(Deferred(a, BelowDeferred::kWouldLeave) == 1);
  CHECK(DeferredTiles(a, BelowDeferred::kWouldLeave) == 50);
  CHECK(Deferred(a, BelowDeferred::kLeave) == 0);
  REQUIRE(a.size() == 2);
  CHECK(a.entries().rbegin()->second.start == 1050);
  CHECK(a.entries().rbegin()->second.end == 1150);
  CHECK(a.entries().rbegin()->second.owner == kS);
  CHECK(a.entries().rbegin()->second.clearer == kD961);
  // A resolve of that range completes A -> K2.
  a.OnResolve(1060, 4, 1, 4, &c);
  REQUIRE(c.size() == 1);
  CHECK(c[0].clearer == kD961);
  CHECK(c[0].owner == kS);
}

TEST_CASE("resolve-only: the line carries the mode and the would counters", "[l114]") {
  std::vector<BelowCompletion> c;
  ExtentBelowAudit a;
  a.Leave(1000, 100, kC945, kS, true, &c, false);
  a.OnClaim(kD961, 1000, 10, false, &c);
  a.Leave(1050, 100, kD961, kS, true, &c, false);
  CHECK(FormatDeferredFields(a.window(), true, 1) ==
        " deferred=on:1,resolve:0,claim:0,exact:0,leave:0,overflow:0,flush:0,restore:0,"
        "missing:0,would_claim:1,would_leave:1,xfers:0,mode:1 deferred_tiles=resolve:0,"
        "claim:0,exact:0,leave:0,overflow:0,flush:0,restore:0,missing:0,would_claim:10,"
        "would_leave:50");
  // The exact mode completes the same lossy claim (l113 behaviour kept).
  ExtentBelowAudit x;
  x.Leave(1000, 100, kC945, kS, true, &c);
  x.OnClaim(kD961, 1000, 10, false, &c);
  REQUIRE(c.size() == 1);
  CHECK(Deferred(x, BelowDeferred::kClaim) == 1);
  CHECK(Deferred(x, BelowDeferred::kWouldClaim) == 0);
}
