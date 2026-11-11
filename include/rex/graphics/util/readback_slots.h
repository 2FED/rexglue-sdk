#pragma once

#include <cstdint>
#include <string>

#include <fmt/format.h>

namespace rex::graphics {

// M10-002: decision logic of the two-slot read-back resolve path
// (D3D12CommandProcessor::IssueCopy_ReadbackResolvePath), extracted so that it
// can be planned before the GPU copy is recorded and unit-tested.
//
// Every read-back key (guest address, length) has two READBACK-heap slots.
// Resolve N of a key writes slot w = current_index, then reads:
// - full: its own slot w after a full queue wait;
// - fast, some: the previous slot 1 - w (written by resolve N-1 of the key),
//   unless that slot is missing, too small or unmapped (a miss: full queue
//   wait, read slot w), or the l55 sync rules force it
//   (d3d12_readback_sync_composite: full queue wait, read slot w);
// - some only: the guest copy happens only on a miss, a forced resolve, or
//   when the per-key counter reaches 4 (every 4th resolve), else it is
//   deferred.
// Then current_index flips.
//
// Step 1 (d3d12_readback_elide_unread): the bytes the GPU copies into slot w
// at resolve N are read only by resolve N itself (miss, forced, full) or by
// the next resolve N+1 of the same key, when N+1 reads the previous slot. In
// some mode N+1 reads the previous slot only if it is neither a miss nor
// forced and its counter reaches the interval, that is only if
//   next_resolves_since_copy + 1 >= 4,
// where next_resolves_since_copy is the counter that N leaves behind. Whether
// N+1 is a miss or forced is unknown at N, but neither reads slot w, so the
// condition is exact and conservative. Later resolves (N+2 and on) never read
// the content N wrote: N+2 writes slot w again (or elides it, which the same
// argument covers by induction), and an eviction (60 frames, or the 256-key
// cap) removes both slots so the next resolve of the key is a miss.
// So in some mode the GPU copy of N is elided exactly when
//   !own_slot && next_resolves_since_copy + 1 < 4, own_slot = miss || forced.
// The slot allocation, the counters, the miss test (slot presence, size,
// mapping) and current_index are unchanged, so the guest receives identical
// bytes.
//
// Guard: if the mode is switched at run time from some to fast between two
// resolves of a key, the next resolve may read a previous slot whose copy was
// elided. The plan detects that (slot_elided) before recording and turns it
// into a miss (record, wait, read the own slot). It never fires in a constant
// some mode (unit-tested) and is counted (guard_misses).
//
// Pure (no globals, no OS or D3D12 calls); unit-tested in
// tests/unit/graphics/readback_slots_test.cpp.

inline constexpr uint32_t kReadbackSlotsSomeInterval = 4;
inline constexpr uint32_t kReadbackLineVersion = 1;

enum class ReadbackPlanMode : uint8_t {
  kFast,
  kSome,
  kFull,  // also used for a disabled mode seen inside the path (it waits)
};

inline const char* ReadbackPlanModeName(ReadbackPlanMode mode) {
  switch (mode) {
    case ReadbackPlanMode::kFast:
      return "fast";
    case ReadbackPlanMode::kSome:
      return "some";
    case ReadbackPlanMode::kFull:
      return "full";
  }
  return "unknown";
}

// Per-key slot state that the decision depends on (the D3D12 entry also holds
// the buffers, sizes, mappings and the last-used frame).
struct ReadbackSlotState {
  uint32_t current_index = 0;
  uint32_t resolves_since_copy = 0;
  // The last resolve that wrote this slot did not record its GPU copy (the
  // slot holds older bytes that nobody may read).
  bool slot_elided[2] = {false, false};
};

// What a resolve that reads the previous slot finds there (diagnostics:
// d3d12_livery_diag v1, d3d12_livery_diag2 v2/v3). A slot is written when the
// last resolve that used it as its own slot recorded its GPU copy; a slot
// whose last copy was elided (slot_elided) or that no recorded copy ever
// reached (submission_written == 0) holds no bytes of that resolve. With
// elision only a deferred resolve (no guest copy) can have read_index on such
// a slot: a guest copy from it is turned into a guard miss by the plan.
// - kUnwritten: the slot holds no bytes of its last resolve (nothing the
//   guest could be given; the elision artifact, not a hazard by itself);
// - kUnfenced: written, but its submission is not known complete;
// - kComplete: written and its submission is known complete.
enum class ReadbackPreviousSlot : uint8_t {
  kComplete,
  kUnfenced,
  kUnwritten,
};

inline ReadbackPreviousSlot ClassifyReadbackPreviousSlot(bool slot_elided,
                                                         uint64_t submission_written,
                                                         uint64_t submission_completed) {
  if (slot_elided || !submission_written) {
    return ReadbackPreviousSlot::kUnwritten;
  }
  return submission_written <= submission_completed ? ReadbackPreviousSlot::kComplete
                                                    : ReadbackPreviousSlot::kUnfenced;
}

struct ReadbackPlanInput {
  ReadbackPlanMode mode = ReadbackPlanMode::kSome;
  // Slot 1 - current_index exists, is mapped and is large enough for the
  // written length (fast and some read it).
  bool previous_slot_usable = false;
  // The l55 sync rules force this resolve unless it is a miss
  // (ShouldForceReadbackSync with cache_miss = false).
  bool force_unless_miss = false;
  // d3d12_readback_elide_unread.
  bool elide_unread = false;
  // d3d12_readback_sync_steady_fast (some mode, readback_sync.h): this
  // resolve is steady-exempt and gets a guest copy from the previous slot
  // whenever that slot is known complete (previous_slot_complete: written,
  // not elided, its submission fence passed), instead of every 4th resolve;
  // its own GPU copy is never elided. Ignored by full and fast, and for a
  // miss or a forced resolve (they read their own slot anyway).
  // M11-007c: the command processor sets previous_slot_complete after the
  // bounded fence wait, or forces the resolve (ReadbackSteadyDelivery).
  bool steady_fast = false;
  bool previous_slot_complete = false;
  // l88 (KI-074): the previous slot as the command processor finds it with a
  // polled fence (ClassifyReadbackPreviousSlot; polling never submits or
  // waits). Set for some-mode resolves whose cadence copy may be due; it only
  // feeds ReadbackPlan::cadence_previous unless fenced_cadence is set.
  ReadbackPreviousSlot previous_polled = ReadbackPreviousSlot::kComplete;
  // d3d12_readback_fenced_delivery (some mode): a cadence copy whose previous
  // slot is not known complete is not made (ReadbackPlan::cadence_deferred);
  // the command processor delivers the slot once its submission completes.
  bool fenced_cadence = false;
  // l92 (KI-074) d3d12_readback_age_inject (some mode, set by the command
  // processor only for non-exempt keys): an every-4th cadence copy that falls
  // due is held for this many frames (no copy, the counter stays due, so the
  // first resolve at least age_inject_frames frames later copies the
  // previous slot as usual). The guest bytes of the key are then that many
  // frames older; nothing waits. age_inject_due_frame is the key's state: the
  // frame its held copy first fell due (kReadbackAgeInjectNone: none).
  uint32_t age_inject_frames = 0;
  uint64_t age_inject_due_frame = UINT64_MAX;
  uint64_t frame = 0;
};

inline constexpr uint64_t kReadbackAgeInjectNone = UINT64_MAX;
inline constexpr uint32_t kReadbackAgeInjectMaxFrames = 8;

struct ReadbackPlan {
  uint32_t write_index = 0;
  uint32_t read_index = 0;
  // full: wait for the queue, read the own slot.
  bool wait_full = false;
  // The previous slot is unusable: wait for the queue, read the own slot.
  bool miss = false;
  // The previous slot would be read but its copy was elided (only after a
  // mode switch); handled as a miss.
  bool guard_miss = false;
  // The l55 sync rules force a wait and a read of the own slot.
  bool forced = false;
  // The guest copy happens now (should_copy).
  bool copies_now = true;
  // The GPU copy into slot write_index is recorded.
  bool record_gpu = true;
  // resolves_since_copy after this resolve (some mode; other modes keep it).
  uint32_t next_resolves_since_copy = 0;
  // steady_fast: the guest copy is a fast copy of the complete previous
  // slot, or the slot was not known complete and the some cadence applied.
  bool steady_fast_copy = false;
  bool steady_fast_skipped = false;
  // l88 (KI-074), some mode: the every-4th guest copy from the previous slot
  // is due (not own slot, not a steady fast copy, the slot not elided);
  // cadence_previous is in.previous_polled for it. cadence_deferred: with
  // fenced_cadence that slot was not known complete, so no copy is made now
  // (copies_now false) and the cadence restarts as if it had copied.
  bool cadence = false;
  bool cadence_deferred = false;
  ReadbackPreviousSlot cadence_previous = ReadbackPreviousSlot::kComplete;
  // l92: the due cadence copy was held (age_inject_frames), and the key's
  // held-since frame after this resolve.
  bool age_injected = false;
  uint64_t next_age_inject_due_frame = UINT64_MAX;

