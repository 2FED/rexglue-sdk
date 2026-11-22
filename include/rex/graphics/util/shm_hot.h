#pragma once
/**
 * M11 l120 (a2): compare-before-copy for hot shared-memory pages
 * (docs/evidence/M11-l120-sdk-hot-compare-20261122.md, the design of
 * M11-l119-sdk-shm-census-20261120.md section 6.1).
 *
 * A page that the CPU keeps rewriting (uploaded, or found changed, in K of
 * the last 8 frames) is taken out of write protection: the shared memory keeps
 * a CPU copy of the bytes it last copied to the host buffer (the shadow) and,
 * at every request of the page, compares the requested bytes of guest memory
 * with the shadow. Equal: the host buffer already holds them (copies and draws
 * are ordered on one queue). Different: guest -> shadow (whole page), then
 * shadow -> upload buffer, so the uploaded bytes always equal the shadow. The
 * page is never armed, so no write fault and no arm or disarm call happen for
 * it; its valid bit stays clear, so every consumer that checks validity
 * (requests, the l118 vertex-slot check) goes through the compare.
 *
 * This header holds the pure parts: the per-page state machine (history,
 * entry, exit, hysteresis, cooldown), the bounded shadow pool, the compare and
 * the copy order, the counters and the lines. SharedMemory (shared_memory.cpp)
 * owns the integration (locking, eligibility against watches and GPU-written
 * pages, the upload).
 *
 * Threading: everything here is command-processor-thread data except where
 * SharedMemory mirrors it into atomic bitmaps.
 */

#include <array>
#include <bit>
#include <cstdint>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <vector>

#include <fmt/format.h>

#include <rex/perf/perf_split.h>

