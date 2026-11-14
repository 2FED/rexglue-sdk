/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M11 l101 per-draw levers
 */

#include <catch2/catch_test_macros.hpp>

#include <rex/graphics/util/cp_l100_levers.h>
#include <rex/graphics/util/cp_l101_levers.h>
#include <rex/graphics/util/fetch_identity.h>

#include <array>
#include <cstdint>
#include <map>
#include <random>
#include <string>
#include <utility>
#include <vector>

namespace {

using rex::graphics::CbKind;
using rex::graphics::CbMismatchClass;
using rex::graphics::ClassifyCbMismatch;
using rex::graphics::ClassifyTexMemoMiss;
using rex::graphics::CompareRtUpdateStates;
using rex::graphics::ConstantSkipVerifier;
using rex::graphics::CpL100Counters;
using rex::graphics::FetchBumpReason;
using rex::graphics::FetchDwords;
using rex::graphics::FetchIdentityGeneration;
using rex::graphics::FetchIdentityMemo;
using rex::graphics::FetchIdentityMemo2Way;
using rex::graphics::FormatCpL101Line;
using rex::graphics::FormatRtMemoConfigLine;
using rex::graphics::FormatTexMemoConfigLine;
using rex::graphics::FormatTexMemoLine;
using rex::graphics::RtInput;
using rex::graphics::RtMemoCounters;
using rex::graphics::RtMemoMismatch;
using rex::graphics::RtMemoMiss;
using rex::graphics::RtMemoOptions;
using rex::graphics::RtUpdateContext;
using rex::graphics::RtUpdateInputs;
using rex::graphics::RtUpdateMemo;
using rex::graphics::RtUpdateState;
using rex::graphics::TexMemoCounters;
using rex::graphics::TexMemoMiss;
using rex::graphics::TexMemoOptions;

FetchDwords Dwords(uint32_t seed) {
  FetchDwords d{};
  for (uint32_t i = 0; i < d.size(); ++i) {
    d[i] = seed * 2654435761u + i * 40503u;
  }
  return d;
}

// Two keys that land in the same set of the small test memo.
template <typename Memo>
std::vector<FetchDwords> SameIndexKeys(size_t count, uint32_t index) {
  std::vector<FetchDwords> out;
  for (uint32_t seed = 1; out.size() < count; ++seed) {
    const FetchDwords d = Dwords(seed);
    if (Memo::Index(d) == index) {
      out.push_back(d);
    }
  }
  return out;
}

}  // namespace

// ---------------------------------------------------------------------------
// T1 texture memo v2
// ---------------------------------------------------------------------------

TEST_CASE("l101 memo v2: geometry and empty finds", "[l101]") {
  STATIC_REQUIRE(FetchIdentityMemo2Way<int>::kEntryCount == 4096);
  STATIC_REQUIRE(FetchIdentityMemo2Way<int>::kSetCount == 2048);
  STATIC_REQUIRE(FetchIdentityMemo<int>::kEntryCount == 512);
  FetchIdentityMemo2Way<int, 3> memo;
  REQUIRE(memo.Find(Dwords(1), 1) == nullptr);
  REQUIRE(memo.Classify(Dwords(1), 1) == TexMemoMiss::kEmpty);
  memo.Store(Dwords(1), 1, 11);
  REQUIRE(memo.Find(Dwords(1), 1) != nullptr);
  REQUIRE(*memo.Find(Dwords(1), 1) == 11);
  // A stale generation never hits; the miss is a generation miss.
  REQUIRE(memo.Find(Dwords(1), 2) == nullptr);
  REQUIRE(memo.Classify(Dwords(1), 2) == TexMemoMiss::kGeneration);
  memo.Clear();
  REQUIRE(memo.Find(Dwords(1), 1) == nullptr);
  REQUIRE(memo.Classify(Dwords(1), 1) == TexMemoMiss::kEmpty);
}

