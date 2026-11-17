/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l109 ownership-transfer diagnostics, exact
 *              sample coverage, clip-plane Z, lazy-stencil count mode
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/transfer_diagnostics.h>
#include <rex/graphics/util/transfer_elision.h>

#include <cstdint>
#include <string>

namespace {

using namespace rex::graphics;

// A vertex at host pixel (x, y): clip disabled, pre-divided, W = 1.
ElideVertex Host(float x, float y, float z = 0.5f) {
  ElideVertex v;
  v.position = true;
  v.x = x;
  v.y = y;
  v.z = z;
  v.w = 1.0f;
  return v;
}

// A clear of guest width x height at the given scale and MSAA, with the
// host viewport mapping NDC x = host pixel x (viewport 8192, NDC scale
// 2 / 8192, offset -1 / +1), rectangle given in host pixels.
ElideDrawState HostRect(uint32_t width, uint32_t height, uint32_t scale, uint32_t msaa_log2,
                        float left, float top, float right, float bottom) {
  ElideDrawState s;
  s.rectangle_list = true;
  s.primitive_type_raw = 8;
  s.auto_index = true;
  s.vertex_count = 3;
  s.vs_interpretable = true;
  s.xy_divided = true;
  s.z_divided = true;
  s.w_not_reciprocal = true;
  s.clip_disable = true;
  const float v = 8192.0f;
  s.ndc_scale = {2.0f / v, -2.0f / v, 1.0f};
  s.ndc_offset = {-1.0f, 1.0f, 0.0f};
  s.viewport_width = 8192;
  s.viewport_height = 8192;
  s.scissor_width = width;
  s.scissor_height = height;
  s.scale_x = scale;
  s.scale_y = scale;
  s.msaa_log2 = msaa_log2;
  s.vertices = {Host(left, top), Host(right, top), Host(left, bottom)};
  s.z_enable = true;
  s.z_write = true;
  s.zfunc = 7;
  s.color_mask = 0xF;
  return s;
}

TEST_CASE("l109 coverage: snapping and axis helpers", "[l109]") {
  const ElideSnapRange exact = ElideSnapEdge(0.5f);
  CHECK(exact.lo == 128);
  CHECK(exact.hi == 128);
  // Exactly half a 1/256 step: either tie rule.
  const ElideSnapRange tie = ElideSnapEdge(0.5f + 1.0f / 512.0f);
  CHECK(tie.lo == 128);
  CHECK(tie.hi == 129);
  CHECK(ElideCeilDiv(-1, 256) == 0);
  CHECK(ElideCeilDiv(1, 256) == 1);
  CHECK(ElideFloorDiv(-1, 256) == -1);
  const ElideSampleOffsets four = ElideStandardSampleOffsets(2);
  CHECK(four.count == 4);
  CHECK(ElideStandardSampleOffsets(0).count == 1);
  CHECK(ElideStandardSampleOffsets(1).count == 2);
}

TEST_CASE("l109 coverage: exact sample coverage for 1x, 2x, 4x and scales 1 to 3", "[l109]") {
  for (uint32_t scale = 1; scale <= 3; ++scale) {
    for (uint32_t msaa = 0; msaa <= 2; ++msaa) {
      INFO("scale " << scale << " msaa " << msaa);
      const float w = float(64 * scale);
      const float h = float(32 * scale);
      const uint64_t samples = uint64_t(64 * scale) * (32 * scale) * (uint64_t(1) << msaa);
      // Exactly the scissor.
      ElideDescriptor d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, 0.0f, 0.0f, w, h));
      CHECK(d.planes != 0);
      CHECK_FALSE(d.partial);
      CHECK(d.samples == samples);
      CHECK(d.samples_max == samples);
      // Shifted by half a host pixel (left/top edges on the 1x sample: inclusive).
      d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, 0.5f, 0.5f, w + 0.5f, h + 0.5f));
      CHECK(d.planes != 0);
      if (msaa == 0) {
        CHECK_FALSE(d.partial);
        CHECK(d.samples == samples);
      } else {
        // Some samples of the first host column / row lie left of / above 0.5.
        CHECK(d.partial);
        CHECK(d.rect.x == 1);
        CHECK(d.rect.y == 1);
        CHECK(d.rect.width == 63);
        CHECK(d.samples < samples);
      }
      // Shifted by minus half a host pixel: the last column's 1x sample sits
      // on the right edge (exclusive).
      d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, -0.5f, -0.5f, w - 0.5f, h - 0.5f));
      CHECK(d.planes != 0);
      CHECK(d.partial);
      CHECK(d.rect.x == 0);
      CHECK(d.rect.width == 63);
      CHECK(d.rect.height == 31);
      // Half a guest pixel (the Direct3D 9 half-pixel convention at scale).
      const float half = 0.5f * float(scale);
      d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, half, half, w + half, h + half));
      if (scale == 1 && msaa == 0) {
        CHECK_FALSE(d.partial);
      } else {
        CHECK(d.partial);
        CHECK(d.rect.x == 1);
        CHECK(d.rect.width == 63);
      }
      // Larger than the scissor: clipped, full.
      d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, -10.0f, -10.0f, w + 10.0f, h + 10.0f));
      CHECK_FALSE(d.partial);
      CHECK(d.samples == samples);
      // Too short to cover any whole guest pixel horizontally.
      d = ProveFullOverwrite(HostRect(64, 32, scale, msaa, w - float(scale) + 0.75f, 0.0f, w, h));
      CHECK(d.refusal == ElideRefusal::kCoverage);
    }
  }
}

