#pragma once

#include <algorithm>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::graphics {

// l92 (M11 KI-074 side finding): guest occlusion queries. Every guest query
// end (EndGuestOcclusionQuery) ends the submission and waits for the GPU with
// no bound, a full command-processor-to-GPU drain. The counters below are
// always on (MCLA_READBACK v=1 minute and mark lines, after the l91 fields).
// d3d12_occlusion_query_bounded_ms (default 0 = the unbounded wait) bounds
// that wait for a later A/B: on a timeout the query returns the previous
// result of the same guest address (or, without one, the existing fallback
// result), counted. Pure; unit-tested in tests/unit/graphics/l92_probes_test.cpp.

struct OcclusionQueryStats {
  uint64_t begins = 0;
  uint64_t ends = 0;
  uint64_t drains = 0;
  uint64_t drain_us_total = 0;
  uint64_t drain_us_max = 0;
  // Fallback results written by EVENT_WRITE_ZPD (query_occlusion_fake_sample_count).
  uint64_t fake_results = 0;
  // Bounded mode: waits that timed out, and how many returned the previous
  // result of the address.
  uint64_t timeouts = 0;
  uint64_t previous_results = 0;

  void NoteDrain(uint64_t us) {
    ++drains;
    drain_us_total += us;
    drain_us_max = std::max(drain_us_max, us);
  }
};

enum class OcclusionQueryResult : uint8_t {
  // The GPU result is read (the wait reached the query submission).
  kRead,
  // Bounded wait timed out: the previous result of the same address.
  kPrevious,
  // Bounded wait timed out without a previous result (or the unbounded wait
  // failed): the caller's fallback (query_occlusion_fake_sample_count).
  kFallback,
};

inline uint32_t OcclusionQueryBoundMs(int32_t cvar) {
  return cvar > 0 ? uint32_t(cvar) : 0u;
}

// reached: the query submission completed (after the unbounded or bounded
// wait). bound_ms 0 is the unbounded mode, where a failure is a fallback as
// before.
inline OcclusionQueryResult DecideOcclusionQueryResult(uint32_t bound_ms, bool reached,
                                                       bool have_previous) {
  if (reached) {
    return OcclusionQueryResult::kRead;
  }
  if (bound_ms && have_previous) {
    return OcclusionQueryResult::kPrevious;
  }
  return OcclusionQueryResult::kFallback;
}

inline std::string FormatOcclusionQueryFields(const OcclusionQueryStats& s, uint32_t bound_ms) {
  return fmt::format(
      " oq_begin={} oq_end={} oq_drains={} oq_drain_ms_total={:.3f} oq_drain_ms_max={:.3f} "
      "oq_fake_results={} oq_bounded_ms={} oq_timeouts={} oq_previous={}",
      s.begins, s.ends, s.drains, double(s.drain_us_total) / 1000.0,
      double(s.drain_us_max) / 1000.0, s.fake_results, bound_ms, s.timeouts, s.previous_results);
}

// l92 d3d12_readback_age_inject (readback_slots.h): held cadence copies.
inline std::string FormatReadbackAgeInjectFields(uint64_t injected, uint32_t frames) {
  return fmt::format(" rb_age_inject={} rb_age_injected={}", frames, injected);
}

}  // namespace rex::graphics