TEST_CASE("l101 memo v2: two ways, LRU replacement", "[l101]") {
  using Memo = FetchIdentityMemo2Way<int, 3>;
  const auto keys = SameIndexKeys<Memo>(4, 5);
  Memo memo;
  memo.Store(keys[0], 7, 100);
  memo.Store(keys[1], 7, 101);
  // Both live in the same set.
  REQUIRE(memo.Find(keys[0], 7) != nullptr);
  REQUIRE(memo.Find(keys[1], 7) != nullptr);
  // keys[1] was used last: keys[0] is the LRU way and is replaced.
  REQUIRE(memo.Classify(keys[2], 7) == TexMemoMiss::kConflict);
  memo.Store(keys[2], 7, 102);
  REQUIRE(memo.Find(keys[0], 7) == nullptr);
  REQUIRE(*memo.Find(keys[1], 7) == 101);
  REQUIRE(*memo.Find(keys[2], 7) == 102);
  // Touch keys[1]: keys[2] becomes LRU and is replaced next.
  REQUIRE(memo.Find(keys[1], 7) != nullptr);
  memo.Store(keys[3], 7, 103);
  REQUIRE(memo.Find(keys[2], 7) == nullptr);
  REQUIRE(*memo.Find(keys[1], 7) == 101);
  REQUIRE(*memo.Find(keys[3], 7) == 103);
  // Storing an existing key overwrites its own way (no duplicate).
  memo.Store(keys[3], 7, 203);
  REQUIRE(*memo.Find(keys[3], 7) == 203);
  REQUIRE(*memo.Find(keys[1], 7) == 101);
  // A stale way is preferred over a live LRU way.
  memo.Store(keys[1], 6, 301);  // keys[1] now stale for generation 7
  REQUIRE(memo.VictimWayForTest(keys[0], 7) == memo.VictimWayForTest(keys[0], 7));  // deterministic
  memo.Store(keys[0], 7, 400);
  REQUIRE(*memo.Find(keys[0], 7) == 400);
  REQUIRE(*memo.Find(keys[3], 7) == 203);  // the live way was kept
  REQUIRE(memo.Classify(keys[2], 7) == TexMemoMiss::kConflict);
}

TEST_CASE("l101 memo v2 against a reference map", "[l101]") {
  // Reference: a generation-checked map of the last value per key. The memo
  // may forget (capacity) but must never return a wrong or stale payload.
  using Memo = FetchIdentityMemo2Way<uint64_t, 4>;
  for (uint32_t seed = 1; seed <= 30; ++seed) {
    std::mt19937 rng(seed);
    Memo memo;
    std::map<FetchDwords, std::pair<uint64_t, uint64_t>> reference;  // key -> (gen, value)
    uint64_t generation = 1;
    uint64_t hits = 0;
    for (int step = 0; step < 20000; ++step) {
      const FetchDwords key = Dwords(rng() % 96 + 1);
      const uint32_t op = rng() % 100;
      if (op < 3) {
        ++generation;  // a bump (destroy / resolve)
        continue;
      }
      const uint64_t* found = memo.Find(key, generation);
      auto it = reference.find(key);
      const bool ref_valid = it != reference.end() && it->second.first == generation;
      if (found) {
        ++hits;
        REQUIRE(ref_valid);
        REQUIRE(*found == it->second.second);
      } else {
        const TexMemoMiss why = memo.Classify(key, generation);
        REQUIRE(why < TexMemoMiss::kCount);
        const uint64_t value = (uint64_t(seed) << 32) | uint64_t(step);
        memo.Store(key, generation, value);
        reference[key] = {generation, value};
        REQUIRE(memo.Find(key, generation) != nullptr);
        REQUIRE(*memo.Find(key, generation) == value);
      }
    }
    REQUIRE(hits > 0);
  }
}

