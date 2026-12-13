#pragma once
/**
 * M11 l112 (KI-084, d3d12_draw_extent_from_rect): the "below" audit.
 * M11 l113: the deferred claims that make the bound exact.
 * M11 l114: the deferred mode (d3d12_draw_extent_deferred_mode): 1 =
 * resolve-only (the default): a real range is completed only before a resolve
 * copy reads it, or before a resolve clear's lossy chain; every later Update
 * claim (and a newer leave) keeps the direct path, the range still ends on it,
 * and what the exact mode would have completed is counted (would_claim,
 * would_leave). 2 = exact (the l113 rule below). 0 = off (audit ranges only).
 *
 * A rectangle-list draw bounded by d3d12_draw_extent_from_rect claims only the
 * EDRAM tile rows down to its rectangle; the tiles of the old (estimated)
 * extent below the bound keep their previous owner. Without the bound the draw
 * took those tiles too (transferring the previous owner's data into its own
 * render target). This audit remembers every such "left-behind" tile range
 * (start, end, the bounded render target = clearer K, the owner A left in
 * place) and classifies the later events that read them:
 *
 *   draw     K itself claims the tiles later (bound: a transfer A -> K now;
 *            without the bound: A -> K at the bounded draw). Equal.
 *   owner    A claims them back (bound: nothing; without the bound: K -> A of
 *            the A -> K copy)
 *   transfer another render target R claims them (bound: A -> R directly;
 *            without the bound: A -> K -> R)
 *   rclear   a resolve clear claims them (as transfer)
 *   resolve  a resolve copy reads them (bound: A's data is dumped; without the
 *            bound: K's copy of it)
 *
 * M11 l113, the deferred claim (KI-084 fix). A range left while the bound is
 * applied and d3d12_draw_extent_deferred_claims is on is "real": the unbounded
 * claim A -> K is owed. It is completed (the tiles transferred A -> K and
 * owned by K, exactly what the unbounded draw did; A has not changed them
 * since, because every write of A goes through a claim that ends the range):
 *
 *   resolve  always, before the resolve copy reads them (KI-084: the white
 *            minimap square was an intermittent resolve of such tiles)
 *   owner / transfer / rclear (reader R)
 *            when the chain is not exact. A -> K -> R equals A -> R when one
 *            hop is the identity: K has A's kind or R's kind (kind = colour or
 *            depth, resource format, MSAA samples; pitch and base do not
 *            change a tile's bits). Otherwise (a format or sample-count change
 *            on both hops) A -> K is completed first and R then claims from K.
 *            "exact" claims keep the saving; "claim" completions do not.
 *   leave    a newer bounded draw K2 leaving tiles of a real range of K1: the
 *            same rule with R = K2 (A -> K1 -> K2); when not exact, A -> K1 is
 *            completed and the new range's owner is K1
 *   overflow the oldest real range when the capacity is exceeded
 *   flush    every real range (a full EDRAM dump for a trace)
 *   restore  (not a completion) the EDRAM snapshot restore overwrites every
 *            tile: the ranges are dropped
 *
 * A claim of any kind removes the claimed part: after it the owner is the
 * same with and without the bound. With the verify (old extent used) every
 * range is an audit range: the same classes are counted as what the deferred
 * claims would do, nothing is completed, a resolve removes nothing.
 *
 * Render-target keys are the raw 32-bit RenderTargetKey values (base 11 bits,
 * pitch in 32bpp tiles 8, MSAA log2 2, depth 1, resource format 4), formatted
 * as in MCLA_XFER signatures: c0m1p2b945 = colour format 0, 1x, pitch 2,
 * base 945. Pure: no SDK types, unit-tested in extent_below_audit_test.cpp.
 *
 * MCLA-R l123 (extended EDRAM, gpu_edram_extended): the tile count is a
 * member (SetTileCount, 2048 by default and in the standard mode, 4096
 * extended): ranges live in [0, tile_count) and wrap there. Keys may carry
 * base bit 11 at bit 26 and the tall-render-target bit at bit 27 (both 0 in
 * the standard mode); MakeBelowKey writes bit 11 there, FormatBelowKey prints
 * the 12-bit base and a 't' suffix for a tall key. Equality, the kind mask
 * (bits 19-25) and every standard-mode value and string are unchanged.
 */

