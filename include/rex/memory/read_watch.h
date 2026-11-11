#pragma once

#include <algorithm>
#include <cstddef>
#include <cstdint>
#include <string>
#include <unordered_map>
#include <utility>
#include <vector>

#include <fmt/format.h>

namespace rex::memory {

// l92 (M11 KI-074): d3d12_readback_read_watch names the guest code that reads
// the bytes a read-back delivery put into guest memory.
//
// After each delivery of a key (the host memcpy goes through the physical
// view, which is never protected), the command processor arms the key: the
// host pages of the key's range in the three guest-physical virtual aliases
// (A0000000, C0000000, E0000000) are set to no access. The first access of
// any thread to an armed page faults; the fault handler (under the global
// critical region, as for write watches) records one hit, disarms every armed
// key on the faulting page and gives each disarmed page back its canonical
// protection (read-only while the page is write-watched, else the guest
// protection), then the access re-executes. A key stays disarmed until its
// next delivery, so the cost is one fault per key per delivery.
//
// Exactness with write watches: a page is armed only when its host protection
// equals its canonical protection, and while armed any write-watch arm or
// disarm that touches it sets the canonical protection itself (so the read
// watch of that page is simply lost). Restoring the canonical protection at
// disarm therefore gives back exactly what the page would have without the
// read watch. A write to an armed page disarms it first; the write then
// re-executes and, on a write-watched page, faults again into the existing
// write-watch path (texture invalidation unchanged).
//
// This header holds the pure state (unit-tested in
// tests/unit/memory/read_watch_test.cpp); Memory applies the protection.

inline constexpr uint32_t kReadWatchLineVersion = 1;
// Per-minute caps: MCLA_RB_READ hit lines, and faults after which no key is
// armed again until the minute ends (deliveries are then only counted).
inline constexpr uint32_t kReadWatchLineCapPerMinute = 200;
inline constexpr uint64_t kReadWatchFaultCapPerMinute = 20000;
// Keys tracked at once (a disarmed key is recycled when full).
inline constexpr size_t kReadWatchMaxKeys = 1024;
// Hits buffered between two drains by the command processor.
inline constexpr size_t kReadWatchHitRing = 256;

// Delivery and fault state of one key: deliver -> armed -> first access ->
// disarmed -> (next delivery) armed.
struct ReadWatchKeyState {
  bool armed = false;
  uint64_t deliveries = 0;
  uint64_t faults = 0;
  // Delivery clock of the last delivery (command processor frame and
  // submission when the key was delivered).
  uint64_t frame = 0;
  uint64_t submission = 0;
};

enum class ReadWatchDeliverAction : uint8_t {
  // The key was disarmed: its pages must be protected now.
  kArm,
  // The key is still armed (not accessed since the last delivery): only the
  // delivery clock moves.
  kRefresh,
  // Over the minute's fault cap: not armed, only counted.
  kSuppressed,
};

inline ReadWatchDeliverAction ReadWatchOnDeliver(ReadWatchKeyState& state, uint64_t frame,
                                                 uint64_t submission, bool arm_allowed) {
  ++state.deliveries;
  if (state.armed) {
    state.frame = frame;
    state.submission = submission;
    return ReadWatchDeliverAction::kRefresh;
  }
  if (!arm_allowed) {
    return ReadWatchDeliverAction::kSuppressed;
  }
  state.armed = true;
  state.frame = frame;
  state.submission = submission;
  return ReadWatchDeliverAction::kArm;
}

// The first access after a delivery: true (and the key disarms) only while
// armed.
inline bool ReadWatchOnFault(ReadWatchKeyState& state) {
  if (!state.armed) {
    return false;
  }
  state.armed = false;
  ++state.faults;
  return true;
}

// Minute budget of the command processor (lines and the fault cap).
struct ReadWatchBudget {
  uint32_t line_cap = kReadWatchLineCapPerMinute;
  uint64_t fault_cap = kReadWatchFaultCapPerMinute;
  uint32_t lines = 0;
  uint64_t faults = 0;
  uint64_t lines_dropped = 0;