  bool own_slot() const { return read_index == write_index; }
};

inline ReadbackPlan PlanReadbackResolve(const ReadbackSlotState& state,
                                        const ReadbackPlanInput& in) {
  ReadbackPlan plan;
  plan.write_index = state.current_index & 1;
  plan.next_resolves_since_copy = state.resolves_since_copy;
  plan.next_age_inject_due_frame = in.age_inject_due_frame;
  if (in.mode == ReadbackPlanMode::kFull) {
    plan.wait_full = true;
    plan.read_index = plan.write_index;
    return plan;
  }
  const uint32_t previous_index = 1 - plan.write_index;
  plan.miss = !in.previous_slot_usable;
  plan.forced = in.force_unless_miss && !plan.miss;
  bool own = plan.miss || plan.forced;
  if (in.mode == ReadbackPlanMode::kSome) {
    if (in.steady_fast && !own) {
      plan.steady_fast_copy = in.previous_slot_complete;
      plan.steady_fast_skipped = !in.previous_slot_complete;
    }
    plan.copies_now =
        own || plan.steady_fast_copy || state.resolves_since_copy + 1 >= kReadbackSlotsSomeInterval;
    // l88: an elided previous slot is the guard miss below, not a cadence copy.
    plan.cadence =
        plan.copies_now && !own && !plan.steady_fast_copy && !state.slot_elided[previous_index];
    if (plan.cadence && in.age_inject_frames) {
      // l92: hold the due copy until age_inject_frames frames have passed
      // since it first fell due.
      const uint64_t due =
          in.age_inject_due_frame == kReadbackAgeInjectNone ? in.frame : in.age_inject_due_frame;
      if (in.frame < due || in.frame - due < in.age_inject_frames) {
        plan.copies_now = false;
        plan.cadence = false;
        plan.age_injected = true;
        plan.next_age_inject_due_frame = due;
      }
    }
    if (plan.cadence) {
      plan.cadence_previous = in.previous_polled;
      if (in.fenced_cadence && in.previous_polled != ReadbackPreviousSlot::kComplete) {
        plan.copies_now = false;
        plan.cadence_deferred = true;
      }
    }
    if (plan.age_injected) {
      // Stays due: the next resolve of the key tries the copy again.
      plan.next_resolves_since_copy = state.resolves_since_copy;
    } else {
      plan.next_resolves_since_copy =
          (plan.copies_now || plan.cadence_deferred) ? 0 : state.resolves_since_copy + 1;
    }
    if (plan.copies_now || plan.cadence_deferred) {
      // Any guest copy (or a deferred cadence copy) ends a hold.
      plan.next_age_inject_due_frame = kReadbackAgeInjectNone;
    }
  }
  // The previous slot is read now only by a guest copy that is not own-slot.
  if (!own && plan.copies_now && state.slot_elided[previous_index]) {
    plan.guard_miss = true;
    own = true;
  }
  plan.read_index = own ? plan.write_index : previous_index;
  if (in.mode == ReadbackPlanMode::kSome && in.elide_unread) {
    plan.record_gpu =
        own || in.steady_fast || plan.next_resolves_since_copy + 1 >= kReadbackSlotsSomeInterval;
  }
  return plan;
}

// M11-007c: d3d12_readback_sync_steady_fast_wait_ms. How an exempt resolve
// with steady fast delivery (ReadbackPlanInput::steady_fast) gets its guest
// copy. The l75 A/B showed that with the GPU as the bottleneck the previous
// slot (resolve N-1 of the key, one frame ago) is often still queued when
// resolve N polls it; the l75 path then kept the some cadence, whose every
// 4th copy read that slot without a wait (pkc=0): 3-6 frames old, or a torn
// mix while the GPU copy runs during the memcpy. With a wait budget the
// exempt resolve never reads an unfenced slot:
// - kFast: the previous slot is complete at the poll: copy it now (1 frame);
// - kWait: the previous slot is written and its submission was already
//   executed (submission_written < submission_current), so its fence value
//   is signalled by the GPU alone: wait on that fence value only, at most
//   wait_ms (no submission is ended, no queue operation is awaited), then
//   copy it (kFast) or, on a timeout, force the own slot;
// - kForce: the previous slot cannot be waited for without CP work (never
//   written, elided, a different length, or recorded into the still open
//   submission): force the own slot this frame, as the pre-exemption rule c
//   did (targeted wait on the own copy, read slot w);
// - kCadence: wait_ms 0, the l75 behaviour (some cadence, unfenced every
//   4th copy), kept as the A/B control.
// The wait returns once the GPU has finished the submission that held the
// frame N-1 copy, so at this resolve the CP is at most ~1 frame (plus the
// rest of the submission) ahead of the GPU; while the GPU is the bottleneck
// the remaining queue (the rest of frame N-1 and frame N so far) keeps it
// busy, so the cap costs no GPU time.
// kNone: not a steady fast resolve (switch off, not exempt, not some mode,
// a miss or a resolve the rules force): the plan is unchanged.
// Non-exempt keys never reach this decision; they keep the some cadence.
enum class ReadbackSteadyDelivery : uint8_t {
  kNone,
  kFast,
  kWait,
  kForce,
  kCadence,
};

inline const char* ReadbackSteadyDeliveryName(ReadbackSteadyDelivery delivery) {
  switch (delivery) {
    case ReadbackSteadyDelivery::kNone:
      return "none";
    case ReadbackSteadyDelivery::kFast:
      return "fast";
    case ReadbackSteadyDelivery::kWait:
      return "wait";
    case ReadbackSteadyDelivery::kForce:
      return "force";
    case ReadbackSteadyDelivery::kCadence:
      return "cadence";
  }
  return "unknown";
}

struct ReadbackSteadyInput {
  // ReadbackPlanInput::steady_fast (exempt, some mode, switch on).
  bool steady_fast = false;
  // The plan reads the own slot anyway: a miss (previous slot unusable) or
  // a resolve the rules force.
  bool own = false;
  // The previous slot (ClassifyReadbackPreviousSlot with the polled fence)
  // and whether its written length is this resolve's length.
  ReadbackPreviousSlot previous = ReadbackPreviousSlot::kUnwritten;
  bool length_ok = false;
  // Its submission was executed (submission_written < submission_current):
  // the fence value is signalled without ending a submission.
  bool previous_submitted = false;
  // d3d12_readback_sync_steady_fast_wait_ms (0: kCadence).
  uint32_t wait_ms = 0;
};

inline ReadbackSteadyDelivery PlanReadbackSteadyDelivery(const ReadbackSteadyInput& in) {
  if (!in.steady_fast || in.own) {
    return ReadbackSteadyDelivery::kNone;
  }
  if (in.length_ok && in.previous == ReadbackPreviousSlot::kComplete) {
    return ReadbackSteadyDelivery::kFast;
  }
  if (!in.wait_ms) {
    return ReadbackSteadyDelivery::kCadence;
  }
  if (in.length_ok && in.previous == ReadbackPreviousSlot::kUnfenced && in.previous_submitted) {
    return ReadbackSteadyDelivery::kWait;
  }
  return ReadbackSteadyDelivery::kForce;
}

// The decision after the wait (wait_completed: kWait only, the fence value
// was reached within wait_ms).
struct ReadbackSteadyOutcome {
  // ReadbackPlanInput::previous_slot_complete.
  bool previous_slot_complete = false;
  // Forces the own slot (ReadbackPlanInput::force_unless_miss).
  bool force = false;
  bool waited = false;
  bool wait_timed_out = false;
  // The previous slot was not complete at the poll (a skip in the l75
  // terms: waited, forced or cadence).
  bool skip = false;
};

inline ReadbackSteadyOutcome ResolveReadbackSteadyDelivery(ReadbackSteadyDelivery delivery,
                                                           bool wait_completed) {
  ReadbackSteadyOutcome out;
  switch (delivery) {
    case ReadbackSteadyDelivery::kNone:
      break;
    case ReadbackSteadyDelivery::kFast:
      out.previous_slot_complete = true;
      break;
    case ReadbackSteadyDelivery::kWait:
      out.waited = true;
      out.skip = true;
      out.previous_slot_complete = wait_completed;
      out.wait_timed_out = !wait_completed;
      out.force = !wait_completed;
      break;
    case ReadbackSteadyDelivery::kForce:
      out.skip = true;
      out.force = true;
      break;
    case ReadbackSteadyDelivery::kCadence:
      out.skip = true;
      break;
  }
  return out;
}

// steady_unfenced_avoided: the some cadence that the l75 path would have
// kept for the key (`shadow`, the per-key resolves since its last copy in
// that path: reset by a fast copy, advanced by a skip). Returns true when
// that path would have copied the unfenced previous slot here (its every
// 4th copy) and this resolve does not (it waited for the fence or forced).
// Not counted for kCadence (the copy is made) or kNone.
inline bool NoteReadbackSteadyShadowCadence(uint32_t& shadow, ReadbackSteadyDelivery delivery) {
  if (delivery == ReadbackSteadyDelivery::kNone) {
    return false;
  }
  if (delivery == ReadbackSteadyDelivery::kFast) {
    shadow = 0;
    return false;
  }
  if (shadow + 1 < kReadbackSlotsSomeInterval) {
    ++shadow;
    return false;
  }
  shadow = 0;
  return delivery != ReadbackSteadyDelivery::kCadence;
}

// The GPU copy into slot `index` was recorded (or elided).
inline void NoteReadbackSlotWrite(ReadbackSlotState& state, uint32_t index, bool recorded) {
  state.slot_elided[index & 1] = !recorded;
}

// Applies the plan once the resolve went through its waits (the point at
// which the path updates the counter and flips the slots).
inline void CommitReadbackResolve(ReadbackSlotState& state, const ReadbackPlan& plan,
                                  ReadbackPlanMode mode) {
  if (mode == ReadbackPlanMode::kSome) {
    state.resolves_since_copy = plan.next_resolves_since_copy;
  }
  state.current_index = 1 - (state.current_index & 1);
}

// MCLA_READBACK v=1 counters (always on, command processor thread). A minute
// line resets them; an F10 mark line reports the minute so far.
struct ReadbackCounters {
  uint64_t frames = 0;
  // Read-back resolves that reached the slot decision.
  uint64_t resolves = 0;
  // Resolves that left the path after the decision without reaching the
  // guest copy step (buffer, descriptor or wait failures, unsupported
  // formats).
  uint64_t aborted = 0;
  uint64_t copies_now = 0;
  uint64_t copies_deferred = 0;
  uint64_t copies_skipped = 0;
  uint64_t misses = 0;
  uint64_t guard_misses = 0;
  uint64_t forced = 0;
  uint64_t full_waits = 0;
  uint64_t gpu_copies_recorded = 0;
  uint64_t gpu_copies_elided = 0;
  uint64_t bytes_gpu_copied = 0;
  uint64_t bytes_gpu_elided = 0;
  uint64_t bytes_cpu_copied = 0;
  uint64_t memcpy_ns = 0;
  uint64_t readback_wait_ns = 0;
  // GPU timestamps around the recorded read-back blocks (downscale or
  // shared-memory copy, slot copy and their barriers), summed when their
  // submission completes.
  uint64_t gpu_ticks = 0;
  uint64_t gpu_blocks = 0;
  uint64_t gpu_blocks_dropped = 0;

