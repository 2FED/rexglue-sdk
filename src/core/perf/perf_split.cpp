/**
 ******************************************************************************
 * ReXGlue : Runtime glue for static recompilation projects                   *
 ******************************************************************************
 * Copyright 2026 Tom Clay. All rights reserved.                              *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    MCLA-R, 2026 - M10-001 command-processor cost split
 */

#include <rex/perf/perf_split.h>

#include <atomic>
#include <chrono>
#include <mutex>
#include <string>

#include <rex/perf/frame_hitch.h>
#include <rex/perf/play_state.h>

#include <rex/thread.h>

#if REX_PERF_SPLIT_HAS_TSC && !defined(_WIN32)
#include <cpuid.h>
#endif

namespace rex::perf {
namespace {

std::atomic<uint32_t> g_active_mode{0};
std::atomic<uint32_t> g_render_tid{0};
std::atomic<uint32_t> g_render_handle{0};
std::atomic<uint64_t> g_render_wait_ticks{0};
std::atomic<uint64_t> g_render_poll_ticks{0};
std::atomic<uint64_t> g_other_wait_ticks{0};

std::atomic<bool> g_mark_pending{false};
std::mutex g_mark_mutex;
std::string g_mark_reason;

std::atomic<bool> g_flight_pending{false};
std::mutex g_flight_mutex;
std::string g_flight_reason;

std::mutex g_snapshot_mutex;
PerfSplitSnapshot g_snapshot;

CpScopeStack g_cp_scope;
thread_local bool t_cp_scope_thread = false;

// l99 MCLA_HITCH: the last hitch (rare; a mutex) and the logged sequence the
// host polls every guest frame (lock-free).
std::mutex g_hitch_mutex;
HitchLast g_hitch_last;
std::atomic<uint64_t> g_hitch_logged_seq{0};

// l99: the host's video-memory sample. The time is published last (release),
// so a reader that sees it also sees the values of that sample or a later one.
std::atomic<uint64_t> g_vram_budget_mb{0};
std::atomic<uint64_t> g_vram_usage_mb{0};
std::atomic<uint64_t> g_vram_nonlocal_mb{0};
std::atomic<uint64_t> g_vram_sample_ms{0};

// l116: the host's play state (window focus, the game's own pause).
std::atomic<bool> g_play_focused{true};
std::atomic<bool> g_play_paused{false};
std::atomic<bool> g_play_focus_reported{false};
std::atomic<bool> g_play_paused_reported{false};

uint64_t SteadyMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

bool CurrentIsRenderThread() {
  const uint32_t tid = g_render_tid.load(std::memory_order_relaxed);
  return tid && tid == rex::thread::current_thread_system_id();
}

}  // namespace

void SetPerfSplitActiveMode(uint32_t mode) {
  g_active_mode.store(mode, std::memory_order_relaxed);
}

uint32_t PerfSplitActiveMode() {
  return g_active_mode.load(std::memory_order_relaxed);
}

void NotePerfSplitRenderThread(uint32_t guest_handle) {
  const uint32_t tid = rex::thread::current_thread_system_id();
  if (g_render_tid.load(std::memory_order_relaxed) != tid) {
    g_render_tid.store(tid, std::memory_order_relaxed);
  }
  if (g_render_handle.load(std::memory_order_relaxed) != guest_handle) {
    g_render_handle.store(guest_handle, std::memory_order_relaxed);
  }
}

uint32_t PerfSplitRenderThreadId() {
  return g_render_tid.load(std::memory_order_relaxed);
}

uint32_t PerfSplitRenderGuestHandle() {
  return g_render_handle.load(std::memory_order_relaxed);
}

void AddRenderSerialWaitTicks(uint64_t ticks) {
  if (CurrentIsRenderThread()) {
    g_render_wait_ticks.fetch_add(ticks, std::memory_order_relaxed);
  } else {
    g_other_wait_ticks.fetch_add(ticks, std::memory_order_relaxed);
  }
}

void AddRenderSerialPollTicks(uint64_t ticks) {
  if (CurrentIsRenderThread()) {
    g_render_poll_ticks.fetch_add(ticks, std::memory_order_relaxed);
  } else {
    g_other_wait_ticks.fetch_add(ticks, std::memory_order_relaxed);
  }
}

uint64_t RenderSerialWaitTicksTotal() {
  return g_render_wait_ticks.load(std::memory_order_relaxed);
}

uint64_t RenderSerialPollTicksTotal() {
  return g_render_poll_ticks.load(std::memory_order_relaxed);
}

uint64_t OtherThreadSerialWaitTicksTotal() {
  return g_other_wait_ticks.load(std::memory_order_relaxed);
}

void RequestPerfSplitMark(std::string_view reason) {
  std::lock_guard<std::mutex> lock(g_mark_mutex);
  if (!g_mark_pending.load(std::memory_order_relaxed)) {
    g_mark_reason = SanitizePerfSplitReason(reason);
  }
  g_mark_pending.store(true, std::memory_order_release);
}

bool PerfSplitMarkPending() {
  return g_mark_pending.load(std::memory_order_acquire);
}

bool TakePerfSplitMark(std::string& reason) {
  if (!g_mark_pending.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_mark_mutex);
  if (!g_mark_pending.load(std::memory_order_relaxed)) {
    return false;
  }
  reason = g_mark_reason;
  g_mark_pending.store(false, std::memory_order_relaxed);
  return true;
}

void RequestDiagFlightDump(std::string_view reason) {
  std::lock_guard<std::mutex> lock(g_flight_mutex);
  if (!g_flight_pending.load(std::memory_order_relaxed)) {
    g_flight_reason = SanitizePerfSplitReason(reason);
  }
  g_flight_pending.store(true, std::memory_order_release);
}

bool TakeDiagFlightDump(std::string& reason) {
  if (!g_flight_pending.load(std::memory_order_acquire)) {
    return false;
  }
  std::lock_guard<std::mutex> lock(g_flight_mutex);
  if (!g_flight_pending.load(std::memory_order_relaxed)) {
    return false;
  }
  reason = g_flight_reason;
  g_flight_pending.store(false, std::memory_order_relaxed);
  return true;
}

void PublishPerfSplitSnapshot(const PerfSplitWindow& window) {
  std::lock_guard<std::mutex> lock(g_snapshot_mutex);
  g_snapshot.available = true;
  g_snapshot.last_window = window;
  AccumulatePerfSplitWindow(g_snapshot.totals, window);
}

PerfSplitSnapshot GetPerfSplitSnapshot() {
  std::lock_guard<std::mutex> lock(g_snapshot_mutex);
  return g_snapshot;
}

void MarkCpScopeThread() {
  t_cp_scope_thread = true;
}

uint64_t CpScopeNowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

void NoteCpScopeEnter(PerfRegion region) {
  if (t_cp_scope_thread) {
    g_cp_scope.Push(region, CpScopeNowNs());
  }
}

void NoteCpScopeExit() {
  if (t_cp_scope_thread) {
    g_cp_scope.Pop();
  }
}

CpScopeSnapshot GetCpScopeSnapshot() {
  return g_cp_scope.Read();
}

void PublishHitch(uint64_t seq, uint64_t logged_seq, uint64_t frame, uint64_t interval_us) {
  {
    std::lock_guard<std::mutex> lock(g_hitch_mutex);
    g_hitch_last.seq = seq;
    g_hitch_last.logged_seq = logged_seq;
    g_hitch_last.frame = frame;
    g_hitch_last.interval_us = interval_us;
  }
  g_hitch_logged_seq.store(logged_seq, std::memory_order_release);
}

HitchLast GetLastHitch() {
  std::lock_guard<std::mutex> lock(g_hitch_mutex);
  return g_hitch_last;
}

uint64_t HitchLoggedSequence() {
  return g_hitch_logged_seq.load(std::memory_order_acquire);
}

void SetHostVideoMemorySample(uint64_t budget_mb, uint64_t usage_mb, uint64_t nonlocal_mb) {
  g_vram_budget_mb.store(budget_mb, std::memory_order_relaxed);
  g_vram_usage_mb.store(usage_mb, std::memory_order_relaxed);
  g_vram_nonlocal_mb.store(nonlocal_mb, std::memory_order_relaxed);
  // 0 means "never published", so a sample at steady time 0 is stored as 1.
  g_vram_sample_ms.store(std::max<uint64_t>(SteadyMs(), 1), std::memory_order_release);
}

HostVideoMemorySample GetHostVideoMemorySample() {
  HostVideoMemorySample s;
  const uint64_t at = g_vram_sample_ms.load(std::memory_order_acquire);
  if (!at) {
    return s;
  }
  s.valid = true;
  s.budget_mb = g_vram_budget_mb.load(std::memory_order_relaxed);
  s.usage_mb = g_vram_usage_mb.load(std::memory_order_relaxed);
  s.nonlocal_mb = g_vram_nonlocal_mb.load(std::memory_order_relaxed);
  const uint64_t now = SteadyMs();
  s.age_ms = now > at ? now - at : 0;
  return s;
}

void SetHostWindowFocused(bool focused) {
  g_play_focused.store(focused, std::memory_order_relaxed);
  g_play_focus_reported.store(true, std::memory_order_relaxed);
}

void SetHostGamePaused(bool paused) {
  g_play_paused.store(paused, std::memory_order_relaxed);
  g_play_paused_reported.store(true, std::memory_order_relaxed);
}

HostPlayState GetHostPlayState() {
  HostPlayState s;
  s.focused = g_play_focused.load(std::memory_order_relaxed);
  s.paused = g_play_paused.load(std::memory_order_relaxed);
  s.focus_reported = g_play_focus_reported.load(std::memory_order_relaxed);
  s.paused_reported = g_play_paused_reported.load(std::memory_order_relaxed);
  return s;
}

bool HasInvariantTsc() {
#if REX_PERF_SPLIT_HAS_TSC
#if defined(_WIN32)
  int regs[4] = {};
  __cpuid(regs, int(0x80000000u));
  if (uint32_t(regs[0]) < 0x80000007u) {
    return false;
  }
  __cpuid(regs, int(0x80000007u));
  return (uint32_t(regs[3]) & (1u << 8)) != 0;
#else
  unsigned int eax = 0, ebx = 0, ecx = 0, edx = 0;
  if (!__get_cpuid(0x80000000u, &eax, &ebx, &ecx, &edx) || eax < 0x80000007u) {
    return false;
  }
  if (!__get_cpuid(0x80000007u, &eax, &ebx, &ecx, &edx)) {
    return false;
  }
  return (edx & (1u << 8)) != 0;
#endif
#else
  return false;
#endif
}

}  // namespace rex::perf