  bool ArmAllowed() const { return faults < fault_cap; }
  void NoteFaults(uint64_t count) { faults += count; }
  bool TakeLine() {
    if (lines >= line_cap) {
      ++lines_dropped;
      return false;
    }
    ++lines;
    return true;
  }
  void ResetMinute() {
    lines = 0;
    faults = 0;
    lines_dropped = 0;
  }
};

// Host pages held at no access by armed keys (an alias index and a host
// system page index packed into one value), reference-counted because keys
// may share a page.
inline constexpr uint64_t ReadWatchPageId(uint32_t alias, uint32_t system_page) {
  return (uint64_t(alias) << 32) | system_page;
}

class ReadWatchPageOwnership {
 public:
  // True when this is the first holder: the page must be protected now.
  bool Acquire(uint64_t page) { return ++refs_[page] == 1; }
  // True when this was the last holder: the page must be restored now.
  bool Release(uint64_t page) {
    auto it = refs_.find(page);
    if (it == refs_.end()) {
      return false;
    }
    if (--it->second) {
      return false;
    }
    refs_.erase(it);
    return true;
  }
  bool Held(uint64_t page) const { return refs_.find(page) != refs_.end(); }
  size_t size() const { return refs_.size(); }
  void Clear() { refs_.clear(); }

 private:
  std::unordered_map<uint64_t, uint32_t> refs_;
};

struct ReadWatchEntry {
  uint64_t key = 0;
  uint32_t base = 0;
  uint32_t length = 0;
  ReadWatchKeyState state;
  // Pages this key holds while armed (ReadWatchPageId values).
  std::vector<uint64_t> held;

  bool ContainsPhysical(uint32_t physical) const {
    return physical >= base && uint64_t(physical) < uint64_t(base) + length;
  }
  bool OverlapsPhysicalPage(uint32_t physical) const {
    if (!length) {
      return false;
    }
    const uint32_t page = physical >> 12;
    return page >= (base >> 12) && page <= uint32_t((uint64_t(base) + length - 1) >> 12);
  }
};

class ReadWatchRegistry {
 public:
  explicit ReadWatchRegistry(size_t max_keys = kReadWatchMaxKeys) : max_keys_(max_keys) {}

  // The entry of the key, created when absent (a disarmed entry is recycled
  // when the registry is full). nullptr when full of armed keys. Entry
  // pointers stay valid until Clear() (the storage never reallocates).
  ReadWatchEntry* GetOrAdd(uint64_t key, uint32_t base, uint32_t length) {
    if (entries_.capacity() < max_keys_) {
      entries_.reserve(max_keys_);
    }
    auto it = index_.find(key);
    if (it != index_.end()) {
      ReadWatchEntry& e = entries_[it->second];
      if (!e.state.armed) {
        e.base = base;
        e.length = length;
      }
      return &e;
    }
    size_t slot = entries_.size();
    if (entries_.size() >= max_keys_) {
      slot = SIZE_MAX;
      for (size_t i = 0; i < entries_.size(); ++i) {
        if (!entries_[i].state.armed) {
          slot = i;
          break;
        }
      }
      if (slot == SIZE_MAX) {
        return nullptr;
      }
      index_.erase(entries_[slot].key);
      entries_[slot] = ReadWatchEntry();
    } else {
      entries_.emplace_back();
    }
    ReadWatchEntry& e = entries_[slot];
    e.key = key;
    e.base = base;
    e.length = length;
    index_[key] = slot;
    return &e;
  }

  ReadWatchEntry* Find(uint64_t key) {
    auto it = index_.find(key);
    return it == index_.end() ? nullptr : &entries_[it->second];
  }

