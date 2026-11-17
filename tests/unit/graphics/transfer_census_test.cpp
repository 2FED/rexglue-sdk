/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l107 ownership-transfer census and stencil
 *              transfer pruning
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/transfer_census.h>

#include <array>
#include <cstdint>
#include <string>

namespace {

using rex::graphics::ClassifyXferCause;
using rex::graphics::FormatXferLine;
using rex::graphics::FormatXferRtDesc;
using rex::graphics::FormatXferSignature;
using rex::graphics::PlanStencilTransfer;
using rex::graphics::StencilTransferPlan;
using rex::graphics::StencilUniformState;
using rex::graphics::StencilVerifyExpected;
using rex::graphics::XferCause;
using rex::graphics::XferCensus;
using rex::graphics::XferDrawTrigger;
using rex::graphics::XferLineOptions;
using rex::graphics::XferRecord;
using rex::graphics::XferRect;
using rex::graphics::XferRectClip;
using rex::graphics::XferRectContains;
using rex::graphics::XferRoundTripTracker;
using rex::graphics::XferRtDesc;
using rex::graphics::XferSignatureKey;
using rex::graphics::XferSigStats;
using rex::graphics::XferTrigger;
using rex::graphics::XferVerifyCounters;

bool Contains(const std::string& haystack, const std::string& needle) {
  return haystack.find(needle) != std::string::npos;
}

XferRtDesc Desc(uint32_t base, uint32_t pitch, uint32_t msaa, uint32_t depth, uint32_t format) {
  XferRtDesc d;
  d.base_tiles = base;
  d.pitch_tiles_at_32bpp = pitch;
  d.msaa_log2 = msaa;
  d.is_depth = depth;
  d.format = format;
  return d;
}

XferRect Rect(uint32_t x, uint32_t y, uint32_t w, uint32_t h) {
  XferRect r;
  r.x = x;
  r.y = y;
  r.width = w;
  r.height = h;
  return r;
}

}  // namespace

TEST_CASE("l107 census: key packing and cause classification", "[l107]") {
  const XferRtDesc d = Desc(1200, 48, 2, 1, 1);
  REQUIRE(XferRtDesc::Unpack(d.Pack()).base_tiles == 1200);
  REQUIRE(XferRtDesc::Unpack(d.Pack()).pitch_tiles_at_32bpp == 48);
  REQUIRE(XferRtDesc::Unpack(d.Pack()).msaa_log2 == 2);
  REQUIRE(XferRtDesc::Unpack(d.Pack()).is_depth == 1);
  REQUIRE(XferRtDesc::Unpack(d.Pack()).format == 1);
  REQUIRE(d.Pack() < (1u << 26));
  REQUIRE(FormatXferRtDesc(d) == "d1m4p48b1200");

  // The first difference in the order colour/depth, pitch, MSAA, format, base.
  REQUIRE(ClassifyXferCause(Desc(0, 48, 2, 1, 0), Desc(0, 48, 2, 0, 0)) == XferCause::kReinterpret);
  REQUIRE(ClassifyXferCause(Desc(0, 48, 2, 0, 0), Desc(0, 24, 1, 0, 6)) == XferCause::kPitch);
  REQUIRE(ClassifyXferCause(Desc(0, 48, 1, 0, 0), Desc(0, 48, 2, 0, 6)) == XferCause::kMsaa);
  REQUIRE(ClassifyXferCause(Desc(0, 48, 2, 1, 0), Desc(0, 48, 2, 1, 1)) == XferCause::kFormat);
  REQUIRE(ClassifyXferCause(Desc(0, 48, 2, 0, 0), Desc(10, 48, 2, 0, 0)) == XferCause::kBase);
  REQUIRE(ClassifyXferCause(Desc(0, 48, 2, 0, 0), Desc(0, 48, 2, 0, 0)) == XferCause::kSame);

  REQUIRE(XferDrawTrigger(false, 4000, 960) == XferTrigger::kDraw);
  REQUIRE(XferDrawTrigger(true, 960, 960) == XferTrigger::kRectFull);
  REQUIRE(XferDrawTrigger(true, 959, 960) == XferTrigger::kRect);
}

