#pragma once

// l99 (M11, docs/evidence/M11-l99-sdk-hitch-20261113.md): texture cache churn
// counters, the recent-evictions table behind `recreates`, and the eviction
// rule with the texture_cache_memory_limit_min_age (texture_cache_min_age_ms)
// hold. Pure; unit-tested in tests/unit/graphics/texture_churn_test.cpp.
//
// Background (docs/evidence/M11-l98-pc-auto-soak-analysis-20261113.md): on an
// 8 GB card over its DXGI budget the host steps the hard limit down to the
// soft limit, so TextureCache::CompletedSubmissionUpdated destroys the least
// recently used texture as soon as its last submission completed, even when
// it was used a frame ago; 2-9 k texture creations per minute followed.

#include <cstddef>
#include <cstdint>
#include <limits>
#include <string>
#include <vector>

#include <fmt/format.h>

namespace rex::graphics {

// Cumulative, CP thread (the texture cache's owner thread).
struct TextureChurnCounters {
  uint64_t creates = 0;          // texture objects created (FindOrCreateTexture)
  uint64_t create_us = 0;        // their resource creation time (D3D12)
  uint64_t create_failures = 0;  // CreateTexture returned null
  uint64_t loads = 0;            // texture data loads (CommitPreparedTextureLoad)
  uint64_t evicts = 0;           // textures destroyed by the memory limits
  uint64_t evict_bytes = 0;
  uint64_t recreates = 0;      // created again within kTextureRecreateWindowMs
  uint64_t min_age_stops = 0;  // trim passes stopped by the minimum age
};

inline TextureChurnCounters TextureChurnDelta(const TextureChurnCounters& before,
                                              const TextureChurnCounters& after) {
  auto d = [](uint64_t a, uint64_t b) { return b >= a ? b - a : 0; };
  TextureChurnCounters r;
  r.creates = d(before.creates, after.creates);
  r.create_us = d(before.create_us, after.create_us);
  r.create_failures = d(before.create_failures, after.create_failures);
  r.loads = d(before.loads, after.loads);
  r.evicts = d(before.evicts, after.evicts);
  r.evict_bytes = d(before.evict_bytes, after.evict_bytes);
  r.recreates = d(before.recreates, after.recreates);
  r.min_age_stops = d(before.min_age_stops, after.min_age_stops);
  return r;
}

// A texture created again within this long after its eviction is a recreate.
inline constexpr uint64_t kTextureRecreateWindowMs = 30000;
// Direct-mapped by the texture key hash (power of two). A collision replaces
// the older entry, so `recreates` is a lower bound.
inline constexpr size_t kTextureRecentEvictionSlots = 4096;

class RecentTextureEvictions {
 public:
  RecentTextureEvictions() : slots_(kTextureRecentEvictionSlots) {}

  void NoteEviction(uint64_t key_hash, uint64_t now_ms) {
    Slot& slot = slots_[key_hash & (kTextureRecentEvictionSlots - 1)];
    slot.hash = key_hash;
    slot.ms = now_ms;
    slot.used = true;
  }
  // True when the key was evicted within the window (the entry is consumed).
  bool TakeRecreate(uint64_t key_hash, uint64_t now_ms) {
    Slot& slot = slots_[key_hash & (kTextureRecentEvictionSlots - 1)];
    if (!slot.used || slot.hash != key_hash) {
      return false;
    }
    slot.used = false;
    return now_ms >= slot.ms && now_ms - slot.ms <= kTextureRecreateWindowMs;
  }
  void Clear() {
    for (Slot& slot : slots_) {
      slot = {};
    }
  }

 private:
  struct Slot {
    uint64_t hash = 0;
    uint64_t ms = 0;
    bool used = false;
  };
  std::vector<Slot> slots_;
};

// One step of the trim loop for the least recently used texture.
enum class TextureEvictStep : uint8_t {
  kStopUnderLimits,   // usage <= soft and not over hard
  kStopInFlight,      // its last submission has not completed
  kStopSoftLifetime,  // only the soft limit is exceeded and it is younger than the lifetime
  kStopMinAge,        // l99: over the hard limit but younger than the minimum age
  kEvict,
};

struct TextureEvictInputs {
  uint64_t usage_mb = 0;
  uint64_t soft_mb = 0;
  uint64_t hard_mb = 0;
  uint64_t last_usage_submission = 0;
  uint64_t completed_submission = 0;
  uint64_t last_usage_ms = 0;
  uint64_t now_ms = 0;
  uint64_t soft_lifetime_ms = 0;
  // texture_cache_min_age_ms (0 = off, the pre-l99 rule).
  uint64_t min_age_ms = 0;
  // A texture creation failed recently (treated as the device being out of
  // memory): the minimum age does not hold then.
  bool out_of_memory = false;
};

// The pre-l99 rule of TextureCache::CompletedSubmissionUpdated, with the l99
// minimum age added for the hard limit only.
inline TextureEvictStep DecideTextureEvictStep(const TextureEvictInputs& in) {
  const bool hard_exceeded = in.usage_mb > in.hard_mb;
  if (in.usage_mb <= in.soft_mb && !hard_exceeded) {
    return TextureEvictStep::kStopUnderLimits;
  }
  if (in.last_usage_submission > in.completed_submission) {
    return TextureEvictStep::kStopInFlight;
  }
  if (!hard_exceeded && (in.last_usage_ms + in.soft_lifetime_ms) > in.now_ms) {
    return TextureEvictStep::kStopSoftLifetime;
  }
  if (hard_exceeded && in.min_age_ms && !in.out_of_memory &&
      (in.last_usage_ms + in.min_age_ms) > in.now_ms) {
    return TextureEvictStep::kStopMinAge;
  }
  return TextureEvictStep::kEvict;
}

// How long a failed texture creation keeps the minimum age off.
inline constexpr uint64_t kTextureOutOfMemoryHoldMs = 2000;

inline bool TextureOutOfMemoryRecent(uint64_t last_failure_ms, uint64_t now_ms) {
  return last_failure_ms != 0 && now_ms >= last_failure_ms &&
         now_ms - last_failure_ms < kTextureOutOfMemoryHoldMs;
}

inline constexpr uint64_t kTextureEvictAgeNone = std::numeric_limits<uint64_t>::max();

// Appended to MCLA_TEXHEAP v=1 kind=minute (after the l80 fields). d: the
// minute's deltas; evict_age_min_ms: the youngest evicted texture of the
// minute (kTextureEvictAgeNone: none); hard/soft: the effective limits now
// (cvars plus the scaled-resolve allowance).
inline std::string FormatTextureChurnFields(const TextureChurnCounters& d,
                                            uint64_t evict_age_min_ms, uint64_t hard_mb,
                                            uint64_t soft_mb, int32_t min_age_ms) {
  return fmt::format(
      " evicts={} evict_mb={} evict_min_age_s={} recreates={} hard_mb={} soft_mb={} "
      "min_age_ms={} min_age_stops={} tex_loads={} create_failures={}",
      d.evicts, (d.evict_bytes + (1u << 20) - 1) >> 20,
      evict_age_min_ms == kTextureEvictAgeNone
          ? std::string("na")
          : fmt::format("{:.3f}", double(evict_age_min_ms) / 1000.0),
      d.recreates, hard_mb, soft_mb, min_age_ms, d.min_age_stops, d.loads, d.create_failures);
}

}  // namespace rex::graphics