  // The hit key of an access to `physical`: an armed key whose byte range
  // contains it, else an armed key sharing its 4 KiB page; SIZE_MAX if none.
  size_t FindHit(uint32_t physical) const {
    size_t page_hit = SIZE_MAX;
    for (size_t i = 0; i < entries_.size(); ++i) {
      const ReadWatchEntry& e = entries_[i];
      if (!e.state.armed) {
        continue;
      }
      if (e.ContainsPhysical(physical)) {
        return i;
      }
      if (page_hit == SIZE_MAX && e.OverlapsPhysicalPage(physical)) {
        page_hit = i;
      }
    }
    return page_hit;
  }

  // Armed keys sharing the 4 KiB page of `physical`.
  std::vector<size_t> ArmedOnPage(uint32_t physical) const {
    std::vector<size_t> out;
    for (size_t i = 0; i < entries_.size(); ++i) {
      if (entries_[i].state.armed && entries_[i].OverlapsPhysicalPage(physical)) {
        out.push_back(i);
      }
    }
    return out;
  }

  size_t armed_count() const {
    size_t n = 0;
    for (const ReadWatchEntry& e : entries_) {
      n += e.state.armed ? 1 : 0;
    }
    return n;
  }
  size_t size() const { return entries_.size(); }
  ReadWatchEntry& at(size_t i) { return entries_[i]; }
  const ReadWatchEntry& at(size_t i) const { return entries_[i]; }
  void Clear() {
    entries_.clear();
    entries_.shrink_to_fit();
    index_.clear();
  }

 private:
  size_t max_keys_;
  std::vector<ReadWatchEntry> entries_;
  std::unordered_map<uint64_t, size_t> index_;
};

// One recorded first access (filled by the fault handler, logged by the
// command processor).
struct ReadWatchHit {
  uint64_t key = 0;
  uint32_t fault_guest = 0;
  uint32_t fault_physical = 0;
  bool is_write = false;
  // The address is inside the key's byte range (else it only shares a page).
  bool in_range = false;
  // Other armed keys on the same page disarmed by this fault.
  uint32_t collateral = 0;
  uint64_t host_pc = 0;
  uint64_t guest_lr = 0;
  uint32_t guest_thread = 0;
  uint32_t host_thread = 0;
  uint64_t deliver_frame = 0;
  uint64_t deliver_submission = 0;
  uint64_t fault_frame = 0;
  uint64_t fault_submission = 0;
};

// Memory-side counters (taken by the command processor once a minute).
struct ReadWatchCounters {
  uint64_t deliveries = 0;
  uint64_t arms = 0;
  uint64_t refreshes = 0;
  uint64_t suppressed = 0;
  uint64_t full = 0;
  uint64_t arm_pages = 0;
  uint64_t arm_shared_pages = 0;
  uint64_t arm_mismatch_pages = 0;
  uint64_t protect_calls = 0;
  uint64_t restore_calls = 0;
  uint64_t protect_failures = 0;
  uint64_t faults = 0;
  uint64_t write_faults = 0;
  uint64_t collateral = 0;
  uint64_t hits_dropped = 0;
};

// Top-N of a count map, highest first (ties by key), as "k:v,k:v".
template <typename Key, typename KeyFormat>
std::string FormatReadWatchTop(const std::unordered_map<Key, uint64_t>& counts, size_t n,
                               KeyFormat key_format) {
  std::vector<std::pair<Key, uint64_t>> sorted(counts.begin(), counts.end());
  std::sort(sorted.begin(), sorted.end(), [](const auto& a, const auto& b) {
    return a.second != b.second ? a.second > b.second : a.first < b.first;
  });
  std::string out;
  for (size_t i = 0; i < sorted.size() && i < n; ++i) {
    if (!out.empty()) {
      out += ',';
    }
    out += key_format(sorted[i].first);
    out += fmt::format(":{}", sorted[i].second);
  }
  return out.empty() ? std::string("-") : out;
}

// Ages of a hit (frames and submissions since the key's delivery).
inline uint64_t ReadWatchAge(uint64_t now, uint64_t delivered) {
  return now >= delivered ? now - delivered : 0;
}

}  // namespace rex::memory
