#pragma once
/**
 * M11 l112 (KI-084, d3d12_draw_extent_from_rect): the "below" audit.
 *
 * A rectangle-list draw bounded by d3d12_draw_extent_from_rect claims only the
 * EDRAM tile rows down to its rectangle; the tiles of the old (estimated)
 * extent below the bound keep their previous owner. Without the bound the draw
 * took those tiles too (transferring the previous owner's data into its own
 * render target). This audit remembers every such "left-behind" tile range
 * (start, end, the bounded render target = clearer, the owner left in place)
 * and counts the later events that read them before both ways converge again:
 *
 *   draw     the clearer itself claims the tiles later (bound: a transfer from
 *            the owner now; without the bound: nothing, the clearer had them)
 *   owner    the previous owner claims them back (bound: nothing; without the
 *            bound: a transfer clearer -> owner)
 *   transfer another render target claims them (bound: owner -> reader
 *            directly; without the bound: clearer -> reader)
 *   rclear   a resolve clear claims them (as transfer)
 *   resolve  a resolve copy reads them (bound: the owner's data is dumped;
 *            without the bound: the clearer's copy of it). Does not converge.
 *
 * A claim of any kind removes the claimed part: after it the owner is the
 * same with and without the bound. Works the same with the bound applied and
 * with the verify (old extent used): the ranges are what the bound leaves (or
 * would leave) to another owner.
 *
 * Render-target keys are the raw 32-bit RenderTargetKey values (base 11 bits,
 * pitch in 32bpp tiles 8, MSAA log2 2, depth 1, resource format 4), formatted
 * as in MCLA_XFER signatures: c0m1p2b945 = colour format 0, 1x, pitch 2,
 * base 945. Pure: no SDK types, unit-tested in extent_below_audit_test.cpp.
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

// The raw RenderTargetKey layout (cache.h; static_assert'ed in cache.cpp).
inline constexpr uint32_t kBelowKeyBaseBits = 11;
inline constexpr uint32_t kBelowKeyPitchBits = 8;
inline constexpr uint32_t kBelowKeyMsaaBits = 2;
inline constexpr uint32_t kBelowKeyFormatBits = 4;

inline uint32_t MakeBelowKey(uint32_t base, uint32_t pitch_tiles_at_32bpp, uint32_t msaa_log2,
                             bool is_depth, uint32_t format) {
  return (base & 0x7FF) | ((pitch_tiles_at_32bpp & 0xFF) << 11) | ((msaa_log2 & 3) << 19) |
         (uint32_t(is_depth) << 21) | ((format & 0xF) << 22);
}

// Readers that are not render targets: resolves, by EDRAM base.
inline constexpr uint32_t kBelowResolveReader = 0x80000000u;

inline std::string FormatBelowKey(uint32_t key) {
  if (key & kBelowResolveReader) {
    return fmt::format("res@b{}", key & 0x7FF);
  }
  if (!key) {
    return "-";
  }
  return fmt::format("{}{}m{}p{}b{}", ((key >> 21) & 1) ? 'd' : 'c', (key >> 22) & 0xF,
                     1u << ((key >> 19) & 3), (key >> 11) & 0xFF, key & 0x7FF);
}

struct BelowEntry {
  uint32_t start;  // global tiles, [start, end) inside [0, kBelowEdramTiles)
  uint32_t end;
  uint32_t clearer;  // the bounded render target
  uint32_t owner;    // the owner the bound left in place
  uint64_t seq;      // Leave order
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
  uint64_t overflow = 0;    // oldest ranges dropped (capacity)
  std::array<uint64_t, kBelowReadCount> reads{};
  std::array<uint64_t, kBelowReadCount> read_tiles{};
  std::map<BelowSigKey, BelowSigCount> sigs;
  uint64_t sig_overflow = 0;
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
};

class ExtentBelowAudit {
 public:
  static constexpr size_t kCapacity = 512;
  static constexpr size_t kSigCapacity = 64;
  static constexpr size_t kEventCapacity = 32;

  bool empty() const { return entries_.empty(); }
  size_t size() const { return entries_.size(); }
  // Non-overlapping ranges by start tile.
  const std::map<uint32_t, BelowEntry>& entries() const { return entries_; }
  const BelowWindow& window() const { return window_; }

  // A range [start, start + length) (EDRAM wrap allowed) that the bound left
  // with owner (not the clearer, not empty). Replaces older ranges there.
  void Leave(uint32_t start, uint32_t length, uint32_t clearer, uint32_t owner) {
    if (!length || !owner || owner == clearer) {
      return;
    }
    ++seq_;
    ForEachPart(start, length, [&](uint32_t s, uint32_t e) {
      Cut(s, e, nullptr);
      entries_.emplace(s, BelowEntry{s, e, clearer, owner, seq_});
      ++window_.left;
      window_.left_tiles += e - s;
    });
    while (entries_.size() > kCapacity) {
      auto oldest = entries_.begin();
      for (auto it = entries_.begin(); it != entries_.end(); ++it) {
        if (it->second.seq < oldest->second.seq) {
          oldest = it;
        }
      }
      entries_.erase(oldest);
      ++window_.overflow;
    }
  }

  // An ownership change of [start, start + length) (EDRAM wrap allowed) to dest.
  void OnClaim(uint32_t dest, uint32_t start, uint32_t length, bool resolve_clear) {
    if (entries_.empty() || !length) {
      return;
    }
    ForEachPart(start, length, [&](uint32_t s, uint32_t e) {
      Cut(s, e, [&](const BelowEntry& entry, uint32_t os, uint32_t oe) {
        const BelowRead kind = resolve_clear           ? BelowRead::kResolveClear
                               : dest == entry.clearer ? BelowRead::kDraw
                               : dest == entry.owner   ? BelowRead::kOwner
                                                       : BelowRead::kTransfer;
        Count(kind, entry, dest, os, oe - os);
      });
    });
  }

  // A resolve copy reading rows of row_length tiles every pitch tiles from
  // base (ResolveInfo::GetCopyEdramTileSpan), EDRAM wrap allowed. Each
  // overlapping range counts once; nothing is removed.
  void OnResolve(uint32_t base, uint32_t row_length, uint32_t rows, uint32_t pitch) {
    if (entries_.empty() || !row_length || !rows) {
      return;
    }
    const uint32_t reader = kBelowResolveReader | (base & 0x7FF);
    std::map<uint32_t, std::pair<uint32_t, uint32_t>> hits;  // entry start -> first, tiles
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
          auto h = hits.emplace(it->first, std::make_pair(os, 0u)).first;
          h->second.first = std::min(h->second.first, os);
          h->second.second += oe - os;
        }
      });
    }
    for (const auto& h : hits) {
      Count(BelowRead::kResolve, entries_.at(h.first), reader, h.second.first, h.second.second);
    }
  }

  // The window counters; the left-behind ranges stay.
  BelowWindow TakeWindow() {
    BelowWindow w = std::move(window_);
    window_ = BelowWindow();
    return w;
  }
  // The read events not yet taken (at most kEventCapacity over the session).
  std::vector<BelowReadEvent> TakeEvents() {
    std::vector<BelowReadEvent> events;
    events.swap(events_);
    return events;
  }

  void Reset() {
    entries_.clear();
    window_ = BelowWindow();
    events_.clear();
  }

 private:
  template <typename F>
  static void ForEachPart(uint32_t start, uint32_t length, F&& f) {
    start &= kBelowEdramTiles - 1;
    length = std::min(length, kBelowEdramTiles);
    const uint32_t end = start + length;
    f(start, std::min(end, kBelowEdramTiles));
    if (end > kBelowEdramTiles) {
      f(0, end - kBelowEdramTiles);
    }
  }

  // Removes [s, e) from the ranges, calling on_overlap(entry, os, oe) for each
  // removed part (when not null).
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

  void Count(BelowRead kind, const BelowEntry& entry, uint32_t reader, uint32_t start,
             uint32_t tiles) {
    ++window_.reads[size_t(kind)];
    window_.read_tiles[size_t(kind)] += tiles;
    const BelowSigKey key{uint8_t(kind), entry.clearer, entry.owner, reader};
    auto it = window_.sigs.find(key);
    if (it == window_.sigs.end()) {
      if (window_.sigs.size() >= kSigCapacity) {
        ++window_.sig_overflow;
      } else {
        it = window_.sigs.emplace(key, BelowSigCount()).first;
      }
    }
    if (it != window_.sigs.end()) {
      ++it->second.n;
      it->second.tiles += tiles;
    }
    if (events_logged_ < kEventCapacity) {
      ++events_logged_;
      events_.push_back(
          BelowReadEvent{kind, entry.clearer, entry.owner, reader, start, tiles, seq_ - entry.seq});
    }
  }

  std::map<uint32_t, BelowEntry> entries_;
  BelowWindow window_;
  std::vector<BelowReadEvent> events_;
  uint64_t events_logged_ = 0;
  uint64_t seq_ = 0;
};

// " below=left:,tiles:,live:,overflow: below_read=draw:,owner:,transfer:,rclear:,resolve:
// below_tiles=draw:,..." appended to MCLA_XFER_EXTENT.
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

// "kind.clearer>owner>reader:n:tiles|..." the most frequent first (at most
// max_entries), "-" when empty.
inline std::string FormatBelowTop(const BelowWindow& w, size_t max_entries) {
  std::vector<std::pair<BelowSigKey, BelowSigCount>> v(w.sigs.begin(), w.sigs.end());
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

inline std::string FormatBelowEvent(const BelowReadEvent& e) {
  return fmt::format(
      "MCLA_XFER_BELOW_READ v=1 read={} clearer={} owner={} reader={} tiles={}+{} age={}",
      kBelowReadNames[size_t(e.kind)], FormatBelowKey(e.clearer), FormatBelowKey(e.owner),
      FormatBelowKey(e.reader), e.start, e.tiles, e.age);
}

}  // namespace rex::graphics
