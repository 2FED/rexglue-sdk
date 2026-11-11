#pragma once

#include <array>
#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::ui {

// l92 (M11 KI-076): d3d12_present_stats. Once a minute one line
//   MCLA_PRESENT_STATS v=1 ...
// with the monitor refresh, the swap-chain flags, the presents, a
// refreshes-per-displayed-frame histogram from IDXGISwapChain::
// GetFrameStatistics (PresentCount / SyncRefreshCount deltas between two
// samples, one sample after every present) and a CPU present-interval
// histogram. Pure (no OS calls); unit-tested in
// tests/unit/graphics/l92_probes_test.cpp.

inline constexpr uint32_t kPresentStatsLineVersion = 1;
inline constexpr uint64_t kPresentStatsMinuteUs = 60ull * 1000 * 1000;

// CPU interval buckets: [0,8) [8,12) [12,17) [17,21) [21,26) [26,34) [34,50)
// [50,100) [100,inf) ms.
inline constexpr std::array<uint32_t, 8> kPresentIntervalBucketUpperUs = {
    8000, 12000, 17000, 21000, 26000, 34000, 50000, 100000};
inline constexpr size_t kPresentIntervalBuckets = kPresentIntervalBucketUpperUs.size() + 1;

inline size_t PresentIntervalBucket(uint64_t interval_us) {
  for (size_t i = 0; i < kPresentIntervalBucketUpperUs.size(); ++i) {
    if (interval_us < kPresentIntervalBucketUpperUs[i]) {
      return i;
    }
  }
  return kPresentIntervalBucketUpperUs.size();
}

// One GetFrameStatistics sample.
enum class PresentStatsSample : uint8_t {
  kOk,
  // DXGI_ERROR_FRAME_STATISTICS_DISJOINT: the counters restarted (mode change,
  // occlusion, another app's exclusive use); the baseline is dropped.
  kDisjoint,
  // Any other failure (for example not supported in this present mode yet).
  kFailed,
};

struct PresentStatsAccumulator {
  uint64_t presents = 0;
  std::array<uint64_t, kPresentIntervalBuckets> interval_hist{};
  uint64_t interval_us_max = 0;
  // Displayed frames by refreshes between two displayed frames: 0 (same
  // refresh), 1, 2, 3, 4+.
  std::array<uint64_t, 5> refreshes_per_frame{};
  uint64_t displayed = 0;
  // Samples where PresentCount advanced by more than one: presents displayed
  // between two samples or never displayed (skipped_presents = advance - 1).
  uint64_t multi = 0;
  uint64_t skipped_presents = 0;
  uint64_t disjoint = 0;
  uint64_t stats_failed = 0;
  // Baselines kept across minutes.
  bool have_baseline = false;
  uint32_t last_present_count = 0;
  uint32_t last_sync_refresh_count = 0;
  uint64_t last_present_us = 0;
  uint64_t minute_start_us = 0;

  void NotePresent(uint64_t now_us) {
    ++presents;
    if (last_present_us && now_us >= last_present_us) {
      const uint64_t interval = now_us - last_present_us;
      ++interval_hist[PresentIntervalBucket(interval)];
      interval_us_max = interval > interval_us_max ? interval : interval_us_max;
    }
    last_present_us = now_us;
    if (!minute_start_us) {
      minute_start_us = now_us;
    }
  }

  void NoteStatistics(PresentStatsSample sample, uint32_t present_count,
                      uint32_t sync_refresh_count) {
    if (sample == PresentStatsSample::kDisjoint) {
      ++disjoint;
      have_baseline = false;
      return;
    }
    if (sample == PresentStatsSample::kFailed) {
      ++stats_failed;
      return;
    }
    if (!have_baseline) {
      have_baseline = true;
      last_present_count = present_count;
      last_sync_refresh_count = sync_refresh_count;
      return;
    }
    // Unsigned 32-bit deltas (DXGI counters wrap).
    const uint32_t presents_delta = present_count - last_present_count;
    const uint32_t refresh_delta = sync_refresh_count - last_sync_refresh_count;
    if (!presents_delta) {
      // No new frame on screen since the last sample.
      return;
    }
    last_present_count = present_count;
    last_sync_refresh_count = sync_refresh_count;
    displayed += presents_delta;
    if (presents_delta == 1) {
      ++refreshes_per_frame[refresh_delta >= 4 ? 4 : refresh_delta];
    } else {
      ++multi;
      skipped_presents += presents_delta - 1;
    }
  }

  bool MinuteDue(uint64_t now_us) const {
    return minute_start_us && now_us >= minute_start_us + kPresentStatsMinuteUs;
  }

  // The minute counters restart; the baselines stay.
  void ResetMinute(uint64_t now_us) {
    presents = 0;
    interval_hist = {};
    interval_us_max = 0;
    refreshes_per_frame = {};
    displayed = 0;
    multi = 0;
    skipped_presents = 0;
    disjoint = 0;
    stats_failed = 0;
    minute_start_us = now_us;
  }

  std::string FormatLine(uint32_t refresh_hz, bool tearing, uint32_t sync_interval,
                         uint32_t swap_chain_flags) const {
    std::string hist;
    for (size_t i = 0; i < interval_hist.size(); ++i) {
      hist += fmt::format("{}{}", i ? "," : "", interval_hist[i]);
    }
    return fmt::format(
        "MCLA_PRESENT_STATS v={} refresh_hz={} tearing={} sync_interval={} "
        "swap_chain_flags=0x{:X} presents={} displayed={} rpf0={} rpf1={} rpf2={} rpf3={} "
        "rpf4p={} multi={} skipped={} disjoint={} stats_failed={} interval_max_ms={:.1f} "
        "int_bounds_ms=8,12,17,21,26,34,50,100 int_hist={}",
        kPresentStatsLineVersion, refresh_hz, int(tearing), sync_interval, swap_chain_flags,
        presents, displayed, refreshes_per_frame[0], refreshes_per_frame[1], refreshes_per_frame[2],
        refreshes_per_frame[3], refreshes_per_frame[4], multi, skipped_presents, disjoint,
        stats_failed, double(interval_us_max) / 1000.0, hist);
  }
};

// d3d12_present_sync_interval: the Present sync interval (0 or 1) and whether
// DXGI_PRESENT_ALLOW_TEARING may be passed (only with interval 0).
inline uint32_t PresentSyncInterval(int32_t cvar) {
  return cvar >= 1 ? 1u : 0u;
}
inline bool PresentMayPassAllowTearing(uint32_t sync_interval, bool swap_chain_allows_tearing) {
  return swap_chain_allows_tearing && sync_interval == 0;
}

}  // namespace rex::ui