TEST_CASE("l101 memo v2 beats v1 on a conflicting working set", "[l101]") {
  // Two keys of one v1 slot alternate: v1 misses every time, v2 hits.
  using V1 = FetchIdentityMemo<int, 3>;
  using V2 = FetchIdentityMemo2Way<int, 2>;  // the same 8 entries
  std::vector<FetchDwords> keys;
  for (uint32_t seed = 1; keys.size() < 2; ++seed) {
    const FetchDwords d = Dwords(seed);
    if (V1::Index(d) == 1 && (keys.empty() || V2::Index(d) == V2::Index(keys[0]))) {
      keys.push_back(d);
    }
  }
  V1 v1;
  V2 v2;
  int v1_hits = 0, v2_hits = 0;
  for (int i = 0; i < 100; ++i) {
    const FetchDwords& k = keys[i & 1];
    if (v1.Find(k, 1)) {
      ++v1_hits;
    } else {
      if (i >= 2) {
        REQUIRE(v1.Classify(k, 1) == TexMemoMiss::kConflict);
      }
      v1.Store(k, 1, i);
    }
    if (v2.Find(k, 1)) {
      ++v2_hits;
    } else {
      v2.Store(k, 1, i);
    }
  }
  REQUIRE(v1_hits == 0);
  REQUIRE(v2_hits == 98);
}

TEST_CASE("l101 memo miss classes", "[l101]") {
  const FetchDwords a = Dwords(1), b = Dwords(2), c = Dwords(3);
  {
    const FetchDwords keys[1] = {a};
    const uint64_t stamps[1] = {0};
    REQUIRE(ClassifyTexMemoMiss(keys, stamps, 1, a, 5) == TexMemoMiss::kEmpty);
  }
  {
    const FetchDwords keys[1] = {a};
    const uint64_t stamps[1] = {4};
    REQUIRE(ClassifyTexMemoMiss(keys, stamps, 1, a, 5) == TexMemoMiss::kGeneration);
    REQUIRE(ClassifyTexMemoMiss(keys, stamps, 1, b, 5) == TexMemoMiss::kNewDwords);
  }
  {
    const FetchDwords keys[1] = {a};
    const uint64_t stamps[1] = {5};
    REQUIRE(ClassifyTexMemoMiss(keys, stamps, 1, b, 5) == TexMemoMiss::kConflict);
  }
  {
    const FetchDwords keys[2] = {a, b};
    const uint64_t stamps[2] = {5, 0};
    REQUIRE(ClassifyTexMemoMiss(keys, stamps, 2, c, 5) == TexMemoMiss::kNewDwords);
    const uint64_t live[2] = {5, 5};
    REQUIRE(ClassifyTexMemoMiss(keys, live, 2, c, 5) == TexMemoMiss::kConflict);
    const uint64_t stale_b[2] = {5, 3};
    REQUIRE(ClassifyTexMemoMiss(keys, stale_b, 2, b, 5) == TexMemoMiss::kGeneration);
    const uint64_t empty[2] = {0, 0};
    REQUIRE(ClassifyTexMemoMiss(keys, empty, 2, a, 5) == TexMemoMiss::kEmpty);
  }
}