TEST_CASE("l109 coverage: an edge within the snapping ambiguity", "[l109]") {
  // 1x, left edge exactly half a 1/256 step right of the first sample: the
  // GPU may snap it to the sample (covered) or past it (not covered).
  ElideDiag g;
  const ElideDescriptor d =
      ProveFullOverwrite(HostRect(64, 32, 1, 0, 0.5f + 1.0f / 512.0f, 0.0f, 64.0f, 32.0f), &g);
  CHECK(d.planes != 0);
  CHECK(d.partial);
  CHECK(d.rect.x == 1);
  CHECK(d.samples_max - d.samples == 32);
  CHECK(g.sub == ElideSub::kPartial);
  CHECK(g.valid_edges);
  CHECK_FALSE(g.l108_ok);
}

TEST_CASE("l109 clip: Z exactly on a clip plane", "[l109]") {
  ElideDrawState s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  s.clip_disable = false;
  s.z_divided = false;
  // Far plane, W not reciprocal, z == w: kept by D3D clipping.
  for (ElideVertex& v : s.vertices) {
    v.z = 1.0f;
  }
  ElideDescriptor d = ProveFullOverwrite(s);
  CHECK(d.planes != 0);
  CHECK(d.zplane);
  // Near plane z == 0 (also pre-divided).
  for (ElideVertex& v : s.vertices) {
    v.z = 0.0f;
  }
  s.z_divided = true;
  CHECK(ProveFullOverwrite(s).zplane);
  s.z_divided = false;
  // W reciprocal: 1 / w is rounded by the GPU: refused, reported.
  s.w_not_reciprocal = false;
  for (ElideVertex& v : s.vertices) {
    v.z = 1.0f;
  }
  ElideDiag g;
  d = ProveFullOverwrite(s, &g);
  CHECK(d.refusal == ElideRefusal::kClip);
  CHECK(g.sub == ElideSub::kClipFar);
  CHECK(g.zplane_needs_reciprocal);
  // A Z offset: not exact.
  s.w_not_reciprocal = true;
  s.ndc_offset[2] = 0.25f;
  s.ndc_scale[2] = 0.75f;
  d = ProveFullOverwrite(s, &g);
  CHECK(d.refusal == ElideRefusal::kClip);
  // Outside: really clipped.
  s.ndc_offset[2] = 0.0f;
  s.ndc_scale[2] = 1.0f;
  s.vertices[1].z = 1.5f;
  d = ProveFullOverwrite(s, &g);
  CHECK(d.refusal == ElideRefusal::kClip);
  CHECK(g.sub == ElideSub::kClipOutside);
  // Near the plane but not on it.
  for (ElideVertex& v : s.vertices) {
    v.z = 1.0f - 1.0e-6f;
  }
  d = ProveFullOverwrite(s, &g);
  CHECK(g.sub == ElideSub::kClipFar);
  CHECK(g.valid_z);
}