namespace rex::graphics::shm_hot {

inline constexpr uint32_t kVersion = 1;
inline constexpr uint32_t kPageSizeLog2 = 12;
inline constexpr uint32_t kPageSize = 1u << kPageSizeLog2;
inline constexpr uint32_t kHistoryFrames = 8;  // M of "K of the last M frames"
inline constexpr uint32_t kBadLinesPerSession = 16;
// Slots are allocated in chunks of 1 MiB (256 pages).
inline constexpr uint32_t kChunkSlotsLog2 = 8;
inline constexpr uint32_t kChunkSlots = 1u << kChunkSlotsLog2;

enum class Mode : uint8_t {
  kOff,
  kVerify,  // classification, shadows and compares in parallel; the old path decides
  kOn,      // hot pages are not armed; the compare decides
};
constexpr std::string_view ModeName(Mode m) {
  return m == Mode::kOn ? "on" : (m == Mode::kVerify ? "verify" : "off");
}
// shared_memory_hot_compare_verify wins over shared_memory_hot_compare.
constexpr Mode ModeFromCvars(bool on, bool verify) {
  return verify ? Mode::kVerify : (on ? Mode::kOn : Mode::kOff);
}

struct Options {
  Mode mode = Mode::kOff;
  // M11 l121: false (default) = whole-page compare, the page's write is
  // treated as the fault it replaces (F1, F3); true = the l120 behaviour
  // (only the requested bytes are compared; a change fires the global watches
  // for the page only), kept for an A/B of KI-090 (shared_memory_hot_compare_span).
  bool span = false;
  uint32_t enter_k = 6;            // uploaded / changed in at least this many of the last 8 frames
  uint32_t exit_k = 2;             // hysteresis: a hot page leaves at this many or fewer
  uint32_t exit_equal = 32;        // consecutive equal compares: static data leaves
  uint32_t max_mb = 16;            // shadow budget
  uint32_t cooldown = 8;           // frames before a page that left may enter again
  uint32_t cooldown_refused = 64;  // after a watch, GPU-write or source exit
  uint32_t MaxSlots() const { return max_mb << (20 - kPageSizeLog2); }
};
constexpr uint32_t SanitizeK(int32_t k) {
  return k < 1 ? 1u : (k > 8 ? 8u : uint32_t(k));
}
constexpr uint32_t SanitizeExitEqual(int32_t n) {
  return n < 1 ? 1u : (n > 255 ? 255u : uint32_t(n));
}
constexpr uint32_t SanitizeMaxMb(int32_t mb) {
  return mb < 1 ? 1u : (mb > 256 ? 256u : uint32_t(mb));
}

enum class State : uint8_t {
  kCold,
  kPending,  // classified hot; the shadow is taken at the page's next upload
  kHot,      // has a shadow
};

enum class ExitReason : uint8_t {
  kStatic,  // exit_equal consecutive equal compares
  kCold,    // hysteresis: changed in exit_k or fewer of the last 8 frames
  kWatch,   // a texture or range watch was registered over it
  kGpu,     // a GPU write (resolve, memexport) or a resolve / memexport request
  kSource,  // a request from another source (texture, other)
  kBudget,  // evicted for a newer hot page (shadow budget)
  kStale,   // another path made the page valid (off-thread upload) or a reset
  kMode,    // the mode changed
};
inline constexpr uint32_t kExitReasonCount = 8;
inline constexpr std::string_view kExitReasonNames[kExitReasonCount] = {
    "static", "cold", "watch", "gpu", "src", "budget", "stale", "mode"};

enum class Refusal : uint8_t {
  kTexture,  // a texture or range watch overlaps the page
  kGpu,      // GPU-written data in the page
  kCap,      // the shadow budget is full and nothing could be evicted
  kOther,    // another request source used the page recently (cooldown)
};
inline constexpr uint32_t kRefusalCount = 4;
inline constexpr std::string_view kRefusalNames[kRefusalCount] = {"texture", "gpu", "cap", "other"};

inline constexpr uint32_t kThreadClassCount = 3;  // as shm::kThreadClassNames
inline constexpr std::string_view kThreadClassNames[kThreadClassCount] = {"cp", "render", "other"};

// Cumulative counters (command processor thread, except the atomics that
// SharedMemory folds in at snapshot time).
struct Counters {
  uint64_t frames = 0;
  uint64_t hot_page_frames = 0;  // sum over frames of the hot page count
  uint64_t entries = 0;          // pages classified hot (pending)
  uint64_t shadows_taken = 0;    // pending pages that got their first shadow
  uint64_t exits[kExitReasonCount] = {};
  uint64_t refused[kRefusalCount] = {};
  uint64_t cmp = 0;  // page compares
  uint64_t cmp_bytes = 0;
  uint64_t cmp_ticks = 0;
  uint64_t cmp_same = 0;
  uint64_t cmp_diff = 0;
  // Verify (the old path in force): the compare against the page's validity.
  uint64_t cmp_same_valid = 0;        // agree
  uint64_t cmp_same_invalid = 0;      // false invalidation: the saving
  uint64_t cmp_diff_valid = 0;        // MUST BE 0: a change the protection missed
  uint64_t cmp_diff_invalid = 0;      // agree
  uint64_t cmp_same_but_faulted = 0;  // same bytes although the page faulted since the shadow
  uint64_t copies = 0;                // pages copied guest -> shadow -> upload (on: real; verify:
                                      // the copies the on mode would make)
  uint64_t copy_ticks = 0;
  uint64_t copy_runs = 0;     // upload runs of shadow copies (on)
  uint64_t arms_skipped = 0;  // on: hot copy runs uploaded without an arm; verify: old-path
                              // upload runs of hot pages (the arms the on mode would skip)
  uint64_t global_fires = 0;  // global watch callbacks fired for a changed hot page (on)
  uint64_t stale_marks = 0;   // hot pages made valid by another path (on)
  uint64_t faults_hot[kThreadClassCount] = {};  // write faults on a hot page (atomic, folded in)
  uint64_t bad_lines = 0;
  // M11 l121 (KI-090, docs/evidence/M11-l121-sdk-hot-compare-fixes-20261122.md).
  // Verify: the whole page differs from the shadow although the requested
  // bytes are equal (the l120 span compare would have left stale bytes).
  uint64_t cmp_page_diff_span_same = 0;
  // Verify, MUST BE 0: range-watch callbacks the old path fired from a write
  // fault on a hot page that the lever would not have fired (the page's next
  // compare found the page equal: a same-bytes write).
  uint64_t tex_watch_missed = 0;
  // Verify, MUST BE 0: fires the lever would make although the old path made
  // no CPU invalidation over the page since its shadow.
  uint64_t global_fire_extra = 0;
  // MUST BE 0: lever fires (on: made; verify: would make) whose range holds
  // scaled-resolve pages (a fire with by_gpu=false clears them).
  uint64_t global_fire_cleared = 0;
  // MUST BE 0: kGpu take-outs of a hot page that already has scaled bits.
  uint64_t gpu_exit_after_mark = 0;
  // Emulated write faults (on: made; verify: would make): a whole-page
  // difference of a hot page is invalidated and fired as the write fault it
  // replaces (widened to the 256 KiB block as MemoryInvalidationCallback).
  uint64_t emul_faults = 0;
  uint64_t emul_pages = 0;  // pages of the widened ranges
  uint64_t emul_tex = 0;    // range-watch callbacks fired by them (on)
  uint64_t info_lines = 0;
  // Current values (not deltas).
  uint64_t hot_pages = 0;
  uint64_t pending_pages = 0;
  uint64_t shadow_bytes = 0;
  uint64_t shadow_bytes_peak = 0;
};

inline uint64_t Delta(uint64_t a, uint64_t b) {
  return a >= b ? a - b : 0;
}

// The per-page table and the shadow pool.
class HotPageTable {
 public:
  explicit HotPageTable(uint32_t page_count = 0) { Reset(page_count); }