#include <algorithm>
#include <array>
#include <cstdint>
#include <map>
#include <string>
#include <tuple>
#include <type_traits>
#include <utility>
#include <vector>

#include <fmt/format.h>

namespace rex::graphics {

inline constexpr uint32_t kBelowEdramTiles = 2048;

enum class BelowRead : uint8_t { kDraw, kOwner, kTransfer, kResolveClear, kResolve, kCount };
inline constexpr size_t kBelowReadCount = size_t(BelowRead::kCount);
inline constexpr std::array<const char*, kBelowReadCount> kBelowReadNames = {
    "draw", "owner", "transfer", "rclear", "resolve"};

inline bool IsBelowResolveClass(BelowRead kind) {
  return kind == BelowRead::kResolve || kind == BelowRead::kResolveClear;
}

// M11 l113: the deferred-claim classes (see the header comment).
enum class BelowDeferred : uint8_t {
  kResolve,
  kClaim,
  kExact,
  kLeave,
  kOverflow,
  kFlush,
  kRestore,
  kMissing,
  kWouldClaim,  // l114 resolve-only: a lossy claim the exact mode would complete
  kWouldLeave,  // l114 resolve-only: a lossy newer leave the exact mode would complete
  kCount
};
inline constexpr size_t kBelowDeferredCount = size_t(BelowDeferred::kCount);
inline constexpr std::array<const char*, kBelowDeferredCount> kBelowDeferredNames = {
    "resolve", "claim",   "exact",   "leave",       "overflow",
    "flush",   "restore", "missing", "would_claim", "would_leave"};

// The raw RenderTargetKey layout (cache.h; static_assert'ed in cache.cpp).
inline constexpr uint32_t kBelowKeyBaseBits = 11;
inline constexpr uint32_t kBelowKeyPitchBits = 8;
inline constexpr uint32_t kBelowKeyMsaaBits = 2;
inline constexpr uint32_t kBelowKeyFormatBits = 4;

// MCLA-R l123: base bit 11 (extended EDRAM) and the tall render target
// (edram_extended.h kRenderTargetKeyTallBit) in the raw key.
inline constexpr uint32_t kBelowKeyBaseBit11Shift = 26;
inline constexpr uint32_t kBelowKeyTallShift = 27;

// The base of a raw key (12 bits; bit 11 is 0 in the standard mode).
inline uint32_t BelowKeyBase(uint32_t key) {
  return (key & 0x7FF) | (((key >> kBelowKeyBaseBit11Shift) & 1) << 11);
}

inline uint32_t MakeBelowKey(uint32_t base, uint32_t pitch_tiles_at_32bpp, uint32_t msaa_log2,
                             bool is_depth, uint32_t format) {
  return (base & 0x7FF) | ((pitch_tiles_at_32bpp & 0xFF) << 11) | ((msaa_log2 & 3) << 19) |
         (uint32_t(is_depth) << 21) | ((format & 0xF) << 22) |
         (((base >> 11) & 1) << kBelowKeyBaseBit11Shift);
}

// The kind of a key: MSAA samples, depth or colour, resource format.
inline constexpr uint32_t kBelowKindMask = (3u << 19) | (1u << 21) | (0xFu << 22);
inline uint32_t BelowKind(uint32_t key) {
  return key & kBelowKindMask;
}

// M11 l113: the unbounded chain owner -> clearer -> reader gives the reader the
// same data as owner -> reader when one hop is the identity (the clearer has
// the owner's kind or the reader's kind). Conservative: any other combination
// (a format or MSAA change on both hops) counts as lossy.
inline bool BelowChainExact(uint32_t clearer, uint32_t owner, uint32_t reader) {
  return BelowKind(clearer) == BelowKind(owner) || BelowKind(clearer) == BelowKind(reader);
}

// Readers that are not render targets: resolves, by their source surface (the
// key bits) or, in l112 lines, only by EDRAM base.
inline constexpr uint32_t kBelowResolveReader = 0x80000000u;

// The resolve reader of a resolve without detail: only its base, in the key's
// base bits (MCLA-R l123: bit 11 at bit 26).
inline uint32_t MakeBelowBaseReader(uint32_t base) {
  return kBelowResolveReader | (base & 0x7FF) | (((base >> 11) & 1) << kBelowKeyBaseBit11Shift);
}
// A resolve's source key as a reader (the key bits without the reader flag).
inline constexpr uint32_t kBelowReaderSourceMask = 0x0FFFFFFFu;

inline std::string FormatBelowKey(uint32_t key) {
  if (key & kBelowResolveReader) {
    const uint32_t source = key & ~kBelowResolveReader;
    if (!(source & ~(0x7FFu | (1u << kBelowKeyBaseBit11Shift)))) {
      return fmt::format("res@b{}", BelowKeyBase(source));
    }
    return "res@" + FormatBelowKey(source);
  }
  if (!key) {
    return "-";
  }
  return fmt::format("{}{}m{}p{}b{}{}", ((key >> 21) & 1) ? 'd' : 'c', (key >> 22) & 0xF,
                     1u << ((key >> 19) & 3), (key >> 11) & 0xFF, BelowKeyBase(key),
                     ((key >> kBelowKeyTallShift) & 1) ? "t" : "");
}

struct BelowEntry {
  uint32_t start;  // global tiles, [start, end) inside [0, tile count) (l123: runtime)
  uint32_t end;
  uint32_t clearer;   // the bounded render target
  uint32_t owner;     // the owner the bound left in place
  uint64_t seq;       // Leave order
  bool real = false;  // l113: a deferred claim is owed (the bound was applied)
  // l114: the exact mode (2): lossy claims and newer leaves complete too; false
  // = resolve-only (1): only resolves (and lossy resolve clears) complete.
  bool exact = true;
};

// M11 l113: a deferred claim to complete: transfer [start, end) to the clearer
// (from whatever owns the tiles now, which is `owner`) and make it the owner.
struct BelowCompletion {
  uint32_t clearer;
  uint32_t owner;
  uint32_t start;
  uint32_t end;
  BelowDeferred cls;
};

// M11 l113 (F2): what a resolve-class read is about (the minimap targets).
struct BelowResolveDetail {
  bool valid = false;
  uint32_t source = 0;   // raw key of the resolve's source surface
  uint32_t address = 0;  // guest copy destination
  uint32_t length = 0;
  uint32_t x = 0, y = 0, width = 0, height = 0;  // the EDRAM rectangle, guest pixels
  uint32_t dest_format = 0;                      // the copy destination texture format
};

struct BelowSigKey {
  uint8_t kind;
  uint32_t clearer;
  uint32_t owner;
  uint32_t reader;
  bool operator<(const BelowSigKey& o) const {
    return std::tie(kind, clearer, owner, reader) < std::tie(o.kind, o.clearer, o.owner, o.reader);
  }
};

struct BelowSigCount {
  uint64_t n = 0;
  uint64_t tiles = 0;
};

struct BelowWindow {
  uint64_t left = 0;        // ranges recorded
  uint64_t left_tiles = 0;  // their tiles
  uint64_t overflow = 0;    // oldest ranges dropped or completed (capacity)
  std::array<uint64_t, kBelowReadCount> reads{};
  std::array<uint64_t, kBelowReadCount> read_tiles{};
  // draw / owner / transfer signatures (l113: resolve-class ones separately).
  std::map<BelowSigKey, BelowSigCount> sigs;
  uint64_t sig_overflow = 0;
  std::map<BelowSigKey, BelowSigCount> resolve_sigs;
  uint64_t resolve_sig_overflow = 0;
  // M11 l113: the deferred-claim classes (completed, or with audit ranges
  // what would be), their tiles, and the transfers the completions recorded.
  std::array<uint64_t, kBelowDeferredCount> deferred{};
  std::array<uint64_t, kBelowDeferredCount> deferred_tiles{};
  uint64_t deferred_xfers = 0;
};

// One read of a left-behind range (for the first detail lines).
struct BelowReadEvent {
  BelowRead kind;
  uint32_t clearer;
  uint32_t owner;
  uint32_t reader;
  uint32_t start;
  uint32_t tiles;
  uint64_t age;  // Leave calls since the range was left
  // l113: resolve-class events.
  bool real = false;
  bool completed = false;  // a deferred claim was completed for this read
  BelowResolveDetail detail;
};

class ExtentBelowAudit {
 public:
  static constexpr size_t kCapacity = 512;
  static constexpr size_t kSigCapacity = 64;
  static constexpr size_t kResolveSigCapacity = 32;
  static constexpr size_t kEventCapacity = 32;