TEST_CASE("l109 diag: refusal details and written planes", "[l109]") {
  ElideDiag g;
  ElideDrawState s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  s.vs_interpretable = false;
  g.vs_hash = 0x1234;
  CHECK(ProveFullOverwrite(s, &g).refusal == ElideRefusal::kVertexShader);
  CHECK(g.sub == ElideSub::kVsNotInterpretable);
  CHECK(g.vs_hash == 0x1234);
  CHECK(g.writes == (kElideWritesColor | kElideWritesDepth));
  s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  s.vertex_count = 6;
  ProveFullOverwrite(s, &g);
  CHECK(g.sub == ElideSub::kRectCount);
  s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  s.vertices[1] = Host(64.0f, 5.0f);
  ProveFullOverwrite(s, &g);
  CHECK(g.sub == ElideSub::kCovNotCorners);
  // Stencil written partially (INCR) counts as a stencil write.
  s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  s.stencil_enable = true;
  s.stencil_zpass = 3;
  s.stencil_write_mask = 0xFF;
  CHECK((ElideAnyWrites(s) & kElideWritesStencil) != 0);
  s.stencil_write_mask = 0;
  CHECK((ElideAnyWrites(s) & kElideWritesStencil) == 0);
}

TEST_CASE("l109 refuse: edge buckets, keys and the line", "[l109]") {
  CHECK(ClassifyEdgeShortfall(-0.5, 2) == XferEdgeBucket::kLarger);
  CHECK(ClassifyEdgeShortfall(0.001, 2) == XferEdgeBucket::kExact);
  CHECK(ClassifyEdgeShortfall(0.5, 2) == XferEdgeBucket::kHalf);
  CHECK(ClassifyEdgeShortfall(1.0, 2) == XferEdgeBucket::kHostPixel);
  CHECK(ClassifyEdgeShortfall(2.0, 2) == XferEdgeBucket::kGuestPixel);
  CHECK(ClassifyEdgeShortfall(2.5, 2) == XferEdgeBucket::kPartial);
  CHECK(ClassifyEdgeShortfall(1.5, 1) == XferEdgeBucket::kPartial);

  XferRefuseTable t;
  ElideDiag g;
  ElideDrawState s = HostRect(64, 32, 1, 0, 0.0f, 0.0f, 64.0f, 32.0f);
  ElideDescriptor d = ProveFullOverwrite(s, &g);
  t.Record(s, d, g);
  t.Record(s, d, g);
  s = HostRect(64, 32, 1, 0, -0.5f, -0.5f, 63.5f, 31.5f);
  d = ProveFullOverwrite(s, &g);
  t.Record(s, d, g);
  CHECK(t.counters().evaluated == 3);
  CHECK(t.counters().proven_full == 2);
  CHECK(t.counters().proven_partial == 1);
  CHECK(t.signatures() == 2);
  CHECK(t.FormatLine("minute", 3, 60) ==
        "MCLA_XFER_REFUSE v=1 reason=minute seq=3 frames=60 n=3 proven=full:2,partial:1,zplane:0 "
        "l108=would_prove:2,coverage_now_proven:1 sigs=2 overflow=0 writes=proven/cz-:3 "
        "top=none.full.m1s1x1.wcz-.eEEEE.o1:2:r=0.0000,0.0000,64.0000,32.0000;sc=0,0,64,32|"
        "none.partial.m1s1x1.wcz-.eLLhh.o0:1:r=-0.5000,-0.5000,63.5000,31.5000;sc=0,0,64,32");
  t.Reset();
  CHECK(t.counters().evaluated == 0);
}

XferDrawClass StencilDraw(uint32_t func, uint32_t zpass, uint32_t read_mask = 0xFF) {
  XferDrawClass c;
  c.valid = true;
  c.primitive_type = 4;
  c.vertex_count = 300;
  c.stencil_enable = true;
  c.front.func = func;
  c.front.zpass = zpass;
  c.front.read_mask = read_mask;
  c.scissor = {0, 0, 64, 32};
  return c;
}

