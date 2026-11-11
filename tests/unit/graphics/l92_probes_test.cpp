#include <catch2/catch_test_macros.hpp>
#include <rex/graphics/util/occlusion_query_stats.h>
#include <rex/graphics/util/readback_slots.h>
#include <rex/ui/present_stats.h>

#include <cstdint>
#include <string>
#include <vector>

namespace rex::graphics::test {

namespace {

// One key resolved once per frame in some mode, previous slot always usable,
// never exempt: returns the frames whose resolve copied to guest memory and
// the held count.
struct InjectRun {
  std::vector<uint64_t> copy_frames;
  uint64_t held = 0;
};

InjectRun RunCadence(uint32_t inject, uint64_t frames, uint32_t resolves_per_frame = 1,
                     bool elide = false, bool fenced = false) {
  ReadbackSlotState state;
  uint64_t due = kReadbackAgeInjectNone;
  InjectRun run;
  bool slot_elided[2] = {false, false};
  for (uint64_t frame = 1; frame <= frames; ++frame) {
    for (uint32_t r = 0; r < resolves_per_frame; ++r) {
      ReadbackPlanInput in;
      in.mode = ReadbackPlanMode::kSome;
      in.previous_slot_usable = true;
      in.elide_unread = elide;
      in.fenced_cadence = fenced;
      in.age_inject_frames = inject;
      in.age_inject_due_frame = due;
      in.frame = frame;
      state.slot_elided[0] = slot_elided[0];
      state.slot_elided[1] = slot_elided[1];
      const ReadbackPlan plan = PlanReadbackResolve(state, in);
      // A held copy never reads an elided slot later: the own copy is
      // recorded while the cadence stays due.
      if (plan.age_injected) {
        CHECK(plan.record_gpu);
        CHECK_FALSE(plan.copies_now);
        CHECK_FALSE(plan.cadence);
        CHECK_FALSE(plan.guard_miss);
        ++run.held;
      }
      if (plan.copies_now) {
        CHECK_FALSE(plan.guard_miss);
        run.copy_frames.push_back(frame);
      }
      slot_elided[plan.write_index] = !plan.record_gpu;
      due = plan.next_age_inject_due_frame;
      state.resolves_since_copy = plan.next_resolves_since_copy;
      state.current_index = 1 - plan.write_index;
    }
  }
  return run;
}

}  // namespace

TEST_CASE("l92 age inject 0 keeps the every-4th cadence", "[l92][readback_age_inject]") {
  const InjectRun run = RunCadence(0, 16);
  CHECK(run.held == 0);
  CHECK(run.copy_frames == std::vector<uint64_t>{4, 8, 12, 16});
  // Elision and the fenced arm see the same plan as without the field.
  CHECK(RunCadence(0, 16, 1, true).copy_frames == run.copy_frames);
}

TEST_CASE("l92 age inject holds a due copy for N frames", "[l92][readback_age_inject]") {
  // Due at 4, held 4 and 5, copied at 6 (frame - due >= 2); the cadence
  // restarts: due 10, held 10 and 11, copied 12, due (and held) 16.
  const InjectRun two = RunCadence(2, 16);
  CHECK(two.copy_frames == std::vector<uint64_t>{6, 12});
  CHECK(two.held == 5);
  const InjectRun one = RunCadence(1, 12);
  CHECK(one.copy_frames == std::vector<uint64_t>{5, 10});
  // Several resolves per frame: the hold is in frames, not resolves.
  const InjectRun multi = RunCadence(2, 8, 3);
  REQUIRE_FALSE(multi.copy_frames.empty());
  // First due at resolve 4 = frame 2; copied at the first resolve of frame 4.
  CHECK(multi.copy_frames.front() == 4);
  // With elision on, a held copy still records its own GPU copy.
  const InjectRun elided = RunCadence(2, 16, 1, true);
  CHECK(elided.copy_frames == two.copy_frames);
}

TEST_CASE("l92 age inject ends on any copy and ignores own-slot resolves",
          "[l92][readback_age_inject]") {
  ReadbackSlotState state;
  state.resolves_since_copy = 3;
  ReadbackPlanInput in;
  in.mode = ReadbackPlanMode::kSome;
  in.previous_slot_usable = true;
  in.age_inject_frames = 4;
  in.frame = 10;
  ReadbackPlan held = PlanReadbackResolve(state, in);
  CHECK(held.age_injected);
  CHECK(held.next_age_inject_due_frame == 10);
  CHECK(held.next_resolves_since_copy == 3);
  // A forced resolve (own slot) copies now and clears the hold.
  in.age_inject_due_frame = 10;
  in.frame = 11;
  in.force_unless_miss = true;
  ReadbackPlan forced = PlanReadbackResolve(state, in);
  CHECK_FALSE(forced.age_injected);
  CHECK(forced.copies_now);
  CHECK(forced.next_age_inject_due_frame == kReadbackAgeInjectNone);
  // A miss copies too.
  in.force_unless_miss = false;
  in.previous_slot_usable = false;
  ReadbackPlan miss = PlanReadbackResolve(state, in);
  CHECK(miss.copies_now);
  CHECK(miss.next_age_inject_due_frame == kReadbackAgeInjectNone);
  // Full mode is untouched.
  in.mode = ReadbackPlanMode::kFull;
  ReadbackPlan full = PlanReadbackResolve(state, in);
  CHECK_FALSE(full.age_injected);
  CHECK(full.wait_full);
  // A stale held-since frame from long ago releases immediately.
  in.mode = ReadbackPlanMode::kSome;
  in.previous_slot_usable = true;
  in.age_inject_due_frame = 2;
  in.frame = 500;
  ReadbackPlan stale = PlanReadbackResolve(state, in);
  CHECK_FALSE(stale.age_injected);
  CHECK(stale.copies_now);
  // Fenced cadence: a released hold with an unfenced slot defers as before.
  in.fenced_cadence = true;
  in.previous_polled = ReadbackPreviousSlot::kUnfenced;
  ReadbackPlan deferred = PlanReadbackResolve(state, in);
  CHECK(deferred.cadence_deferred);
  CHECK(deferred.next_age_inject_due_frame == kReadbackAgeInjectNone);
}

TEST_CASE("l92 occlusion query result decision and fields", "[l92][occlusion_query]") {
  CHECK(OcclusionQueryBoundMs(0) == 0);
  CHECK(OcclusionQueryBoundMs(-3) == 0);
  CHECK(OcclusionQueryBoundMs(4) == 4);
  // Unbounded: reached reads, a failure is the fallback (as before).
  CHECK(DecideOcclusionQueryResult(0, true, true) == OcclusionQueryResult::kRead);
  CHECK(DecideOcclusionQueryResult(0, false, true) == OcclusionQueryResult::kFallback);
  CHECK(DecideOcclusionQueryResult(0, false, false) == OcclusionQueryResult::kFallback);
  // Bounded: a timeout returns the previous result when there is one.
  CHECK(DecideOcclusionQueryResult(4, true, false) == OcclusionQueryResult::kRead);
  CHECK(DecideOcclusionQueryResult(4, false, true) == OcclusionQueryResult::kPrevious);
  CHECK(DecideOcclusionQueryResult(4, false, false) == OcclusionQueryResult::kFallback);

  OcclusionQueryStats s;
  s.begins = 3;
  s.ends = 3;
  s.NoteDrain(1500);
  s.NoteDrain(500);
  s.NoteDrain(250);
  s.fake_results = 1;
  CHECK(s.drains == 3);
  CHECK(s.drain_us_total == 2250);
  CHECK(s.drain_us_max == 1500);
  CHECK(FormatOcclusionQueryFields(s, 0) ==
        " oq_begin=3 oq_end=3 oq_drains=3 oq_drain_ms_total=2.250 oq_drain_ms_max=1.500 "
        "oq_fake_results=1 oq_bounded_ms=0 oq_timeouts=0 oq_previous=0");
  CHECK(FormatReadbackAgeInjectFields(7, 2) == " rb_age_inject=2 rb_age_injected=7");
}

TEST_CASE("l92 present interval bucketing", "[l92][present_stats]") {
  using rex::ui::PresentIntervalBucket;
  CHECK(PresentIntervalBucket(0) == 0);
  CHECK(PresentIntervalBucket(7999) == 0);
  CHECK(PresentIntervalBucket(8000) == 1);
  CHECK(PresentIntervalBucket(16667) == 2);
  CHECK(PresentIntervalBucket(17000) == 3);
  CHECK(PresentIntervalBucket(22222) == 4);
  CHECK(PresentIntervalBucket(33333) == 5);
  CHECK(PresentIntervalBucket(34000) == 6);
  CHECK(PresentIntervalBucket(99999) == 7);
  CHECK(PresentIntervalBucket(100000) == 8);
  CHECK(PresentIntervalBucket(5000000) == 8);

  rex::ui::PresentStatsAccumulator a;
  a.NotePresent(1000000);
  a.NotePresent(1016667);
  a.NotePresent(1050000);
  CHECK(a.presents == 3);
  CHECK(a.interval_hist[2] == 1);
  CHECK(a.interval_hist[5] == 1);
  CHECK(a.interval_us_max == 33333);
  CHECK_FALSE(a.MinuteDue(1050000));
  CHECK(a.MinuteDue(1000000 + rex::ui::kPresentStatsMinuteUs));
}

TEST_CASE("l92 present statistics deltas", "[l92][present_stats]") {
  using rex::ui::PresentStatsSample;
  rex::ui::PresentStatsAccumulator a;
  // The first sample is the baseline only.
  a.NoteStatistics(PresentStatsSample::kOk, 100, 1000);
  CHECK(a.displayed == 0);
  // 45 fps on 60 Hz: 1, 1, 2 refreshes per frame.
  a.NoteStatistics(PresentStatsSample::kOk, 101, 1001);
  a.NoteStatistics(PresentStatsSample::kOk, 102, 1002);
  a.NoteStatistics(PresentStatsSample::kOk, 103, 1004);
  // No new frame on screen yet.
  a.NoteStatistics(PresentStatsSample::kOk, 103, 1004);
  // A long hold and a skipped present.
  a.NoteStatistics(PresentStatsSample::kOk, 104, 1009);
  a.NoteStatistics(PresentStatsSample::kOk, 107, 1011);
  CHECK(a.displayed == 7);
  CHECK(a.refreshes_per_frame[1] == 2);
  CHECK(a.refreshes_per_frame[2] == 1);
  CHECK(a.refreshes_per_frame[4] == 1);
  CHECK(a.multi == 1);
  CHECK(a.skipped_presents == 2);
  // Disjoint drops the baseline; the next sample only re-bases.
  a.NoteStatistics(PresentStatsSample::kDisjoint, 0, 0);
  CHECK(a.disjoint == 1);
  a.NoteStatistics(PresentStatsSample::kOk, 5, 20);
  CHECK(a.displayed == 7);
  a.NoteStatistics(PresentStatsSample::kOk, 6, 23);
  CHECK(a.refreshes_per_frame[3] == 1);
  a.NoteStatistics(PresentStatsSample::kFailed, 0, 0);
  CHECK(a.stats_failed == 1);
  // 32-bit wrap.
  rex::ui::PresentStatsAccumulator w;
  w.NoteStatistics(PresentStatsSample::kOk, 0xFFFFFFFFu, 0xFFFFFFFEu);
  w.NoteStatistics(PresentStatsSample::kOk, 0, 0);
  CHECK(w.displayed == 1);
  CHECK(w.refreshes_per_frame[2] == 1);
  // The minute reset keeps the baseline.
  a.ResetMinute(5);
  CHECK(a.displayed == 0);
  CHECK(a.have_baseline);
  a.NoteStatistics(PresentStatsSample::kOk, 7, 24);
  CHECK(a.refreshes_per_frame[1] == 1);
  CHECK(a.FormatLine(60, false, 0, 0) ==
        "MCLA_PRESENT_STATS v=1 refresh_hz=60 tearing=0 sync_interval=0 swap_chain_flags=0x0 "
        "presents=0 displayed=1 rpf0=0 rpf1=1 rpf2=0 rpf3=0 rpf4p=0 multi=0 skipped=0 "
        "disjoint=0 stats_failed=0 interval_max_ms=0.0 "
        "int_bounds_ms=8,12,17,21,26,34,50,100 int_hist=0,0,0,0,0,0,0,0,0");
}

TEST_CASE("l92 present sync interval and tearing flag", "[l92][present_stats]") {
  CHECK(rex::ui::PresentSyncInterval(0) == 0);
  CHECK(rex::ui::PresentSyncInterval(1) == 1);
  CHECK(rex::ui::PresentSyncInterval(-1) == 0);
  CHECK(rex::ui::PresentMayPassAllowTearing(0, true));
  CHECK_FALSE(rex::ui::PresentMayPassAllowTearing(1, true));
  CHECK_FALSE(rex::ui::PresentMayPassAllowTearing(0, false));
}

}  // namespace rex::graphics::test