  void CountPlan(const ReadbackPlan& plan, uint32_t length) {
    ++resolves;
    misses += plan.miss ? 1 : 0;
    guard_misses += plan.guard_miss ? 1 : 0;
    full_waits += plan.wait_full ? 1 : 0;
    if (plan.record_gpu) {
      ++gpu_copies_recorded;
      bytes_gpu_copied += length;
    } else {
      ++gpu_copies_elided;
      bytes_gpu_elided += length;
    }
  }
};

inline std::string ReadbackReport(const ReadbackCounters& c, const char* kind, const char* reason,
                                  uint64_t frame, const char* mode_name, bool elide, bool timing,
                                  uint64_t timestamp_frequency) {
  double gpu_ms =
      timestamp_frequency ? double(c.gpu_ticks) * 1000.0 / double(timestamp_frequency) : 0.0;
  double frames = double(c.frames ? c.frames : 1);
  return fmt::format(
      "MCLA_READBACK v={} kind={} reason={} frame={} frames={} mode={} elide={} timing={} "
      "resolves={} aborted={} copies_now={} copies_deferred={} copies_skipped={} misses={} "
      "guard_misses={} forced={} full_waits={} gpu_copies_recorded={} gpu_copies_elided={} "
      "bytes_gpu_copied={} bytes_gpu_elided={} bytes_cpu_copied={} memcpy_ms={:.3f} "
      "readback_wait_ms={:.3f} gpu_readback_ms={:.3f} gpu_readback_ms_per_frame={:.3f} "
      "gpu_blocks={} gpu_blocks_dropped={}",
      kReadbackLineVersion, kind, reason, frame, c.frames, mode_name, elide ? 1 : 0, timing ? 1 : 0,
      c.resolves, c.aborted, c.copies_now, c.copies_deferred, c.copies_skipped, c.misses,
      c.guard_misses, c.forced, c.full_waits, c.gpu_copies_recorded, c.gpu_copies_elided,
      c.bytes_gpu_copied, c.bytes_gpu_elided, c.bytes_cpu_copied, double(c.memcpy_ns) / 1e6,
      double(c.readback_wait_ns) / 1e6, gpu_ms, gpu_ms / frames, c.gpu_blocks,
      c.gpu_blocks_dropped);
}

// l88 (KI-074) cadence counters, always on (command processor thread),
// appended to the MCLA_READBACK minute/mark line (FormatReadbackFencedFields
// in readback_pending.h). Family of a read-back key for the unfenced split:
// a depth source, a colour source copied as k_32_FLOAT (36, the luminance
// chain), as k_8 (2), or any other colour format.
enum class ReadbackFamily : uint8_t {
  kDepth,
  kF36,
  kK8,
  kOther,
};

inline ReadbackFamily ClassifyReadbackFamily(bool source_is_color, uint32_t dest_format) {
  if (!source_is_color) {
    return ReadbackFamily::kDepth;
  }
  if (dest_format == 36) {
    return ReadbackFamily::kF36;
  }
  return dest_format == 2 ? ReadbackFamily::kK8 : ReadbackFamily::kOther;
}

struct ReadbackFencedCounters {
  // Cadence copies due (ReadbackPlan::cadence), in both arms.
  uint64_t cad_copies = 0;
  // ... whose previous slot was written but its submission not complete at
  // the polled fence (the KI-074 discriminator), their bytes, and split by
  // family.
  uint64_t cad_unfenced = 0;
  uint64_t cad_unfenced_bytes = 0;
  uint64_t cad_unf_depth = 0;
  uint64_t cad_unf_f36 = 0;
  uint64_t cad_unf_k8 = 0;
  uint64_t cad_unf_other = 0;
  // ... whose previous slot holds no recorded copy of its last resolve.
  uint64_t cad_unwritten = 0;
  // Guest copies actually made from an unfenced previous slot (the off arm:
  // cad_unfenced minus copies that found no destination; 0 when fenced).
  uint64_t cad_unfenced_served = 0;
  // Fenced arm: cadence copies not made (cadence_deferred), and complete
  // cadence copies skipped because that copy was already in guest memory.
  uint64_t cad_deferred = 0;
  uint64_t cad_already = 0;
  // Deferred guest fence stores (queued or immediate) while a recorded
  // read-back copy of a non-exempt key in the same or an earlier submission
  // was not yet in guest memory.
  uint64_t fence_before_data = 0;
  // Frame ends with two or more frames not yet completed by the GPU.
  uint64_t lead2_frames = 0;

  void CountCadence(const ReadbackPlan& plan, uint32_t length, ReadbackFamily family) {
    if (!plan.cadence) {
      return;
    }
    ++cad_copies;
    cad_deferred += plan.cadence_deferred ? 1 : 0;
    if (plan.cadence_previous == ReadbackPreviousSlot::kUnwritten) {
      ++cad_unwritten;
    } else if (plan.cadence_previous == ReadbackPreviousSlot::kUnfenced) {
      ++cad_unfenced;
      cad_unfenced_bytes += length;
      switch (family) {
        case ReadbackFamily::kDepth:
          ++cad_unf_depth;
          break;
        case ReadbackFamily::kF36:
          ++cad_unf_f36;
          break;
        case ReadbackFamily::kK8:
          ++cad_unf_k8;
          break;
        case ReadbackFamily::kOther:
          ++cad_unf_other;
          break;
      }
    }
  }
};

}  // namespace rex::graphics