TEST_CASE("l109 class: plane use", "[l109]") {
  CHECK(XferStencilUse(StencilDraw(2, 0)) == XferPlaneUse::kTest);     // EQUAL
  CHECK(XferStencilUse(StencilDraw(2, 0, 0)) == XferPlaneUse::kNone);  // EQUAL, mask 0
  CHECK(XferStencilUse(StencilDraw(7, 3)) == XferPlaneUse::kRmw);      // ALWAYS, INCR
  CHECK(XferStencilUse(StencilDraw(7, 2)) == XferPlaneUse::kWrite);    // ALWAYS, REPLACE
  CHECK(XferStencilUse(StencilDraw(7, 0)) == XferPlaneUse::kNone);     // ALWAYS, KEEP
  XferDrawClass c = StencilDraw(7, 0);
  c.stencil_enable = false;
  CHECK(XferStencilUse(c) == XferPlaneUse::kNone);
  c.z_enable = true;
  c.zfunc = 3;
  CHECK(XferDepthUse(c) == XferPlaneUse::kTest);
  c.zfunc = 7;
  c.z_write = true;
  CHECK(XferDepthUse(c) == XferPlaneUse::kWrite);
  c.color_mask = 0xF0;
  c.blended = 2;
  CHECK(XferColorUse(c, 1) == XferPlaneUse::kTest);
  CHECK(XferColorUse(c, 0) == XferPlaneUse::kNone);
  CHECK(FormatClassKey(MakeClassKey(XferDrawClass())) == "rclear");
  CHECK(FormatClassKey(MakeClassKey(StencilDraw(2, 2))) ==
        "p4v4k z007 s1:2002rFFwFF c0000b0 a00 ps0000000000000000 scpart m1");
}

struct Tracked {
  XferTriggerProfile profile;
  XferLazyCounters lazy;
  XferPendingTracker tracker{&profile, &lazy};
  XferProfileKey key;
  Tracked() { key.xfer = 42; }
  void Stencil(uint32_t dest, uint32_t source, bool candidate, XferRect rect = {0, 0, 64, 32}) {
    tracker.BeginBatch();
    profile.Record(key, 100, true);
    tracker.OnTransferSource(source);
    tracker.OnTransfer(dest, XferPlane::kDepth, rect, key, source, 0, false);
    tracker.OnTransfer(dest, XferPlane::kStencil, rect, key, source, 8, candidate);
  }
  XferDrawUse Bound(uint32_t depth, const XferDrawClass& c) {
    XferDrawUse u;
    u.has_depth = true;
    u.depth_key = depth;
    u.cls = c;
    return u;
  }
  uint64_t StencilNext(XferNext n) const {
    return profile.Get(key)->next[size_t(XferPlane::kStencil)][size_t(n)];
  }
};

TEST_CASE("l109 lazy: never needed when cleared first", "[l109]") {
  Tracked t;
  t.Stencil(1, 2, true);
  CHECK(t.lazy.candidates == 1);
  // A draw without stencil on the destination: still pending.
  XferDrawClass c = StencilDraw(7, 0);
  c.stencil_enable = false;
  t.tracker.OnDraw(t.Bound(1, c));
  CHECK(t.tracker.open_entries() == 2);
  // A clear of the whole rectangle: never needed.
  t.tracker.OnClear(1, {0, 0, 64, 32});
  CHECK(t.lazy.never == 1);
  CHECK(t.lazy.never_passes == 8);
  CHECK(t.lazy.next[size_t(XferNext::kClear)] == 1);
  CHECK(t.StencilNext(XferNext::kClear) == 1);
  CHECK(t.tracker.open_entries() == 0);
  CHECK(FormatLazyLine("minute", 1, 60, t.lazy, 0, 0) ==
        "MCLA_XFER_LAZY v=1 reason=minute seq=1 frames=60 on=0 verify=1 st_xfers=1 cand=1 "
        "eager=0 next=test:0,rmw:0,write:0,out:0,resolve:0,clear:1,pclear:0,ow:0,src:0,multi:0,"
        "edram:0 never=1 never_passes=8 flushed=0 flushed_passes=0 open=0 open_cand=0");
}