  void Reset(uint32_t page_count) {
    page_count_ = page_count;
    state_.assign(page_count, State::kCold);
    history_.assign(page_count, 0);
    touched_.assign(page_count, 0);
    active_flag_.assign(page_count, 0);
    in_hot_list_.assign(page_count, 0);
    equal_run_.assign(page_count, 0);
    cooldown_.assign(page_count, 0);
    slot_.assign(page_count, kNoSlot);
    last_change_frame_.assign(page_count, 0);
    active_.clear();
    touched_list_.clear();
    hot_list_.clear();
    free_slots_.clear();
    chunks_.clear();
    slots_allocated_ = 0;
    hot_count_ = pending_count_ = 0;
    frame_ = 0;
  }

  uint32_t page_count() const { return page_count_; }
  State state(uint32_t page) const { return state_[page]; }
  bool IsHotOrPending(uint32_t page) const { return state_[page] != State::kCold; }
  uint32_t hot_count() const { return hot_count_; }
  uint32_t pending_count() const { return pending_count_; }
  uint32_t hot_or_pending() const { return hot_count_ + pending_count_; }
  uint8_t history(uint32_t page) const { return history_[page]; }
  uint8_t equal_run(uint32_t page) const { return equal_run_[page]; }
  uint8_t cooldown(uint32_t page) const { return cooldown_[page]; }
  uint64_t frame() const { return frame_; }
  uint64_t shadow_bytes() const { return uint64_t(slots_used()) << kPageSizeLog2; }
  uint32_t slots_used() const { return slots_allocated_ - uint32_t(free_slots_.size()); }
  const std::vector<uint32_t>& hot_list() const { return hot_list_; }

  // The page's shadow (kHot only).
  uint8_t* Shadow(uint32_t page) {
    const uint32_t slot = slot_[page];
    return slot == kNoSlot ? nullptr : SlotPointer(slot);
  }
  const uint8_t* Shadow(uint32_t page) const {
    const uint32_t slot = slot_[page];
    return slot == kNoSlot ? nullptr : SlotPointer(slot);
  }

