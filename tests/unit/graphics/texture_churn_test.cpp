// l99: texture cache churn counters, recreates and the minimum-age hold
// (texture_churn.h).

#include <catch2/catch_test_macros.hpp>

#include <cstdint>
#include <string>

#include <rex/graphics/util/texture_churn.h>

using rex::graphics::DecideTextureEvictStep;
using rex::graphics::FormatTextureChurnFields;
using rex::graphics::RecentTextureEvictions;
using rex::graphics::TextureChurnCounters;
using rex::graphics::TextureChurnDelta;
using rex::graphics::TextureEvictInputs;
using rex::graphics::TextureEvictStep;

namespace {

// The pre-l99 loop body of TextureCache::CompletedSubmissionUpdated: true to
// destroy the texture, false to stop.
bool LegacyEvicts(const TextureEvictInputs& in) {
  const bool hard = in.usage_mb > in.hard_mb;
  if (in.usage_mb <= in.soft_mb && !hard) {
    return false;
  }
  if (in.last_usage_submission > in.completed_submission) {
    return false;
  }
  if (!hard && (in.last_usage_ms + in.soft_lifetime_ms) > in.now_ms) {
    return false;
  }
  return true;
}

}  // namespace

TEST_CASE("Texture churn: min age 0 is exactly the pre-l99 rule",
          "[graphics][texture_churn][l99]") {
  size_t evicts = 0;
  for (uint64_t usage : {100u, 2047u, 2048u, 2049u, 2120u, 2121u, 3000u}) {
    for (uint64_t soft : {2048u, 2120u}) {
      for (uint64_t hard : {2048u, 2120u, 5595u}) {
        for (uint64_t last_sub : {5u, 9u, 10u, 11u}) {
          for (uint64_t last_ms : {0u, 1000u, 69999u, 70000u, 99000u, 99999u, 100000u}) {
            for (bool oom : {false, true}) {
              TextureEvictInputs in;
              in.usage_mb = usage;
              in.soft_mb = soft;
              in.hard_mb = hard;
              in.last_usage_submission = last_sub;
              in.completed_submission = 10;
              in.last_usage_ms = last_ms;
              in.now_ms = 100000;
              in.soft_lifetime_ms = 30000;
              in.min_age_ms = 0;
              in.out_of_memory = oom;
              const TextureEvictStep step = DecideTextureEvictStep(in);
              REQUIRE((step == TextureEvictStep::kEvict) == LegacyEvicts(in));
              REQUIRE(step != TextureEvictStep::kStopMinAge);
              evicts += step == TextureEvictStep::kEvict ? 1 : 0;
            }
          }
        }
      }
    }
  }
  CHECK(evicts > 0);
}

TEST_CASE("Texture churn: the minimum age holds only at the hard limit",
          "[graphics][texture_churn][l99]") {
  TextureEvictInputs in;
  in.usage_mb = 2121;
  in.soft_mb = 2120;
  in.hard_mb = 2120;  // soft == hard: the l98 over-budget state
  in.last_usage_submission = 9;
  in.completed_submission = 10;
  in.now_ms = 100000;
  in.soft_lifetime_ms = 30000;
  in.min_age_ms = 2000;
  in.last_usage_ms = 99000;  // used 1 s ago
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kStopMinAge);
  in.last_usage_ms = 98000;  // exactly 2 s ago: old enough
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kEvict);
  in.last_usage_ms = 98001;
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kStopMinAge);
  in.out_of_memory = true;  // a failed creation: evict anyway
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kEvict);
  in.out_of_memory = false;
  in.last_usage_submission = 11;  // still in flight: stops before the age
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kStopInFlight);
  in.last_usage_submission = 9;
  in.hard_mb = 5595;  // only the soft limit exceeded: the 30 s lifetime rules
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kStopSoftLifetime);
  in.usage_mb = 2000;
  CHECK(DecideTextureEvictStep(in) == TextureEvictStep::kStopUnderLimits);
}

TEST_CASE("Texture churn: out-of-memory hold window", "[graphics][texture_churn][l99]") {
  using rex::graphics::TextureOutOfMemoryRecent;
  CHECK_FALSE(TextureOutOfMemoryRecent(0, 5000));
  CHECK(TextureOutOfMemoryRecent(5000, 5000));
  CHECK(TextureOutOfMemoryRecent(5000, 6999));
  CHECK_FALSE(TextureOutOfMemoryRecent(5000, 7000));
  CHECK_FALSE(TextureOutOfMemoryRecent(5000, 4000));
}

TEST_CASE("Texture churn: recent evictions give recreates", "[graphics][texture_churn][l99]") {
  RecentTextureEvictions recent;
  CHECK_FALSE(recent.TakeRecreate(0x1234, 1000));
  recent.NoteEviction(0x1234, 1000);
  CHECK_FALSE(recent.TakeRecreate(0x5678, 1500));  // another key
  CHECK(recent.TakeRecreate(0x1234, 1500));
  CHECK_FALSE(recent.TakeRecreate(0x1234, 1600));  // consumed
  recent.NoteEviction(0x1234, 1000);
  CHECK(recent.TakeRecreate(0x1234, 1000 + rex::graphics::kTextureRecreateWindowMs));
  recent.NoteEviction(0x1234, 1000);
  CHECK_FALSE(recent.TakeRecreate(0x1234, 1001 + rex::graphics::kTextureRecreateWindowMs));
  // A colliding key (same slot) replaces the older entry: a lower bound.
  const uint64_t a = 7;
  const uint64_t b = 7 + rex::graphics::kTextureRecentEvictionSlots;
  recent.NoteEviction(a, 100);
  recent.NoteEviction(b, 200);
  CHECK_FALSE(recent.TakeRecreate(a, 300));
  CHECK(recent.TakeRecreate(b, 300));
  recent.NoteEviction(a, 100);
  recent.Clear();
  CHECK_FALSE(recent.TakeRecreate(a, 150));
}

TEST_CASE("Texture churn: minute fields", "[graphics][texture_churn][l99]") {
  TextureChurnCounters before;
  before.evicts = 10;
  before.evict_bytes = 5u << 20;
  before.recreates = 1;
  before.loads = 100;
  TextureChurnCounters after = before;
  after.evicts += 4000;
  after.evict_bytes += (300u << 20) + 1;
  after.recreates += 2500;
  after.min_age_stops += 7;
  after.loads += 9000;
  after.create_failures += 1;
  const TextureChurnCounters d = TextureChurnDelta(before, after);
  CHECK(d.evicts == 4000);
  CHECK(d.recreates == 2500);
  CHECK(FormatTextureChurnFields(d, 120, 2120, 2120, 2000) ==
        " evicts=4000 evict_mb=301 evict_min_age_s=0.120 recreates=2500 hard_mb=2120 "
        "soft_mb=2120 min_age_ms=2000 min_age_stops=7 tex_loads=9000 create_failures=1");
  CHECK(FormatTextureChurnFields(TextureChurnCounters{}, rex::graphics::kTextureEvictAgeNone, 5595,
                                 2120, 0) ==
        " evicts=0 evict_mb=0 evict_min_age_s=na recreates=0 hard_mb=5595 soft_mb=2120 "
        "min_age_ms=0 min_age_stops=0 tex_loads=0 create_failures=0");
  CHECK(TextureChurnDelta(after, before).evicts == 0);
}