TEST_CASE("l109 lazy: flushes and their reasons", "[l109]") {
  {
    Tracked t;  // a stencil test
    t.Stencil(1, 2, true);
    t.tracker.OnDraw(t.Bound(1, StencilDraw(2, 0)));
    CHECK(t.lazy.flushed == 1);
    CHECK(t.lazy.flushed_passes == 8);
    CHECK(t.StencilNext(XferNext::kTest) == 1);
  }
  {
    Tracked t;  // a draw outside the pending rectangle does not count
    t.Stencil(1, 2, true, {0, 0, 64, 32});
    XferDrawClass c = StencilDraw(2, 0);
    c.scissor = {100, 100, 10, 10};
    t.tracker.OnDraw(t.Bound(1, c));
    CHECK(t.tracker.open_candidates() == 1);
  }
  {
    Tracked t;  // the source written
    t.Stencil(1, 2, true);
    XferDrawClass c = StencilDraw(7, 0);
    c.stencil_enable = false;
    c.z_enable = true;
    c.z_write = true;
    t.tracker.OnDraw(t.Bound(2, c));
    CHECK(t.StencilNext(XferNext::kSourceWritten) == 1);
  }
  {
    Tracked t;  // transferred out
    t.Stencil(1, 2, true);
    t.tracker.OnTransferSource(1);
    CHECK(t.StencilNext(XferNext::kXferOut) == 1);
  }
  {
    Tracked t;  // another transfer later; the same batch merges
    t.Stencil(1, 2, true);
    t.tracker.OnTransfer(1, XferPlane::kStencil, {0, 0, 8, 8}, t.key, 3, 8, true);
    CHECK(t.tracker.open_entries() == 2);
    t.Stencil(1, 4, true);
    CHECK(t.StencilNext(XferNext::kMulti) == 2);
  }
  {
    Tracked t;  // proven overwrite covering it
    t.Stencil(1, 2, true);
    XferDrawUse u = t.Bound(1, StencilDraw(7, 2));
    u.proven_planes = kElidePlaneStencil;
    u.proven_rect = {0, 0, 64, 32};
    t.tracker.OnDraw(u);
    CHECK(t.lazy.never == 1);
    CHECK(t.StencilNext(XferNext::kOverwrite) == 1);
  }
  {
    Tracked t;  // resolves and EDRAM restores; a colour resolve leaves depth alone
    t.Stencil(1, 2, true);
    t.tracker.OnResolveCopy(false);
    CHECK(t.tracker.open_entries() == 2);
    t.tracker.OnResolveCopy(true);
    CHECK(t.StencilNext(XferNext::kResolve) == 1);
    t.Stencil(1, 2, true);
    t.tracker.OnEdramRestore();
    CHECK(t.StencilNext(XferNext::kEdram) == 1);
  }
  {
    Tracked t;  // a partial clear; eager transfers are not candidates
    t.Stencil(1, 2, false);
    CHECK(t.lazy.eager == 1);
    t.tracker.OnClear(1, {0, 0, 8, 8});
    CHECK(t.StencilNext(XferNext::kClearPartial) == 1);
    CHECK(t.lazy.flushed == 0);
  }
}

TEST_CASE("l109 trigger profile: the line", "[l109]") {
  XferTriggerProfile p;
  XferProfileKey k;
  XferRecord r;
  r.source.is_depth = 0;
  r.dest.is_depth = 1;
  r.trigger = XferTrigger::kRectFull;
  k.xfer = XferSignatureKey(r);
  k.cls = MakeClassKey(StencilDraw(2, 2));
  p.Record(k, 1000, true);
  p.AddNext(k, XferPlane::kStencil, XferNext::kTest, 1);
  p.AddNext(k, XferPlane::kDepth, XferNext::kWrite, 1);
  CHECK(p.FormatLine("minute", 2, 60, 1.0, 4.0) ==
        "MCLA_XFER_TRIG v=1 reason=minute seq=2 frames=60 n=1 sigs=1 overflow=0 "
        "samples=color:0,depth:1000 cat_ms_pf=color:1.000,depth:4.000 "
        "top=reinterp.rectfull.c0m1p0b0>d0m1p0b0~p4v4k z007 s1:2002rFFwFF c0000b0 a00 "
        "ps0000000000000000 scpart m1:1:1000:4.000:d=write1;s=test1");
}

}  // namespace