TEST_CASE("l101 creation without a bump keeps lookups correct", "[l101]") {
  // Model of TextureCache::FindOrCreateTexture: key -> texture id; a texture
  // is created on a miss, destroyed (evicted) at random with a bump. The memo
  // payload is the texture id; v2 does not bump on creation. Every memo hit
  // must equal the slow lookup (what d3d12_fetch_identity_verify checks).
  for (uint32_t seed = 1; seed <= 20; ++seed) {
    std::mt19937 rng(seed);
    FetchIdentityMemo2Way<uint64_t, 5> memo;
    FetchIdentityGeneration generation;
    std::map<FetchDwords, uint64_t> textures;
    uint64_t next_id = 1;
    uint64_t creates_nobump = 0, hits = 0;
    auto find_or_create = [&](const FetchDwords& k) {
      auto it = textures.find(k);
      if (it != textures.end()) {
        return it->second;
      }
      ++creates_nobump;  // v2: no bump
      return textures[k] = next_id++;
    };
    for (int step = 0; step < 20000; ++step) {
      const FetchDwords key = Dwords(rng() % 40 + 1);
      if (rng() % 50 == 0 && !textures.empty()) {
        textures.erase(textures.begin());
        generation.Bump();  // destroy
      }
      const uint64_t stamp = generation.Current();
      if (const uint64_t* hit = memo.Find(key, stamp)) {
        ++hits;
        REQUIRE(*hit == find_or_create(key));
        continue;
      }
      const uint64_t id = find_or_create(key);
      memo.Store(key, stamp, id);
    }
    REQUIRE(hits > 1000);
    REQUIRE(creates_nobump > 0);
  }
}

TEST_CASE("l101 MCLA_TEXMEMO lines", "[l101]") {
  TexMemoOptions o;
  o.enabled = true;
  REQUIRE(FormatTexMemoConfigLine(o, 9) ==
          "MCLA_TEXMEMO v=1 kind=config enabled=1 v2=0 verify=0 entries=512 ways=1 frame=9");
  o.v2 = true;
  o.verify = true;
  TexMemoCounters p, c;
  c.lookups = 100;
  c.hits = 60;
  c.mismatch = 0;
  c.miss = {1, 2, 3, 34};
  c.bumps = {5, 6, 7, 8};
  c.creates_nobump = 9;
  p.lookups = 10;
  p.hits = 5;
  p.bumps[0] = 1;
  REQUIRE(FormatTexMemoLine("minute", 4, p, c, o) ==
          "MCLA_TEXMEMO v=1 reason=minute seq=4 enabled=1 v2=1 verify=1 entries=4096 ways=2 "
          "lookups=90 hits=55 miss_generation=1 miss_empty=2 miss_conflict=3 miss_new_dwords=34 "
          "mismatch=0 bumps_create=4 bumps_destroy=6 bumps_resolve=7 bumps_other=8 "
          "creates_nobump=9");
  // Counters that go back print 0.
  const std::string back = FormatTexMemoLine("f10", 5, c, p, o);
  REQUIRE(back.find(" lookups=0 hits=0 ") != std::string::npos);
  STATIC_REQUIRE(size_t(FetchBumpReason::kCount) == 4);
}

// ---------------------------------------------------------------------------
// T2 verifier classes
// ---------------------------------------------------------------------------