TEST_CASE("l107 rectangles: containment and clipping", "[l107]") {
  const XferRect outer = Rect(0, 0, 960, 544);
  REQUIRE(XferRectContains(outer, Rect(0, 0, 960, 544)));
  REQUIRE(XferRectContains(outer, Rect(80, 16, 80, 16)));
  REQUIRE_FALSE(XferRectContains(outer, Rect(900, 0, 80, 16)));
  REQUIRE_FALSE(XferRectContains(outer, Rect(0, 540, 80, 16)));
  REQUIRE_FALSE(XferRectContains(Rect(80, 0, 80, 16), Rect(0, 0, 80, 16)));
  // Empty rectangles are trivially contained.
  REQUIRE(XferRectContains(Rect(0, 0, 0, 0), Rect(5, 5, 0, 7)));
  const XferRect c = XferRectClip(Rect(900, 500, 200, 100), 960, 544);
  REQUIRE(c.x == 900);
  REQUIRE(c.y == 500);
  REQUIRE(c.width == 60);
  REQUIRE(c.height == 44);
  const XferRect outside = XferRectClip(Rect(2000, 0, 10, 10), 960, 544);
  REQUIRE(outside.width == 0);
}

TEST_CASE("l107 uniform stencil: state machine and invalidation", "[l107]") {
  StencilUniformState s;
  REQUIRE_FALSE(s.IsValid(1));
  s.OnClear(Rect(0, 0, 960, 544), 0x80, 1);
  REQUIRE(s.IsValid(1));
  REQUIRE(s.dirty_bits == 0);
  // A new epoch (EDRAM snapshot restore) drops it.
  REQUIRE_FALSE(s.IsValid(2));
  // Draws accumulate the bits they may write.
  s.OnStencilDraw(0x01);
  s.OnStencilDraw(0x04);
  REQUIRE(s.dirty_bits == 0x05);
  REQUIRE(s.IsValid(1));
  // A transfer into the render target drops the state.
  s.Invalidate();
  REQUIRE_FALSE(s.IsValid(1));
  // A new clear replaces it and resets the dirty bits.
  s.OnClear(Rect(0, 0, 80, 16), 0, 1);
  REQUIRE(s.IsValid(1));
  REQUIRE(s.dirty_bits == 0);
  // An empty clear is not a uniform region.
  s.OnClear(Rect(0, 0, 0, 16), 0, 1);
  REQUIRE_FALSE(s.IsValid(1));
}

TEST_CASE("l107 uniform stencil: transfer plans", "[l107]") {
  StencilUniformState s;
  const std::array<XferRect, 2> inside = {Rect(0, 0, 960, 32), Rect(0, 32, 480, 16)};
  const std::array<XferRect, 2> partly = {Rect(0, 0, 960, 32), Rect(0, 540, 960, 16)};
  // Not tracked: all 8 passes over a 0 clear (the normal path).
  StencilTransferPlan p = PlanStencilTransfer(s, 1, inside.data(), 2);
  REQUIRE_FALSE(p.uniform);
  REQUIRE(p.pass_mask == 0xFF);
  REQUIRE(p.clear_value == 0);

  s.OnClear(Rect(0, 0, 960, 544), 0xA5, 1);
  // Clean: no pass, the destination is cleared to the value.
  p = PlanStencilTransfer(s, 1, inside.data(), 2);
  REQUIRE(p.uniform);
  REQUIRE(p.pass_mask == 0);
  REQUIRE(p.clear_value == 0xA5);
  // A source rectangle outside the cleared rectangle: the normal path.
  p = PlanStencilTransfer(s, 1, partly.data(), 2);
  REQUIRE_FALSE(p.uniform);
  REQUIRE(p.pass_mask == 0xFF);
  // Wrong epoch, no rectangles: the normal path.
  REQUIRE(PlanStencilTransfer(s, 2, inside.data(), 2).pass_mask == 0xFF);
  REQUIRE(PlanStencilTransfer(s, 1, inside.data(), 0).pass_mask == 0xFF);
  // Dirty bits: their passes run, the clear keeps the value elsewhere.
  s.OnStencilDraw(0x81);
  p = PlanStencilTransfer(s, 1, inside.data(), 2);
  REQUIRE(p.uniform);
  REQUIRE(p.pass_mask == 0x81);
  REQUIRE(p.clear_value == 0x24);
  // Every bit possibly written: uniform but nothing skipped.
  s.OnStencilDraw(0xFF);
  p = PlanStencilTransfer(s, 1, inside.data(), 2);
  REQUIRE(p.uniform);
  REQUIRE(p.pass_mask == 0xFF);
  REQUIRE(p.clear_value == 0);

  // The verify expectation per bit.
  REQUIRE(StencilVerifyExpected(0x24, 2, 1000) == 1000);
  REQUIRE(StencilVerifyExpected(0x24, 1, 1000) == 0);
}