namespace rex::graphics {

void MarkPerfSplit(const char* tag) {
  rex::perf::RequestDiagFlightDump(tag ? std::string_view(tag) : std::string_view("mark"));
  if (!rex::perf::PerfSplitActive()) {
    return;
  }
  rex::perf::RequestPerfSplitMark(tag ? std::string_view(tag) : std::string_view("mark"));
}

}  // namespace rex::graphics

extern "C" uint32_t rex_hitch_abi_version(void) {
  return 1;
}

extern "C" uint64_t rex_hitch_logged_sequence(void) {
  return rex::perf::HitchLoggedSequence();
}

extern "C" int rex_hitch_last(uint64_t* seq, uint64_t* logged_seq, uint64_t* frame,
                              uint64_t* interval_us) {
  const rex::perf::HitchLast last = rex::perf::GetLastHitch();
  if (seq) {
    *seq = last.seq;
  }
  if (logged_seq) {
    *logged_seq = last.logged_seq;
  }
  if (frame) {
    *frame = last.frame;
  }
  if (interval_us) {
    *interval_us = last.interval_us;
  }
  return last.seq ? 1 : 0;
}

extern "C" void rex_vram_host_sample(uint64_t budget_mb, uint64_t usage_mb, uint64_t nonlocal_mb) {
  rex::perf::SetHostVideoMemorySample(budget_mb, usage_mb, nonlocal_mb);
}

extern "C" uint32_t rex_play_abi_version(void) {
  return 1;
}

extern "C" void rex_play_window_focus(int focused) {
  rex::perf::SetHostWindowFocused(focused != 0);
}

extern "C" void rex_play_game_paused(int paused) {
  rex::perf::SetHostGamePaused(paused != 0);
}