  // Activity of the current frame: a cold page was uploaded, or a hot page's
  // compare found a change (or it got its first shadow).
  void NoteActivity(uint32_t page) {
    if (!touched_[page]) {
      touched_[page] = 1;
      touched_list_.push_back(page);
    }
    last_change_frame_[page] = frame_;
  }
  // Another request source used the page: no entry for a while.
  void Taint(uint32_t page, uint32_t frames) {
    cooldown_[page] = uint8_t(frames > 255 ? 255 : frames);
  }

  // Cold -> pending (the caller checked eligibility and the budget).
  void Enter(uint32_t page) {
    if (state_[page] != State::kCold) {
      return;
    }
    state_[page] = State::kPending;
    ++pending_count_;
    equal_run_[page] = 0;
    if (!in_hot_list_[page]) {
      in_hot_list_[page] = 1;
      hot_list_.push_back(page);
    }
  }

  // Pending -> hot: takes a slot (false: the budget is full) and copies the
  // guest page into it.
  bool TakeShadow(uint32_t page, const uint8_t* guest_page, uint32_t max_slots) {
    if (state_[page] == State::kHot) {
      std::memcpy(SlotPointer(slot_[page]), guest_page, kPageSize);
      equal_run_[page] = 0;
      return true;
    }
    if (state_[page] != State::kPending) {
      return false;
    }
    const uint32_t slot = AllocateSlot(max_slots);
    if (slot == kNoSlot) {
      return false;
    }
    slot_[page] = slot;
    std::memcpy(SlotPointer(slot), guest_page, kPageSize);
    state_[page] = State::kHot;
    --pending_count_;
    ++hot_count_;
    equal_run_[page] = 0;
    return true;
  }

  // Any state -> cold; frees the slot. cooldown frames before a new entry.
  void Exit(uint32_t page, uint32_t cooldown_frames) {
    const State s = state_[page];
    if (s == State::kCold) {
      return;
    }
    if (s == State::kHot) {
      FreeSlot(slot_[page]);
      slot_[page] = kNoSlot;
      --hot_count_;
    } else {
      --pending_count_;
    }
    state_[page] = State::kCold;
    equal_run_[page] = 0;
    history_[page] = 0;
    Taint(page, cooldown_frames);
    // hot_list_ is compacted at the next frame end.
  }

  // Compare of the requested bytes [offset, offset + length) of one page with
  // its shadow. Counts the consecutive equal compares.
  bool CompareEqual(uint32_t page, const uint8_t* guest_page, uint32_t offset, uint32_t length) {
    const uint8_t* shadow = Shadow(page);
    const bool equal = std::memcmp(guest_page + offset, shadow + offset, length) == 0;
    if (equal) {
      if (equal_run_[page] < 255) {
        ++equal_run_[page];
      }
    } else {
      equal_run_[page] = 0;
    }
    return equal;
  }

  // M11 l121: compares that do not count the equal run (the caller counts the
  // compare that decides with CountCompare).
  bool SpanEqual(uint32_t page, const uint8_t* guest_page, uint32_t offset, uint32_t length) const {
    return std::memcmp(guest_page + offset, Shadow(page) + offset, length) == 0;
  }
  bool PageEqual(uint32_t page, const uint8_t* guest_page) const {
    return std::memcmp(guest_page, Shadow(page), kPageSize) == 0;
  }
  void CountCompare(uint32_t page, bool equal) {
    if (equal) {
      if (equal_run_[page] < 255) {
        ++equal_run_[page];
      }
    } else {
      equal_run_[page] = 0;
    }
  }