  // MCLA-R l123: the EDRAM tile count the ranges wrap at (2048 or 4096, a
  // power of two; RenderTargetCache::ConfigureEdramTileCount). Set while
  // empty; Reset keeps it.
  void SetTileCount(uint32_t tile_count) { tile_count_ = tile_count; }
  uint32_t tile_count() const { return tile_count_; }

  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  // Non-overlapping ranges by start tile.
  const std::map<uint32_t, BelowEntry>& entries() const { return entries_; }
  const BelowWindow& window() const { return window_; }
  bool HasReal() const {
    for (const auto& e : entries_) {
      if (e.second.real) {
        return true;
      }
    }
    return false;
  }
  template <typename F>
  void ForEachRealClearer(F&& f) const {
    for (const auto& e : entries_) {
      if (e.second.real) {
        f(e.second.clearer);
      }
    }
  }

  // A range [start, start + length) (EDRAM wrap allowed) that the bound left
  // with owner (not the clearer, not empty). Replaces older ranges there (l113:
  // completing a real older range of another clearer first when the chain
  // through it is not exact). real: the bound was applied with deferred claims.
  void Leave(uint32_t start, uint32_t length, uint32_t clearer, uint32_t owner, bool real = false,
             std::vector<BelowCompletion>* complete = nullptr, bool exact_claims = true) {
    if (!length || !owner || owner == clearer) {
      return;
    }
    ++seq_;
    ForEachPart(start, length, [&](uint32_t s, uint32_t e) {
      // The new range's segments, with the owner each one has after the
      // completions of the older ranges.
      std::vector<BelowEntry> segments;
      uint32_t cursor = s;
      auto add = [&](uint32_t ss, uint32_t se, uint32_t seg_owner) {
        if (ss >= se || seg_owner == clearer) {
          return;
        }
        if (!segments.empty() && segments.back().end == ss && segments.back().owner == seg_owner) {
          segments.back().end = se;
          return;
        }
        segments.push_back(BelowEntry{ss, se, clearer, seg_owner, seq_, real, exact_claims});
      };
      Cut(s, e, [&](const BelowEntry& old, uint32_t os, uint32_t oe) {
        add(cursor, os, owner);
        uint32_t seg_owner = owner;
        if (old.clearer != clearer && !BelowChainExact(old.clearer, old.owner, clearer)) {
          if (old.real && !old.exact) {
            // l114 resolve-only: the new range is owed by its own clearer.
            CountDeferred(BelowDeferred::kWouldLeave, oe - os);
          } else {
            CountDeferred(BelowDeferred::kLeave, oe - os);
          }
          if (old.real && old.exact) {
            if (complete) {
              complete->push_back(
                  BelowCompletion{old.clearer, old.owner, os, oe, BelowDeferred::kLeave});
            }
            seg_owner = old.clearer;
          }
        }
        add(os, oe, seg_owner);
        cursor = oe;
      });
      add(cursor, e, owner);
      for (const BelowEntry& segment : segments) {
        entries_.emplace(segment.start, segment);
        ++window_.left;
        window_.left_tiles += segment.end - segment.start;
      }
    });
    while (entries_.size() > kCapacity) {
      auto oldest = entries_.begin();
      for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->second.seq < oldest->second.seq) {
          oldest = it;
        }
      }
      const BelowEntry entry = oldest->second;
      entries_.erase(oldest);
      ++window_.overflow;
      if (entry.real) {
        CountDeferred(BelowDeferred::kOverflow, entry.end - entry.start);
        if (complete) {
          complete->push_back(BelowCompletion{entry.clearer, entry.owner, entry.start, entry.end,
                                              BelowDeferred::kOverflow});
        }
      }
    }
  }

  // An ownership change of [start, start + length) (EDRAM wrap allowed) to
  // dest. l113: the completions owed before the claim are appended to
  // `complete` (lossy chains of real ranges).
  void OnClaim(uint32_t dest, uint32_t start, uint32_t length, bool resolve_clear,
               std::vector<BelowCompletion>* complete = nullptr) {
    if (entries_.empty() || !length) {
      return;
    }
    ForEachPart(start, length, [&](uint32_t s, uint32_t e) {
      Cut(s, e, [&](const BelowEntry& entry, uint32_t os, uint32_t oe) {
        const BelowRead kind = resolve_clear           ? BelowRead::kResolveClear
                               : dest == entry.clearer ? BelowRead::kDraw
                               : dest == entry.owner   ? BelowRead::kOwner
                                                       : BelowRead::kTransfer;
        bool completed = false;
        if (kind != BelowRead::kDraw) {
          if (BelowChainExact(entry.clearer, entry.owner, dest)) {
            CountDeferred(BelowDeferred::kExact, oe - os);
          } else {
            // l114: resolve-only completes a lossy resolve clear only; the
            // other lossy claims keep the direct path (counted would_claim).
            const bool owed = entry.real && (entry.exact || kind == BelowRead::kResolveClear);
            CountDeferred(
                (entry.real && !owed) ? BelowDeferred::kWouldClaim : BelowDeferred::kClaim,
                oe - os);
            if (owed) {
              completed = true;
              if (complete) {
                complete->push_back(
                    BelowCompletion{entry.clearer, entry.owner, os, oe, BelowDeferred::kClaim});
              }
            }
          }
        }
        Count(kind, entry, dest, os, oe - os, completed);
      });
    });
  }

  // A resolve copy reading rows of row_length tiles every pitch tiles from
  // base (ResolveInfo::GetCopyEdramTileSpan), EDRAM wrap allowed. Each
  // overlapping range counts once. l113: a real range is completed over the
  // tiles the resolve reads in it (from the first to the last) and that part
  // removed; an audit range stays.
  void OnResolve(uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch,
                 std::vector<BelowCompletion>* complete = nullptr) {
    if (entries_.empty() || !row_length || !rows) {
      return;
    }
    // MCLA-R l123: the source key keeps bits 26-27 and the base-only reader
    // base bit 11 (both 0 in the standard mode: the l114 values).
    const uint32_t reader =
        detail_.valid ? (kBelowResolveReader | (detail_.source & kBelowReaderSourceMask))
                      : MakeBelowBaseReader(base & (tile_count_ - 1));
    // entry start -> first, last end, tiles read
    std::map<uint32_t, std::tuple<uint32_t, uint32_t, uint32_t>> hits;
    for (uint32_t r = 0; r < rows; ++r) {
      ForEachPart(base + r * pitch, row_length, [&](uint32_t s, uint32_t e) {
        auto it = entries_.upper_bound(s);
        if (it != entries_.begin()) {
          --it;
        }
        for (; it != entries_.end() && it->second.start < e; ++it) {
          const uint32_t os = std::max(s, it->second.start);
          const uint32_t oe = std::min(e, it->second.end);
          if (os >= oe) {
            continue;
          }
          auto h = hits.emplace(it->first, std::make_tuple(os, oe, 0u)).first;
          std::get<0>(h->second) = std::min(std::get<0>(h->second), os);
          std::get<1>(h->second) = std::max(std::get<1>(h->second), oe);
          std::get<2>(h->second) += oe - os;
        }
      });
    }
    std::vector<std::pair<uint32_t, uint32_t>> cuts;
    for (const auto& h : hits) {
      const BelowEntry entry = entries_.at(h.first);
      const uint32_t first = std::get<0>(h.second);
      const uint32_t last = std::get<1>(h.second);
      CountDeferred(BelowDeferred::kResolve, last - first);
      if (entry.real) {
        if (complete) {
          complete->push_back(
              BelowCompletion{entry.clearer, entry.owner, first, last, BelowDeferred::kResolve});
        }
        cuts.emplace_back(first, last);
      }
      Count(BelowRead::kResolve, entry, reader, first, std::get<2>(h.second), entry.real);
    }
    for (const auto& c : cuts) {
      Cut(c.first, c.second, nullptr);
    }
  }

  // Every real range completed (a full EDRAM dump); audit ranges stay.
  void CompleteAll(std::vector<BelowCompletion>* complete) {
    for (auto it = entries_.begin(); it != entries_.end();) {
      if (!it->second.real) {
        ++it;
        continue;
      }
      const BelowEntry& entry = it->second;
      CountDeferred(BelowDeferred::kFlush, entry.end - entry.start);
      if (complete) {
        complete->push_back(BelowCompletion{entry.clearer, entry.owner, entry.start, entry.end,
                                            BelowDeferred::kFlush});
      }
      it = entries_.erase(it);
    }
  }

  // The EDRAM snapshot restore: every tile is overwritten, nothing is owed.
  void Restore() {
    for (const auto& e : entries_) {
      if (e.second.real) {
        CountDeferred(BelowDeferred::kRestore, e.second.end - e.second.start);
      }
    }
    entries_.clear();
  }

  // l113: the completions that could not be performed (the clearer's render
  // target is gone) and the transfers the performed ones recorded.
  void NoteMissing(uint32_t tiles) { CountDeferred(BelowDeferred::kMissing, tiles); }
  void NoteDeferredXfers(uint64_t transfers) { window_.deferred_xfers += transfers; }

  // l113 (F2): the resolve the next resolve-class reads belong to.
  void SetResolveDetail(const BelowResolveDetail& detail) { detail_ = detail; }
  void ClearResolveDetail() { detail_ = BelowResolveDetail(); }

  // The window counters; the left-behind ranges stay.
  BelowWindow TakeWindow() {
    BelowWindow w = std::move(window_);
    window_ = BelowWindow();
    return w;
  }
  // The read events not yet taken (at most kEventCapacity over the session;
  // l113: draw / owner / transfer events only).
  std::vector<BelowReadEvent> TakeEvents() {
    std::vector<BelowReadEvent> events;
    events.swap(events_);
    return events;
  }
  // l113: the resolve-class events not yet taken (at most kEventCapacity).
  std::vector<BelowReadEvent> TakeResolveEvents() {
    std::vector<BelowReadEvent> events;
    events.swap(resolve_events_);
    return events;
  }

  void Reset() {
    entries_.clear();
    window_ = BelowWindow();
    events_.clear();
    resolve_events_.clear();
    detail_ = BelowResolveDetail();
  }

 private:
  // MCLA-R l123: at the runtime tile count (kBelowEdramTiles before).
  template <typename F>
  void ForEachPart(uint32_t start, uint32_t length, F&& f) const {
    start &= tile_count_ - 1;
    length = std::min(length, tile_count_);
    const uint32_t end = start + length;
    f(start, std::min(end, tile_count_));
    if (end > tile_count_) {
      f(0, end - tile_count_);
    }
  }

  // Removes [s, e) from the ranges, calling on_overlap(entry, os, oe) for each
  // removed part in tile order (when not null).
  template <typename F = std::nullptr_t>
  void Cut(uint32_t s, uint32_t e, F&& on_overlap) {
    auto it = entries_.upper_bound(s);
    if (it != entries_.begin()) {
      --it;
    }
    while (it != entries_.end() && it->second.start < e) {
      const BelowEntry entry = it->second;
      const uint32_t os = std::max(s, entry.start);
      const uint32_t oe = std::min(e, entry.end);
      if (os >= oe) {
        ++it;
        continue;
      }
      if constexpr (!std::is_same_v<std::decay_t<F>, std::nullptr_t>) {
        on_overlap(entry, os, oe);
      }
      it = entries_.erase(it);
      if (entry.start < os) {
        BelowEntry head = entry;
        head.end = os;
        entries_.emplace(head.start, head);
      }
      if (oe < entry.end) {
        BelowEntry tail = entry;
        tail.start = oe;
        it = entries_.emplace(tail.start, tail).first;
        ++it;
      }
    }
  }

  void CountDeferred(BelowDeferred cls, uint64_t tiles) {
    ++window_.deferred[size_t(cls)];
    window_.deferred_tiles[size_t(cls)] += tiles;
  }

  void Count(BelowRead kind, const BelowEntry& entry, uint32_t reader, uint32_t start,
             uint32_t tiles, bool completed) {
    ++window_.reads[size_t(kind)];
    window_.read_tiles[size_t(kind)] += tiles;
    const bool resolve_class = IsBelowResolveClass(kind);
    auto& sigs = resolve_class ? window_.resolve_sigs : window_.sigs;
    const size_t sig_capacity = resolve_class ? kResolveSigCapacity : kSigCapacity;
    const BelowSigKey key{uint8_t(kind), entry.clearer, entry.owner, reader};
    auto it = sigs.find(key);
    if (it == sigs.end()) {
      if (sigs.size() >= sig_capacity) {
        ++(resolve_class ? window_.resolve_sig_overflow : window_.sig_overflow);
      } else {
        it = sigs.emplace(key, BelowSigCount()).first;
      }
    }
    if (it != sigs.end()) {
      ++it->second.n;
      it->second.tiles += tiles;
    }
    BelowReadEvent event{kind,  entry.clearer,    entry.owner, reader,    start,
                         tiles, seq_ - entry.seq, entry.real,  completed, BelowResolveDetail()};
    if (resolve_class) {
      if (resolve_events_logged_ < kEventCapacity) {
        ++resolve_events_logged_;
        event.detail = detail_;
        resolve_events_.push_back(event);
      }
    } else if (events_logged_ < kEventCapacity) {
      ++events_logged_;
      events_.push_back(event);
    }
  }

  uint32_t tile_count_ = kBelowEdramTiles;
  std::map<uint32_t, BelowEntry> entries_;
  BelowWindow window_;
  std::vector<BelowReadEvent> events_;
  std::vector<BelowReadEvent> resolve_events_;
  uint64_t events_logged_ = 0;
  uint64_t resolve_events_logged_ = 0;
  uint64_t seq_ = 0;
  BelowResolveDetail detail_;
};