TEST_CASE("l101 cb mismatch classes", "[l101]") {
  REQUIRE(ClassifyCbMismatch(64, 0) == CbMismatchClass::kNewSizeZero);
  REQUIRE(ClassifyCbMismatch(0, 0) == CbMismatchClass::kNewSizeZero);
  REQUIRE(ClassifyCbMismatch(64, 32) == CbMismatchClass::kSizeChangedNonzero);
  REQUIRE(ClassifyCbMismatch(0, 32) == CbMismatchClass::kSizeChangedNonzero);
  REQUIRE(ClassifyCbMismatch(64, 64) == CbMismatchClass::kSameSizeDiffBytes);

  ConstantSkipVerifier v;
  CpL100Counters c;
  std::array<uint8_t, 64> a{}, b{};
  b[3] = 1;
  // The l100 false-positive mechanism: a stage's map becomes empty without
  // marking the shadow (a would-skip write marked only the real buffer), so
  // the real path uploads 0 bytes after a non-empty upload.
  NoteConstantUpload(CbKind::kFloatVertex, v.OnUploadClassified(CbKind::kFloatVertex, a.data(), 64),
                     c);
  NoteConstantUpload(CbKind::kFloatVertex, v.OnUploadClassified(CbKind::kFloatVertex, a.data(), 0),
                     c);
  REQUIRE(c.cb_mismatch == 1);
  REQUIRE(c.cb_mm[size_t(CbKind::kFloatVertex)][size_t(CbMismatchClass::kNewSizeZero)] == 1);
  // Same size, other bytes: the real stale-draw class.
  NoteConstantUpload(CbKind::kFloatPixel, v.OnUploadClassified(CbKind::kFloatPixel, a.data(), 64),
                     c);
  NoteConstantUpload(CbKind::kFloatPixel, v.OnUploadClassified(CbKind::kFloatPixel, b.data(), 64),
                     c);
  REQUIRE(c.cb_mm[size_t(CbKind::kFloatPixel)][size_t(CbMismatchClass::kSameSizeDiffBytes)] == 1);
  // Size change, both non-empty.
  NoteConstantUpload(CbKind::kBoolLoop, v.OnUploadClassified(CbKind::kBoolLoop, a.data(), 64), c);
  NoteConstantUpload(CbKind::kBoolLoop, v.OnUploadClassified(CbKind::kBoolLoop, a.data(), 32), c);
  REQUIRE(c.cb_mm[size_t(CbKind::kBoolLoop)][size_t(CbMismatchClass::kSizeChangedNonzero)] == 1);
  // Saved and needed uploads are not mismatches; the split sums to the total.
  NoteConstantUpload(CbKind::kBoolLoop, v.OnUploadClassified(CbKind::kBoolLoop, a.data(), 32), c);
  v.MarkAllStale();
  NoteConstantUpload(CbKind::kBoolLoop, v.OnUploadClassified(CbKind::kBoolLoop, b.data(), 64), c);
  REQUIRE(c.cb_saved == 1);
  uint64_t sum = 0;
  for (const auto& kind : c.cb_mm) {
    for (uint64_t n : kind) {
      sum += n;
    }
  }
  REQUIRE(sum == c.cb_mismatch);
  REQUIRE(c.cb_mismatch == 3);
  // OnUpload keeps its l100 result.
  ConstantSkipVerifier w;
  REQUIRE(w.OnUpload(CbKind::kFloatVertex, a.data(), 64) == ConstantSkipVerifier::Upload::kNeeded);
  REQUIRE(w.OnUpload(CbKind::kFloatVertex, a.data(), 0) == ConstantSkipVerifier::Upload::kMismatch);
}

// ---------------------------------------------------------------------------
// T3 render-target Update memo
// ---------------------------------------------------------------------------

namespace {

RtUpdateInputs SampleInputs() {
  RtUpdateInputs in;
  for (size_t i = 0; i < in.values.size(); ++i) {
    in.values[i] = uint32_t(0x1000 + i * 7);
  }
  in.vertex_shader = 0xABC0;
  return in;
}

RtUpdateContext SampleContext() {
  RtUpdateContext ctx;
  ctx.host_render_targets = true;
  ctx.cpu_vertex_extent = false;
  ctx.epoch = 50;
  ctx.copy_epoch = 3;
  ctx.submission = 9;
  ctx.frame = 12;
  return ctx;
}

}  // namespace