  // The copy of a changed hot page: guest -> shadow (one snapshot of the whole
  // page); the caller uploads FROM THE SHADOW, never from guest memory, so the
  // host buffer always holds exactly the shadow's bytes.
  const uint8_t* CopyToShadow(uint32_t page, const uint8_t* guest_page) {
    uint8_t* shadow = Shadow(page);
    std::memcpy(shadow, guest_page, kPageSize);
    return shadow;
  }

  // Frame end, part 1: shift the histories of the active pages (bit 0 = the
  // frame that just closed), count down the cooldowns. Returns the cold pages
  // that now qualify for entry (history popcount >= enter_k, no cooldown).
  void AdvanceFrame(const Options& o, std::vector<uint32_t>& candidates) {
    candidates.clear();
    for (uint32_t page : touched_list_) {
      if (!active_flag_[page]) {
        active_flag_[page] = 1;
        active_.push_back(page);
      }
    }
    size_t write = 0;
    for (size_t i = 0; i < active_.size(); ++i) {
      const uint32_t page = active_[i];
      const uint8_t h = uint8_t((history_[page] << 1) | (touched_[page] ? 1 : 0));
      history_[page] = h;
      if (cooldown_[page]) {
        --cooldown_[page];
      }
      if (h || state_[page] != State::kCold) {
        active_[write++] = page;
        if (state_[page] == State::kCold && !cooldown_[page] &&
            uint32_t(std::popcount(h)) >= o.enter_k) {
          candidates.push_back(page);
        }
      } else {
        active_flag_[page] = 0;
      }
    }
    active_.resize(write);
    for (uint32_t page : touched_list_) {
      touched_[page] = 0;
    }
    touched_list_.clear();
    ++frame_;
  }

  // Frame end, part 2: the hot and pending pages that leave by hysteresis or
  // as static data. Pending pages leave by hysteresis only.
  void CollectExits(const Options& o, std::vector<std::pair<uint32_t, ExitReason>>& exits) {
    exits.clear();
    size_t write = 0;
    for (size_t i = 0; i < hot_list_.size(); ++i) {
      const uint32_t page = hot_list_[i];
      if (state_[page] == State::kCold) {
        in_hot_list_[page] = 0;  // left during the frame: compact
        continue;
      }
      hot_list_[write++] = page;
      if (state_[page] == State::kHot && equal_run_[page] >= o.exit_equal) {
        exits.emplace_back(page, ExitReason::kStatic);
      } else if (uint32_t(std::popcount(history_[page])) <= o.exit_k) {
        exits.emplace_back(page, ExitReason::kCold);
      }
    }
    hot_list_.resize(write);
  }

  // The hot page changed longest ago (eviction), or UINT32_MAX when every
  // hot page changed within min_age frames.
  uint32_t EvictionCandidate(uint32_t min_age) const {
    uint32_t best = UINT32_MAX;
    uint64_t best_frame = UINT64_MAX;
    for (uint32_t page : hot_list_) {
      if (state_[page] != State::kHot) {
        continue;
      }
      const uint64_t f = last_change_frame_[page];
      if (frame_ - f >= min_age && f < best_frame) {
        best_frame = f;
        best = page;
      }
    }
    return best;
  }

  bool HasFreeSlot(uint32_t max_slots) const {
    return !free_slots_.empty() || slots_allocated_ < max_slots;
  }

 private:
  static constexpr uint32_t kNoSlot = UINT32_MAX;

  // The active list holds the pages with a non-zero history or a hot / pending
  // state (active_flag_ marks membership); a cooldown counts down only while
  // the page is on it.
  uint8_t* SlotPointer(uint32_t slot) const {
    return chunks_[slot >> kChunkSlotsLog2].get() +
           (size_t(slot & (kChunkSlots - 1)) << kPageSizeLog2);
  }
  uint32_t AllocateSlot(uint32_t max_slots) {
    if (!free_slots_.empty()) {
      const uint32_t slot = free_slots_.back();
      free_slots_.pop_back();
      return slot;
    }
    if (slots_allocated_ >= max_slots) {
      return kNoSlot;
    }
    if ((slots_allocated_ >> kChunkSlotsLog2) >= chunks_.size()) {
      chunks_.emplace_back(new uint8_t[size_t(kChunkSlots) << kPageSizeLog2]);
    }
    return slots_allocated_++;
  }
  void FreeSlot(uint32_t slot) {
    if (slot != kNoSlot) {
      free_slots_.push_back(slot);
    }
  }