// " below=left:,tiles:,live:,overflow: below_read=draw:,owner:,transfer:,rclear:,resolve:
// below_tiles=draw:,..." appended to MCLA_XFER_EXTENT; l113: then
// " deferred=on:,resolve:,claim:,exact:,leave:,overflow:,flush:,restore:,missing:,xfers:
// deferred_tiles=resolve:,...".
inline std::string FormatBelowFields(const BelowWindow& w, size_t live) {
  std::string s = fmt::format(" below=left:{},tiles:{},live:{},overflow:{} below_read=", w.left,
                              w.left_tiles, live, w.overflow);
  for (size_t i = 0; i < kBelowReadCount; ++i) {
    s += fmt::format("{}{}:{}", i ? "," : "", kBelowReadNames[i], w.reads[i]);
  }
  s += " below_tiles=";
  for (size_t i = 0; i < kBelowReadCount; ++i) {
    s += fmt::format("{}{}:{}", i ? "," : "", kBelowReadNames[i], w.read_tiles[i]);
  }
  return s;
}

inline std::string FormatDeferredFields(const BelowWindow& w, bool on, uint32_t mode = 2) {
  std::string s = fmt::format(" deferred=on:{}", on ? 1 : 0);
  for (size_t i = 0; i < kBelowDeferredCount; ++i) {
    s += fmt::format(",{}:{}", kBelowDeferredNames[i], w.deferred[i]);
  }
  s += fmt::format(",xfers:{},mode:{} deferred_tiles=", w.deferred_xfers, mode);
  for (size_t i = 0; i < kBelowDeferredCount; ++i) {
    s += fmt::format("{}{}:{}", i ? "," : "", kBelowDeferredNames[i], w.deferred_tiles[i]);
  }
  return s;
}