TEST_CASE("l107 round trips: detection and the clean rule", "[l107]") {
  XferRoundTripTracker t;
  const uint32_t a = Desc(0, 48, 1, 0, 0).Pack();
  const uint32_t b = Desc(0, 48, 2, 0, 0).Pack();
  // A -> B over [0, 100) with A at sequence 5, B after the transfer at 6.
  REQUIRE_FALSE(t.Query(a, b, 0, 100, 5, 3).round_trip);
  t.Add(a, b, 0, 100, 5, 6);
  // B -> A, nothing written since: clean.
  auto r = t.Query(b, a, 10, 90, 6, 5);
  REQUIRE(r.round_trip);
  REQUIRE(r.clean);
  // B written since (the draw that needed it): a round trip, not clean.
  r = t.Query(b, a, 10, 90, 7, 5);
  REQUIRE(r.round_trip);
  REQUIRE_FALSE(r.clean);
  // A written since: not clean.
  r = t.Query(b, a, 10, 90, 6, 8);
  REQUIRE_FALSE(r.clean);
  // Not contained in the earlier range: not clean.
  r = t.Query(b, a, 50, 150, 6, 5);
  REQUIRE(r.round_trip);
  REQUIRE_FALSE(r.clean);
  // No overlap, or the same direction: no round trip.
  REQUIRE_FALSE(t.Query(b, a, 100, 200, 6, 5).round_trip);
  REQUIRE_FALSE(t.Query(a, b, 0, 100, 5, 6).round_trip);
  // The newest matching entry decides; the ring keeps kEntries.
  for (uint32_t i = 0; i < XferRoundTripTracker::kEntries; ++i) {
    t.Add(i + 1000, i + 2000, 0, 1, 0, 0);
  }
  REQUIRE(t.size() == XferRoundTripTracker::kEntries);
  REQUIRE_FALSE(t.Query(b, a, 10, 90, 6, 5).round_trip);
  t.Reset();
  REQUIRE(t.size() == 0);
}

TEST_CASE("l107 census: signature accounting, overflow and top order", "[l107]") {
  XferCensus c;
  XferRecord r;
  r.source = Desc(0, 48, 1, 0, 0);
  r.dest = Desc(0, 48, 2, 0, 0);
  r.trigger = XferTrigger::kRectFull;
  r.samples = 100;
  r.overwrite = true;
  c.Record(r);
  c.Record(r);
  XferRecord d;
  d.source = Desc(0, 48, 2, 1, 0);
  d.dest = Desc(0, 48, 2, 1, 1);
  d.trigger = XferTrigger::kResolveClear;
  d.samples = 1000;
  d.stencil = true;
  d.stencil_uniform = true;
  d.stencil_bits_skippable = 8;
  d.round_trip = true;
  d.after_resolve = true;
  c.Record(d);
  REQUIRE(c.totals().transfers == 3);
  REQUIRE(c.totals().color == 2);
  REQUIRE(c.totals().depth == 1);
  REQUIRE(c.totals().samples_color == 200);
  REQUIRE(c.totals().samples_depth == 1000);
  REQUIRE(c.totals().causes[size_t(XferCause::kMsaa)] == 2);
  REQUIRE(c.totals().causes[size_t(XferCause::kFormat)] == 1);
  REQUIRE(c.totals().triggers[size_t(XferTrigger::kRectFull)] == 2);
  REQUIRE(c.totals().overwrite == 2);
  REQUIRE(c.totals().stencil_bits_skippable == 8);
  REQUIRE(c.signatures() == 2);
  std::array<XferSigStats, 4> top;
  REQUIRE(c.Top(top.data(), 4) == 2);
  REQUIRE(top[0].samples == 1000);
  REQUIRE(top[1].count == 2);
  REQUIRE(FormatXferSignature(top[0].key) == "fmt.rclear.d0m4p48b0>d1m4p48b0");
  REQUIRE(FormatXferSignature(top[1].key) == "msaa.rectfull.c0m2p48b0>c0m4p48b0");
  r.host_depth = true;
  REQUIRE(Contains(FormatXferSignature(XferSignatureKey(r)), "msaa.rectfull.hd."));

  // More signatures than slots: the rest is overflow, totals stay exact.
  XferCensus o;
  for (uint32_t i = 0; i < XferCensus::kSlots + 5; ++i) {
    XferRecord x;
    x.source = Desc(i, 48, 0, 0, 0);
    x.dest = Desc(i, 48, 2, 0, 0);
    o.Record(x);
  }
  REQUIRE(o.signatures() == XferCensus::kSlots);
  REQUIRE(o.totals().overflow == 5);
  REQUIRE(o.totals().transfers == XferCensus::kSlots + 5);
  o.Reset();
  REQUIRE(o.signatures() == 0);
  REQUIRE(o.totals().transfers == 0);
}