  uint32_t page_count_ = 0;
  std::vector<State> state_;
  std::vector<uint8_t> history_;
  std::vector<uint8_t> touched_;
  std::vector<uint8_t> active_flag_;
  std::vector<uint8_t> in_hot_list_;
  std::vector<uint8_t> equal_run_;
  std::vector<uint8_t> cooldown_;
  std::vector<uint32_t> slot_;
  std::vector<uint64_t> last_change_frame_;
  std::vector<uint32_t> active_;
  std::vector<uint32_t> touched_list_;
  std::vector<uint32_t> hot_list_;
  std::vector<uint32_t> free_slots_;
  std::vector<std::unique_ptr<uint8_t[]>> chunks_;
  uint32_t slots_allocated_ = 0;
  uint32_t hot_count_ = 0;
  uint32_t pending_count_ = 0;
  uint64_t frame_ = 0;
};

// The bytes of page `page` that a request range [start, start + length)
// covers, as an offset and length inside the page (length 0: none).
struct PageSpan {
  uint32_t offset = 0;
  uint32_t length = 0;
};
constexpr PageSpan RequestedSpan(uint32_t page, uint32_t start, uint32_t length) {
  const uint64_t page_begin = uint64_t(page) << kPageSizeLog2;
  const uint64_t page_end = page_begin + kPageSize;
  const uint64_t begin = start > page_begin ? start : page_begin;
  const uint64_t end_req = uint64_t(start) + length;
  const uint64_t end = end_req < page_end ? end_req : page_end;
  if (end <= begin) {
    return {};
  }
  return {uint32_t(begin - page_begin), uint32_t(end - begin)};
}

// ---------------------------------------------------------------------------
// Lines.
// ---------------------------------------------------------------------------
inline std::string FormatConfigLine(const Options& o, uint64_t frame) {
  return fmt::format(
      "MCLA_SHM_HOT v={} kind=config mode={} k={} m={} exit_k={} exit_equal={} max_mb={} "
      "cooldown={} frame={} compare={}",
      kVersion, ModeName(o.mode), o.enter_k, kHistoryFrames, o.exit_k, o.exit_equal, o.max_mb,
      o.cooldown, frame, o.span ? "span" : "page");
}

inline std::string FormatLine(std::string_view reason, uint64_t seq, const Counters& p,
                              const Counters& c, double tsc_mhz, const Options& o) {
  const auto d = [](uint64_t a, uint64_t b) { return Delta(a, b); };
  const auto ms = [tsc_mhz](uint64_t ticks) { return rex::perf::TicksToMs(ticks, tsc_mhz); };
  const uint64_t frames = d(c.frames, p.frames);
  std::string out = fmt::format(
      "MCLA_SHM_HOT v={} reason={} seq={} mode={} k={} frames={} hot_pages={} pending={} "
      "hot_pages_avg={:.1f} shadow_mb={:.2f} shadow_mb_peak={:.2f} entries={} shadows={} exits=",
      kVersion, rex::perf::SanitizePerfSplitReason(reason), seq, ModeName(o.mode), o.enter_k,
      frames, c.hot_pages, c.pending_pages,
      frames ? double(d(c.hot_page_frames, p.hot_page_frames)) / double(frames) : 0.0,
      double(c.shadow_bytes) / 1048576.0, double(c.shadow_bytes_peak) / 1048576.0,
      d(c.entries, p.entries), d(c.shadows_taken, p.shadows_taken));
  for (uint32_t r = 0; r < kExitReasonCount; ++r) {
    fmt::format_to(std::back_inserter(out), "{}{}:{}", r ? "," : "", kExitReasonNames[r],
                   d(c.exits[r], p.exits[r]));
  }
  out += " refused=";
  for (uint32_t r = 0; r < kRefusalCount; ++r) {
    fmt::format_to(std::back_inserter(out), "{}{}:{}", r ? "," : "", kRefusalNames[r],
                   d(c.refused[r], p.refused[r]));
  }
  const uint64_t cmp = d(c.cmp, p.cmp);
  const double cmp_ms = ms(d(c.cmp_ticks, p.cmp_ticks));
  fmt::format_to(std::back_inserter(out),
                 " cmp={} cmp_kb={} cmp_same={} cmp_diff={} cmp_same_valid={} "
                 "cmp_same_invalid={} cmp_diff_valid={} cmp_diff_invalid={} "
                 "cmp_same_but_faulted={} cmp_ms={:.3f} cmp_us_per={:.3f}",
                 cmp, d(c.cmp_bytes, p.cmp_bytes) >> 10, d(c.cmp_same, p.cmp_same),
                 d(c.cmp_diff, p.cmp_diff), d(c.cmp_same_valid, p.cmp_same_valid),
                 d(c.cmp_same_invalid, p.cmp_same_invalid), d(c.cmp_diff_valid, p.cmp_diff_valid),
                 d(c.cmp_diff_invalid, p.cmp_diff_invalid),
                 d(c.cmp_same_but_faulted, p.cmp_same_but_faulted), cmp_ms,
                 cmp ? cmp_ms * 1000.0 / double(cmp) : 0.0);
  const uint64_t copies = d(c.copies, p.copies);
  fmt::format_to(std::back_inserter(out),
                 " copies={} copies_kb={} copy_runs={} copy_ms={:.3f} arms_skipped={} "
                 "global_fires={} stale={} faults_hot=",
                 copies, (copies << kPageSizeLog2) >> 10, d(c.copy_runs, p.copy_runs),
                 ms(d(c.copy_ticks, p.copy_ticks)), d(c.arms_skipped, p.arms_skipped),
                 d(c.global_fires, p.global_fires), d(c.stale_marks, p.stale_marks));
  for (uint32_t t = 0; t < kThreadClassCount; ++t) {
    fmt::format_to(std::back_inserter(out), "{}{}:{}", t ? "," : "", kThreadClassNames[t],
                   d(c.faults_hot[t], p.faults_hot[t]));
  }
  fmt::format_to(std::back_inserter(out), " bad={}", d(c.bad_lines, p.bad_lines));
  // M11 l121 (appended: the l120 fields above keep their order).
  fmt::format_to(
      std::back_inserter(out),
      " compare={} cmp_page_diff_span_same={} tex_watch_missed={} "
      "global_fire_extra={} global_fire_cleared={} gpu_exit_after_mark={} emul={} "
      "emul_pages={} emul_tex={} info={}",
      o.span ? "span" : "page", d(c.cmp_page_diff_span_same, p.cmp_page_diff_span_same),
      d(c.tex_watch_missed, p.tex_watch_missed), d(c.global_fire_extra, p.global_fire_extra),
      d(c.global_fire_cleared, p.global_fire_cleared),
      d(c.gpu_exit_after_mark, p.gpu_exit_after_mark), d(c.emul_faults, p.emul_faults),
      d(c.emul_pages, p.emul_pages), d(c.emul_tex, p.emul_tex), d(c.info_lines, p.info_lines));
  return out;
}

// M11 l121: the kinds of MCLA_SHM_HOT_BAD lines (each with its own budget of
// kBadLinesPerSession lines) and the informational MCLA_SHM_HOT_INFO kind.
enum class BadKind : uint8_t {
  kDiffValid,
  kTexWatchMissed,
  kGlobalFireExtra,
  kGlobalFireCleared,
  kGpuExitAfterMark,
};
inline constexpr uint32_t kBadKindCount = 5;
inline constexpr std::string_view kBadKindNames[kBadKindCount] = {
    "diff_valid", "tex_watch_missed", "global_fire_extra", "global_fire_cleared",
    "gpu_exit_after_mark"};

// One MCLA_SHM_HOT_BAD line of a kind other than diff_valid (detail: the
// kind's own fields, already formatted as "name=value ...").
inline std::string FormatBadEventLine(uint64_t n, BadKind kind, uint32_t page,
                                      std::string_view detail, Mode mode, uint64_t frame) {
  return fmt::format("MCLA_SHM_HOT_BAD v={} n={} kind={} page=0x{:08X}{}{} mode={} frame={}",
                     kVersion, n, kBadKindNames[uint32_t(kind)], page << kPageSizeLog2,
                     detail.empty() ? "" : " ", detail, ModeName(mode), frame);
}

// One of the first kBadLinesPerSession MCLA_SHM_HOT_INFO lines: the whole page
// differs while the requested bytes are equal (verify; what the l120 span
// compare would have missed; the l121 whole-page compare copies it).
inline std::string FormatSpanInfoLine(uint64_t n, uint32_t page, uint32_t offset, uint32_t length,
                                      uint32_t first_diff, std::string_view source, int32_t slot,
                                      Mode mode, uint64_t frame) {
  return fmt::format(
      "MCLA_SHM_HOT_INFO v={} n={} kind=page_diff_span_same page=0x{:08X} off={} len={} "
      "first_diff={} src={} slot={} mode={} frame={}",
      kVersion, n, page << kPageSizeLog2, offset, length, first_diff, source, slot, ModeName(mode),
      frame);
}

// M11 l121: the first kWindowPages hot pages requested in a perf-split
// window, so hot pages can be matched to their consumers.
inline constexpr uint32_t kWindowPages = 16;
struct WindowPage {
  uint32_t page = 0;
  uint8_t source = 0;  // shm::kSourceNames index
  int32_t slot = -1;   // vertex fetch slot (vb), else -1
  uint32_t requests = 0;
  uint64_t bytes = 0;  // requested bytes of the page in the window
  uint32_t diffs = 0;  // compares that found the page changed
};
inline std::string FormatWindowPagesLine(std::string_view reason, uint64_t seq,
                                         const std::vector<WindowPage>& pages, uint64_t more,
                                         const std::string_view* source_names,
                                         uint32_t source_count) {
  std::string out =
      fmt::format("MCLA_SHM_HOT_PAGES v={} reason={} seq={} n={} more={} pages=", kVersion,
                  rex::perf::SanitizePerfSplitReason(reason), seq, pages.size(), more);
  for (size_t i = 0; i < pages.size(); ++i) {
    const WindowPage& w = pages[i];
    fmt::format_to(std::back_inserter(out), "{}0x{:08X}:{}:{}:{}:{}:{}", i ? "," : "",
                   w.page << kPageSizeLog2,
                   w.source < source_count ? source_names[w.source] : std::string_view("other"),
                   w.slot, w.requests, w.bytes, w.diffs);
  }
  if (pages.empty()) {
    out += "-";
  }
  return out;
}

// One of the first kBadLinesPerSession MCLA_SHM_HOT_BAD lines: the compare
// saw a change that the protection missed (verify: the page was valid).
inline std::string FormatBadLine(uint64_t n, uint32_t page, uint32_t offset, uint32_t length,
                                 std::string_view source, Mode mode, uint64_t frame) {
  return fmt::format(
      "MCLA_SHM_HOT_BAD v={} n={} kind=diff_valid page=0x{:08X} off={} len={} src={} mode={} "
      "frame={}",
      kVersion, n, page << kPageSizeLog2, offset, length, source, ModeName(mode), frame);
}

}  // namespace rex::graphics::shm_hot