inline std::string FormatBelowSigs(const std::map<BelowSigKey, BelowSigCount>& sigs,
                                   size_t max_entries) {
  std::vector<std::pair<BelowSigKey, BelowSigCount>> v(sigs.begin(), sigs.end());
  std::stable_sort(v.begin(), v.end(), [](const auto& a, const auto& b) {
    return a.second.n != b.second.n ? a.second.n > b.second.n : a.second.tiles > b.second.tiles;
  });
  std::string s;
  for (size_t i = 0; i < v.size() && i < max_entries; ++i) {
    if (i) {
      s += '|';
    }
    s += fmt::format("{}.{}>{}>{}:{}:{}", kBelowReadNames[v[i].first.kind],
                     FormatBelowKey(v[i].first.clearer), FormatBelowKey(v[i].first.owner),
                     FormatBelowKey(v[i].first.reader), v[i].second.n, v[i].second.tiles);
  }
  return s.empty() ? std::string("-") : s;
}

// "kind.clearer>owner>reader:n:tiles|..." the most frequent first (at most
// max_entries), "-" when empty. l113: draw / owner / transfer only.
inline std::string FormatBelowTop(const BelowWindow& w, size_t max_entries) {
  return FormatBelowSigs(w.sigs, max_entries);
}
// l113 (F2): the resolve and resolve-clear signatures, not competing with the
// claims.
inline std::string FormatBelowResolveTop(const BelowWindow& w, size_t max_entries) {
  return FormatBelowSigs(w.resolve_sigs, max_entries);
}