TEST_CASE("l101 rt memo predicate and miss order", "[l101]") {
  RtUpdateMemo memo;
  RtMemoCounters c;
  const RtUpdateInputs in = SampleInputs();
  RtUpdateContext ctx = SampleContext();
  REQUIRE(memo.Miss(in, ctx) == RtMemoMiss::kFirst);
  memo.Record(in, ctx, true);
  REQUIRE(memo.Miss(in, ctx) == RtMemoMiss::kCount);
  REQUIRE(memo.Decide(in, ctx, c));
  REQUIRE(c.hits == 1);
  REQUIRE(c.lookups == 1);

  // Every input value matters, compared exactly.
  for (size_t i = 0; i < in.values.size(); ++i) {
    RtUpdateInputs other = in;
    other.values[i] ^= 1;
    REQUIRE(memo.Miss(other, ctx) == RtMemoMiss::kInputs);
  }
  {
    RtUpdateInputs other = in;
    other.vertex_shader = 0xABC8;
    REQUIRE(memo.Miss(other, ctx) == RtMemoMiss::kInputs);
  }
  // The context rules, each alone.
  auto miss_with = [&](auto&& change) {
    RtUpdateContext x = ctx;
    change(x);
    return memo.Miss(in, x);
  };
  REQUIRE(miss_with([](RtUpdateContext& x) { x.host_render_targets = false; }) ==
          RtMemoMiss::kPath);
  REQUIRE(miss_with([](RtUpdateContext& x) { x.cpu_vertex_extent = true; }) == RtMemoMiss::kCpuVs);
  REQUIRE(miss_with([](RtUpdateContext& x) { ++x.epoch; }) == RtMemoMiss::kEpoch);
  REQUIRE(miss_with([](RtUpdateContext& x) { ++x.copy_epoch; }) == RtMemoMiss::kCopy);
  REQUIRE(miss_with([](RtUpdateContext& x) { ++x.submission; }) == RtMemoMiss::kSubmission);
  REQUIRE(miss_with([](RtUpdateContext& x) { ++x.frame; }) == RtMemoMiss::kFrame);
  // Order: path before cpu_vs before everything else.
  REQUIRE(miss_with([](RtUpdateContext& x) {
            x.cpu_vertex_extent = true;
            x.host_render_targets = false;
            ++x.epoch;
          }) == RtMemoMiss::kPath);
  {
    RtUpdateInputs other = in;
    other.values[0] ^= 1;
    RtUpdateContext x = ctx;
    ++x.epoch;
    REQUIRE(memo.Miss(other, x) == RtMemoMiss::kInputs);
  }
  // Transfers in the previous Update: no skip.
  memo.Record(in, ctx, false);
  REQUIRE(memo.Miss(in, ctx) == RtMemoMiss::kTransfers);
  // A clip_disable draw is never recorded as valid.
  RtUpdateContext cpu = ctx;
  cpu.cpu_vertex_extent = true;
  memo.Record(in, cpu, true);
  REQUIRE(!memo.valid());
  REQUIRE(memo.Miss(in, ctx) == RtMemoMiss::kFirst);
  // Invalidate (a failed Update or a switch).
  memo.Record(in, ctx, true);
  REQUIRE(memo.valid());
  memo.Invalidate();
  REQUIRE(memo.Miss(in, ctx) == RtMemoMiss::kFirst);
  // Decide counts the first miss reason.
  RtMemoCounters d;
  REQUIRE(!memo.Decide(in, ctx, d));
  REQUIRE(d.miss[size_t(RtMemoMiss::kFirst)] == 1);
  REQUIRE(d.hits == 0);
}

TEST_CASE("l101 rt memo epoch model", "[l101]") {
  // Model: a cache whose state changes only through events that bump the
  // epoch (ownership change, resolve, creation, submission, frame). A skip
  // is taken only when nothing bumped since the recorded Update; the model's
  // Update result then equals the recorded one.
  std::mt19937 rng(7);
  RtUpdateMemo memo;
  RtMemoCounters c;
  uint64_t epoch = 1, submission = 1, frame = 1;
  uint64_t cache_state = 0;  // what Update would compute from inputs + state
  RtUpdateInputs last_in = SampleInputs();
  uint64_t recorded_state = ~uint64_t(0);
  for (int step = 0; step < 50000; ++step) {
    const uint32_t ev = rng() % 100;
    if (ev < 3) {
      ++epoch;
      ++cache_state;  // e.g. a resolve changed ownership
    } else if (ev < 4) {
      ++submission;
      ++epoch;
    } else if (ev < 5) {
      ++frame;
    }
    RtUpdateInputs in = last_in;
    if (rng() % 10 == 0) {
      in.values[rng() % in.values.size()] = rng();
    }
    RtUpdateContext ctx = SampleContext();
    ctx.epoch = epoch;
    ctx.submission = submission;
    ctx.frame = frame;
    const uint64_t result = cache_state * 1000003u + in.values[0] + in.values[5] * 3;
    if (memo.Decide(in, ctx, c)) {
      REQUIRE(result == recorded_state);
    } else {
      // The full Update: bumps the epoch itself (ChangeOwnership), recorded after.
      ++epoch;
      ctx.epoch = epoch;
      memo.Record(in, ctx, true);
      recorded_state = result;
    }
    last_in = in;
  }
  REQUIRE(c.hits > 10000);
}