TEST_CASE("l107 census: the MCLA_XFER line", "[l107]") {
  XferCensus c;
  XferVerifyCounters v;
  XferLineOptions o;
  o.frames = 10;
  std::string empty = FormatXferLine("minute", 3, c, v, o);
  REQUIRE(Contains(empty, "MCLA_XFER v=1 reason=minute seq=3 frames=10 n=0 color=0 depth=0 "));
  REQUIRE(Contains(empty, "cat_ms_pf=color:na,depth:na top=none"));
  REQUIRE(Contains(empty, "st=xfers:0,uni:0,bits_skippable:0,bits_skipped:0,on:0 "));
  REQUIRE(Contains(empty, "verify=on:0,checks:0,bad:0,lost:0 "));

  XferRecord r;
  r.source = Desc(0, 48, 1, 0, 0);
  r.dest = Desc(0, 48, 2, 0, 0);
  r.samples = 300;
  c.Record(r);
  XferRecord d;
  d.source = Desc(0, 48, 2, 1, 0);
  d.dest = Desc(0, 48, 2, 1, 1);
  d.samples = 100;
  d.stencil = true;
  c.Record(d);
  XferRecord d2 = d;
  d2.dest = Desc(0, 48, 2, 1, 0);
  d2.source = Desc(0, 24, 2, 0, 0);
  d2.samples = 300;
  c.Record(d2);
  v.checks = 8;
  v.bad = 1;
  o.uniform_enabled = true;
  o.verify_enabled = true;
  o.color_ms_pf = 0.8;
  o.depth_ms_pf = 4.0;
  o.top = 2;
  const std::string line = FormatXferLine("F10", 4, c, v, o);
  REQUIRE(Contains(line, "n=3 color=1 depth=2 samples=color:300,depth:400 sigs=3 overflow=0 "));
  REQUIRE(Contains(line, "causes=reinterp:1,pitch:0,msaa:1,fmt:1,base:0,same:0 "));
  REQUIRE(Contains(line, "trig=draw:3,rect:0,rectfull:0,rclear:0 "));
  REQUIRE(Contains(line, "st=xfers:2,uni:0,bits_skippable:0,bits_skipped:0,on:1 "));
  REQUIRE(Contains(line, "verify=on:1,checks:8,bad:1,lost:0 "));
  REQUIRE(Contains(line, "cat_ms_pf=color:0.800,depth:4.000 "));
  // Top 2 by samples (300 each: the count, then the key decide); depth ms is
  // split by the depth samples: 4.0 x 300 / 400 = 3.0.
  REQUIRE(Contains(line, "reinterp.draw.c0m4p24b0>d0m4p48b0:1:300:3.000:ow0:rt0/0:res0:su0"));
  REQUIRE(Contains(line, "msaa.draw.c0m2p48b0>c0m4p48b0:1:300:0.800:ow0:rt0/0:res0:su0"));
  REQUIRE_FALSE(Contains(line, "fmt.draw"));
}

TEST_CASE("l107 census: resolve half-pixel fill counters", "[l107]") {
  XferCensus c;
  c.RecordResolveFill(true, false);
  c.RecordResolveFill(false, true);
  c.RecordResolveFill(false, false);
  REQUIRE(c.totals().resolves == 3);
  REQUIRE(c.totals().resolves_filled == 1);
  REQUIRE(c.totals().resolves_fill_suppressed == 1);
  XferVerifyCounters v;
  XferLineOptions o;
  REQUIRE(Contains(FormatXferLine("minute", 1, c, v, o), " res_fill=n:3,filled:1,suppressed:1 "));
  c.Reset();
  REQUIRE(c.totals().resolves == 0);
}