inline std::string FormatBelowEvent(const BelowReadEvent& e) {
  return fmt::format(
      "MCLA_XFER_BELOW_READ v=1 read={} clearer={} owner={} reader={} tiles={}+{} age={}",
      kBelowReadNames[size_t(e.kind)], FormatBelowKey(e.clearer), FormatBelowKey(e.owner),
      FormatBelowKey(e.reader), e.start, e.tiles, e.age);
}

// l113 (F2): a resolve-class read with the resolve it belongs to. deferred=
// done (completed before the read), exact (a resolve clear whose chain is
// exact), owed (an audit range: the deferred claim would complete), skip (an
// audit range with an exact chain).
inline std::string FormatBelowResolveEvent(const BelowReadEvent& e) {
  const bool exact =
      e.kind == BelowRead::kResolveClear && BelowChainExact(e.clearer, e.owner, e.reader);
  const char* deferred = e.completed ? "done" : (exact ? (e.real ? "exact" : "skip") : "owed");
  std::string s = fmt::format(
      "MCLA_XFER_BELOW_RES v=1 read={} clearer={} owner={} reader={} tiles={}+{} age={} "
      "deferred={}",
      kBelowReadNames[size_t(e.kind)], FormatBelowKey(e.clearer), FormatBelowKey(e.owner),
      FormatBelowKey(e.reader), e.start, e.tiles, e.age, deferred);
  if (e.detail.valid) {
    s += fmt::format(" src={} addr=0x{:08X} len={} rect={},{},{}x{} dest_fmt={}",
                     FormatBelowKey(e.detail.source & ~kBelowResolveReader), e.detail.address,
                     e.detail.length, e.detail.x, e.detail.y, e.detail.width, e.detail.height,
                     e.detail.dest_format);
  }
  return s;
}

}  // namespace rex::graphics