TEST_CASE("l101 rt memo verify comparison", "[l101]") {
  RtUpdateState a;
  a.bound_bits = 0b11;
  a.formats = {1, 2, 0, 0, 0};
  a.key = 77;
  a.used = {10, 20, 0, 0, 0};
  a.transfers_empty = true;
  a.commands = 500;
  a.barriers = 2;
  auto any = [](const std::array<bool, size_t(RtMemoMismatch::kCount)>& m) {
    for (bool b : m) {
      if (b) {
        return true;
      }
    }
    return false;
  };
  REQUIRE(!any(CompareRtUpdateStates(true, a, a)));
  auto only = [&](RtUpdateState b, RtMemoMismatch kind, bool ok = true) {
    const auto m = CompareRtUpdateStates(ok, a, b);
    REQUIRE(m[size_t(kind)]);
    return m;
  };
  RtUpdateState b = a;
  REQUIRE(CompareRtUpdateStates(false, a, a)[size_t(RtMemoMismatch::kFailed)]);
  b = a;
  b.bound_bits = 0b111;
  only(b, RtMemoMismatch::kBound);
  b = a;
  b.formats[1] = 3;
  only(b, RtMemoMismatch::kFormats);
  b = a;
  b.key = 78;
  only(b, RtMemoMismatch::kKey);
  b = a;
  b.used[2] = 5;
  {
    const auto m = only(b, RtMemoMismatch::kUsed);
    REQUIRE(!m[size_t(RtMemoMismatch::kDepth)]);
  }
  b = a;
  b.used[0] = 11;
  only(b, RtMemoMismatch::kDepth);
  b = a;
  b.transfers_empty = false;
  only(b, RtMemoMismatch::kTransfers);
  b = a;
  b.commands = 501;
  only(b, RtMemoMismatch::kCommands);
  b = a;
  b.barriers = 3;
  only(b, RtMemoMismatch::kCommands);
}

TEST_CASE("l101 MCLA_CP_L101 lines", "[l101]") {
  RtMemoOptions o;
  o.verify = true;
  REQUIRE(FormatRtMemoConfigLine(o, 5) ==
          "MCLA_CP_L101 v=1 kind=config rt_memo=0 rt_memo_verify=1 frame=5");
  RtMemoCounters p, c;
  c.lookups = 100;
  c.hits = 90;
  c.verified = 90;
  for (size_t i = 0; i < c.miss.size(); ++i) {
    c.miss[i] = i;
  }
  c.mismatch[size_t(RtMemoMismatch::kCommands)] = 2;
  p.lookups = 50;
  REQUIRE(FormatCpL101Line("minute", 3, p, c, o) ==
          "MCLA_CP_L101 v=1 reason=minute seq=3 rt_memo=0 rt_memo_verify=1 rt_lookups=50 "
          "rt_memo_hits=90 rt_verified=90 rt_miss=path:0,cpu_vs:1,first:2,inputs:3,epoch:4,"
          "copy:5,submission:6,frame:7,transfers:8 rt_mm=failed:0,bound:0,formats:0,key:0,"
          "used:0,depth:0,transfers:0,cmds:2");
  STATIC_REQUIRE(size_t(RtInput::kCount) == 20);
}
