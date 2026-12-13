/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2022 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#include <algorithm>
#include <atomic>
#include <cstdarg>
#include <cstring>
#include <chrono>
#include <sstream>
#include <utility>

#include <xxhash.h>

#include <rex/assert.h>
#include <rex/content_log.h>
#include <rex/cvar.h>
#include <rex/dbg.h>
#include <rex/perf/counter.h>
#include <rex/perf/frame_audit.h>
#include <rex/graphics/d3d12/command_processor.h>
#include <rex/graphics/d3d12/graphics_system.h>
#include <rex/graphics/d3d12/shader.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/xenos.h>
#include <rex/kernel/xboxkrnl/video.h>
#include <rex/logging.h>
#include <rex/math.h>
#include <rex/memory/utils.h>
#include <rex/system/watch_census.h>
#include <rex/system/xmemory.h>
#include <rex/thread.h>
#include <rex/ui/d3d12/d3d12_presenter.h>
#include <rex/ui/d3d12/d3d12_util.h>
#include <rex/ui/low_latency.h>

REXCVAR_DEFINE_BOOL(d3d12_bindless, true, "GPU/D3D12", "Use bindless resources where available")
    .lifecycle(rex::cvar::Lifecycle::kRequiresRestart);

REXCVAR_DEFINE_BOOL(d3d12_streaming_replay, true, "GPU/D3D12",
                    "Replay recorded commands into the Direct3D 12 command list on a worker "
                    "thread while they are being recorded")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_fence_write_deferred, true, "GPU/D3D12",
                    "M11-007e: store EVENT_WRITE_SHD fence values into guest memory only when "
                    "the host GPU has completed the submission holding the work before the "
                    "event (hardware order), instead of when the command processor parses the "
                    "packet. The guest's fence waits then wait for real GPU progress. Counters "
                    "fence_* on the MCLA readback minute line, kind=fence_defer INFO lines. "
                    "On by default since l78; A/B evidence M11-007e. false: the parse-time "
                    "store (byte-identical with the pre-l78 default)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_fence_defer_min_gap_us, 0, "GPU/D3D12",
                     "l78: with d3d12_fence_write_deferred on, an early submit for a deferred "
                     "fence write (idle, WAIT_REG_MEM or draw boundary) is skipped when the "
                     "open submission began less than this many microseconds ago; the next "
                     "poll point retries. Coalesces small submissions (CPU cost under vkd3d). "
                     "0: never skipped. Counter fence_early_coalesced")
    .range(0, 100000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_memexport, false, "GPU/D3D12",
                    "Read data written by memory export in shaders on the CPU")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_resolve, false, "GPU/D3D12",
                    "Read render-to-texture results on the CPU")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_async_pipeline_wait, false, "GPU/D3D12",
                    "With async_shader_compilation, wait (bounded) for a pipeline that is "
                    "still being created instead of skipping its draw. Meant to be turned "
                    "on by a title only around CPU-read captures such as photo modes")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_async_pipeline_wait_always, false, "GPU/D3D12",
                    "With async_shader_compilation, wait for every pipeline that is still "
                    "being created instead of skipping its draw, bounded to 2 s per wait and "
                    "15 s of waiting per minute (draws are skipped again once a minute's "
                    "budget is spent). d3d12_async_pipeline_wait takes precedence while on")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_livery_diag, false, "GPU/D3D12",
                    "Log draws skipped while their pipeline is still being created and "
                    "every read-back resolve (MCLA_LIVERY_DIAG lines, rate-limited, no guest "
                    "memory contents). Diagnostic for render-to-texture content that is read "
                    "back by the CPU")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_perf_split, 0, "GPU/D3D12",
                     "M10-001 command-processor cost split: 0 off, 1 phase timing on one "
                     "draw in 16, 2 on every draw. Logs one MCLA_PERF_SPLIT v=1 line per "
                     "minute and per F10 mark")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_livery_diag2, false, "GPU/D3D12",
                    "Log read-back resolves of sporadic keys, resolves overlapping another "
                    "read-back range, texture loads of recent read-back ranges and of "
                    "livery-atlas-shaped textures with their first invalidation, and pipeline "
                    "waits of 1 ms or more (MCLA_LIVERY_DIAG2 lines, rate-limited per kind, no "
                    "guest memory contents). KI-047 diagnostic v2")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_fetch_identity_cache, true, "GPU/D3D12",
                    "M11-016: skip invalidation for fetch-constant writes that do not change "
                    "the stored value, memoize texture bindings by the raw fetch constant "
                    "(valid until the texture cache changes), check scaled-resolve pages "
                    "without the global lock and memoize sampler parameters. False restores "
                    "the previous behaviour. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(cp_bulk_register_writes, false, "GPU/D3D12",
                    "M11 l82: write PM4 register ranges outside the shader-constant blocks "
                    "(SET_CONSTANT registers, type-0 ranges) as runs: side-effect-free "
                    "registers are copied in one step, registers with a side effect still go "
                    "through the per-register path in order. Counters regs_bulk/regs_single/"
                    "bulk_runs in MCLA_PERF_SPLIT. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(cp_reg_write_skip_unchanged, false, "GPU/D3D12",
                    "M11 l100: a PM4 register write (type-0, type-1, register ranges) that "
                    "leaves the stored value of a context register or a float / bool / loop "
                    "constant unchanged skips the per-register path, and the constant blocks "
                    "mark a constant buffer out of date only for dwords that change. Never "
                    "skipped: registers with a write side effect, fetch constants (see "
                    "d3d12_fetch_identity_cache), extended registers. Counters in "
                    "MCLA_CP_L100. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(cp_reg_write_skip_verify, false, "GPU/D3D12",
                    "M11 l100: verify of cp_reg_write_skip_unchanged without changing "
                    "behaviour (wins over it): the normal path always runs; writes the skip "
                    "would have skipped are counted, must not change any other state, and every "
                    "constant upload the skip would have avoided must have the bytes of the "
                    "previous upload (cb_mismatch in MCLA_CP_L100). Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(cp_draw_const_only_verify, false, "GPU/D3D12",
                    "M11 l100: measurement for a constants-only draw fast path (no fast path in "
                    "this build): counts the draws that would qualify under strict invariants "
                    "and, for them, compares pipeline, root signature, render targets, shader "
                    "translations, primitive processing and texture descriptor writes with the "
                    "previous draw (MCLA_CP_L100 rej= / mm=). Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

static_assert(rex::graphics::kRegSkipAluFirst == rex::graphics::XE_GPU_REG_SHADER_CONSTANT_000_X);
static_assert(rex::graphics::kRegSkipAluLast == rex::graphics::XE_GPU_REG_SHADER_CONSTANT_511_W);
static_assert(rex::graphics::kRegSkipFetchFirst ==
              rex::graphics::XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0);
static_assert(rex::graphics::kRegSkipFetchLast ==
              rex::graphics::XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5);
static_assert(rex::graphics::kRegSkipBoolLoopFirst ==
              rex::graphics::XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031);
static_assert(rex::graphics::kRegSkipBoolLoopLast ==
              rex::graphics::XE_GPU_REG_SHADER_CONSTANT_LOOP_31);

REXCVAR_DEFINE_INT32(cp_fence_poll_interval, 0, "GPU/D3D12",
                     "M11 l96: rate limit of the deferred fence-write service at PM4 packet "
                     "boundaries and draws while deferred fence writes are pending. 0 polls at "
                     "every one (the previous behaviour); N polls when N such points have "
                     "passed or 20 us have elapsed. WAIT_REG_MEM, the idle loop and the guest "
                     "swap always poll; a fence is only ever stored later, never earlier. "
                     "Counters fence_polls* in MCLA_PERF_SPLIT. Applied at the next frame")
    .range(0, 4096)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(cp_draw_packet_tsc, false, "GPU/D3D12",
                    "M11 l96: time the draw-packet diagnostic (command_draw_packet_us, "
                    "draw_packet_ms) with the TSC instead of two steady_clock reads per draw "
                    "packet. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(shader_im_load_memo, false, "GPU/D3D12",
                    "M11 l96: memoise pointer-based IM_LOAD packets by shader type, guest "
                    "address, length and 8 guard dwords of the ucode, skipping the hash of the "
                    "whole ucode on a hit. Guest memory writes are not tracked (see "
                    "shader_im_load_memo_verify). Counters im_memo_* in MCLA_PERF_SPLIT. "
                    "Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(shader_im_load_memo_verify, false, "GPU/D3D12",
                    "M11 l96 diagnostic: with shader_im_load_memo, still hash the ucode on every "
                    "memo hit, use the hashed result and count differences (im_memo_mismatch "
                    "in MCLA_PERF_SPLIT)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_fetch_identity_verify, false, "GPU/D3D12",
                    "M11-016 diagnostic: with d3d12_fetch_identity_cache, also run the full "
                    "texture binding decode and lookup on every memo hit, use it on any "
                    "difference and count it (tex_memo_mismatch in MCLA_PERF_SPLIT)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_fetch_identity_v2, false, "GPU/D3D12",
                    "M11 l101: with d3d12_fetch_identity_cache, use a 4096-entry 2-way "
                    "set-associative texture binding memo instead of the 512-entry direct-mapped "
                    "one, and do not invalidate it when a texture is created (destruction and "
                    "scaled-resolve changes still do; d3d12_fetch_identity_verify checks every "
                    "hit). Counters in MCLA_TEXMEMO. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_rt_update_memo, false, "GPU/D3D12",
                    "M11 l101: skip the render-target cache update of a draw when every input it "
                    "reads equals the previous draw's, nothing changed the render-target cache "
                    "since (ownership, resolves, render-target creation, a new submission or "
                    "frame) and the previous update had no ownership transfer (host render "
                    "targets only; never for draws whose extent may come from the vertex shader "
                    "on the CPU). Counters in MCLA_CP_L101. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_rt_update_memo_verify, false, "GPU/D3D12",
                    "M11 l101: verify of d3d12_rt_update_memo without changing behaviour (wins "
                    "over it): the update always runs; for every draw the memo would have "
                    "skipped, the bound render targets, formats, depth, transfers and "
                    "command-list writes must be unchanged by it (rt_mm in MCLA_CP_L101). "
                    "Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_rt_update_memo2, false, "GPU/D3D12",
                    "M11 l118: second level of d3d12_rt_update_memo (implies it): compare only the "
                    "bits of each input the render-target update reads (rt_memo2.h: e.g. the "
                    "culling bits of PA_SU_SC_MODE_CNTL, the colour info of an unused render "
                    "target, the vertex shader of a clipped draw are ignored). "
                    "d3d12_rt_update_memo_verify checks every hit. Per-input census in "
                    "MCLA_CP_L118. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_vb_skip_validate, true, "GPU/D3D12",
                    "M11 l118 (correctness fix): skip the shared-memory request of a vertex fetch "
                    "slot (in sync, or the same address and size as its last request) only while "
                    "every page of the range is still valid, so a buffer the CPU rewrote in place "
                    "is uploaded again (upstream requests every slot). false = the old skips "
                    "(A/B only); MCLA_VB counts the skips with an invalid page either way. "
                    "Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_cb_reuse, false, "GPU/D3D12",
                    "M11 l117 L1: reuse constant buffers of the current frame instead of uploading "
                    "again: the fetch constant buffer is kept while no vertex fetch constant the "
                    "draw's shaders read changed since its upload; a system, float or bool / loop "
                    "buffer whose packed bytes (64-bit hash and size) equal one of the last 4 "
                    "uploads of its kind in this frame reuses that upload. Counters in "
                    "MCLA_CP_L117. Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_cb_reuse_verify, false, "GPU/D3D12",
                    "M11 l117: verify of d3d12_cb_reuse without changing behaviour (wins over "
                    "it): every buffer is uploaded as without the lever; at every would-reuse the "
                    "bytes the draw reads are compared with the buffer the lever would have kept "
                    "(cb_mm in MCLA_CP_L117). Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_ib_view_cache, false, "GPU/D3D12",
                    "M11 l117 L2: do not set the index buffer view again when it equals the one "
                    "last set on the current command list. Counters in MCLA_CP_L117. Applied at "
                    "the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_ib_view_cache_verify, false, "GPU/D3D12",
                    "M11 l117: verify of d3d12_ib_view_cache without changing behaviour (wins "
                    "over it): the view is always set; at every would-skip the cache must equal "
                    "the command list's own last index buffer view (ib_mm in MCLA_CP_L117). "
                    "Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_tex_outdated_narrow, false, "GPU/D3D12",
                    "M11 l117 L3: when a texture became outdated, reset only the texture bindings "
                    "whose textures are outdated (or miss a texture) instead of all of them; the "
                    "others keep their textures and descriptors. Counters in MCLA_CP_L117. "
                    "Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_tex_outdated_narrow_verify, false, "GPU/D3D12",
                    "M11 l117: verify of d3d12_tex_outdated_narrow without changing behaviour "
                    "(wins over it): all bindings are reset as without the lever; every binding "
                    "the lever would have kept is compared, at its next use, with what the full "
                    "path rebuilt (tex_mm in MCLA_CP_L117). Applied at the next frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_sync_composite, false, "GPU/D3D12",
                    "KI-047 fix candidate: with readback_resolve fast or some, copy a read-back "
                    "resolve synchronously and fenced (as full does) when its destination "
                    "overlaps another live read-back key of a different length, its key was "
                    "last resolved 8 or more frames ago, or it is a colour resolve from EDRAM "
                    "base 0 of a square power-of-two size from 64 to 1024 (the livery "
                    "composite); d3d12_readback_sync_scope limits the rules. Logs one "
                    "MCLA_READBACK_SYNC v=1 line per minute")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_readback_sync_scope, 0, "GPU/D3D12",
                     "Scope of d3d12_readback_sync_composite: 0 the livery-composite family "
                     "only (colour resolves to k_8_8_8_8; the shared-range and shape rules "
                     "only from EDRAM base 0), 1 every read-back resolve")
    .range(0, 1)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_sync_targeted, false, "GPU/D3D12",
                    "M10 KI-047 cost: a resolve forced by d3d12_readback_sync_composite ends "
                    "the submission holding its GPU copy and waits for exactly that "
                    "submission's fence (falls back to the full wait when no submission is "
                    "open or ending it fails); with d3d12_readback_sync_kick_draws > 0 the "
                    "open submission is also executed early before a draw when the GPU is "
                    "idle, so a forced wait only executes a short backlog. Adds targeted_* "
                    "and kick* fields to the MCLA_READBACK_SYNC lines")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_readback_sync_kick_draws, 512, "GPU/D3D12",
                     "With d3d12_readback_sync_targeted and d3d12_readback_sync_composite on: "
                     "draws in the open submission before it is executed early (only when "
                     "every earlier submission has completed, no pipeline is being created "
                     "and no host occlusion query is active); 0 disables the early submission")
    .range(0, 1000000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_sync_steady_exempt, true, "GPU/D3D12",
                    "M11-007a: with d3d12_readback_sync_composite on, the composite-shape rule "
                    "does not force a resolve whose key was resolved in each of the last 30 "
                    "frames and that matches neither the shared-range nor the sporadic rule "
                    "(a steady per-frame resolve keeps the delayed behaviour of its mode). "
                    "Adds steady* fields and kind=steady_key lines to MCLA_READBACK_SYNC. "
                    "M11-007b: a key that ever matched the shared-range or sporadic rule, or "
                    "that has a mip-chain neighbour among the live read-back keys, is never "
                    "exempt, and no key is exempt while more than one would be. "
                    "On by default since l78; A/B evidence M11-007e. false: rule c forces "
                    "every matching key (byte-identical with the pre-l78 default)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_sync_steady_fast, true, "GPU/D3D12",
                    "M11-007b: with d3d12_readback_sync_steady_exempt on and readback_resolve "
                    "some, an exempt resolve copies the previous read-back slot of its key into "
                    "guest memory on every resolve when that slot is already complete (no wait), "
                    "instead of every 4th resolve")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_readback_sync_steady_fast_wait_ms, 20, "GPU/D3D12",
                     "M11-007c: with d3d12_readback_sync_steady_fast on, an exempt resolve whose "
                     "previous read-back slot is not complete waits at most this long for that "
                     "slot's submission fence (fence only, no submission is ended) and copies "
                     "it (1 frame old); on a timeout, or when the slot cannot be waited for, the "
                     "resolve is forced (own slot, as without the exemption). The unfenced "
                     "every-4th copy is never made for an exempt key. 0: the M11-007b "
                     "behaviour (some cadence, every 4th copy without a wait)")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_elide_unread, false, "GPU/D3D12",
                    "M10-002 step 1: with readback_resolve some, do not record the GPU copy "
                    "(downscale or shared-memory copy, slot copy and their barriers) of a "
                    "read-back resolve whose slot can never be read: not copied to guest memory "
                    "by this resolve (no miss, not forced) and not by the next resolve of the "
                    "same key (its every-4th copy is not due). The bytes copied to guest memory "
                    "are unchanged")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_fenced_delivery, false, "GPU/D3D12",
                    "M11 l88 (KI-074): with readback_resolve some, an every-4th guest copy from "
                    "the previous read-back slot is not made while that slot's submission has "
                    "not completed; instead every recorded read-back copy of a non-exempt key is "
                    "copied to guest memory by the command processor once its submission has "
                    "completed, before any deferred fence write of that or a later submission is "
                    "stored. Never waits or submits")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_limit, 0, "GPU/D3D12",
                     "M11 l90 (KI-074): when opening a guest frame, at most this many earlier "
                     "frames may still be on the GPU: frame F also waits (fence only, at most "
                     "100 ms, then it opens anyway) for the closing submission of frame F-1-N. "
                     "1: frame F waits for frame F-2. 0 or 2: off (frames wait only for frame "
                     "F-3, the queue depth)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict, 0, "GPU/D3D12",
                     "M11 l91 (KI-074): 1 (strict): when opening guest frame F, wait (fence "
                     "only, at most 100 ms, then it opens anyway) for the closing submission of "
                     "frame F-1, so at most one frame is on the GPU when a frame ends and no "
                     "guest fence is stored 2+ frames late. 2 (adaptive): the same wait only "
                     "while armed by an imminent lead of 2 (the last frame-end gauge read 2, or "
                     "a queued guest fence is already 2 frames old). 0: off. Independent of "
                     "d3d12_frame_lead_limit (strict implies limit 1)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency, 0, "GPU/D3D12",
                     "M11 l97 (KI-074 / KI-076): low latency replaces strict. 0: the strict "
                     "frame lead bound is decided by d3d12_frame_lead_strict only. 1: on every "
                     "frame open at which the low-latency sleep is active (Reflex initialized, "
                     "not markers only, not Wine, sleep not turned off, the last sleep call "
                     "succeeded and was for the current or the previous guest swap) the "
                     "frame's strict mode is 0 (off); 2: it is 2 (adaptive). Whenever the "
                     "sleep is not active, d3d12_frame_lead_strict applies on that same frame. "
                     "A lead-2 guard latches d3d12_frame_lead_strict back for the session "
                     "(d3d12_frame_lead_strict_low_latency_guard_*)")
    .range(0, 2)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_frame_lead_strict_low_latency_antilag2, false, "GPU/D3D12",
                    "M11 l97: d3d12_frame_lead_strict_low_latency also counts an active AMD "
                    "Anti-Lag 2 sleep (default false: untested; Reflex only)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_frames,
                     rex::graphics::kFrameLeadLowLatencyGuardFramesDefault, "GPU/D3D12",
                     "M11 l97: lead-2 guard window: the last N frames opened with the strict "
                     "bound replaced (0: no guard)")
    .range(0, int32_t(rex::graphics::kFrameLeadLowLatencyGuardFramesMax))
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_lead2,
                     rex::graphics::kFrameLeadLowLatencyGuardLead2Default, "GPU/D3D12",
                     "M11 l97: lead-2 guard: more than this many frames with a frame-end lead "
                     "of 2+ inside the window latch d3d12_frame_lead_strict back for the "
                     "session (one MCLA_LEAD_LL kind=guard_trip line)")
    .range(0, int32_t(rex::graphics::kFrameLeadLowLatencyGuardFramesMax))
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_action, 4, "GPU/D3D12",
                     "M11 l99/l116: what a lead-2 guard trip does. 0: latch "
                     "d3d12_frame_lead_strict for the session (l97-l115 default). 1: frames "
                     "opened with the sleep active run adaptive for the session. 2: latch "
                     "d3d12_frame_lead_strict until "
                     "d3d12_frame_lead_strict_low_latency_guard_rearm_frames clean frames (sleep "
                     "active, frame-end lead below 2), then relax again (kind=guard_rearm). 3: "
                     "observe only: count would-be trips (lead_ll_guard_would_trip, one "
                     "kind=guard_would_trip line), never change the mode. 4 (l116 default): "
                     "d3d12_frame_lead_strict for a cool-down of "
                     "d3d12_frame_lead_strict_low_latency_guard_cooldown_s seconds of counted "
                     "play, then relax again; quick re-trips double the cool-down up to "
                     "_guard_backoff_max times, then latch for the session")
    .range(0, 4)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_cooldown_s,
                     rex::graphics::kFrameLeadGuardCooldownSDefault, "GPU/D3D12",
                     "M11 l116: guard action 4: seconds of counted play (frames not skipped by "
                     "_guard_skip) in the configured strict mode after a trip before the bound "
                     "is replaced again; doubled per quick re-trip")
    .range(1, rex::graphics::kFrameLeadGuardCooldownSMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_backoff_max,
                     rex::graphics::kFrameLeadGuardBackoffMaxDefault, "GPU/D3D12",
                     "M11 l116: guard action 4: the most cool-down doublings; a quick re-trip "
                     "beyond them latches d3d12_frame_lead_strict for the session (0: the "
                     "first quick re-trip latches)")
    .range(0, rex::graphics::kFrameLeadGuardBackoffMaxMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_retrip_s,
                     rex::graphics::kFrameLeadGuardRetripSDefault, "GPU/D3D12",
                     "M11 l116: guard action 4: a trip within this many seconds of counted play "
                     "after a re-arm is a quick re-trip (backoff + 1); later trips start at the "
                     "base cool-down again (0: never a quick re-trip)")
    .range(0, rex::graphics::kFrameLeadGuardRetripSMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_frame_lead_strict_low_latency_guard_skip, true, "GPU/D3D12",
                    "M11 l116 (KI-087): frame ends while the window is unfocused or the game "
                    "paused (host signals; plus 120 settle frames after either), and frames "
                    "whose interval or GPU time is above 3x the play median, do not enter the "
                    "lead-2 guard window and do not advance a cool-down (lead_ll_skipped=, "
                    "kind=guard_skip lines). false: every frame counts (l115)")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(mcla_black_frame_probe, true, "GPU/D3D12",
                    "M11 l116 (KI-086): at every swap whose source the read-back path copied "
                    "into guest memory in that frame, sample 144 texels of it (no GPU "
                    "read-back) and log MCLA_BLACK v=1 for an isolated black frame")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace {
// l116: the cool-down parameters of guard action 4.
rex::graphics::FrameLeadGuardCooldown GuardCooldownFromCvars() {
  rex::graphics::FrameLeadGuardCooldown c;
  c.cooldown_s = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_cooldown_s);
  c.backoff_max = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_backoff_max);
  c.retrip_s = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_retrip_s);
  return c;
}
}  // namespace

REXCVAR_DEFINE_INT32(d3d12_frame_lead_strict_low_latency_guard_rearm_frames,
                     rex::graphics::kFrameLeadLowLatencyGuardRearmFramesDefault, "GPU/D3D12",
                     "M11 l99: with guard action 2, the clean frames after a trip before the "
                     "strict bound is replaced again (0: never)")
    .range(0, rex::graphics::kFrameLeadLowLatencyGuardRearmFramesMax)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_read_watch, false, "GPU/D3D12",
                    "M11 l92 (KI-074 probe): after every guest-memory delivery of a read-back "
                    "key, its pages in the guest virtual views become no access until the first "
                    "access; that access is logged once (MCLA_RB_READ: key, address, host and "
                    "nearest guest function, guest lr, thread, ages) and the pages get their "
                    "protection back. Diagnostic only: one page fault per key per delivery")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_readback_age_inject, 0, "GPU/D3D12",
                     "M11 l92 (KI-074 probe): with readback_resolve some, an every-4th guest copy "
                     "of a non-exempt read-back key that falls due is held for this many frames "
                     "(the guest bytes become that many frames older; nothing waits). 0: off")
    .range(0, 8)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_occlusion_query_bounded_ms, 0, "GPU/D3D12",
                     "M11 l92: 0 (default): a guest occlusion query end waits for the GPU without "
                     "a bound (as before). N > 0: that wait lasts at most N ms; on a timeout the "
                     "query returns the previous result of the same address (or the fallback "
                     "result), counted")
    .range(0, 1000)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_deferred_release, false, "GPU/D3D12",
                    "M11 l90 (KI-074): read-back slot buffers released by slot growth or "
                    "eviction are released once the current submission has completed "
                    "(deferred deletion) instead of immediately, while the GPU may still be "
                    "copying into them")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_readback_gpu_timing, true, "GPU/D3D12",
                    "M10-002 step 0: GPU timestamps around every recorded read-back block, "
                    "summed into gpu_readback_ms of the MCLA_READBACK v=1 lines")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_BOOL(d3d12_gpu_category_timing, false, "GPU/D3D12",
                    "M11 l105: GPU timestamp queries at every change of the command category "
                    "inside the command processor's lists (draws by MSAA, resolve dump / copy / "
                    "clear, render-target transfers, texture loads, shared-memory uploads, "
                    "read-back copies, guest output), summed per MCLA_PERF_SPLIT window into "
                    "MCLA_GPU_CAT v=1 lines. Measurement only: the queries can perturb the "
                    "driver. The counters of the line are always on")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

REXCVAR_DEFINE_INT32(d3d12_gpu_category_timing_every, 1, "GPU/D3D12",
                     "M11 l105: measure at least every Nth frame with d3d12_gpu_category_timing "
                     "(the interval doubles by itself, up to 64, when a frame needs more "
                     "timestamps than the per-frame budget)")
    .range(1, 64)
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

// M11 l105: the D3D12_RESOURCE_STATES bits of the barrier classification.
static_assert(rex::graphics::kGpuStateRenderTarget == uint32_t(D3D12_RESOURCE_STATE_RENDER_TARGET));
static_assert(rex::graphics::kGpuStateDepthWrite == uint32_t(D3D12_RESOURCE_STATE_DEPTH_WRITE));
static_assert(rex::graphics::kGpuStateDepthRead == uint32_t(D3D12_RESOURCE_STATE_DEPTH_READ));
static_assert(rex::graphics::kGpuStateNonPixelShaderResource ==
              uint32_t(D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE));
static_assert(rex::graphics::kGpuStatePixelShaderResource ==
              uint32_t(D3D12_RESOURCE_STATE_PIXEL_SHADER_RESOURCE));
static_assert(rex::graphics::kGpuStateCopyDest == uint32_t(D3D12_RESOURCE_STATE_COPY_DEST));

REXCVAR_DEFINE_INT32(d3d12_cp_freeze_watchdog_ms, 1000, "GPU/D3D12",
                     "KI-069: log one MCLA_CP_FREEZE line per episode when the command "
                     "processor completes no frame for longer than this many ms (0 = off)")
    .range(0, 60000);

REXCVAR_DEFINE_BOOL(d3d12_cp_freeze_stack, true, "GPU/D3D12",
                    "KI-069: with the freeze watchdog, also log a one-off host stack scan of "
                    "the command processor thread per episode (suspends it for one copy)");

REXCVAR_DEFINE_BOOL(d3d12_submit_on_primary_buffer_end, true, "GPU/D3D12",
                    "Submit command list when PM4 primary buffer ends")
    .lifecycle(rex::cvar::Lifecycle::kHotReload);

namespace rex::graphics::d3d12 {

// Generated with `xb buildshaders`.
namespace shaders {
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_pwl_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_pwl_fxaa_luma_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_table_cs.h"
#include "../shaders/bytecode/d3d12_5_1/apply_gamma_table_fxaa_luma_cs.h"
#include "../shaders/bytecode/d3d12_5_1/fxaa_cs.h"
#include "../shaders/bytecode/d3d12_5_1/fxaa_extreme_cs.h"
#include "../shaders/bytecode/d3d12_5_1/resolve_downscale_cs.h"
}  // namespace shaders

D3D12CommandProcessor::D3D12CommandProcessor(D3D12GraphicsSystem* graphics_system,
                                             system::KernelState* kernel_state)
    : CommandProcessor(graphics_system, kernel_state), deferred_command_list_(*this) {
  legacy_readback_memexport_cvar_name_ = "d3d12_readback_memexport";
}
D3D12CommandProcessor::~D3D12CommandProcessor() = default;

void D3D12CommandProcessor::UpdateDebugMarkersEnabled() {
  debug_markers_enabled_ = IsGpuDebugMarkersEnabled();
}

void D3D12CommandProcessor::PushDebugMarker(const char* format, ...) {
  if (!debug_markers_enabled_) {
    return;
  }
  char label[256];
  va_list args;
  va_start(args, format);
  vsnprintf(label, sizeof(label), format, args);
  va_end(args);
  deferred_command_list_.BeginDebugMarker(label);
}

void D3D12CommandProcessor::PopDebugMarker() {
  if (!debug_markers_enabled_) {
    return;
  }
  deferred_command_list_.EndDebugMarker();
}

void D3D12CommandProcessor::InsertDebugMarker(const char* format, ...) {
  if (!debug_markers_enabled_) {
    return;
  }
  char label[256];
  va_list args;
  va_start(args, format);
  vsnprintf(label, sizeof(label), format, args);
  va_end(args);
  deferred_command_list_.InsertDebugMarker(label);
}

void D3D12CommandProcessor::ClearCaches() {
  CommandProcessor::ClearCaches();
  InvalidateAllVertexBufferResidency();
  cache_clear_requested_ = true;
}

void D3D12CommandProcessor::InvalidateGpuMemory() {
  if (shared_memory_) {
    shared_memory_->InvalidateAllPages();
  }
}

void D3D12CommandProcessor::InvalidateAllVertexBufferResidency() {
  vertex_buffers_in_sync_[0] = 0;
  vertex_buffers_in_sync_[1] = 0;
  for (VertexBufferState& state : vertex_buffer_states_) {
    state.address = UINT32_MAX;
    state.size = UINT32_MAX;
  }
}

void D3D12CommandProcessor::InvalidateVertexBufferResidency(uint32_t vfetch_index) {
  if (vfetch_index >= vertex_buffer_states_.size()) {
    return;
  }
  vertex_buffers_in_sync_[vfetch_index >> 6] &= ~(uint64_t(1) << (vfetch_index & 63));
}

void D3D12CommandProcessor::InvalidateVertexBufferResidencyRange(uint32_t first_vfetch,
                                                                 uint32_t last_vfetch) {
  if (first_vfetch > last_vfetch) {
    std::swap(first_vfetch, last_vfetch);
  }
  if (first_vfetch >= vertex_buffer_states_.size()) {
    return;
  }
  last_vfetch = std::min(last_vfetch, uint32_t(vertex_buffer_states_.size() - 1));
  for (uint32_t vfetch_index = first_vfetch; vfetch_index <= last_vfetch; ++vfetch_index) {
    InvalidateVertexBufferResidency(vfetch_index);
  }
}

void D3D12CommandProcessor::InitializeShaderStorage(const std::filesystem::path& cache_root,
                                                    uint32_t title_id, bool blocking) {
  CommandProcessor::InitializeShaderStorage(cache_root, title_id, blocking);
  pipeline_cache_->InitializeShaderStorage(cache_root, title_id, blocking);
}

void D3D12CommandProcessor::RequestFrameTrace(const std::filesystem::path& root_path) {
  // Capture with PIX if attached.
  if (GetD3D12Provider().GetGraphicsAnalysis() != nullptr) {
    pix_capture_requested_.store(true, std::memory_order_relaxed);
    return;
  }
  // MCLA-R l122: the trace format holds a 2048-tile (10 MiB) EDRAM snapshot.
  // The cvar (not the cache) is checked: trace_gpu_stream may begin tracing
  // before SetupContext creates the render target cache; refused also when
  // the ROV path fell back to the standard EDRAM (conservative).
  if (REXCVAR_GET(gpu_edram_extended)) {
    REXGPU_WARN("MCLA_EDRAM trace refused: frame tracing is disabled with gpu_edram_extended");
    return;
  }
  CommandProcessor::RequestFrameTrace(root_path);
}

void D3D12CommandProcessor::BeginTracing(const std::filesystem::path& root_path) {
  // MCLA-R l122: as RequestFrameTrace.
  if (REXCVAR_GET(gpu_edram_extended)) {
    REXGPU_WARN("MCLA_EDRAM trace refused: stream tracing is disabled with gpu_edram_extended");
    return;
  }
  CommandProcessor::BeginTracing(root_path);
}

void D3D12CommandProcessor::TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) {
  shared_memory_->MemoryInvalidationCallback(base_ptr, length, true);
  primitive_processor_->MemoryInvalidationCallback(base_ptr, length, true);
}

void D3D12CommandProcessor::RestoreEdramSnapshot(const void* snapshot) {
  // Starting a new frame because descriptors may be needed.
  if (!BeginSubmission(true)) {
    return;
  }
  render_target_cache_->RestoreEdramSnapshot(snapshot);
}

bool D3D12CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader,
                                                               uint32_t packet, uint32_t count) {
  if (!REXCVAR_GET(occlusion_query_enable) || !occlusion_query_resources_available_) {
    return CommandProcessor::ExecutePacketType3_EVENT_WRITE_ZPD(reader, packet, count);
  }

  const uint32_t kQueryFinished = rex::byte_swap(0xFFFFFEED);
  assert_true(count == 1);
  uint32_t initiator = reader->ReadAndSwap<uint32_t>();
  WriteRegister(XE_GPU_REG_VGT_EVENT_INITIATOR, initiator & 0x3F);

  uint32_t sample_count_addr = register_file_->values[XE_GPU_REG_RB_SAMPLE_COUNT_ADDR];
  auto* sample_counts =
      memory_->TranslatePhysical<xenos::xe_gpu_depth_sample_counts*>(sample_count_addr);
  if (!sample_counts) {
    DisableHostOcclusionQueries();
    return true;
  }

  auto write_fallback_result = [this, sample_counts, kQueryFinished]() -> bool {
    auto fake_sample_count = REXCVAR_GET(query_occlusion_fake_sample_count);
    if (fake_sample_count < 0) {
      return true;
    }
    ++occlusion_query_stats_.fake_results;
    bool is_end_via_z_pass =
        sample_counts->ZPass_A == kQueryFinished && sample_counts->ZPass_B == kQueryFinished;
    bool is_end_via_z_fail =
        sample_counts->ZFail_A == kQueryFinished && sample_counts->ZFail_B == kQueryFinished;
    std::memset(sample_counts, 0, sizeof(xenos::xe_gpu_depth_sample_counts));
    if (is_end_via_z_pass || is_end_via_z_fail) {
      sample_counts->ZPass_A = fake_sample_count;
      sample_counts->Total_A = fake_sample_count;
    }
    return true;
  };

  bool is_end_via_z_pass =
      sample_counts->ZPass_A == kQueryFinished && sample_counts->ZPass_B == kQueryFinished;
  bool is_end_via_z_fail =
      sample_counts->ZFail_A == kQueryFinished && sample_counts->ZFail_B == kQueryFinished;
  bool is_end = is_end_via_z_pass || is_end_via_z_fail;

  if (!is_end) {
    if (active_occlusion_query_.valid &&
        active_occlusion_query_.sample_count_address != sample_count_addr) {
      DisableHostOcclusionQueries();
      return write_fallback_result();
    }
    if (!BeginGuestOcclusionQuery(sample_count_addr)) {
      return write_fallback_result();
    }
    return true;
  }

  if (!active_occlusion_query_.valid ||
      active_occlusion_query_.sample_count_address != sample_count_addr) {
    DisableHostOcclusionQueries();
    return write_fallback_result();
  }

  if (!EndGuestOcclusionQuery(sample_count_addr, sample_counts)) {
    return write_fallback_result();
  }

  return true;
}

bool D3D12CommandProcessor::PushTransitionBarrier(ID3D12Resource* resource,
                                                  D3D12_RESOURCE_STATES old_state,
                                                  D3D12_RESOURCE_STATES new_state,
                                                  UINT subresource) {
  if (old_state == new_state) {
    return false;
  }
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Transition.pResource = resource;
  barrier.Transition.Subresource = subresource;
  barrier.Transition.StateBefore = old_state;
  barrier.Transition.StateAfter = new_state;
  barriers_.push_back(barrier);
  return true;
}

void D3D12CommandProcessor::PushAliasingBarrier(ID3D12Resource* old_resource,
                                                ID3D12Resource* new_resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_ALIASING;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.Aliasing.pResourceBefore = old_resource;
  barrier.Aliasing.pResourceAfter = new_resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::PushUAVBarrier(ID3D12Resource* resource) {
  D3D12_RESOURCE_BARRIER barrier;
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.UAV.pResource = resource;
  barriers_.push_back(barrier);
}

void D3D12CommandProcessor::SubmitBarriers() {
  UINT barrier_count = UINT(barriers_.size());
  if (barrier_count != 0) {
    // M11 l105 (MCLA_GPU_CAT): ResourceBarrier calls and entries by class.
    ID3D12Resource* shared_memory_buffer = shared_memory_ ? shared_memory_->GetBuffer() : nullptr;
    bool any_shared_memory = false;
    bool any_render_target = false;
    for (const D3D12_RESOURCE_BARRIER& barrier : barriers_) {
      const bool transition = barrier.Type == D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
      const GpuBarrierClass barrier_class = ClassifyGpuBarrier(
          transition, transition && barrier.Transition.pResource == shared_memory_buffer,
          transition ? uint32_t(barrier.Transition.StateBefore) : 0,
          transition ? uint32_t(barrier.Transition.StateAfter) : 0);
      ++gpu_cat_counters_.barrier_entries[size_t(barrier_class)];
      any_shared_memory |= barrier_class == GpuBarrierClass::kSharedMemoryCopyDest;
      any_render_target |= barrier_class == GpuBarrierClass::kRenderTargetShaderResource;
    }
    ++gpu_cat_counters_
          .barrier_calls[size_t(GpuBarrierCallClass(any_shared_memory, any_render_target))];
    deferred_command_list_.D3DResourceBarrier(barrier_count, barriers_.data());
    barriers_.clear();
  }
}

ID3D12RootSignature* D3D12CommandProcessor::GetRootSignature(const DxbcShader* vertex_shader,
                                                             const DxbcShader* pixel_shader,
                                                             bool tessellated) {
  if (bindless_resources_used_) {
    return tessellated ? root_signature_bindless_ds_ : root_signature_bindless_vs_;
  }

  D3D12_SHADER_VISIBILITY vertex_visibility =
      tessellated ? D3D12_SHADER_VISIBILITY_DOMAIN : D3D12_SHADER_VISIBILITY_VERTEX;

  uint32_t texture_count_vertex =
      uint32_t(vertex_shader->GetTextureBindingsAfterTranslation().size());
  uint32_t sampler_count_vertex =
      uint32_t(vertex_shader->GetSamplerBindingsAfterTranslation().size());
  uint32_t texture_count_pixel =
      pixel_shader ? uint32_t(pixel_shader->GetTextureBindingsAfterTranslation().size()) : 0;
  uint32_t sampler_count_pixel =
      pixel_shader ? uint32_t(pixel_shader->GetSamplerBindingsAfterTranslation().size()) : 0;

  // Better put the pixel texture/sampler in the lower bits probably because it
  // changes often.
  uint32_t index = 0;
  uint32_t index_offset = 0;
  index |= texture_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_pixel << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= texture_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxTextureBindingIndexBits;
  index |= sampler_count_vertex << index_offset;
  index_offset += D3D12Shader::kMaxSamplerBindingIndexBits;
  index |= uint32_t(vertex_visibility == D3D12_SHADER_VISIBILITY_DOMAIN) << index_offset;
  ++index_offset;
  assert_true(index_offset <= 32);

  // Try an existing root signature.
  auto it = root_signatures_bindful_.find(index);
  if (it != root_signatures_bindful_.end()) {
    return it->second;
  }

  // Create a new one.
  D3D12_ROOT_SIGNATURE_DESC desc;
  D3D12_ROOT_PARAMETER parameters[kRootParameter_Bindful_Count_Max];
  desc.NumParameters = kRootParameter_Bindful_Count_Base;
  desc.pParameters = parameters;
  desc.NumStaticSamplers = 0;
  desc.pStaticSamplers = nullptr;
  desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;

  // Base parameters.

  // Fetch constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FetchConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFetchConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Vertex float constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FloatConstantsVertex];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = vertex_visibility;
  }

  // Pixel float constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_FloatConstantsPixel];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
  }

  // System constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_SystemConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kSystemConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Bool and loop constants.
  {
    auto& parameter = parameters[kRootParameter_Bindful_BoolLoopConstants];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
    parameter.Descriptor.ShaderRegister =
        uint32_t(DxbcShaderTranslator::CbufferRegister::kBoolLoopConstants);
    parameter.Descriptor.RegisterSpace = 0;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }

  // Shared memory and, if ROVs are used, EDRAM.
  D3D12_DESCRIPTOR_RANGE shared_memory_and_edram_ranges[3];
  {
    auto& parameter = parameters[kRootParameter_Bindful_SharedMemoryAndEdram];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 2;
    parameter.DescriptorTable.pDescriptorRanges = shared_memory_and_edram_ranges;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    shared_memory_and_edram_ranges[0].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    shared_memory_and_edram_ranges[0].NumDescriptors = 1;
    shared_memory_and_edram_ranges[0].BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kSharedMemory);
    shared_memory_and_edram_ranges[0].RegisterSpace =
        uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    shared_memory_and_edram_ranges[0].OffsetInDescriptorsFromTableStart = 0;
    shared_memory_and_edram_ranges[1].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
    shared_memory_and_edram_ranges[1].NumDescriptors = 1;
    shared_memory_and_edram_ranges[1].BaseShaderRegister =
        UINT(DxbcShaderTranslator::UAVRegister::kSharedMemory);
    shared_memory_and_edram_ranges[1].RegisterSpace = 0;
    shared_memory_and_edram_ranges[1].OffsetInDescriptorsFromTableStart = 1;
    if (render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock) {
      ++parameter.DescriptorTable.NumDescriptorRanges;
      shared_memory_and_edram_ranges[2].RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
      shared_memory_and_edram_ranges[2].NumDescriptors = 1;
      shared_memory_and_edram_ranges[2].BaseShaderRegister =
          UINT(DxbcShaderTranslator::UAVRegister::kEdram);
      shared_memory_and_edram_ranges[2].RegisterSpace = 0;
      shared_memory_and_edram_ranges[2].OffsetInDescriptorsFromTableStart = 2;
    }
  }

  // Extra parameters.

  // Pixel textures.
  D3D12_DESCRIPTOR_RANGE range_textures_pixel;
  if (texture_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_textures_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_pixel.NumDescriptors = texture_count_pixel;
    range_textures_pixel.BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_pixel.RegisterSpace = uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    range_textures_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Pixel samplers.
  D3D12_DESCRIPTOR_RANGE range_samplers_pixel;
  if (sampler_count_pixel > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_pixel;
    parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    range_samplers_pixel.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_pixel.NumDescriptors = sampler_count_pixel;
    range_samplers_pixel.BaseShaderRegister = 0;
    range_samplers_pixel.RegisterSpace = 0;
    range_samplers_pixel.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Vertex textures.
  D3D12_DESCRIPTOR_RANGE range_textures_vertex;
  if (texture_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_textures_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_textures_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
    range_textures_vertex.NumDescriptors = texture_count_vertex;
    range_textures_vertex.BaseShaderRegister =
        uint32_t(DxbcShaderTranslator::SRVMainRegister::kBindfulTexturesStart);
    range_textures_vertex.RegisterSpace = uint32_t(DxbcShaderTranslator::SRVSpace::kMain);
    range_textures_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  // Vertex samplers.
  D3D12_DESCRIPTOR_RANGE range_samplers_vertex;
  if (sampler_count_vertex > 0) {
    auto& parameter = parameters[desc.NumParameters];
    parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    parameter.DescriptorTable.NumDescriptorRanges = 1;
    parameter.DescriptorTable.pDescriptorRanges = &range_samplers_vertex;
    parameter.ShaderVisibility = vertex_visibility;
    range_samplers_vertex.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
    range_samplers_vertex.NumDescriptors = sampler_count_vertex;
    range_samplers_vertex.BaseShaderRegister = 0;
    range_samplers_vertex.RegisterSpace = 0;
    range_samplers_vertex.OffsetInDescriptorsFromTableStart = 0;
    ++desc.NumParameters;
  }

  ID3D12RootSignature* root_signature =
      ui::d3d12::util::CreateRootSignature(GetD3D12Provider(), desc);
  if (root_signature == nullptr) {
    REXGPU_ERROR(
        "Failed to create a root signature with {} pixel textures, {} pixel "
        "samplers, {} vertex textures and {} vertex samplers",
        texture_count_pixel, sampler_count_pixel, texture_count_vertex, sampler_count_vertex);
    return nullptr;
  }
  root_signatures_bindful_.emplace(index, root_signature);
  return root_signature;
}

uint32_t D3D12CommandProcessor::GetRootBindfulExtraParameterIndices(
    const DxbcShader* vertex_shader, const DxbcShader* pixel_shader,
    RootBindfulExtraParameterIndices& indices_out) {
  uint32_t index = kRootParameter_Bindful_Count_Base;
  if (pixel_shader && !pixel_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_pixel = index++;
  } else {
    indices_out.textures_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (pixel_shader && !pixel_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_pixel = index++;
  } else {
    indices_out.samplers_pixel = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetTextureBindingsAfterTranslation().empty()) {
    indices_out.textures_vertex = index++;
  } else {
    indices_out.textures_vertex = RootBindfulExtraParameterIndices::kUnavailable;
  }
  if (!vertex_shader->GetSamplerBindingsAfterTranslation().empty()) {
    indices_out.samplers_vertex = index++;
  } else {
    indices_out.samplers_vertex = RootBindfulExtraParameterIndices::kUnavailable;
  }
  return index;
}

uint64_t D3D12CommandProcessor::RequestViewBindfulDescriptors(
    uint64_t previous_heap_index, uint32_t count_for_partial_update, uint32_t count_for_full_update,
    D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out, D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  assert_false(bindless_resources_used_);
  assert_true(submission_open_);
  uint32_t descriptor_index;
  uint64_t current_heap_index = view_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update, count_for_full_update,
      descriptor_index);
  if (current_heap_index == ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    // There was an error.
    return ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = view_bindful_heap_pool_->GetLastRequestHeap();
  if (view_bindful_heap_current_ != heap) {
    view_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapCPUStart(), descriptor_index);
  gpu_handle_out = provider.OffsetViewDescriptor(
      view_bindful_heap_pool_->GetLastRequestHeapGPUStart(), descriptor_index);
  return current_heap_index;
}

uint32_t D3D12CommandProcessor::RequestPersistentViewBindlessDescriptor() {
  assert_true(bindless_resources_used_);
  if (!view_bindless_heap_free_.empty()) {
    uint32_t descriptor_index = view_bindless_heap_free_.back();
    view_bindless_heap_free_.pop_back();
    return descriptor_index;
  }
  if (view_bindless_heap_allocated_ >= kViewBindlessHeapSize) {
    return UINT32_MAX;
  }
  return view_bindless_heap_allocated_++;
}

void D3D12CommandProcessor::ReleaseViewBindlessDescriptorImmediately(uint32_t descriptor_index) {
  assert_true(bindless_resources_used_);
  view_bindless_heap_free_.push_back(descriptor_index);
}

bool D3D12CommandProcessor::RequestOneUseSingleViewDescriptors(
    uint32_t count, ui::d3d12::util::DescriptorCpuGpuHandlePair* handles_out) {
  assert_true(submission_open_);
  if (!count) {
    return true;
  }
  assert_not_null(handles_out);
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  if (bindless_resources_used_) {
    // Request separate bindless descriptors that will be freed when this
    // submission is completed by the GPU.
    if (count >
        kViewBindlessHeapSize - view_bindless_heap_allocated_ + view_bindless_heap_free_.size()) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      uint32_t descriptor_index;
      if (!view_bindless_heap_free_.empty()) {
        descriptor_index = view_bindless_heap_free_.back();
        view_bindless_heap_free_.pop_back();
      } else {
        descriptor_index = view_bindless_heap_allocated_++;
      }
      view_bindless_one_use_descriptors_.push_back(
          std::make_pair(descriptor_index, submission_current_));
      handles_out[i] = std::make_pair(
          provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_, descriptor_index),
          provider.OffsetViewDescriptor(view_bindless_heap_gpu_start_, descriptor_index));
    }
  } else {
    // Request a range within the current heap for bindful resources path.
    D3D12_CPU_DESCRIPTOR_HANDLE cpu_handle_start;
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_start;
    if (RequestViewBindfulDescriptors(ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid, count,
                                      count, cpu_handle_start, gpu_handle_start) ==
        ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      return false;
    }
    for (uint32_t i = 0; i < count; ++i) {
      handles_out[i] = std::make_pair(provider.OffsetViewDescriptor(cpu_handle_start, i),
                                      provider.OffsetViewDescriptor(gpu_handle_start, i));
    }
  }
  return true;
}

ui::d3d12::util::DescriptorCpuGpuHandlePair D3D12CommandProcessor::GetSystemBindlessViewHandlePair(
    SystemBindlessView view) const {
  assert_true(bindless_resources_used_);
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  return std::make_pair(
      provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_, uint32_t(view)),
      provider.OffsetViewDescriptor(view_bindless_heap_gpu_start_, uint32_t(view)));
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetSharedMemoryUintPow2BindlessSRVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kSharedMemoryR32UintSRV;
      break;
    case 3:
      view = SystemBindlessView::kSharedMemoryR32G32UintSRV;
      break;
    case 4:
      view = SystemBindlessView::kSharedMemoryR32G32B32A32UintSRV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kSharedMemoryR32UintSRV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetSharedMemoryUintPow2BindlessUAVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kSharedMemoryR32UintUAV;
      break;
    case 3:
      view = SystemBindlessView::kSharedMemoryR32G32UintUAV;
      break;
    case 4:
      view = SystemBindlessView::kSharedMemoryR32G32B32A32UintUAV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kSharedMemoryR32UintUAV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetEdramUintPow2BindlessSRVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEdramR32UintSRV;
      break;
    case 3:
      view = SystemBindlessView::kEdramR32G32UintSRV;
      break;
    case 4:
      view = SystemBindlessView::kEdramR32G32B32A32UintSRV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kEdramR32UintSRV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

ui::d3d12::util::DescriptorCpuGpuHandlePair
D3D12CommandProcessor::GetEdramUintPow2BindlessUAVHandlePair(
    uint32_t element_size_bytes_pow2) const {
  SystemBindlessView view;
  switch (element_size_bytes_pow2) {
    case 2:
      view = SystemBindlessView::kEdramR32UintUAV;
      break;
    case 3:
      view = SystemBindlessView::kEdramR32G32UintUAV;
      break;
    case 4:
      view = SystemBindlessView::kEdramR32G32B32A32UintUAV;
      break;
    default:
      assert_unhandled_case(element_size_bytes_pow2);
      view = SystemBindlessView::kEdramR32UintUAV;
  }
  return GetSystemBindlessViewHandlePair(view);
}

uint64_t D3D12CommandProcessor::RequestSamplerBindfulDescriptors(
    uint64_t previous_heap_index, uint32_t count_for_partial_update, uint32_t count_for_full_update,
    D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out, D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out) {
  assert_false(bindless_resources_used_);
  assert_true(submission_open_);
  uint32_t descriptor_index;
  uint64_t current_heap_index = sampler_bindful_heap_pool_->Request(
      frame_current_, previous_heap_index, count_for_partial_update, count_for_full_update,
      descriptor_index);
  if (current_heap_index == ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
    // There was an error.
    return ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
  }
  ID3D12DescriptorHeap* heap = sampler_bindful_heap_pool_->GetLastRequestHeap();
  if (sampler_bindful_heap_current_ != heap) {
    sampler_bindful_heap_current_ = heap;
    deferred_command_list_.SetDescriptorHeaps(view_bindful_heap_current_,
                                              sampler_bindful_heap_current_);
  }
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  cpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapCPUStart(), descriptor_index);
  gpu_handle_out = provider.OffsetSamplerDescriptor(
      sampler_bindful_heap_pool_->GetLastRequestHeapGPUStart(), descriptor_index);
  return current_heap_index;
}

ID3D12Resource* D3D12CommandProcessor::RequestScratchGPUBuffer(uint32_t size,
                                                               D3D12_RESOURCE_STATES state) {
  assert_true(submission_open_);
  assert_false(scratch_buffer_used_);
  if (!submission_open_ || scratch_buffer_used_ || size == 0) {
    return nullptr;
  }

  if (size <= scratch_buffer_size_) {
    PushTransitionBarrier(scratch_buffer_, scratch_buffer_state_, state);
    scratch_buffer_state_ = state;
    scratch_buffer_used_ = true;
    return scratch_buffer_;
  }

  size = rex::align(size, kScratchBufferSizeIncrement);

  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size,
                                          D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource* buffer;
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesDefault,
                                             provider.GetHeapFlagCreateNotZeroed(), &buffer_desc,
                                             state, nullptr, IID_PPV_ARGS(&buffer)))) {
    REXGPU_ERROR("Failed to create a {} MB scratch GPU buffer", size >> 20);
    return nullptr;
  }
  if (scratch_buffer_ != nullptr) {
    resources_for_deletion_.emplace_back(submission_current_, scratch_buffer_);
  }
  scratch_buffer_ = buffer;
  scratch_buffer_size_ = size;
  scratch_buffer_state_ = state;
  scratch_buffer_used_ = true;
  return scratch_buffer_;
}

void D3D12CommandProcessor::ReleaseScratchGPUBuffer(ID3D12Resource* buffer,
                                                    D3D12_RESOURCE_STATES new_state) {
  assert_true(submission_open_);
  assert_true(scratch_buffer_used_);
  scratch_buffer_used_ = false;
  if (buffer == scratch_buffer_) {
    scratch_buffer_state_ = new_state;
  }
}

void D3D12CommandProcessor::SetExternalPipeline(ID3D12PipelineState* pipeline) {
  if (current_external_pipeline_ != pipeline) {
    current_external_pipeline_ = pipeline;
    current_guest_pipeline_ = nullptr;
    ++gpu_cat_counters_.pso_external;
    deferred_command_list_.D3DSetPipelineState(pipeline);
  }
}

void D3D12CommandProcessor::SetExternalGraphicsRootSignature(ID3D12RootSignature* root_signature) {
  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }
  // Force-invalidate because setting a non-guest root signature.
  current_graphics_root_up_to_date_ = 0;
}

void D3D12CommandProcessor::SetViewport(const D3D12_VIEWPORT& viewport) {
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftX != viewport.TopLeftX;
  ff_viewport_update_needed_ |= ff_viewport_.TopLeftY != viewport.TopLeftY;
  ff_viewport_update_needed_ |= ff_viewport_.Width != viewport.Width;
  ff_viewport_update_needed_ |= ff_viewport_.Height != viewport.Height;
  ff_viewport_update_needed_ |= ff_viewport_.MinDepth != viewport.MinDepth;
  ff_viewport_update_needed_ |= ff_viewport_.MaxDepth != viewport.MaxDepth;
  if (ff_viewport_update_needed_) {
    ff_viewport_ = viewport;
    deferred_command_list_.RSSetViewport(ff_viewport_);
    ff_viewport_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetScissorRect(const D3D12_RECT& scissor_rect) {
  ff_scissor_update_needed_ |= ff_scissor_.left != scissor_rect.left;
  ff_scissor_update_needed_ |= ff_scissor_.top != scissor_rect.top;
  ff_scissor_update_needed_ |= ff_scissor_.right != scissor_rect.right;
  ff_scissor_update_needed_ |= ff_scissor_.bottom != scissor_rect.bottom;
  if (ff_scissor_update_needed_) {
    ff_scissor_ = scissor_rect;
    deferred_command_list_.RSSetScissorRect(ff_scissor_);
    ff_scissor_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetStencilReference(uint32_t stencil_ref) {
  ff_stencil_ref_update_needed_ |= ff_stencil_ref_ != stencil_ref;
  if (ff_stencil_ref_update_needed_) {
    ff_stencil_ref_ = stencil_ref;
    deferred_command_list_.D3DOMSetStencilRef(stencil_ref);
    ff_stencil_ref_update_needed_ = false;
  }
}

void D3D12CommandProcessor::SetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY primitive_topology) {
  if (primitive_topology_ != primitive_topology) {
    primitive_topology_ = primitive_topology;
    deferred_command_list_.D3DIASetPrimitiveTopology(primitive_topology);
  }
}

std::string D3D12CommandProcessor::GetWindowTitleText() const {
  std::ostringstream title;
  title << "Direct3D 12";
  if (render_target_cache_) {
    // Rasterizer-ordered views are a feature very rarely used as of 2020 and
    // that faces adoption complications (outside of Direct3D - on Vulkan - at
    // least), but crucial to Xenia - raise awareness of its usage.
    // https://github.com/KhronosGroup/Vulkan-Ecosystem/issues/27#issuecomment-455712319
    // "In Xenia's title bar "D3D12 ROV" can be seen, which was a surprise, as I
    //  wasn't aware that Xenia D3D12 backend was using Raster Order Views
    //  feature" - oscarbg in that issue.
    switch (render_target_cache_->GetPath()) {
      case RenderTargetCache::Path::kHostRenderTargets:
        title << " - RTV/DSV";
        break;
      case RenderTargetCache::Path::kPixelShaderInterlock:
        title << " - ROV";
        break;
      default:
        break;
    }
    uint32_t draw_resolution_scale_x =
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 1;
    uint32_t draw_resolution_scale_y =
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 1;
    if (draw_resolution_scale_x > 1 || draw_resolution_scale_y > 1) {
      title << ' ' << draw_resolution_scale_x << 'x' << draw_resolution_scale_y;
    }
  }
  return title.str();
}

bool D3D12CommandProcessor::SetupContext() {
  render_audit_enabled_ = REXCVAR_GET(gpu_render_audit);
  if (!CommandProcessor::SetupContext()) {
    REXGPU_ERROR("Failed to initialize base command processor context");
    return false;
  }
  InvalidateAllVertexBufferResidency();
  UpdateDebugMarkersEnabled();

  // KI-069: this is the CP thread; publish its scope stack and identity for
  // the freeze watchdog.
  rex::perf::MarkCpScopeThread();
  {
    ULONG_PTR stack_low = 0, stack_high = 0;
    GetCurrentThreadStackLimits(&stack_low, &stack_high);
    freeze_cp_stack_low_.store(uint64_t(stack_low), std::memory_order_relaxed);
    freeze_cp_stack_high_.store(uint64_t(stack_high), std::memory_order_relaxed);
    freeze_cp_tid_.store(uint32_t(GetCurrentThreadId()), std::memory_order_relaxed);
  }
  FreezeWatchdogStart();

  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  ID3D12CommandQueue* direct_queue = provider.GetDirectQueue();

  fence_completion_event_ = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  if (fence_completion_event_ == nullptr) {
    REXGPU_ERROR("Failed to create the fence completion event");
    return false;
  }
  readback_steady_wait_event_ = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  if (readback_steady_wait_event_ == nullptr) {
    REXGPU_ERROR("Failed to create the read-back steady wait event");
    return false;
  }
  fence_defer_event_ = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  if (fence_defer_event_ == nullptr) {
    REXGPU_ERROR("Failed to create the deferred fence write event");
    return false;
  }
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE, IID_PPV_ARGS(&submission_fence_)))) {
    REXGPU_ERROR("Failed to create the submission fence");
    return false;
  }
  if (FAILED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                 IID_PPV_ARGS(&queue_operations_since_submission_fence_)))) {
    REXGPU_ERROR(
        "Failed to create the fence for awaiting queue operations done since "
        "the latest submission");
    return false;
  }

  // Create the command list and one allocator because it's needed for a command
  // list.
  ID3D12CommandAllocator* command_allocator;
  if (FAILED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                            IID_PPV_ARGS(&command_allocator)))) {
    REXGPU_ERROR("Failed to create a command allocator");
    return false;
  }
  command_allocator_writable_first_ = new CommandAllocator;
  command_allocator_writable_first_->command_allocator = command_allocator;
  command_allocator_writable_first_->last_usage_submission = 0;
  command_allocator_writable_first_->next = nullptr;
  command_allocator_writable_last_ = command_allocator_writable_first_;
  if (FAILED(device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, command_allocator,
                                       nullptr, IID_PPV_ARGS(&command_list_)))) {
    REXGPU_ERROR("Failed to create the graphics command list");
    return false;
  }
  // Initially in open state, wait until a deferred command list submission.
  command_list_->Close();
  // Optional - added in Creators Update (SDK 10.0.15063.0).
  command_list_->QueryInterface(IID_PPV_ARGS(&command_list_1_));

  const bool performance_audit_required = rex::perf::InitializeFrameAudit();
  if (!InitializePerformanceTelemetry()) {
    if (performance_audit_required) {
      REXGPU_ERROR("Failed to initialize required D3D12 performance telemetry");
      return false;
    }
    REXGPU_WARN("D3D12 performance telemetry is unavailable for late diagnostics");
  }

  bindless_resources_used_ = REXCVAR_GET(d3d12_bindless) &&
                             provider.GetResourceBindingTier() >= D3D12_RESOURCE_BINDING_TIER_2;

  // Get the draw resolution scale for the render target cache and the texture
  // cache.
  uint32_t draw_resolution_scale_x, draw_resolution_scale_y;
  bool draw_resolution_scale_not_clamped =
      TextureCache::GetConfigDrawResolutionScale(draw_resolution_scale_x, draw_resolution_scale_y);
  if (!D3D12TextureCache::ClampDrawResolutionScaleToMaxSupported(
          draw_resolution_scale_x, draw_resolution_scale_y, provider)) {
    draw_resolution_scale_not_clamped = false;
  }
  if (!draw_resolution_scale_not_clamped) {
    REXGPU_WARN(
        "The requested draw resolution scale is not supported by the device or "
        "the emulator, reducing to {}x{}",
        draw_resolution_scale_x, draw_resolution_scale_y);
  }

  shared_memory_ = std::make_unique<D3D12SharedMemory>(*this, *memory_, trace_writer_);
  if (!shared_memory_->Initialize()) {
    REXGPU_ERROR("Failed to initialize shared memory");
    return false;
  }

  // Initialize the render target cache before configuring binding - need to
  // know if using rasterizer-ordered views for the bindless root signature.
  render_target_cache_ = std::make_unique<D3D12RenderTargetCache>(
      *register_file_, *memory_, trace_writer_, draw_resolution_scale_x, draw_resolution_scale_y,
      *this, bindless_resources_used_);
  if (!render_target_cache_->Initialize()) {
    REXGPU_ERROR("Failed to initialize the render target cache");
    return false;
  }
  // MCLA-R l122: the EDRAM mode, once at start-up (cvar gpu_edram_extended).
  // MCLA-R l123: levers_forced_off is "none" in both modes now (every l122
  // forced-off lever works at the runtime tile count); rt_height says how host
  // render targets are sized: standard = the 2048-tile height, tall_on_demand
  // = the standard height unless a surface's claims need the 4096-tile one
  // (MCLA_EDRAM_USE lines report when that happens).
  REXGPU_INFO(
      "MCLA_EDRAM v=1 mode={} tiles={} base_bits={} requested={} refused={} levers_forced_off={} "
      "rt_height={}",
      render_target_cache_->IsEdramExtended() ? "extended" : "standard",
      render_target_cache_->edram_tile_count(), render_target_cache_->edram_base_tiles_bits(),
      render_target_cache_->edram_extended_requested() ? 1 : 0,
      render_target_cache_->edram_extended_refusal()[0]
          ? render_target_cache_->edram_extended_refusal()
          : "none",
      render_target_cache_->EdramLeversForcedOff(),
      render_target_cache_->IsEdramExtended() ? "tall_on_demand" : "standard");

  // Initialize resource binding.
  constant_buffer_pool_ = std::make_unique<ui::d3d12::D3D12UploadBufferPool>(
      provider, std::max(ui::d3d12::D3D12UploadBufferPool::kDefaultPageSize,
                         sizeof(float) * 4 * D3D12_REQ_CONSTANT_BUFFER_ELEMENT_COUNT));
  if (bindless_resources_used_) {
    D3D12_DESCRIPTOR_HEAP_DESC view_bindless_heap_desc;
    view_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
    view_bindless_heap_desc.NumDescriptors = kViewBindlessHeapSize;
    view_bindless_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    view_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(&view_bindless_heap_desc,
                                            IID_PPV_ARGS(&view_bindless_heap_)))) {
      REXGPU_ERROR("Failed to create the bindless CBV/SRV/UAV descriptor heap");
      return false;
    }
    view_bindless_heap_cpu_start_ = view_bindless_heap_->GetCPUDescriptorHandleForHeapStart();
    view_bindless_heap_gpu_start_ = view_bindless_heap_->GetGPUDescriptorHandleForHeapStart();
    view_bindless_heap_allocated_ = uint32_t(SystemBindlessView::kCount);

    D3D12_DESCRIPTOR_HEAP_DESC sampler_bindless_heap_desc;
    sampler_bindless_heap_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
    sampler_bindless_heap_desc.NumDescriptors = kSamplerHeapSize;
    sampler_bindless_heap_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
    sampler_bindless_heap_desc.NodeMask = 0;
    if (FAILED(device->CreateDescriptorHeap(&sampler_bindless_heap_desc,
                                            IID_PPV_ARGS(&sampler_bindless_heap_current_)))) {
      REXGPU_ERROR("Failed to create the bindless sampler descriptor heap");
      return false;
    }
    sampler_bindless_heap_cpu_start_ =
        sampler_bindless_heap_current_->GetCPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_gpu_start_ =
        sampler_bindless_heap_current_->GetGPUDescriptorHandleForHeapStart();
    sampler_bindless_heap_allocated_ = 0;
  } else {
    view_bindful_heap_pool_ = std::make_unique<ui::d3d12::D3D12DescriptorHeapPool>(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kViewBindfulHeapSize);
    sampler_bindful_heap_pool_ = std::make_unique<ui::d3d12::D3D12DescriptorHeapPool>(
        device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, kSamplerHeapSize);
  }

  if (bindless_resources_used_) {
    // Global bindless resource root signatures.
    // No CBV or UAV descriptor ranges with any descriptors to be allocated
    // dynamically (via RequestPersistentViewBindlessDescriptor or
    // RequestOneUseSingleViewDescriptors) should be here, because they would
    // overlap the unbounded SRV range, which is not allowed on Nvidia Fermi!
    D3D12_ROOT_SIGNATURE_DESC root_signature_bindless_desc;
    D3D12_ROOT_PARAMETER
    root_parameters_bindless[kRootParameter_Bindless_Count];
    root_signature_bindless_desc.NumParameters = kRootParameter_Bindless_Count;
    root_signature_bindless_desc.pParameters = root_parameters_bindless;
    root_signature_bindless_desc.NumStaticSamplers = 0;
    root_signature_bindless_desc.pStaticSamplers = nullptr;
    root_signature_bindless_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
    // Fetch constants.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_FetchConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFetchConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Vertex float constants.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_FloatConstantsVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    // Pixel float constants.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_FloatConstantsPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kFloatConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    // Pixel shader descriptor indices.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_DescriptorIndicesPixel];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_PIXEL;
    }
    // Vertex shader descriptor indices.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_DescriptorIndicesVertex];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kDescriptorIndices);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_VERTEX;
    }
    // System constants.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_SystemConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kSystemConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Bool and loop constants.
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_BoolLoopConstants];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
      parameter.Descriptor.ShaderRegister =
          uint32_t(DxbcShaderTranslator::CbufferRegister::kBoolLoopConstants);
      parameter.Descriptor.RegisterSpace = 0;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
    }
    // Shared memory SRV and UAV.
    D3D12_DESCRIPTOR_RANGE root_shared_memory_view_ranges[2];
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_SharedMemory];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      parameter.DescriptorTable.NumDescriptorRanges =
          uint32_t(rex::countof(root_shared_memory_view_ranges));
      parameter.DescriptorTable.pDescriptorRanges = root_shared_memory_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      {
        auto& range = root_shared_memory_view_ranges[0];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = UINT(DxbcShaderTranslator::SRVMainRegister::kSharedMemory);
        range.RegisterSpace = UINT(DxbcShaderTranslator::SRVSpace::kMain);
        range.OffsetInDescriptorsFromTableStart = 0;
      }
      {
        auto& range = root_shared_memory_view_ranges[1];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = UINT(DxbcShaderTranslator::UAVRegister::kSharedMemory);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = 1;
      }
    }
    // Sampler heap.
    D3D12_DESCRIPTOR_RANGE root_bindless_sampler_range;
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_SamplerHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      // Will be appending.
      parameter.DescriptorTable.NumDescriptorRanges = 1;
      parameter.DescriptorTable.pDescriptorRanges = &root_bindless_sampler_range;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      root_bindless_sampler_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SAMPLER;
      root_bindless_sampler_range.NumDescriptors = UINT_MAX;
      root_bindless_sampler_range.BaseShaderRegister = 0;
      root_bindless_sampler_range.RegisterSpace = 0;
      root_bindless_sampler_range.OffsetInDescriptorsFromTableStart = 0;
    }
    // View heap.
    D3D12_DESCRIPTOR_RANGE root_bindless_view_ranges[4];
    {
      auto& parameter = root_parameters_bindless[kRootParameter_Bindless_ViewHeap];
      parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
      // Will be appending.
      parameter.DescriptorTable.NumDescriptorRanges = 0;
      parameter.DescriptorTable.pDescriptorRanges = root_bindless_view_ranges;
      parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
      // EDRAM.
      if (render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock) {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    rex::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
        range.NumDescriptors = 1;
        range.BaseShaderRegister = UINT(DxbcShaderTranslator::UAVRegister::kEdram);
        range.RegisterSpace = 0;
        range.OffsetInDescriptorsFromTableStart = UINT(SystemBindlessView::kEdramR32UintUAV);
      }
      // Used UAV and SRV ranges must not overlap on Nvidia Fermi, so textures
      // have OffsetInDescriptorsFromTableStart after all static descriptors of
      // other types.
      // 2D array textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    rex::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = UINT(DxbcShaderTranslator::SRVSpace::kBindlessTextures2DArray);
        range.OffsetInDescriptorsFromTableStart = UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
      // 3D textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    rex::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = UINT(DxbcShaderTranslator::SRVSpace::kBindlessTextures3D);
        range.OffsetInDescriptorsFromTableStart = UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
      // Cube textures.
      {
        assert_true(parameter.DescriptorTable.NumDescriptorRanges <
                    rex::countof(root_bindless_view_ranges));
        auto& range = root_bindless_view_ranges[parameter.DescriptorTable.NumDescriptorRanges++];
        range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
        range.NumDescriptors = UINT_MAX;
        range.BaseShaderRegister = 0;
        range.RegisterSpace = UINT(DxbcShaderTranslator::SRVSpace::kBindlessTexturesCube);
        range.OffsetInDescriptorsFromTableStart = UINT(SystemBindlessView::kUnboundedSRVsStart);
      }
    }
    root_signature_bindless_vs_ =
        ui::d3d12::util::CreateRootSignature(provider, root_signature_bindless_desc);
    if (!root_signature_bindless_vs_) {
      REXGPU_ERROR(
          "Failed to create the global root signature for bindless resources, "
          "the version for use without tessellation");
      return false;
    }
    root_parameters_bindless[kRootParameter_Bindless_FloatConstantsVertex].ShaderVisibility =
        D3D12_SHADER_VISIBILITY_DOMAIN;
    root_parameters_bindless[kRootParameter_Bindless_DescriptorIndicesVertex].ShaderVisibility =
        D3D12_SHADER_VISIBILITY_DOMAIN;
    root_signature_bindless_ds_ =
        ui::d3d12::util::CreateRootSignature(provider, root_signature_bindless_desc);
    if (!root_signature_bindless_ds_) {
      REXGPU_ERROR(
          "Failed to create the global root signature for bindless resources, "
          "the version for use with tessellation");
      return false;
    }
  }

  primitive_processor_ = std::make_unique<D3D12PrimitiveProcessor>(
      *register_file_, *memory_, trace_writer_, *shared_memory_, *this);
  if (!primitive_processor_->Initialize()) {
    REXGPU_ERROR("Failed to initialize the geometric primitive processor");
    return false;
  }

  texture_cache_ =
      D3D12TextureCache::Create(*register_file_, *shared_memory_, draw_resolution_scale_x,
                                draw_resolution_scale_y, *this, bindless_resources_used_);
  if (!texture_cache_) {
    REXGPU_ERROR("Failed to initialize the texture cache");
    return false;
  }
  texture_cache_->SetLiveryDiag2Tracker(&livery_diag2_textures_);
  LatchFetchIdentityOptions();

  pipeline_cache_ = std::make_unique<PipelineCache>(
      *this, *register_file_, *render_target_cache_.get(), bindless_resources_used_);
  if (!pipeline_cache_->Initialize()) {
    REXGPU_ERROR("Failed to initialize the graphics pipeline cache");
    return false;
  }

  D3D12_HEAP_FLAGS heap_flag_create_not_zeroed = provider.GetHeapFlagCreateNotZeroed();

  // Create gamma ramp resources.
  gamma_ramp_256_entry_table_up_to_date_ = false;
  gamma_ramp_pwl_up_to_date_ = false;
  D3D12_RESOURCE_DESC gamma_ramp_buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(gamma_ramp_buffer_desc, (256 + 128 * 3) * 4,
                                          D3D12_RESOURCE_FLAG_NONE);
  // The first action will be uploading.
  gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesDefault,
                                             heap_flag_create_not_zeroed, &gamma_ramp_buffer_desc,
                                             gamma_ramp_buffer_state_, nullptr,
                                             IID_PPV_ARGS(&gamma_ramp_buffer_)))) {
    REXGPU_ERROR("Failed to create the gamma ramp buffer");
    return false;
  }
  // The upload buffer is frame-buffered.
  gamma_ramp_buffer_desc.Width *= kQueueFrames;
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesUpload,
                                             heap_flag_create_not_zeroed, &gamma_ramp_buffer_desc,
                                             D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                             IID_PPV_ARGS(&gamma_ramp_upload_buffer_)))) {
    REXGPU_ERROR("Failed to create the gamma ramp upload buffer");
    return false;
  }
  if (FAILED(gamma_ramp_upload_buffer_->Map(
          0, nullptr, reinterpret_cast<void**>(&gamma_ramp_upload_buffer_mapping_)))) {
    REXGPU_ERROR("Failed to map the gamma ramp upload buffer");
    gamma_ramp_upload_buffer_mapping_ = nullptr;
    return false;
  }

  // Initialize compute pipelines for output with gamma ramp.
  D3D12_ROOT_PARAMETER
  apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_constants =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kConstants)];
    apply_gamma_root_parameter_constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    apply_gamma_root_parameter_constants.Constants.ShaderRegister = 0;
    apply_gamma_root_parameter_constants.Constants.RegisterSpace = 0;
    apply_gamma_root_parameter_constants.Constants.Num32BitValues =
        sizeof(ApplyGammaConstants) / sizeof(uint32_t);
    apply_gamma_root_parameter_constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_dest;
  apply_gamma_root_descriptor_range_dest.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  apply_gamma_root_descriptor_range_dest.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_dest.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_dest.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_dest =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kDestination)];
    apply_gamma_root_parameter_dest.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_dest.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_dest;
    apply_gamma_root_parameter_dest.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_source;
  apply_gamma_root_descriptor_range_source.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_source.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_source.BaseShaderRegister = 1;
  apply_gamma_root_descriptor_range_source.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_source.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_source =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kSource)];
    apply_gamma_root_parameter_source.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_source;
    apply_gamma_root_parameter_source.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE apply_gamma_root_descriptor_range_ramp;
  apply_gamma_root_descriptor_range_ramp.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  apply_gamma_root_descriptor_range_ramp.NumDescriptors = 1;
  apply_gamma_root_descriptor_range_ramp.BaseShaderRegister = 0;
  apply_gamma_root_descriptor_range_ramp.RegisterSpace = 0;
  apply_gamma_root_descriptor_range_ramp.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& apply_gamma_root_parameter_gamma_ramp =
        apply_gamma_root_parameters[UINT(ApplyGammaRootParameter::kRamp)];
    apply_gamma_root_parameter_gamma_ramp.ParameterType =
        D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.NumDescriptorRanges = 1;
    apply_gamma_root_parameter_gamma_ramp.DescriptorTable.pDescriptorRanges =
        &apply_gamma_root_descriptor_range_ramp;
    apply_gamma_root_parameter_gamma_ramp.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC apply_gamma_root_signature_desc;
  apply_gamma_root_signature_desc.NumParameters = UINT(ApplyGammaRootParameter::kCount);
  apply_gamma_root_signature_desc.pParameters = apply_gamma_root_parameters;
  apply_gamma_root_signature_desc.NumStaticSamplers = 0;
  apply_gamma_root_signature_desc.pStaticSamplers = nullptr;
  apply_gamma_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(apply_gamma_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider, apply_gamma_root_signature_desc);
  if (!apply_gamma_root_signature_) {
    REXGPU_ERROR("Failed to create the gamma ramp application root signature");
    return false;
  }
  *(apply_gamma_table_pipeline_.ReleaseAndGetAddressOf()) = ui::d3d12::util::CreateComputePipeline(
      device, shaders::apply_gamma_table_cs, sizeof(shaders::apply_gamma_table_cs),
      apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_pipeline_) {
    REXGPU_ERROR(
        "Failed to create the 256-entry table gamma ramp application compute "
        "pipeline");
    return false;
  }
  *(apply_gamma_table_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(device, shaders::apply_gamma_table_fxaa_luma_cs,
                                             sizeof(shaders::apply_gamma_table_fxaa_luma_cs),
                                             apply_gamma_root_signature_.Get());
  if (!apply_gamma_table_fxaa_luma_pipeline_) {
    REXGPU_ERROR(
        "Failed to create the 256-entry table gamma ramp application compute "
        "pipeline with perceptual luma output");
    return false;
  }
  *(apply_gamma_pwl_pipeline_.ReleaseAndGetAddressOf()) = ui::d3d12::util::CreateComputePipeline(
      device, shaders::apply_gamma_pwl_cs, sizeof(shaders::apply_gamma_pwl_cs),
      apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_pipeline_) {
    REXGPU_ERROR("Failed to create the PWL gamma ramp application compute pipeline");
    return false;
  }
  *(apply_gamma_pwl_fxaa_luma_pipeline_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateComputePipeline(device, shaders::apply_gamma_pwl_fxaa_luma_cs,
                                             sizeof(shaders::apply_gamma_pwl_fxaa_luma_cs),
                                             apply_gamma_root_signature_.Get());
  if (!apply_gamma_pwl_fxaa_luma_pipeline_) {
    REXGPU_ERROR(
        "Failed to create the PWL gamma ramp application compute pipeline with "
        "perceptual luma output");
    return false;
  }

  // Initialize compute pipelines for post-processing anti-aliasing.
  D3D12_ROOT_PARAMETER fxaa_root_parameters[UINT(FxaaRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_constants =
        fxaa_root_parameters[UINT(ApplyGammaRootParameter::kConstants)];
    fxaa_root_parameter_constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    fxaa_root_parameter_constants.Constants.ShaderRegister = 0;
    fxaa_root_parameter_constants.Constants.RegisterSpace = 0;
    fxaa_root_parameter_constants.Constants.Num32BitValues =
        sizeof(FxaaConstants) / sizeof(uint32_t);
    fxaa_root_parameter_constants.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_dest;
  fxaa_root_descriptor_range_dest.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  fxaa_root_descriptor_range_dest.NumDescriptors = 1;
  fxaa_root_descriptor_range_dest.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_dest.RegisterSpace = 0;
  fxaa_root_descriptor_range_dest.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_dest =
        fxaa_root_parameters[UINT(FxaaRootParameter::kDestination)];
    fxaa_root_parameter_dest.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_dest.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_dest.DescriptorTable.pDescriptorRanges = &fxaa_root_descriptor_range_dest;
    fxaa_root_parameter_dest.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE fxaa_root_descriptor_range_source;
  fxaa_root_descriptor_range_source.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  fxaa_root_descriptor_range_source.NumDescriptors = 1;
  fxaa_root_descriptor_range_source.BaseShaderRegister = 0;
  fxaa_root_descriptor_range_source.RegisterSpace = 0;
  fxaa_root_descriptor_range_source.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& fxaa_root_parameter_source =
        fxaa_root_parameters[UINT(FxaaRootParameter::kSource)];
    fxaa_root_parameter_source.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    fxaa_root_parameter_source.DescriptorTable.NumDescriptorRanges = 1;
    fxaa_root_parameter_source.DescriptorTable.pDescriptorRanges =
        &fxaa_root_descriptor_range_source;
    fxaa_root_parameter_source.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_STATIC_SAMPLER_DESC fxaa_root_sampler;
  fxaa_root_sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  fxaa_root_sampler.AddressU = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressV = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
  fxaa_root_sampler.MipLODBias = 0.0f;
  fxaa_root_sampler.MaxAnisotropy = 1;
  fxaa_root_sampler.ComparisonFunc = D3D12_COMPARISON_FUNC_NEVER;
  fxaa_root_sampler.BorderColor = D3D12_STATIC_BORDER_COLOR_OPAQUE_BLACK;
  fxaa_root_sampler.MinLOD = 0.0f;
  fxaa_root_sampler.MaxLOD = 0.0f;
  fxaa_root_sampler.ShaderRegister = 0;
  fxaa_root_sampler.RegisterSpace = 0;
  fxaa_root_sampler.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC fxaa_root_signature_desc;
  fxaa_root_signature_desc.NumParameters = UINT(FxaaRootParameter::kCount);
  fxaa_root_signature_desc.pParameters = fxaa_root_parameters;
  fxaa_root_signature_desc.NumStaticSamplers = 1;
  fxaa_root_signature_desc.pStaticSamplers = &fxaa_root_sampler;
  fxaa_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(fxaa_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider, fxaa_root_signature_desc);
  if (!fxaa_root_signature_) {
    REXGPU_ERROR("Failed to create the FXAA root signature");
    return false;
  }
  *(fxaa_pipeline_.ReleaseAndGetAddressOf()) = ui::d3d12::util::CreateComputePipeline(
      device, shaders::fxaa_cs, sizeof(shaders::fxaa_cs), fxaa_root_signature_.Get());
  if (!fxaa_pipeline_) {
    REXGPU_ERROR("Failed to create the FXAA compute pipeline");
    return false;
  }
  *(fxaa_extreme_pipeline_.ReleaseAndGetAddressOf()) = ui::d3d12::util::CreateComputePipeline(
      device, shaders::fxaa_extreme_cs, sizeof(shaders::fxaa_extreme_cs),
      fxaa_root_signature_.Get());
  if (!fxaa_pipeline_) {
    REXGPU_ERROR("Failed to create the extreme-quality FXAA compute pipeline");
    return false;
  }

  // Resolve downscale compute pipeline for scaled readback resolve.
  D3D12_ROOT_PARAMETER
  resolve_downscale_root_parameters[UINT(ResolveDownscaleRootParameter::kCount)];
  {
    D3D12_ROOT_PARAMETER& constants_parameter =
        resolve_downscale_root_parameters[UINT(ResolveDownscaleRootParameter::kConstants)];
    constants_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    constants_parameter.Constants.ShaderRegister = 0;
    constants_parameter.Constants.RegisterSpace = 0;
    constants_parameter.Constants.Num32BitValues =
        sizeof(ResolveDownscaleConstants) / sizeof(uint32_t);
    constants_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE resolve_downscale_source_range;
  resolve_downscale_source_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_SRV;
  resolve_downscale_source_range.NumDescriptors = 1;
  resolve_downscale_source_range.BaseShaderRegister = 0;
  resolve_downscale_source_range.RegisterSpace = 0;
  resolve_downscale_source_range.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& source_parameter =
        resolve_downscale_root_parameters[UINT(ResolveDownscaleRootParameter::kSource)];
    source_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    source_parameter.DescriptorTable.NumDescriptorRanges = 1;
    source_parameter.DescriptorTable.pDescriptorRanges = &resolve_downscale_source_range;
    source_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_DESCRIPTOR_RANGE resolve_downscale_destination_range;
  resolve_downscale_destination_range.RangeType = D3D12_DESCRIPTOR_RANGE_TYPE_UAV;
  resolve_downscale_destination_range.NumDescriptors = 1;
  resolve_downscale_destination_range.BaseShaderRegister = 0;
  resolve_downscale_destination_range.RegisterSpace = 0;
  resolve_downscale_destination_range.OffsetInDescriptorsFromTableStart = 0;
  {
    D3D12_ROOT_PARAMETER& destination_parameter =
        resolve_downscale_root_parameters[UINT(ResolveDownscaleRootParameter::kDestination)];
    destination_parameter.ParameterType = D3D12_ROOT_PARAMETER_TYPE_DESCRIPTOR_TABLE;
    destination_parameter.DescriptorTable.NumDescriptorRanges = 1;
    destination_parameter.DescriptorTable.pDescriptorRanges = &resolve_downscale_destination_range;
    destination_parameter.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  }
  D3D12_ROOT_SIGNATURE_DESC resolve_downscale_root_signature_desc;
  resolve_downscale_root_signature_desc.NumParameters = UINT(ResolveDownscaleRootParameter::kCount);
  resolve_downscale_root_signature_desc.pParameters = resolve_downscale_root_parameters;
  resolve_downscale_root_signature_desc.NumStaticSamplers = 0;
  resolve_downscale_root_signature_desc.pStaticSamplers = nullptr;
  resolve_downscale_root_signature_desc.Flags = D3D12_ROOT_SIGNATURE_FLAG_NONE;
  *(resolve_downscale_root_signature_.ReleaseAndGetAddressOf()) =
      ui::d3d12::util::CreateRootSignature(provider, resolve_downscale_root_signature_desc);
  if (resolve_downscale_root_signature_) {
    *(resolve_downscale_pipeline_.ReleaseAndGetAddressOf()) =
        ui::d3d12::util::CreateComputePipeline(device, shaders::resolve_downscale_cs,
                                               sizeof(shaders::resolve_downscale_cs),
                                               resolve_downscale_root_signature_.Get());
  }
  if (!resolve_downscale_root_signature_ || !resolve_downscale_pipeline_) {
    resolve_downscale_pipeline_.Reset();
    resolve_downscale_root_signature_.Reset();
    REXGPU_WARN("Failed to initialize D3D12 resolve-downscale readback pipeline");
  }

  if (bindless_resources_used_) {
    // Create the system bindless descriptors once all resources are
    // initialized.
    // kNullRawSRV.
    ui::d3d12::util::CreateBufferRawSRV(
        device,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kNullRawSRV)),
        nullptr, 0);
    // kNullRawUAV.
    ui::d3d12::util::CreateBufferRawUAV(
        device,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kNullRawUAV)),
        nullptr, 0);
    // kNullTexture2DArray.
    D3D12_SHADER_RESOURCE_VIEW_DESC null_srv_desc;
    null_srv_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    null_srv_desc.Shader4ComponentMapping = D3D12_ENCODE_SHADER_4_COMPONENT_MAPPING(
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0,
        D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0, D3D12_SHADER_COMPONENT_MAPPING_FORCE_VALUE_0);
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
    null_srv_desc.Texture2DArray.MostDetailedMip = 0;
    null_srv_desc.Texture2DArray.MipLevels = 1;
    null_srv_desc.Texture2DArray.FirstArraySlice = 0;
    null_srv_desc.Texture2DArray.ArraySize = 1;
    null_srv_desc.Texture2DArray.PlaneSlice = 0;
    null_srv_desc.Texture2DArray.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kNullTexture2DArray)));
    // kNullTexture3D.
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
    null_srv_desc.Texture3D.MostDetailedMip = 0;
    null_srv_desc.Texture3D.MipLevels = 1;
    null_srv_desc.Texture3D.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kNullTexture3D)));
    // kNullTextureCube.
    null_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
    null_srv_desc.TextureCube.MostDetailedMip = 0;
    null_srv_desc.TextureCube.MipLevels = 1;
    null_srv_desc.TextureCube.ResourceMinLODClamp = 0.0f;
    device->CreateShaderResourceView(
        nullptr, &null_srv_desc,
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kNullTextureCube)));
    // kSharedMemoryRawSRV.
    shared_memory_->WriteRawSRVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, uint32_t(SystemBindlessView::kSharedMemoryRawSRV)));
    // kSharedMemoryR32UintSRV.
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kSharedMemoryR32UintSRV)),
        2);
    // kSharedMemoryR32G32UintSRV.
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kSharedMemoryR32G32UintSRV)),
        3);
    // kSharedMemoryR32G32B32A32UintSRV.
    shared_memory_->WriteUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kSharedMemoryR32G32B32A32UintSRV)),
        4);
    // kSharedMemoryRawUAV.
    shared_memory_->WriteRawUAVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, uint32_t(SystemBindlessView::kSharedMemoryRawUAV)));
    // kSharedMemoryR32UintUAV.
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kSharedMemoryR32UintUAV)),
        2);
    // kSharedMemoryR32G32UintUAV.
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kSharedMemoryR32G32UintUAV)),
        3);
    // kSharedMemoryR32G32B32A32UintUAV.
    shared_memory_->WriteUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(
            view_bindless_heap_cpu_start_,
            uint32_t(SystemBindlessView::kSharedMemoryR32G32B32A32UintUAV)),
        4);
    // kEdramRawSRV.
    render_target_cache_->WriteEdramRawSRVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, uint32_t(SystemBindlessView::kEdramRawSRV)));
    // kEdramR32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32UintSRV)),
        2);
    // kEdramR32G32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32G32UintSRV)),
        3);
    // kEdramR32G32B32A32UintSRV.
    render_target_cache_->WriteEdramUintPow2SRVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32G32B32A32UintSRV)),
        4);
    // kEdramRawUAV.
    render_target_cache_->WriteEdramRawUAVDescriptor(provider.OffsetViewDescriptor(
        view_bindless_heap_cpu_start_, uint32_t(SystemBindlessView::kEdramRawUAV)));
    // kEdramR32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32UintUAV)),
        2);
    // kEdramR32G32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32G32UintUAV)),
        3);
    // kEdramR32G32B32A32UintUAV.
    render_target_cache_->WriteEdramUintPow2UAVDescriptor(
        provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                      uint32_t(SystemBindlessView::kEdramR32G32B32A32UintUAV)),
        4);
    // kGammaRampTableSRV.
    WriteGammaRampSRV(
        false, provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                             uint32_t(SystemBindlessView::kGammaRampTableSRV)));
    // kGammaRampPWLSRV.
    WriteGammaRampSRV(
        true, provider.OffsetViewDescriptor(view_bindless_heap_cpu_start_,
                                            uint32_t(SystemBindlessView::kGammaRampPWLSRV)));
  }

  pix_capture_requested_.store(false, std::memory_order_relaxed);
  pix_capturing_ = false;
  occlusion_query_resources_available_ = InitializeOcclusionQueryResources();

  // Just not to expose uninitialized memory.
  std::memset(&system_constants_, 0, sizeof(system_constants_));

  // M11-007c: rex::gpu::ReadbackSyncQueryRange / ReadbackSyncEnsureRange.
  readback_pending_.Clear();
  readback_pending_.SetNextSubmission(submission_current_);
  readback_fenced_completed_seen_ = 0;
  readback_range_bridge_ = std::make_unique<ReadbackRangeBridge>(*this);
  rex::gpu::SetReadbackRangeProvider(readback_range_bridge_.get());

  // M11 l96: the cost of the clock sources on this system (MCLA_CLOCK).
  LogCpClockBench();

  // M11 l119: the protection fault round trip on this system, once per
  // process (MCLA_FAULT_PROBE; a private scratch page and the probe's own
  // first-in-chain vectored handler; guest memory is never touched).
  if (REXCVAR_GET(mcla_fault_probe)) {
    static std::atomic<bool> fault_probe_done{false};
    if (!fault_probe_done.exchange(true)) {
      REXGPU_INFO("MCLA_FAULT_PROBE v=1 {}", rex::memory::watch_census::RunFaultProbe(2000));
    }
  }

  return true;
}

void D3D12CommandProcessor::EmitRenderAuditSummary(const char* phase) {
  if (!render_audit_enabled_ ||
      render_audit_summary_emitted_.exchange(true, std::memory_order_acq_rel)) {
    return;
  }
  render_audit_enabled_ = false;
  REXGPU_INFO(
      "XENOS_AUDIT_CP_SUMMARY v=1 phase={} draw_issued={} draw_indexed={} draw_nonindexed={} "
      "pso_pending_skip={} pso_failed_skip={} depth_test={} depth_write={} stencil={} "
      "depth_bound={} depth_without_bound={} bind_records={} bind_overflow={} msaa1={} msaa2={} "
      "msaa4={} gamma_table_dispatch={} gamma_pwl_dispatch={} gamma_identity_dispatch={} "
      "gamma_nonidentity_dispatch={} gamma_table_writes={} gamma_pwl_writes={} gamma_uploads={} "
      "gamma_records={} gamma_overflow={} refresh_fail={}",
      phase, render_audit_draw_issued_, render_audit_draw_indexed_, render_audit_draw_nonindexed_,
      render_audit_pso_pending_skip_, render_audit_pso_failed_skip_, render_audit_depth_test_,
      render_audit_depth_write_, render_audit_stencil_, render_audit_depth_bound_,
      render_audit_depth_without_bound_, render_audit_bind_record_count_,
      render_audit_bind_overflow_, render_audit_msaa_[0], render_audit_msaa_[1],
      render_audit_msaa_[2], render_audit_gamma_table_dispatch_, render_audit_gamma_pwl_dispatch_,
      render_audit_gamma_identity_dispatch_, render_audit_gamma_nonidentity_dispatch_,
      render_audit_gamma_table_writes_, render_audit_gamma_pwl_writes_, render_audit_gamma_uploads_,
      render_audit_gamma_record_count_, render_audit_gamma_overflow_, render_audit_refresh_fail_);
}

void D3D12CommandProcessor::ShutdownContext() {
  // M11-007c: no caller may enter the bridge once the fences and slots go.
  if (readback_range_bridge_) {
    rex::gpu::SetReadbackRangeProvider(nullptr);
    readback_range_bridge_.reset();
  }
  readback_pending_.Clear();
  FreezeWatchdogStop();
  // M11 l96: the memo points at shaders of the pipeline cache destroyed below.
  shader_load_memo_.Clear();
  PerfSplitShutdown();
  AwaitAllQueueOperationsCompletion();
  // M11-007e: the GPU is idle; store whatever is left (also after a failed
  // wait, so no guest fence is left unwritten).
  FlushDeferredFenceWrites(UINT64_MAX, false);
  fence_defer_queue_.Clear();
  deferred_memory_writes_pending_ = false;
  for (uint32_t slot = 0; slot < kQueueFrames; ++slot) {
    ConsumePerformanceTimestamp(slot);
  }
  ShutdownPerformanceTelemetry();
  ShutdownReadbackGpuTimers();
  GpuCatShutdown();
  InvalidateAllVertexBufferResidency();
  ShutdownOcclusionQueryResources();

  ui::d3d12::util::ReleaseAndNull(readback_buffer_);
  readback_buffer_size_ = 0;
  readback_pending_.Clear();
  for (auto& resolve_readback_pair : readback_buffers_) {
    auto& readback = resolve_readback_pair.second;
    for (uint32_t i = 0; i < 2; ++i) {
      if (readback.buffers[i]) {
        if (readback.mapped_data[i]) {
          readback.buffers[i]->Unmap(0, nullptr);
          readback.mapped_data[i] = nullptr;
        }
        readback.buffers[i]->Release();
        readback.buffers[i] = nullptr;
      }
      readback.sizes[i] = 0;
      readback.submission_written[i] = 0;
      readback.written_size[i] = 0;
    }
  }
  readback_buffers_.clear();
  readback_sync_steady_sticky_.Clear();
  readback_sync_steady_cap_.Reset();
  for (auto& memexport_readback_pair : memexport_readback_buffers_) {
    auto& readback = memexport_readback_pair.second;
    for (uint32_t i = 0; i < 2; ++i) {
      if (readback.buffers[i]) {
        if (readback.mapped_data[i]) {
          readback.buffers[i]->Unmap(0, nullptr);
          readback.mapped_data[i] = nullptr;
        }
        readback.buffers[i]->Release();
        readback.buffers[i] = nullptr;
      }
      readback.sizes[i] = 0;
      readback.submission_written[i] = 0;
      readback.written_size[i] = 0;
    }
  }
  memexport_readback_buffers_.clear();

  ui::d3d12::util::ReleaseAndNull(scratch_buffer_);
  scratch_buffer_size_ = 0;
  resolve_downscale_buffer_size_ = 0;
  resolve_downscale_buffer_.Reset();

  for (const std::pair<uint64_t, ID3D12Resource*>& resource_for_deletion :
       resources_for_deletion_) {
    resource_for_deletion.second->Release();
  }
  resources_for_deletion_.clear();

  fxaa_source_texture_submission_ = 0;
  fxaa_source_texture_.Reset();

  fxaa_extreme_pipeline_.Reset();
  fxaa_pipeline_.Reset();
  fxaa_root_signature_.Reset();
  resolve_downscale_pipeline_.Reset();
  resolve_downscale_root_signature_.Reset();

  apply_gamma_pwl_fxaa_luma_pipeline_.Reset();
  apply_gamma_pwl_pipeline_.Reset();
  apply_gamma_table_fxaa_luma_pipeline_.Reset();
  apply_gamma_table_pipeline_.Reset();
  apply_gamma_root_signature_.Reset();

  // Unmapping will be done implicitly by the destruction.
  gamma_ramp_upload_buffer_mapping_ = nullptr;
  gamma_ramp_upload_buffer_.Reset();
  gamma_ramp_buffer_.Reset();

  texture_cache_.reset();

  pipeline_cache_.reset();

  EmitRenderAuditSummary("shutdown");

  primitive_processor_.reset();

  // Shut down binding - bindless descriptors may be owned by subsystems like
  // the texture cache.

  // Root signatures are used by pipelines, thus freed after the pipelines.
  ui::d3d12::util::ReleaseAndNull(root_signature_bindless_ds_);
  ui::d3d12::util::ReleaseAndNull(root_signature_bindless_vs_);
  for (auto it : root_signatures_bindful_) {
    it.second->Release();
  }
  root_signatures_bindful_.clear();

  if (bindless_resources_used_) {
    texture_cache_bindless_sampler_map_.clear();
    for (const auto& sampler_bindless_heap_overflowed : sampler_bindless_heaps_overflowed_) {
      sampler_bindless_heap_overflowed.first->Release();
    }
    sampler_bindless_heaps_overflowed_.clear();
    sampler_bindless_heap_allocated_ = 0;
    ui::d3d12::util::ReleaseAndNull(sampler_bindless_heap_current_);
    view_bindless_one_use_descriptors_.clear();
    view_bindless_heap_free_.clear();
    ui::d3d12::util::ReleaseAndNull(view_bindless_heap_);
  } else {
    sampler_bindful_heap_pool_.reset();
    view_bindful_heap_pool_.reset();
  }
  constant_buffer_pool_.reset();

  render_target_cache_.reset();

  shared_memory_.reset();

  deferred_command_list_.Reset();
  ui::d3d12::util::ReleaseAndNull(command_list_1_);
  ui::d3d12::util::ReleaseAndNull(command_list_);
  ClearCommandAllocatorCache();

  frame_open_ = false;
  frame_current_ = 1;
  frame_completed_ = 0;
  std::memset(closed_frame_submissions_, 0, sizeof(closed_frame_submissions_));

  // First release the fences since they may reference fence_completion_event_.

  queue_operations_done_since_submission_signal_ = false;
  queue_operations_since_submission_fence_last_ = 0;
  ui::d3d12::util::ReleaseAndNull(queue_operations_since_submission_fence_);

  ui::d3d12::util::ReleaseAndNull(submission_fence_);
  submission_open_ = false;
  submission_current_ = 1;
  submission_completed_ = 0;

  if (fence_completion_event_) {
    CloseHandle(fence_completion_event_);
    fence_completion_event_ = nullptr;
  }
  if (readback_steady_wait_event_) {
    CloseHandle(readback_steady_wait_event_);
    readback_steady_wait_event_ = nullptr;
  }
  if (fence_defer_event_) {
    CloseHandle(fence_defer_event_);
    fence_defer_event_ = nullptr;
  }

  device_removed_ = false;

  CommandProcessor::ShutdownContext();
}

void D3D12CommandProcessor::WriteRegister(uint32_t index, uint32_t value) {
  // The stored value before the base class stores the new one.
  const uint32_t old_value =
      index < RegisterFile::kRegisterCount ? register_file_->values[index] : 0;
  // M11-016: whether a fetch-constant write leaves the stored value unchanged.
  const bool unchanged = index >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
                         index <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5 && old_value == value;
  // M11 l100 cp_reg_write_skip_verify: this write is one the skip would have
  // skipped; it must change nothing but the constant buffers' out-of-date
  // state (proved at the upload by the shadow, which it does not mark).
  const bool would_skip = register_write_would_skip_;
  const bool shadow = reg_skip_verify_ && !would_skip;
  const uint32_t side_before = would_skip ? L100SideState() : 0;
  CommandProcessor::WriteRegister(index, value);
  // M11 l96 draw identity census.
  draw_identity_.dirty.NoteWrite(index, old_value, value);

  if (index >= XE_GPU_REG_SHADER_CONSTANT_000_X && index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
    // M11 l96 census.
    ++packet_counters_.alu_dw_written;
    if (old_value == value) {
      ++packet_counters_.alu_dw_unchanged;
    }
    if (frame_open_) {
      uint32_t float_constant_index = (index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
      if (float_constant_index >= 256) {
        float_constant_index -= 256;
        if (current_float_constant_map_pixel_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          cbuffer_binding_float_pixel_.up_to_date = false;
          if (shadow) {
            cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kFloatPixel));
          }
        }
      } else {
        if (current_float_constant_map_vertex_[float_constant_index >> 6] &
            (1ull << (float_constant_index & 63))) {
          cbuffer_binding_float_vertex_.up_to_date = false;
          if (shadow) {
            cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kFloatVertex));
          }
        }
      }
    }
  } else if (index >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 &&
             index <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31) {
    cbuffer_binding_bool_loop_.up_to_date = false;
    if (shadow) {
      cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kBoolLoop));
    }
  } else if (index >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
             index <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) {
    if (fetch_identity_cache_) {
      ++fetch_identity_counters_.fetch_dw_written;
      if (unchanged) {
        ++fetch_identity_counters_.fetch_dw_unchanged;
        return;
      }
    }
    const uint32_t fetch_dword = index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0;
    InvalidateFetchDwords(fetch_dword, fetch_dword);
  }
  if (would_skip && (register_file_->values[index] != value || L100SideState() != side_before)) {
    ++l100_counters_.reg_side_mismatch;
  }
}

uint32_t D3D12CommandProcessor::L100SideState() const {
  // Everything a skippable register's write path could touch besides its
  // own value and the float / bool-loop constant buffers.
  return uint32_t(cbuffer_binding_system_.up_to_date) |
         (uint32_t(cbuffer_binding_fetch_.up_to_date) << 1) |
         (uint32_t(cbuffer_binding_descriptor_indices_vertex_.up_to_date) << 2) |
         (uint32_t(cbuffer_binding_descriptor_indices_pixel_.up_to_date) << 3) |
         (uint32_t(gamma_ramp_256_entry_table_up_to_date_) << 4) |
         (uint32_t(gamma_ramp_pwl_up_to_date_) << 5) | (uint32_t(frame_open_) << 6) |
         (current_graphics_root_up_to_date_ << 8);
}

size_t D3D12CommandProcessor::GatherFloatConstantsForVerify(const Shader::ConstantRegisterMap& map,
                                                            uint32_t first_register) {
  const RegisterFile& regs = *register_file_;
  uint8_t* out = cb_verify_scratch_.data();
  size_t size = 0;
  for (uint32_t i = 0; i < 4; ++i) {
    uint64_t entry = map.float_bitmap[i];
    uint32_t constant_index;
    while (rex::bit_scan_forward(entry, &constant_index)) {
      entry &= ~(1ull << constant_index);
      if (size + 4 * sizeof(float) > cb_verify_scratch_.size()) {
        return size;
      }
      std::memcpy(out + size, &regs[first_register + (i << 8) + (constant_index << 2)],
                  4 * sizeof(float));
      size += 4 * sizeof(float);
    }
  }
  return size;
}

CpL100Counters D3D12CommandProcessor::L100Snapshot() const {
  CpL100Counters s = l100_counters_;
  s.regs_skipped = register_skip_count_;
  s.const_dw_skipped += register_skip_const_count_;
  s.reg_would_skip = register_would_skip_count_;
  return s;
}

// ---------------------------------------------------------------------------
// M11 l101: texture memo options, render-target Update memo, MCLA_DIP
// ---------------------------------------------------------------------------

void D3D12CommandProcessor::LatchL101Options() {
  TexMemoOptions tex;
  tex.enabled = fetch_identity_cache_;
  tex.v2 = REXCVAR_GET(d3d12_fetch_identity_v2);
  tex.verify = fetch_identity_cache_ && REXCVAR_GET(d3d12_fetch_identity_verify);
  if (!tex_memo_latched_ || tex.enabled != tex_memo_options_.enabled ||
      tex.v2 != tex_memo_options_.v2 || tex.verify != tex_memo_options_.verify) {
    tex_memo_latched_ = true;
    REXGPU_INFO("{}", FormatTexMemoConfigLine(tex, frame_current_));
  }
  tex_memo_options_ = tex;
  if (texture_cache_) {
    texture_cache_->SetFetchIdentityV2(tex.v2);
  }
  RtMemoOptions rt;
  RtMemo2Options rt2;
  // MCLA-R l123: the second level keeps base bit 11 in the extended EDRAM
  // (rt_memo2.h keep_base_bit_11), so it is no longer forced off there (l122
  // projected bases to 11 bits and forced it off).
  rt2.memo2 = REXCVAR_GET(d3d12_rt_update_memo2);
  // M11 l118: the second level implies the l101 memo.
  rt.memo = REXCVAR_GET(d3d12_rt_update_memo) || REXCVAR_GET(d3d12_rt_update_memo2);
  rt.verify = REXCVAR_GET(d3d12_rt_update_memo_verify);
  rt2.census = rt2.memo2 || rt.verify;
  if (!rt_memo_latched_ || rt.memo != rt_memo_options_.memo ||
      rt.verify != rt_memo_options_.verify) {
    rt_memo_latched_ = true;
    rt_update_memo_.Invalidate();
    rt_census_last_valid_ = false;
    REXGPU_INFO("{}", FormatRtMemoConfigLine(rt, frame_current_));
  }
  rt_memo_options_ = rt;
  if (!rt_memo2_latched_ || rt2.memo2 != rt_memo2_options_.memo2 ||
      rt2.census != rt_memo2_options_.census) {
    rt_memo2_latched_ = true;
    // The memo holds projected or raw inputs: never compare across a switch.
    rt_update_memo_.Invalidate();
    rt_census_last_valid_ = false;
    REXGPU_INFO("{}", FormatRtMemo2ConfigLine(rt2, rt, frame_current_));
  }
  rt_memo2_options_ = rt2;
  // M11 l118: the vertex-slot skip validation.
  const bool vb_validate = REXCVAR_GET(d3d12_vb_skip_validate);
  if (!vb_validate_latched_ || vb_validate != vb_validate_) {
    vb_validate_latched_ = true;
    REXGPU_INFO("{}", FormatVbConfigLine(vb_validate, frame_current_));
  }
  vb_validate_ = vb_validate;
}

void D3D12CommandProcessor::NoteVbStale(uint32_t slot, uint32_t address_dwords,
                                        uint32_t size_dwords, VbSkipKind kind) {
  if (vb_stale_lines_ >= kVbStaleLinesPerSession) {
    return;
  }
  ++vb_stale_lines_;
  REXGPU_INFO("{}", FormatVbStaleLine(slot, address_dwords << 2, size_dwords << 2, kind,
                                      vb_validate_, frame_current_, vb_draw_seq_));
}

RtUpdateInputs D3D12CommandProcessor::GatherRtUpdateInputs(
    bool is_rasterization_done, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask, const Shader& vertex_shader) const {
  // Every value RenderTargetCache::Update and DrawExtentEstimator::EstimateMaxY
  // read on the memoised path (see RtInput in cp_l101_levers.h).
  const RegisterFile& regs = *register_file_;
  RtUpdateInputs in;
  in[RtInput::kRasterizationDone] = uint32_t(is_rasterization_done);
  in[RtInput::kNormalizedDepthControl] = normalized_depth_control.value;
  in[RtInput::kNormalizedColorMask] = normalized_color_mask;
  in[RtInput::kMrtClampToMin] = uint32_t(REXCVAR_GET(mrt_edram_used_range_clamp_to_min));
  in[RtInput::kRbSurfaceInfo] = regs[XE_GPU_REG_RB_SURFACE_INFO];
  in[RtInput::kRbDepthInfo] = regs[XE_GPU_REG_RB_DEPTH_INFO];
  in[RtInput::kRbColorInfo0] = regs[XE_GPU_REG_RB_COLOR_INFO];
  in[RtInput::kRbColorInfo1] = regs[XE_GPU_REG_RB_COLOR1_INFO];
  in[RtInput::kRbColorInfo2] = regs[XE_GPU_REG_RB_COLOR2_INFO];
  in[RtInput::kRbColorInfo3] = regs[XE_GPU_REG_RB_COLOR3_INFO];
  in[RtInput::kPaScWindowOffset] = regs[XE_GPU_REG_PA_SC_WINDOW_OFFSET];
  in[RtInput::kPaScWindowScissorTl] = regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_TL];
  in[RtInput::kPaScWindowScissorBr] = regs[XE_GPU_REG_PA_SC_WINDOW_SCISSOR_BR];
  in[RtInput::kPaScScreenScissorBr] = regs[XE_GPU_REG_PA_SC_SCREEN_SCISSOR_BR];
  in[RtInput::kPaClClipCntl] = regs[XE_GPU_REG_PA_CL_CLIP_CNTL];
  in[RtInput::kPaClVteCntl] = regs[XE_GPU_REG_PA_CL_VTE_CNTL];
  in[RtInput::kPaSuScModeCntl] = regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL];
  in[RtInput::kPaSuVtxCntl] = regs[XE_GPU_REG_PA_SU_VTX_CNTL];
  in[RtInput::kPaClVportYScale] = regs[XE_GPU_REG_PA_CL_VPORT_YSCALE];
  in[RtInput::kPaClVportYOffset] = regs[XE_GPU_REG_PA_CL_VPORT_YOFFSET];
  in.vertex_shader = uint64_t(reinterpret_cast<uintptr_t>(&vertex_shader));
  return in;
}

RtUpdateContext D3D12CommandProcessor::RtUpdateContextNow() const {
  RtUpdateContext ctx;
  ctx.host_render_targets =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets;
  ctx.cpu_vertex_extent = register_file_->Get<reg::PA_CL_CLIP_CNTL>().clip_disable != 0;
  ctx.epoch = render_target_cache_->update_epoch();
  ctx.copy_epoch = draw_fast_copy_epoch_;
  ctx.submission = submission_current_;
  ctx.frame = frame_current_;
  return ctx;
}

RtUpdateState D3D12CommandProcessor::RtUpdateStateNow() const {
  RtUpdateState s;
  s.bound_bits = render_target_cache_->GetLastUpdateBoundRenderTargets(s.formats.data());
  s.key = render_target_cache_->LastUpdateRenderTargetKey();
  render_target_cache_->GetLastUpdateUsedRenderTargetIds(s.used.data());
  s.transfers_empty = render_target_cache_->LastUpdateTransfersEmpty();
  s.commands = deferred_command_list_.commands_written();
  s.barriers = barriers_.size();
  return s;
}

bool D3D12CommandProcessor::UpdateRenderTargetsMemo(bool is_rasterization_done,
                                                    reg::RB_DEPTHCONTROL normalized_depth_control,
                                                    uint32_t normalized_color_mask,
                                                    const Shader& vertex_shader) {
  const RtMemoOptions options = rt_memo_options_;
  if (!options.memo && !options.verify) {
    return render_target_cache_->Update(is_rasterization_done, normalized_depth_control,
                                        normalized_color_mask, vertex_shader);
  }
  const RtUpdateInputs raw = GatherRtUpdateInputs(is_rasterization_done, normalized_depth_control,
                                                  normalized_color_mask, vertex_shader);
  // M11 l118: the census against the last recorded Update (raw inputs), and
  // the second level compares the projected inputs (rt_memo2.h).
  const RtMemo2Options options2 = rt_memo2_options_;
  if (options2.census && rt_census_last_valid_) {
    CountRtInputCensus(rt_census_last_, raw, rt_census_counters_,
                       render_target_cache_->IsEdramExtended());
  }
  // MCLA-R l123: with the 12-bit bases of the extended EDRAM.
  const RtUpdateInputs in =
      options2.memo2 ? ProjectRtUpdateInputs(raw, render_target_cache_->IsEdramExtended()) : raw;
  const bool hit = rt_update_memo_.Decide(in, RtUpdateContextNow(), rt_memo_counters_);
  if (hit && !options.verify) {
    // Update would be a no-op (cp_l101_levers.h, section 2).
    // M11 l108: no transfers, so nothing to elide (MCLA_XFER_ELIDE memo=).
    render_target_cache_->NoteElideMemoHit();
    return true;
  }
  RtUpdateState before;
  if (hit) {
    before = RtUpdateStateNow();
  }
  const bool ok = render_target_cache_->Update(is_rasterization_done, normalized_depth_control,
                                               normalized_color_mask, vertex_shader);
  if (hit) {
    ++rt_memo_counters_.verified;
    const auto mismatch = CompareRtUpdateStates(ok, before, RtUpdateStateNow());
    for (size_t i = 0; i < kRtMemoMismatchCount; ++i) {
      rt_memo_counters_.mismatch[i] += mismatch[i] ? 1 : 0;
    }
  }
  if (!ok) {
    rt_update_memo_.Invalidate();
    rt_census_last_valid_ = false;
    return false;
  }
  rt_update_memo_.Record(in, RtUpdateContextNow(),
                         render_target_cache_->LastUpdateTransfersEmpty());
  rt_census_last_ = raw;
  rt_census_last_valid_ = rt_update_memo_.valid();
  return true;
}

void D3D12CommandProcessor::DipFrameEnd(uint64_t interval_us, uint64_t draws,
                                        const rex::perf::HitchCounters& current) {
  if (!dip_have_start_) {
    dip_second_start_ = current;
    dip_have_start_ = true;
    dip_accumulator_.Reset();
    return;
  }
  if (!dip_accumulator_.AddFrame(interval_us, draws, play_result_.state)) {
    return;
  }
  const rex::perf::DipAccumulator::Second second = dip_accumulator_.Take();
  rex::perf::HitchFrameInputs in;
  in.frame = frame_current_;
  in.interval_us = second.elapsed_us;
  const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                       std::chrono::steady_clock::now().time_since_epoch())
                                       .count());
  in.tsc_mhz =
      rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_calibration_tsc_, now_ns - tsc_calibration_ns_);
  in.draws = second.draws;
  in.split = perf_split_active_ != nullptr;
  const rex::perf::DipSecondStats stats = rex::perf::ComputeDipSecond(
      rex::perf::ComputeHitchFrame(dip_second_start_, current, in), second);
  dip_second_start_ = current;
  const rex::perf::DipStep step = dip_detector_.OnSecond(stats);
  if (step.write_second_line) {
    REXGPU_INFO("{}", rex::perf::FormatDipSecondLine(step, stats, frame_current_));
  }
  if (step.kind == rex::perf::DipStep::Kind::kClose) {
    REXGPU_INFO("{}", rex::perf::FormatDipSummaryLine(step.summary, frame_current_));
  }
}

void D3D12CommandProcessor::LatchL100Options() {
  const bool reg_skip = REXCVAR_GET(cp_reg_write_skip_unchanged);
  const bool reg_verify = REXCVAR_GET(cp_reg_write_skip_verify);
  const bool draw_verify = REXCVAR_GET(cp_draw_const_only_verify);
  if (!l100_latched_ || reg_skip != reg_skip_ || reg_verify != reg_skip_verify_ ||
      draw_verify != draw_fast_verify_) {
    if (reg_verify && !reg_skip_verify_) {
      cb_skip_verifier_->MarkAllStale();
    }
    if (draw_verify && !draw_fast_verify_) {
      draw_fast_verifier_.Reset();
    }
    l100_latched_ = true;
    CpL100Options options;
    options.reg_skip = reg_skip;
    options.reg_skip_verify = reg_verify;
    options.draw_fast_verify = draw_verify;
    REXGPU_INFO("{}", FormatCpL100ConfigLine(options, frame_current_));
  }
  reg_skip_ = reg_skip;
  reg_skip_verify_ = reg_verify;
  draw_fast_verify_ = draw_verify;
  register_skip_verify_ = reg_verify;
  if (reg_skip || reg_verify) {
    // The per-register path logs writes to registers unknown to the register
    // table at debug level; while that log is enabled they are not skipped.
    auto is_known = [](uint32_t i) { return RegisterFile::GetRegisterInfo(i) != nullptr; };
    static const RegisterSkipTable table(false, is_known);
    static const RegisterSkipTable table_logged(true, is_known);
    auto* gpu_logger = ::rex::GetLoggerRaw(::rex::log::gpu());
    const bool unknown_logged = gpu_logger && gpu_logger->should_log(spdlog::level::debug);
    register_skip_table_ = (unknown_logged ? table_logged : table).data();
  } else {
    register_skip_table_ = nullptr;
  }
}

void D3D12CommandProcessor::InvalidateFetchDwords(uint32_t first_fetch_dword,
                                                  uint32_t last_fetch_dword) {
  cbuffer_binding_fetch_.up_to_date = false;
  // M11 l117 L1: the vertex fetch slots changed since the last upload.
  if (l117_options_.cb_reuse || l117_options_.cb_reuse_verify) {
    fetch_cb_tracker_.NoteChanged(first_fetch_dword, last_fetch_dword);
  }
  // M11 l100 cp_draw_const_only_verify: texture / vertex bindings may change.
  draw_fast_fetch_changed_ = true;
  if (texture_cache_) {
    texture_cache_->TextureFetchConstantsWritten(first_fetch_dword / 6, last_fetch_dword / 6);
  }
  InvalidateVertexBufferResidencyRange(first_fetch_dword / 2, last_fetch_dword / 2);
}

void D3D12CommandProcessor::LatchFetchIdentityOptions() {
  fetch_identity_cache_ = REXCVAR_GET(d3d12_fetch_identity_cache);
  bulk_register_writes_ = REXCVAR_GET(cp_bulk_register_writes);
  LatchL100Options();
  // M11 l96 lever 1 (one MCLA_CP_LEVER line at setup and at every change).
  {
    const uint32_t fence_poll_interval =
        uint32_t(std::max(REXCVAR_GET(cp_fence_poll_interval), int32_t(0)));
    const bool draw_packet_tsc = REXCVAR_GET(cp_draw_packet_tsc);
    const bool memo = REXCVAR_GET(shader_im_load_memo);
    const bool memo_verify = REXCVAR_GET(shader_im_load_memo_verify);
    const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                         std::chrono::steady_clock::now().time_since_epoch())
                                         .count());
    const double tsc_mhz = rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_calibration_tsc_,
                                             now_ns - tsc_calibration_ns_);
    if (!cp_lever_latched_ || fence_poll_interval != fence_poll_gate_.interval() ||
        draw_packet_tsc != draw_packet_tsc_ || memo != shader_load_memo_on_ ||
        memo_verify != shader_load_memo_verify_) {
      if (memo && !shader_load_memo_on_) {
        shader_load_memo_.Clear();
      }
      if (!cp_lever_latched_ || fence_poll_interval != fence_poll_gate_.interval()) {
        fence_poll_gate_.Configure(fence_poll_interval, FencePollMaxTicks(tsc_mhz));
      }
      cp_lever_latched_ = true;
      REXGPU_INFO(
          "MCLA_CP_LEVER v=1 fence_poll_interval={} fence_poll_max_us={} draw_packet_tsc={} "
          "im_memo={} im_memo_verify={} frame={}",
          fence_poll_interval, kFencePollMaxUs, int(draw_packet_tsc), int(memo), int(memo_verify),
          frame_current_);
    }
    fence_poll_gate_.SetMaxTicks(FencePollMaxTicks(tsc_mhz));
    draw_packet_tsc_ = draw_packet_tsc;
    shader_load_memo_on_ = memo;
    shader_load_memo_verify_ = memo_verify;
  }
  if (texture_cache_) {
    texture_cache_->SetFetchIdentityOptions(fetch_identity_cache_,
                                            REXCVAR_GET(d3d12_fetch_identity_verify));
  }
  // M11 l101: the texture memo v2 and the render-target Update memo.
  LatchL101Options();
  // M11 l117: constant buffer reuse, index buffer view cache, narrow texture
  // binding reset.
  LatchL117Options();
}

void D3D12CommandProcessor::LatchL117Options() {
  CpL117Options o;
  o.cb_reuse_verify = REXCVAR_GET(d3d12_cb_reuse_verify);
  o.cb_reuse = REXCVAR_GET(d3d12_cb_reuse) && !o.cb_reuse_verify;
  o.ib_cache_verify = REXCVAR_GET(d3d12_ib_view_cache_verify);
  o.ib_cache = REXCVAR_GET(d3d12_ib_view_cache) && !o.ib_cache_verify;
  o.tex_narrow_verify = REXCVAR_GET(d3d12_tex_outdated_narrow_verify);
  o.tex_narrow = REXCVAR_GET(d3d12_tex_outdated_narrow) && !o.tex_narrow_verify;
  const bool changed = !l117_latched_ || o.cb_reuse != l117_options_.cb_reuse ||
                       o.cb_reuse_verify != l117_options_.cb_reuse_verify ||
                       o.ib_cache != l117_options_.ib_cache ||
                       o.ib_cache_verify != l117_options_.ib_cache_verify ||
                       o.tex_narrow != l117_options_.tex_narrow ||
                       o.tex_narrow_verify != l117_options_.tex_narrow_verify;
  if (changed) {
    // Nothing of a previous configuration is reused: the memos, the fetch
    // tracker and the index buffer cache start empty.
    InvalidateL117ConstantMemo();
    ib_view_cache_.Reset();
    l117_latched_ = true;
    REXGPU_INFO("{}", FormatCpL117ConfigLine(o, frame_current_));
  }
  l117_options_ = o;
  if (texture_cache_) {
    texture_cache_->SetOutdatedNarrowL117(o.tex_narrow, o.tex_narrow_verify);
  }
}

void D3D12CommandProcessor::InvalidateL117ConstantMemo() {
  for (auto& memo : cb_memo_) {
    memo.Invalidate();
  }
  fetch_cb_tracker_.Invalidate();
}

bool D3D12CommandProcessor::CbL117TryReuse(CbL117Kind kind, const void* bytes, uint32_t size,
                                           uint64_t* hash_out, uint64_t* address_out) {
  const size_t k = size_t(kind);
  ++l117_counters_.cb_considered[k];
  const uint64_t hash = XXH3_64bits(bytes, size);
  *hash_out = hash;
  size_t way = 0;
  const CbMemoResult r = cb_memo_[k].Find(hash, size, frame_current_, &way);
  if (r != CbMemoResult::kHit) {
    ++l117_counters_.cb_refuse[size_t(r == CbMemoResult::kOldFrame ? CbL117Refuse::kFrame
                                                                   : CbL117Refuse::kNew)];
    return false;
  }
  ++l117_counters_.cb_would[k];
  if (l117_options_.cb_reuse_verify) {
    ++l117_counters_.cb_verified[k];
    const std::vector<uint8_t>& stored = cb_memo_bytes_[k][way];
    if (stored.size() != size || std::memcmp(stored.data(), bytes, size) != 0) {
      ++l117_counters_.cb_mismatch[k];
    }
    return false;
  }
  ++l117_counters_.cb_reused[k];
  *address_out = cb_memo_[k].entry(way).address;
  return true;
}

void D3D12CommandProcessor::CbL117StoreUpload(CbL117Kind kind, const void* bytes, uint32_t size,
                                              uint64_t hash, uint64_t address) {
  const size_t k = size_t(kind);
  const size_t way = cb_memo_[k].Store(hash, size, frame_current_, address);
  if (l117_options_.cb_reuse_verify) {
    std::vector<uint8_t>& stored = cb_memo_bytes_[k][way];
    stored.assign(static_cast<const uint8_t*>(bytes), static_cast<const uint8_t*>(bytes) + size);
  }
}

CpL117Counters D3D12CommandProcessor::L117Snapshot() const {
  CpL117Counters s = l117_counters_;
  if (texture_cache_) {
    s.tex = texture_cache_->tex_l117_counters();
  }
  return s;
}

void D3D12CommandProcessor::WriteRegistersFromMem(uint32_t start_index, uint32_t* base,
                                                  uint32_t num_registers) {
  if (!num_registers) {
    return;
  }
  uint32_t end_index = start_index + num_registers - 1;

  auto range_has_any_constant_usage = [](const uint64_t* usage_map, uint32_t first_constant,
                                         uint32_t last_constant) -> bool {
    if (first_constant > last_constant) {
      return false;
    }
    uint32_t first_word = first_constant >> 6;
    uint32_t last_word = last_constant >> 6;
    uint32_t first_bit = first_constant & 63;
    uint32_t last_bit = last_constant & 63;
    if (first_word == last_word) {
      uint32_t bit_count = last_bit - first_bit + 1;
      uint64_t mask = bit_count == 64 ? UINT64_MAX : ((UINT64_C(1) << bit_count) - 1) << first_bit;
      return (usage_map[first_word] & mask) != 0;
    }
    if (usage_map[first_word] & (UINT64_MAX << first_bit)) {
      return true;
    }
    for (uint32_t word = first_word + 1; word < last_word; ++word) {
      if (usage_map[word]) {
        return true;
      }
    }
    uint64_t last_mask = last_bit == 63 ? UINT64_MAX : ((UINT64_C(1) << (last_bit + 1)) - 1);
    return (usage_map[last_word] & last_mask) != 0;
  };

  // M11 l100: the float (ALU) constant buffer bits of the vertex / pixel
  // constants a register range touches that the current constant maps use.
  auto alu_range_bits = [&](uint32_t first_register, uint32_t last_register) -> uint32_t {
    uint32_t bits = 0;
    uint32_t first_float_constant = (first_register - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
    uint32_t last_float_constant = (last_register - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
    if (first_float_constant < 256) {
      uint32_t last_vertex_constant = std::min(last_float_constant, 255u);
      if (range_has_any_constant_usage(current_float_constant_map_vertex_, first_float_constant,
                                       last_vertex_constant)) {
        bits |= CbKindBit(CbKind::kFloatVertex);
      }
    }
    if (last_float_constant >= 256) {
      uint32_t first_pixel_constant = first_float_constant >= 256 ? first_float_constant - 256 : 0;
      uint32_t last_pixel_constant = last_float_constant - 256;
      if (range_has_any_constant_usage(current_float_constant_map_pixel_, first_pixel_constant,
                                       last_pixel_constant)) {
        bits |= CbKindBit(CbKind::kFloatPixel);
      }
    }
    return bits;
  };

  if ((reg_skip_ || reg_skip_verify_) && start_index >= XE_GPU_REG_SHADER_CONSTANT_000_X &&
      end_index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
    // M11 l100 cp_reg_write_skip_unchanged: a constant buffer is out of date
    // only if a dword that changed is used. With the verify the normal
    // (whole range) marking is kept and the shadow gets the skip's marking.
    const ConstantStoreResult stored =
        StoreConstantsCompare(register_file_->values + start_index, base, num_registers);
    packet_counters_.alu_dw_written += num_registers;
    packet_counters_.alu_dw_unchanged += stored.unchanged;
    draw_identity_.dirty.const_written = true;
    if (frame_open_) {
      const uint32_t changed_bits = stored.changed
                                        ? alu_range_bits(start_index + stored.first_changed,
                                                         start_index + stored.last_changed)
                                        : 0;
      uint32_t bits = changed_bits;
      if (reg_skip_verify_) {
        bits = alu_range_bits(start_index, end_index);
        cb_skip_verifier_->MarkStale(changed_bits);
      } else {
        l100_counters_.const_dw_skipped += stored.unchanged;
      }
      if (bits & CbKindBit(CbKind::kFloatVertex)) {
        cbuffer_binding_float_vertex_.up_to_date = false;
      }
      if (bits & CbKindBit(CbKind::kFloatPixel)) {
        cbuffer_binding_float_pixel_.up_to_date = false;
      }
    }
    return;
  }

  if ((reg_skip_ || reg_skip_verify_) && start_index >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 &&
      end_index <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31) {
    // M11 l100: the same for the bool / loop constant buffer.
    draw_identity_.dirty.const_written = true;
    const ConstantStoreResult stored =
        StoreConstantsCompare(register_file_->values + start_index, base, num_registers);
    if (reg_skip_verify_) {
      cbuffer_binding_bool_loop_.up_to_date = false;
      if (stored.changed) {
        cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kBoolLoop));
      }
    } else {
      l100_counters_.const_dw_skipped += stored.unchanged;
      if (stored.changed) {
        cbuffer_binding_bool_loop_.up_to_date = false;
      }
    }
    return;
  }

  if (start_index >= XE_GPU_REG_SHADER_CONSTANT_000_X &&
      end_index <= XE_GPU_REG_SHADER_CONSTANT_511_W) {
    // M11 l96 census: the same store as copy_and_swap, counting the dwords
    // whose value does not change.
    packet_counters_.alu_dw_written += num_registers;
    packet_counters_.alu_dw_unchanged +=
        StoreSwappedCountUnchanged(register_file_->values + start_index, base, num_registers);
    draw_identity_.dirty.const_written = true;
    if (frame_open_) {
      uint32_t first_float_constant = (start_index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
      uint32_t last_float_constant = (end_index - XE_GPU_REG_SHADER_CONSTANT_000_X) >> 2;
      if (first_float_constant < 256) {
        uint32_t last_vertex_constant = std::min(last_float_constant, 255u);
        if (range_has_any_constant_usage(current_float_constant_map_vertex_, first_float_constant,
                                         last_vertex_constant)) {
          cbuffer_binding_float_vertex_.up_to_date = false;
        }
      }
      if (last_float_constant >= 256) {
        uint32_t first_pixel_constant =
            first_float_constant >= 256 ? first_float_constant - 256 : 0;
        uint32_t last_pixel_constant = last_float_constant - 256;
        if (range_has_any_constant_usage(current_float_constant_map_pixel_, first_pixel_constant,
                                         last_pixel_constant)) {
          cbuffer_binding_float_pixel_.up_to_date = false;
        }
      }
    }
    return;
  }

  if (start_index >= XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031 &&
      end_index <= XE_GPU_REG_SHADER_CONSTANT_LOOP_31) {
    draw_identity_.dirty.const_written = true;
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    cbuffer_binding_bool_loop_.up_to_date = false;
    return;
  }

  if (start_index >= XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 &&
      end_index <= XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5) {
    draw_identity_.dirty.const_written = true;
    uint32_t first_fetch_dword = start_index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0;
    if (fetch_identity_cache_) {
      // M11-016: store and invalidate only the dwords whose value changes.
      const FetchDwordStoreResult stored =
          StoreFetchDwordsCompare(register_file_->values + start_index, base, num_registers);
      fetch_identity_counters_.fetch_dw_written += num_registers;
      fetch_identity_counters_.fetch_dw_unchanged += stored.unchanged;
      if (stored.changed) {
        InvalidateFetchDwords(first_fetch_dword + stored.first_changed,
                              first_fetch_dword + stored.last_changed);
      }
      return;
    }
    memory::copy_and_swap(register_file_->values + start_index, base, num_registers);
    InvalidateFetchDwords(first_fetch_dword, end_index - XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0);
    return;
  }

  if (bulk_register_writes_) {
    // M11 l82: the shader-constant blocks have a side effect here, so inside
    // a mixed range they take the per-register path like the base special
    // registers. Registers unknown to the register table are logged by the
    // per-register path at debug level, so while that log is enabled they
    // take it too.
    auto make_table = [](bool unknown_single) {
      return BulkRegisterWriteTable(
          {
              {XE_GPU_REG_SHADER_CONSTANT_000_X, XE_GPU_REG_SHADER_CONSTANT_511_W},
              {XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0, XE_GPU_REG_SHADER_CONSTANT_FETCH_31_5},
              {XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031, XE_GPU_REG_SHADER_CONSTANT_LOOP_31},
          },
          unknown_single);
    };
    static const BulkRegisterWriteTable bulk_table = make_table(false);
    static const BulkRegisterWriteTable bulk_table_logged = make_table(true);
    auto* gpu_logger = ::rex::GetLoggerRaw(::rex::log::gpu());
    const bool unknown_logged = gpu_logger && gpu_logger->should_log(spdlog::level::debug);
    // M11 l96 draw identity: the plain registers are stored without the
    // per-register path.
    NoteDrawStateRange(draw_identity_.dirty, register_file_->values, RegisterFile::kRegisterCount,
                       start_index, base, num_registers);
    WriteRegisterRunsBulk(
        register_file_->values, unknown_logged ? bulk_table_logged : bulk_table, start_index, base,
        num_registers,
        [this](uint32_t index, uint32_t value) { WriteRegisterSkipUnchanged(index, value); },
        bulk_register_counters_);
    return;
  }
  bulk_register_counters_.regs_single += num_registers;
  CommandProcessor::WriteRegistersFromMem(start_index, base, num_registers);
}

void D3D12CommandProcessor::OnGammaRamp256EntryTableValueWritten() {
  if (render_audit_enabled_) {
    ++render_audit_gamma_table_writes_;
  }
  gamma_ramp_256_entry_table_up_to_date_ = false;
}

void D3D12CommandProcessor::OnGammaRampPWLValueWritten() {
  if (render_audit_enabled_) {
    ++render_audit_gamma_pwl_writes_;
  }
  gamma_ramp_pwl_up_to_date_ = false;
}

void D3D12CommandProcessor::IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                                      uint32_t frontbuffer_height) {
  SCOPE_profile_cpu_f("gpu");
  rex::perf::ScopedPerfRegion perf_present(perf_split_active_, rex::perf::PerfRegion::kPresent);
  // M11 l96 cp_fence_poll_interval: the guest swap (frame boundary) always
  // services the deferred fence writes.
  if (deferred_memory_writes_pending_ && fence_poll_gate_.interval()) {
    fence_poll_gate_.ShouldPoll(FencePollPoint::kFrame, [] { return rex::perf::ReadTsc(); });
    ServiceDeferredFenceWrites(false, false);
  }
  vertex_buffers_in_sync_[0] = 0;
  vertex_buffers_in_sync_[1] = 0;

  if (!graphics_system_)
    return;
  ui::Presenter* presenter = graphics_system_->presenter();
  if (!presenter) {
    REXGPU_ERROR("IssueSwap: presenter is null");
    return;
  }

  // In case the swap command is the only one in the frame.
  if (!BeginSubmission(true)) {
    REXGPU_ERROR("IssueSwap: BeginSubmission failed");
    return;
  }
  // M11 l105 (MCLA_GPU_CAT): the guest-output refresh, and the front buffer
  // size of the tiling audit.
  GpuCatScope gpu_cat_scope(*this, GpuCat::kGuestOutput);
  gpu_surf_audit_.OnSwap(frontbuffer_width, frontbuffer_height);

  // Obtain the actual swap source texture size (resolution-scaled if it's a
  // resolve destination, or not otherwise).
  D3D12_SHADER_RESOURCE_VIEW_DESC swap_texture_srv_desc;
  xenos::TextureFormat frontbuffer_format;
  uint32_t frontbuffer_width_unscaled = 0, frontbuffer_height_unscaled = 0;
  ID3D12Resource* swap_texture_resource =
      texture_cache_->RequestSwapTexture(swap_texture_srv_desc, frontbuffer_format,
                                         &frontbuffer_width_unscaled, &frontbuffer_height_unscaled);
  if (!swap_texture_resource) {
    // Dump texture fetch constant 0 for debugging
    const auto& regs = *register_file_;
    auto fetch = regs.GetTextureFetch(0);
    REXGPU_ERROR(
        "IssueSwap: RequestSwapTexture failed - fetch0: {:08X} {:08X} {:08X} {:08X} {:08X} {:08X}",
        fetch.dword_0, fetch.dword_1, fetch.dword_2, fetch.dword_3, fetch.dword_4, fetch.dword_5);
    return;
  }
  // M11 l116 (KI-086): repeat presents and the black-frame probe.
  PlaySwap(register_file_->GetTextureFetch(0).base_address << 12, frontbuffer_ptr,
           frontbuffer_format == xenos::TextureFormat::k_8_8_8_8);
  D3D12_RESOURCE_DESC swap_texture_desc = swap_texture_resource->GetDesc();
  // The swap gamma / FXAA pass samples source texels by pixel index, but swap
  // textures may be allocation-padded. Prefer the active frontbuffer region
  // from the swap packet, scaled proportionally to the actual source texture.
  uint32_t source_width_scaled = uint32_t(swap_texture_desc.Width);
  uint32_t source_height_scaled = uint32_t(swap_texture_desc.Height);
  auto get_active_swap_dimension = [](uint32_t packet_unscaled, uint32_t source_unscaled,
                                      uint32_t source_scaled) -> uint32_t {
    if (!source_scaled) {
      return 0;
    }
    uint32_t active_unscaled = packet_unscaled ? packet_unscaled : source_unscaled;
    if (!active_unscaled) {
      return source_scaled;
    }
    if (source_unscaled) {
      active_unscaled = std::min(active_unscaled, source_unscaled);
      uint64_t active_scaled =
          (uint64_t(active_unscaled) * source_scaled + (source_unscaled >> 1)) / source_unscaled;
      return uint32_t(std::clamp<uint64_t>(active_scaled, 1, source_scaled));
    }
    return std::min(active_unscaled, source_scaled);
  };
  uint32_t guest_output_width =
      get_active_swap_dimension(frontbuffer_width, frontbuffer_width_unscaled, source_width_scaled);
  uint32_t guest_output_height = get_active_swap_dimension(
      frontbuffer_height, frontbuffer_height_unscaled, source_height_scaled);
  if (!guest_output_width) {
    guest_output_width = source_width_scaled
                             ? source_width_scaled
                             : (frontbuffer_width ? frontbuffer_width : frontbuffer_width_unscaled);
  }
  if (!guest_output_height) {
    guest_output_height = source_height_scaled ? source_height_scaled
                                               : (frontbuffer_height ? frontbuffer_height
                                                                     : frontbuffer_height_unscaled);
  }
  bool swap_source_scaled = frontbuffer_width_unscaled && frontbuffer_height_unscaled &&
                            (source_width_scaled != frontbuffer_width_unscaled ||
                             source_height_scaled != frontbuffer_height_unscaled);
  if (texture_cache_->IsDrawResolutionScaled() && !swap_source_scaled) {
    static bool draw_scale_swap_unscaled_logged = false;
    if (!draw_scale_swap_unscaled_logged) {
      draw_scale_swap_unscaled_logged = true;
      REXGPU_WARN(
          "D3D12 draw resolution scaling is enabled, but the swap source is "
          "unscaled ({}x{}). This title may be presenting from an unscaled "
          "resolve path.",
          guest_output_width, guest_output_height);
    }
  }

  system::X_VIDEO_MODE video_mode;
  kernel::xboxkrnl::VdQueryVideoMode(&video_mode);
  uint32_t display_width = std::max(uint32_t(1), uint32_t(video_mode.display_width));
  uint32_t display_height = std::max(uint32_t(1), uint32_t(video_mode.display_height));

  bool guest_output_refreshed = presenter->RefreshGuestOutput(
      guest_output_width, guest_output_height, display_width, display_height,
      [this, &swap_texture_srv_desc, frontbuffer_format, swap_texture_resource, guest_output_width,
       guest_output_height](ui::Presenter::GuestOutputRefreshContext& context) -> bool {
        const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
        ID3D12Device* device = provider.GetDevice();

        SwapPostEffect swap_post_effect = GetActualSwapPostEffect();
        bool use_fxaa = swap_post_effect == SwapPostEffect::kFxaa ||
                        swap_post_effect == SwapPostEffect::kFxaaExtreme;
        if (use_fxaa) {
          // Make sure the texture of the correct size is available for FXAA.
          if (fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc = fxaa_source_texture_->GetDesc();
            if (fxaa_source_texture_desc.Width != guest_output_width ||
                fxaa_source_texture_desc.Height != guest_output_height) {
              if (submission_completed_ < fxaa_source_texture_submission_) {
                fxaa_source_texture_->AddRef();
                resources_for_deletion_.emplace_back(fxaa_source_texture_submission_,
                                                     fxaa_source_texture_.Get());
              }
              fxaa_source_texture_.Reset();
              fxaa_source_texture_submission_ = 0;
            }
          }
          if (!fxaa_source_texture_) {
            D3D12_RESOURCE_DESC fxaa_source_texture_desc;
            fxaa_source_texture_desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            fxaa_source_texture_desc.Alignment = 0;
            fxaa_source_texture_desc.Width = guest_output_width;
            fxaa_source_texture_desc.Height = guest_output_height;
            fxaa_source_texture_desc.DepthOrArraySize = 1;
            fxaa_source_texture_desc.MipLevels = 1;
            fxaa_source_texture_desc.Format = kFxaaSourceTextureFormat;
            fxaa_source_texture_desc.SampleDesc.Count = 1;
            fxaa_source_texture_desc.SampleDesc.Quality = 0;
            fxaa_source_texture_desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
            fxaa_source_texture_desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
            if (FAILED(device->CreateCommittedResource(
                    &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
                    &fxaa_source_texture_desc, D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE,
                    nullptr, IID_PPV_ARGS(&fxaa_source_texture_)))) {
              REXGPU_ERROR("Failed to create the FXAA input texture");
              swap_post_effect = SwapPostEffect::kNone;
              use_fxaa = false;
            }
          }
        }

        // This is according to D3D::InitializePresentationParameters from a
        // game executable, which initializes the 256-entry table gamma ramp for
        // 8_8_8_8 output and the PWL gamma ramp for 2_10_10_10.
        // TODO(Triang3l): Choose between the table and PWL based on
        // DC_LUTA_CONTROL, support both for all formats (and also different
        // increments for PWL).
        bool use_pwl_gamma_ramp =
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10 ||
            frontbuffer_format == xenos::TextureFormat::k_2_10_10_10_AS_16_16_16_16;
        bool gamma_ramp_uploaded = false;

        context.SetIs8bpc(!use_pwl_gamma_ramp && !use_fxaa);

        // Upload the new gamma ramp, using the upload buffer for the current
        // frame (will close the frame after this anyway, so can't write
        // multiple times per frame).
        if (!(use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                                 : gamma_ramp_256_entry_table_up_to_date_)) {
          uint32_t gamma_ramp_offset_bytes = use_pwl_gamma_ramp ? 256 * 4 : 0;
          uint32_t gamma_ramp_upload_offset_bytes =
              uint32_t(frame_current_ % kQueueFrames) * ((256 + 128 * 3) * 4) +
              gamma_ramp_offset_bytes;
          uint32_t gamma_ramp_size_bytes = (use_pwl_gamma_ramp ? 128 * 3 : 256) * 4;
          if (std::endian::native != std::endian::little && use_pwl_gamma_ramp) {
            // R16G16 is first R16, where the shader expects the base, and
            // second G16, where the delta should be, but gamma_ramp_pwl_rgb()
            // is an array of 32-bit DC_LUT_PWL_DATA registers - swap 16 bits in
            // each 32.
            auto gamma_ramp_pwl_upload_buffer = reinterpret_cast<reg::DC_LUT_PWL_DATA*>(
                gamma_ramp_upload_buffer_mapping_ + gamma_ramp_upload_offset_bytes);
            const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl = gamma_ramp_pwl_rgb();
            for (size_t i = 0; i < 128 * 3; ++i) {
              reg::DC_LUT_PWL_DATA& gamma_ramp_pwl_upload_buffer_entry =
                  gamma_ramp_pwl_upload_buffer[i];
              reg::DC_LUT_PWL_DATA gamma_ramp_pwl_entry = gamma_ramp_pwl[i];
              gamma_ramp_pwl_upload_buffer_entry.base = gamma_ramp_pwl_entry.delta;
              gamma_ramp_pwl_upload_buffer_entry.delta = gamma_ramp_pwl_entry.base;
            }
          } else {
            std::memcpy(gamma_ramp_upload_buffer_mapping_ + gamma_ramp_upload_offset_bytes,
                        use_pwl_gamma_ramp ? static_cast<const void*>(gamma_ramp_pwl_rgb())
                                           : static_cast<const void*>(gamma_ramp_256_entry_table()),
                        gamma_ramp_size_bytes);
          }
          PushTransitionBarrier(gamma_ramp_buffer_.Get(), gamma_ramp_buffer_state_,
                                D3D12_RESOURCE_STATE_COPY_DEST);
          gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_COPY_DEST;
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              gamma_ramp_buffer_.Get(), gamma_ramp_offset_bytes, gamma_ramp_upload_buffer_.Get(),
              gamma_ramp_upload_offset_bytes, gamma_ramp_size_bytes);
          (use_pwl_gamma_ramp ? gamma_ramp_pwl_up_to_date_
                              : gamma_ramp_256_entry_table_up_to_date_) = true;
          gamma_ramp_uploaded = true;
          if (render_audit_enabled_) {
            ++render_audit_gamma_uploads_;
          }
        }

        // Destination, source, and if bindful, gamma ramp.
        ui::d3d12::util::DescriptorCpuGpuHandlePair apply_gamma_descriptors[3];
        ui::d3d12::util::DescriptorCpuGpuHandlePair apply_gamma_descriptor_gamma_ramp;
        if (!RequestOneUseSingleViewDescriptors(bindless_resources_used_ ? 2 : 3,
                                                apply_gamma_descriptors)) {
          return false;
        }
        // Must not call anything that can change the descriptor heap from now
        // on!
        if (bindless_resources_used_) {
          apply_gamma_descriptor_gamma_ramp = GetSystemBindlessViewHandlePair(
              use_pwl_gamma_ramp ? SystemBindlessView::kGammaRampPWLSRV
                                 : SystemBindlessView::kGammaRampTableSRV);
        } else {
          apply_gamma_descriptor_gamma_ramp = apply_gamma_descriptors[2];
          WriteGammaRampSRV(use_pwl_gamma_ramp, apply_gamma_descriptor_gamma_ramp.first);
        }

        ID3D12Resource* guest_output_resource =
            static_cast<ui::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(context)
                .resource_uav_capable();

        if (use_fxaa) {
          fxaa_source_texture_submission_ = submission_current_;
        }

        ID3D12Resource* apply_gamma_dest =
            use_fxaa ? fxaa_source_texture_.Get() : guest_output_resource;
        D3D12_RESOURCE_STATES apply_gamma_dest_initial_state =
            use_fxaa ? D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE
                     : ui::d3d12::D3D12Presenter::kGuestOutputInternalState;
        static_cast<ui::d3d12::D3D12Presenter::D3D12GuestOutputRefreshContext&>(context)
            .resource_uav_capable();
        PushTransitionBarrier(apply_gamma_dest, apply_gamma_dest_initial_state,
                              D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
        // From now on, even in case of failure, apply_gamma_dest must be
        // transitioned back to apply_gamma_dest_initial_state!
        D3D12_UNORDERED_ACCESS_VIEW_DESC apply_gamma_dest_uav_desc;
        apply_gamma_dest_uav_desc.Format =
            use_fxaa ? kFxaaSourceTextureFormat : ui::d3d12::D3D12Presenter::kGuestOutputFormat;
        apply_gamma_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
        apply_gamma_dest_uav_desc.Texture2D.MipSlice = 0;
        apply_gamma_dest_uav_desc.Texture2D.PlaneSlice = 0;
        device->CreateUnorderedAccessView(apply_gamma_dest, nullptr, &apply_gamma_dest_uav_desc,
                                          apply_gamma_descriptors[0].first);

        device->CreateShaderResourceView(swap_texture_resource, &swap_texture_srv_desc,
                                         apply_gamma_descriptors[1].first);

        PushTransitionBarrier(gamma_ramp_buffer_.Get(), gamma_ramp_buffer_state_,
                              D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
        gamma_ramp_buffer_state_ = D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;

        deferred_command_list_.D3DSetComputeRootSignature(apply_gamma_root_signature_.Get());
        ApplyGammaConstants apply_gamma_constants;
        apply_gamma_constants.size[0] = guest_output_width;
        apply_gamma_constants.size[1] = guest_output_height;
        deferred_command_list_.D3DSetComputeRoot32BitConstants(
            UINT(ApplyGammaRootParameter::kConstants),
            sizeof(apply_gamma_constants) / sizeof(uint32_t), &apply_gamma_constants, 0);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kDestination), apply_gamma_descriptors[0].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kSource), apply_gamma_descriptors[1].second);
        deferred_command_list_.D3DSetComputeRootDescriptorTable(
            UINT(ApplyGammaRootParameter::kRamp), apply_gamma_descriptor_gamma_ramp.second);
        ID3D12PipelineState* apply_gamma_pipeline;
        if (use_pwl_gamma_ramp) {
          apply_gamma_pipeline = use_fxaa ? apply_gamma_pwl_fxaa_luma_pipeline_.Get()
                                          : apply_gamma_pwl_pipeline_.Get();
        } else {
          apply_gamma_pipeline = use_fxaa ? apply_gamma_table_fxaa_luma_pipeline_.Get()
                                          : apply_gamma_table_pipeline_.Get();
        }
        SetExternalPipeline(apply_gamma_pipeline);
        SubmitBarriers();
        uint32_t group_count_x = (guest_output_width + 15) / 16;
        uint32_t group_count_y = (guest_output_height + 7) / 8;
        deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);
        if (render_audit_enabled_) {
          bool gamma_ramp_identity = true;
          if (use_pwl_gamma_ramp) {
            const reg::DC_LUT_PWL_DATA* gamma_ramp = gamma_ramp_pwl_rgb();
            for (uint32_t i = 0; i < 128 && gamma_ramp_identity; ++i) {
              uint32_t expected_base = (i * UINT32_C(0xFFFF) / UINT32_C(0x7F)) & ~UINT32_C(0x3F);
              uint32_t expected_delta = i < UINT32_C(0x7F) ? UINT32_C(0x200) : 0;
              for (uint32_t component = 0; component < 3; ++component) {
                const reg::DC_LUT_PWL_DATA& entry = gamma_ramp[i * 3 + component];
                if (entry.base != expected_base || entry.delta != expected_delta) {
                  gamma_ramp_identity = false;
                  break;
                }
              }
            }
            ++render_audit_gamma_pwl_dispatch_;
          } else {
            const reg::DC_LUT_30_COLOR* gamma_ramp = gamma_ramp_256_entry_table();
            for (uint32_t i = 0; i < 256; ++i) {
              uint32_t expected = i * UINT32_C(0x3FF) / UINT32_C(0xFF);
              const reg::DC_LUT_30_COLOR& entry = gamma_ramp[i];
              if (entry.color_10_red != expected || entry.color_10_green != expected ||
                  entry.color_10_blue != expected) {
                gamma_ramp_identity = false;
                break;
              }
            }
            ++render_audit_gamma_table_dispatch_;
          }
          if (gamma_ramp_identity) {
            ++render_audit_gamma_identity_dispatch_;
          } else {
            ++render_audit_gamma_nonidentity_dispatch_;
          }
          uint32_t luta_control = (*register_file_)[XE_GPU_REG_DC_LUTA_CONTROL];
          uint64_t gamma_key = uint64_t(use_pwl_gamma_ramp) | (uint64_t(frontbuffer_format) << 1) |
                               (uint64_t(luta_control) << 8) |
                               (uint64_t(gamma_ramp_identity) << 40) |
                               (uint64_t(gamma_ramp_uploaded) << 41);
          bool gamma_key_seen = false;
          for (uint32_t record_index = 0; record_index < render_audit_gamma_record_count_;
               ++record_index) {
            if (render_audit_gamma_keys_[record_index] == gamma_key) {
              gamma_key_seen = true;
              break;
            }
          }
          if (!gamma_key_seen) {
            if (render_audit_gamma_record_count_ < kRenderAuditGammaRecordLimit) {
              uint32_t record_id = render_audit_gamma_record_count_++;
              render_audit_gamma_keys_[record_id] = gamma_key;
              REXGPU_INFO(
                  "XENOS_AUDIT_GAMMA v=1 id={} mode={} "
                  "mode_source=frontbuffer_format_heuristic fb_fmt={} luta_control={:08X} "
                  "identity={} upload={} dispatch=1",
                  record_id, use_pwl_gamma_ramp ? "pwl" : "table", uint32_t(frontbuffer_format),
                  luta_control, uint32_t(gamma_ramp_identity), uint32_t(gamma_ramp_uploaded));
            } else {
              ++render_audit_gamma_overflow_;
            }
          }
        }

        // Apply FXAA.
        if (use_fxaa) {
          // Destination and source.
          ui::d3d12::util::DescriptorCpuGpuHandlePair fxaa_descriptors[2];
          if (!RequestOneUseSingleViewDescriptors(uint32_t(rex::countof(fxaa_descriptors)),
                                                  fxaa_descriptors)) {
            // Failed to obtain descriptors for FXAA - just copy after gamma
            // ramp application without applying FXAA.
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  D3D12_RESOURCE_STATE_COPY_SOURCE);
            PushTransitionBarrier(guest_output_resource,
                                  ui::d3d12::D3D12Presenter::kGuestOutputInternalState,
                                  D3D12_RESOURCE_STATE_COPY_DEST);
            SubmitBarriers();
            deferred_command_list_.D3DCopyResource(guest_output_resource, apply_gamma_dest);
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_COPY_SOURCE,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(guest_output_resource, D3D12_RESOURCE_STATE_COPY_DEST,
                                  ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
            return false;
          } else {
            assert_true(apply_gamma_dest_initial_state ==
                        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
            PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  apply_gamma_dest_initial_state);
            PushTransitionBarrier(guest_output_resource,
                                  ui::d3d12::D3D12Presenter::kGuestOutputInternalState,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
            // From now on, even in case of failure, guest_output_resource must
            // be transitioned back to kGuestOutputInternalState!
            deferred_command_list_.D3DSetComputeRootSignature(fxaa_root_signature_.Get());
            FxaaConstants fxaa_constants;
            fxaa_constants.size[0] = guest_output_width;
            fxaa_constants.size[1] = guest_output_height;
            fxaa_constants.size_inv[0] = 1.0f / float(fxaa_constants.size[0]);
            fxaa_constants.size_inv[1] = 1.0f / float(fxaa_constants.size[1]);
            deferred_command_list_.D3DSetComputeRoot32BitConstants(
                UINT(FxaaRootParameter::kConstants), sizeof(fxaa_constants) / sizeof(uint32_t),
                &fxaa_constants, 0);
            D3D12_UNORDERED_ACCESS_VIEW_DESC fxaa_dest_uav_desc;
            fxaa_dest_uav_desc.Format = ui::d3d12::D3D12Presenter::kGuestOutputFormat;
            fxaa_dest_uav_desc.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2D;
            fxaa_dest_uav_desc.Texture2D.MipSlice = 0;
            fxaa_dest_uav_desc.Texture2D.PlaneSlice = 0;
            device->CreateUnorderedAccessView(guest_output_resource, nullptr, &fxaa_dest_uav_desc,
                                              fxaa_descriptors[0].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                UINT(FxaaRootParameter::kDestination), fxaa_descriptors[0].second);
            D3D12_SHADER_RESOURCE_VIEW_DESC fxaa_source_srv_desc;
            fxaa_source_srv_desc.Format = kFxaaSourceTextureFormat;
            fxaa_source_srv_desc.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
            fxaa_source_srv_desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
            fxaa_source_srv_desc.Texture2D.MostDetailedMip = 0;
            fxaa_source_srv_desc.Texture2D.MipLevels = 1;
            fxaa_source_srv_desc.Texture2D.PlaneSlice = 0;
            fxaa_source_srv_desc.Texture2D.ResourceMinLODClamp = 0.0f;
            device->CreateShaderResourceView(fxaa_source_texture_.Get(), &fxaa_source_srv_desc,
                                             fxaa_descriptors[1].first);
            deferred_command_list_.D3DSetComputeRootDescriptorTable(
                UINT(FxaaRootParameter::kSource), fxaa_descriptors[1].second);
            SetExternalPipeline(swap_post_effect == SwapPostEffect::kFxaaExtreme
                                    ? fxaa_extreme_pipeline_.Get()
                                    : fxaa_pipeline_.Get());
            SubmitBarriers();
            deferred_command_list_.D3DDispatch(group_count_x, group_count_y, 1);
            PushTransitionBarrier(guest_output_resource, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                  ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
          }
        } else {
          assert_true(apply_gamma_dest_initial_state ==
                      ui::d3d12::D3D12Presenter::kGuestOutputInternalState);
          PushTransitionBarrier(apply_gamma_dest, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                apply_gamma_dest_initial_state);
        }

        // Need to submit all the commands before giving the image back to the
        // presenter so it can submit its own commands for displaying it to the
        // queue.
        SubmitBarriers();
        EndSubmission(true);
        return true;
      });

  if (guest_output_refreshed) {
    static std::atomic_flag first_active_refresh_logged = ATOMIC_FLAG_INIT;
    if (!first_active_refresh_logged.test_and_set(std::memory_order_relaxed)) {
      REXGPU_INFO("D3D12 IssueSwap: first active guest output refresh succeeded source={}x{}",
                  guest_output_width, guest_output_height);
    }
    if (render_audit_checkpoint_requested_.exchange(false, std::memory_order_acq_rel)) {
      pipeline_cache_->EmitRenderAuditSummary("checkpoint");
      EmitRenderAuditSummary("checkpoint");
      render_target_cache_->EmitRenderAuditSummaries("checkpoint");
    }
  } else {
    if (render_audit_enabled_) {
      ++render_audit_refresh_fail_;
    }
    REXGPU_ERROR("IssueSwap: RefreshGuestOutput failed for active {}x{} guest output",
                 guest_output_width, guest_output_height);
  }

  // End the frame even if did not present for any reason (the image refresher
  // was not called), to prevent leaking per-frame resources.
  EndSubmission(true);
}

void D3D12CommandProcessor::OnPrimaryBufferEnd() {
  if (REXCVAR_GET(d3d12_submit_on_primary_buffer_end) && submission_open_ &&
      CanEndSubmissionImmediately()) {
    EndSubmissionFor(SubmissionEndReason::kPrimaryEnd);
  }
}

Shader* D3D12CommandProcessor::LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                                          const uint32_t* host_address, uint32_t dword_count) {
  // M11 l96 census and shader_im_load_memo.
  const bool pointer_based = shader_load_pointer_based_;
  if (pointer_based) {
    ++packet_counters_.im_loads;
  } else {
    ++packet_counters_.im_load_imm;
  }
  packet_counters_.im_load_dw += dword_count;
  auto hash_load = [&]() -> const void* {
    ++packet_counters_.im_load_hashes;
    rex::perf::PerfSplitAccumulator* perf = perf_split_active_;
    if (!perf || !packet_sampler_.Next()) {
      return pipeline_cache_->LoadShader(shader_type, host_address, dword_count);
    }
    const uint64_t start = rex::perf::ReadTsc();
    const void* shader = pipeline_cache_->LoadShader(shader_type, host_address, dword_count);
    const uint64_t end = rex::perf::ReadTsc();
    ++packet_counters_.im_load_hash_sampled;
    packet_counters_.im_load_hash_ticks += end >= start ? end - start : 0;
    return shader;
  };
  const void* shader = pointer_based && shader_load_memo_on_
                           ? MemoizedShaderLoad(shader_load_memo_, shader_load_memo_verify_,
                                                uint32_t(shader_type), guest_address, host_address,
                                                dword_count, hash_load, packet_counters_)
                           : hash_load();
  return static_cast<D3D12Shader*>(const_cast<void*>(shader));
}

namespace {
// Draws issued in the current guest frame (command processor thread only).
uint32_t g_mcla_frame_draws = 0;
}  // namespace

namespace {
const char* LiveryDiagReadbackModeName(ReadbackResolveMode mode) {
  switch (mode) {
    case ReadbackResolveMode::kDisabled:
      return "none";
    case ReadbackResolveMode::kFast:
      return "fast";
    case ReadbackResolveMode::kSome:
      return "some";
    case ReadbackResolveMode::kFull:
      return "full";
  }
  return "unknown";
}

uint64_t LiveryDiagNowMs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::milliseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

uint64_t LiveryDiag2NowUs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

uint64_t ReadbackNowNs() {
  return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                      std::chrono::steady_clock::now().time_since_epoch())
                      .count());
}

const char* PendingWaitResultName(PendingWaitResult result) {
  switch (result) {
    case PendingWaitResult::kCompleted:
      return "completed";
    case PendingWaitResult::kTimedOut:
      return "timed_out";
  }
  return "unknown";
}
}  // namespace

bool D3D12CommandProcessor::LiveryDiagEnabled() {
  bool enabled = REXCVAR_GET(d3d12_livery_diag);
  if (enabled != livery_diag_was_enabled_) {
    livery_diag_was_enabled_ = enabled;
    REXGPU_INFO(
        "MCLA_LIVERY_DIAG v=1 kind={} frame={} async_shader_compilation={} "
        "async_pipeline_wait={} async_pipeline_wait_always={} readback={} scale={}x{} "
        "lines_per_minute={} quiet_frames={}",
        enabled ? "start" : "stop", frame_current_,
        int(REXCVAR_GET(async_shader_compilation)), int(REXCVAR_GET(d3d12_async_pipeline_wait)),
        int(REXCVAR_GET(d3d12_async_pipeline_wait_always)),
        LiveryDiagReadbackModeName(GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve))),
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 0,
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 0, kLiveryDiagLinesPerMinute,
        kLiveryDiagQuietFrames);
  }
  return enabled;
}

void D3D12CommandProcessor::LiveryDiagOnPipelineSkip(void* pipeline_handle, bool failed,
                                                     uint32_t normalized_color_mask,
                                                     reg::RB_DEPTHCONTROL normalized_depth_control) {
  const RegisterFile& regs = *register_file_;
  if (failed) {
    ++livery_diag_minute_.pso_failed_skips;
  } else {
    ++livery_diag_minute_.pso_pending_skips;
  }
  if (livery_diag_skip_frame_ != frame_current_) {
    livery_diag_skip_frame_ = frame_current_;
    livery_diag_frame_skips_ = 0;
  }
  ++livery_diag_frame_skips_;

  reg::RB_SURFACE_INFO surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  reg::RB_COLOR_INFO color_info = regs.Get<reg::RB_COLOR_INFO>();
  reg::RB_DEPTH_INFO depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  bool depth_used = normalized_depth_control.z_enable || normalized_depth_control.stencil_enable;
  uint32_t color_base = color_info.color_base;
  ++livery_diag_skips_since_resolve_;
  if (livery_diag_skip_base_count_ < kLiveryDiagSkipBaseLimit) {
    livery_diag_skip_color_bases_[livery_diag_skip_base_count_] =
        (normalized_color_mask & 0xF) ? color_base : UINT32_MAX;
    livery_diag_skip_depth_bases_[livery_diag_skip_base_count_] =
        depth_used ? uint32_t(depth_info.depth_base) : UINT32_MAX;
    ++livery_diag_skip_base_count_;
  }

  if (!livery_diag_skip_keys_.IsFresh(uint64_t(reinterpret_cast<uintptr_t>(pipeline_handle)),
                                      frame_current_) ||
      !livery_diag_skip_lines_.Allow(LiveryDiagNowMs())) {
    return;
  }
  PipelineCache::PipelineDiagHashes hashes =
      pipeline_cache_->GetPipelineDiagHashes(pipeline_handle);
  reg::PA_SC_WINDOW_SCISSOR_BR scissor_br = regs.Get<reg::PA_SC_WINDOW_SCISSOR_BR>();
  float viewport_x_scale = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_XSCALE);
  float viewport_y_scale = regs.Get<float>(XE_GPU_REG_PA_CL_VPORT_YSCALE);
  auto viewport_extent = [](float scale) {
    float extent = std::abs(scale) * 2.0f;
    return (extent >= 0.0f && extent < 65536.0f) ? uint32_t(extent) : uint32_t(0);
  };
  REXGPU_INFO(
      "MCLA_LIVERY_DIAG v=1 kind=pso_skip frame={} draw={} status={} pso={:016X} vs={:016X} "
      "ps={:016X} edram_mode={} pitch={} msaa={} rt0_base={} rt0_fmt={} cmask={:X} "
      "depth_base={} depth_fmt={} depth_used={} vp={}x{} scissor_br={}x{} frame_skips={} "
      "wait={}",
      frame_current_, g_mcla_frame_draws, failed ? "failed" : "pending", hashes.description,
      hashes.vertex_shader, hashes.pixel_shader,
      uint32_t(regs.Get<reg::RB_MODECONTROL>().edram_mode), uint32_t(surface_info.surface_pitch),
      uint32_t(surface_info.msaa_samples), color_base, uint32_t(color_info.color_format),
      normalized_color_mask, uint32_t(depth_info.depth_base), uint32_t(depth_info.depth_format),
      int(depth_used), viewport_extent(viewport_x_scale), viewport_extent(viewport_y_scale),
      uint32_t(scissor_br.br_x), uint32_t(scissor_br.br_y), livery_diag_frame_skips_,
      int(REXCVAR_GET(d3d12_async_pipeline_wait)));
}

D3D12CommandProcessor::LiveryResolveDiagScope::~LiveryResolveDiagScope() {
  if (processor) {
    processor->LiveryDiagReportResolve(*this);
  }
}

void D3D12CommandProcessor::LiveryDiagReportResolve(const LiveryResolveDiagScope& scope) {
  if (scope.diag1) {
    LiveryDiag1ReportResolve(scope);
  }
  if (scope.diag2) {
    LiveryDiag2ReportResolve(scope);
  }
}

void D3D12CommandProcessor::LiveryDiag1ReportResolve(const LiveryResolveDiagScope& scope) {
  const D3D12RenderTargetCache::LastResolveDiagInfo& info =
      render_target_cache_->last_resolve_diag_info();
  ++livery_diag_minute_.resolves;
  if (scope.scaled) {
    ++livery_diag_minute_.scaled_resolves;
  }
  bool shifted = IsScaledReadbackShifted(scope.scaled, info.copy_dest_base, scope.written_address);
  if (shifted) {
    ++livery_diag_minute_.h3_resolves;
  }
  ReadbackCopyDecision decision = ClassifyReadbackCopy(scope.should_copy, scope.copied);
  livery_diag_minute_.Count(decision);
  if (scope.read_previous_slot) {
    ++livery_diag_minute_.reads_previous_slot;
    // See LiveryDiag2ReportResolve (sporadic_read_prev_*).
    if (!scope.previous_slot_written) {
      ++livery_diag_minute_.reads_previous_slot_unwritten;
    }
    if (scope.should_copy && !scope.previous_slot_complete) {
      ++livery_diag_minute_.reads_previous_slot_unfenced;
    }
  }
  bool source_is_depth = info.copy_src_select >= xenos::kMaxColorRenderTargets;
  uint32_t skips_since_resolve = livery_diag_skips_since_resolve_;
  uint32_t skips_same_base = 0;
  for (uint32_t i = 0; i < livery_diag_skip_base_count_; ++i) {
    uint32_t skip_base = source_is_depth ? livery_diag_skip_depth_bases_[i]
                                         : livery_diag_skip_color_bases_[i];
    skips_same_base += skip_base == info.source_edram_base ? 1 : 0;
  }
  livery_diag_skips_since_resolve_ = 0;
  livery_diag_skip_base_count_ = 0;
  if (skips_since_resolve) {
    ++livery_diag_minute_.resolves_after_skip;
  }
  uint32_t frame_skips = livery_diag_skip_frame_ == frame_current_ ? livery_diag_frame_skips_ : 0;

  bool key_fresh = livery_diag_resolve_keys_.IsFresh(
      MakeReadbackResolveKey(scope.written_address, scope.written_length), frame_current_);
  if ((!key_fresh && !skips_same_base) || !livery_diag_resolve_lines_.Allow(LiveryDiagNowMs())) {
    return;
  }
  REXGPU_INFO(
      "MCLA_LIVERY_DIAG v=1 kind=resolve frame={} draw={} mode={} scale={}x{} src={} "
      "src_base={} size={}x{} fmt={} base={:08X} extent={:08X} len={} h3={} h3_offset={} "
      "key_fresh={} miss={} decision={} reason={} read={} prev_written={} "
      "prev_known_complete={} prev_len_ok={} prev_age={} since_copy={} skips_since_resolve={} "
      "skips_same_base={} frame_skips={}",
      frame_current_, g_mcla_frame_draws, LiveryDiagReadbackModeName(scope.mode),
      texture_cache_->draw_resolution_scale_x(), texture_cache_->draw_resolution_scale_y(),
      source_is_depth ? "depth" : "color", info.source_edram_base, info.width, info.height,
      info.copy_dest_format, info.copy_dest_base, scope.written_address, scope.written_length,
      int(shifted), int64_t(scope.written_address) - int64_t(info.copy_dest_base), int(key_fresh),
      int(scope.cache_miss), ReadbackCopyDecisionName(decision),
      scope.copied ? "copied" : scope.reason, scope.read_previous_slot ? "prev" : "this",
      int(scope.previous_slot_written), int(scope.previous_slot_complete),
      int(scope.previous_slot_length_ok), scope.previous_slot_age, scope.resolves_since_copy,
      skips_since_resolve, skips_same_base, frame_skips);
}

bool D3D12CommandProcessor::LiveryDiag2Enabled() {
  bool enabled = REXCVAR_GET(d3d12_livery_diag2);
  if (enabled != livery_diag2_was_enabled_) {
    livery_diag2_was_enabled_ = enabled;
    livery_diag2_keys_.Clear();
    livery_diag2_pending_waits_.Clear();
    livery_diag2_fence_waits_.Clear();
    livery_diag2_pipeline_waits_.Clear();
    livery_diag2_minute_ = {};
    livery_diag2_resolve_lines_.TakeSuppressed();
    livery_diag2_overlap_lines_.TakeSuppressed();
    livery_diag2_wait_lines_.TakeSuppressed();
    livery_diag2_wait_resolve_lines_.TakeSuppressed();
    livery_diag2_composite_lines_.TakeSuppressed();
    livery_diag2_resolve_ring_.Clear();
    livery_diag2_textures_.SetFrame(frame_current_);
    livery_diag2_textures_.SetEnabled(enabled);
    REXGPU_INFO(
        "MCLA_LIVERY_DIAG2 v=1 kind={} frame={} diag=v3 async_shader_compilation={} "
        "async_pipeline_wait={} async_pipeline_wait_always={} readback={} scale={}x{} "
        "line_burst={} lines_per_second={} composite_burst={} composite_per_second={} "
        "flight_lines={} readback_sync={} "
        "sporadic_min_frames={} readback_window_frames={} long_wait_us={} "
        "cp_wait_window_frames={}",
        enabled ? "start" : "stop", frame_current_, int(REXCVAR_GET(async_shader_compilation)),
        int(REXCVAR_GET(d3d12_async_pipeline_wait)),
        int(REXCVAR_GET(d3d12_async_pipeline_wait_always)),
        LiveryDiagReadbackModeName(GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve))),
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 0,
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 0, kLiveryDiag2LineBurst,
        kLiveryDiag2LinesPerSecond, kLiveryDiag2CompositeLineBurst,
        kLiveryDiag2CompositeLinesPerSecond, DiagResolveLineRing::kCapacity,
        int(REXCVAR_GET(d3d12_readback_sync_composite)), kLiveryDiag2SporadicMinFrames,
        kLiveryDiag2ReadbackWindowFrames, kLiveryDiag2LongWaitUs, FrameWaitWindow::kFrames);
  }
  return enabled;
}

void D3D12CommandProcessor::LiveryDiag2ReportResolve(const LiveryResolveDiagScope& scope) {
  const D3D12RenderTargetCache::LastResolveDiagInfo& info =
      render_target_cache_->last_resolve_diag_info();
  LiveryDiag2Counters& c = livery_diag2_minute_;
  ++c.resolves;
  uint64_t frame = frame_current_;
  uint64_t key = MakeReadbackResolveKey(scope.written_address, scope.written_length);
  ReadbackKeyHistory::Lookup history = livery_diag2_keys_.Get(key);
  livery_diag2_keys_.Record(key, frame, scope.copied);
  livery_diag2_textures_.NoteReadbackDestination(scope.written_address, scope.written_length,
                                                 scope.copied);
  bool source_is_depth = info.copy_src_select >= xenos::kMaxColorRenderTargets;
  ReadbackCopyDecision decision = ClassifyReadbackCopy(scope.should_copy, scope.copied);
  uint64_t fence_wait_us = livery_diag2_fence_waits_.SumUs(frame);
  uint64_t pipeline_wait_us = livery_diag2_pipeline_waits_.SumUs(frame);

  // The next read-back resolve from the RT0 base of long pipeline waits.
  PendingLongWaits::Wait wait;
  if (!source_is_depth &&
      livery_diag2_pending_waits_.TakeForBase(info.source_edram_base, frame, &wait)) {
    ++c.wait_resolves;
    if (livery_diag2_wait_resolve_lines_.Allow(LiveryDiagNowMs())) {
      REXGPU_INFO(
          "MCLA_LIVERY_DIAG2 v=1 kind=wait_resolve frame={} draw={} src_base={} base={:08X} "
          "len={} size={}x{} fmt={} decision={} read={} wait_first_frame={} wait_first_draw={} "
          "wait_last_frame={} waits={} wait_total_us={} wait_max_us={}",
          frame, g_mcla_frame_draws, info.source_edram_base, scope.written_address,
          scope.written_length, info.width, info.height, info.copy_dest_format,
          ReadbackCopyDecisionName(decision), scope.read_previous_slot ? "prev" : "this",
          wait.first_frame, wait.first_draw, wait.last_frame, wait.count, wait.total_us,
          wait.max_us);
    }
  }

  // Overlap with a different live read-back key.
  uint32_t overlap_count = 0;
  uint64_t overlap_key = 0;
  uint64_t overlap_last_used = 0;
  for (const auto& [other_key, other] : readback_buffers_) {
    if (other_key == key ||
        !GuestRangesOverlap(scope.written_address, scope.written_length,
                            ReadbackKeyAddress(other_key), ReadbackKeyLength(other_key))) {
      continue;
    }
    if (!overlap_count || other.last_used_frame > overlap_last_used) {
      overlap_key = other_key;
      overlap_last_used = other.last_used_frame;
    }
    ++overlap_count;
  }
  if (overlap_count) {
    ++c.overlapping_resolves;
    if (livery_diag2_overlap_pairs_.IsFresh(ReadbackKeyPairId(key, overlap_key), frame) &&
        livery_diag2_overlap_lines_.Allow(LiveryDiagNowMs())) {
      REXGPU_INFO(
          "MCLA_LIVERY_DIAG2 v=1 kind=overlap frame={} draw={} src={} src_base={} base={:08X} "
          "len={} size={}x{} fmt={} decision={} other_base={:08X} other_len={} "
          "other_last_used_frames_ago={} overlapping_keys={}",
          frame, g_mcla_frame_draws, source_is_depth ? "depth" : "color", info.source_edram_base,
          scope.written_address, scope.written_length, info.width, info.height,
          info.copy_dest_format, ReadbackCopyDecisionName(decision),
          ReadbackKeyAddress(overlap_key), ReadbackKeyLength(overlap_key),
          int64_t(frame) - int64_t(overlap_last_used), overlap_count);
    }
  }

  bool sporadic = IsSporadicReadbackResolve(history.seen, history.previous_resolve_frame, frame);
  bool composite = scope.sync_evaluated && scope.sync_rules.composite();
  if (!sporadic && !composite) {
    return;
  }
  if (sporadic) {
    ++c.sporadic_resolves;
    c.sporadic_not_copied += scope.copied ? 0 : 1;
    if (scope.read_previous_slot) {
      ++c.sporadic_read_prev;
      // read_index is the previous slot also for a deferred resolve, which
      // copies nothing. unwritten: the slot holds no recorded copy of its
      // last resolve (elided, or none recorded); with elision only deferred
      // resolves point at such a slot (the plan turns a copy into a guard
      // miss). unfenced: the guest copy reads a slot not known complete, the
      // real hazard (it would include an unwritten slot, which the plan
      // prevents).
      if (!scope.previous_slot_written) {
        ++c.sporadic_read_prev_unwritten;
      }
      if (scope.should_copy && !scope.previous_slot_complete) {
        ++c.sporadic_read_prev_unfenced;
      }
    }
    c.sporadic_new_slot += scope.slot_created ? 1 : 0;
  }
  if (composite) {
    ++c.composite_resolves;
    c.composite_not_copied += scope.copied ? 0 : 1;
    c.composite_read_prev += scope.read_previous_slot ? 1 : 0;
  }
  // Common fields of the resolve2 and composite lines.
  std::string fields = fmt::format(
      "frame={} draw={} mode={} scale={}x{} src={} src_base={} size={}x{} fmt={} base={:08X} "
      "len={} since_prev={} since_copy={} miss={} decision={} reason={} read={} prev_age={} "
      "prev_written={} prev_known_complete={} prev_len_ok={} slot_new={} resolves_since_copy={} "
      "sync_rules={} sync_forced={} sync_wait_us={} cp_wait5_us={} fence_wait5_us={} "
      "pso_wait5_us={}",
      frame, g_mcla_frame_draws, LiveryDiagReadbackModeName(scope.mode),
      texture_cache_->draw_resolution_scale_x(), texture_cache_->draw_resolution_scale_y(),
      source_is_depth ? "depth" : "color", info.source_edram_base, info.width, info.height,
      info.copy_dest_format, scope.written_address, scope.written_length,
      history.seen ? int64_t(frame) - int64_t(history.previous_resolve_frame) : int64_t(-1),
      history.copied_before ? int64_t(frame) - int64_t(history.last_copy_frame) : int64_t(-1),
      int(scope.cache_miss), ReadbackCopyDecisionName(decision),
      scope.copied ? "copied" : scope.reason, scope.read_previous_slot ? "prev" : "this",
      scope.read_previous_slot ? int64_t(scope.previous_slot_age) : int64_t(0),
      int(scope.previous_slot_written), int(scope.previous_slot_complete),
      int(scope.previous_slot_length_ok), int(scope.slot_created), scope.resolves_since_copy,
      scope.sync_evaluated ? ReadbackSyncRuleNames(scope.sync_rules) : "off",
      int(scope.sync_forced), scope.sync_wait_us, fence_wait_us + pipeline_wait_us, fence_wait_us,
      pipeline_wait_us);
  if (scope.steady_delivery) {
    fields +=
        fmt::format(" steady_delivery={} steady_wait_us={} steady_wait_timeout={}",
                    scope.steady_delivery, scope.steady_wait_us, int(scope.steady_wait_timed_out));
  }
  std::string body;
  bool allowed;
  if (composite) {
    // diag v3: the composite family (sync rules a or c), own budget, with the
    // other key of a shared range and that key's last copy.
    const ReadbackSyncRules& rules = scope.sync_rules;
    ReadbackKeyHistory::Lookup other =
        rules.shared_range ? livery_diag2_keys_.Get(rules.other_key) : ReadbackKeyHistory::Lookup();
    body = fmt::format(
        "kind=composite {} sporadic={} other_keys={} other_base={:08X} other_len={} "
        "other_last_used_frames_ago={} other_since_prev={} other_last_copied={} "
        "other_since_copy={}",
        fields, int(sporadic), rules.other_keys,
        rules.shared_range ? ReadbackKeyAddress(rules.other_key) : 0u,
        rules.shared_range ? ReadbackKeyLength(rules.other_key) : 0u,
        rules.shared_range ? int64_t(frame) - int64_t(rules.other_last_used_frame) : int64_t(-1),
        other.seen ? int64_t(frame) - int64_t(other.previous_resolve_frame) : int64_t(-1),
        int(other.last_copied),
        other.copied_before ? int64_t(frame) - int64_t(other.last_copy_frame) : int64_t(-1));
    allowed = livery_diag2_composite_lines_.Allow(LiveryDiagNowMs());
  } else {
    body = "kind=resolve2 " + fields;
    allowed = livery_diag2_resolve_lines_.Allow(LiveryDiagNowMs());
  }
  if (allowed) {
    REXGPU_INFO("MCLA_LIVERY_DIAG2 v=1 {}", body);
  }
  livery_diag2_resolve_ring_.Push(std::move(body));
}

void D3D12CommandProcessor::LiveryDiag2DumpFlightRecorder(const std::string& reason) {
  uint64_t resolve_pushed = 0;
  uint64_t atlas_pushed = 0;
  std::vector<std::string> resolve_lines = livery_diag2_resolve_ring_.Snapshot(&resolve_pushed);
  std::vector<std::string> atlas_lines =
      livery_diag2_textures_.atlas_lines().Snapshot(&atlas_pushed);
  REXGPU_INFO(
      "MCLA_LIVERY_DIAG2 v=1 kind=flight_begin frame={} reason={} resolve_lines={} "
      "resolve_pushed={} atlas_lines={} atlas_pushed={}",
      frame_current_, reason, resolve_lines.size(), resolve_pushed, atlas_lines.size(),
      atlas_pushed);
  for (size_t i = 0; i < resolve_lines.size(); ++i) {
    REXGPU_INFO("MCLA_LIVERY_DIAG2_FLIGHT v=1 ring=resolve i={}/{} {}", i + 1, resolve_lines.size(),
                resolve_lines[i]);
  }
  for (size_t i = 0; i < atlas_lines.size(); ++i) {
    REXGPU_INFO("MCLA_LIVERY_DIAG2_FLIGHT v=1 ring=atlas i={}/{} {}", i + 1, atlas_lines.size(),
                atlas_lines[i]);
  }
  REXGPU_INFO("MCLA_LIVERY_DIAG2 v=1 kind=flight_end frame={} reason={}", frame_current_, reason);
}

bool D3D12CommandProcessor::ReadbackSyncEnabled() {
  bool enabled = REXCVAR_GET(d3d12_readback_sync_composite);
  ReadbackSyncScope scope = NormalizeReadbackSyncScope(REXCVAR_GET(d3d12_readback_sync_scope));
  if (enabled != readback_sync_was_enabled_ || (enabled && scope != readback_sync_scope_)) {
    readback_sync_was_enabled_ = enabled;
    ResetReadbackSyncMinute();
    REXGPU_INFO(
        "MCLA_READBACK_SYNC v=1 kind={} frame={} scope={} readback={} scale={}x{} "
        "sporadic_min_frames={} composite_sizes={}-{} composite_format={}",
        enabled ? "start" : "stop", frame_current_, ReadbackSyncScopeName(scope),
        LiveryDiagReadbackModeName(GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve))),
        texture_cache_ ? texture_cache_->draw_resolution_scale_x() : 0,
        texture_cache_ ? texture_cache_->draw_resolution_scale_y() : 0,
        kReadbackSyncSporadicMinFrames, kReadbackSyncCompositeMinSize,
        kReadbackSyncCompositeMaxSize, kReadbackSyncFormat8888);
  }
  readback_sync_scope_ = scope;
  return enabled;
}

std::string D3D12CommandProcessor::ReadbackSyncMinuteReport() {
  const ReadbackSyncCounters& c = readback_sync_minute_;
  std::string line = fmt::format(
      "frame={} enabled={} scope={} mode={} resolves={} misses={} matched={} matched_a={} "
      "matched_b={} matched_c={} forced={} forced_a={} forced_b={} forced_c={} "
      "forced_wait_failed={} wait_ms={:.3f} max_wait_ms={:.3f}",
      frame_current_, int(readback_sync_was_enabled_), ReadbackSyncScopeName(readback_sync_scope_),
      LiveryDiagReadbackModeName(GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve))),
      c.resolves, c.misses, c.matched, c.matched_rule_a, c.matched_rule_b, c.matched_rule_c,
      c.forced, c.forced_rule_a, c.forced_rule_b, c.forced_rule_c, c.forced_wait_failed,
      double(c.wait_us) / 1000.0, double(c.max_wait_us) / 1000.0);
  line += ReadbackSyncTargetedReport();
  line += ReadbackSyncSteadyReport(c, readback_sync_steady_was_enabled_);
  line += ReadbackSyncSteadyFilterReport(c, readback_sync_steady_was_enabled_,
                                         REXCVAR_GET(d3d12_readback_sync_steady_fast));
  line += ReadbackSyncSteadyWaitReport(
      c, readback_sync_steady_was_enabled_,
      uint32_t(std::max(REXCVAR_GET(d3d12_readback_sync_steady_fast_wait_ms), int32_t(0))));
  line += ReadbackEnsureReport(readback_ensure_counters_.Peek());
  return line;
}

void D3D12CommandProcessor::ResetReadbackSyncMinute() {
  readback_sync_minute_ = {};
  readback_ensure_counters_.Take();
  // Keys counted in steady_exempt_keys are counted again in the next minute.
  ++readback_sync_minute_epoch_;
}

bool D3D12CommandProcessor::ReadbackSyncSteadyExemptEnabled() {
  bool steady = REXCVAR_GET(d3d12_readback_sync_steady_exempt);
  if (steady != readback_sync_steady_was_enabled_) {
    readback_sync_steady_was_enabled_ = steady;
    REXGPU_INFO("MCLA_READBACK_SYNC v=1 kind={} frame={} steady_min_frames={}",
                steady ? "steady_start" : "steady_stop", frame_current_,
                kReadbackSyncSteadyMinFrames);
  }
  return steady;
}

std::string D3D12CommandProcessor::ReadbackSyncTargetedReport() {
  // d3d12_readback_sync_targeted: appended only while it is on or has counted
  // in this minute (the line is unchanged otherwise).
  const ReadbackSyncCounters& c = readback_sync_minute_;
  if (!readback_sync_targeted_was_enabled_ && !c.targeted_waits && !c.fallbacks_to_full &&
      !c.kicks) {
    return std::string();
  }
  return fmt::format(
      " targeted={} kick_draws={} targeted_waits={} targeted_wait_ms={:.3f} "
      "targeted_max_wait_ms={:.3f} targeted_submit_ms={:.3f} targeted_fence_ms={:.3f} "
      "targeted_gpu_busy={} targeted_backlog_draws={} fallbacks_to_full={} kicks={} "
      "kick_ms={:.3f}",
      int(readback_sync_targeted_was_enabled_), REXCVAR_GET(d3d12_readback_sync_kick_draws),
      c.targeted_waits, double(c.targeted_wait_us) / 1000.0,
      double(c.targeted_max_wait_us) / 1000.0, double(c.targeted_submit_us) / 1000.0,
      double(c.targeted_fence_us) / 1000.0, c.targeted_gpu_busy, c.targeted_backlog_draws,
      c.fallbacks_to_full, c.kicks, double(c.kick_us) / 1000.0);
}

bool D3D12CommandProcessor::ReadbackSyncTargetedEnabled() {
  bool targeted = REXCVAR_GET(d3d12_readback_sync_targeted);
  if (targeted != readback_sync_targeted_was_enabled_) {
    readback_sync_targeted_was_enabled_ = targeted;
    REXGPU_INFO("MCLA_READBACK_SYNC v=1 kind={} frame={} kick_draws={}",
                targeted ? "targeted_start" : "targeted_stop", frame_current_,
                REXCVAR_GET(d3d12_readback_sync_kick_draws));
  }
  return targeted;
}

ReadbackTargetedResult D3D12CommandProcessor::AwaitReadbackCopySubmission(
    ReadbackTargetedWait& wait) {
  // The copy was recorded into the open submission, which signals
  // submission_current_ on the direct queue when it is executed.
  uint64_t copy_submission = submission_current_;
  wait.backlog_draws = readback_sync_submission_draws_;
  wait.gpu_busy_at_submit = submission_fence_->GetCompletedValue() + 1 < copy_submission;
  uint64_t submit_start_us = LiveryDiag2NowUs();
  EndSubmissionFor(SubmissionEndReason::kForcedWait);
  uint64_t fence_start_us = LiveryDiag2NowUs();
  wait.submit_us = fence_start_us - submit_start_us;
  if (ReadbackTargetedSubmissionEnded(copy_submission, submission_current_)) {
    // Below submission_current_: no submission is ended and no
    // out-of-submission queue operation is awaited, only this fence value
    // (then the usual reclamation of completed submissions).
    CheckSubmissionFence(copy_submission);
    wait.fence_us = LiveryDiag2NowUs() - fence_start_us;
  }
  return ClassifyReadbackTargetedWait(copy_submission, submission_current_, submission_completed_);
}

bool D3D12CommandProcessor::AwaitReadbackSubmissionBounded(uint64_t submission, uint32_t wait_ms,
                                                           uint64_t& elapsed_us) {
  uint64_t start_us = LiveryDiag2NowUs();
  elapsed_us = 0;
  if (!submission_fence_ || !readback_steady_wait_event_ || submission >= submission_current_) {
    return false;
  }
  uint64_t budget_us = uint64_t(wait_ms) * 1000;
  bool reached = submission_fence_->GetCompletedValue() >= submission;
  // A late signal of an earlier timed-out registration may wake the wait
  // early: re-poll the fence and wait again for the rest of the budget.
  while (!reached) {
    uint64_t now_us = LiveryDiag2NowUs();
    if (now_us - start_us >= budget_us) {
      break;
    }
    if (FAILED(submission_fence_->SetEventOnCompletion(submission, readback_steady_wait_event_))) {
      break;
    }
    DWORD remaining_ms = DWORD((budget_us - (now_us - start_us) + 999) / 1000);
    WaitForSingleObject(readback_steady_wait_event_, remaining_ms);
    reached = submission_fence_->GetCompletedValue() >= submission;
  }
  elapsed_us = LiveryDiag2NowUs() - start_us;
  return reached;
}

void D3D12CommandProcessor::HonourReadbackEnsureSubmitRequest() {
  if (!readback_ensure_submit_request_.load(std::memory_order_acquire)) {
    return;
  }
  if (!submission_open_) {
    // Already executed (EndSubmission ran since the request).
    readback_ensure_submit_request_.store(false, std::memory_order_release);
    return;
  }
  if (active_occlusion_query_.valid || !CanEndSubmissionImmediately()) {
    return;
  }
  readback_ensure_submit_request_.store(false, std::memory_order_release);
  EndSubmission(false);
  readback_ensure_counters_.submits.fetch_add(1, std::memory_order_relaxed);
}

void D3D12CommandProcessor::OnIdlePoll() {
  HonourReadbackEnsureSubmitRequest();
  if (deferred_memory_writes_pending_) {
    fence_poll_gate_.ShouldPoll(FencePollPoint::kIdle, [] { return rex::perf::ReadTsc(); });
    ServiceDeferredFenceWrites(true, true);
  }
}

namespace {
// Waiting with the deferred fence head in the open submission while an
// occlusion query is active: end the submission anyway after this long
// (ending it closes the query early; never ending it could deadlock).
constexpr uint64_t kFenceDeferQueryGraceUs = 2000;
}  // namespace

bool D3D12CommandProcessor::FenceDeferEnabled() {
  const bool enabled = REXCVAR_GET(d3d12_fence_write_deferred);
  if (enabled != fence_defer_was_enabled_) {
    fence_defer_was_enabled_ = enabled;
    if (enabled) {
      fence_defer_queue_.RestartLines();
    }
    REXGPU_INFO(
        "MCLA_READBACK_SYNC v=1 kind=fence_defer phase={} frame={} queue={} submission={} "
        "open={}",
        enabled ? "start" : "stop", frame_current_, fence_defer_queue_.size(), submission_current_,
        int(submission_open_));
  }
  return enabled;
}

bool D3D12CommandProcessor::DeferGuestFenceWrite(uint32_t address, uint32_t value) {
  const bool enabled = FenceDeferEnabled();
  if (!ShouldDeferFenceWrite(enabled, fence_defer_queue_.empty()) || !submission_fence_) {
    return false;
  }
  DeferredFenceWrite write;
  write.address = address;
  write.value = value;
  write.submission = DeferredFenceTargetSubmission(submission_open_, submission_current_);
  write.frame = frame_current_;
  write.parse_us = LiveryDiag2NowUs();
  const uint64_t completed = submission_fence_->GetCompletedValue();
  if (!fence_defer_queue_.Push(write, completed)) {
    // l88 (KI-074): the caller stores the fence now; the read-back copies it
    // covers go first with d3d12_readback_fenced_delivery.
    if (REXCVAR_GET(d3d12_readback_fenced_delivery)) {
      DeliverCompletedReadbacks(completed);
    }
    if (readback_pending_.OldestUndeliveredSubmission() <= write.submission) {
      ++readback_fenced_counters_.fence_before_data;
    }
    return false;
  }
  deferred_memory_writes_pending_ = true;
  const DeferredFenceWrite& queued = fence_defer_queue_.back();
  if (queued.seq < kFenceDeferLines) {
    REXGPU_INFO(
        "MCLA_READBACK_SYNC v=1 kind=fence_defer phase=parse seq={} frame={} addr={:08X} "
        "value={:08X} submission={} current={} open={} completed={} queue={}",
        queued.seq, frame_current_, address, value, queued.submission, submission_current_,
        int(submission_open_), completed, fence_defer_queue_.size());
  }
  return true;
}

void D3D12CommandProcessor::FlushDeferredFenceWrites(uint64_t completed, bool waiting) {
  if (fence_defer_queue_.empty()) {
    deferred_memory_writes_pending_ = false;
    return;
  }
  // l88 (KI-074): with d3d12_readback_fenced_delivery the completed read-back
  // copies reach guest memory before any fence below is stored; in both arms
  // a store while an older tracked copy is undelivered is counted.
  uint64_t oldest_undelivered = UINT64_MAX;
  if (fence_defer_queue_.head_submission() <= completed) {
    if (REXCVAR_GET(d3d12_readback_fenced_delivery)) {
      DeliverCompletedReadbacks(completed);
    }
    oldest_undelivered = readback_pending_.OldestUndeliveredSubmission();
  }
  fence_defer_queue_.Flush(
      completed, frame_current_, LiveryDiag2NowUs(), waiting,
      [&](const DeferredFenceWrite& w, uint64_t frames, uint64_t us) {
        if (oldest_undelivered <= w.submission) {
          ++readback_fenced_counters_.fence_before_data;
        }
        StoreDeferredGuestWrite(w.address, w.value);
        if (w.seq < kFenceDeferLines) {
          REXGPU_INFO(
              "MCLA_READBACK_SYNC v=1 kind=fence_defer phase=write seq={} frame={} "
              "parse_frame={} frames={} us={} addr={:08X} value={:08X} submission={} "
              "completed={} waiting={} queue_left={}",
              w.seq, frame_current_, w.frame, frames, us, w.address, w.value, w.submission,
              completed, int(waiting), fence_defer_queue_.size() - 1);
        }
      });
  deferred_memory_writes_pending_ = !fence_defer_queue_.empty();
}

void D3D12CommandProcessor::DeliverCompletedReadbacks(uint64_t completed) {
  // Every tracked copy has a submission above the completed value seen when
  // it was tracked (recorded into the open submission, or an unfenced slot).
  if (completed <= readback_fenced_completed_seen_) {
    return;
  }
  readback_fenced_completed_seen_ = completed;
  rex::perf::ScopedPerfRegion perf_memcpy(perf_split_active_,
                                          rex::perf::PerfRegion::kReadbackMemcpy);
  uint64_t start_ns = ReadbackNowNs();
  uint64_t bytes = 0;
  size_t delivered = readback_pending_.DeliverCompleted(
      completed, LiveryDiag2NowUs(), [&](uint32_t base, const void* source, uint32_t length) {
        uint8_t* destination = memory_->TranslatePhysical(base);
        if (destination && source) {
          std::memcpy(destination, source, length);
          bytes += length;
          if (read_watch_was_enabled_) {
            // l92: armed below, outside the pending table lock.
            read_watch_delivered_.emplace_back(base, length);
          }
        }
      });
  for (const auto& [base, length] : read_watch_delivered_) {
    ReadWatchDeliver(MakeReadbackResolveKey(base, length), base, length);
  }
  read_watch_delivered_.clear();
  if (delivered) {
    readback_counters_.memcpy_ns += ReadbackNowNs() - start_ns;
    readback_counters_.bytes_cpu_copied += bytes;
    if (perf_split_active_) {
      perf_split_active_->counters.readback_bytes += bytes;
    }
  }
}

void D3D12CommandProcessor::ReadWatchDeliver(uint64_t key, uint32_t base, uint32_t length) {
  if (!memory_ || !REXCVAR_GET(d3d12_readback_read_watch)) {
    return;
  }
  memory_->ReadWatchDeliver(key, base, length,
                            read_watch_arm_allowed_.load(std::memory_order_relaxed));
}

namespace {
// l92: "module+0xRVA" of a host address (file name only, never a path).
std::string ReadWatchHostModule(uint64_t host_pc, bool* main_module) {
  *main_module = false;
  HMODULE module = nullptr;
  if (!host_pc ||
      !GetModuleHandleExW(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCWSTR>(uintptr_t(host_pc)), &module) ||
      !module) {
    return fmt::format("?+0x{:X}", host_pc);
  }
  *main_module = module == GetModuleHandleW(nullptr);
  wchar_t path[MAX_PATH] = {};
  const DWORD length = GetModuleFileNameW(module, path, MAX_PATH);
  std::string name;
  for (DWORD i = 0; i < length && i < MAX_PATH; ++i) {
    if (path[i] == L'\\' || path[i] == L'/') {
      name.clear();
    } else {
      name += path[i] < 0x80 ? char(path[i]) : '?';
    }
  }
  if (name.empty()) {
    name = "?";
  }
  return fmt::format("{}+0x{:X}", name, host_pc - uint64_t(reinterpret_cast<uintptr_t>(module)));
}
}  // namespace

void D3D12CommandProcessor::ReadWatchService(bool minute) {
  if (!memory_) {
    return;
  }
  const bool on = REXCVAR_GET(d3d12_readback_read_watch);
  if (on != read_watch_was_enabled_) {
    read_watch_was_enabled_ = on;
    REXGPU_INFO("MCLA_RB_READ v={} kind={} frame={} line_cap={} fault_cap={}",
                rex::memory::kReadWatchLineVersion, on ? "start" : "stop", frame_current_,
                rex::memory::kReadWatchLineCapPerMinute, rex::memory::kReadWatchFaultCapPerMinute);
    if (on) {
      read_watch_budget_ = {};
      read_watch_minute_keys_.clear();
      read_watch_minute_readers_.clear();
      memory_->ReadWatchTakeCounters();
    }
  }
  const bool active = memory_->ReadWatchActive();
  if (!on && active) {
    // Switched off (or armed by a late ensure call): every page back.
    memory_->ReadWatchDisarmAll();
  }
  if (on) {
    memory_->ReadWatchSetClock(frame_current_, submission_current_);
  }
  if (on || active) {
    read_watch_hits_scratch_.clear();
    memory_->ReadWatchTakeHits(read_watch_hits_scratch_);
    for (const rex::memory::ReadWatchHit& hit : read_watch_hits_scratch_) {
      read_watch_budget_.NoteFaults(1);
      ++read_watch_minute_keys_[hit.key];
      bool main_module = false;
      const std::string host = ReadWatchHostModule(hit.host_pc, &main_module);
      uint32_t guest_function = 0;
      uint64_t guest_offset = 0;
      const bool resolved =
          main_module && memory_->NearestGuestFunction(hit.host_pc, &guest_function, &guest_offset);
      ++read_watch_minute_readers_[resolved ? fmt::format("{:08X}", guest_function) : host];
      if (read_watch_budget_.TakeLine()) {
        REXGPU_INFO(
            "MCLA_RB_READ v={} key={:08X}:{} addr={:08X} phys={:08X} in_range={} write={} "
            "guest_pc={:08X} guest_fn_host_off=0x{:X} host_pc={} lr={:08X} thread={} "
            "host_thread={} frame={} age_frames={} age_submissions={} collateral={}",
            rex::memory::kReadWatchLineVersion, ReadbackKeyAddress(hit.key),
            ReadbackKeyLength(hit.key), hit.fault_guest, hit.fault_physical, int(hit.in_range),
            int(hit.is_write), resolved ? guest_function : 0u, resolved ? guest_offset : 0, host,
            uint32_t(hit.guest_lr), hit.guest_thread, hit.host_thread, hit.fault_frame,
            rex::memory::ReadWatchAge(hit.fault_frame, hit.deliver_frame),
            rex::memory::ReadWatchAge(hit.fault_submission, hit.deliver_submission),
            hit.collateral);
      }
    }
    read_watch_arm_allowed_.store(read_watch_budget_.ArmAllowed(), std::memory_order_relaxed);
  }
  if (!minute) {
    return;
  }
  const rex::memory::ReadWatchCounters c = memory_->ReadWatchTakeCounters();
  if (on || c.deliveries || c.faults || !read_watch_minute_keys_.empty()) {
    REXGPU_INFO(
        "MCLA_RB_READ v={} kind=minute frame={} on={} rb_read_faults={} rb_read_writes={} "
        "rb_read_collateral={} deliveries={} arms={} refreshes={} suppressed={} full={} "
        "arm_pages={} arm_shared_pages={} arm_mismatch_pages={} protect_calls={} "
        "restore_calls={} protect_failures={} hits_dropped={} lines={} lines_dropped={} "
        "armed_keys={} keys_hit={} top_keys={} top_readers={}",
        rex::memory::kReadWatchLineVersion, frame_current_, int(on), c.faults, c.write_faults,
        c.collateral, c.deliveries, c.arms, c.refreshes, c.suppressed, c.full, c.arm_pages,
        c.arm_shared_pages, c.arm_mismatch_pages, c.protect_calls, c.restore_calls,
        c.protect_failures, c.hits_dropped, read_watch_budget_.lines,
        read_watch_budget_.lines_dropped, memory_->ReadWatchArmedKeys(),
        read_watch_minute_keys_.size(),
        rex::memory::FormatReadWatchTop(read_watch_minute_keys_, 8,
                                        [](uint64_t key) {
                                          return fmt::format("{:08X}:{}", ReadbackKeyAddress(key),
                                                             ReadbackKeyLength(key));
                                        }),
        rex::memory::FormatReadWatchTop(read_watch_minute_readers_, 8,
                                        [](const std::string& reader) { return reader; }));
  }
  read_watch_budget_.ResetMinute();
  read_watch_minute_keys_.clear();
  read_watch_minute_readers_.clear();
  read_watch_arm_allowed_.store(true, std::memory_order_relaxed);
}

void D3D12CommandProcessor::ServiceDeferredFenceWritesGated(FencePollPoint point, bool waiting,
                                                            bool may_submit) {
  if (!fence_poll_gate_.ShouldPoll(point, [] { return rex::perf::ReadTsc(); })) {
    ++packet_counters_.fence_polls_skipped;
    return;
  }
  const bool draw = point == FencePollPoint::kDraw;
  if (draw) {
    ++packet_counters_.fence_polls_draw;
  } else {
    ++packet_counters_.fence_polls_pkt;
  }
  rex::perf::PerfSplitAccumulator* perf = perf_split_active_;
  if (!perf || !packet_sampler_.Next()) {
    ServiceDeferredFenceWrites(waiting, may_submit);
    return;
  }
  const uint64_t start = rex::perf::ReadTsc();
  const uint64_t charged = perf->charged;
  ServiceDeferredFenceWrites(waiting, may_submit);
  const uint64_t end = rex::perf::ReadTsc();
  const uint64_t duration = end >= start ? end - start : 0;
  const uint64_t nested = perf->charged - charged;
  const uint64_t ticks = duration > nested ? duration - nested : 0;
  if (draw) {
    ++packet_counters_.fence_poll_draw_sampled;
    packet_counters_.fence_poll_draw_ticks += ticks;
  } else {
    ++packet_counters_.fence_poll_pkt_sampled;
    packet_counters_.fence_poll_pkt_ticks += ticks;
  }
}

void D3D12CommandProcessor::ServiceDeferredFenceWrites(bool waiting, bool may_submit) {
  if (!submission_fence_) {
    return;
  }
  // M11 l96 census: one completed-value read per service.
  ++packet_counters_.fence_polls;
  const uint64_t completed = submission_fence_->GetCompletedValue();
  FlushDeferredFenceWrites(completed, waiting);
  if (fence_defer_queue_.empty()) {
    fence_defer_query_block_us_ = 0;
    return;
  }
  if (!may_submit || PlanDeferredFenceProgress(fence_defer_queue_.head_submission(),
                                               submission_open_, submission_current_, completed,
                                               waiting) != DeferredFenceAction::kEndSubmission) {
    fence_defer_query_block_us_ = 0;
    return;
  }
  if (!CanEndSubmissionImmediately()) {
    // Pipeline creation in flight: it finishes on its own threads; retry.
    return;
  }
  if (active_occlusion_query_.valid) {
    if (!waiting) {
      return;
    }
    const uint64_t now_us = LiveryDiag2NowUs();
    if (!fence_defer_query_block_us_) {
      fence_defer_query_block_us_ = now_us;
      return;
    }
    if (now_us - fence_defer_query_block_us_ < kFenceDeferQueryGraceUs) {
      return;
    }
  }
  if (ShouldCoalesceFenceEarlySubmit(
          uint32_t(std::max(REXCVAR_GET(d3d12_fence_defer_min_gap_us), int32_t(0))),
          submission_begin_us_, LiveryDiag2NowUs())) {
    // A later poll point retries (the idle wait polls every 1 ms while the
    // head is in the open submission).
    fence_defer_queue_.NoteEarlyCoalesced();
    return;
  }
  fence_defer_query_block_us_ = 0;
  if (EndSubmissionFor(waiting ? SubmissionEndReason::kIdle : SubmissionEndReason::kFenceEarly)) {
    fence_defer_queue_.NoteEarlySubmit();
  }
  // A fast GPU may already be done; store without waiting.
  FlushDeferredFenceWrites(submission_fence_->GetCompletedValue(), waiting);
}

void D3D12CommandProcessor::PollDeferredMemoryWrites(bool waiting) {
  // Called by WAIT_REG_MEM only since l96 (packet boundaries use
  // PollDeferredMemoryWritesAtPacket): always polls.
  fence_poll_gate_.ShouldPoll(FencePollPoint::kWaitRegMem, [] { return rex::perf::ReadTsc(); });
  // Packet boundaries only flush; WAIT_REG_MEM (waiting) may also submit.
  ServiceDeferredFenceWrites(waiting, waiting);
}

void D3D12CommandProcessor::PollDeferredMemoryWritesAtPacket() {
  // M11 l96: an optional poll point (cp_fence_poll_interval); only flushes.
  ServiceDeferredFenceWritesGated(FencePollPoint::kPacket, false, false);
}

bool D3D12CommandProcessor::WaitIdleForDeferredMemoryWrites(rex::thread::WaitHandle* wake) {
  fence_poll_gate_.ShouldPoll(FencePollPoint::kIdle, [] { return rex::perf::ReadTsc(); });
  ServiceDeferredFenceWrites(true, true);
  if (fence_defer_queue_.empty() || !submission_fence_ || !fence_defer_event_) {
    return false;
  }
  const uint64_t head = fence_defer_queue_.head_submission();
  HANDLE handles[2] = {fence_defer_event_, wake ? HANDLE(wake->native_handle()) : nullptr};
  if (head < submission_current_) {
    if (FAILED(submission_fence_->SetEventOnCompletion(head, fence_defer_event_))) {
      return false;
    }
    // Wakes on the fence or on new ring data (also a CallInThread), bounded
    // like the plain idle wait; alertable like it.
    WaitForMultipleObjectsEx(handles[1] ? 2 : 1, handles, FALSE, 5, TRUE);
  } else if (handles[1]) {
    // Still in the open submission (it could not be ended yet): a short
    // wait for new ring data, then retry.
    WaitForSingleObjectEx(handles[1], 1, TRUE);
  } else {
    return false;
  }
  ServiceDeferredFenceWrites(true, true);
  return true;
}

bool D3D12CommandProcessor::ReadbackRangeBridge::QueryRange(uint32_t guest_phys, uint32_t len,
                                                            rex::gpu::ReadbackRangeInfo* out) {
  return processor_.readback_pending_.Query(guest_phys, len, out);
}

rex::gpu::ReadbackSyncEnsureResult D3D12CommandProcessor::ReadbackRangeBridge::EnsureRange(
    uint32_t guest_phys, uint32_t len, uint32_t timeout_ms) {
  // Runs on the caller's thread: only the pending table (its lock), the
  // fence (free-threaded) and guest memory are touched.
  D3D12CommandProcessor& p = processor_;
  ReadbackEnsureCounters& counters = p.readback_ensure_counters_;
  counters.calls.fetch_add(1, std::memory_order_relaxed);
  rex::gpu::ReadbackSyncEnsureResult result;
  ID3D12Fence* fence = p.submission_fence_;
  if (!fence) {
    return result;
  }
  // A thread's own event, never closed: a timed-out SetEventOnCompletion
  // may set it later, which the re-poll below absorbs.
  thread_local HANDLE wait_event = CreateEvent(nullptr, FALSE, FALSE, nullptr);
  uint64_t start_us = LiveryDiag2NowUs();
  uint64_t budget_us = uint64_t(timeout_ms) * 1000;
  uint64_t first_key = 0;
  bool first_unsubmitted = false;
  bool by_cp = false;
  bool any_delivered = false;
  // Newest pending copy first; a superseded copy retries with the newer
  // one, then the next overlapping key. Bounded by the timeout and a count.
  for (int attempt = 0; attempt < 8; ++attempt) {
    ReadbackPendingRef ref;
    if (!p.readback_pending_.FindPending(guest_phys, len, &ref)) {
      break;
    }
    if (!result.pending) {
      result.pending = true;
      first_key = ref.key;
      first_unsubmitted = ref.unsubmitted;
      counters.pending.fetch_add(1, std::memory_order_relaxed);
    }
    ReadbackEnsureStep step = PlanReadbackEnsure(ref.submission, fence->GetCompletedValue(),
                                                 p.readback_pending_.next_submission());
    if (step == ReadbackEnsureStep::kRequestSubmitThenWait) {
      p.readback_ensure_submit_request_.store(true, std::memory_order_release);
      counters.submit_requests.fetch_add(1, std::memory_order_relaxed);
    }
    if (step != ReadbackEnsureStep::kDeliverNow) {
      bool reached = fence->GetCompletedValue() >= ref.submission;
      while (!reached && wait_event) {
        uint64_t elapsed_us = LiveryDiag2NowUs() - start_us;
        if (elapsed_us >= budget_us) {
          break;
        }
        if (FAILED(fence->SetEventOnCompletion(ref.submission, wait_event))) {
          break;
        }
        WaitForSingleObject(wait_event, DWORD((budget_us - elapsed_us + 999) / 1000));
        reached = fence->GetCompletedValue() >= ref.submission;
      }
      if (!reached) {
        result.timed_out = true;
        break;
      }
    }
    ReadbackDeliverResult delivered = p.readback_pending_.DeliverPending(
        ref, [&](uint32_t base, const void* source, uint32_t length) {
          uint8_t* destination = p.memory_->TranslatePhysical(base);
          if (destination && source) {
            std::memcpy(destination, source, length);
          }
        });
    if (delivered == ReadbackDeliverResult::kDelivered) {
      any_delivered = true;
      p.ReadWatchDeliver(ref.key, ReadbackKeyAddress(ref.key), ReadbackKeyLength(ref.key));
    } else if (delivered == ReadbackDeliverResult::kAlreadyDelivered) {
      any_delivered = true;
      by_cp = true;
    }
  }
  uint64_t waited_us = LiveryDiag2NowUs() - start_us;
  result.waited_us = uint32_t(std::min<uint64_t>(waited_us, UINT32_MAX));
  result.waited_ms = uint32_t(std::min<uint64_t>((waited_us + 999) / 1000, UINT32_MAX));
  result.delivered = any_delivered && !result.timed_out;
  if (result.pending) {
    counters.CountWait(waited_us);
  }
  if (result.delivered) {
    counters.delivered.fetch_add(1, std::memory_order_relaxed);
    if (by_cp) {
      counters.delivered_by_cp.fetch_add(1, std::memory_order_relaxed);
    }
  }
  if (result.timed_out) {
    counters.timeouts.fetch_add(1, std::memory_order_relaxed);
  }
  if (result.pending && p.readback_pending_.TakeEnsureLine(first_key, kReadbackEnsureLinesPerKey)) {
    REXGPU_INFO(
        "MCLA_READBACK_SYNC v=1 kind=ensure key_base={:08X} key_len={} base={:08X} len={} "
        "unsubmitted={} timeout_ms={} waited_us={} delivered={} by_cp={} timed_out={}",
        uint32_t(first_key >> 32), uint32_t(first_key), guest_phys, len, int(first_unsubmitted),
        timeout_ms, waited_us, int(result.delivered), int(by_cp), int(result.timed_out));
  }
  return result;
}

void D3D12CommandProcessor::MaybeKickReadbackSyncSubmission() {
  // Cheap early outs on the draw path (the remembered switch states are
  // refreshed by every read-back resolve and every frame end).
  if (!readback_sync_targeted_was_enabled_ || !readback_sync_was_enabled_ || !submission_open_) {
    return;
  }
  ReadbackKickInput in;
  in.targeted = REXCVAR_GET(d3d12_readback_sync_targeted);
  in.sync_enabled = REXCVAR_GET(d3d12_readback_sync_composite);
  in.kick_draws = uint32_t(std::max(REXCVAR_GET(d3d12_readback_sync_kick_draws), int32_t(0)));
  in.submission_open = submission_open_;
  in.draws_in_submission = readback_sync_submission_draws_;
  if (!in.kick_draws || in.draws_in_submission < in.kick_draws) {
    return;
  }
  in.can_end_immediately = CanEndSubmissionImmediately();
  in.occlusion_query_active = active_occlusion_query_.valid;
  in.submission_completed = submission_fence_->GetCompletedValue();
  in.submission_current = submission_current_;
  if (!ShouldKickReadbackSyncSubmission(in)) {
    return;
  }
  uint64_t kick_start_us = LiveryDiag2NowUs();
  EndSubmissionFor(SubmissionEndReason::kDrawFull);
  readback_sync_minute_.kick_us += LiveryDiag2NowUs() - kick_start_us;
  ++readback_sync_minute_.kicks;
}

void D3D12CommandProcessor::LiveryDiag2OnPipelineWait(void* pipeline_handle, uint64_t wait_us,
                                                      PendingWaitResult result, bool window) {
  LiveryDiag2Counters& c = livery_diag2_minute_;
  ++c.pipeline_waits;
  uint64_t frame = frame_current_;
  livery_diag2_pipeline_waits_.Add(frame, wait_us);
  if (!IsLongPipelineWait(wait_us)) {
    return;
  }
  ++c.long_pipeline_waits;
  c.long_pipeline_wait_us += wait_us;
  const RegisterFile& regs = *register_file_;
  reg::RB_COLOR_INFO color_info = regs.Get<reg::RB_COLOR_INFO>();
  reg::RB_DEPTH_INFO depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  uint32_t rt0_base = color_info.color_base;
  livery_diag2_pending_waits_.Add(rt0_base, frame, g_mcla_frame_draws, wait_us);
  if (!livery_diag2_wait_lines_.Allow(LiveryDiagNowMs())) {
    return;
  }
  PipelineCache::PipelineDiagHashes hashes =
      pipeline_cache_->GetPipelineDiagHashes(pipeline_handle);
  REXGPU_INFO(
      "MCLA_LIVERY_DIAG2 v=1 kind=pso_wait frame={} draw={} wait_us={} result={} mode={} "
      "rt0_base={} rt0_fmt={} depth_base={} pso={:016X} vs={:016X} ps={:016X} cp_wait5_us={}",
      frame, g_mcla_frame_draws, wait_us, PendingWaitResultName(result),
      window ? "window" : "always", rt0_base, uint32_t(color_info.color_format),
      uint32_t(depth_info.depth_base), hashes.description, hashes.vertex_shader,
      hashes.pixel_shader,
      livery_diag2_fence_waits_.SumUs(frame) + livery_diag2_pipeline_waits_.SumUs(frame));
}

std::string D3D12CommandProcessor::LiveryDiag2MinuteReport() {
  const LiveryDiag2Counters& c = livery_diag2_minute_;
  LiveryDiag2TextureTracker::Counters t = livery_diag2_textures_.TakeCounters();
  std::string report = fmt::format(
      "MCLA_LIVERY_DIAG2 v=1 kind=minute frame={} resolves={} sporadic={} sporadic_not_copied={} "
      "sporadic_read_prev={} sporadic_read_prev_unfenced={} sporadic_read_prev_unwritten={} "
      "sporadic_new_slot={} "
      "overlapping_resolves={} pipeline_waits={} long_waits={} long_wait_us={} "
      "wait_resolves={} composite_resolves={} composite_not_copied={} composite_read_prev={} "
      "tex_loads_tracked={} tex_loads_rb_overlap={} tex_loads_atlas={} "
      "tex_reloads_without_inval={} tex_invals={} tex_invals_by_gpu={} tex_expired={} "
      "tex_waiting={} resolve2_suppressed={} overlap_suppressed={} pso_wait_suppressed={} "
      "wait_resolve_suppressed={} composite_suppressed={} tex_load_suppressed={} "
      "tex_inval_suppressed={}",
      frame_current_, c.resolves, c.sporadic_resolves, c.sporadic_not_copied, c.sporadic_read_prev,
      c.sporadic_read_prev_unfenced, c.sporadic_read_prev_unwritten, c.sporadic_new_slot,
      c.overlapping_resolves, c.pipeline_waits, c.long_pipeline_waits, c.long_pipeline_wait_us,
      c.wait_resolves, c.composite_resolves, c.composite_not_copied, c.composite_read_prev,
      t.loads_tracked, t.loads_readback_overlap, t.loads_atlas_shape,
      t.reloads_without_invalidation, t.invalidations, t.invalidations_by_gpu, t.expired,
      livery_diag2_textures_.waiting_loads(), livery_diag2_resolve_lines_.TakeSuppressed(),
      livery_diag2_overlap_lines_.TakeSuppressed(), livery_diag2_wait_lines_.TakeSuppressed(),
      livery_diag2_wait_resolve_lines_.TakeSuppressed(),
      livery_diag2_composite_lines_.TakeSuppressed(), t.load_lines_suppressed,
      t.invalidation_lines_suppressed);
  livery_diag2_minute_ = {};
  return report;
}

std::string D3D12CommandProcessor::LiveryDiagMinuteReport() {
  const LiveryDiagCounters& c = livery_diag_minute_;
  std::string report = fmt::format(
      "MCLA_LIVERY_DIAG v=1 kind=minute frame={} pso_pending_skip_per_minute={} "
      "pso_failed_skip={} resolves={} scaled_resolves={} h3_resolves={} copies_now={} "
      "copies_deferred={} copies_skipped={} reads_prev_slot={} reads_prev_slot_unfenced={} "
      "reads_prev_slot_unwritten={} "
      "resolves_after_skip={} skip_lines_suppressed={} resolve_lines_suppressed={}",
      frame_current_, c.pso_pending_skips, c.pso_failed_skips, c.resolves, c.scaled_resolves,
      c.h3_resolves, c.copies_now, c.copies_deferred, c.copies_skipped, c.reads_previous_slot,
      c.reads_previous_slot_unfenced, c.reads_previous_slot_unwritten, c.resolves_after_skip,
      livery_diag_skip_lines_.TakeSuppressed(), livery_diag_resolve_lines_.TakeSuppressed());
  livery_diag_minute_ = {};
  return report;
}

namespace {
// GetThreadTimes in 100 ns units; false when the handle is null or the call
// fails.
bool PerfSplitThreadTimes(HANDLE thread, uint64_t& user_100ns, uint64_t& kernel_100ns) {
  if (!thread) {
    return false;
  }
  FILETIME creation{}, exit{}, kernel{}, user{};
  if (!GetThreadTimes(thread, &creation, &exit, &kernel, &user)) {
    return false;
  }
  user_100ns = (uint64_t(user.dwHighDateTime) << 32) | user.dwLowDateTime;
  kernel_100ns = (uint64_t(kernel.dwHighDateTime) << 32) | kernel.dwLowDateTime;
  return true;
}
}  // namespace

rex::perf::PerfSplitInputs D3D12CommandProcessor::PerfSplitCollectInputs() {
  rex::perf::PerfSplitInputs in;
  in.steady_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                              std::chrono::steady_clock::now().time_since_epoch())
                              .count());
  in.tsc = rex::perf::ReadTsc();
  in.counters = perf_split_.counters;
  {
    // M11-016 counters (always counted; the split reports their deltas).
    FetchIdentityCounters fetch = fetch_identity_counters_;
    if (texture_cache_) {
      fetch += texture_cache_->fetch_identity_counters();
      in.counters.tex_gen_bumps = texture_cache_->fetch_identity_generation_bumps();
    }
    in.counters.fetch_dw_written = fetch.fetch_dw_written;
    in.counters.fetch_dw_unchanged = fetch.fetch_dw_unchanged;
    in.counters.tex_slots = fetch.tex_slots;
    in.counters.tex_key_changed = fetch.tex_key_changed;
    in.counters.tex_memo_hit = fetch.tex_memo_hit;
    in.counters.tex_memo_miss = fetch.tex_memo_miss;
    in.counters.tex_memo_mismatch = fetch.tex_memo_mismatch;
    in.counters.smp_memo_hit = fetch.smp_memo_hit;
    in.counters.smp_memo_miss = fetch.smp_memo_miss;
  }
  in.counters.regs_bulk = bulk_register_counters_.regs_bulk;
  in.counters.regs_single = bulk_register_counters_.regs_single;
  in.counters.bulk_runs = bulk_register_counters_.bulk_runs;
  // M11 l96 census and the CP thread's cycle count.
  in.counters.packets = packet_counters_;
  {
    ULONG64 cycles = 0;
    if (QueryThreadCycleTime(GetCurrentThread(), &cycles)) {
      in.cp_cycles = cycles;
    }
  }
  PerfSplitThreadTimes(GetCurrentThread(), in.cp_user_100ns, in.cp_kernel_100ns);
  PerfSplitThreadTimes(static_cast<HANDLE>(deferred_command_list_.WorkerNativeHandle()),
                       in.replay_user_100ns, in.replay_kernel_100ns);
  in.replay_us = DeferredCommandList::TotalReplayMicroseconds();

  const uint32_t render_tid = rex::perf::PerfSplitRenderThreadId();
  if (render_tid != perf_split_render_thread_tid_) {
    if (perf_split_render_thread_) {
      CloseHandle(static_cast<HANDLE>(perf_split_render_thread_));
      perf_split_render_thread_ = nullptr;
    }
    perf_split_render_thread_tid_ = render_tid;
    if (render_tid) {
      perf_split_render_thread_ = OpenThread(THREAD_QUERY_LIMITED_INFORMATION, FALSE, render_tid);
    }
  }
  in.render_tid = render_tid;
  in.render_handle = rex::perf::PerfSplitRenderGuestHandle();
  in.render_times_valid = PerfSplitThreadTimes(static_cast<HANDLE>(perf_split_render_thread_),
                                               in.render_user_100ns, in.render_kernel_100ns);
  in.render_wait_ticks = rex::perf::RenderSerialWaitTicksTotal();
  in.render_poll_ticks = rex::perf::RenderSerialPollTicksTotal();

  const GraphicsPerformanceDiagnosticSnapshot snapshot =
      CommandProcessor::GetPerformanceDiagnosticSnapshot();
  in.ring_idle_us = snapshot.command_ring_idle_us;
  in.wrm_total_us = snapshot.command_wait_reg_mem_us;
  in.wrm_memory_us = snapshot.command_wait_reg_mem_memory_us;
  in.draw_packet_us = snapshot.command_draw_packet_us;
  in.watch_arm_us = snapshot.memory_watch_arm_us;
  in.watch_disarm_us = snapshot.memory_watch_disarm_us;
  in.write_fault_us = snapshot.memory_non_mmio_write_fault_us;
  if (submission_timestamp_frequency_) {
    in.gpu_busy_us = perf_gpu_busy_ticks_total_ * 1000000 / submission_timestamp_frequency_;
  }
  in.gpu_submissions = perf_gpu_busy_submissions_total_;
  return in;
}

void D3D12CommandProcessor::PerfSplitEmit(const std::string& reason) {
  // Timed into the next window (emit_ms), nested in the submission region.
  rex::perf::ScopedPerfRegion perf_emit(perf_split_active_, rex::perf::PerfRegion::kEmit);
  const rex::perf::PerfSplitInputs current = PerfSplitCollectInputs();
  rex::perf::PerfSplitWindow window =
      rex::perf::ComputePerfSplitWindow(perf_split_previous_, current, perf_split_mode_);
  window.seq = ++perf_split_seq_;
  window.reason = reason;
  window.sample_div = perf_split_mode_ >= 2 ? 1 : rex::perf::kPerfSplitSampleDivisor;
  REXGPU_INFO("{}", rex::perf::FormatPerfSplitLine(window));
  {
    // M11 l96: the census detail of the same window.
    CpPacketsLineOptions options;
    options.fence_poll_interval = fence_poll_gate_.interval();
    options.draw_packet_tsc = draw_packet_tsc_;
    options.im_memo = shader_load_memo_on_;
    options.im_memo_verify = shader_load_memo_verify_;
    REXGPU_INFO("{}", FormatCpPacketsLine(reason, window.seq, perf_split_previous_.counters.packets,
                                          current.counters.packets, window.tsc_mhz, options,
                                          ReadCpSchedstat()));
  }
  {
    // M11 l100: the levers of the same window.
    CpL100Options options;
    options.reg_skip = reg_skip_;
    options.reg_skip_verify = reg_skip_verify_;
    options.draw_fast_verify = draw_fast_verify_;
    const uint64_t cb_now = current.counters.packets.cb_uploads;
    const uint64_t cb_before = perf_split_previous_.counters.packets.cb_uploads;
    const CpL100Counters snapshot = L100Snapshot();
    REXGPU_INFO("{}", FormatCpL100Line(reason, window.seq, l100_previous_, snapshot,
                                       cb_now >= cb_before ? cb_now - cb_before : 0, options));
    l100_previous_ = snapshot;
  }
  {
    // M11 l101: the texture memo and the render-target Update memo of the
    // same window.
    if (texture_cache_) {
      const TexMemoCounters tex = texture_cache_->tex_memo_counters();
      REXGPU_INFO(
          "{}", FormatTexMemoLine(reason, window.seq, tex_memo_previous_, tex, tex_memo_options_));
      tex_memo_previous_ = tex;
    }
    REXGPU_INFO("{}", FormatCpL101Line(reason, window.seq, rt_memo_previous_, rt_memo_counters_,
                                       rt_memo_options_));
    rt_memo_previous_ = rt_memo_counters_;
    // M11 l118: the second level and the per-input census.
    REXGPU_INFO("{}", FormatCpL118Line(reason, window.seq, rt_census_previous_, rt_census_counters_,
                                       rt_memo2_options_));
    rt_census_previous_ = rt_census_counters_;
    // M11 l118: the vertex-slot skips of the same window.
    REXGPU_INFO("{}", FormatVbLine(reason, window.seq, vb_previous_, vb_counters_, vb_validate_));
    vb_previous_ = vb_counters_;
  }
  if (shared_memory_) {
    // M11 l119: shared-memory requests, uploads, protection calls, faults and
    // the census of the same window (MCLA_VB above holds the vertex slots).
    shm::LineOptions options;
    options.census = shared_memory_->ShmCensusOn();
    options.single_fast = REXCVAR_GET(shared_memory_single_range_fast);
    options.invalidate_unwatched = REXCVAR_GET(memory_invalidate_unwatched);
    options.page_size_log2 = uint32_t(rex::log2_ceil(uint32_t(rex::memory::page_size())));
    if (!shm_config_logged_ || options.census != shm_options_logged_.census ||
        options.single_fast != shm_options_logged_.single_fast ||
        options.invalidate_unwatched != shm_options_logged_.invalidate_unwatched) {
      REXGPU_INFO("{}", shm::FormatShmConfigLine(options, frame_current_));
      shm_options_logged_ = options;
      shm_config_logged_ = true;
    }
    const shm::Counters snapshot = shared_memory_->ShmSnapshot();
    REXGPU_INFO("{}", shm::FormatShmLine(reason, window.seq, shm_previous_, snapshot,
                                         window.tsc_mhz, options));
    shm_previous_ = snapshot;
    // M11 l120 (a2): the hot set of the same window (while the mode is on or
    // verify, and once more after it was switched off).
    const shm_hot::Options& hot_options = shared_memory_->HotOptions();
    if (hot_options.mode != shm_hot::Mode::kOff || shm_hot_line_seen_) {
      const shm_hot::Counters hot = shared_memory_->HotSnapshot();
      REXGPU_INFO("{}", shm_hot::FormatLine(reason, window.seq, shm_hot_previous_, hot,
                                            window.tsc_mhz, hot_options));
      shm_hot_previous_ = hot;
      shm_hot_line_seen_ = hot_options.mode != shm_hot::Mode::kOff;
      // M11 l121: the first hot pages requested in the window and their
      // consumers (source, vertex fetch slot, requests, bytes, changes).
      uint64_t more = 0;
      shared_memory_->HotTakeWindowPages(shm_hot_window_pages_, &more);
      REXGPU_INFO("{}", shm_hot::FormatWindowPagesLine(reason, window.seq, shm_hot_window_pages_,
                                                       more, shm::kSourceNames, shm::kSourceCount));
    }
  }
  {
    // M11 l117: constant buffer reuse, index buffer view cache and narrow
    // texture binding reset of the same window.
    const CpL117Counters snapshot = L117Snapshot();
    REXGPU_INFO("{}",
                FormatCpL117Line(reason, window.seq, l117_previous_, snapshot, l117_options_));
    l117_previous_ = snapshot;
  }
  {
    // M11 l105: GPU time by category, the per-pixel counters and the tiling
    // audit of the same window.
    GpuCatLineOptions options;
    options.enabled = gpu_cat_enabled_;
    options.every = gpu_cat_recorder_.every();
    options.frequency = gpu_cat_frequency_;
    options.frames = current.counters.frames >= perf_split_previous_.counters.frames
                         ? current.counters.frames - perf_split_previous_.counters.frames
                         : 0;
    options.gpu_busy_us = current.gpu_busy_us >= perf_split_previous_.gpu_busy_us
                              ? current.gpu_busy_us - perf_split_previous_.gpu_busy_us
                              : 0;
    REXGPU_INFO("{}", FormatGpuCatLine(reason, window.seq, gpu_cat_times_previous_, gpu_cat_times_,
                                       gpu_cat_counters_previous_, gpu_cat_counters_, options));
    gpu_cat_times_previous_ = gpu_cat_times_;
    gpu_cat_counters_previous_ = gpu_cat_counters_;
    REXGPU_INFO(
        "{}{}",
        FormatGpuSurfLine(reason, window.seq, gpu_surf_previous_, gpu_surf_audit_.counters(),
                          gpu_surf_audit_.last_keys(), gpu_surf_audit_.last_key_count()),
        gpu_surf_audit_.TakeDrawsByKeyField(6));
    gpu_surf_previous_ = gpu_surf_audit_.counters();
    gpu_surf_audit_.ResetWindowMaxima();
    // M11 l107: the ownership-transfer census of the same window, with the
    // transfer categories' GPU ms per measured frame when they were timed.
    if (render_target_cache_) {
      double xfer_color_ms = -1.0;
      double xfer_depth_ms = -1.0;
      const uint64_t xfer_sampled =
          gpu_cat_times_.sampled_frames - gpu_cat_times_previous_xfer_.sampled_frames;
      if (xfer_sampled && gpu_cat_frequency_) {
        auto cat_ms = [&](GpuCat cat) {
          const size_t c = size_t(cat);
          return double(gpu_cat_times_.ticks[c] - gpu_cat_times_previous_xfer_.ticks[c]) * 1000.0 /
                 double(gpu_cat_frequency_) / double(xfer_sampled);
        };
        xfer_color_ms = cat_ms(GpuCat::kTransferColor);
        xfer_depth_ms = cat_ms(GpuCat::kTransferDepth) + cat_ms(GpuCat::kTransferStencilBit);
      }
      gpu_cat_times_previous_xfer_ = gpu_cat_times_;
      REXGPU_INFO("{}", render_target_cache_->TakeXferWindowLine(reason, window.seq, options.frames,
                                                                 xfer_color_ms, xfer_depth_ms));
      // M11 l108: MCLA_XFER_ELIDE while the elision or its verify is on.
      const std::string elide_line =
          render_target_cache_->TakeElideWindowLine(reason, window.seq, options.frames);
      if (!elide_line.empty()) {
        REXGPU_INFO("{}", elide_line);
      }
      // M11 l110: MCLA_XFER_EXTENT while the draw extent bound or its verify is on.
      const std::string extent_line =
          render_target_cache_->TakeExtentWindowLine(reason, window.seq, options.frames);
      if (!extent_line.empty()) {
        REXGPU_INFO("{}", extent_line);
      }
      // M11 l112 (KI-084): MCLA_XFER_BELOW, MCLA_XFER_BELOW_READ.
      for (const std::string& line : render_target_cache_->TakeBelowLines(reason, window.seq)) {
        REXGPU_INFO("{}", line);
      }
      // M11 l109: MCLA_XFER_REFUSE, MCLA_XFER_TRIG, MCLA_XFER_LAZY while on.
      for (const std::string& line : render_target_cache_->TakeXferDiagnosticLines(
               reason, window.seq, options.frames, xfer_color_ms, xfer_depth_ms)) {
        REXGPU_INFO("{}", line);
      }
    }
  }
  rex::perf::PublishPerfSplitSnapshot(window);
  perf_split_previous_ = current;
}

std::optional<CpSchedstat> D3D12CommandProcessor::ReadCpSchedstat() {
  // M11 l96: the CP thread's Linux run-queue statistics, only under Wine /
  // Proton (Z: maps the host root there) and only while the read works.
  if (!cp_sched_available_) {
    return std::nullopt;
  }
  if (!rex::content_log::RunningUnderWine()) {
    cp_sched_available_ = false;
    return std::nullopt;
  }
  std::optional<CpSchedstat> parsed;
  DWORD error = 0;
  HANDLE file = CreateFileW(L"Z:\\proc\\thread-self\\schedstat", GENERIC_READ,
                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                            FILE_ATTRIBUTE_NORMAL, nullptr);
  if (file != INVALID_HANDLE_VALUE) {
    char buffer[128];
    DWORD read = 0;
    if (ReadFile(file, buffer, DWORD(sizeof(buffer) - 1), &read, nullptr)) {
      parsed = ParseSchedstat(std::string_view(buffer, read));
    } else {
      error = GetLastError();
    }
    CloseHandle(file);
  } else {
    error = GetLastError();
  }
  if (!parsed) {
    cp_sched_available_ = false;
    REXGPU_INFO("MCLA_CP_PACKETS v=1 kind=sched_unavailable error={}", error);
    return std::nullopt;
  }
  std::optional<CpSchedstat> delta;
  if (cp_sched_have_previous_) {
    delta = SchedstatDelta(cp_sched_previous_, *parsed);
  }
  cp_sched_previous_ = *parsed;
  cp_sched_have_previous_ = true;
  return delta;
}

void D3D12CommandProcessor::LogCpClockBench() {
  constexpr uint32_t kCalls = 100000;
  CpClockBench bench;
  bench.calls = kCalls;
  bench.tsc_invariant = rex::perf::HasInvariantTsc();
  bench.wine = rex::content_log::RunningUnderWine();
  LARGE_INTEGER frequency{};
  if (QueryPerformanceFrequency(&frequency)) {
    bench.qpf = uint64_t(frequency.QuadPart);
  }
  auto now_ns = [] {
    return uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                        std::chrono::steady_clock::now().time_since_epoch())
                        .count());
  };
  const uint64_t tsc_begin = rex::perf::ReadTsc();
  const uint64_t ns_begin = now_ns();
  {
    volatile int64_t sink = 0;
    const uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < kCalls; ++i) {
      LARGE_INTEGER value;
      QueryPerformanceCounter(&value);
      sink = value.QuadPart;
    }
    bench.qpc_ns = double(now_ns() - t0) / double(kCalls);
    (void)sink;
  }
  {
    volatile int64_t sink = 0;
    const uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < kCalls; ++i) {
      sink = std::chrono::steady_clock::now().time_since_epoch().count();
    }
    bench.steady_ns = double(now_ns() - t0) / double(kCalls);
    (void)sink;
  }
  {
    volatile uint64_t sink = 0;
    const uint64_t t0 = now_ns();
    for (uint32_t i = 0; i < kCalls; ++i) {
      sink = rex::perf::ReadTsc();
    }
    bench.rdtsc_ns = double(now_ns() - t0) / double(kCalls);
    (void)sink;
  }
  bench.tsc_mhz = rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_begin, now_ns() - ns_begin);
  REXGPU_INFO("{}", FormatCpClockLine(bench));
}

void D3D12CommandProcessor::PerfSplitFrameClose(bool minute_boundary) {
  const uint32_t mode = rex::perf::NormalizePerfSplitMode(REXCVAR_GET(d3d12_perf_split));
  if (mode != perf_split_mode_) {
    if (perf_split_mode_) {
      // Close the window measured in the old mode.
      ++perf_split_.counters.frames;
      PerfSplitEmit(mode ? "mode" : "off");
    }
    if (mode && !perf_split_tsc_logged_) {
      perf_split_tsc_logged_ = true;
      REXGPU_INFO("MCLA perf split: invariant TSC {}",
                  rex::perf::HasInvariantTsc() ? "yes" : "no (times are approximate)");
    }
    REXGPU_INFO("MCLA perf split: mode {} -> {} (1 = one draw in {}, 2 = every draw)",
                perf_split_mode_, mode, rex::perf::kPerfSplitSampleDivisor);
    perf_split_mode_ = mode;
    perf_split_.mode = mode;
    perf_split_active_ = mode ? &perf_split_ : nullptr;
    // M11 l96: packet timing of the census.
    packet_perf_ = perf_split_active_;
    shared_memory_->SetPerfSplitAccumulator(perf_split_active_,
                                            rex::thread::current_thread_system_id());
    rex::perf::SetPerfSplitActiveMode(mode);
    if (mode) {
      // The first window starts now.
      perf_split_previous_ = PerfSplitCollectInputs();
      ReadCpSchedstat();
    }
    return;
  }
  if (!mode) {
    return;
  }
  ++perf_split_.counters.frames;
  std::string mark;
  if (rex::perf::TakePerfSplitMark(mark)) {
    PerfSplitEmit(mark);
  }
  if (minute_boundary) {
    PerfSplitEmit("minute");
  }
}

// ---------------------------------------------------------------------------
// l99 MCLA_HITCH and MCLA_VRAM_SDK
// ---------------------------------------------------------------------------

rex::perf::HitchCounters D3D12CommandProcessor::HitchCollectCounters() {
  using rex::perf::PerfRegion;
  rex::perf::HitchCounters c;
  const rex::perf::PerfSplitCounters& split = perf_split_.counters;
  c.fence_wait_ticks = split.region_excl_ticks[size_t(PerfRegion::kFenceWait)];
  c.pipeline_wait_ticks = split.region_excl_ticks[size_t(PerfRegion::kPipelineWait)];
  c.upload_ticks = split.region_excl_ticks[size_t(PerfRegion::kUpload)];
  c.readback_wait_ticks = split.region_excl_ticks[size_t(PerfRegion::kReadbackWait)];
  c.stream_finish_ticks = split.region_excl_ticks[size_t(PerfRegion::kStreamFinishWait)];
  c.present_ticks = split.region_excl_ticks[size_t(PerfRegion::kPresent)];
  c.draw_packet_ticks = packet_counters_.class_ticks[size_t(rex::perf::PerfPacketClass::kDraw)];
  c.upload_bytes = split.upload_bytes;
  c.ring_idle_us = performance_command_ring_idle_us_.load(std::memory_order_relaxed);
  c.wrm_us = performance_command_wait_reg_mem_us_.load(std::memory_order_relaxed);
  if (memory_) {
    c.watch_arm_us = memory_->GetAccessDiagnosticSnapshot().watch_arm_us;
  }
  if (submission_timestamp_frequency_) {
    c.gpu_busy_us = perf_gpu_busy_ticks_total_ * 1000000 / submission_timestamp_frequency_;
  }
  c.strict_wait_us = hitch_strict_wait_us_;
  c.ll_sleep_us = rex::ui::low_latency::SleepMicrosecondsTotal();
  if (texture_cache_) {
    const TextureChurnCounters& churn = texture_cache_->churn_counters();
    c.tex_create_us = churn.create_us;
    c.tex_creates = churn.creates;
    c.tex_evicts = churn.evicts;
    c.tex_loads = churn.loads;
  }
  if (pipeline_cache_) {
    c.pso_new = pipeline_cache_->hitch_pipelines_created();
    c.shader_new = pipeline_cache_->hitch_shaders_translated();
  }
  c.im_loads = packet_counters_.im_loads + packet_counters_.im_load_imm;
  c.submissions = submission_current_;
  return c;
}

void D3D12CommandProcessor::HitchFrameEnd(uint64_t interval_us, bool have_interval,
                                          uint64_t draws) {
  const rex::perf::HitchCounters current = HitchCollectCounters();
  // The median is computed only for a frame above the floor (the threshold is
  // never lower), so a normal frame costs the counter copy and one push.
  if (have_interval && hitch_have_previous_ && interval_us > rex::perf::kHitchFloorUs) {
    const uint64_t median_us = hitch_median_.Median();
    if (rex::perf::IsHitch(interval_us, median_us)) {
      const bool log = hitch_reporter_.Note(interval_us, frame_current_);
      if (log) {
        rex::perf::HitchFrameInputs in;
        in.frame = frame_current_;
        in.interval_us = interval_us;
        in.median_us = median_us;
        const uint64_t now_ns = uint64_t(std::chrono::duration_cast<std::chrono::nanoseconds>(
                                             std::chrono::steady_clock::now().time_since_epoch())
                                             .count());
        in.tsc_mhz = rex::perf::TscMhz(rex::perf::ReadTsc() - tsc_calibration_tsc_,
                                       now_ns - tsc_calibration_ns_);
        in.draws = draws;
        in.lead = last_frame_end_gauge_;
        in.split = perf_split_active_ != nullptr;
        const rex::perf::HostVideoMemorySample vram = rex::perf::GetHostVideoMemorySample();
        in.vram_known = vram.valid;
        in.vram_over_mb = int64_t(vram.usage_mb) - int64_t(vram.budget_mb);
        in.play_state = play_result_.state;
        REXGPU_INFO("{}", rex::perf::FormatHitchLine(
                              rex::perf::ComputeHitchFrame(hitch_previous_, current, in),
                              hitch_reporter_.seq()));
      }
      rex::perf::PublishHitch(hitch_reporter_.seq(), hitch_reporter_.logged_seq(), frame_current_,
                              interval_us);
    }
  }
  if (have_interval) {
    hitch_median_.Push(uint32_t(std::min<uint64_t>(interval_us, UINT32_MAX)));
    // M11 l101 MCLA_DIP: the same interval and counters, per second.
    DipFrameEnd(interval_us, draws, current);
  }
  // M11 l116 (KI-086): thin frames presented during play (GPU busy of the
  // frame from the resolved timestamps, which lag up to two frames).
  if (hitch_have_previous_) {
    rex::perf::ThinInputs thin;
    thin.state = play_result_.state;
    thin.settling = play_result_.settling;
    thin.since_play_frames = play_result_.since_play_frames;
    thin.frame = frame_current_;
    thin.draws = draws;
    thin.have_gpu = submission_timestamp_frequency_ != 0;
    thin.gpu_us = rex::perf::HitchDelta(hitch_previous_.gpu_busy_us, current.gpu_busy_us);
    thin.interval_us = have_interval ? interval_us : 0;
    thin.ui_cap = MclaUiCapActive();
    const rex::perf::ThinStep step = thin_detector_.OnFrame(thin);
    if (step.log) {
      REXGPU_INFO("{}", rex::perf::FormatThinFrameLine(step, thin, thin_detector_.seq()));
    }
  }
  hitch_previous_ = current;
  hitch_have_previous_ = true;
}

// ---------------------------------------------------------------------------
// M11 l116 (KI-087 / KI-086): play state, guard skip spans, swap probes
// ---------------------------------------------------------------------------

rex::perf::PlayFrameResult D3D12CommandProcessor::PlayFrameEnd() {
  const rex::perf::HostPlayState host = rex::perf::GetHostPlayState();
  rex::perf::PlayFrameInputs in;
  in.state = rex::perf::PlayStateFrom(host.focused, host.paused);
  const uint64_t now_ns = rex::perf::CpScopeNowNs();
  in.have_interval = play_last_end_ns_ != 0 && now_ns > play_last_end_ns_;
  in.interval_us = in.have_interval ? (now_ns - play_last_end_ns_) / 1000 : 0;
  play_last_end_ns_ = now_ns;
  play_frame_interval_us_ = in.interval_us;
  if (submission_timestamp_frequency_) {
    in.have_gpu = in.have_interval;
    in.gpu_us = (perf_gpu_busy_ticks_total_ - play_last_gpu_ticks_) * 1000000 /
                submission_timestamp_frequency_;
    play_last_gpu_ticks_ = perf_gpu_busy_ticks_total_;
  }
  return play_filter_.Classify(in);
}

void D3D12CommandProcessor::PlayGuardSkipSpan(rex::perf::PlaySkip skip, uint64_t frames_in_flight) {
  using rex::perf::PlaySkip;
  // Outlier frames are counted (lead_ll_skipped=) but are not spans.
  const PlaySkip span = skip == PlaySkip::kOutlier ? PlaySkip::kNone : skip;
  if (span != play_span_reason_) {
    if (play_skip_lines_minute_ < 64) {
      ++play_skip_lines_minute_;
      REXGPU_INFO(
          "{}", FormatFrameLeadGuardSkipLine(frame_current_, play_span_reason_, span,
                                             play_span_frames_, play_span_lead2_, frame_lead_ll_));
    } else {
      ++play_skip_lines_suppressed_;
    }
    play_span_reason_ = span;
    play_span_frames_ = 0;
    play_span_lead2_ = 0;
  }
  ++play_span_frames_;
  play_span_lead2_ += frames_in_flight >= 2 ? 1 : 0;
}

void D3D12CommandProcessor::PlaySwap(uint32_t swap_base, uint32_t frontbuffer_ptr,
                                     bool format_8888) {
  ++play_swaps_;
  rex::perf::SwapWriteTracker::Range range;
  // The swap source is texture fetch constant 0 (RequestSwapTexture); the
  // packet's front-buffer pointer is logged next to it.
  const rex::perf::SwapSource source = swap_writes_.OnSwap(swap_base, &range);
  if (source == rex::perf::SwapSource::kRepeat && play_repeat_lines_ < 8) {
    ++play_repeat_lines_;
    REXGPU_INFO(
        "MCLA_THIN v=1 kind=repeat_present frame={} swap={} swap_base={:08X} frontbuffer={:08X} "
        "state={} (the swap source was not resolved to since the previous swap; the first 8 of "
        "the session, the rest is counted in repeat_presents=)",
        frame_current_, play_swaps_, swap_base, frontbuffer_ptr,
        rex::perf::PlayStateName(play_result_.state));
  }
  if (!REXCVAR_GET(mcla_black_frame_probe)) {
    return;
  }
  // KI-086 (c): only bytes the read-back path already copied into guest
  // memory in this frame (no new read-back); not while the read watch makes
  // read-back pages inaccessible.
  if (source != rex::perf::SwapSource::kWritten || !range.delivered || !format_8888 ||
      REXCVAR_GET(d3d12_readback_read_watch) || !memory_) {
    black_detector_.OnUnchecked();
    return;
  }
  const uint8_t* bytes = memory_->TranslatePhysical(range.address);
  rex::perf::LumaSample sample = rex::perf::SampleLuma(bytes, range.length);
  if (!sample.valid) {
    black_detector_.OnUnchecked();
    return;
  }
  sample.swap = play_swaps_;
  sample.frame = frame_current_;
  sample.play = play_result_.state == rex::perf::PlayState::kPlay;
  rex::perf::LumaSample black, before;
  if (black_detector_.OnSample(sample, &black, &before) && black_detector_.NoteLogged()) {
    REXGPU_INFO("{}", rex::perf::FormatBlackLine(black, before, sample));
  }
}

std::string D3D12CommandProcessor::VramCensusLine(const char* reason) {
  SdkVramCensus c;
  const rex::perf::HostVideoMemorySample host = rex::perf::GetHostVideoMemorySample();
  c.host_valid = host.valid;
  c.budget_mb = host.budget_mb;
  c.usage_mb = host.usage_mb;
  c.nonlocal_mb = host.nonlocal_mb;
  c.host_age_ms = host.age_ms;
  if (texture_cache_) {
    const D3D12TextureCache::MemoryCensus t = texture_cache_->GetMemoryCensus();
    c.tex_heaps_reserved = t.placed_heaps_reserved_bytes;
    c.tex_ready_heaps = t.ready_heaps_bytes;
    c.tex_used = t.textures_bytes;
    c.tex_placed_used = t.placed_used_bytes;
    c.scaled_resolve = t.scaled_resolve_bytes;
  }
  if (render_target_cache_) {
    c.rt = render_target_cache_->HostRenderTargetBytes();
    c.edram = render_target_cache_->EdramBufferBytes();
  }
  if (shared_memory_) {
    c.shared_mem = shared_memory_->ResidentBytes();
    c.upload_pool += shared_memory_->UploadPoolBytes();
  }
  if (constant_buffer_pool_) {
    c.upload_pool += constant_buffer_pool_->AllocatedBytes();
  }
  c.readback = readback_buffer_size_;
  for (const auto* buffers : {&readback_buffers_, &memexport_readback_buffers_}) {
    for (const auto& entry : *buffers) {
      c.readback += uint64_t(entry.second.sizes[0]) + entry.second.sizes[1];
    }
  }
  c.other_known = uint64_t(scratch_buffer_size_) + resolve_downscale_buffer_size_;
  return FormatSdkVramLine(c, reason);
}

// ---------------------------------------------------------------------------
// KI-069 CP freeze watchdog
// ---------------------------------------------------------------------------

namespace {

bool FreezeIsCodeAddress(uint64_t address) {
  if (address < 0x10000) {
    return false;
  }
  MEMORY_BASIC_INFORMATION info = {};
  if (!VirtualQuery(reinterpret_cast<const void*>(address), &info, sizeof(info))) {
    return false;
  }
  constexpr DWORD kExecute =
      PAGE_EXECUTE | PAGE_EXECUTE_READ | PAGE_EXECUTE_READWRITE | PAGE_EXECUTE_WRITECOPY;
  return info.State == MEM_COMMIT && info.Type == MEM_IMAGE && (info.Protect & kExecute);
}

std::string FreezeSymbolize(uint64_t address) {
  HMODULE module = nullptr;
  if (!GetModuleHandleExA(
          GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
          reinterpret_cast<LPCSTR>(address), &module) ||
      !module) {
    return fmt::format("{:X}", address);
  }
  char path[MAX_PATH] = {};
  const DWORD length = GetModuleFileNameA(module, path, MAX_PATH);
  std::string_view name(path, length);
  const size_t slash = name.find_last_of("\\/");
  if (slash != std::string_view::npos) {
    name.remove_prefix(slash + 1);
  }
  return fmt::format("{}+{:X}", name, address - uint64_t(reinterpret_cast<uintptr_t>(module)));
}

// One-off stack scan of another thread: suspend it, copy its context and the
// top of its stack into a buffer allocated beforehand, resume it, then (with
// the thread running again) keep the stack words that point into executable
// image pages. Nothing that can take a lock runs while it is suspended. A
// scan, not an unwind: stale return addresses can appear.
std::string FreezeStackScan(uint32_t tid, uint64_t stack_low, uint64_t stack_high) {
  if (!tid || tid == GetCurrentThreadId() || !stack_high) {
    return "status=unavailable";
  }
  HANDLE thread = OpenThread(THREAD_SUSPEND_RESUME | THREAD_GET_CONTEXT, FALSE, tid);
  if (!thread) {
    return fmt::format("status=open_failed error={}", GetLastError());
  }
  constexpr size_t kWords = 4096;  // 32 KB
  std::vector<uint64_t> words(kWords);
  CONTEXT context = {};
  context.ContextFlags = CONTEXT_CONTROL | CONTEXT_INTEGER;
  size_t count = 0;
  bool ok = false;
  if (SuspendThread(thread) != DWORD(-1)) {
    if (GetThreadContext(thread, &context)) {
      const uint64_t rsp = context.Rsp;
      if (rsp >= stack_low && rsp < stack_high) {
        count = size_t(std::min<uint64_t>((stack_high - rsp) / 8, kWords));
        std::memcpy(words.data(), reinterpret_cast<const void*>(rsp), count * 8);
        ok = true;
      }
    }
    ResumeThread(thread);
  }
  CloseHandle(thread);
  if (!ok) {
    return "status=context_failed";
  }
  std::string out =
      fmt::format("status=ok rip={} words={} scan=", FreezeSymbolize(context.Rip), count);
  uint32_t found = 0;
  for (size_t i = 0; i < count && found < 24; ++i) {
    if (FreezeIsCodeAddress(words[i])) {
      if (found) {
        out += ',';
      }
      out += FreezeSymbolize(words[i]);
      ++found;
    }
  }
  if (!found) {
    out += '-';
  }
  return out;
}

}  // namespace

void D3D12CommandProcessor::FreezeWatchdogStart() {
  if (freeze_watchdog_thread_.joinable()) {
    return;
  }
  {
    std::lock_guard lock(freeze_watchdog_mutex_);
    freeze_watchdog_stop_ = false;
  }
  freeze_watchdog_thread_ = std::thread([this] { FreezeWatchdogMain(); });
}

void D3D12CommandProcessor::FreezeWatchdogStop() {
  if (!freeze_watchdog_thread_.joinable()) {
    return;
  }
  {
    std::lock_guard lock(freeze_watchdog_mutex_);
    freeze_watchdog_stop_ = true;
  }
  freeze_watchdog_cv_.notify_all();
  freeze_watchdog_thread_.join();
}

void D3D12CommandProcessor::FreezeWatchdogMain() {
  rex::thread::set_current_thread_name("GPU CP Watchdog");
  CpFreezeEpisodes episodes;
  std::unique_lock lock(freeze_watchdog_mutex_);
  while (!freeze_watchdog_stop_) {
    const uint32_t threshold_ms = uint32_t(std::max(0, REXCVAR_GET(d3d12_cp_freeze_watchdog_ms)));
    const uint32_t poll_ms = threshold_ms ? std::clamp<uint32_t>(threshold_ms / 4, 50, 250) : 250;
    freeze_watchdog_cv_.wait_for(lock, std::chrono::milliseconds(poll_ms),
                                 [&] { return freeze_watchdog_stop_; });
    if (freeze_watchdog_stop_) {
      break;
    }
    lock.unlock();
    const uint64_t frames = freeze_frames_.load(std::memory_order_acquire);
    const uint64_t last_frame_ns = freeze_last_frame_ns_.load(std::memory_order_relaxed);
    switch (episodes.Observe(rex::perf::CpScopeNowNs(), frames, last_frame_ns, threshold_ms)) {
      case CpFreezeEpisodes::Action::kBegin:
        FreezeWatchdogReport(episodes.episodes(), episodes.stall_ms(), frames);
        break;
      case CpFreezeEpisodes::Action::kEnd:
        REXGPU_WARN("{}", FormatCpFreezeEnd(episodes.episodes(), episodes.episode_ms(), frames));
        break;
      case CpFreezeEpisodes::Action::kNone:
        break;
    }
    lock.lock();
  }
}

void D3D12CommandProcessor::FreezeWatchdogReport(uint64_t episode, uint64_t stall_ms,
                                                 uint64_t frames) {
  const uint64_t now_ns = rex::perf::CpScopeNowNs();
  CpFreezeReport report;
  report.episode = episode;
  report.stall_ms = stall_ms;
  report.frames = frames;
  report.cp_tid = freeze_cp_tid_.load(std::memory_order_relaxed);
  report.cp_state = cp_wait_state_.load(std::memory_order_relaxed);
  report.perf_split = rex::perf::PerfSplitActive();
  const rex::perf::CpScopeSnapshot scope = rex::perf::GetCpScopeSnapshot();
  report.scope = rex::perf::FormatCpScopePath(scope);
  report.scope_depth = scope.depth;
  report.scope_ms = rex::perf::CpScopeInnermostMs(scope, now_ns);
  report.copy_active = freeze_copy_active_.load(std::memory_order_acquire);
  report.copy_seq = freeze_copy_seq_.load(std::memory_order_relaxed);
  if (report.copy_active) {
    const uint64_t begin = freeze_copy_begin_ns_.load(std::memory_order_relaxed);
    report.copy_ms = now_ns > begin ? (now_ns - begin) / 1000000ull : 0;
  }
  report.copy_address = freeze_copy_address_.load(std::memory_order_relaxed);
  report.copy_length = freeze_copy_length_.load(std::memory_order_relaxed);
  const rex::LogRuntimeState log_state = rex::GetLogRuntimeState();
  report.log_active = log_state.active;
  report.log_async = log_state.async;
  report.log_queue = log_state.queue_lines;
  report.log_dropped = log_state.dropped_total;
  report.log_op_ms = log_state.op_busy_ms;
  report.log_op_thread = log_state.op_thread;
  report.log_op_flush = log_state.op_flush;
  report.log_writer = log_state.writer_thread;
  REXGPU_WARN("{}", FormatCpFreezeBegin(report));
  if (REXCVAR_GET(d3d12_cp_freeze_stack)) {
    const std::string stack =
        FreezeStackScan(report.cp_tid, freeze_cp_stack_low_.load(std::memory_order_relaxed),
                        freeze_cp_stack_high_.load(std::memory_order_relaxed));
    REXGPU_WARN("MCLA_CP_FREEZE v=1 kind=stack episode={} {}", episode, stack);
  }
  // M11 l113 (KI-085): the GPU side. The fence and the device removed reason
  // are free-threaded. behind = signalled submissions the GPU has not
  // completed: > 0 with the CP waiting (cp_state ring_idle / fence) means the
  // GPU, not the CP, is stalled; removed = the device removed reason (S_OK
  // while the device is alive).
  if (submission_fence_) {
    const uint64_t signaled = freeze_submission_signaled_.load(std::memory_order_relaxed);
    const uint64_t completed = submission_fence_->GetCompletedValue();
    HRESULT removed = S_OK;
    if (ID3D12Device* device = GetD3D12Provider().GetDevice()) {
      removed = device->GetDeviceRemovedReason();
    }
    REXGPU_WARN(
        "MCLA_CP_FREEZE v=1 kind=gpu episode={} signaled={} completed={} behind={} "
        "removed=0x{:08X}",
        episode, signaled, completed == UINT64_MAX ? 0 : completed,
        (completed != UINT64_MAX && signaled > completed) ? signaled - completed : 0,
        uint32_t(removed));
  }
}

void D3D12CommandProcessor::PerfSplitShutdown() {
  if (perf_split_mode_) {
    PerfSplitEmit("exit");
    perf_split_mode_ = 0;
    perf_split_active_ = nullptr;
    packet_perf_ = nullptr;
    if (shared_memory_) {
      shared_memory_->SetPerfSplitAccumulator(nullptr, 0);
    }
    rex::perf::SetPerfSplitActiveMode(0);
  }
  if (perf_split_render_thread_) {
    CloseHandle(static_cast<HANDLE>(perf_split_render_thread_));
    perf_split_render_thread_ = nullptr;
    perf_split_render_thread_tid_ = 0;
  }
}

bool D3D12CommandProcessor::WaitForPendingPipeline(void* pipeline_handle) {
  PendingWaitMode mode = SelectPendingWaitMode(async_pipeline_wait_episode_.enabled(),
                                               async_pipeline_wait_always_.enabled());
  if (mode == PendingWaitMode::kNone ||
      pipeline_cache_->GetPipelineAuditStatus(pipeline_handle) !=
          PipelineCache::PipelineAuditStatus::kPending) {
    return false;
  }
  bool window = mode == PendingWaitMode::kWindow;
  uint64_t timeout_ms = window ? async_pipeline_wait_episode_.NextTimeoutMs()
                               : async_pipeline_wait_always_.NextTimeoutMs();
  if (!timeout_ms) {
    if (!window && async_pipeline_wait_always_.TakeExhaustedNotice()) {
      REXGPU_WARN(
          "D3D12 async pipeline wait (always): pipeline wait budget exhausted ({} ms this "
          "minute), skipping draws with pending pipelines until the next minute",
          async_pipeline_wait_always_.stats().total_ms);
    }
    return false;
  }
  uint64_t elapsed_ms = 0;
  uint64_t diag2_start_us = livery_diag2_was_enabled_ ? LiveryDiag2NowUs() : 0;
  rex::perf::ScopedPerfRegion perf_wait(perf_split_active_, rex::perf::PerfRegion::kPipelineWait);
  PendingWaitResult result =
      pipeline_cache_->AwaitPipeline(pipeline_handle, timeout_ms, &elapsed_ms);
  perf_wait.End();
  if (diag2_start_us) {
    LiveryDiag2OnPipelineWait(pipeline_handle, LiveryDiag2NowUs() - diag2_start_us, result, window);
  }
  bool created = pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) != nullptr;
  bool log_slow = window ? async_pipeline_wait_episode_.Record(elapsed_ms, result, created)
                         : async_pipeline_wait_always_.Record(elapsed_ms, result, created);
  if (log_slow) {
    REXGPU_WARN("D3D12 async pipeline wait{}: a pipeline took {} ms{}",
                window ? "" : " (always)", elapsed_ms,
                result == PendingWaitResult::kTimedOut ? " (timed out, draw skipped)" : "");
  }
  return created;
}

void D3D12CommandProcessor::ObserveAlwaysPipelineWait() {
  if (!async_pipeline_wait_always_.Observe(REXCVAR_GET(d3d12_async_pipeline_wait_always),
                                           LiveryDiagNowMs())) {
    return;
  }
  const PendingWaitMinuteBudget::Stats& stats = async_pipeline_wait_always_.finished_stats();
  REXGPU_INFO(
      "D3D12 async pipeline wait (always): minute summary over {} ms, {} waits ({} ms "
      "total, {} ms longest), {} timed out, {} failed, {} skipped after budget exhausted",
      async_pipeline_wait_always_.finished_duration_ms(), stats.waits, stats.total_ms,
      stats.max_ms, stats.timeouts, stats.failed, stats.budget_skips);
}

namespace {
// M11 l108: the position and vertex-kill exports of one interpreted vertex.
class ElidePositionExportSink : public ShaderInterpreter::ExportSink {
 public:
  void Export(ucode::ExportRegister export_register, const float* value,
              uint32_t value_mask) override {
    if (export_register == ucode::ExportRegister::kVSPosition) {
      for (uint32_t i = 0; i < 4; ++i) {
        if (value_mask & (uint32_t(1) << i)) {
          position_[i] = value[i];
          position_mask_ |= uint32_t(1) << i;
        }
      }
    } else if (export_register == ucode::ExportRegister::kVSPointSizeEdgeFlagKillVertex) {
      if (value_mask & 0b0100) {
        // As DrawExtentEstimator: any bit but the sign kills the vertex.
        killed_ = (rex::memory::Reinterpret<uint32_t>(value[2]) & ~(UINT32_C(1) << 31)) != 0;
      }
    }
  }
  void Reset() {
    position_mask_ = 0;
    killed_ = false;
  }
  ElideVertex Take() const {
    ElideVertex v;
    v.position = position_mask_ == 0b1111;
    v.killed = killed_;
    v.x = position_[0];
    v.y = position_[1];
    v.z = position_[2];
    v.w = position_[3];
    return v;
  }

 private:
  float position_[4] = {};
  uint32_t position_mask_ = 0;
  bool killed_ = false;
};
}  // namespace

ElideDrawState D3D12CommandProcessor::GatherElideDrawState(
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask) {
  // M11 l108: gathers the state of transfer_elision.h ProveFullOverwrite
  // (M11 l110: without the vertices, see InterpretElideVertices).
  const RegisterFile& regs = *register_file_;
  ElideDrawState s;
  const auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  s.rectangle_list = elide_draw_.primitive_type == xenos::PrimitiveType::kRectangleList &&
                     elide_draw_.vertex_shader != nullptr;
  s.primitive_type_raw = uint32_t(elide_draw_.primitive_type);
  s.auto_index =
      !elide_draw_.indexed && vgt_draw_initiator.source_select == xenos::SourceSelect::kAutoIndex;
  s.vertex_count = elide_draw_.index_count;
  s.tessellated =
      elide_draw_.major_mode_explicit && regs.Get<reg::VGT_OUTPUT_PATH_CNTL>().path_select ==
                                             xenos::VGTOutputPath::kTessellationEnable;
  s.memexport = elide_draw_.memexport;
  const auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  s.xy_divided = pa_cl_vte_cntl.vtx_xy_fmt != 0;
  s.z_divided = pa_cl_vte_cntl.vtx_z_fmt != 0;
  s.w_not_reciprocal = pa_cl_vte_cntl.vtx_w0_fmt != 0;
  const auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  s.clip_disable = pa_cl_clip_cntl.clip_disable != 0;
  s.user_clip_planes = pa_cl_clip_cntl.ucp_ena;
  const uint32_t draw_resolution_scale_x = texture_cache_->draw_resolution_scale_x();
  const uint32_t draw_resolution_scale_y = texture_cache_->draw_resolution_scale_y();
  s.scale_x = draw_resolution_scale_x;
  s.scale_y = draw_resolution_scale_y;
  // The host viewport exactly as IssueDraw computes it.
  const bool host_render_targets_used =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets;
  const bool convert_z_to_float24 =
      host_render_targets_used && render_target_cache_->depth_float24_convert_in_pixel_shader();
  const Shader* pixel_shader = elide_draw_.pixel_shader;
  const bool ps_writes_depth = pixel_shader && pixel_shader->writes_depth();
  draw_util::ViewportInfo viewport_info;
  draw_util::GetHostViewportInfo(regs, draw_resolution_scale_x, draw_resolution_scale_y, true,
                                 D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false,
                                 normalized_depth_control, convert_z_to_float24,
                                 host_render_targets_used, ps_writes_depth, viewport_info);
  for (uint32_t i = 0; i < 3; ++i) {
    s.ndc_scale[i] = viewport_info.ndc_scale[i];
    s.ndc_offset[i] = viewport_info.ndc_offset[i];
  }
  s.viewport_x = viewport_info.xy_offset[0];
  s.viewport_y = viewport_info.xy_offset[1];
  s.viewport_width = viewport_info.xy_extent[0];
  s.viewport_height = viewport_info.xy_extent[1];
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  s.scissor_x = scissor.offset[0];
  s.scissor_y = scissor.offset[1];
  s.scissor_width = scissor.extent[0];
  s.scissor_height = scissor.extent[1];
  const xenos::MsaaSamples msaa_samples = regs.Get<reg::RB_SURFACE_INFO>().msaa_samples;
  s.msaa_log2 = uint32_t(msaa_samples);
  s.msaa_2x_emulated =
      msaa_samples == xenos::MsaaSamples::k2X && !render_target_cache_->msaa_2x_supported();
  const auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  s.ps_kills = pixel_shader && pixel_shader->kills_pixels();
  s.alpha_test = pixel_shader && rb_colorcontrol.alpha_test_enable &&
                 rb_colorcontrol.alpha_func != xenos::CompareFunction::kAlways;
  s.alpha_to_coverage = rb_colorcontrol.alpha_to_mask_enable != 0;
  s.z_enable = normalized_depth_control.z_enable != 0;
  s.z_write = normalized_depth_control.z_write_enable != 0;
  s.zfunc = uint32_t(normalized_depth_control.zfunc);
  s.stencil_enable = normalized_depth_control.stencil_enable != 0;
  s.stencil_backface = normalized_depth_control.backface_enable != 0;
  s.stencil_func = uint32_t(normalized_depth_control.stencilfunc);
  s.stencil_zpass = uint32_t(normalized_depth_control.stencilzpass);
  s.stencil_func_bf = uint32_t(normalized_depth_control.stencilfunc_bf);
  s.stencil_zpass_bf = uint32_t(normalized_depth_control.stencilzpass_bf);
  s.stencil_fail = uint32_t(normalized_depth_control.stencilfail);
  s.stencil_zfail = uint32_t(normalized_depth_control.stencilzfail);
  s.stencil_fail_bf = uint32_t(normalized_depth_control.stencilfail_bf);
  s.stencil_zfail_bf = uint32_t(normalized_depth_control.stencilzfail_bf);
  s.stencil_write_mask =
      regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK).stencilwritemask;
  s.stencil_write_mask_bf =
      regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF).stencilwritemask;
  s.color_mask = normalized_color_mask;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    const auto blend = regs.Get<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::rt_register_indices[i]);
    ElideBlend& b = s.blend[i];
    b.color_src = uint32_t(blend.color_srcblend);
    b.color_dest = uint32_t(blend.color_destblend);
    b.color_op = uint32_t(blend.color_comb_fcn);
    b.alpha_src = uint32_t(blend.alpha_srcblend);
    b.alpha_dest = uint32_t(blend.alpha_destblend);
    b.alpha_op = uint32_t(blend.alpha_comb_fcn);
  }
  s.vs_interpretable =
      s.rectangle_list && ShaderInterpreter::CanInterpretShader(*elide_draw_.vertex_shader);
  return s;
}

void D3D12CommandProcessor::InterpretElideVertices(ElideDrawState& s) {
  // M11 l108: the 3 auto-indexed vertices of a rectangle list on the CPU.
  if (!s.vs_interpretable || !elide_draw_.vertex_shader) {
    return;
  }
  const RegisterFile& regs = *register_file_;
  if (!elide_interpreter_) {
    elide_interpreter_ = std::make_unique<ShaderInterpreter>(*register_file_, *memory_);
  }
  const uint32_t index_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  const uint32_t min_index = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;
  const uint32_t max_index = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  ElidePositionExportSink sink;
  elide_interpreter_->SetShader(*elide_draw_.vertex_shader);
  elide_interpreter_->SetExportSink(&sink);
  for (uint32_t i = 0; i < 3; ++i) {
    const uint32_t vertex_index =
        std::min(max_index, std::max(min_index, (i + index_offset) & 0xFFFFFF));
    sink.Reset();
    elide_interpreter_->temp_registers()[0] = float(vertex_index);
    elide_interpreter_->Execute();
    s.vertices[i] = sink.Take();
  }
  elide_interpreter_->SetExportSink(nullptr);
}

ElideDescriptor D3D12CommandProcessor::ProveFullOverwriteForCurrentDraw(
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask, ElideDiag* diag,
    ElideDrawState* state_out) {
  // M11 l108: the vertex shader runs on the CPU only when the rest can still
  // pass.
  ElideDrawState s = GatherElideDrawState(normalized_depth_control, normalized_color_mask);
  ElideDrawState s_without_vertices = s;
  s_without_vertices.vs_interpretable = false;
  if (s.vs_interpretable &&
      ProveFullOverwrite(s_without_vertices).refusal == ElideRefusal::kVertexShader) {
    InterpretElideVertices(s);
  }
  if (diag) {
    diag->vs_hash = elide_draw_.vertex_shader ? elide_draw_.vertex_shader->ucode_data_hash() : 0;
  }
  if (state_out) {
    *state_out = s;
  }
  return ProveFullOverwrite(s, diag);
}

bool D3D12CommandProcessor::GatherExtentDrawState(reg::RB_DEPTHCONTROL normalized_depth_control,
                                                  uint32_t normalized_color_mask,
                                                  ElideDrawState& state_out,
                                                  uint64_t& vs_hash_out) {
  // M11 l110: the vertices are interpreted whenever ComputeRectExtent can use
  // them; ProveFullOverwrite gives the same result on this state as on the
  // one ProveFullOverwriteForCurrentDraw gathers (it reads the vertices only
  // after every other condition passed).
  state_out = GatherElideDrawState(normalized_depth_control, normalized_color_mask);
  vs_hash_out = elide_draw_.vertex_shader ? elide_draw_.vertex_shader->ucode_data_hash() : 0;
  const ElideDrawState& s = state_out;
  if (!s.rectangle_list || !s.auto_index || s.vertex_count != 3 || s.tessellated ||
      !s.clip_disable || !s.vs_interpretable) {
    return false;
  }
  InterpretElideVertices(state_out);
  return true;
}

XferDrawClass D3D12CommandProcessor::DescribeCurrentDrawForXfer(
    reg::RB_DEPTHCONTROL normalized_depth_control, uint32_t normalized_color_mask) const {
  // M11 l109: the registers and shaders of the draw being issued (IssueDraw
  // set elide_draw_ before the render-target update).
  const RegisterFile& regs = *register_file_;
  XferDrawClass c;
  c.valid = true;
  c.primitive_type = uint32_t(elide_draw_.primitive_type);
  c.vertex_count = elide_draw_.index_count;
  c.rectangle_list = elide_draw_.primitive_type == xenos::PrimitiveType::kRectangleList;
  c.indexed = elide_draw_.indexed;
  c.z_enable = normalized_depth_control.z_enable != 0;
  c.z_write = normalized_depth_control.z_write_enable != 0;
  c.zfunc = uint32_t(normalized_depth_control.zfunc);
  c.stencil_enable = normalized_depth_control.stencil_enable != 0;
  c.stencil_backface = normalized_depth_control.backface_enable != 0;
  const auto ref_front = regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK);
  const auto ref_back = regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF);
  c.front.func = uint32_t(normalized_depth_control.stencilfunc);
  c.front.fail = uint32_t(normalized_depth_control.stencilfail);
  c.front.zfail = uint32_t(normalized_depth_control.stencilzfail);
  c.front.zpass = uint32_t(normalized_depth_control.stencilzpass);
  c.front.read_mask = ref_front.stencilmask;
  c.front.write_mask = ref_front.stencilwritemask;
  c.back.func = uint32_t(normalized_depth_control.stencilfunc_bf);
  c.back.fail = uint32_t(normalized_depth_control.stencilfail_bf);
  c.back.zfail = uint32_t(normalized_depth_control.stencilzfail_bf);
  c.back.zpass = uint32_t(normalized_depth_control.stencilzpass_bf);
  c.back.read_mask = ref_back.stencilmask;
  c.back.write_mask = ref_back.stencilwritemask;
  c.color_mask = normalized_color_mask;
  for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
    if (!((normalized_color_mask >> (4 * i)) & 0xF)) {
      continue;
    }
    const auto blend = regs.Get<reg::RB_BLENDCONTROL>(reg::RB_BLENDCONTROL::rt_register_indices[i]);
    // The destination is read unless both factors on it are ZERO and the
    // operations are ADD, SUBTRACT or REV_SUBTRACT (MIN / MAX read it).
    auto reads = [](xenos::BlendFactor dest, xenos::BlendOp op) {
      return dest != xenos::BlendFactor::kZero ||
             (op != xenos::BlendOp::kAdd && op != xenos::BlendOp::kSubtract &&
              op != xenos::BlendOp::kRevSubtract);
    };
    if (reads(blend.color_destblend, blend.color_comb_fcn) ||
        reads(blend.alpha_destblend, blend.alpha_comb_fcn)) {
      c.blended |= uint32_t(1) << i;
    }
  }
  const auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  const Shader* pixel_shader = elide_draw_.pixel_shader;
  c.alpha_test = pixel_shader && rb_colorcontrol.alpha_test_enable &&
                 rb_colorcontrol.alpha_func != xenos::CompareFunction::kAlways;
  c.alpha_to_coverage = rb_colorcontrol.alpha_to_mask_enable != 0;
  c.ps_hash = pixel_shader ? pixel_shader->ucode_data_hash() : 0;
  c.ps_writes_depth = pixel_shader && pixel_shader->writes_depth();
  c.ps_kills = pixel_shader && pixel_shader->kills_pixels();
  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  c.scissor.x = scissor.offset[0];
  c.scissor.y = scissor.offset[1];
  c.scissor.width = scissor.extent[0];
  c.scissor.height = scissor.extent[1];
  const auto surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  c.surface_pitch = surface_info.surface_pitch;
  c.msaa_log2 = uint32_t(surface_info.msaa_samples);
  return c;
}

bool D3D12CommandProcessor::IssueDraw(xenos::PrimitiveType primitive_type, uint32_t index_count,
                                      IndexBufferInfo* index_buffer_info,
                                      bool major_mode_explicit) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  ++g_mcla_frame_draws;

  ID3D12Device* device = GetD3D12Provider().GetDevice();
  const RegisterFile& regs = *register_file_;

  xenos::EdramMode edram_mode = regs.Get<reg::RB_MODECONTROL>().edram_mode;
  if (edram_mode == xenos::EdramMode::kCopy) {
    // Special copy handling.
    return IssueCopy();
  }

  // d3d12_perf_split: closes the open phase and counts the exit on return.
  rex::perf::PerfDrawChain perf_chain(perf_split_active_);

  bool surface_pitch_is_zero = regs.Get<reg::RB_SURFACE_INFO>().surface_pitch == 0;

  // Vertex shader analysis.
  auto vertex_shader = static_cast<D3D12Shader*>(active_vertex_shader());
  if (!vertex_shader) {
    // Always need a vertex shader.
    return false;
  }
  pipeline_cache_->AnalyzeShaderUcode(*vertex_shader);
  bool memexport_used_vertex = vertex_shader->memexport_eM_written() != 0;

  // Pixel shader analysis.
  bool primitive_polygonal = draw_util::IsPrimitivePolygonal(regs);
  bool is_rasterization_done = draw_util::IsRasterizationPotentiallyDone(regs, primitive_polygonal);
  if (surface_pitch_is_zero && is_rasterization_done) {
    // Doesn't actually draw.
    // Unlikely that zero would even really be legal though.
    return true;
  }
  D3D12Shader* pixel_shader = nullptr;
  if (is_rasterization_done) {
    // See xenos::EdramMode for explanation why the pixel shader is only used
    // when it's kColorDepth here.
    if (edram_mode == xenos::EdramMode::kColorDepth) {
      pixel_shader = static_cast<D3D12Shader*>(active_pixel_shader());
      if (pixel_shader) {
        pipeline_cache_->AnalyzeShaderUcode(*pixel_shader);
        if (!draw_util::IsPixelShaderNeededWithRasterization(*pixel_shader, regs)) {
          pixel_shader = nullptr;
        }
      }
    }
  } else {
    // Disabling pixel shader for this case is also required by the pipeline
    // cache.
    if (!memexport_used_vertex) {
      // This draw has no effect.
      return true;
    }
  }
  bool memexport_used_pixel = pixel_shader && (pixel_shader->memexport_eM_written() != 0);
  bool memexport_used = memexport_used_vertex || memexport_used_pixel;

  // d3d12_readback_sync_targeted: execute the draws recorded so far early
  // while the GPU is idle (a host scheduling point, like the primary buffer
  // end), so that a forced read-back wait has a short backlog.
  MaybeKickReadbackSyncSubmission();
  HonourReadbackEnsureSubmitRequest();
  // M11-007e: a draw boundary; end the open submission early when the GPU
  // has run out of work and a deferred fence waits for it. M11 l96: an
  // optional poll point (cp_fence_poll_interval).
  if (deferred_memory_writes_pending_) {
    ServiceDeferredFenceWritesGated(FencePollPoint::kDraw, false, true);
  }
  if (!BeginSubmission(true)) {
    return false;
  }
  ++readback_sync_submission_draws_;
  perf_chain.Mark(rex::perf::PerfPhase::kSetup);
  // M11 l105 (MCLA_GPU_CAT): the draw's commands by render-target MSAA, and
  // the tiling audit (only configuration changes are reported).
  const reg::RB_SURFACE_INFO gpu_cat_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  const uint32_t gpu_cat_msaa = std::min(uint32_t(gpu_cat_surface_info.msaa_samples), uint32_t(2));
  GpuCatScope gpu_cat_scope(*this, GpuCatForDrawMsaa(gpu_cat_msaa));
  {
    const GpuSurfKey gpu_surf_key = MakeGpuSurfKey(gpu_cat_surface_info.surface_pitch, gpu_cat_msaa,
                                                   regs.Get<reg::RB_COLOR_INFO>().value & 0xFFF,
                                                   regs.Get<reg::RB_DEPTH_INFO>().value & 0xFFF,
                                                   regs[XE_GPU_REG_PA_SC_WINDOW_OFFSET]);
    if (!gpu_surf_last_valid_ || !(gpu_surf_key == gpu_surf_last_key_)) {
      gpu_surf_last_key_ = gpu_surf_key;
      gpu_surf_last_valid_ = true;
      gpu_surf_audit_.OnKeyChange(gpu_surf_key);
    }
  }

  // Process primitives.
  PrimitiveProcessor::ProcessingResult primitive_processing_result;
  if (!primitive_processor_->Process(primitive_processing_result)) {
    return false;
  }
  perf_chain.Mark(rex::perf::PerfPhase::kPrimitive);
  if (!primitive_processing_result.host_draw_vertex_count) {
    // Nothing to draw.
    return true;
  }

  reg::RB_DEPTHCONTROL normalized_depth_control = draw_util::GetNormalizedDepthControl(regs);

  // Shader modifications.
  uint32_t ps_param_gen_pos = UINT32_MAX;
  uint32_t interpolator_mask =
      pixel_shader ? (vertex_shader->writes_interpolators() &
                      pixel_shader->GetInterpolatorInputMask(regs.Get<reg::SQ_PROGRAM_CNTL>(),
                                                             regs.Get<reg::SQ_CONTEXT_MISC>(),
                                                             ps_param_gen_pos))
                   : 0;
  DxbcShaderTranslator::Modification vertex_shader_modification =
      pipeline_cache_->GetCurrentVertexShaderModification(
          *vertex_shader, primitive_processing_result.host_vertex_shader_type, interpolator_mask);
  DxbcShaderTranslator::Modification pixel_shader_modification =
      pixel_shader
          ? pipeline_cache_->GetCurrentPixelShaderModification(
                *pixel_shader, interpolator_mask, ps_param_gen_pos, normalized_depth_control)
          : DxbcShaderTranslator::Modification(0);

  // Set up the render targets - this may perform dispatches and draws.
  uint32_t normalized_color_mask =
      pixel_shader ? draw_util::GetNormalizedColorMask(regs, pixel_shader->writes_color_targets())
                   : 0;
  // M11 l107 (MCLA_XFER): the census trigger of transfers this draw needs.
  render_target_cache_->SetXferDrawPrimitive(primitive_type ==
                                             xenos::PrimitiveType::kRectangleList);
  // M11 l108: the inputs of the full-overwrite proof (evaluated by the
  // render-target cache only when this draw needs transfers).
  elide_draw_.vertex_shader = vertex_shader;
  elide_draw_.pixel_shader = pixel_shader;
  elide_draw_.primitive_type = primitive_type;
  elide_draw_.index_count = index_count;
  elide_draw_.indexed = index_buffer_info != nullptr;
  elide_draw_.major_mode_explicit = major_mode_explicit;
  elide_draw_.memexport = memexport_used;
  // M11 l101: d3d12_rt_update_memo may skip a no-op Update.
  if (!UpdateRenderTargetsMemo(is_rasterization_done, normalized_depth_control,
                               normalized_color_mask, *vertex_shader)) {
    return false;
  }
  // M11 l108: transfers the elision left out are performed after all if this
  // draw is not issued (pipeline still being created, a later failure).
  struct ElideDrawGuard {
    D3D12RenderTargetCache& render_target_cache;
    bool issued = false;
    ~ElideDrawGuard() {
      if (!issued) {
        render_target_cache.RestoreElidedTransfers();
      }
    }
  } elide_draw_guard{*render_target_cache_};
  // M11 l107: what this draw may write in the bound render targets (also
  // after a memo hit: the stencil write masks are not memo inputs).
  render_target_cache_->OnDrawRenderTargetWrites(
      normalized_depth_control, normalized_color_mask,
      uint8_t(regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK).stencilwritemask |
              regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF).stencilwritemask));
  // M11 l109 (d3d12_transfer_trigger_profile, d3d12_stencil_transfer_lazy_verify):
  // the next-event tracking of transferred planes sees every draw.
  if (render_target_cache_->XferTrackActive()) {
    render_target_cache_->OnDrawXferTrack(
        DescribeCurrentDrawForXfer(normalized_depth_control, normalized_color_mask));
  }
  perf_chain.Mark(rex::perf::PerfPhase::kRenderTargets);

  // Create the pipeline (for this, need the actually used render target formats
  // from the render target cache), translating the shaders - doing this now to
  // obtain the used textures.
  D3D12Shader::D3D12Translation* vertex_shader_translation =
      static_cast<D3D12Shader::D3D12Translation*>(
          vertex_shader->GetOrCreateTranslation(vertex_shader_modification.value));
  D3D12Shader::D3D12Translation* pixel_shader_translation =
      pixel_shader ? static_cast<D3D12Shader::D3D12Translation*>(
                         pixel_shader->GetOrCreateTranslation(pixel_shader_modification.value))
                   : nullptr;
  uint32_t bound_depth_and_color_render_target_bits;
  uint32_t bound_depth_and_color_render_target_formats[1 + xenos::kMaxColorRenderTargets];
  bool host_render_targets_used =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets;
  if (host_render_targets_used) {
    bound_depth_and_color_render_target_bits =
        render_target_cache_->GetLastUpdateBoundRenderTargets(
            bound_depth_and_color_render_target_formats);
  } else {
    bound_depth_and_color_render_target_bits = 0;
  }
  void* pipeline_handle;
  ID3D12RootSignature* root_signature;
  if (!pipeline_cache_->ConfigurePipeline(
          vertex_shader_translation, pixel_shader_translation, primitive_processing_result,
          normalized_depth_control, normalized_color_mask, bound_depth_and_color_render_target_bits,
          bound_depth_and_color_render_target_formats, &pipeline_handle, &root_signature)) {
    return false;
  }
  if (async_pipeline_wait_episode_.Observe(REXCVAR_GET(d3d12_async_pipeline_wait))) {
    const PendingWaitEpisode::Stats& stats = async_pipeline_wait_episode_.stats();
    REXGPU_INFO(
        "D3D12 async pipeline wait: episode ended, {} waits ({} ms total, {} ms max), "
        "{} timed out, {} failed, {} skipped over budget",
        stats.waits, stats.total_ms, stats.max_ms, stats.timeouts, stats.failed,
        stats.budget_skips);
  }
  // Mode changes are seen per draw; minute windows roll over at frame end.
  if (REXCVAR_GET(d3d12_async_pipeline_wait_always) != async_pipeline_wait_always_.enabled()) {
    ObserveAlwaysPipelineWait();
  }
  bool pipeline_pending = REXCVAR_GET(async_shader_compilation) &&
                          pipeline_cache_->GetD3D12PipelineByHandle(pipeline_handle) == nullptr;
  bool pipeline_waited = pipeline_pending && WaitForPendingPipeline(pipeline_handle);
  // After a wait, use the root signature of the now created pipeline rather
  // than the placeholder one returned by ConfigurePipeline.
  root_signature = SelectRootSignatureForDraw(
      pipeline_waited, root_signature,
      pipeline_waited ? pipeline_cache_->GetRootSignatureByHandle(pipeline_handle) : nullptr);
  if (pipeline_pending && !pipeline_waited) {
    if (render_audit_enabled_) {
      PipelineCache::PipelineAuditStatus pipeline_status =
          pipeline_cache_->GetPipelineAuditStatus(pipeline_handle);
      if (pipeline_status == PipelineCache::PipelineAuditStatus::kFailed) {
        ++render_audit_pso_failed_skip_;
      } else {
        ++render_audit_pso_pending_skip_;
      }
    }
    if (LiveryDiagEnabled()) {
      LiveryDiagOnPipelineSkip(pipeline_handle,
                               pipeline_cache_->GetPipelineAuditStatus(pipeline_handle) ==
                                   PipelineCache::PipelineAuditStatus::kFailed,
                               normalized_color_mask, normalized_depth_control);
    }
    perf_chain.SetExit(rex::perf::PerfDrawExit::kPipelineSkip);
    return true;
  }
  perf_chain.Mark(rex::perf::PerfPhase::kPipeline);

  // Update the textures - this may bind pipelines.
  uint32_t used_texture_mask =
      vertex_shader->GetUsedTextureMaskAfterTranslation() |
      (pixel_shader != nullptr ? pixel_shader->GetUsedTextureMaskAfterTranslation() : 0);
  // M11 l100 cp_draw_const_only_verify: whether the binding refresh has work
  // (checked before it runs, as a fast path would have to).
  const bool draw_fast_textures_out_of_sync =
      draw_fast_verify_ && texture_cache_->TexturesNeedRequest(used_texture_mask);
  texture_cache_->RequestTextures(used_texture_mask);
  perf_chain.Mark(rex::perf::PerfPhase::kTextures);

  // Bind the pipeline after configuring it and doing everything that may bind
  // other pipelines.
  if (current_guest_pipeline_ != pipeline_handle) {
    ++gpu_cat_counters_.pso_guest;
    deferred_command_list_.SetPipelineStateHandle(reinterpret_cast<void*>(pipeline_handle));
    current_guest_pipeline_ = pipeline_handle;
    current_external_pipeline_ = nullptr;
  }

  // Get dynamic rasterizer state.
  uint32_t draw_resolution_scale_x = texture_cache_->draw_resolution_scale_x();
  uint32_t draw_resolution_scale_y = texture_cache_->draw_resolution_scale_y();

  bool convert_z_to_float24 =
      host_render_targets_used && render_target_cache_->depth_float24_convert_in_pixel_shader();
  bool ps_writes_depth = pixel_shader && pixel_shader->writes_depth();

  // Build a cache key from all viewport-affecting state to skip redundant
  // recalculation when the viewport registers haven't changed between draws.
  ViewportCacheKey viewport_key;
  viewport_key.pa_cl_clip_cntl = regs[XE_GPU_REG_PA_CL_CLIP_CNTL];
  viewport_key.pa_cl_vte_cntl = regs[XE_GPU_REG_PA_CL_VTE_CNTL];
  viewport_key.pa_su_sc_mode_cntl = regs[XE_GPU_REG_PA_SU_SC_MODE_CNTL];
  viewport_key.pa_su_vtx_cntl = regs[XE_GPU_REG_PA_SU_VTX_CNTL];
  viewport_key.pa_sc_window_offset = regs[XE_GPU_REG_PA_SC_WINDOW_OFFSET];
  viewport_key.normalized_depth_control = normalized_depth_control.value;
  std::memcpy(viewport_key.vport_regs, &regs[XE_GPU_REG_PA_CL_VPORT_XSCALE],
              sizeof(viewport_key.vport_regs));
  viewport_key.flags = (uint32_t(convert_z_to_float24) << 0) |
                       (uint32_t(host_render_targets_used) << 1) | (uint32_t(ps_writes_depth) << 2);

  draw_util::ViewportInfo viewport_info;
  if (viewport_cache_valid_ && viewport_key == previous_viewport_key_) {
    viewport_info = previous_viewport_info_;
  } else {
    draw_util::GetHostViewportInfo(regs, draw_resolution_scale_x, draw_resolution_scale_y, true,
                                   D3D12_VIEWPORT_BOUNDS_MAX, D3D12_VIEWPORT_BOUNDS_MAX, false,
                                   normalized_depth_control, convert_z_to_float24,
                                   host_render_targets_used, ps_writes_depth, viewport_info);
    previous_viewport_key_ = viewport_key;
    previous_viewport_info_ = viewport_info;
    viewport_cache_valid_ = true;
  }

  draw_util::Scissor scissor;
  draw_util::GetScissor(regs, scissor);
  scissor.offset[0] *= draw_resolution_scale_x;
  scissor.offset[1] *= draw_resolution_scale_y;
  scissor.extent[0] *= draw_resolution_scale_x;
  scissor.extent[1] *= draw_resolution_scale_y;

  // Update viewport, scissor, blend factor and stencil reference.
  UpdateFixedFunctionState(viewport_info, scissor, primitive_polygonal, normalized_depth_control);

  // Update system constants before uploading them.
  // TODO(Triang3l): With ROV, pass the disabled render target mask for safety.
  UpdateSystemConstantValues(memexport_used, primitive_polygonal,
                             primitive_processing_result.line_loop_closing_index,
                             primitive_processing_result.host_shader_index_endian, viewport_info,
                             used_texture_mask, normalized_depth_control, normalized_color_mask);

  // Update constant buffers, descriptors and root parameters.
  if (!UpdateBindings(vertex_shader, pixel_shader, root_signature, memexport_used)) {
    return false;
  }
  perf_chain.Mark(rex::perf::PerfPhase::kBindings);
  // M11 l96 draw identity census (draws that reached this point).
  {
    uint64_t render_target_key = CensusMixKey(bound_depth_and_color_render_target_bits,
                                              render_target_cache_->LastUpdateRenderTargetKey());
    if (host_render_targets_used) {
      for (const uint32_t format : bound_depth_and_color_render_target_formats) {
        render_target_key = CensusMixKey(render_target_key, format);
      }
    }
    if (draw_fast_verify_) {
      // M11 l100: the constants-only fast path candidates and what the full
      // path produced for them (before the census resets its dirty state).
      DrawFastInputs fast_in;
      fast_in.state_changed = draw_identity_.dirty.state_changed;
      fast_in.fetch_changed = draw_fast_fetch_changed_;
      fast_in.copy_epoch = draw_fast_copy_epoch_;
      fast_in.submission = submission_current_;
      fast_in.initiator =
          uint32_t(primitive_type) |
          (index_buffer_info ? (uint32_t(1) << 8) | (uint32_t(index_buffer_info->format) << 9) |
                                   (uint32_t(index_buffer_info->endianness) << 12)
                             : 0) |
          (uint32_t(major_mode_explicit) << 16);
      fast_in.vertex_shader = active_vertex_shader();
      fast_in.pixel_shader = active_pixel_shader();
      fast_in.memexport = memexport_used;
      fast_in.textures_out_of_sync = draw_fast_textures_out_of_sync;
      DrawFastOutcome fast_out;
      fast_out.pipeline = uint64_t(reinterpret_cast<uintptr_t>(pipeline_handle));
      fast_out.root_signature = uint64_t(reinterpret_cast<uintptr_t>(root_signature));
      fast_out.render_targets = render_target_key;
      fast_out.vertex_translation =
          uint64_t(reinterpret_cast<uintptr_t>(vertex_shader_translation));
      fast_out.pixel_translation = uint64_t(reinterpret_cast<uintptr_t>(pixel_shader_translation));
      uint64_t primitive_key =
          L100MixKey(0, uint64_t(primitive_processing_result.host_primitive_type));
      primitive_key =
          L100MixKey(primitive_key, uint64_t(primitive_processing_result.host_vertex_shader_type));
      primitive_key =
          L100MixKey(primitive_key, uint64_t(primitive_processing_result.tessellation_mode));
      primitive_key =
          L100MixKey(primitive_key, uint64_t(primitive_processing_result.index_buffer_type));
      primitive_key =
          L100MixKey(primitive_key, uint64_t(primitive_processing_result.host_index_format));
      primitive_key =
          L100MixKey(primitive_key, uint64_t(primitive_processing_result.host_shader_index_endian));
      primitive_key = L100MixKey(
          primitive_key, uint64_t(primitive_processing_result.host_primitive_reset_enabled));
      fast_out.primitive = primitive_key;
      fast_out.texture_descriptors = draw_identity_.bindings_written;
      draw_fast_verifier_.Evaluate(fast_in, fast_out, l100_counters_);
    }
    draw_fast_fetch_changed_ = false;
    draw_identity_.Evaluate(uint64_t(reinterpret_cast<uintptr_t>(pipeline_handle)),
                            render_target_key, active_vertex_shader(), active_pixel_shader(),
                            packet_counters_);
  }
  // Must not call anything that can change the descriptor heap from now on!

  // Ensure vertex buffers are resident.
  const Shader::ConstantRegisterMap& constant_map_vertex = vertex_shader->constant_register_map();
  ++vb_draw_seq_;
  for (uint32_t i = 0; i < rex::countof(constant_map_vertex.vertex_fetch_bitmap); ++i) {
    uint32_t vfetch_bits_remaining = constant_map_vertex.vertex_fetch_bitmap[i];
    uint32_t j;
    while (rex::bit_scan_forward(vfetch_bits_remaining, &j)) {
      vfetch_bits_remaining &= ~(uint32_t(1) << j);
      uint32_t vfetch_index = i * 32 + j;
      uint64_t vfetch_bit = uint64_t(1) << (vfetch_index & 63);
      ++vb_counters_.slots;
      // M11 l118 (util/vb_slot_check.h): both skips only while every page of
      // the range is still valid in shared memory (d3d12_vb_skip_validate);
      // an in-sync slot's state is its last request (the bit is set only
      // with the state, and a fetch constant write clears it).
      bool vb_force_request = false;
      if (vertex_buffers_in_sync_[vfetch_index >> 6] & vfetch_bit) {
        const VertexBufferState& synced = vertex_buffer_states_[vfetch_index];
        const bool valid =
            shared_memory_->IsRangeValidLockFree(synced.address << 2, synced.size << 2);
        if (!valid) {
          NoteVbStale(vfetch_index, synced.address, synced.size, VbSkipKind::kInSync);
        }
        if (DecideVbSkip(VbSkipKind::kInSync, valid, vb_validate_, vb_counters_)) {
          continue;
        }
        vb_force_request = true;
      }
      xenos::xe_gpu_vertex_fetch_t vfetch_constant = regs.GetVertexFetch(vfetch_index);
      switch (vfetch_constant.type) {
        case xenos::FetchConstantType::kVertex:
          break;
        case xenos::FetchConstantType::kInvalidVertex:
          if (REXCVAR_GET(gpu_allow_invalid_fetch_constants)) {
            break;
          }
          REXGPU_WARN(
              "Vertex fetch constant {} ({:08X} {:08X}) has \"invalid\" type! "
              "This is incorrect behavior, but you can try bypassing this by "
              "launching Xenia with --gpu_allow_invalid_fetch_constants=true.",
              vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
          return false;
        default:
          REXGPU_WARN("Vertex fetch constant {} ({:08X} {:08X}) is completely invalid!",
                      vfetch_index, vfetch_constant.dword_0, vfetch_constant.dword_1);
          return false;
      }
      VertexBufferState& state = vertex_buffer_states_[vfetch_index];
      if (!vb_force_request && state.address == vfetch_constant.address &&
          state.size == vfetch_constant.size) {
        const bool valid = shared_memory_->IsRangeValidLockFree(vfetch_constant.address << 2,
                                                                vfetch_constant.size << 2);
        if (!valid) {
          NoteVbStale(vfetch_index, vfetch_constant.address, vfetch_constant.size,
                      VbSkipKind::kSame);
        }
        if (DecideVbSkip(VbSkipKind::kSame, valid, vb_validate_, vb_counters_)) {
          vertex_buffers_in_sync_[vfetch_index >> 6] |= vfetch_bit;
          continue;
        }
      }
      ++vb_counters_.requests;
      SharedMemory::ScopedRequestSource census_source(*shared_memory_,
                                                      SharedMemory::RequestSource::kVertex);
      // M11 l121: the slot of this request for the MCLA_SHM_HOT_PAGES list.
      shared_memory_->SetHotRequestSlot(int32_t(vfetch_index));
      const bool vb_requested =
          shared_memory_->RequestRange(vfetch_constant.address << 2, vfetch_constant.size << 2);
      shared_memory_->SetHotRequestSlot(-1);
      if (!vb_requested) {
        REXGPU_ERROR(
            "Failed to request vertex buffer at 0x{:08X} (size {}) in the "
            "shared memory",
            vfetch_constant.address << 2, vfetch_constant.size << 2);
        return false;
      }
      state.address = vfetch_constant.address;
      state.size = vfetch_constant.size;
      vertex_buffers_in_sync_[vfetch_index >> 6] |= vfetch_bit;
    }
  }

  // Gather memexport ranges and ensure the heaps for them are resident, and
  // also load the data surrounding the export and to fill the regions that
  // won't be modified by the shaders.
  memexport_ranges_.clear();
  if (memexport_used_vertex) {
    draw_util::AddMemExportRanges(regs, *vertex_shader, memexport_ranges_);
  }
  if (memexport_used_pixel) {
    draw_util::AddMemExportRanges(regs, *pixel_shader, memexport_ranges_);
  }
  if (memexport_used) {
    // M10 watch census: only the memexport requests are attributed to it.
    SharedMemory::ScopedRequestSource memexport_census_source(
        *shared_memory_, SharedMemory::RequestSource::kMemexport);
    for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
      if (!shared_memory_->RequestRange(memexport_range.base_address_dwords << 2,
                                        memexport_range.size_bytes)) {
        REXGPU_ERROR(
            "Failed to request memexport stream at 0x{:08X} (size {}) in the "
            "shared memory",
            memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
        return false;
      }
    }
    if (memexport_ranges_.empty()) {
      if (!shared_memory_->RequestRange(0, SharedMemory::kBufferSize)) {
        REXGPU_ERROR(
            "Failed to request full shared memory residency for unresolved "
            "memexport destinations");
        return false;
      }
    }
  }
  perf_chain.Mark(rex::perf::PerfPhase::kVertexRanges);

  // Primitive topology.
  D3D_PRIMITIVE_TOPOLOGY primitive_topology;
  if (primitive_processing_result.IsTessellated()) {
    switch (primitive_processing_result.host_primitive_type) {
      // TODO(Triang3l): Support all primitive types.
      case xenos::PrimitiveType::kTriangleList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kTrianglePatch:
        primitive_topology =
            (regs.Get<reg::VGT_HOS_CNTL>().tess_mode == xenos::TessellationMode::kAdaptive)
                ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
                : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
        break;
      case xenos::PrimitiveType::kQuadPatch:
        primitive_topology =
            (regs.Get<reg::VGT_HOS_CNTL>().tess_mode == xenos::TessellationMode::kAdaptive)
                ? D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST
                : D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST;
        break;
      default:
        REXGPU_ERROR(
            "Host tessellated primitive type {} returned by the primitive "
            "processor is not supported by the Direct3D 12 command processor",
            uint32_t(primitive_processing_result.host_primitive_type));
        assert_unhandled_case(primitive_processing_result.host_primitive_type);
        return false;
    }
  } else {
    switch (primitive_processing_result.host_primitive_type) {
      case xenos::PrimitiveType::kPointList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_POINTLIST;
        break;
      case xenos::PrimitiveType::kLineList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST;
        break;
      case xenos::PrimitiveType::kLineStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINESTRIP;
        break;
      case xenos::PrimitiveType::kTriangleList:
      case xenos::PrimitiveType::kRectangleList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
        break;
      case xenos::PrimitiveType::kTriangleStrip:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP;
        break;
      case xenos::PrimitiveType::kQuadList:
        primitive_topology = D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ;
        break;
      default:
        REXGPU_ERROR(
            "Host primitive type {} returned by the primitive processor is not "
            "supported by the Direct3D 12 command processor",
            uint32_t(primitive_processing_result.host_primitive_type));
        assert_unhandled_case(primitive_processing_result.host_primitive_type);
        return false;
    }
  }
  SetPrimitiveTopology(primitive_topology);
  // Must not call anything that may change the primitive topology from now on!

  // Draw.
  if (primitive_processing_result.index_buffer_type ==
      PrimitiveProcessor::ProcessedIndexBufferType::kNone) {
    if (memexport_used) {
      shared_memory_->UseForWriting();
    } else {
      shared_memory_->UseForReading();
    }
    SubmitBarriers();
    PROFILE_DRAW_CALL();
    PROFILE_VERTICES(primitive_processing_result.host_draw_vertex_count);
    // M11 l108 / l110: the verifies' occlusion queries around the draw (the
    // draw extent verify issues it in two scissored parts).
    D3D12_RECT verify_parts[2];
    const D3D12_RECT verify_scissor = ff_scissor_;
    const uint32_t verify_part_count = render_target_cache_->DrawVerifyBegin(
        active_occlusion_query_.valid, verify_scissor, verify_parts);
    for (uint32_t part = 0; part < verify_part_count; ++part) {
      if (verify_part_count > 1) {
        SetScissorRect(verify_parts[part]);
      }
      render_target_cache_->DrawVerifyBeginPart(part);
      deferred_command_list_.D3DDrawInstanced(primitive_processing_result.host_draw_vertex_count, 1,
                                              0, 0);
      render_target_cache_->DrawVerifyEndPart(part);
    }
    if (verify_part_count > 1) {
      SetScissorRect(verify_scissor);
    }
    render_target_cache_->DrawVerifyEnd();
    elide_draw_guard.issued = true;
  } else {
    D3D12_INDEX_BUFFER_VIEW index_buffer_view;
    index_buffer_view.SizeInBytes = primitive_processing_result.host_draw_vertex_count;
    if (primitive_processing_result.host_index_format == xenos::IndexFormat::kInt16) {
      index_buffer_view.SizeInBytes *= sizeof(uint16_t);
      index_buffer_view.Format = DXGI_FORMAT_R16_UINT;
    } else {
      index_buffer_view.SizeInBytes *= sizeof(uint32_t);
      index_buffer_view.Format = DXGI_FORMAT_R32_UINT;
    }
    ID3D12Resource* scratch_index_buffer = nullptr;
    switch (primitive_processing_result.index_buffer_type) {
      case PrimitiveProcessor::ProcessedIndexBufferType::kGuestDMA: {
        if (memexport_used) {
          // If the shared memory is a UAV, it can't be used as an index buffer
          // (UAV is a read/write state, index buffer is a read-only state).
          // Need to copy the indices to a buffer in the index buffer state.
          scratch_index_buffer = RequestScratchGPUBuffer(index_buffer_view.SizeInBytes,
                                                         D3D12_RESOURCE_STATE_COPY_DEST);
          if (scratch_index_buffer == nullptr) {
            return false;
          }
          shared_memory_->UseAsCopySource();
          SubmitBarriers();
          deferred_command_list_.D3DCopyBufferRegion(
              scratch_index_buffer, 0, shared_memory_->GetBuffer(),
              primitive_processing_result.guest_index_base, index_buffer_view.SizeInBytes);
          PushTransitionBarrier(scratch_index_buffer, D3D12_RESOURCE_STATE_COPY_DEST,
                                D3D12_RESOURCE_STATE_INDEX_BUFFER);
          index_buffer_view.BufferLocation = scratch_index_buffer->GetGPUVirtualAddress();
        } else {
          index_buffer_view.BufferLocation =
              shared_memory_->GetGPUAddress() + primitive_processing_result.guest_index_base;
        }
      } break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostConverted:
        index_buffer_view.BufferLocation = primitive_processor_->GetConvertedIndexBufferGpuAddress(
            primitive_processing_result.host_index_buffer_handle);
        break;
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForAuto:
      case PrimitiveProcessor::ProcessedIndexBufferType::kHostBuiltinForDMA:
        index_buffer_view.BufferLocation = primitive_processor_->GetBuiltinIndexBufferGpuAddress(
            primitive_processing_result.host_index_buffer_handle);
        break;
      default:
        assert_unhandled_case(primitive_processing_result.index_buffer_type);
        return false;
    }
    // M11 l117 L2 (d3d12_ib_view_cache, d3d12_ib_view_cache_verify): the
    // index buffer is command-list state (it survives pipeline and root
    // signature changes); the cache is reset with every new command list.
    if (l117_options_.ib_cache || l117_options_.ib_cache_verify) {
      ++l117_counters_.ib_considered;
      IbViewL117 ib;
      ib.location = uint64_t(index_buffer_view.BufferLocation);
      ib.size = uint32_t(index_buffer_view.SizeInBytes);
      ib.format = uint32_t(index_buffer_view.Format);
      IbL117Refuse ib_refuse = IbL117Refuse::kFirst;
      bool ib_skip = false;
      if (ib_view_cache_.Matches(ib, &ib_refuse)) {
        ++l117_counters_.ib_would;
        if (l117_options_.ib_cache_verify) {
          ++l117_counters_.ib_verified;
          const D3D12_INDEX_BUFFER_VIEW& last = deferred_command_list_.last_index_buffer();
          if (!deferred_command_list_.last_index_buffer_valid() ||
              last.BufferLocation != index_buffer_view.BufferLocation ||
              last.SizeInBytes != index_buffer_view.SizeInBytes ||
              last.Format != index_buffer_view.Format) {
            ++l117_counters_.ib_mismatch;
          }
        } else {
          ++l117_counters_.ib_skipped;
          ib_skip = true;
        }
      } else {
        ++l117_counters_.ib_refuse[size_t(ib_refuse)];
      }
      if (!ib_skip) {
        deferred_command_list_.D3DIASetIndexBuffer(&index_buffer_view);
        ib_view_cache_.Set(ib);
      }
    } else {
      deferred_command_list_.D3DIASetIndexBuffer(&index_buffer_view);
    }
    if (memexport_used) {
      shared_memory_->UseForWriting();
    } else {
      shared_memory_->UseForReading();
    }
    SubmitBarriers();
    PROFILE_DRAW_CALL();
    PROFILE_VERTICES(primitive_processing_result.host_draw_vertex_count);
    D3D12_RECT verify_parts[2];
    const D3D12_RECT verify_scissor = ff_scissor_;
    const uint32_t verify_part_count = render_target_cache_->DrawVerifyBegin(
        active_occlusion_query_.valid, verify_scissor, verify_parts);
    for (uint32_t part = 0; part < verify_part_count; ++part) {
      if (verify_part_count > 1) {
        SetScissorRect(verify_parts[part]);
      }
      render_target_cache_->DrawVerifyBeginPart(part);
      deferred_command_list_.D3DDrawIndexedInstanced(
          primitive_processing_result.host_draw_vertex_count, 1, 0, 0, 0);
      render_target_cache_->DrawVerifyEndPart(part);
    }
    if (verify_part_count > 1) {
      SetScissorRect(verify_scissor);
    }
    render_target_cache_->DrawVerifyEnd();
    elide_draw_guard.issued = true;
    if (scratch_index_buffer != nullptr) {
      ReleaseScratchGPUBuffer(scratch_index_buffer, D3D12_RESOURCE_STATE_INDEX_BUFFER);
    }
  }

  // M11 l105 (MCLA_GPU_CAT): draws by MSAA, the scissor x samples proxy and
  // the rectangle-list draws of the tiling audit.
  ++gpu_cat_counters_.draws_msaa[gpu_cat_msaa];
  // M11 l107 (MCLA_GPU_SURF draws_by_key): draws per surface key and offset.
  gpu_surf_audit_.OnDraw(gpu_surf_last_key_);
  gpu_cat_counters_.scissor_samples += (uint64_t(scissor.extent[0]) * scissor.extent[1])
                                       << gpu_cat_msaa;
  if (primitive_type == xenos::PrimitiveType::kRectangleList) {
    gpu_surf_audit_.OnRectDraw(scissor.extent[0] >=
                               gpu_cat_surface_info.surface_pitch * draw_resolution_scale_x);
  }

  if (render_audit_enabled_) {
    ++render_audit_draw_issued_;
    bool draw_indexed = primitive_processing_result.index_buffer_type !=
                        PrimitiveProcessor::ProcessedIndexBufferType::kNone;
    if (draw_indexed) {
      ++render_audit_draw_indexed_;
    } else {
      ++render_audit_draw_nonindexed_;
    }
    if (normalized_depth_control.z_enable) {
      ++render_audit_depth_test_;
    }
    if (normalized_depth_control.z_write_enable) {
      ++render_audit_depth_write_;
    }
    if (normalized_depth_control.stencil_enable) {
      ++render_audit_stencil_;
    }
    bool depth_bound =
        host_render_targets_used && (bound_depth_and_color_render_target_bits & UINT32_C(1)) != 0;
    if (depth_bound) {
      ++render_audit_depth_bound_;
    } else if (host_render_targets_used &&
               (normalized_depth_control.z_enable || normalized_depth_control.z_write_enable ||
                normalized_depth_control.stencil_enable)) {
      ++render_audit_depth_without_bound_;
    }
    uint32_t msaa_index = uint32_t(regs.Get<reg::RB_SURFACE_INFO>().msaa_samples);
    if (msaa_index < rex::countof(render_audit_msaa_)) {
      ++render_audit_msaa_[msaa_index];
    }
    uint32_t guest_msaa = UINT32_C(1) << msaa_index;
    auto record_render_target_bind = [this, msaa_index, guest_msaa, normalized_depth_control](
                                         uint32_t slot_id, const char* slot_name,
                                         uint32_t guest_format, int32_t storage_format,
                                         bool host_bound) {
      uint64_t key = uint64_t(slot_id & 0x7);
      key |= uint64_t(guest_format & 0xF) << 3;
      key |= uint64_t(uint32_t(storage_format + 1) & 0x1F) << 7;
      key |= uint64_t(msaa_index & 0x3) << 12;
      key |= uint64_t(normalized_depth_control.z_enable != 0) << 14;
      key |= uint64_t(normalized_depth_control.z_write_enable != 0) << 15;
      key |= uint64_t(normalized_depth_control.stencil_enable != 0) << 16;
      key |= uint64_t(host_bound) << 17;
      for (uint32_t i = 0; i < render_audit_bind_record_count_; ++i) {
        if (render_audit_bind_keys_[i] == key) {
          return;
        }
      }
      if (render_audit_bind_record_count_ >= kRenderAuditBindRecordLimit) {
        ++render_audit_bind_overflow_;
        return;
      }
      REXGPU_INFO(
          "XENOS_AUDIT_BIND v=1 id={} slot={} guest_fmt={} storage_fmt={} guest_msaa={} "
          "depth_test={} depth_write={} stencil={} host_bound={}",
          render_audit_bind_record_count_, slot_name, guest_format, storage_format, guest_msaa,
          uint32_t(normalized_depth_control.z_enable != 0),
          uint32_t(normalized_depth_control.z_write_enable != 0),
          uint32_t(normalized_depth_control.stencil_enable != 0), uint32_t(host_bound));
      render_audit_bind_keys_[render_audit_bind_record_count_++] = key;
    };
    bool depth_used = normalized_depth_control.z_enable ||
                      normalized_depth_control.z_write_enable ||
                      normalized_depth_control.stencil_enable;
    if (depth_used) {
      int32_t storage_format =
          depth_bound ? int32_t(bound_depth_and_color_render_target_formats[0]) : -1;
      record_render_target_bind(0, "depth", uint32_t(regs.Get<reg::RB_DEPTH_INFO>().depth_format),
                                storage_format, depth_bound);
    }
    static const char* const color_slot_names[xenos::kMaxColorRenderTargets] = {"color0", "color1",
                                                                                "color2", "color3"};
    for (uint32_t i = 0; i < xenos::kMaxColorRenderTargets; ++i) {
      if (((normalized_color_mask >> (i * 4)) & 0xF) == 0) {
        continue;
      }
      bool color_bound = host_render_targets_used &&
                         (bound_depth_and_color_render_target_bits & (UINT32_C(1) << (1 + i))) != 0;
      int32_t storage_format =
          color_bound ? int32_t(bound_depth_and_color_render_target_formats[1 + i]) : -1;
      uint32_t guest_format = uint32_t(
          regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]).color_format);
      record_render_target_bind(1 + i, color_slot_names[i], guest_format, storage_format,
                                color_bound);
    }
  }

  if (memexport_used) {
    // Make sure this memexporting draw is ordered with other work using shared
    // memory as a UAV.
    // TODO(Triang3l): Find some PM4 command that can be used for indication of
    // when memexports should be awaited?
    shared_memory_->MarkUAVWritesCommitNeeded();
    // Invalidate textures in memexported memory and watch for changes.
    if (!memexport_ranges_.empty()) {
      for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
        shared_memory_->RangeWrittenByGpu(memexport_range.base_address_dwords << 2,
                                          memexport_range.size_bytes);
      }
    } else {
      // Stream constants can be invalid or dynamic, so exact destinations may
      // be unknown. Keep invalidation conservative in this case.
      shared_memory_->RangeWrittenByGpu(0, SharedMemory::kBufferSize);
    }
    if (IsReadbackMemexportEnabled(REXCVAR_GET(d3d12_readback_memexport)) &&
        !memexport_ranges_.empty()) {
      uint32_t memexport_total_size = 0;
      for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
        memexport_total_size += memexport_range.size_bytes;
      }
      if (memexport_total_size != 0) {
        if (REXCVAR_GET(readback_memexport_fast)) {
          IssueDraw_MemexportReadbackFastPath(memexport_total_size);
        } else {
          IssueDraw_MemexportReadbackFullPath(memexport_total_size);
        }
      }
    }
  }

  perf_chain.Mark(rex::perf::PerfPhase::kRecord);
  perf_chain.SetExit(rex::perf::PerfDrawExit::kIssued);
  return true;
}

bool D3D12CommandProcessor::IssueDraw_MemexportReadbackFullPath(uint32_t total_size) {
  if (!total_size || memexport_ranges_.empty()) {
    return true;
  }
  // M11 l105 (MCLA_GPU_CAT).
  GpuCatScope gpu_cat_scope(*this, GpuCat::kReadbackCopy);

  ID3D12Resource* readback_buffer = RequestReadbackBuffer(total_size);
  if (!readback_buffer) {
    return true;
  }

  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  uint32_t readback_buffer_offset = 0;
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback_buffer, readback_buffer_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    readback_buffer_offset += memexport_range.size_bytes;
  }

  if (!AwaitAllQueueOperationsCompletion()) {
    return true;
  }

  D3D12_RANGE readback_range = {};
  readback_range.Begin = 0;
  readback_range.End = total_size;
  void* readback_mapping = nullptr;
  if (FAILED(readback_buffer->Map(0, &readback_range, &readback_mapping))) {
    return true;
  }

  const uint8_t* readback_bytes = reinterpret_cast<const uint8_t*>(readback_mapping);
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    std::memcpy(memory_->TranslatePhysical(memexport_range.base_address_dwords << 2),
                readback_bytes, memexport_range.size_bytes);
    readback_bytes += memexport_range.size_bytes;
  }

  D3D12_RANGE readback_write_range = {};
  readback_buffer->Unmap(0, &readback_write_range);
  return true;
}

bool D3D12CommandProcessor::IssueDraw_MemexportReadbackFastPath(uint32_t total_size) {
  if (!total_size || memexport_ranges_.empty()) {
    return true;
  }
  // M11 l105 (MCLA_GPU_CAT).
  GpuCatScope gpu_cat_scope(*this, GpuCat::kReadbackCopy);

  const uint64_t readback_key =
      MakeMemexportReadbackKey(memexport_ranges_.front().base_address_dwords, total_size);
  ReadbackBuffer& readback = memexport_readback_buffers_[readback_key];
  readback.last_used_frame = frame_current_;

  auto ensure_readback_slot = [&](uint32_t index, uint32_t size) -> bool {
    if (readback.buffers[index] && readback.mapped_data[index] && size <= readback.sizes[index]) {
      return true;
    }

    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer = nullptr;
    if (FAILED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      return false;
    }

    D3D12_RANGE read_range = {0, size};
    void* mapped_data = nullptr;
    if (FAILED(buffer->Map(0, &read_range, &mapped_data))) {
      buffer->Release();
      return false;
    }

    if (readback.buffers[index]) {
      if (!AwaitAllQueueOperationsCompletion()) {
        buffer->Unmap(0, nullptr);
        buffer->Release();
        return false;
      }
      if (readback.mapped_data[index]) {
        readback.buffers[index]->Unmap(0, nullptr);
      }
      readback.buffers[index]->Release();
    }

    readback.buffers[index] = buffer;
    readback.mapped_data[index] = mapped_data;
    readback.sizes[index] = size;
    readback.submission_written[index] = 0;
    readback.submission_last_gpu[index] = 0;
    readback.written_size[index] = 0;
    return true;
  };

  const uint32_t write_index = readback.current_index;
  const uint32_t read_index = 1 - write_index;
  const uint32_t readback_size = AlignReadbackBufferSize(total_size);
  if (!ensure_readback_slot(write_index, readback_size)) {
    return IssueDraw_MemexportReadbackFullPath(total_size);
  }

  shared_memory_->UseAsCopySource();
  SubmitBarriers();
  ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
  uint32_t readback_offset = 0;
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    deferred_command_list_.D3DCopyBufferRegion(
        readback.buffers[write_index], readback_offset, shared_memory_buffer,
        memexport_range.base_address_dwords << 2, memexport_range.size_bytes);
    readback_offset += memexport_range.size_bytes;
  }
  readback.submission_written[write_index] = submission_current_;
  readback.submission_last_gpu[write_index] = submission_current_;
  readback.written_size[write_index] = total_size;

  CheckSubmissionFence(0);
  bool previous_slot_ready = readback.buffers[read_index] && readback.mapped_data[read_index] &&
                             total_size <= readback.sizes[read_index] &&
                             total_size <= readback.written_size[read_index] &&
                             readback.submission_written[read_index] &&
                             readback.submission_written[read_index] <= submission_completed_;
  if (!previous_slot_ready) {
    IssueDraw_MemexportReadbackFullPath(total_size);
    readback.current_index = read_index;
    return true;
  }

  const uint8_t* readback_bytes = static_cast<const uint8_t*>(readback.mapped_data[read_index]);
  for (const draw_util::MemExportRange& memexport_range : memexport_ranges_) {
    std::memcpy(memory_->TranslatePhysical(memexport_range.base_address_dwords << 2),
                readback_bytes, memexport_range.size_bytes);
    readback_bytes += memexport_range.size_bytes;
  }
  readback.current_index = read_index;
  return true;
}

void D3D12CommandProcessor::InitializeTrace() {
  CommandProcessor::InitializeTrace();

  if (!BeginSubmission(false)) {
    return;
  }
  bool render_target_cache_submitted = render_target_cache_->InitializeTraceSubmitDownloads();
  bool shared_memory_submitted = shared_memory_->InitializeTraceSubmitDownloads();
  if (!render_target_cache_submitted && !shared_memory_submitted) {
    return;
  }
  AwaitAllQueueOperationsCompletion();
  if (render_target_cache_submitted) {
    render_target_cache_->InitializeTraceCompleteDownloads();
  }
  if (shared_memory_submitted) {
    shared_memory_->InitializeTraceCompleteDownloads();
  }
}

bool D3D12CommandProcessor::IssueCopy() {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES
  rex::perf::ScopedPerfRegion perf_copy(perf_split_active_, rex::perf::PerfRegion::kCopy);
  // M11 l100 cp_draw_const_only_verify: a resolve between two draws.
  ++draw_fast_copy_epoch_;
  // KI-069 freeze watchdog: IssueCopy state (cleared on every exit).
  freeze_copy_seq_.store(freeze_copy_seq_.load(std::memory_order_relaxed) + 1,
                         std::memory_order_relaxed);
  freeze_copy_begin_ns_.store(rex::perf::CpScopeNowNs(), std::memory_order_relaxed);
  freeze_copy_address_.store(0, std::memory_order_relaxed);
  freeze_copy_length_.store(0, std::memory_order_relaxed);
  freeze_copy_active_.store(true, std::memory_order_release);
  struct FreezeCopyClear {
    std::atomic<bool>& active;
    ~FreezeCopyClear() { active.store(false, std::memory_order_release); }
  } freeze_copy_clear{freeze_copy_active_};
  if (!BeginSubmission(true)) {
    return false;
  }
  // M11 l105 (MCLA_GPU_CAT): the resolve (its dump and clear have their own
  // categories, read-back copies too).
  GpuCatScope gpu_cat_scope(*this, GpuCat::kResolveCopy);
  ReadbackResolveMode readback_mode = GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve));
  if (readback_mode == ReadbackResolveMode::kDisabled) {
    uint32_t written_address, written_length;
    rex::perf::ScopedPerfRegion perf_resolve(perf_split_active_, rex::perf::PerfRegion::kResolve);
    const bool resolved = render_target_cache_->Resolve(*memory_, *shared_memory_, *texture_cache_,
                                                        written_address, written_length);
    if (resolved) {
      swap_writes_.OnWrite(written_address, written_length);  // l116
    }
    return resolved;
  }
  return IssueCopy_ReadbackResolvePath();
}

bool D3D12CommandProcessor::IssueCopy_ReadbackResolvePath() {
  uint32_t written_address, written_length;
  {
    rex::perf::ScopedPerfRegion perf_resolve(perf_split_active_, rex::perf::PerfRegion::kResolve);
    if (!render_target_cache_->Resolve(*memory_, *shared_memory_, *texture_cache_, written_address,
                                       written_length)) {
      return false;
    }
  }
  freeze_copy_address_.store(written_address, std::memory_order_relaxed);
  freeze_copy_length_.store(written_length, std::memory_order_relaxed);
  // M11 l116 (KI-086): resolve destinations since the previous swap.
  swap_writes_.OnWrite(written_address, written_length);

  if (!written_length) {
    return true;
  }

  if (!memory_->TranslatePhysical(written_address)) {
    return true;
  }

  bool is_scaled = texture_cache_->IsDrawResolutionScaled();
  // d3d12_perf_split: the copy outcome is counted on every exit below, and
  // the read-back setup and GPU copy recording are timed until the wait.
  PerfReadbackOutcome perf_outcome;
  perf_outcome.accumulator = perf_split_active_;
  rex::perf::ScopedPerfRegion perf_readback_gpu(perf_split_active_,
                                                rex::perf::PerfRegion::kReadbackGpu);
  // d3d12_livery_diag: reported when this scope ends, on every exit below.
  LiveryResolveDiagScope diag;
  diag.diag1 = LiveryDiagEnabled();
  diag.diag2 = LiveryDiag2Enabled();
  if (diag.diag1 || diag.diag2) {
    diag.processor = this;
    diag.mode = GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve));
    diag.scaled = is_scaled;
    diag.written_address = written_address;
    diag.written_length = written_length;
  }
  uint64_t resolve_key = MakeReadbackResolveKey(written_address, written_length);
  // d3d12_readback_sync_composite: the rules see the live keys before this
  // resolve updates its own entry. Also evaluated for the diagnostics.
  bool sync_enabled = ReadbackSyncEnabled();
  // Read once for the whole resolve (M10-002 plans the slots before recording).
  ReadbackResolveMode readback_mode = GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve));
  bool use_delayed_sync =
      readback_mode == ReadbackResolveMode::kFast || readback_mode == ReadbackResolveMode::kSome;
  // d3d12_readback_sync_steady_exempt: the key's consecutive-frame run,
  // tracked for every resolve.
  uint32_t steady_run;
  uint32_t steady_previous_run = 0;
  {
    auto existing = readback_buffers_.find(resolve_key);
    bool key_live = existing != readback_buffers_.end();
    if (key_live) {
      steady_previous_run = existing->second.consecutive_frames;
    }
    steady_run =
        NextReadbackConsecutiveFrames(key_live, key_live ? existing->second.last_used_frame : 0,
                                      steady_previous_run, frame_current_);
  }
  bool steady_enabled = false;
  ReadbackSyncSteadyFilter steady_filter = ReadbackSyncSteadyFilter::kNotCandidate;
  ReadbackSyncKeyShape sync_shape;
  if (use_delayed_sync && (sync_enabled || diag.diag2)) {
    const D3D12RenderTargetCache::LastResolveDiagInfo& info =
        render_target_cache_->last_resolve_diag_info();
    ReadbackSyncResolve sync_resolve;
    sync_resolve.source_is_color = info.copy_src_select < xenos::kMaxColorRenderTargets;
    sync_resolve.source_edram_base = info.source_edram_base;
    sync_resolve.width = info.width;
    sync_resolve.height = info.height;
    sync_resolve.dest_format = info.copy_dest_format;
    const FormatInfo* sync_format_info = FormatInfo::Get(info.copy_dest_format);
    sync_resolve.bits_per_pixel = sync_format_info ? sync_format_info->bits_per_pixel : 0;
    sync_resolve.address = written_address;
    sync_resolve.length = written_length;
    sync_resolve.frame = frame_current_;
    sync_resolve.consecutive_frames = steady_run;
    auto existing = readback_buffers_.find(resolve_key);
    if (existing != readback_buffers_.end()) {
      sync_resolve.key_live = true;
      sync_resolve.previous_frame = existing->second.last_used_frame;
    }
    diag.sync_rules = EvaluateReadbackSyncRules(sync_resolve, readback_sync_scope_,
                                                readback_buffers_, resolve_key);
    diag.sync_evaluated = true;
    sync_shape.address = written_address;
    sync_shape.length = written_length;
    sync_shape.width = info.width;
    sync_shape.height = info.height;
    sync_shape.dest_format = info.copy_dest_format;
    sync_shape.source_edram_base = info.source_edram_base;
    // M11-007b sticky: every evaluated resolve matching rule a or b.
    ReadbackSyncStickyKey sticky_key = MakeReadbackSyncStickyKey(sync_shape);
    if (diag.sync_rules.shared_range || diag.sync_rules.sporadic) {
      readback_sync_steady_sticky_.Note(sticky_key);
    }
    steady_enabled = sync_enabled && ReadbackSyncSteadyExemptEnabled();
    bool steady_candidate =
        steady_enabled && IsReadbackSyncSteadyExempt(diag.sync_rules, steady_run);
    ReadbackSyncSteadyCap::Result cap_result;
    steady_filter = FilterReadbackSyncSteady(
        steady_candidate, steady_candidate && readback_sync_steady_sticky_.Excludes(sticky_key),
        [&]() { return HasReadbackSyncChainNeighbour(sync_shape, readback_buffers_); },
        readback_sync_steady_cap_, frame_current_, resolve_key, &cap_result);
    diag.sync_rules.steady_exempt = steady_filter == ReadbackSyncSteadyFilter::kExempt;
    if (cap_result.episode_started && readback_sync_steady_cap_lines_.Allow(LiveryDiagNowMs())) {
      REXGPU_INFO("MCLA_READBACK_SYNC v=1 {}",
                  FormatReadbackSyncSteadyCapLine(
                      frame_current_, g_mcla_frame_draws, written_address, written_length,
                      cap_result.keys, readback_sync_steady_cap_lines_.TakeSuppressed()));
    }
  }
  ReadbackBuffer& rb = readback_buffers_[resolve_key];
  rb.last_used_frame = frame_current_;
  rb.consecutive_frames = steady_run;
  if (diag.sync_evaluated) {
    rb.shape_known = true;
    rb.shape = sync_shape;
  }
  if (diag.sync_evaluated && rb.steady_exempt != diag.sync_rules.steady_exempt) {
    // A kind=steady_key line when the key becomes exempt or stops being
    // exempt (paced).
    rb.steady_exempt = diag.sync_rules.steady_exempt;
    if (readback_sync_steady_lines_.Allow(LiveryDiagNowMs())) {
      const D3D12RenderTargetCache::LastResolveDiagInfo& info =
          render_target_cache_->last_resolve_diag_info();
      ReadbackSyncSteadyKeyEvent event;
      event.exempt = rb.steady_exempt;
      event.reason = rb.steady_exempt ? "run"
                                      : ReadbackSyncSteadyEndReason(steady_enabled, diag.sync_rules,
                                                                    steady_run, steady_filter);
      event.frame = frame_current_;
      event.draw = g_mcla_frame_draws;
      event.address = written_address;
      event.length = written_length;
      event.width = info.width;
      event.height = info.height;
      event.dest_format = info.copy_dest_format;
      event.source_edram_base = info.source_edram_base;
      event.run = rb.steady_exempt ? steady_run : steady_previous_run;
      event.suppressed = readback_sync_steady_lines_.TakeSuppressed();
      REXGPU_INFO("MCLA_READBACK_SYNC v=1 {}", FormatReadbackSyncSteadyKeyEvent(event));
    }
  }

  // M10-002: decide before recording which slot this resolve reads and
  // whether the GPU copy into its own slot can ever be read
  // (readback_slots.h). The previous slot is not touched by the allocation
  // of the own slot below, so its usability is known here.
  static_assert(kReadbackSomeRefreshInterval == kReadbackSlotsSomeInterval);
  ReadbackPlanInput plan_input;
  if (readback_mode == ReadbackResolveMode::kFast) {
    plan_input.mode = ReadbackPlanMode::kFast;
  } else if (readback_mode == ReadbackResolveMode::kSome) {
    plan_input.mode = ReadbackPlanMode::kSome;
  } else {
    plan_input.mode = ReadbackPlanMode::kFull;
  }
  {
    uint32_t previous_index = 1 - rb.current_index;
    plan_input.previous_slot_usable = rb.buffers[previous_index] &&
                                      written_length <= rb.sizes[previous_index] &&
                                      rb.mapped_data[previous_index];
  }
  plan_input.force_unless_miss =
      diag.sync_evaluated &&
      ShouldForceReadbackSync(sync_enabled, use_delayed_sync, false, diag.sync_rules);
  plan_input.elide_unread = REXCVAR_GET(d3d12_readback_elide_unread);
  // M11-007b fast delivery: an exempt resolve in some mode reads the previous
  // slot when its copy is already complete (the fence is polled).
  // M11-007c (readback_slots.h ReadbackSteadyDelivery): when it is not, the
  // resolve waits at most d3d12_readback_sync_steady_fast_wait_ms for that
  // slot's fence (fence only) and copies it, or forces the own slot; the
  // unfenced every-4th copy is made only with the wait at 0. Non-exempt keys
  // never get here and keep the some cadence unchanged.
  ReadbackSteadyDelivery steady_delivery = ReadbackSteadyDelivery::kNone;
  ReadbackSteadyOutcome steady_outcome;
  uint64_t steady_wait_us = 0;
  if (diag.sync_rules.steady_exempt && plan_input.mode == ReadbackPlanMode::kSome &&
      REXCVAR_GET(d3d12_readback_sync_steady_fast)) {
    plan_input.steady_fast = true;
    uint32_t previous_index = 1 - rb.current_index;
    uint64_t previous_submission = rb.submission_written[previous_index];
    uint64_t completed = submission_completed_;
    if (previous_submission > completed && submission_fence_) {
      uint64_t polled = submission_fence_->GetCompletedValue();
      completed = polled > completed ? polled : completed;
    }
    ReadbackSteadyInput steady_input;
    steady_input.steady_fast = true;
    steady_input.own = !plan_input.previous_slot_usable || plan_input.force_unless_miss;
    steady_input.previous = ClassifyReadbackPreviousSlot(rb.slot_elided[previous_index],
                                                         previous_submission, completed);
    steady_input.length_ok = rb.written_size[previous_index] == written_length;
    steady_input.previous_submitted = previous_submission < submission_current_;
    steady_input.wait_ms =
        uint32_t(std::max(REXCVAR_GET(d3d12_readback_sync_steady_fast_wait_ms), int32_t(0)));
    steady_delivery = PlanReadbackSteadyDelivery(steady_input);
    bool wait_completed = false;
    if (steady_delivery == ReadbackSteadyDelivery::kWait) {
      rex::perf::ScopedPerfRegion perf_wait(perf_split_active_,
                                            rex::perf::PerfRegion::kReadbackWait);
      wait_completed =
          AwaitReadbackSubmissionBounded(previous_submission, steady_input.wait_ms, steady_wait_us);
      readback_counters_.readback_wait_ns += steady_wait_us * 1000;
    }
    steady_outcome = ResolveReadbackSteadyDelivery(steady_delivery, wait_completed);
    if (diag.processor) {
      diag.steady_delivery = ReadbackSteadyDeliveryName(steady_delivery);
      diag.steady_wait_timed_out = steady_outcome.wait_timed_out;
      diag.steady_wait_us = steady_wait_us;
    }
    plan_input.previous_slot_complete = steady_outcome.previous_slot_complete;
    if (steady_outcome.force) {
      // The pre-exemption behaviour: the forced path below waits for the own
      // copy (targeted) and reads the own slot; counted as rule c.
      plan_input.force_unless_miss = true;
    }
  }
  // l88 (KI-074): when the every-4th copy may be due, the previous slot as
  // the polled fence finds it (counters in both arms; with
  // d3d12_readback_fenced_delivery an incomplete slot is not copied). The
  // poll never submits or waits.
  const bool fenced_delivery =
      plan_input.mode == ReadbackPlanMode::kSome && REXCVAR_GET(d3d12_readback_fenced_delivery);
  plan_input.fenced_cadence = fenced_delivery;
  if (plan_input.mode == ReadbackPlanMode::kSome &&
      rb.resolves_since_copy + 1 >= kReadbackSlotsSomeInterval) {
    uint32_t previous_index = 1 - rb.current_index;
    uint64_t previous_submission = rb.submission_written[previous_index];
    uint64_t completed = submission_completed_;
    if (previous_submission > completed && submission_fence_) {
      uint64_t polled = submission_fence_->GetCompletedValue();
      completed = polled > completed ? polled : completed;
    }
    plan_input.previous_polled = ClassifyReadbackPreviousSlot(rb.slot_elided[previous_index],
                                                              previous_submission, completed);
  }
  ReadbackSlotState slot_state;
  slot_state.current_index = rb.current_index;
  slot_state.resolves_since_copy = rb.resolves_since_copy;
  slot_state.slot_elided[0] = rb.slot_elided[0];
  slot_state.slot_elided[1] = rb.slot_elided[1];
  // l92 (KI-074): d3d12_readback_age_inject holds due cadence copies of
  // non-exempt keys (0: no hold, the plan is unchanged).
  if (plan_input.mode == ReadbackPlanMode::kSome && !diag.sync_rules.steady_exempt) {
    plan_input.age_inject_frames = uint32_t(std::clamp(
        REXCVAR_GET(d3d12_readback_age_inject), int32_t(0), int32_t(kReadbackAgeInjectMaxFrames)));
    plan_input.age_inject_due_frame = rb.age_inject_due_frame;
    plan_input.frame = frame_current_;
  }
  const ReadbackPlan plan = PlanReadbackResolve(slot_state, plan_input);
  rb.age_inject_due_frame = plan.next_age_inject_due_frame;
  if (plan.age_injected) {
    ++readback_age_injected_;
  }
  readback_counters_.CountPlan(plan, written_length);
  if (plan.cadence) {
    const D3D12RenderTargetCache::LastResolveDiagInfo& info =
        render_target_cache_->last_resolve_diag_info();
    readback_fenced_counters_.CountCadence(
        plan, written_length,
        ClassifyReadbackFamily(info.copy_src_select < xenos::kMaxColorRenderTargets,
                               info.copy_dest_format));
  }
  // Counts a resolve that leaves before the guest copy step.
  struct AbortCounter {
    ReadbackCounters* counters;
    bool reached = false;
    ~AbortCounter() {
      if (!reached) {
        ++counters->aborted;
      }
    }
  } abort_counter{&readback_counters_};

  uint32_t write_index = rb.current_index;
  uint32_t size = AlignReadbackBufferSize(written_length);
  // M11-007c: slot write_index is about to be reallocated or rewritten; a
  // pending copy in it can no longer be delivered by an ensure call.
  readback_pending_.SetFrame(frame_current_);
  // l88, fenced: an elided resolve that keeps its slot buffer leaves the slot
  // untouched, so a pending copy in it (a deferred cadence copy awaiting its
  // fence) stays deliverable.
  if (!fenced_delivery || plan.record_gpu || size > rb.sizes[write_index]) {
    readback_pending_.BeginResolve(resolve_key, write_index);
  }

  if (size > rb.sizes[write_index]) {
    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer = nullptr;
    if (FAILED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      REXGPU_ERROR("Failed to create a {} MB readback buffer", size >> 20);
      diag.reason = "readback_buffer_create";
      return true;
    }
    // l90: the old buffer may still be a copy destination on the GPU.
    ReleaseReadbackSlotBuffer(rb, write_index);
    rb.buffers[write_index] = buffer;
    rb.sizes[write_index] = size;
    // The new buffer holds no recorded copy yet.
    rb.submission_written[write_index] = 0;
    rb.submission_last_gpu[write_index] = 0;
    rb.written_size[write_index] = 0;
    diag.slot_created = true;
    D3D12_RANGE read_range = {0, size};
    if (FAILED(buffer->Map(0, &read_range, &rb.mapped_data[write_index]))) {
      REXGPU_ERROR("Failed to persistently map resolve readback buffer");
      rb.mapped_data[write_index] = nullptr;
    }
  }

  if (!rb.buffers[write_index]) {
    diag.reason = "no_readback_buffer";
    return true;
  }

  if (is_scaled) {
    if (!resolve_downscale_pipeline_ || !resolve_downscale_root_signature_) {
      diag.reason = "no_downscale_pipeline";
      return true;
    }

    reg::RB_COPY_DEST_INFO copy_dest_info = register_file_->Get<reg::RB_COPY_DEST_INFO>();
    const FormatInfo* format_info = FormatInfo::Get(uint32_t(copy_dest_info.copy_dest_format));
    uint32_t bits_per_pixel = format_info->bits_per_pixel;
    if (bits_per_pixel != 8 && bits_per_pixel != 16 && bits_per_pixel != 32 &&
        bits_per_pixel != 64) {
      diag.reason = "unsupported_bpp";
      return true;
    }

    uint32_t pixel_size_log2;
    if (!rex::bit_scan_forward(bits_per_pixel >> 3, &pixel_size_log2)) {
      diag.reason = "unsupported_bpp";
      return true;
    }
    uint32_t tile_size_1x = 32 * 32 * (uint32_t(1) << pixel_size_log2);
    uint32_t tile_count = written_length / tile_size_1x;
    if (!tile_count) {
      diag.reason = "zero_tiles";
      return true;
    }

    uint32_t scaled_length = uint32_t(texture_cache_->GetCurrentScaledResolveRangeLengthScaled());
    uint64_t scaled_address = texture_cache_->GetCurrentScaledResolveRangeStartScaled();
    if (!scaled_length) {
      diag.reason = "zero_scaled_length";
      return true;
    }

    uint32_t downscale_buffer_size = AlignReadbackBufferSize(written_length);
    if (downscale_buffer_size > resolve_downscale_buffer_size_) {
      const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
      ID3D12Device* device = provider.GetDevice();
      D3D12_RESOURCE_DESC buffer_desc;
      ui::d3d12::util::FillBufferResourceDesc(buffer_desc, downscale_buffer_size,
                                              D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
      ID3D12Resource* buffer = nullptr;
      if (FAILED(device->CreateCommittedResource(
              &ui::d3d12::util::kHeapPropertiesDefault, provider.GetHeapFlagCreateNotZeroed(),
              &buffer_desc, D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
              IID_PPV_ARGS(&buffer)))) {
        REXGPU_ERROR("Failed to create a {} MB resolve downscale buffer",
                     downscale_buffer_size >> 20);
        diag.reason = "downscale_buffer_create";
        return true;
      }
      if (resolve_downscale_buffer_) {
        resources_for_deletion_.emplace_back(GetCurrentSubmission(),
                                             resolve_downscale_buffer_.Detach());
      }
      resolve_downscale_buffer_.Attach(buffer);
      resolve_downscale_buffer_size_ = downscale_buffer_size;
    }

    if (!resolve_downscale_buffer_) {
      diag.reason = "no_downscale_buffer";
      return true;
    }

    ID3D12Resource* scaled_resolve_buffer = texture_cache_->GetCurrentScaledResolveBufferResource();
    size_t scaled_resolve_buffer_index = texture_cache_->GetCurrentScaledResolveBufferIndexPublic();
    if (!scaled_resolve_buffer) {
      diag.reason = "no_scaled_buffer";
      return true;
    }
    uint64_t scaled_buffer_base = uint64_t(scaled_resolve_buffer_index) << 30;
    if (scaled_address < scaled_buffer_base) {
      diag.reason = "scaled_buffer_base";
      return true;
    }
    uint64_t source_offset = scaled_address - scaled_buffer_base;

    ui::d3d12::util::DescriptorCpuGpuHandlePair downscale_descriptors[2];
    if (!RequestOneUseSingleViewDescriptors(2, downscale_descriptors)) {
      diag.reason = "descriptors";
      return true;
    }

    // M10-002: the checks and allocations above are kept for an elided
    // resolve (its exits are identical); only the recording is skipped.
    if (plan.record_gpu) {
      // M11 l105 (MCLA_GPU_CAT).
      GpuCatScope gpu_cat_scope(*this, GpuCat::kReadbackCopy);
      uint32_t timer_pair = BeginReadbackGpuTimer();

      const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
      ID3D12Device* device = provider.GetDevice();
      uint32_t aligned_scaled_length =
          rex::align(scaled_length, uint32_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT));
      ui::d3d12::util::CreateBufferRawSRV(device, downscale_descriptors[0].first,
                                          scaled_resolve_buffer, aligned_scaled_length,
                                          source_offset);
      uint32_t aligned_written_length =
          rex::align(written_length, uint32_t(D3D12_RAW_UAV_SRV_BYTE_ALIGNMENT));
      ui::d3d12::util::CreateBufferRawUAV(device, downscale_descriptors[1].first,
                                          resolve_downscale_buffer_.Get(), aligned_written_length,
                                          0);

      PushUAVBarrier(scaled_resolve_buffer);
      texture_cache_->TransitionCurrentScaledResolveRange(
          D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
      SubmitBarriers();

      SetExternalPipeline(resolve_downscale_pipeline_.Get());
      deferred_command_list_.D3DSetComputeRootSignature(resolve_downscale_root_signature_.Get());
      ResolveDownscaleConstants constants;
      constants.scale_x = texture_cache_->draw_resolution_scale_x();
      constants.scale_y = texture_cache_->draw_resolution_scale_y();
      constants.pixel_size_log2 = pixel_size_log2;
      constants.tile_count = tile_count;
      constants.half_pixel_offset = (REXCVAR_GET(readback_resolve_half_pixel_offset) &&
                                     (constants.scale_x > 1 || constants.scale_y > 1))
                                        ? 1u
                                        : 0u;
      deferred_command_list_.D3DSetComputeRoot32BitConstants(
          UINT(ResolveDownscaleRootParameter::kConstants), sizeof(constants) / sizeof(uint32_t),
          &constants, 0);
      deferred_command_list_.D3DSetComputeRootDescriptorTable(
          UINT(ResolveDownscaleRootParameter::kSource), downscale_descriptors[0].second);
      deferred_command_list_.D3DSetComputeRootDescriptorTable(
          UINT(ResolveDownscaleRootParameter::kDestination), downscale_descriptors[1].second);
      deferred_command_list_.D3DDispatch(tile_count, 1, 1);

      PushUAVBarrier(resolve_downscale_buffer_.Get());
      PushTransitionBarrier(resolve_downscale_buffer_.Get(), D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                            D3D12_RESOURCE_STATE_COPY_SOURCE);
      SubmitBarriers();
      deferred_command_list_.D3DCopyBufferRegion(
          rb.buffers[write_index], 0, resolve_downscale_buffer_.Get(), 0, written_length);
      PushTransitionBarrier(resolve_downscale_buffer_.Get(), D3D12_RESOURCE_STATE_COPY_SOURCE,
                            D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      texture_cache_->TransitionCurrentScaledResolveRange(D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
      SubmitBarriers();
      EndReadbackGpuTimer(timer_pair);
    }
  } else if (plan.record_gpu) {
    // M11 l105 (MCLA_GPU_CAT).
    GpuCatScope gpu_cat_scope(*this, GpuCat::kReadbackCopy);
    uint32_t timer_pair = BeginReadbackGpuTimer();
    shared_memory_->UseAsCopySource();
    SubmitBarriers();
    ID3D12Resource* shared_memory_buffer = shared_memory_->GetBuffer();
    deferred_command_list_.D3DCopyBufferRegion(rb.buffers[write_index], 0, shared_memory_buffer,
                                               written_address, written_length);
    EndReadbackGpuTimer(timer_pair);
  }
  rb.slot_elided[write_index] = !plan.record_gpu;
  // Diagnostics only (the plan uses slot_elided): the submission of the last
  // recorded copy into the slot, 0 when the last copy was elided. Kept
  // whether or not a diagnostic is on, so that one switched on later sees
  // the true state of the slots.
  rb.submission_written[write_index] = plan.record_gpu ? submission_current_ : 0;
  rb.written_size[write_index] = plan.record_gpu ? written_length : 0;
  if (plan.record_gpu) {
    rb.submission_last_gpu[write_index] = submission_current_;
  }

  perf_readback_gpu.End();
  // The plan's read slot: the own slot for full, a miss (previous slot
  // missing, too small or unmapped), the elision guard and a forced
  // resolve; else the previous slot.
  uint32_t read_index = plan.read_index;
  bool is_cache_miss = plan.miss || plan.guard_miss;
  if (plan.wait_full || is_cache_miss) {
    rex::perf::ScopedPerfRegion perf_wait(perf_split_active_, rex::perf::PerfRegion::kReadbackWait);
    uint64_t wait_start_ns = ReadbackNowNs();
    bool awaited = AwaitAllQueueOperationsCompletion();
    readback_counters_.readback_wait_ns += ReadbackNowNs() - wait_start_ns;
    if (!awaited) {
      diag.reason = "await_failed";
      return true;
    }
  }

  // d3d12_readback_sync_composite: a matching resolve that is not a cache
  // miss waits for its own copy and reads it, as the full mode does.
  if (diag.sync_evaluated) {
    ReadbackSyncCounters& sync_counters = readback_sync_minute_;
    ++sync_counters.resolves;
    if (is_cache_miss) {
      ++sync_counters.misses;
    } else if (diag.sync_rules.any()) {
      sync_counters.CountMatched(diag.sync_rules);
      if (diag.sync_rules.composite_shape) {
        sync_counters.CountSteadyRun(rb.consecutive_frames);
      }
      sync_counters.CountSteadyFilter(steady_filter);
      if (diag.sync_rules.steady_exempt) {
        // Rule c alone on a steady key: not forced by the rules (plan.forced
        // only after a steady fast wait timeout or an unwaitable slot).
        sync_counters.CountSteadyExempt(rb.steady_exempt_epoch != readback_sync_minute_epoch_);
        rb.steady_exempt_epoch = readback_sync_minute_epoch_;
      }
      if (steady_delivery != ReadbackSteadyDelivery::kNone) {
        bool unfenced_avoided =
            NoteReadbackSteadyShadowCadence(rb.steady_shadow_since_copy, steady_delivery);
        sync_counters.CountSteadyDelivery(steady_outcome.waited, steady_outcome.wait_timed_out,
                                          steady_outcome.force, steady_outcome.skip,
                                          unfenced_avoided, steady_wait_us, rb.steady_skip_run);
      }
      // Planned with the same inputs: ShouldForceReadbackSync and not a miss.
      if (plan.forced) {
        read_index = write_index;
        uint64_t sync_start_us = LiveryDiag2NowUs();
        bool awaited;
        {
          rex::perf::ScopedPerfRegion perf_wait(perf_split_active_,
                                                rex::perf::PerfRegion::kReadbackWait);
          // d3d12_readback_sync_targeted: wait for the copy's own submission
          // only; the full wait otherwise, and as the fallback.
          bool targeted = ReadbackSyncTargetedEnabled();
          ReadbackTargetedResult targeted_result = ReadbackTargetedResult::kFallbackToFull;
          if (ShouldUseReadbackTargetedWait(targeted, submission_open_)) {
            ReadbackTargetedWait targeted_wait;
            targeted_result = AwaitReadbackCopySubmission(targeted_wait);
            if (targeted_result != ReadbackTargetedResult::kFallbackToFull) {
              sync_counters.CountTargeted(targeted_wait);
            }
          }
          if (targeted_result == ReadbackTargetedResult::kFallbackToFull) {
            if (targeted) {
              ++sync_counters.fallbacks_to_full;
            }
            awaited = AwaitAllQueueOperationsCompletion();
          } else {
            awaited = targeted_result == ReadbackTargetedResult::kCompleted;
          }
        }
        uint64_t sync_elapsed_us = LiveryDiag2NowUs() - sync_start_us;
        sync_counters.CountForced(diag.sync_rules, sync_elapsed_us);
        ++readback_counters_.forced;
        readback_counters_.readback_wait_ns += sync_elapsed_us * 1000;
        diag.sync_forced = true;
        diag.sync_wait_us = sync_elapsed_us;
        if (!awaited) {
          ++sync_counters.forced_wait_failed;
          diag.reason = "await_failed";
          return true;
        }
      }
    }
  }

  // some: a miss, a forced resolve or every 4th resolve of the key (every
  // resolve with a complete previous slot for a steady-fast exempt key).
  bool should_copy = plan.copies_now;
  if (plan.steady_fast_skipped) {
    ++readback_sync_minute_.steady_fast_skipped;
  }
  if (plan.cadence_deferred) {
    // l88: the previous slot's copy is delivered once its submission has
    // completed (tracked here in case its resolve was exempt then).
    readback_pending_.TrackCompletion(resolve_key, LiveryDiag2NowUs());
  }
  // l88, fenced: a complete cadence copy that DeliverCompleted (or an ensure
  // call) already put into guest memory is not copied again.
  bool cadence_already = false;
  if (readback_mode == ReadbackResolveMode::kSome) {
    rb.resolves_since_copy = plan.next_resolves_since_copy;
  }
  abort_counter.reached = true;
  perf_outcome.should_copy = should_copy;
  if (diag.processor) {
    diag.should_copy = should_copy;
    diag.cache_miss = is_cache_miss;
    diag.resolves_since_copy = rb.resolves_since_copy;
    diag.read_previous_slot = read_index != write_index;
    if (diag.read_previous_slot) {
      uint64_t previous_submission = rb.submission_written[read_index];
      ReadbackPreviousSlot previous = ClassifyReadbackPreviousSlot(
          rb.slot_elided[read_index], previous_submission, submission_completed_);
      diag.previous_slot_written = previous != ReadbackPreviousSlot::kUnwritten;
      diag.previous_slot_complete = previous == ReadbackPreviousSlot::kComplete;
      diag.previous_slot_length_ok = rb.written_size[read_index] == written_length;
      diag.previous_slot_age =
          diag.previous_slot_written ? submission_current_ - previous_submission : UINT64_MAX;
    } else {
      diag.previous_slot_written = true;
      diag.previous_slot_complete = true;
      diag.previous_slot_length_ok = true;
    }
    diag.reason = should_copy ? "no_mapped_buffer" : "some_interval";
  }
  if (should_copy && rb.buffers[read_index] && written_length <= rb.sizes[read_index] &&
      rb.mapped_data[read_index]) {
    uint8_t* destination = memory_->TranslatePhysical(written_address);
    if (destination) {
      {
        rex::perf::ScopedPerfRegion perf_memcpy(perf_split_active_,
                                                rex::perf::PerfRegion::kReadbackMemcpy);
        uint64_t memcpy_start_ns = ReadbackNowNs();
        auto guest_copy = [&]() {
          std::memcpy(destination, static_cast<uint8_t*>(rb.mapped_data[read_index]),
                      written_length);
        };
        if (fenced_delivery && plan.cadence) {
          cadence_already =
              !readback_pending_.DeliverSlotIfPending(resolve_key, read_index, guest_copy);
        } else {
          // M11-007c: under the pending table lock (serialised with ensure
          // calls); marks a pending copy in read_index delivered.
          readback_pending_.DeliverByCommandProcessor(resolve_key, read_index, guest_copy);
        }
        readback_counters_.memcpy_ns += ReadbackNowNs() - memcpy_start_ns;
      }
      if (cadence_already) {
        ++readback_fenced_counters_.cad_already;
      } else {
        readback_counters_.bytes_cpu_copied += written_length;
        if (perf_split_active_) {
          perf_split_active_->counters.readback_bytes += written_length;
        }
        perf_outcome.copied = true;
        diag.copied = true;
        if (plan.steady_fast_copy) {
          ++readback_sync_minute_.steady_fast_copies;
          readback_sync_minute_.steady_fast_bytes += written_length;
        }
        if (plan.cadence && plan.cadence_previous == ReadbackPreviousSlot::kUnfenced) {
          ++readback_fenced_counters_.cad_unfenced_served;
        }
        // l92: the key's bytes just reached guest memory.
        ReadWatchDeliver(resolve_key, written_address, written_length);
        // l116: the black-frame probe may sample them at the next swap.
        swap_writes_.OnDeliver(written_address, written_length);
      }
    } else {
      diag.reason = "no_destination";
    }
  }

  if (perf_outcome.copied) {
    ++readback_counters_.copies_now;
  } else if (!should_copy || cadence_already) {
    ++readback_counters_.copies_deferred;
  } else {
    ++readback_counters_.copies_skipped;
  }

  {
    // M11-007c: the copy recorded into write_index becomes the key's
    // pending copy, unless this resolve already copied it to guest RAM.
    const D3D12RenderTargetCache::LastResolveDiagInfo& info =
        render_target_cache_->last_resolve_diag_info();
    ReadbackPendingTable::KeyInfo key_info;
    key_info.base = written_address;
    key_info.length = written_length;
    key_info.slot_size = rb.sizes[write_index];
    key_info.width = info.width;
    key_info.height = info.height;
    key_info.format = info.copy_dest_format;
    key_info.exempt = diag.sync_rules.steady_exempt;
    readback_pending_.EndResolve(resolve_key, key_info,
                                 plan.record_gpu && rb.mapped_data[write_index] != nullptr,
                                 write_index, submission_current_, rb.mapped_data[write_index],
                                 perf_outcome.copied && read_index == write_index);
    // l88 (KI-074): a recorded copy of a non-exempt key that stays pending
    // enters the completion FIFO (fence_before_data; fenced delivery).
    if (plan.record_gpu && !key_info.exempt) {
      readback_pending_.TrackCompletion(resolve_key, LiveryDiag2NowUs());
    }
  }
  rb.current_index = 1 - rb.current_index;
  return true;
}

void D3D12CommandProcessor::CheckSubmissionFence(uint64_t await_submission) {
  if (await_submission >= submission_current_) {
    if (submission_open_) {
      EndSubmissionFor(SubmissionEndReason::kForcedWait);
    }
    // Ending an open submission should result in queue operations done directly
    // (like UpdateTileMappings) to be tracked within the scope of that
    // submission, but just in case of a failure, or queue operations being done
    // outside of a submission, await explicitly.
    if (queue_operations_done_since_submission_signal_) {
      UINT64 fence_value = ++queue_operations_since_submission_fence_last_;
      ID3D12CommandQueue* direct_queue = GetD3D12Provider().GetDirectQueue();
      if (SUCCEEDED(direct_queue->Signal(queue_operations_since_submission_fence_, fence_value) &&
                    SUCCEEDED(queue_operations_since_submission_fence_->SetEventOnCompletion(
                        fence_value, fence_completion_event_)))) {
        PROFILE_CMD_BUFFER_STALL();
        {
          rex::perf::ScopedPerfRegion perf_fence(perf_split_active_,
                                                 rex::perf::PerfRegion::kFenceWait);
          uint64_t diag2_start_us = livery_diag2_was_enabled_ ? LiveryDiag2NowUs() : 0;
          WaitForSingleObject(fence_completion_event_, INFINITE);
          if (diag2_start_us) {
            livery_diag2_fence_waits_.Add(frame_current_, LiveryDiag2NowUs() - diag2_start_us);
          }
        }
        queue_operations_done_since_submission_signal_ = false;
      } else {
        REXGPU_ERROR(
            "Failed to await an out-of-submission queue operation completion "
            "Direct3D 12 fence");
      }
    }
    // A submission won't be ended if it hasn't been started, or if ending
    // has failed - clamp the index.
    await_submission = submission_current_ - 1;
  }

  uint64_t submission_completed_before = submission_completed_;
  submission_completed_ = submission_fence_->GetCompletedValue();
  if (submission_completed_ < await_submission) {
    if (SUCCEEDED(
            submission_fence_->SetEventOnCompletion(await_submission, fence_completion_event_))) {
      PROFILE_CMD_BUFFER_STALL();
      {
        rex::perf::ScopedPerfRegion perf_fence(perf_split_active_,
                                               rex::perf::PerfRegion::kFenceWait);
        uint64_t diag2_start_us = livery_diag2_was_enabled_ ? LiveryDiag2NowUs() : 0;
        WaitForSingleObject(fence_completion_event_, INFINITE);
        if (diag2_start_us) {
          livery_diag2_fence_waits_.Add(frame_current_, LiveryDiag2NowUs() - diag2_start_us);
        }
      }
      submission_completed_ = submission_fence_->GetCompletedValue();
    }
  }
  if (submission_completed_ < await_submission) {
    REXGPU_ERROR("Failed to await a submission completion Direct3D 12 fence");
  }
  // l88 (KI-074): completed read-back copies reach guest memory at every
  // fence observation (no wait added).
  if (REXCVAR_GET(d3d12_readback_fenced_delivery)) {
    DeliverCompletedReadbacks(submission_completed_);
  }
  // M11-007e: after any (synchronous) fence observation, store the deferred
  // fence writes that are due.
  if (deferred_memory_writes_pending_) {
    FlushDeferredFenceWrites(submission_completed_, false);
  }
  if (submission_completed_ <= submission_completed_before) {
    // Not updated - no need to reclaim or download things.
    return;
  }

  if (submission_timestamp_mapping_) {
    CollectSubmissionTimestamps();
  }
  if (readback_timestamp_mapping_) {
    CollectReadbackGpuTimers();
  }
  if (gpu_cat_mapping_) {
    GpuCatCollect();
  }

  // Reclaim command allocators.
  while (command_allocator_submitted_first_) {
    if (command_allocator_submitted_first_->last_usage_submission > submission_completed_) {
      break;
    }
    if (command_allocator_writable_last_) {
      command_allocator_writable_last_->next = command_allocator_submitted_first_;
    } else {
      command_allocator_writable_first_ = command_allocator_submitted_first_;
    }
    command_allocator_writable_last_ = command_allocator_submitted_first_;
    command_allocator_submitted_first_ = command_allocator_submitted_first_->next;
    command_allocator_writable_last_->next = nullptr;
  }
  if (!command_allocator_submitted_first_) {
    command_allocator_submitted_last_ = nullptr;
  }

  // Release single-use bindless descriptors.
  while (!view_bindless_one_use_descriptors_.empty()) {
    if (view_bindless_one_use_descriptors_.front().second > submission_completed_) {
      break;
    }
    ReleaseViewBindlessDescriptorImmediately(view_bindless_one_use_descriptors_.front().first);
    view_bindless_one_use_descriptors_.pop_front();
  }

  // Delete transient resources marked for deletion.
  while (!resources_for_deletion_.empty()) {
    if (resources_for_deletion_.front().first > submission_completed_) {
      break;
    }
    resources_for_deletion_.front().second->Release();
    resources_for_deletion_.pop_front();
  }

  shared_memory_->CompletedSubmissionUpdated();

  render_target_cache_->CompletedSubmissionUpdated();

  primitive_processor_->CompletedSubmissionUpdated();

  texture_cache_->CompletedSubmissionUpdated(submission_completed_);
}

void D3D12CommandProcessor::LogDeviceRemovalDiagnostics(ID3D12Device* device, HRESULT reason) {
  const char* reason_str = "Unknown";
  switch (reason) {
    case DXGI_ERROR_DEVICE_HUNG:
      reason_str = "DEVICE_HUNG (TDR - GPU command took too long)";
      break;
    case DXGI_ERROR_DEVICE_REMOVED:
      reason_str = "DEVICE_REMOVED (driver internal error or hot-unplug)";
      break;
    case DXGI_ERROR_DEVICE_RESET:
      reason_str = "DEVICE_RESET (bad GPU command)";
      break;
    case DXGI_ERROR_DRIVER_INTERNAL_ERROR:
      reason_str = "DRIVER_INTERNAL_ERROR";
      break;
    case DXGI_ERROR_INVALID_CALL:
      reason_str = "INVALID_CALL";
      break;
  }
  REXGPU_ERROR("D3D12 device removed: HRESULT 0x{:08X} - {}", static_cast<unsigned>(reason),
               reason_str);

  Microsoft::WRL::ComPtr<ID3D12DeviceRemovedExtendedData> dred;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&dred)))) {
    return;
  }

  D3D12_DRED_AUTO_BREADCRUMBS_OUTPUT breadcrumbs = {};
  if (SUCCEEDED(dred->GetAutoBreadcrumbsOutput(&breadcrumbs))) {
    for (const D3D12_AUTO_BREADCRUMB_NODE* node = breadcrumbs.pHeadAutoBreadcrumbNode; node;
         node = node->pNext) {
      if (!node->pLastBreadcrumbValue || !node->pCommandHistory ||
          *node->pLastBreadcrumbValue == 0) {
        continue;
      }
      REXGPU_ERROR("DRED breadcrumb: completed {} of {} ops", *node->pLastBreadcrumbValue,
                   node->BreadcrumbCount);
      uint32_t last = std::min(*node->pLastBreadcrumbValue, node->BreadcrumbCount);
      uint32_t start = last > 3 ? last - 3 : 0;
      uint32_t end = std::min(last + 1, node->BreadcrumbCount);
      for (uint32_t i = start; i < end; i++) {
        REXGPU_ERROR("  [{}] op type {}{}", i, static_cast<int>(node->pCommandHistory[i]),
                     i == last ? " <-- FAULT" : "");
      }
    }
  }

  D3D12_DRED_PAGE_FAULT_OUTPUT page_fault = {};
  if (SUCCEEDED(dred->GetPageFaultAllocationOutput(&page_fault)) && page_fault.PageFaultVA != 0) {
    REXGPU_ERROR("DRED page fault at VA 0x{:016X}", page_fault.PageFaultVA);
  }
}

bool D3D12CommandProcessor::BeginSubmission(bool is_guest_command) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  if (device_removed_) {
    return false;
  }

  bool is_opening_frame = is_guest_command && !frame_open_;
  if (submission_open_ && !is_opening_frame) {
    return true;
  }

  // Check if the device is still available.
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  HRESULT device_removed_reason = device->GetDeviceRemovedReason();
  if (FAILED(device_removed_reason)) {
    device_removed_ = true;
    LogDeviceRemovalDiagnostics(device, device_removed_reason);
    if (graphics_system_) {
      graphics_system_->OnHostGpuLossFromAnyThread(device_removed_reason !=
                                                   DXGI_ERROR_DEVICE_REMOVED);
    }
    return false;
  }

  // l90 (KI-074, d3d12_frame_lead_limit): also await the closing submission of
  // frame F-1-N (fence only, bounded; on a timeout the frame opens as without
  // the limit). The CheckSubmissionFence below then observes the fence, flushes
  // the due deferred fence writes and reclaims, as after its own wait.
  if (is_opening_frame) {
    const uint64_t lead_await_frame = FrameLeadLimitAwaitFrame(
        frame_current_, REXCVAR_GET(d3d12_frame_lead_limit), uint64_t(kQueueFrames));
    if (lead_await_frame && frame_current_ - lead_await_frame < kQueueFrames) {
      const uint64_t lead_await_submission =
          closed_frame_submissions_[lead_await_frame % kQueueFrames];
      if (lead_await_submission > submission_completed_ && submission_fence_ &&
          submission_fence_->GetCompletedValue() < lead_await_submission) {
        uint64_t lead_wait_us = 0;
        bool reached;
        {
          rex::perf::ScopedPerfRegion perf_fence(perf_split_active_,
                                                 rex::perf::PerfRegion::kFenceWait);
          reached = AwaitReadbackSubmissionBounded(lead_await_submission,
                                                   kFrameLeadLimitWaitTimeoutMs, lead_wait_us);
        }
        frame_lead_limit_stats_.NoteWait(lead_wait_us, reached);
        hitch_strict_wait_us_ += lead_wait_us;
      }
    }
  }

  // l91 (KI-074, d3d12_frame_lead_strict): strict = frame F also awaits the
  // closing submission of frame F-1 (fence only, bounded; on a timeout the
  // frame opens as without it). Submissions complete in order, so after that
  // wait no earlier frame is on the GPU while F is recorded and at F's end the
  // frame-end gauge reads at most 1 (F itself); every guest fence of F-1 waits
  // for a submission no later than F-1's closing one and is stored by the
  // CheckSubmissionFence below with frame_current_ = F, at most 1 frame late.
  // Adaptive = the same wait only while armed by an imminent lead of 2
  // (FrameLeadAdaptiveTrigger: the last frame-end gauge, the deferred fence
  // queue head). Never reached with the device removed (returned above).
  if (is_opening_frame) {
    FrameLeadStrictMode strict_mode =
        FrameLeadStrictModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict));
    // l97 (d3d12_frame_lead_strict_low_latency): while the low-latency sleep
    // is active the replacement mode applies to this frame; otherwise (also on
    // the very frame the sleep stops being active) the configured mode. The
    // low-latency state is read lock-free from its atomics.
    {
      const FrameLeadLowLatencyMode ll_mode =
          FrameLeadLowLatencyModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict_low_latency));
      auto ll_reason = rex::ui::low_latency::LeadActiveReason::kUndecided;
      if (ll_mode != FrameLeadLowLatencyMode::kOff) {
        ll_reason = rex::ui::low_latency::EvaluateLeadActive(
            rex::ui::low_latency::QueryLeadState(),
            REXCVAR_GET(d3d12_frame_lead_strict_low_latency_antilag2));
      }
      const FrameLeadStrictMode configured = strict_mode;
      const FrameLeadLowLatencyDecision ll = frame_lead_ll_.OnFrameOpen(
          configured, ll_mode, ll_reason == rex::ui::low_latency::LeadActiveReason::kActive,
          FrameLeadGuardActionFromCvar(
              REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_action)));
      strict_mode = ll.effective;
      if (ll.log_state) {
        REXGPU_INFO("{}", FormatFrameLeadLowLatencyStateLine(
                              ll_reason == rex::ui::low_latency::LeadActiveReason::kActive,
                              rex::ui::low_latency::LeadActiveReasonName(ll_reason), frame_current_,
                              ll_mode, configured, ll.effective, frame_lead_ll_.latched));
      } else if (ll.log_capped) {
        REXGPU_INFO("MCLA_LEAD_LL v=1 kind=state_lines_capped max={} frame={}",
                    kFrameLeadLowLatencyStateLinesMax, frame_current_);
      }
    }
    if (strict_mode != FrameLeadStrictMode::kAdaptive) {
      frame_lead_adaptive_ = {};
    }
    const uint64_t strict_await_frame = FrameLeadStrictAwaitFrame(frame_current_, strict_mode);
    if (strict_await_frame && submission_fence_) {
      const uint64_t strict_await_submission =
          closed_frame_submissions_[strict_await_frame % kQueueFrames];
      // Polled only when the last observed value does not already show it.
      const bool strict_target_incomplete =
          strict_await_submission > submission_completed_ &&
          submission_fence_->GetCompletedValue() < strict_await_submission;
      bool strict_wait = strict_target_incomplete;
      if (strict_mode == FrameLeadStrictMode::kAdaptive) {
        const bool fence_head_pending = !fence_defer_queue_.empty();
        const bool trigger =
            FrameLeadAdaptiveTrigger(frame_current_, last_frame_end_gauge_, fence_head_pending,
                                     fence_head_pending ? fence_defer_queue_.head().frame : 0);
        frame_lead_strict_stats_.triggers += trigger ? 1 : 0;
        strict_wait = frame_lead_adaptive_.Decide(trigger, strict_target_incomplete);
        frame_lead_strict_stats_.skips += (strict_target_incomplete && !strict_wait) ? 1 : 0;
      }
      if (strict_wait) {
        uint64_t strict_wait_us = 0;
        bool reached;
        {
          rex::perf::ScopedPerfRegion perf_fence(perf_split_active_,
                                                 rex::perf::PerfRegion::kFenceWait);
          reached = AwaitReadbackSubmissionBounded(strict_await_submission,
                                                   kFrameLeadLimitWaitTimeoutMs, strict_wait_us);
        }
        frame_lead_strict_stats_.NoteWait(strict_wait_us, reached);
        hitch_strict_wait_us_ += strict_wait_us;
      }
    }
  }

  // Check the fence - needed for all kinds of submissions (to reclaim transient
  // resources early) and specifically for frames (not to queue too many), and
  // await the availability of the current frame.
  CheckSubmissionFence(is_opening_frame ? closed_frame_submissions_[frame_current_ % kQueueFrames]
                                        : 0);
  if (is_opening_frame) {
    // l90: earlier frames still on the GPU while this frame is recorded (as
    // CheckSubmissionFence just observed the fence; no extra poll).
    frame_lead_limit_stats_.NoteOpen(frame_end_submissions_.InFlight(submission_completed_));
  }
  // TODO(Triang3l): If failed to await (completed submission < awaited frame
  // submission), do something like dropping the draw command that wanted to
  // open the frame.
  if (is_opening_frame) {
    // l95: low-latency render submit start (a no-op while off).
    rex::ui::low_latency::OnRenderSubmitStart();
    // M11 l105 (MCLA_GPU_CAT): sampling of this frame.
    GpuCatFrameOpen();
    const uint32_t performance_slot = uint32_t(frame_current_ % kQueueFrames);
    ConsumePerformanceTimestamp(performance_slot);
    if (performance_timestamp_query_heap_ && rex::perf::IsFrameAuditEnabled()) {
      rex::perf::BeginGuestFrame(frame_current_);
      performance_cpu_frame_start_ = std::chrono::steady_clock::now();
      performance_timestamp_begin_pending_ = true;
      performance_timestamp_frame_active_ = true;
    }

    // Update the completed frame index, also obtaining the actual completed
    // frame number (since the CPU may be actually less than 3 frames behind)
    // before reclaiming resources tracked with the frame number.
    frame_completed_ = std::max(frame_current_, uint64_t(kQueueFrames)) - kQueueFrames;
    for (uint64_t frame = frame_completed_ + 1; frame < frame_current_; ++frame) {
      if (closed_frame_submissions_[frame % kQueueFrames] > submission_completed_) {
        break;
      }
      frame_completed_ = frame;
    }
  }

  if (!submission_open_) {
    submission_open_ = true;
    submission_begin_us_ = LiveryDiag2NowUs();
    readback_sync_submission_draws_ = 0;
    // M11 l105 (MCLA_GPU_CAT).
    gpu_cat_recorder_.BeginSubmission();
    if (read_watch_was_enabled_) {
      // l92: the read watch ages count from this clock.
      memory_->ReadWatchSetClock(frame_current_, submission_current_);
    }

    // Start a new deferred command list - will submit it to the real one in the
    // end of the submission (when async pipeline creation requests are
    // fulfilled).
    deferred_command_list_.Reset();

    // With streaming replay, the real command list is reset now and the
    // commands are replayed into it by a worker while being recorded. Draws
    // whose pipelines are still being created are skipped at record time, so
    // the replay never waits for pipeline creation.
    streaming_submission_ = false;
    if (REXCVAR_GET(d3d12_streaming_replay) && EnsureWritableCommandAllocator()) {
      ID3D12CommandAllocator* command_allocator =
          command_allocator_writable_first_->command_allocator;
      command_allocator->Reset();
      command_list_->Reset(command_allocator, nullptr);
      if (performance_timestamp_begin_pending_ && performance_timestamp_query_heap_) {
        command_list_->EndQuery(performance_timestamp_query_heap_.Get(),
                                D3D12_QUERY_TYPE_TIMESTAMP,
                                uint32_t(frame_current_ % kQueueFrames) * 2);
        performance_timestamp_begin_pending_ = false;
      }
      WriteSubmissionStartTimestamp();
      deferred_command_list_.BeginStreaming(command_list_, command_list_1_);
      streaming_submission_ = true;
    }

    // Reset cached state of the command list.
    ff_viewport_update_needed_ = true;
    ff_scissor_update_needed_ = true;
    ff_blend_factor_update_needed_ = true;
    ff_stencil_ref_update_needed_ = true;
    viewport_cache_valid_ = false;
    current_guest_pipeline_ = nullptr;
    current_external_pipeline_ = nullptr;
    current_graphics_root_signature_ = nullptr;
    current_graphics_root_up_to_date_ = 0;
    if (bindless_resources_used_) {
      deferred_command_list_.SetDescriptorHeaps(view_bindless_heap_,
                                                sampler_bindless_heap_current_);
    } else {
      view_bindful_heap_current_ = nullptr;
      sampler_bindful_heap_current_ = nullptr;
    }
    primitive_topology_ = D3D_PRIMITIVE_TOPOLOGY_UNDEFINED;
    // M11 l117 L2: a new command list has no index buffer set.
    ib_view_cache_.Reset();

    render_target_cache_->BeginSubmission();

    primitive_processor_->BeginSubmission();

    texture_cache_->BeginSubmission(submission_current_);
  }

  if (is_opening_frame) {
    frame_open_ = true;
    // l92 (KI-074): read watch switch, clock and hit lines.
    ReadWatchService(false);

    // Reset bindings that depend on the data stored in the pools.
    std::memset(current_float_constant_map_vertex_, 0, sizeof(current_float_constant_map_vertex_));
    std::memset(current_float_constant_map_pixel_, 0, sizeof(current_float_constant_map_pixel_));
    cbuffer_binding_system_.up_to_date = false;
    cbuffer_binding_float_vertex_.up_to_date = false;
    cbuffer_binding_float_pixel_.up_to_date = false;
    cbuffer_binding_bool_loop_.up_to_date = false;
    cbuffer_binding_fetch_.up_to_date = false;
    // M11 l100 cp_reg_write_skip_verify shadow: the same reset.
    cb_skip_verifier_->MarkAllStale();
    // M11 l117 L1: uploads of the previous frame are never reused (their
    // pool pages are reclaimed when that frame completes).
    InvalidateL117ConstantMemo();
    current_shared_memory_binding_is_uav_.reset();
    if (bindless_resources_used_) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    } else {
      draw_view_bindful_heap_index_ = ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      draw_sampler_bindful_heap_index_ = ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
      bindful_textures_written_vertex_ = false;
      bindful_textures_written_pixel_ = false;
      bindful_samplers_written_vertex_ = false;
      bindful_samplers_written_pixel_ = false;
    }

    // Reclaim pool pages - no need to do this every small submission since some
    // may be reused.
    constant_buffer_pool_->Reclaim(frame_completed_);
    if (!bindless_resources_used_) {
      view_bindful_heap_pool_->Reclaim(frame_completed_);
      sampler_bindful_heap_pool_->Reclaim(frame_completed_);
    }
    EvictOldReadbackBuffers(readback_buffers_);
    EvictOldReadbackBuffers(memexport_readback_buffers_);

    pix_capturing_ = pix_capture_requested_.exchange(false, std::memory_order_relaxed);
    if (pix_capturing_) {
      IDXGraphicsAnalysis* graphics_analysis = GetD3D12Provider().GetGraphicsAnalysis();
      if (graphics_analysis != nullptr) {
        graphics_analysis->BeginCapture();
      }
    }

    primitive_processor_->BeginFrame();

    LatchFetchIdentityOptions();
    texture_cache_->BeginFrame();
  }

  return true;
}

bool D3D12CommandProcessor::EnsureWritableCommandAllocator() {
  if (command_allocator_writable_first_) {
    return true;
  }
  ID3D12CommandAllocator* command_allocator;
  if (FAILED(GetD3D12Provider().GetDevice()->CreateCommandAllocator(
          D3D12_COMMAND_LIST_TYPE_DIRECT, IID_PPV_ARGS(&command_allocator)))) {
    REXGPU_ERROR("Failed to create a command allocator");
    return false;
  }
  command_allocator_writable_first_ = new CommandAllocator;
  command_allocator_writable_first_->command_allocator = command_allocator;
  command_allocator_writable_first_->last_usage_submission = 0;
  command_allocator_writable_first_->next = nullptr;
  command_allocator_writable_last_ = command_allocator_writable_first_;
  return true;
}

bool D3D12CommandProcessor::EndSubmissionFor(SubmissionEndReason reason) {
  const SubmissionEndReason previous = submission_end_reason_;
  submission_end_reason_ = reason;
  const bool result = EndSubmission(false);
  submission_end_reason_ = previous;
  return result;
}

bool D3D12CommandProcessor::EndSubmission(bool is_swap) {
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  rex::perf::ScopedPerfRegion perf_submit(perf_split_active_, rex::perf::PerfRegion::kSubmit);

  // Make sure there is a command allocator to write commands to.
  // Try to submit later if this fails. Completely dropping the submission is
  // not permitted because resources would be left in an undefined state.
  if (submission_open_ && !EnsureWritableCommandAllocator()) {
    return false;
  }

  bool is_closing_frame = is_swap && frame_open_;

  if (is_closing_frame) {
    texture_cache_->EndFrame();

    primitive_processor_->EndFrame();
  }

  if (submission_open_) {
    assert_false(scratch_buffer_used_);

    if (active_occlusion_query_.valid && occlusion_query_heap_) {
      deferred_command_list_.D3DEndQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                         active_occlusion_query_.host_index);
      active_occlusion_query_ = {};
    }

    pipeline_cache_->EndSubmission();

    // Submit barriers now because resources with the queued barriers may be
    // destroyed between frames.
    SubmitBarriers();

    ID3D12CommandQueue* direct_queue = provider.GetDirectQueue();

    // Submit the deferred command list.
    // Only one deferred command list must be executed in the same
    // ExecuteCommandLists - the boundaries of ExecuteCommandLists are a full
    // UAV and aliasing barrier, and subsystems of the emulator assume it
    // happens between Xenia submissions.
    const uint32_t performance_slot = uint32_t(frame_current_ % kQueueFrames);
    if (streaming_submission_) {
      // The command list was reset with this allocator in BeginSubmission, and
      // the allocator stays at the head of the writable list until here.
      {
        rex::perf::ScopedPerfRegion perf_finish(perf_split_active_,
                                                rex::perf::PerfRegion::kStreamFinishWait);
        deferred_command_list_.FinishStreaming();
      }
      streaming_submission_ = false;
    } else {
      ID3D12CommandAllocator* command_allocator =
          command_allocator_writable_first_->command_allocator;
      command_allocator->Reset();
      command_list_->Reset(command_allocator, nullptr);
      if (performance_timestamp_begin_pending_ && performance_timestamp_query_heap_) {
        command_list_->EndQuery(performance_timestamp_query_heap_.Get(),
                                D3D12_QUERY_TYPE_TIMESTAMP, performance_slot * 2);
        performance_timestamp_begin_pending_ = false;
      }
      WriteSubmissionStartTimestamp();
      deferred_command_list_.Execute(command_list_, command_list_1_);
    }
    // M11 l105 (MCLA_GPU_CAT): the closing timestamp and the resolve.
    GpuCatEndSubmission(is_closing_frame);
    ResolveReadbackGpuTimers();
    WriteSubmissionEndTimestamp();
    if (is_closing_frame && performance_timestamp_query_heap_ &&
        performance_timestamp_frame_active_) {
      command_list_->EndQuery(performance_timestamp_query_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                              performance_slot * 2 + 1);
      command_list_->ResolveQueryData(performance_timestamp_query_heap_.Get(),
                                      D3D12_QUERY_TYPE_TIMESTAMP, performance_slot * 2, 2,
                                      performance_timestamp_readback_.Get(),
                                      uint64_t(performance_slot) * 2 * sizeof(uint64_t));
      performance_timestamp_frames_[performance_slot] = frame_current_;
      performance_timestamp_submissions_[performance_slot] = submission_current_;
    }
    command_list_->Close();
    ID3D12CommandList* execute_command_lists[] = {command_list_};
    {
      rex::perf::ScopedPerfRegion perf_execute(perf_split_active_, rex::perf::PerfRegion::kExecute);
      direct_queue->ExecuteCommandLists(1, execute_command_lists);
    }
    command_allocator_writable_first_->last_usage_submission = submission_current_;
    if (command_allocator_submitted_last_) {
      command_allocator_submitted_last_->next = command_allocator_writable_first_;
    } else {
      command_allocator_submitted_first_ = command_allocator_writable_first_;
    }
    command_allocator_submitted_last_ = command_allocator_writable_first_;
    command_allocator_writable_first_ = command_allocator_writable_first_->next;
    command_allocator_submitted_last_->next = nullptr;
    if (!command_allocator_writable_first_) {
      command_allocator_writable_last_ = nullptr;
    }

    direct_queue->Signal(submission_fence_, submission_current_++);
    // M11 l113 (KI-085): published for the freeze watchdog.
    freeze_submission_signaled_.store(submission_current_ - 1, std::memory_order_relaxed);
    submission_stats_.NoteEnd(is_swap ? SubmissionEndReason::kFrameEnd : submission_end_reason_);
    // M11-007c: submissions below this one were executed.
    readback_pending_.SetNextSubmission(submission_current_);

    submission_open_ = false;

    // Queue operations done directly (like UpdateTileMappings) will be awaited
    // alongside the last submission if needed.
    queue_operations_done_since_submission_signal_ = false;
  }

  if (is_closing_frame) {
    // M11 l105 (MCLA_GPU_SURF): the frame's tiling audit.
    gpu_surf_audit_.EndFrame();
    gpu_surf_last_valid_ = false;
    if (async_pipeline_wait_always_.enabled()) {
      ObserveAlwaysPipelineWait();
    }
    ++readback_counters_.frames;
    // l116 (play_state.h): the play state of this frame end.
    play_result_ = PlayFrameEnd();
    // l78 CP lead gauge: submissions and frames the GPU has not completed
    // when this frame ends (this frame's closing submission included).
    if (submission_fence_) {
      const uint64_t completed = submission_fence_->GetCompletedValue();
      frame_end_submissions_.Push(submission_current_ - 1);
      const uint64_t frames_in_flight = frame_end_submissions_.InFlight(completed);
      submission_stats_.lead.Sample(SubmissionsInFlight(submission_current_, completed),
                                    frames_in_flight);
      // l88: frame ends with the CP two or more frames ahead.
      readback_fenced_counters_.lead2_frames += frames_in_flight >= 2 ? 1 : 0;
      // l91: the adaptive d3d12_frame_lead_strict trigger of the next open.
      last_frame_end_gauge_ = frames_in_flight;
      // l97: the lead-2 guard of d3d12_frame_lead_strict_low_latency (frames
      // opened with the bound replaced only).
      const int32_t guard_frames = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_frames);
      const int32_t guard_lead2 = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_lead2);
      // l99: the guard action decides what a trip does.
      const int32_t rearm_frames =
          REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_rearm_frames);
      // l116 (KI-087): skipped frames (unfocused, paused, outliers) do not
      // count; guard action 4 cools down instead of latching.
      const bool guard_skip = REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_skip);
      FrameLeadGuardFrame guard_frame;
      guard_frame.skip = guard_skip ? play_result_.skip : rex::perf::PlaySkip::kNone;
      guard_frame.interval_us = play_frame_interval_us_;
      const FrameLeadGuardCooldown guard_cooldown = GuardCooldownFromCvars();
      if (guard_skip &&
          FrameLeadLowLatencyModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict_low_latency)) !=
              FrameLeadLowLatencyMode::kOff) {
        PlayGuardSkipSpan(play_result_.skip, frames_in_flight);
      }
      switch (frame_lead_ll_.OnFrameEndEvent(frames_in_flight, guard_frames, guard_lead2,
                                             rearm_frames, guard_frame, guard_cooldown)) {
        case FrameLeadGuardEvent::kTrip:
          if (frame_lead_ll_.action == FrameLeadGuardAction::kCooldown) {
            REXGPU_INFO("{}", FormatFrameLeadGuardCooldownTripLine(
                                  frame_current_, frame_lead_ll_, guard_frames, guard_lead2,
                                  FrameLeadStrictModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict)),
                                  guard_cooldown));
            break;
          }
          REXGPU_INFO("{}", FormatFrameLeadGuardTripLine(
                                frame_current_, frame_lead_ll_.window.ones(),
                                frame_lead_ll_.window.filled(), guard_frames, guard_lead2,
                                FrameLeadStrictModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict)),
                                frame_lead_ll_.action, rearm_frames, frame_lead_ll_.trips_total));
          break;
        case FrameLeadGuardEvent::kRearm:
          if (frame_lead_ll_.action == FrameLeadGuardAction::kCooldown) {
            REXGPU_INFO("{}",
                        FormatFrameLeadGuardCooldownRearmLine(frame_current_, frame_lead_ll_));
            break;
          }
          REXGPU_INFO("{}", FormatFrameLeadGuardRearmLine(frame_current_, rearm_frames,
                                                          frame_lead_ll_.trips_total,
                                                          frame_lead_ll_.rearms_total));
          break;
        case FrameLeadGuardEvent::kWouldTrip:
          REXGPU_INFO("{}", FormatFrameLeadGuardWouldTripLine(
                                frame_current_, frame_lead_ll_.window.ones(),
                                frame_lead_ll_.window.filled(), guard_frames, guard_lead2));
          break;
        case FrameLeadGuardEvent::kNone:
          break;
      }
    }
    // l95: low-latency render submit end of this swap (a no-op while off),
    // with the frame-end lead gauge for the MCLA_LOWLAT minute line.
    rex::ui::low_latency::OnRenderSubmitEnd(last_frame_end_gauge_);
    // l88: drops the completion FIFO entries that are no longer live (also
    // with d3d12_fence_write_deferred off, which never stores deferred fences).
    readback_pending_.OldestUndeliveredSubmission();
    // KI-069 freeze watchdog: one completed frame.
    freeze_last_frame_ns_.store(rex::perf::CpScopeNowNs(), std::memory_order_relaxed);
    freeze_frames_.store(freeze_frames_.load(std::memory_order_relaxed) + 1,
                         std::memory_order_release);
    bool pacing_minute_reported = false;
    {
      // Host frame pacing, reported once a minute (command processor thread).
      static std::vector<uint32_t> frame_intervals_us;
      static std::vector<uint32_t> frame_draws;
      frame_draws.push_back(g_mcla_frame_draws);
      MclaReportGuestFrameDraws(g_mcla_frame_draws);
      g_mcla_frame_draws = 0;
      static std::chrono::steady_clock::time_point last_frame_end{};
      static std::chrono::steady_clock::time_point next_pacing_report{};
      const auto now = std::chrono::steady_clock::now();
      bool have_interval = false;
      if (last_frame_end.time_since_epoch().count() != 0) {
        frame_intervals_us.push_back(uint32_t(std::min<int64_t>(
            std::chrono::duration_cast<std::chrono::microseconds>(now - last_frame_end).count(),
            INT32_MAX)));
        have_interval = true;
      } else {
        next_pacing_report = now + std::chrono::seconds(60);
      }
      last_frame_end = now;
      // l99 MCLA_HITCH (always on): the same interval; the attribution only
      // when the frame is long.
      HitchFrameEnd(have_interval ? frame_intervals_us.back() : 0, have_interval,
                    frame_draws.back());
      if (now >= next_pacing_report && !frame_intervals_us.empty()) {
        next_pacing_report = now + std::chrono::seconds(60);
        pacing_minute_reported = true;
        std::vector<uint32_t> sorted = frame_intervals_us;
        std::sort(sorted.begin(), sorted.end());
        auto pct = [&](double p) { return sorted[size_t(p * double(sorted.size() - 1))]; };
        uint64_t total_us = 0, over20 = 0, over34 = 0, over50 = 0, over100 = 0;
        for (uint32_t v : sorted) {
          total_us += v;
          over20 += v > 20000;
          over34 += v > 34000;
          over50 += v > 50000;
          over100 += v > 100000;
        }
        REXGPU_INFO(
            "MCLA frame pacing/min: frames {} ({:.1f} fps), interval us p50 {} p90 {} p95 {} "
            "p99 {} max {}; >20ms {} >34ms {} >50ms {} >100ms {}{}",
            sorted.size(), double(sorted.size()) * 1e6 / double(std::max<uint64_t>(total_us, 1)),
            pct(0.5), pct(0.9), pct(0.95), pct(0.99), sorted.back(), over20, over34, over50,
            over100,
            livery_diag_was_enabled_
                ? fmt::format("; pso_pending_skip_per_minute {}",
                              livery_diag_minute_.pso_pending_skips)
                : std::string());
        if (livery_diag_was_enabled_) {
          REXGPU_INFO("{}", LiveryDiagMinuteReport());
        }
        if (livery_diag2_was_enabled_) {
          REXGPU_INFO("{}", LiveryDiag2MinuteReport());
        }
        if (readback_sync_was_enabled_ || livery_diag2_was_enabled_) {
          REXGPU_INFO("MCLA_READBACK_SYNC v=1 kind=minute {}", ReadbackSyncMinuteReport());
          ResetReadbackSyncMinute();
        }
        // M10-CPU-B: WAIT_REG_MEM episodes of the minute (always on).
        REXGPU_INFO("{}", WaitRegMemReport("minute", "minute", frame_current_, true));
        // M10-002 step 0: read-back counters of the minute (always on).
        REXGPU_INFO("{}", ReadbackCountersReport("minute", "minute"));
        readback_counters_ = {};
        readback_fenced_counters_ = {};
        readback_pending_.TakeCompletionStats();
        // l79: texture resource creation (placed heaps or committed), always on.
        if (texture_cache_) {
          REXGPU_INFO("MCLA_TEXHEAP v=1 kind=minute {}",
                      texture_cache_->TakeTextureHeapMinuteReport());
        }
        // l99: the MCLA_HITCH minute summary and the SDK video-memory census
        // (always).
        REXGPU_INFO(
            "{}", rex::perf::FormatHitchSummaryLine(hitch_reporter_.TakeMinute(), sorted.size(),
                                                    hitch_median_.Median(), hitch_reporter_.seq()));
        REXGPU_INFO("{}", VramCensusLine("minute"));
        // M11 l101: the MCLA_DIP minute line (always).
        REXGPU_INFO(
            "{}", rex::perf::FormatDipMinuteLine(dip_detector_.TakeMinute(), dip_detector_.seq()));
        // M11 l116 (KI-086): thin frames, repeat presents and the black-frame
        // probe of the minute (always).
        REXGPU_INFO("{}", rex::perf::FormatThinMinuteLine(
                              thin_detector_.TakeMinute(), swap_writes_.TakeCounters(),
                              black_detector_.TakeMinute(), REXCVAR_GET(mcla_black_frame_probe)));
        play_skip_lines_minute_ = 0;
        play_skip_lines_suppressed_ = 0;
        fence_defer_queue_.TakeCounters();
        submission_stats_ = {};
        frame_lead_limit_stats_ = {};
        readback_release_stats_ = {};
        frame_lead_strict_stats_ = {};
        frame_lead_ll_.stats = {};
        occlusion_query_stats_ = {};
        readback_age_injected_ = 0;
        // l92 (KI-074): read watch minute line (while on, or after a stop).
        ReadWatchService(true);
        // M10 watch census (memory_watch_census).
        if (shared_memory_) {
          const std::string watch =
              shared_memory_->WatchCensusReport("minute", "minute", frame_current_, true);
          if (!watch.empty()) {
            REXGPU_INFO("MCLA_WATCH v=1 {}", watch);
          }
        }
        frame_intervals_us.clear();
        if (!frame_draws.empty()) {
          std::sort(frame_draws.begin(), frame_draws.end());
          auto draws_pct = [&](double p) {
            return frame_draws[size_t(p * double(frame_draws.size() - 1))];
          };
          REXGPU_INFO("MCLA draws per frame/min: p10 {} p50 {} p90 {} max {}", draws_pct(0.1),
                      draws_pct(0.5), draws_pct(0.9), frame_draws.back());
          frame_draws.clear();
        }
        if (submission_timestamp_frequency_) {
          uint64_t gpu_busy_us =
              gpu_busy_ticks_accumulated_ * 1000000 / submission_timestamp_frequency_;
          REXGPU_INFO("MCLA gpu busy/min: {} ms over {} submissions, {:.2f} ms per frame",
                      gpu_busy_us / 1000, gpu_busy_submissions_accumulated_,
                      double(gpu_busy_us) / 1000.0 / double(std::max<size_t>(sorted.size(), 1)));
          gpu_busy_ticks_accumulated_ = 0;
          gpu_busy_submissions_accumulated_ = 0;
        }
      }
    }
    // d3d12_perf_split: on the pacing minute boundary, and at F10 marks.
    PerfSplitFrameClose(pacing_minute_reported);
    // M10 watch census: per-block fault history of the closed frame.
    if (shared_memory_) {
      shared_memory_->WatchCensusFrameEnd();
    }
    // KI-047 diag v3: F10 writes the flight recorder and the read-back sync
    // counters of the current minute so far.
    {
      std::string flight_reason;
      if (rex::perf::TakeDiagFlightDump(flight_reason)) {
        // M10-CPU-B: the current minute's WAIT_REG_MEM counters so far.
        REXGPU_INFO("{}", WaitRegMemReport("mark", flight_reason, frame_current_, false));
        // M10-002 step 0: the current minute's read-back counters so far.
        REXGPU_INFO("{}", ReadbackCountersReport("mark", flight_reason.c_str()));
        // M10 watch census: the current minute so far, and the probes.
        if (shared_memory_) {
          const std::string watch =
              shared_memory_->WatchCensusReport("mark", flight_reason, frame_current_, false);
          if (!watch.empty()) {
            REXGPU_INFO("MCLA_WATCH v=1 {}", watch);
            if (REXCVAR_GET(memory_watch_probes)) {
              REXGPU_INFO("MCLA_WATCH v=1 kind=probe reason={} frame={} {}", flight_reason,
                          frame_current_, shared_memory_->WatchCensusProbes());
            }
          }
        }
        if (readback_sync_was_enabled_ || livery_diag2_was_enabled_) {
          REXGPU_INFO("MCLA_READBACK_SYNC v=1 kind=mark reason={} {}", flight_reason,
                      ReadbackSyncMinuteReport());
        }
        if (livery_diag2_was_enabled_) {
          LiveryDiag2DumpFlightRecorder(flight_reason);
        }
      }
    }
    ReadbackSyncEnabled();
    ReadbackSyncTargetedEnabled();
    ReadbackSyncSteadyExemptEnabled();
    if (performance_timestamp_frame_active_) {
      const uint64_t cpu_us =
          uint64_t(std::chrono::duration_cast<std::chrono::microseconds>(
                       std::chrono::steady_clock::now() - performance_cpu_frame_start_)
                       .count());
      rex::perf::RecordCpuFrame(frame_current_, cpu_us);
      performance_timestamp_frame_active_ = false;
    }
    if (REXCVAR_GET(clear_memory_page_state) && shared_memory_) {
      shared_memory_->SetSystemPageBlocksValidWithGpuDataWritten();
    }
    // Close the capture after submitting.
    if (pix_capturing_) {
      IDXGraphicsAnalysis* graphics_analysis = provider.GetGraphicsAnalysis();
      if (graphics_analysis != nullptr) {
        graphics_analysis->EndCapture();
      }
      pix_capturing_ = false;
    }
    frame_open_ = false;
    // Submission already closed now, so minus 1.
    closed_frame_submissions_[(frame_current_++) % kQueueFrames] = submission_current_ - 1;
    if (LiveryDiag2Enabled()) {
      livery_diag2_textures_.SetFrame(frame_current_);
    }

    if (cache_clear_requested_ && AwaitAllQueueOperationsCompletion()) {
      cache_clear_requested_ = false;

      ClearCommandAllocatorCache();

      ui::d3d12::util::ReleaseAndNull(scratch_buffer_);
      scratch_buffer_size_ = 0;

      if (bindless_resources_used_) {
        texture_cache_bindless_sampler_map_.clear();
        for (const auto& sampler_bindless_heap_overflowed : sampler_bindless_heaps_overflowed_) {
          sampler_bindless_heap_overflowed.first->Release();
        }
        sampler_bindless_heaps_overflowed_.clear();
        sampler_bindless_heap_allocated_ = 0;
      } else {
        sampler_bindful_heap_pool_->ClearCache();
        view_bindful_heap_pool_->ClearCache();
      }
      constant_buffer_pool_->ClearCache();
      // M11 l117 L1: nothing in the cleared pool is reused.
      InvalidateL117ConstantMemo();

      texture_cache_->ClearCache();

      // Not clearing the root signatures as they're referenced by pipelines,
      // which are not destroyed.

      primitive_processor_->ClearCache();

      render_target_cache_->ClearCache();

      shared_memory_->ClearCache();
    }
  }

  return true;
}

void D3D12CommandProcessor::WriteSubmissionStartTimestamp() {
  submission_timestamp_open_slot_ = UINT32_MAX;
  if (!submission_timestamp_heap_) {
    if (submission_timestamp_init_failed_) {
      return;
    }
    submission_timestamp_init_failed_ = true;
    ID3D12Device* device = GetD3D12Provider().GetDevice();
    ID3D12CommandQueue* queue = GetD3D12Provider().GetDirectQueue();
    if (FAILED(queue->GetTimestampFrequency(&submission_timestamp_frequency_)) ||
        !submission_timestamp_frequency_) {
      return;
    }
    D3D12_QUERY_HEAP_DESC query_desc = {};
    query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query_desc.Count = kSubmissionTimestampSlots * 2;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    if (FAILED(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&heap)))) {
      return;
    }
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(
        buffer_desc, sizeof(uint64_t) * kSubmissionTimestampSlots * 2, D3D12_RESOURCE_FLAG_NONE);
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback,
                                               GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                               &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&readback)))) {
      return;
    }
    D3D12_RANGE read_range = {0, sizeof(uint64_t) * kSubmissionTimestampSlots * 2};
    void* mapping = nullptr;
    if (FAILED(readback->Map(0, &read_range, &mapping))) {
      return;
    }
    submission_timestamp_heap_ = heap;
    submission_timestamp_readback_ = readback;
    submission_timestamp_mapping_ = reinterpret_cast<uint64_t*>(mapping);
    submission_timestamp_init_failed_ = false;
  }
  if (submission_timestamp_pending_.size() >= kSubmissionTimestampSlots - 1) {
    return;
  }
  uint32_t slot = submission_timestamp_next_slot_;
  submission_timestamp_next_slot_ = (slot + 1) % kSubmissionTimestampSlots;
  command_list_->EndQuery(submission_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, slot * 2);
  submission_timestamp_open_slot_ = slot;
}

void D3D12CommandProcessor::WriteSubmissionEndTimestamp() {
  uint32_t slot = submission_timestamp_open_slot_;
  if (slot == UINT32_MAX) {
    return;
  }
  submission_timestamp_open_slot_ = UINT32_MAX;
  command_list_->EndQuery(submission_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                          slot * 2 + 1);
  command_list_->ResolveQueryData(submission_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                  slot * 2, 2, submission_timestamp_readback_.Get(),
                                  uint64_t(slot) * 2 * sizeof(uint64_t));
  submission_timestamp_pending_.emplace_back(submission_current_, slot);
}

void D3D12CommandProcessor::CollectSubmissionTimestamps() {
  while (!submission_timestamp_pending_.empty() &&
         submission_timestamp_pending_.front().first <= submission_completed_) {
    uint32_t slot = submission_timestamp_pending_.front().second;
    submission_timestamp_pending_.pop_front();
    uint64_t begin = submission_timestamp_mapping_[slot * 2];
    uint64_t end = submission_timestamp_mapping_[slot * 2 + 1];
    if (end > begin) {
      gpu_busy_ticks_accumulated_ += end - begin;
      ++gpu_busy_submissions_accumulated_;
      perf_gpu_busy_ticks_total_ += end - begin;
      ++perf_gpu_busy_submissions_total_;
    }
  }
}

uint32_t D3D12CommandProcessor::BeginReadbackGpuTimer() {
  if (!REXCVAR_GET(d3d12_readback_gpu_timing)) {
    return UINT32_MAX;
  }
  if (!readback_timestamp_heap_) {
    if (readback_timestamp_init_failed_) {
      return UINT32_MAX;
    }
    readback_timestamp_init_failed_ = true;
    ID3D12Device* device = GetD3D12Provider().GetDevice();
    ID3D12CommandQueue* queue = GetD3D12Provider().GetDirectQueue();
    if (FAILED(queue->GetTimestampFrequency(&readback_timestamp_frequency_)) ||
        !readback_timestamp_frequency_) {
      readback_timestamp_frequency_ = 0;
      return UINT32_MAX;
    }
    D3D12_QUERY_HEAP_DESC query_desc = {};
    query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
    query_desc.Count = kReadbackTimestampPairs * 2;
    Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
    if (FAILED(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&heap)))) {
      return UINT32_MAX;
    }
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(
        buffer_desc, sizeof(uint64_t) * kReadbackTimestampPairs * 2, D3D12_RESOURCE_FLAG_NONE);
    Microsoft::WRL::ComPtr<ID3D12Resource> readback;
    if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback,
                                               GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                               &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST,
                                               nullptr, IID_PPV_ARGS(&readback)))) {
      return UINT32_MAX;
    }
    D3D12_RANGE read_range = {0, sizeof(uint64_t) * kReadbackTimestampPairs * 2};
    void* mapping = nullptr;
    if (FAILED(readback->Map(0, &read_range, &mapping))) {
      return UINT32_MAX;
    }
    readback_timestamp_heap_ = heap;
    readback_timestamp_readback_ = readback;
    readback_timestamp_mapping_ = reinterpret_cast<uint64_t*>(mapping);
    readback_timestamp_init_failed_ = false;
  }
  if (readback_timestamp_in_flight_ >= kReadbackTimestampPairs) {
    ++readback_counters_.gpu_blocks_dropped;
    return UINT32_MAX;
  }
  if (!readback_timestamp_open_count_) {
    readback_timestamp_open_first_ = readback_timestamp_next_;
  }
  uint32_t pair = readback_timestamp_next_;
  readback_timestamp_next_ = (pair + 1) % kReadbackTimestampPairs;
  ++readback_timestamp_open_count_;
  ++readback_timestamp_in_flight_;
  SubmitBarriers();
  deferred_command_list_.D3DEndQuery(readback_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                     pair * 2);
  return pair;
}

void D3D12CommandProcessor::EndReadbackGpuTimer(uint32_t pair) {
  if (pair == UINT32_MAX) {
    return;
  }
  deferred_command_list_.D3DEndQuery(readback_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                     pair * 2 + 1);
}

void D3D12CommandProcessor::ResolveReadbackGpuTimers() {
  uint32_t count = readback_timestamp_open_count_;
  if (!count) {
    return;
  }
  readback_timestamp_open_count_ = 0;
  uint32_t first = readback_timestamp_open_first_;
  uint32_t head = std::min(count, kReadbackTimestampPairs - first);
  command_list_->ResolveQueryData(readback_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                  first * 2, head * 2, readback_timestamp_readback_.Get(),
                                  uint64_t(first) * 2 * sizeof(uint64_t));
  if (count > head) {
    command_list_->ResolveQueryData(readback_timestamp_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, 0,
                                    (count - head) * 2, readback_timestamp_readback_.Get(), 0);
  }
  readback_timestamp_pending_.push_back({submission_current_, first, count});
}

void D3D12CommandProcessor::CollectReadbackGpuTimers() {
  while (!readback_timestamp_pending_.empty() &&
         readback_timestamp_pending_.front().submission <= submission_completed_) {
    ReadbackTimestampBatch batch = readback_timestamp_pending_.front();
    readback_timestamp_pending_.pop_front();
    for (uint32_t i = 0; i < batch.count; ++i) {
      uint32_t pair = (batch.first + i) % kReadbackTimestampPairs;
      uint64_t begin = readback_timestamp_mapping_[pair * 2];
      uint64_t end = readback_timestamp_mapping_[pair * 2 + 1];
      if (end > begin) {
        readback_counters_.gpu_ticks += end - begin;
        ++readback_counters_.gpu_blocks;
      }
    }
    readback_timestamp_in_flight_ -= std::min(readback_timestamp_in_flight_, batch.count);
  }
}

// ---------------------------------------------------------------------------
// M11 l105 d3d12_gpu_category_timing (MCLA_GPU_CAT, gpu_category_timing.h)
// ---------------------------------------------------------------------------

bool D3D12CommandProcessor::GpuCatEnsureHeap() {
  if (gpu_cat_heap_) {
    return true;
  }
  if (gpu_cat_init_failed_) {
    return false;
  }
  gpu_cat_init_failed_ = true;
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  ID3D12CommandQueue* queue = GetD3D12Provider().GetDirectQueue();
  if (FAILED(queue->GetTimestampFrequency(&gpu_cat_frequency_)) || !gpu_cat_frequency_) {
    gpu_cat_frequency_ = 0;
    return false;
  }
  const uint32_t capacity = gpu_cat_recorder_.capacity();
  D3D12_QUERY_HEAP_DESC query_desc = {};
  query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  query_desc.Count = capacity;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> heap;
  if (FAILED(device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&heap)))) {
    return false;
  }
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(buffer_desc, sizeof(uint64_t) * capacity,
                                          D3D12_RESOURCE_FLAG_NONE);
  Microsoft::WRL::ComPtr<ID3D12Resource> readback;
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback,
                                             GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                             &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&readback)))) {
    return false;
  }
  D3D12_RANGE read_range = {0, sizeof(uint64_t) * capacity};
  void* mapping = nullptr;
  if (FAILED(readback->Map(0, &read_range, &mapping))) {
    return false;
  }
  gpu_cat_heap_ = heap;
  gpu_cat_readback_ = readback;
  gpu_cat_mapping_ = reinterpret_cast<uint64_t*>(mapping);
  gpu_cat_init_failed_ = false;
  return true;
}

void D3D12CommandProcessor::GpuCatFrameOpen() {
  const bool enabled = REXCVAR_GET(d3d12_gpu_category_timing) && GpuCatEnsureHeap();
  const uint32_t min_every = uint32_t(std::max(1, REXCVAR_GET(d3d12_gpu_category_timing_every)));
  if (int32_t(enabled) != gpu_cat_config_logged_) {
    gpu_cat_config_logged_ = int32_t(enabled);
    REXGPU_INFO("{}", FormatGpuCatConfigLine(enabled, min_every, gpu_cat_recorder_.capacity(),
                                             gpu_cat_recorder_.frame_budget(), gpu_cat_frequency_,
                                             frame_current_));
  }
  gpu_cat_enabled_ = enabled;
  if (gpu_cat_recorder_.frame_sampled() && !submission_open_) {
    // A measured frame that ended without a submission to close (no
    // timestamp is open): end it now, so it is accounted for.
    gpu_cat_pending_.push_back(gpu_cat_recorder_.EndSubmission(true, submission_current_));
  }
  const bool sampled = gpu_cat_recorder_.BeginFrame(enabled, min_every);
  deferred_command_list_.SetCommandHook(sampled ? &GpuCatCommandHook : nullptr,
                                        sampled ? this : nullptr);
}

void D3D12CommandProcessor::GpuCatCommandHook(void* context, DeferredCommandList& command_list) {
  auto& command_processor = *static_cast<D3D12CommandProcessor*>(context);
  const uint32_t slot = command_processor.gpu_cat_recorder_.OnCommand();
  if (slot != GpuCatRecorder::kNoSlot) {
    command_list.D3DEndQuery(command_processor.gpu_cat_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                             slot);
  }
}

void D3D12CommandProcessor::GpuCatEndSubmission(bool frame_end) {
  const bool sampled = gpu_cat_recorder_.frame_sampled();
  const GpuCatRecorder::Batch batch =
      gpu_cat_recorder_.EndSubmission(frame_end, submission_current_);
  if (batch.count && gpu_cat_heap_) {
    command_list_->EndQuery(gpu_cat_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP, batch.closing);
    for (const auto& range : gpu_cat_recorder_.Ranges(batch)) {
      if (range.second) {
        command_list_->ResolveQueryData(gpu_cat_heap_.Get(), D3D12_QUERY_TYPE_TIMESTAMP,
                                        range.first, range.second, gpu_cat_readback_.Get(),
                                        uint64_t(range.first) * sizeof(uint64_t));
      }
    }
  }
  if (batch.count || (frame_end && sampled)) {
    gpu_cat_pending_.push_back(batch);
  }
  if (frame_end) {
    deferred_command_list_.SetCommandHook(nullptr, nullptr);
  }
}

void D3D12CommandProcessor::GpuCatCollect() {
  while (!gpu_cat_pending_.empty() &&
         gpu_cat_pending_.front().submission <= submission_completed_) {
    const GpuCatRecorder::Batch batch = gpu_cat_pending_.front();
    gpu_cat_pending_.pop_front();
    gpu_cat_recorder_.Collect(batch, gpu_cat_mapping_, gpu_cat_times_);
  }
}

void D3D12CommandProcessor::GpuCatShutdown() {
  deferred_command_list_.SetCommandHook(nullptr, nullptr);
  if (gpu_cat_readback_ && gpu_cat_mapping_) {
    gpu_cat_readback_->Unmap(0, nullptr);
  }
  gpu_cat_mapping_ = nullptr;
  gpu_cat_readback_.Reset();
  gpu_cat_heap_.Reset();
  gpu_cat_pending_.clear();
}

void D3D12CommandProcessor::ShutdownReadbackGpuTimers() {
  if (readback_timestamp_readback_ && readback_timestamp_mapping_) {
    readback_timestamp_readback_->Unmap(0, nullptr);
  }
  readback_timestamp_mapping_ = nullptr;
  readback_timestamp_readback_.Reset();
  readback_timestamp_heap_.Reset();
  readback_timestamp_pending_.clear();
  readback_timestamp_in_flight_ = 0;
  readback_timestamp_open_count_ = 0;
  readback_timestamp_next_ = 0;
}

std::string D3D12CommandProcessor::ReadbackCountersReport(const char* kind, const char* reason) {
  // M11-007e: fence_* fields only while d3d12_fence_write_deferred is on (the
  // default since l78) or something was counted in the window (the line is
  // unchanged otherwise, i.e. with the switch set to false). l78: the
  // submission end reasons and the CP lead gauge are always appended.
  return ReadbackReport(readback_counters_, kind, reason, frame_current_,
                        LiveryDiagReadbackModeName(
                            GetReadbackResolveMode(REXCVAR_GET(d3d12_readback_resolve))),
                        REXCVAR_GET(d3d12_readback_elide_unread),
                        REXCVAR_GET(d3d12_readback_gpu_timing), readback_timestamp_frequency_) +
         FormatDeferredFenceFields(
             fence_defer_queue_.counters(), REXCVAR_GET(d3d12_fence_write_deferred),
             fence_defer_queue_.size(),
             uint32_t(std::max(REXCVAR_GET(d3d12_fence_defer_min_gap_us), int32_t(0)))) +
         FormatSubmissionStatsFields(submission_stats_) +
         // l88 (KI-074): cadence and completion delivery counters (always).
         FormatReadbackFencedFields(
             readback_fenced_counters_, readback_pending_.PeekCompletionStats(),
             REXCVAR_GET(d3d12_readback_fenced_delivery), readback_pending_.completion_depth()) +
         // l90 (KI-074): frame lead limit and read-back slot releases (always).
         FormatFrameLeadLimitFields(frame_lead_limit_stats_, REXCVAR_GET(d3d12_frame_lead_limit),
                                    readback_release_stats_,
                                    REXCVAR_GET(d3d12_readback_deferred_release)) +
         // l91 (KI-074): strict / adaptive frame lead bound (always).
         FormatFrameLeadStrictFields(
             frame_lead_strict_stats_,
             FrameLeadStrictModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict))) +
         // l92: occlusion query drains and held cadence copies (always).
         FormatOcclusionQueryFields(
             occlusion_query_stats_,
             OcclusionQueryBoundMs(REXCVAR_GET(d3d12_occlusion_query_bounded_ms))) +
         FormatReadbackAgeInjectFields(
             readback_age_injected_,
             uint32_t(std::clamp(REXCVAR_GET(d3d12_readback_age_inject), int32_t(0),
                                 int32_t(kReadbackAgeInjectMaxFrames)))) +
         // l97: d3d12_frame_lead_strict_low_latency (always, appended).
         FormatFrameLeadLowLatencyFields(
             frame_lead_ll_.stats,
             FrameLeadLowLatencyModeFromCvar(REXCVAR_GET(d3d12_frame_lead_strict_low_latency)),
             frame_lead_ll_.latched, REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_frames),
             REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_lead2)) +
         // l99: the guard action (always, appended).
         FormatFrameLeadGuardActionFields(
             frame_lead_ll_.stats,
             FrameLeadGuardActionFromCvar(
                 REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_action)),
             REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_rearm_frames),
             frame_lead_ll_.trips_total, frame_lead_ll_.rearms_total,
             frame_lead_ll_.would_trip_total) +
         // l116 (KI-087): skipped frames and the cool-down state (always, appended).
         FormatFrameLeadGuardSkipFields(frame_lead_ll_, GuardCooldownFromCvars(),
                                        REXCVAR_GET(d3d12_frame_lead_strict_low_latency_guard_skip),
                                        play_skip_lines_suppressed_);
}

bool D3D12CommandProcessor::InitializePerformanceTelemetry() {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  ID3D12CommandQueue* queue = GetD3D12Provider().GetDirectQueue();
  if (!device || !queue ||
      FAILED(queue->GetTimestampFrequency(&performance_timestamp_frequency_)) ||
      !performance_timestamp_frequency_) {
    return false;
  }
  D3D12_QUERY_HEAP_DESC query_desc = {};
  query_desc.Type = D3D12_QUERY_HEAP_TYPE_TIMESTAMP;
  query_desc.Count = kQueueFrames * 2;
  if (FAILED(
          device->CreateQueryHeap(&query_desc, IID_PPV_ARGS(&performance_timestamp_query_heap_)))) {
    return false;
  }
  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(buffer_desc, sizeof(uint64_t) * kQueueFrames * 2,
                                          D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback,
                                             GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                             &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&performance_timestamp_readback_)))) {
    performance_timestamp_query_heap_.Reset();
    return false;
  }
  D3D12_RANGE read_range = {0, sizeof(uint64_t) * kQueueFrames * 2};
  void* mapping = nullptr;
  if (FAILED(performance_timestamp_readback_->Map(0, &read_range, &mapping))) {
    performance_timestamp_readback_.Reset();
    performance_timestamp_query_heap_.Reset();
    return false;
  }
  performance_timestamp_mapping_ = reinterpret_cast<uint64_t*>(mapping);
  std::memset(performance_timestamp_submissions_, 0, sizeof(performance_timestamp_submissions_));
  std::memset(performance_timestamp_frames_, 0, sizeof(performance_timestamp_frames_));
  rex::perf::SetFrameAuditGpuTimingAvailable(true);
  return true;
}

void D3D12CommandProcessor::ShutdownPerformanceTelemetry() {
  rex::perf::SetFrameAuditGpuTimingAvailable(false);
  if (submission_timestamp_readback_ && submission_timestamp_mapping_) {
    submission_timestamp_readback_->Unmap(0, nullptr);
  }
  submission_timestamp_mapping_ = nullptr;
  submission_timestamp_readback_.Reset();
  submission_timestamp_heap_.Reset();
  submission_timestamp_pending_.clear();
  submission_timestamp_open_slot_ = UINT32_MAX;
  if (performance_timestamp_readback_ && performance_timestamp_mapping_) {
    performance_timestamp_readback_->Unmap(0, nullptr);
  }
  performance_timestamp_mapping_ = nullptr;
  performance_timestamp_readback_.Reset();
  performance_timestamp_query_heap_.Reset();
  performance_timestamp_frequency_ = 0;
  performance_timestamp_begin_pending_ = false;
  performance_timestamp_frame_active_ = false;
  std::memset(performance_timestamp_submissions_, 0, sizeof(performance_timestamp_submissions_));
  std::memset(performance_timestamp_frames_, 0, sizeof(performance_timestamp_frames_));
}

void D3D12CommandProcessor::ConsumePerformanceTimestamp(uint32_t slot) {
  if (!performance_timestamp_mapping_ || slot >= kQueueFrames ||
      !performance_timestamp_submissions_[slot] ||
      performance_timestamp_submissions_[slot] > submission_completed_) {
    return;
  }
  const uint64_t start = performance_timestamp_mapping_[slot * 2];
  const uint64_t end = performance_timestamp_mapping_[slot * 2 + 1];
  if (end >= start && performance_timestamp_frequency_) {
    const uint64_t gpu_us =
        rex::perf::ConvertGpuTicksToMicroseconds(end - start, performance_timestamp_frequency_);
    rex::perf::RecordGpuFrame(performance_timestamp_frames_[slot], gpu_us);
  }
  performance_timestamp_submissions_[slot] = 0;
  performance_timestamp_frames_[slot] = 0;
}

bool D3D12CommandProcessor::CanEndSubmissionImmediately() const {
  return !submission_open_ || !pipeline_cache_->IsCreatingPipelines();
}

void D3D12CommandProcessor::ClearCommandAllocatorCache() {
  while (command_allocator_submitted_first_) {
    auto next = command_allocator_submitted_first_->next;
    command_allocator_submitted_first_->command_allocator->Release();
    delete command_allocator_submitted_first_;
    command_allocator_submitted_first_ = next;
  }
  command_allocator_submitted_last_ = nullptr;
  while (command_allocator_writable_first_) {
    auto next = command_allocator_writable_first_->next;
    command_allocator_writable_first_->command_allocator->Release();
    delete command_allocator_writable_first_;
    command_allocator_writable_first_ = next;
  }
  command_allocator_writable_last_ = nullptr;
}

void D3D12CommandProcessor::UpdateFixedFunctionState(
    const draw_util::ViewportInfo& viewport_info, const draw_util::Scissor& scissor,
    bool primitive_polygonal, reg::RB_DEPTHCONTROL normalized_depth_control) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Viewport.
  D3D12_VIEWPORT viewport;
  viewport.TopLeftX = float(viewport_info.xy_offset[0]);
  viewport.TopLeftY = float(viewport_info.xy_offset[1]);
  viewport.Width = float(viewport_info.xy_extent[0]);
  viewport.Height = float(viewport_info.xy_extent[1]);
  viewport.MinDepth = viewport_info.z_min;
  viewport.MaxDepth = viewport_info.z_max;
  SetViewport(viewport);

  // Scissor.
  D3D12_RECT scissor_rect;
  scissor_rect.left = LONG(scissor.offset[0]);
  scissor_rect.top = LONG(scissor.offset[1]);
  scissor_rect.right = LONG(scissor.offset[0] + scissor.extent[0]);
  scissor_rect.bottom = LONG(scissor.offset[1] + scissor.extent[1]);
  SetScissorRect(scissor_rect);

  if (render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets) {
    const RegisterFile& regs = *register_file_;

    // Blend factor.
    float blend_factor[] = {
        regs.Get<float>(XE_GPU_REG_RB_BLEND_RED),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE),
        regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA),
    };
    // std::memcmp instead of != so in case of NaN, every draw won't be
    // invalidating it.
    ff_blend_factor_update_needed_ |=
        std::memcmp(ff_blend_factor_, blend_factor, sizeof(float) * 4) != 0;
    if (ff_blend_factor_update_needed_) {
      std::memcpy(ff_blend_factor_, blend_factor, sizeof(float) * 4);
      deferred_command_list_.D3DOMSetBlendFactor(ff_blend_factor_);
      ff_blend_factor_update_needed_ = false;
    }

    // Stencil reference value. Per-face reference not supported by Direct3D 12,
    // choose the back face one only if drawing only back faces.
    Register stencil_ref_mask_reg;
    auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
    if (primitive_polygonal && normalized_depth_control.backface_enable &&
        pa_su_sc_mode_cntl.cull_front && !pa_su_sc_mode_cntl.cull_back) {
      stencil_ref_mask_reg = XE_GPU_REG_RB_STENCILREFMASK_BF;
    } else {
      stencil_ref_mask_reg = XE_GPU_REG_RB_STENCILREFMASK;
    }
    uint32_t stencil_ref = regs.Get<reg::RB_STENCILREFMASK>(stencil_ref_mask_reg).stencilref;
    ff_stencil_ref_update_needed_ |= ff_stencil_ref_ != stencil_ref;
    if (ff_stencil_ref_update_needed_) {
      ff_stencil_ref_ = stencil_ref;
      deferred_command_list_.D3DOMSetStencilRef(ff_stencil_ref_);
      ff_stencil_ref_update_needed_ = false;
    }
  }
}

void D3D12CommandProcessor::UpdateSystemConstantValues(
    bool shared_memory_is_uav, bool primitive_polygonal, uint32_t line_loop_closing_index,
    xenos::Endian index_endian, const draw_util::ViewportInfo& viewport_info,
    uint32_t used_texture_mask, reg::RB_DEPTHCONTROL normalized_depth_control,
    uint32_t normalized_color_mask) {
#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  const RegisterFile& regs = *register_file_;
  auto pa_cl_clip_cntl = regs.Get<reg::PA_CL_CLIP_CNTL>();
  auto pa_cl_vte_cntl = regs.Get<reg::PA_CL_VTE_CNTL>();
  auto pa_su_sc_mode_cntl = regs.Get<reg::PA_SU_SC_MODE_CNTL>();
  auto rb_alpha_ref = regs.Get<float>(XE_GPU_REG_RB_ALPHA_REF);
  auto rb_colorcontrol = regs.Get<reg::RB_COLORCONTROL>();
  auto rb_depth_info = regs.Get<reg::RB_DEPTH_INFO>();
  auto rb_stencilrefmask = regs.Get<reg::RB_STENCILREFMASK>();
  auto rb_stencilrefmask_bf = regs.Get<reg::RB_STENCILREFMASK>(XE_GPU_REG_RB_STENCILREFMASK_BF);
  auto rb_surface_info = regs.Get<reg::RB_SURFACE_INFO>();
  auto sq_context_misc = regs.Get<reg::SQ_CONTEXT_MISC>();
  auto sq_program_cntl = regs.Get<reg::SQ_PROGRAM_CNTL>();
  auto vgt_draw_initiator = regs.Get<reg::VGT_DRAW_INITIATOR>();
  uint32_t vgt_indx_offset = regs.Get<reg::VGT_INDX_OFFSET>().indx_offset;
  uint32_t vgt_max_vtx_indx = regs.Get<reg::VGT_MAX_VTX_INDX>().max_indx;
  uint32_t vgt_min_vtx_indx = regs.Get<reg::VGT_MIN_VTX_INDX>().min_indx;

  bool edram_rov_used =
      render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;
  uint32_t draw_resolution_scale_x = texture_cache_->draw_resolution_scale_x();
  uint32_t draw_resolution_scale_y = texture_cache_->draw_resolution_scale_y();

  // Get the color info register values for each render target. Also, for ROV,
  // exclude components that don't exist in the format from the write mask.
  // Don't exclude fully overlapping render targets, however - two render
  // targets with the same base address are used in the lighting pass of
  // 4D5307E6, for example, with the needed one picked with dynamic control
  // flow.
  reg::RB_COLOR_INFO color_infos[4];
  float rt_clamp[4][4];
  // Two UINT32_MAX if no components actually existing in the RT are written.
  uint32_t rt_keep_masks[4][2];
  for (uint32_t i = 0; i < 4; ++i) {
    auto color_info = regs.Get<reg::RB_COLOR_INFO>(reg::RB_COLOR_INFO::rt_register_indices[i]);
    color_infos[i] = color_info;
    if (edram_rov_used) {
      RenderTargetCache::GetPSIColorFormatInfo(
          color_info.color_format, (normalized_color_mask >> (i * 4)) & 0b1111, rt_clamp[i][0],
          rt_clamp[i][1], rt_clamp[i][2], rt_clamp[i][3], rt_keep_masks[i][0], rt_keep_masks[i][1]);
    }
  }

  // Disable depth and stencil if it aliases a color render target (for
  // instance, during the XBLA logo in 58410954, though depth writing is already
  // disabled there).
  bool depth_stencil_enabled =
      normalized_depth_control.stencil_enable || normalized_depth_control.z_enable;
  if (edram_rov_used && depth_stencil_enabled) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (rb_depth_info.depth_base == color_infos[i].color_base &&
          (rt_keep_masks[i][0] != UINT32_MAX || rt_keep_masks[i][1] != UINT32_MAX)) {
        depth_stencil_enabled = false;
        break;
      }
    }
  }

  bool dirty = false;

  // Flags.
  uint32_t flags = 0;
  // Whether shared memory is an SRV or a UAV. Because a resource can't be in a
  // read-write (UAV) and a read-only (SRV, IBV) state at once, if any shader in
  // the pipeline uses memexport, the shared memory buffer must be a UAV.
  if (shared_memory_is_uav) {
    flags |= DxbcShaderTranslator::kSysFlag_SharedMemoryIsUAV;
  }
  // W0 division control.
  // http://www.x.org/docs/AMD/old/evergreen_3D_registers_v2.pdf
  // 8: VTX_XY_FMT = true: the incoming XY have already been multiplied by 1/W0.
  //               = false: multiply the X, Y coordinates by 1/W0.
  // 9: VTX_Z_FMT = true: the incoming Z has already been multiplied by 1/W0.
  //              = false: multiply the Z coordinate by 1/W0.
  // 10: VTX_W0_FMT = true: the incoming W0 is not 1/W0. Perform the reciprocal
  //                        to get 1/W0.
  if (pa_cl_vte_cntl.vtx_xy_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_XYDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_z_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_ZDividedByW;
  }
  if (pa_cl_vte_cntl.vtx_w0_fmt) {
    flags |= DxbcShaderTranslator::kSysFlag_WNotReciprocal;
  }
  // Whether the primitive is polygonal and SV_IsFrontFace matters.
  if (primitive_polygonal) {
    flags |= DxbcShaderTranslator::kSysFlag_PrimitivePolygonal;
  }
  // Primitive type.
  if (draw_util::IsPrimitiveLine(regs)) {
    flags |= DxbcShaderTranslator::kSysFlag_PrimitiveLine;
  }
  // Depth format.
  if (rb_depth_info.depth_format == xenos::DepthRenderTargetFormat::kD24FS8) {
    flags |= DxbcShaderTranslator::kSysFlag_DepthFloat24;
  }
  // Alpha test.
  xenos::CompareFunction alpha_test_function = rb_colorcontrol.alpha_test_enable
                                                   ? rb_colorcontrol.alpha_func
                                                   : xenos::CompareFunction::kAlways;
  flags |= uint32_t(alpha_test_function) << DxbcShaderTranslator::kSysFlag_AlphaPassIfLess_Shift;
  // Gamma writing.
  if (!render_target_cache_->gamma_render_target_as_unorm16()) {
    for (uint32_t i = 0; i < 4; ++i) {
      if (color_infos[i].color_format == xenos::ColorRenderTargetFormat::k_8_8_8_8_GAMMA) {
        flags |= DxbcShaderTranslator::kSysFlag_ConvertColor0ToGamma << i;
      }
    }
  }
  if (edram_rov_used && depth_stencil_enabled) {
    flags |= DxbcShaderTranslator::kSysFlag_ROVDepthStencil;
    if (normalized_depth_control.z_enable) {
      flags |= uint32_t(normalized_depth_control.zfunc)
               << DxbcShaderTranslator::kSysFlag_ROVDepthPassIfLess_Shift;
      if (normalized_depth_control.z_write_enable) {
        flags |= DxbcShaderTranslator::kSysFlag_ROVDepthWrite;
      }
    } else {
      // In case stencil is used without depth testing - always pass, and
      // don't modify the stored depth.
      flags |= DxbcShaderTranslator::kSysFlag_ROVDepthPassIfLess |
               DxbcShaderTranslator::kSysFlag_ROVDepthPassIfEqual |
               DxbcShaderTranslator::kSysFlag_ROVDepthPassIfGreater;
    }
    if (normalized_depth_control.stencil_enable) {
      flags |= DxbcShaderTranslator::kSysFlag_ROVStencilTest;
    }
    // Hint - if not applicable to the shader, will not have effect.
    if (alpha_test_function == xenos::CompareFunction::kAlways &&
        !rb_colorcontrol.alpha_to_mask_enable) {
      flags |= DxbcShaderTranslator::kSysFlag_ROVDepthStencilEarlyWrite;
    }
  }
  dirty |= system_constants_.flags != flags;
  system_constants_.flags = flags;

  // Tessellation factor range, plus 1.0 according to the images in
  // https://www.slideshare.net/blackdevilvikas/next-generation-graphics-programming-on-xbox-360
  float tessellation_factor_min = regs.Get<float>(XE_GPU_REG_VGT_HOS_MIN_TESS_LEVEL) + 1.0f;
  float tessellation_factor_max = regs.Get<float>(XE_GPU_REG_VGT_HOS_MAX_TESS_LEVEL) + 1.0f;
  dirty |= system_constants_.tessellation_factor_range_min != tessellation_factor_min;
  system_constants_.tessellation_factor_range_min = tessellation_factor_min;
  dirty |= system_constants_.tessellation_factor_range_max != tessellation_factor_max;
  system_constants_.tessellation_factor_range_max = tessellation_factor_max;

  // Line loop closing index (or 0 when drawing other primitives or using an
  // index buffer).
  dirty |= system_constants_.line_loop_closing_index != line_loop_closing_index;
  system_constants_.line_loop_closing_index = line_loop_closing_index;

  // Index or tessellation edge factor buffer endianness.
  dirty |= system_constants_.vertex_index_endian != index_endian;
  system_constants_.vertex_index_endian = index_endian;

  // Vertex index offset.
  dirty |= system_constants_.vertex_index_offset != vgt_indx_offset;
  system_constants_.vertex_index_offset = vgt_indx_offset;

  // Vertex index range.
  dirty |= system_constants_.vertex_index_min != vgt_min_vtx_indx;
  dirty |= system_constants_.vertex_index_max != vgt_max_vtx_indx;
  system_constants_.vertex_index_min = vgt_min_vtx_indx;
  system_constants_.vertex_index_max = vgt_max_vtx_indx;

  // User clip planes (UCP_ENA_#), when not CLIP_DISABLE.
  // The shader knows only the total count - tightly packing the user clip
  // planes that are actually used.
  if (!pa_cl_clip_cntl.clip_disable) {
    float* user_clip_plane_write_ptr = system_constants_.user_clip_planes[0];
    uint32_t user_clip_planes_remaining = pa_cl_clip_cntl.ucp_ena;
    uint32_t user_clip_plane_index;
    while (rex::bit_scan_forward(user_clip_planes_remaining, &user_clip_plane_index)) {
      user_clip_planes_remaining &= ~(UINT32_C(1) << user_clip_plane_index);
      const void* user_clip_plane_regs =
          &regs[XE_GPU_REG_PA_CL_UCP_0_X + user_clip_plane_index * 4];
      if (std::memcmp(user_clip_plane_write_ptr, user_clip_plane_regs, 4 * sizeof(float))) {
        dirty = true;
        std::memcpy(user_clip_plane_write_ptr, user_clip_plane_regs, 4 * sizeof(float));
      }
      user_clip_plane_write_ptr += 4;
    }
  }

  // Conversion to Direct3D 12 normalized device coordinates.
  for (uint32_t i = 0; i < 3; ++i) {
    dirty |= system_constants_.ndc_scale[i] != viewport_info.ndc_scale[i];
    dirty |= system_constants_.ndc_offset[i] != viewport_info.ndc_offset[i];
    system_constants_.ndc_scale[i] = viewport_info.ndc_scale[i];
    system_constants_.ndc_offset[i] = viewport_info.ndc_offset[i];
  }

  // Point size.
  if (vgt_draw_initiator.prim_type == xenos::PrimitiveType::kPointList) {
    auto pa_su_point_minmax = regs.Get<reg::PA_SU_POINT_MINMAX>();
    auto pa_su_point_size = regs.Get<reg::PA_SU_POINT_SIZE>();
    float point_vertex_diameter_min = float(pa_su_point_minmax.min_size) * (2.0f / 16.0f);
    float point_vertex_diameter_max = float(pa_su_point_minmax.max_size) * (2.0f / 16.0f);
    float point_constant_diameter_x = float(pa_su_point_size.width) * (2.0f / 16.0f);
    float point_constant_diameter_y = float(pa_su_point_size.height) * (2.0f / 16.0f);
    dirty |= system_constants_.point_vertex_diameter_min != point_vertex_diameter_min;
    dirty |= system_constants_.point_vertex_diameter_max != point_vertex_diameter_max;
    dirty |= system_constants_.point_constant_diameter[0] != point_constant_diameter_x;
    dirty |= system_constants_.point_constant_diameter[1] != point_constant_diameter_y;
    system_constants_.point_vertex_diameter_min = point_vertex_diameter_min;
    system_constants_.point_vertex_diameter_max = point_vertex_diameter_max;
    system_constants_.point_constant_diameter[0] = point_constant_diameter_x;
    system_constants_.point_constant_diameter[1] = point_constant_diameter_y;
    // 2 because 1 in the NDC is half of the viewport's axis, 0.5 for diameter
    // to radius conversion to avoid multiplying the per-vertex diameter by an
    // additional constant in the shader.
    float point_screen_diameter_to_ndc_radius_x =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_x)) /
        std::max(viewport_info.xy_extent[0], uint32_t(1));
    float point_screen_diameter_to_ndc_radius_y =
        (/* 0.5f * 2.0f * */ float(draw_resolution_scale_y)) /
        std::max(viewport_info.xy_extent[1], uint32_t(1));
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[0] !=
             point_screen_diameter_to_ndc_radius_x;
    dirty |= system_constants_.point_screen_diameter_to_ndc_radius[1] !=
             point_screen_diameter_to_ndc_radius_y;
    system_constants_.point_screen_diameter_to_ndc_radius[0] =
        point_screen_diameter_to_ndc_radius_x;
    system_constants_.point_screen_diameter_to_ndc_radius[1] =
        point_screen_diameter_to_ndc_radius_y;
  }

  // Texture signedness / gamma.
  uint32_t textures_resolution_scaled = 0;
  uint32_t textures_remaining = used_texture_mask;
  uint32_t texture_index;
  while (rex::bit_scan_forward(textures_remaining, &texture_index)) {
    textures_remaining &= ~(uint32_t(1) << texture_index);
    uint32_t& texture_signs_uint = system_constants_.texture_swizzled_signs[texture_index >> 2];
    uint32_t texture_signs_shift = (texture_index & 3) * 8;
    uint8_t texture_signs = texture_cache_->GetActiveTextureSwizzledSigns(texture_index);
    uint32_t texture_signs_shifted = uint32_t(texture_signs) << texture_signs_shift;
    uint32_t texture_signs_mask = uint32_t(0b11111111) << texture_signs_shift;
    dirty |= (texture_signs_uint & texture_signs_mask) != texture_signs_shifted;
    texture_signs_uint = (texture_signs_uint & ~texture_signs_mask) | texture_signs_shifted;
    textures_resolution_scaled |=
        uint32_t(texture_cache_->IsActiveTextureResolutionScaled(texture_index)) << texture_index;
  }
  dirty |= system_constants_.textures_resolution_scaled != textures_resolution_scaled;
  system_constants_.textures_resolution_scaled = textures_resolution_scaled;

  // Log2 of sample count, for alpha to mask and with ROV, for EDRAM address
  // calculation with MSAA.
  uint32_t sample_count_log2_x = rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X ? 1 : 0;
  uint32_t sample_count_log2_y = rb_surface_info.msaa_samples >= xenos::MsaaSamples::k2X ? 1 : 0;
  dirty |= system_constants_.sample_count_log2[0] != sample_count_log2_x;
  dirty |= system_constants_.sample_count_log2[1] != sample_count_log2_y;
  system_constants_.sample_count_log2[0] = sample_count_log2_x;
  system_constants_.sample_count_log2[1] = sample_count_log2_y;

  // Alpha test and alpha to coverage.
  dirty |= system_constants_.alpha_test_reference != rb_alpha_ref;
  system_constants_.alpha_test_reference = rb_alpha_ref;
  uint32_t alpha_to_mask =
      rb_colorcontrol.alpha_to_mask_enable ? (rb_colorcontrol.value >> 24) | (1 << 8) : 0;
  dirty |= system_constants_.alpha_to_mask != alpha_to_mask;
  system_constants_.alpha_to_mask = alpha_to_mask;

  uint32_t edram_tile_dwords_scaled = xenos::kEdramTileWidthSamples *
                                      xenos::kEdramTileHeightSamples *
                                      (draw_resolution_scale_x * draw_resolution_scale_y);

  // EDRAM pitch for ROV writing.
  if (edram_rov_used) {
    // Align, then multiply by 32bpp tile size in dwords.
    uint32_t edram_32bpp_tile_pitch_dwords_scaled =
        ((rb_surface_info.surface_pitch *
          (rb_surface_info.msaa_samples >= xenos::MsaaSamples::k4X ? 2 : 1)) +
         (xenos::kEdramTileWidthSamples - 1)) /
        xenos::kEdramTileWidthSamples * edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_32bpp_tile_pitch_dwords_scaled !=
             edram_32bpp_tile_pitch_dwords_scaled;
    system_constants_.edram_32bpp_tile_pitch_dwords_scaled = edram_32bpp_tile_pitch_dwords_scaled;
  }

  // Color exponent bias and ROV render target writing.
  for (uint32_t i = 0; i < 4; ++i) {
    reg::RB_COLOR_INFO color_info = color_infos[i];
    // Exponent bias is in bits 20:25 of RB_COLOR_INFO.
    int32_t color_exp_bias = color_info.color_exp_bias;
    if (color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16 ||
        color_info.color_format == xenos::ColorRenderTargetFormat::k_16_16_16_16) {
      if (render_target_cache_->GetPath() == RenderTargetCache::Path::kHostRenderTargets &&
          !render_target_cache_->IsFixed16TruncatedToMinus1To1()) {
        // Remap from -32...32 to -1...1 by dividing the output values by 32,
        // losing blending correctness, but getting the full range.
        color_exp_bias -= 5;
      }
    }
    auto color_exp_bias_scale =
        rex::memory::Reinterpret<float>(int32_t(0x3F800000 + (color_exp_bias << 23)));
    dirty |= system_constants_.color_exp_bias[i] != color_exp_bias_scale;
    system_constants_.color_exp_bias[i] = color_exp_bias_scale;
    if (edram_rov_used) {
      dirty |= system_constants_.edram_rt_keep_mask[i][0] != rt_keep_masks[i][0];
      system_constants_.edram_rt_keep_mask[i][0] = rt_keep_masks[i][0];
      dirty |= system_constants_.edram_rt_keep_mask[i][1] != rt_keep_masks[i][1];
      system_constants_.edram_rt_keep_mask[i][1] = rt_keep_masks[i][1];
      if (rt_keep_masks[i][0] != UINT32_MAX || rt_keep_masks[i][1] != UINT32_MAX) {
        uint32_t rt_base_dwords_scaled = color_info.color_base * edram_tile_dwords_scaled;
        dirty |= system_constants_.edram_rt_base_dwords_scaled[i] != rt_base_dwords_scaled;
        system_constants_.edram_rt_base_dwords_scaled[i] = rt_base_dwords_scaled;
        uint32_t format_flags = RenderTargetCache::AddPSIColorFormatFlags(color_info.color_format);
        dirty |= system_constants_.edram_rt_format_flags[i] != format_flags;
        system_constants_.edram_rt_format_flags[i] = format_flags;
        // Can't do float comparisons here because NaNs would result in always
        // setting the dirty flag.
        dirty |=
            std::memcmp(system_constants_.edram_rt_clamp[i], rt_clamp[i], 4 * sizeof(float)) != 0;
        std::memcpy(system_constants_.edram_rt_clamp[i], rt_clamp[i], 4 * sizeof(float));
        uint32_t blend_factors_ops =
            regs[reg::RB_BLENDCONTROL::rt_register_indices[i]] & 0x1FFF1FFF;
        dirty |= system_constants_.edram_rt_blend_factors_ops[i] != blend_factors_ops;
        system_constants_.edram_rt_blend_factors_ops[i] = blend_factors_ops;
      }
    }
  }

  if (edram_rov_used) {
    uint32_t depth_base_dwords_scaled = rb_depth_info.depth_base * edram_tile_dwords_scaled;
    dirty |= system_constants_.edram_depth_base_dwords_scaled != depth_base_dwords_scaled;
    system_constants_.edram_depth_base_dwords_scaled = depth_base_dwords_scaled;

    // For non-polygons, front polygon offset is used, and it's enabled if
    // POLY_OFFSET_PARA_ENABLED is set, for polygons, separate front and back
    // are used.
    float poly_offset_front_scale = 0.0f, poly_offset_front_offset = 0.0f;
    float poly_offset_back_scale = 0.0f, poly_offset_back_offset = 0.0f;
    if (primitive_polygonal) {
      if (pa_su_sc_mode_cntl.poly_offset_front_enable) {
        poly_offset_front_scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
      }
      if (pa_su_sc_mode_cntl.poly_offset_back_enable) {
        poly_offset_back_scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_SCALE);
        poly_offset_back_offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_BACK_OFFSET);
      }
    } else {
      if (pa_su_sc_mode_cntl.poly_offset_para_enable) {
        poly_offset_front_scale = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_SCALE);
        poly_offset_front_offset = regs.Get<float>(XE_GPU_REG_PA_SU_POLY_OFFSET_FRONT_OFFSET);
        poly_offset_back_scale = poly_offset_front_scale;
        poly_offset_back_offset = poly_offset_front_offset;
      }
    }
    // With non-square resolution scaling, make sure the worst-case impact is
    // reverted (slope only along the scaled axis), thus max. More bias is
    // better than less bias, because less bias means Z fighting with the
    // background is more likely.
    float poly_offset_scale_factor = xenos::kPolygonOffsetScaleSubpixelUnit *
                                     std::max(draw_resolution_scale_x, draw_resolution_scale_y);
    poly_offset_front_scale *= poly_offset_scale_factor;
    poly_offset_back_scale *= poly_offset_scale_factor;
    dirty |= system_constants_.edram_poly_offset_front_scale != poly_offset_front_scale;
    system_constants_.edram_poly_offset_front_scale = poly_offset_front_scale;
    dirty |= system_constants_.edram_poly_offset_front_offset != poly_offset_front_offset;
    system_constants_.edram_poly_offset_front_offset = poly_offset_front_offset;
    dirty |= system_constants_.edram_poly_offset_back_scale != poly_offset_back_scale;
    system_constants_.edram_poly_offset_back_scale = poly_offset_back_scale;
    dirty |= system_constants_.edram_poly_offset_back_offset != poly_offset_back_offset;
    system_constants_.edram_poly_offset_back_offset = poly_offset_back_offset;

    if (depth_stencil_enabled && normalized_depth_control.stencil_enable) {
      dirty |= system_constants_.edram_stencil_front_reference != rb_stencilrefmask.stencilref;
      system_constants_.edram_stencil_front_reference = rb_stencilrefmask.stencilref;
      dirty |= system_constants_.edram_stencil_front_read_mask != rb_stencilrefmask.stencilmask;
      system_constants_.edram_stencil_front_read_mask = rb_stencilrefmask.stencilmask;
      dirty |=
          system_constants_.edram_stencil_front_write_mask != rb_stencilrefmask.stencilwritemask;
      system_constants_.edram_stencil_front_write_mask = rb_stencilrefmask.stencilwritemask;
      uint32_t stencil_func_ops = (normalized_depth_control.value >> 8) & ((1 << 12) - 1);
      dirty |= system_constants_.edram_stencil_front_func_ops != stencil_func_ops;
      system_constants_.edram_stencil_front_func_ops = stencil_func_ops;

      if (primitive_polygonal && normalized_depth_control.backface_enable) {
        dirty |= system_constants_.edram_stencil_back_reference != rb_stencilrefmask_bf.stencilref;
        system_constants_.edram_stencil_back_reference = rb_stencilrefmask_bf.stencilref;
        dirty |= system_constants_.edram_stencil_back_read_mask != rb_stencilrefmask_bf.stencilmask;
        system_constants_.edram_stencil_back_read_mask = rb_stencilrefmask_bf.stencilmask;
        dirty |= system_constants_.edram_stencil_back_write_mask !=
                 rb_stencilrefmask_bf.stencilwritemask;
        system_constants_.edram_stencil_back_write_mask = rb_stencilrefmask_bf.stencilwritemask;
        uint32_t stencil_func_ops_bf = (normalized_depth_control.value >> 20) & ((1 << 12) - 1);
        dirty |= system_constants_.edram_stencil_back_func_ops != stencil_func_ops_bf;
        system_constants_.edram_stencil_back_func_ops = stencil_func_ops_bf;
      } else {
        dirty |= std::memcmp(system_constants_.edram_stencil_back,
                             system_constants_.edram_stencil_front, 4 * sizeof(uint32_t)) != 0;
        std::memcpy(system_constants_.edram_stencil_back, system_constants_.edram_stencil_front,
                    4 * sizeof(uint32_t));
      }
    }

    dirty |= system_constants_.edram_blend_constant[0] != regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);
    system_constants_.edram_blend_constant[0] = regs.Get<float>(XE_GPU_REG_RB_BLEND_RED);
    dirty |=
        system_constants_.edram_blend_constant[1] != regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
    system_constants_.edram_blend_constant[1] = regs.Get<float>(XE_GPU_REG_RB_BLEND_GREEN);
    dirty |= system_constants_.edram_blend_constant[2] != regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
    system_constants_.edram_blend_constant[2] = regs.Get<float>(XE_GPU_REG_RB_BLEND_BLUE);
    dirty |=
        system_constants_.edram_blend_constant[3] != regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
    system_constants_.edram_blend_constant[3] = regs.Get<float>(XE_GPU_REG_RB_BLEND_ALPHA);
  }

  cbuffer_binding_system_.up_to_date &= !dirty;
}

D3D12TextureCache::SamplerParameters D3D12CommandProcessor::GetSamplerParametersMemo(
    const D3D12Shader::SamplerBinding& binding, SamplerMemoSlot& slot) {
  if (!fetch_identity_cache_) {
    return texture_cache_->GetSamplerParameters(binding);
  }
  // M11-016: the parameters are a pure function of the 6 fetch dwords, the
  // binding's filter overrides and anisotropic_override.
  const FetchDwords dwords = LoadFetchDwords(
      &register_file_->values[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0 + 6 * binding.fetch_constant]);
  const uint32_t binding_word = PackSamplerBindingWord(
      binding.fetch_constant, uint32_t(binding.mag_filter), uint32_t(binding.min_filter),
      uint32_t(binding.mip_filter), uint32_t(binding.aniso_filter));
  const int32_t anisotropic_override = REXCVAR_GET(anisotropic_override);
  if (slot.Matches(dwords, binding_word, anisotropic_override)) {
    ++fetch_identity_counters_.smp_memo_hit;
    D3D12TextureCache::SamplerParameters parameters;
    parameters.value = slot.result;
    return parameters;
  }
  ++fetch_identity_counters_.smp_memo_miss;
  const D3D12TextureCache::SamplerParameters parameters =
      texture_cache_->GetSamplerParameters(binding);
  slot.Store(dwords, binding_word, anisotropic_override, parameters.value);
  return parameters;
}

bool D3D12CommandProcessor::UpdateBindings(const D3D12Shader* vertex_shader,
                                           const D3D12Shader* pixel_shader,
                                           ID3D12RootSignature* root_signature,
                                           bool shared_memory_is_uav) {
  const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
  ID3D12Device* device = provider.GetDevice();
  const RegisterFile& regs = *register_file_;

#if XE_GPU_FINE_GRAINED_DRAW_SCOPES
  SCOPE_profile_cpu_f("gpu");
#endif  // XE_GPU_FINE_GRAINED_DRAW_SCOPES

  // Set the new root signature.
  if (current_graphics_root_signature_ != root_signature) {
    current_graphics_root_signature_ = root_signature;
    if (!bindless_resources_used_) {
      GetRootBindfulExtraParameterIndices(vertex_shader, pixel_shader,
                                          current_graphics_root_bindful_extras_);
    }
    // Changing the root signature invalidates all bindings.
    current_graphics_root_up_to_date_ = 0;
    deferred_command_list_.D3DSetGraphicsRootSignature(root_signature);
  }

  // Select the root parameter indices depending on the used binding model.
  uint32_t root_parameter_fetch_constants = bindless_resources_used_
                                                ? kRootParameter_Bindless_FetchConstants
                                                : kRootParameter_Bindful_FetchConstants;
  uint32_t root_parameter_float_constants_vertex =
      bindless_resources_used_ ? kRootParameter_Bindless_FloatConstantsVertex
                               : kRootParameter_Bindful_FloatConstantsVertex;
  uint32_t root_parameter_float_constants_pixel = bindless_resources_used_
                                                      ? kRootParameter_Bindless_FloatConstantsPixel
                                                      : kRootParameter_Bindful_FloatConstantsPixel;
  uint32_t root_parameter_system_constants = bindless_resources_used_
                                                 ? kRootParameter_Bindless_SystemConstants
                                                 : kRootParameter_Bindful_SystemConstants;
  uint32_t root_parameter_bool_loop_constants = bindless_resources_used_
                                                    ? kRootParameter_Bindless_BoolLoopConstants
                                                    : kRootParameter_Bindful_BoolLoopConstants;
  uint32_t root_parameter_shared_memory_and_bindful_edram =
      bindless_resources_used_ ? kRootParameter_Bindless_SharedMemory
                               : kRootParameter_Bindful_SharedMemoryAndEdram;

  //
  // Update root constant buffers that are common for bindful and bindless.
  //

  // These are the constant base addresses/ranges for shaders.
  // We have these hardcoded right now cause nothing seems to differ on the Xbox
  // 360 (however, OpenGL ES on Adreno 200 on Android has different ranges).
  assert_true(regs[XE_GPU_REG_SQ_VS_CONST] == 0x000FF000 ||
              regs[XE_GPU_REG_SQ_VS_CONST] == 0x00000000);
  assert_true(regs[XE_GPU_REG_SQ_PS_CONST] == 0x000FF100 ||
              regs[XE_GPU_REG_SQ_PS_CONST] == 0x00000000);
  // Check if the float constant layout is still the same and get the counts.
  const Shader::ConstantRegisterMap& float_constant_map_vertex =
      vertex_shader->constant_register_map();
  uint32_t float_constant_count_vertex = float_constant_map_vertex.float_count;
  for (uint32_t i = 0; i < 4; ++i) {
    if (current_float_constant_map_vertex_[i] != float_constant_map_vertex.float_bitmap[i]) {
      current_float_constant_map_vertex_[i] = float_constant_map_vertex.float_bitmap[i];
      // If no float constants at all, we can reuse any buffer for them, so not
      // invalidating.
      if (float_constant_count_vertex) {
        cbuffer_binding_float_vertex_.up_to_date = false;
        cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kFloatVertex));
      }
    }
  }
  uint32_t float_constant_count_pixel = 0;
  if (pixel_shader != nullptr) {
    const Shader::ConstantRegisterMap& float_constant_map_pixel =
        pixel_shader->constant_register_map();
    float_constant_count_pixel = float_constant_map_pixel.float_count;
    for (uint32_t i = 0; i < 4; ++i) {
      if (current_float_constant_map_pixel_[i] != float_constant_map_pixel.float_bitmap[i]) {
        current_float_constant_map_pixel_[i] = float_constant_map_pixel.float_bitmap[i];
        if (float_constant_count_pixel) {
          cbuffer_binding_float_pixel_.up_to_date = false;
          cb_skip_verifier_->MarkStale(CbKindBit(CbKind::kFloatPixel));
        }
      }
    }
  } else {
    std::memset(current_float_constant_map_pixel_, 0, sizeof(current_float_constant_map_pixel_));
  }

  // Write the constant buffer data.
  // M11 l117 L1 (d3d12_cb_reuse, d3d12_cb_reuse_verify; util/cp_l117_levers.h):
  // an out-of-date buffer may reuse an upload of this frame. The root CBV is
  // set again only if the reused address differs from the bound one.
  const bool cb_l117 = l117_options_.cb_reuse || l117_options_.cb_reuse_verify;
  auto cb_l117_rebind = [this](ConstantBufferBinding& binding, uint64_t address,
                               uint32_t root_parameter) {
    if (binding.address != address) {
      binding.address = address;
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter);
    } else if (current_graphics_root_up_to_date_ & (1u << root_parameter)) {
      // The bound root CBV already points at these bytes: no set at all.
      ++l117_counters_.cb_root_sets_saved;
    }
  };
  if (!cbuffer_binding_system_.up_to_date) {
    uint64_t cb_hash = 0;
    uint64_t cb_address = 0;
    if (cb_l117 && CbL117TryReuse(CbL117Kind::kSystem, &system_constants_,
                                  uint32_t(sizeof(system_constants_)), &cb_hash, &cb_address)) {
      cb_l117_rebind(cbuffer_binding_system_, cb_address, root_parameter_system_constants);
    } else {
      uint8_t* system_constants = constant_buffer_pool_->Request(
          frame_current_, sizeof(system_constants_), D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
          nullptr, nullptr, &cbuffer_binding_system_.address);
      if (system_constants == nullptr) {
        return false;
      }
      std::memcpy(system_constants, &system_constants_, sizeof(system_constants_));
      if (cb_l117) {
        CbL117StoreUpload(CbL117Kind::kSystem, &system_constants_,
                          uint32_t(sizeof(system_constants_)), cb_hash,
                          cbuffer_binding_system_.address);
      }
      ++packet_counters_.cb_uploads;
      packet_counters_.cb_upload_bytes += sizeof(system_constants_);
      ++l117_counters_.cb_uploads[size_t(CbL117Kind::kSystem)];
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter_system_constants);
    }
    cbuffer_binding_system_.up_to_date = true;
  }
  // Packs the float constants of a map into cb_pack_scratch_ (L1 only);
  // returns the byte count.
  auto cb_l117_pack_floats = [this, &regs](const Shader::ConstantRegisterMap& map,
                                           uint32_t first_register) -> uint32_t {
    uint8_t* out = cb_pack_scratch_.data();
    uint32_t size = 0;
    for (uint32_t i = 0; i < 4; ++i) {
      uint64_t entry = map.float_bitmap[i];
      uint32_t index;
      while (rex::bit_scan_forward(entry, &index)) {
        entry &= ~(1ull << index);
        std::memcpy(out + size, &regs[first_register + (i << 8) + (index << 2)], 4 * sizeof(float));
        size += 4 * sizeof(float);
      }
    }
    return size;
  };
  if (!cbuffer_binding_float_vertex_.up_to_date) {
    // M11 l117 L1: a float map without constants gets a placeholder buffer
    // (never reused: its bytes are not defined).
    uint32_t cb_size = 0;
    uint64_t cb_hash = 0;
    uint64_t cb_address = 0;
    bool cb_reused = false;
    if (cb_l117) {
      if (float_constant_count_vertex) {
        cb_size = cb_l117_pack_floats(float_constant_map_vertex, XE_GPU_REG_SHADER_CONSTANT_000_X);
        cb_reused = CbL117TryReuse(CbL117Kind::kFloatVertex, cb_pack_scratch_.data(), cb_size,
                                   &cb_hash, &cb_address);
      } else {
        ++l117_counters_.cb_considered[size_t(CbL117Kind::kFloatVertex)];
        ++l117_counters_.cb_refuse[size_t(CbL117Refuse::kEmpty)];
      }
    }
    if (cb_reused) {
      cb_l117_rebind(cbuffer_binding_float_vertex_, cb_address,
                     root_parameter_float_constants_vertex);
    } else {
      // Even if the shader doesn't need any float constants, a valid binding
      // must still be provided, so if the first draw in the frame with the
      // current root signature doesn't have float constants at all, still
      // allocate an empty buffer.
      uint8_t* float_constants = constant_buffer_pool_->Request(
          frame_current_, sizeof(float) * 4 * std::max(float_constant_count_vertex, uint32_t(1)),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_float_vertex_.address);
      if (float_constants == nullptr) {
        return false;
      }
      if (cb_size) {
        std::memcpy(float_constants, cb_pack_scratch_.data(), cb_size);
        CbL117StoreUpload(CbL117Kind::kFloatVertex, cb_pack_scratch_.data(), cb_size, cb_hash,
                          cbuffer_binding_float_vertex_.address);
      } else {
        for (uint32_t i = 0; i < 4; ++i) {
          uint64_t float_constant_map_entry = float_constant_map_vertex.float_bitmap[i];
          uint32_t float_constant_index;
          while (rex::bit_scan_forward(float_constant_map_entry, &float_constant_index)) {
            float_constant_map_entry &= ~(1ull << float_constant_index);
            std::memcpy(
                float_constants,
                &regs[XE_GPU_REG_SHADER_CONSTANT_000_X + (i << 8) + (float_constant_index << 2)],
                4 * sizeof(float));
            float_constants += 4 * sizeof(float);
          }
        }
      }
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter_float_constants_vertex);
      ++packet_counters_.cb_uploads;
      packet_counters_.cb_upload_bytes +=
          sizeof(float) * 4 * std::max(float_constant_count_vertex, uint32_t(1));
      ++l117_counters_.cb_uploads[size_t(CbL117Kind::kFloatVertex)];
    }
    if (reg_skip_verify_) {
      // M11 l100: an upload the skip would have avoided must repeat the bytes.
      const size_t size = GatherFloatConstantsForVerify(float_constant_map_vertex,
                                                        XE_GPU_REG_SHADER_CONSTANT_000_X);
      NoteConstantUpload(CbKind::kFloatVertex,
                         cb_skip_verifier_->OnUploadClassified(CbKind::kFloatVertex,
                                                               cb_verify_scratch_.data(), size),
                         l100_counters_);
    }
    cbuffer_binding_float_vertex_.up_to_date = true;
  }
  if (!cbuffer_binding_float_pixel_.up_to_date) {
    uint32_t cb_size = 0;
    uint64_t cb_hash = 0;
    uint64_t cb_address = 0;
    bool cb_reused = false;
    if (cb_l117) {
      if (pixel_shader != nullptr && float_constant_count_pixel) {
        cb_size = cb_l117_pack_floats(pixel_shader->constant_register_map(),
                                      XE_GPU_REG_SHADER_CONSTANT_256_X);
        cb_reused = CbL117TryReuse(CbL117Kind::kFloatPixel, cb_pack_scratch_.data(), cb_size,
                                   &cb_hash, &cb_address);
      } else {
        ++l117_counters_.cb_considered[size_t(CbL117Kind::kFloatPixel)];
        ++l117_counters_.cb_refuse[size_t(CbL117Refuse::kEmpty)];
      }
    }
    if (cb_reused) {
      cb_l117_rebind(cbuffer_binding_float_pixel_, cb_address,
                     root_parameter_float_constants_pixel);
    } else {
      uint8_t* float_constants = constant_buffer_pool_->Request(
          frame_current_, sizeof(float) * 4 * std::max(float_constant_count_pixel, uint32_t(1)),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_float_pixel_.address);
      if (float_constants == nullptr) {
        return false;
      }
      if (cb_size) {
        std::memcpy(float_constants, cb_pack_scratch_.data(), cb_size);
        CbL117StoreUpload(CbL117Kind::kFloatPixel, cb_pack_scratch_.data(), cb_size, cb_hash,
                          cbuffer_binding_float_pixel_.address);
      } else if (pixel_shader != nullptr) {
        const Shader::ConstantRegisterMap& float_constant_map_pixel =
            pixel_shader->constant_register_map();
        for (uint32_t i = 0; i < 4; ++i) {
          uint64_t float_constant_map_entry = float_constant_map_pixel.float_bitmap[i];
          uint32_t float_constant_index;
          while (rex::bit_scan_forward(float_constant_map_entry, &float_constant_index)) {
            float_constant_map_entry &= ~(1ull << float_constant_index);
            std::memcpy(
                float_constants,
                &regs[XE_GPU_REG_SHADER_CONSTANT_256_X + (i << 8) + (float_constant_index << 2)],
                4 * sizeof(float));
            float_constants += 4 * sizeof(float);
          }
        }
      }
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter_float_constants_pixel);
      ++packet_counters_.cb_uploads;
      packet_counters_.cb_upload_bytes +=
          sizeof(float) * 4 * std::max(float_constant_count_pixel, uint32_t(1));
      ++l117_counters_.cb_uploads[size_t(CbL117Kind::kFloatPixel)];
    }
    if (reg_skip_verify_) {
      const size_t size = pixel_shader != nullptr
                              ? GatherFloatConstantsForVerify(pixel_shader->constant_register_map(),
                                                              XE_GPU_REG_SHADER_CONSTANT_256_X)
                              : 0;
      NoteConstantUpload(CbKind::kFloatPixel,
                         cb_skip_verifier_->OnUploadClassified(CbKind::kFloatPixel,
                                                               cb_verify_scratch_.data(), size),
                         l100_counters_);
    }
    cbuffer_binding_float_pixel_.up_to_date = true;
  }
  if (!cbuffer_binding_bool_loop_.up_to_date) {
    constexpr uint32_t kBoolLoopConstantsSize = (8 + 32) * sizeof(uint32_t);
    const uint32_t* bool_loop_source = &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031];
    uint64_t cb_hash = 0;
    uint64_t cb_address = 0;
    if (cb_l117 && CbL117TryReuse(CbL117Kind::kBoolLoop, bool_loop_source, kBoolLoopConstantsSize,
                                  &cb_hash, &cb_address)) {
      cb_l117_rebind(cbuffer_binding_bool_loop_, cb_address, root_parameter_bool_loop_constants);
    } else {
      uint8_t* bool_loop_constants = constant_buffer_pool_->Request(
          frame_current_, kBoolLoopConstantsSize, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
          nullptr, nullptr, &cbuffer_binding_bool_loop_.address);
      if (bool_loop_constants == nullptr) {
        return false;
      }
      std::memcpy(bool_loop_constants, bool_loop_source, kBoolLoopConstantsSize);
      if (cb_l117) {
        CbL117StoreUpload(CbL117Kind::kBoolLoop, bool_loop_source, kBoolLoopConstantsSize, cb_hash,
                          cbuffer_binding_bool_loop_.address);
      }
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter_bool_loop_constants);
      ++packet_counters_.cb_uploads;
      packet_counters_.cb_upload_bytes += kBoolLoopConstantsSize;
      ++l117_counters_.cb_uploads[size_t(CbL117Kind::kBoolLoop)];
    }
    if (reg_skip_verify_) {
      NoteConstantUpload(CbKind::kBoolLoop,
                         cb_skip_verifier_->OnUploadClassified(
                             CbKind::kBoolLoop, &regs[XE_GPU_REG_SHADER_CONSTANT_BOOL_000_031],
                             kBoolLoopConstantsSize),
                         l100_counters_);
    }
    cbuffer_binding_bool_loop_.up_to_date = true;
  }
  if (!cbuffer_binding_fetch_.up_to_date) {
    constexpr uint32_t kFetchConstantsSize = 32 * 6 * sizeof(uint32_t);
    const uint32_t* fetch_source = &regs[XE_GPU_REG_SHADER_CONSTANT_FETCH_00_0];
    // M11 l117 L1: the shaders read the fetch constant buffer only through
    // vertex fetches; the bound buffer stays valid for a draw none of whose
    // vertex fetch slots changed since its upload in this frame. The buffer
    // stays out of date, so every later draw checks again.
    bool fetch_reused = false;
    bool fetch_track_upload = false;
    if (cb_l117) {
      ++l117_counters_.cb_considered[size_t(CbL117Kind::kFetch)];
      const VfetchMask used = VfetchMaskFromBitmaps(
          vertex_shader->constant_register_map().vertex_fetch_bitmap,
          pixel_shader != nullptr ? pixel_shader->constant_register_map().vertex_fetch_bitmap
                                  : nullptr);
      CbL117Refuse refuse = CbL117Refuse::kNew;
      if (fetch_cb_tracker_.Decide(used, frame_current_, &refuse) == CbMemoResult::kHit) {
        ++l117_counters_.cb_would[size_t(CbL117Kind::kFetch)];
        if (l117_options_.cb_reuse_verify) {
          ++l117_counters_.cb_verified[size_t(CbL117Kind::kFetch)];
          if (!UsedVfetchDwordsEqual(fetch_source, fetch_cb_shadow_.data(), used)) {
            ++l117_counters_.cb_mismatch[size_t(CbL117Kind::kFetch)];
          }
        } else {
          ++l117_counters_.cb_reused[size_t(CbL117Kind::kFetch)];
          fetch_reused = true;
          if (current_graphics_root_up_to_date_ & (1u << root_parameter_fetch_constants)) {
            ++l117_counters_.cb_root_sets_saved;
          }
        }
      } else {
        ++l117_counters_.cb_refuse[size_t(refuse)];
        fetch_track_upload = true;
      }
    }
    if (!fetch_reused) {
      uint8_t* fetch_constants = constant_buffer_pool_->Request(
          frame_current_, kFetchConstantsSize, D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT,
          nullptr, nullptr, &cbuffer_binding_fetch_.address);
      if (fetch_constants == nullptr) {
        return false;
      }
      std::memcpy(fetch_constants, fetch_source, kFetchConstantsSize);
      if (fetch_track_upload) {
        // The buffer the lever binds (or would bind) from now on.
        fetch_cb_tracker_.OnUpload(frame_current_);
        if (l117_options_.cb_reuse_verify) {
          std::memcpy(fetch_cb_shadow_.data(), fetch_source, kFetchConstantsSize);
        }
      }
      cbuffer_binding_fetch_.up_to_date = true;
      current_graphics_root_up_to_date_ &= ~(1u << root_parameter_fetch_constants);
      ++packet_counters_.cb_uploads;
      packet_counters_.cb_upload_bytes += kFetchConstantsSize;
      ++l117_counters_.cb_uploads[size_t(CbL117Kind::kFetch)];
    }
  }

  //
  // Update descriptors.
  //

  if (!current_shared_memory_binding_is_uav_.has_value() ||
      current_shared_memory_binding_is_uav_.value() != shared_memory_is_uav) {
    current_shared_memory_binding_is_uav_ = shared_memory_is_uav;
    current_graphics_root_up_to_date_ &= ~(1u << root_parameter_shared_memory_and_bindful_edram);
  }

  // Get textures and samplers used by the vertex shader, check if the last used
  // samplers are compatible and update them.
  size_t texture_layout_uid_vertex = vertex_shader->GetTextureBindingLayoutUserUID();
  size_t sampler_layout_uid_vertex = vertex_shader->GetSamplerBindingLayoutUserUID();
  const std::vector<D3D12Shader::TextureBinding>& textures_vertex =
      vertex_shader->GetTextureBindingsAfterTranslation();
  const std::vector<D3D12Shader::SamplerBinding>& samplers_vertex =
      vertex_shader->GetSamplerBindingsAfterTranslation();
  size_t texture_count_vertex = textures_vertex.size();
  size_t sampler_count_vertex = samplers_vertex.size();
  if (sampler_count_vertex) {
    if (current_sampler_layout_uid_vertex_ != sampler_layout_uid_vertex) {
      current_sampler_layout_uid_vertex_ = sampler_layout_uid_vertex;
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
      bindful_samplers_written_vertex_ = false;
    }
    current_samplers_vertex_.resize(
        std::max(current_samplers_vertex_.size(), sampler_count_vertex));
    sampler_memo_vertex_.resize(current_samplers_vertex_.size());
    for (size_t i = 0; i < sampler_count_vertex; ++i) {
      D3D12TextureCache::SamplerParameters parameters =
          GetSamplerParametersMemo(samplers_vertex[i], sampler_memo_vertex_[i]);
      if (current_samplers_vertex_[i] != parameters) {
        cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
        bindful_samplers_written_vertex_ = false;
        current_samplers_vertex_[i] = parameters;
      }
    }
  }

  // Get textures and samplers used by the pixel shader, check if the last used
  // samplers are compatible and update them.
  size_t texture_layout_uid_pixel, sampler_layout_uid_pixel;
  const std::vector<D3D12Shader::TextureBinding>* textures_pixel;
  const std::vector<D3D12Shader::SamplerBinding>* samplers_pixel;
  size_t texture_count_pixel, sampler_count_pixel;
  if (pixel_shader != nullptr) {
    texture_layout_uid_pixel = pixel_shader->GetTextureBindingLayoutUserUID();
    sampler_layout_uid_pixel = pixel_shader->GetSamplerBindingLayoutUserUID();
    textures_pixel = &pixel_shader->GetTextureBindingsAfterTranslation();
    texture_count_pixel = textures_pixel->size();
    samplers_pixel = &pixel_shader->GetSamplerBindingsAfterTranslation();
    sampler_count_pixel = samplers_pixel->size();
    if (sampler_count_pixel) {
      if (current_sampler_layout_uid_pixel_ != sampler_layout_uid_pixel) {
        current_sampler_layout_uid_pixel_ = sampler_layout_uid_pixel;
        cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
        bindful_samplers_written_pixel_ = false;
      }
      current_samplers_pixel_.resize(
          std::max(current_samplers_pixel_.size(), size_t(sampler_count_pixel)));
      sampler_memo_pixel_.resize(current_samplers_pixel_.size());
      for (uint32_t i = 0; i < sampler_count_pixel; ++i) {
        D3D12TextureCache::SamplerParameters parameters =
            GetSamplerParametersMemo((*samplers_pixel)[i], sampler_memo_pixel_[i]);
        if (current_samplers_pixel_[i] != parameters) {
          current_samplers_pixel_[i] = parameters;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          bindful_samplers_written_pixel_ = false;
        }
      }
    }
  } else {
    texture_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    sampler_layout_uid_pixel = PipelineCache::kLayoutUIDEmpty;
    textures_pixel = nullptr;
    texture_count_pixel = 0;
    samplers_pixel = nullptr;
    sampler_count_pixel = 0;
  }

  assert_true(sampler_count_vertex + sampler_count_pixel <= kSamplerHeapSize);

  if (bindless_resources_used_) {
    //
    // Bindless descriptors path.
    //

    // Check if need to write new descriptor indices.
    // Samplers have already been checked.
    if (texture_count_vertex && cbuffer_binding_descriptor_indices_vertex_.up_to_date &&
        (current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
         !texture_cache_->AreActiveTextureSRVKeysUpToDate(current_texture_srv_keys_vertex_.data(),
                                                          textures_vertex.data(),
                                                          texture_count_vertex))) {
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
    }
    if (texture_count_pixel && cbuffer_binding_descriptor_indices_pixel_.up_to_date &&
        (current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
         !texture_cache_->AreActiveTextureSRVKeysUpToDate(current_texture_srv_keys_pixel_.data(),
                                                          textures_pixel->data(),
                                                          texture_count_pixel))) {
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
    }

    // Get sampler descriptor indices, write new samplers, and handle sampler
    // heap overflow if it happens.
    if ((sampler_count_vertex && !cbuffer_binding_descriptor_indices_vertex_.up_to_date) ||
        (sampler_count_pixel && !cbuffer_binding_descriptor_indices_pixel_.up_to_date)) {
      for (uint32_t i = 0; i < 2; ++i) {
        if (i) {
          // Overflow happened - invalidate sampler bindings because their
          // descriptor indices can't be used anymore (and even if heap creation
          // fails, because current_sampler_bindless_indices_#_ are in an
          // undefined state now) and switch to a new sampler heap.
          cbuffer_binding_descriptor_indices_vertex_.up_to_date = false;
          cbuffer_binding_descriptor_indices_pixel_.up_to_date = false;
          ID3D12DescriptorHeap* sampler_heap_new;
          if (!sampler_bindless_heaps_overflowed_.empty() &&
              sampler_bindless_heaps_overflowed_.front().second <= submission_completed_) {
            sampler_heap_new = sampler_bindless_heaps_overflowed_.front().first;
            sampler_bindless_heaps_overflowed_.pop_front();
          } else {
            D3D12_DESCRIPTOR_HEAP_DESC sampler_heap_new_desc;
            sampler_heap_new_desc.Type = D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
            sampler_heap_new_desc.NumDescriptors = kSamplerHeapSize;
            sampler_heap_new_desc.Flags = D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE;
            sampler_heap_new_desc.NodeMask = 0;
            if (FAILED(device->CreateDescriptorHeap(&sampler_heap_new_desc,
                                                    IID_PPV_ARGS(&sampler_heap_new)))) {
              REXGPU_ERROR(
                  "Failed to create a new bindless sampler descriptor heap "
                  "after an overflow of the previous one");
              return false;
            }
          }
          // Only change the heap if a new heap was created successfully, not to
          // leave the values in an undefined state in case CreateDescriptorHeap
          // has failed.
          sampler_bindless_heaps_overflowed_.push_back(
              std::make_pair(sampler_bindless_heap_current_, submission_current_));
          sampler_bindless_heap_current_ = sampler_heap_new;
          sampler_bindless_heap_cpu_start_ =
              sampler_bindless_heap_current_->GetCPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_gpu_start_ =
              sampler_bindless_heap_current_->GetGPUDescriptorHandleForHeapStart();
          sampler_bindless_heap_allocated_ = 0;
          // The only thing the heap is used for now is texture cache samplers -
          // invalidate all of them.
          texture_cache_bindless_sampler_map_.clear();
          deferred_command_list_.SetDescriptorHeaps(view_bindless_heap_,
                                                    sampler_bindless_heap_current_);
          current_graphics_root_up_to_date_ &= ~(1u << kRootParameter_Bindless_SamplerHeap);
        }
        bool samplers_overflowed = false;
        if (sampler_count_vertex && !cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
          current_sampler_bindless_indices_vertex_.resize(std::max(
              current_sampler_bindless_indices_vertex_.size(), size_t(sampler_count_vertex)));
          for (uint32_t j = 0; j < sampler_count_vertex; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters = current_samplers_vertex_[j];
            uint32_t sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(sampler_parameters,
                                           provider.OffsetSamplerDescriptor(
                                               sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_vertex_[j] = sampler_index;
          }
        }
        if (samplers_overflowed) {
          continue;
        }
        if (sampler_count_pixel && !cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
          current_sampler_bindless_indices_pixel_.resize(std::max(
              current_sampler_bindless_indices_pixel_.size(), size_t(sampler_count_pixel)));
          for (uint32_t j = 0; j < sampler_count_pixel; ++j) {
            D3D12TextureCache::SamplerParameters sampler_parameters = current_samplers_pixel_[j];
            uint32_t sampler_index;
            auto it = texture_cache_bindless_sampler_map_.find(sampler_parameters.value);
            if (it != texture_cache_bindless_sampler_map_.end()) {
              sampler_index = it->second;
            } else {
              if (sampler_bindless_heap_allocated_ >= kSamplerHeapSize) {
                samplers_overflowed = true;
                break;
              }
              sampler_index = sampler_bindless_heap_allocated_++;
              texture_cache_->WriteSampler(sampler_parameters,
                                           provider.OffsetSamplerDescriptor(
                                               sampler_bindless_heap_cpu_start_, sampler_index));
              texture_cache_bindless_sampler_map_.emplace(sampler_parameters.value, sampler_index);
            }
            current_sampler_bindless_indices_pixel_[j] = sampler_index;
          }
        }
        if (!samplers_overflowed) {
          break;
        }
      }
    }

    if (!cbuffer_binding_descriptor_indices_vertex_.up_to_date) {
      // M11 l96 draw identity: texture / sampler bindings rewritten.
      if (texture_count_vertex || sampler_count_vertex) {
        draw_identity_.bindings_written = true;
      }
      uint32_t* descriptor_indices = reinterpret_cast<uint32_t*>(constant_buffer_pool_->Request(
          frame_current_,
          std::max(texture_count_vertex + sampler_count_vertex, size_t(1)) * sizeof(uint32_t),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_descriptor_indices_vertex_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_vertex; ++i) {
        const D3D12Shader::TextureBinding& texture = textures_vertex[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            uint32_t(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
      if (texture_count_vertex) {
        current_texture_srv_keys_vertex_.resize(
            std::max(current_texture_srv_keys_vertex_.size(), size_t(texture_count_vertex)));
        texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_vertex_.data(),
                                                  textures_vertex.data(), texture_count_vertex);
      }
      // Current samplers have already been updated.
      for (size_t i = 0; i < sampler_count_vertex; ++i) {
        descriptor_indices[samplers_vertex[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_vertex_[i];
      }
      cbuffer_binding_descriptor_indices_vertex_.up_to_date = true;
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameter_Bindless_DescriptorIndicesVertex);
    }

    if (!cbuffer_binding_descriptor_indices_pixel_.up_to_date) {
      // M11 l96 draw identity: texture / sampler bindings rewritten.
      if (texture_count_pixel || sampler_count_pixel) {
        draw_identity_.bindings_written = true;
      }
      uint32_t* descriptor_indices = reinterpret_cast<uint32_t*>(constant_buffer_pool_->Request(
          frame_current_,
          std::max(texture_count_pixel + sampler_count_pixel, size_t(1)) * sizeof(uint32_t),
          D3D12_CONSTANT_BUFFER_DATA_PLACEMENT_ALIGNMENT, nullptr, nullptr,
          &cbuffer_binding_descriptor_indices_pixel_.address));
      if (!descriptor_indices) {
        return false;
      }
      for (size_t i = 0; i < texture_count_pixel; ++i) {
        const D3D12Shader::TextureBinding& texture = (*textures_pixel)[i];
        descriptor_indices[texture.bindless_descriptor_index] =
            texture_cache_->GetActiveTextureBindlessSRVIndex(texture) -
            uint32_t(SystemBindlessView::kUnboundedSRVsStart);
      }
      current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
      if (texture_count_pixel) {
        current_texture_srv_keys_pixel_.resize(
            std::max(current_texture_srv_keys_pixel_.size(), size_t(texture_count_pixel)));
        texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_pixel_.data(),
                                                  textures_pixel->data(), texture_count_pixel);
      }
      // Current samplers have already been updated.
      for (size_t i = 0; i < sampler_count_pixel; ++i) {
        descriptor_indices[(*samplers_pixel)[i].bindless_descriptor_index] =
            current_sampler_bindless_indices_pixel_[i];
      }
      cbuffer_binding_descriptor_indices_pixel_.up_to_date = true;
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameter_Bindless_DescriptorIndicesPixel);
    }
  } else {
    //
    // Bindful descriptors path.
    //

    // See what descriptors need to be updated.
    // Samplers have already been checked.
    bool write_textures_vertex =
        texture_count_vertex && (!bindful_textures_written_vertex_ ||
                                 current_texture_layout_uid_vertex_ != texture_layout_uid_vertex ||
                                 !texture_cache_->AreActiveTextureSRVKeysUpToDate(
                                     current_texture_srv_keys_vertex_.data(),
                                     textures_vertex.data(), texture_count_vertex));
    bool write_textures_pixel =
        texture_count_pixel &&
        (!bindful_textures_written_pixel_ ||
         current_texture_layout_uid_pixel_ != texture_layout_uid_pixel ||
         !texture_cache_->AreActiveTextureSRVKeysUpToDate(
             current_texture_srv_keys_pixel_.data(), textures_pixel->data(), texture_count_pixel));
    bool write_samplers_vertex = sampler_count_vertex && !bindful_samplers_written_vertex_;
    bool write_samplers_pixel = sampler_count_pixel && !bindful_samplers_written_pixel_;
    bool edram_rov_used =
        render_target_cache_->GetPath() == RenderTargetCache::Path::kPixelShaderInterlock;

    // Allocate the descriptors.
    size_t view_count_partial_update = 0;
    if (write_textures_vertex) {
      view_count_partial_update += texture_count_vertex;
    }
    if (write_textures_pixel) {
      view_count_partial_update += texture_count_pixel;
    }
    // Shared memory SRV and null UAV + null SRV and shared memory UAV +
    // textures.
    size_t view_count_full_update = 4 + texture_count_vertex + texture_count_pixel;
    if (edram_rov_used) {
      // + EDRAM UAV in two tables (with the shared memory SRV and with the
      // shared memory UAV).
      view_count_full_update += 2;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE view_cpu_handle;
    D3D12_GPU_DESCRIPTOR_HANDLE view_gpu_handle;
    uint32_t descriptor_size_view = provider.GetViewDescriptorSize();
    uint64_t view_heap_index = RequestViewBindfulDescriptors(
        draw_view_bindful_heap_index_, uint32_t(view_count_partial_update),
        uint32_t(view_count_full_update), view_cpu_handle, view_gpu_handle);
    if (view_heap_index == ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      REXGPU_ERROR("Failed to allocate view descriptors");
      return false;
    }
    size_t sampler_count_partial_update = 0;
    if (write_samplers_vertex) {
      sampler_count_partial_update += sampler_count_vertex;
    }
    if (write_samplers_pixel) {
      sampler_count_partial_update += sampler_count_pixel;
    }
    D3D12_CPU_DESCRIPTOR_HANDLE sampler_cpu_handle = {};
    D3D12_GPU_DESCRIPTOR_HANDLE sampler_gpu_handle = {};
    uint32_t descriptor_size_sampler = provider.GetSamplerDescriptorSize();
    uint64_t sampler_heap_index = ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid;
    if (sampler_count_vertex != 0 || sampler_count_pixel != 0) {
      sampler_heap_index = RequestSamplerBindfulDescriptors(
          draw_sampler_bindful_heap_index_, uint32_t(sampler_count_partial_update),
          uint32_t(sampler_count_vertex + sampler_count_pixel), sampler_cpu_handle,
          sampler_gpu_handle);
      if (sampler_heap_index == ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
        REXGPU_ERROR("Failed to allocate sampler descriptors");
        return false;
      }
    }
    if (draw_view_bindful_heap_index_ != view_heap_index) {
      // Need to update all view descriptors.
      write_textures_vertex = texture_count_vertex != 0;
      write_textures_pixel = texture_count_pixel != 0;
      bindful_textures_written_vertex_ = false;
      bindful_textures_written_pixel_ = false;
      // If updating fully, write the shared memory SRV and UAV descriptors and,
      // if needed, the EDRAM descriptor.
      // SRV + null UAV + EDRAM.
      gpu_handle_shared_memory_srv_and_edram_ = view_gpu_handle;
      shared_memory_->WriteRawSRVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      ui::d3d12::util::CreateBufferRawUAV(device, view_cpu_handle, nullptr, 0);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      if (edram_rov_used) {
        render_target_cache_->WriteEdramUintPow2UAVDescriptor(view_cpu_handle, 2);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      // Null SRV + UAV + EDRAM.
      gpu_handle_shared_memory_uav_and_edram_ = view_gpu_handle;
      ui::d3d12::util::CreateBufferRawSRV(device, view_cpu_handle, nullptr, 0);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      shared_memory_->WriteRawUAVDescriptor(view_cpu_handle);
      view_cpu_handle.ptr += descriptor_size_view;
      view_gpu_handle.ptr += descriptor_size_view;
      if (edram_rov_used) {
        render_target_cache_->WriteEdramUintPow2UAVDescriptor(view_cpu_handle, 2);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_graphics_root_up_to_date_ &= ~(1u << kRootParameter_Bindful_SharedMemoryAndEdram);
    }
    if (sampler_heap_index != ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid &&
        draw_sampler_bindful_heap_index_ != sampler_heap_index) {
      write_samplers_vertex = sampler_count_vertex != 0;
      write_samplers_pixel = sampler_count_pixel != 0;
      bindful_samplers_written_vertex_ = false;
      bindful_samplers_written_pixel_ = false;
    }

    // M11 l96 draw identity: texture / sampler bindings rewritten.
    if (write_textures_vertex || write_textures_pixel || write_samplers_vertex ||
        write_samplers_pixel) {
      draw_identity_.bindings_written = true;
    }

    // Write the descriptors.
    if (write_textures_vertex) {
      assert_true(current_graphics_root_bindful_extras_.textures_vertex !=
                  RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_textures_vertex_ = view_gpu_handle;
      for (size_t i = 0; i < texture_count_vertex; ++i) {
        texture_cache_->WriteActiveTextureBindfulSRV(textures_vertex[i], view_cpu_handle);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_texture_layout_uid_vertex_ = texture_layout_uid_vertex;
      current_texture_srv_keys_vertex_.resize(
          std::max(current_texture_srv_keys_vertex_.size(), size_t(texture_count_vertex)));
      texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_vertex_.data(),
                                                textures_vertex.data(), texture_count_vertex);
      bindful_textures_written_vertex_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.textures_vertex);
    }
    if (write_textures_pixel) {
      assert_true(current_graphics_root_bindful_extras_.textures_pixel !=
                  RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_textures_pixel_ = view_gpu_handle;
      for (size_t i = 0; i < texture_count_pixel; ++i) {
        texture_cache_->WriteActiveTextureBindfulSRV((*textures_pixel)[i], view_cpu_handle);
        view_cpu_handle.ptr += descriptor_size_view;
        view_gpu_handle.ptr += descriptor_size_view;
      }
      current_texture_layout_uid_pixel_ = texture_layout_uid_pixel;
      current_texture_srv_keys_pixel_.resize(
          std::max(current_texture_srv_keys_pixel_.size(), size_t(texture_count_pixel)));
      texture_cache_->WriteActiveTextureSRVKeys(current_texture_srv_keys_pixel_.data(),
                                                textures_pixel->data(), texture_count_pixel);
      bindful_textures_written_pixel_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.textures_pixel);
    }
    if (write_samplers_vertex) {
      assert_true(current_graphics_root_bindful_extras_.samplers_vertex !=
                  RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_samplers_vertex_ = sampler_gpu_handle;
      for (size_t i = 0; i < sampler_count_vertex; ++i) {
        texture_cache_->WriteSampler(current_samplers_vertex_[i], sampler_cpu_handle);
        sampler_cpu_handle.ptr += descriptor_size_sampler;
        sampler_gpu_handle.ptr += descriptor_size_sampler;
      }
      // Current samplers have already been updated.
      bindful_samplers_written_vertex_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.samplers_vertex);
    }
    if (write_samplers_pixel) {
      assert_true(current_graphics_root_bindful_extras_.samplers_pixel !=
                  RootBindfulExtraParameterIndices::kUnavailable);
      gpu_handle_samplers_pixel_ = sampler_gpu_handle;
      for (size_t i = 0; i < sampler_count_pixel; ++i) {
        texture_cache_->WriteSampler(current_samplers_pixel_[i], sampler_cpu_handle);
        sampler_cpu_handle.ptr += descriptor_size_sampler;
        sampler_gpu_handle.ptr += descriptor_size_sampler;
      }
      // Current samplers have already been updated.
      bindful_samplers_written_pixel_ = true;
      current_graphics_root_up_to_date_ &=
          ~(1u << current_graphics_root_bindful_extras_.samplers_pixel);
    }

    // Wrote new descriptors on the current page.
    draw_view_bindful_heap_index_ = view_heap_index;
    if (sampler_heap_index != ui::d3d12::D3D12DescriptorHeapPool::kHeapIndexInvalid) {
      draw_sampler_bindful_heap_index_ = sampler_heap_index;
    }
  }

  // Update the root parameters.
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_fetch_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_fetch_constants,
                                                                cbuffer_binding_fetch_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_fetch_constants;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_float_constants_vertex))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_vertex, cbuffer_binding_float_vertex_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_float_constants_vertex;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_float_constants_pixel))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
        root_parameter_float_constants_pixel, cbuffer_binding_float_pixel_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_float_constants_pixel;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_system_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_system_constants,
                                                                cbuffer_binding_system_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_system_constants;
  }
  if (!(current_graphics_root_up_to_date_ & (1u << root_parameter_bool_loop_constants))) {
    deferred_command_list_.D3DSetGraphicsRootConstantBufferView(root_parameter_bool_loop_constants,
                                                                cbuffer_binding_bool_loop_.address);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_bool_loop_constants;
  }
  if (!(current_graphics_root_up_to_date_ &
        (1u << root_parameter_shared_memory_and_bindful_edram))) {
    assert_true(current_shared_memory_binding_is_uav_.has_value());
    D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_shared_memory_and_bindful_edram;
    if (bindless_resources_used_) {
      gpu_handle_shared_memory_and_bindful_edram = provider.OffsetViewDescriptor(
          view_bindless_heap_gpu_start_,
          uint32_t(current_shared_memory_binding_is_uav_.value()
                       ? SystemBindlessView ::kNullRawSRVAndSharedMemoryRawUAVStart
                       : SystemBindlessView ::kSharedMemoryRawSRVAndNullRawUAVStart));
    } else {
      gpu_handle_shared_memory_and_bindful_edram = current_shared_memory_binding_is_uav_.value()
                                                       ? gpu_handle_shared_memory_uav_and_edram_
                                                       : gpu_handle_shared_memory_srv_and_edram_;
    }
    deferred_command_list_.D3DSetGraphicsRootDescriptorTable(
        root_parameter_shared_memory_and_bindful_edram, gpu_handle_shared_memory_and_bindful_edram);
    current_graphics_root_up_to_date_ |= 1u << root_parameter_shared_memory_and_bindful_edram;
  }
  if (bindless_resources_used_) {
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_DescriptorIndicesPixel))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameter_Bindless_DescriptorIndicesPixel,
          cbuffer_binding_descriptor_indices_pixel_.address);
      current_graphics_root_up_to_date_ |= 1u << kRootParameter_Bindless_DescriptorIndicesPixel;
    }
    if (!(current_graphics_root_up_to_date_ &
          (1u << kRootParameter_Bindless_DescriptorIndicesVertex))) {
      deferred_command_list_.D3DSetGraphicsRootConstantBufferView(
          kRootParameter_Bindless_DescriptorIndicesVertex,
          cbuffer_binding_descriptor_indices_vertex_.address);
      current_graphics_root_up_to_date_ |= 1u << kRootParameter_Bindless_DescriptorIndicesVertex;
    }
    if (!(current_graphics_root_up_to_date_ & (1u << kRootParameter_Bindless_SamplerHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(kRootParameter_Bindless_SamplerHeap,
                                                               sampler_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |= 1u << kRootParameter_Bindless_SamplerHeap;
    }
    if (!(current_graphics_root_up_to_date_ & (1u << kRootParameter_Bindless_ViewHeap))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(kRootParameter_Bindless_ViewHeap,
                                                               view_bindless_heap_gpu_start_);
      current_graphics_root_up_to_date_ |= 1u << kRootParameter_Bindless_ViewHeap;
    }
  } else {
    uint32_t extra_index;
    extra_index = current_graphics_root_bindful_extras_.textures_pixel;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_textures_pixel_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.samplers_pixel;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_samplers_pixel_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.textures_vertex;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_textures_vertex_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
    extra_index = current_graphics_root_bindful_extras_.samplers_vertex;
    if (extra_index != RootBindfulExtraParameterIndices::kUnavailable &&
        !(current_graphics_root_up_to_date_ & (1u << extra_index))) {
      deferred_command_list_.D3DSetGraphicsRootDescriptorTable(extra_index,
                                                               gpu_handle_samplers_vertex_);
      current_graphics_root_up_to_date_ |= 1u << extra_index;
    }
  }

  return true;
}

void D3D12CommandProcessor::EvictOldReadbackBuffers(
    std::unordered_map<uint64_t, ReadbackBuffer>& buffer_map) {
  if (buffer_map.empty()) {
    return;
  }
  const uint64_t eviction_frame_floor = (frame_current_ > kReadbackBufferEvictionAgeFrames)
                                            ? (frame_current_ - kReadbackBufferEvictionAgeFrames)
                                            : 0;
  for (auto it = buffer_map.begin(); it != buffer_map.end();) {
    ReadbackBuffer& readback = it->second;
    bool evict =
        buffer_map.size() > kMaxReadbackBuffers || readback.last_used_frame < eviction_frame_floor;
    if (!evict) {
      ++it;
      continue;
    }
    if (&buffer_map == &readback_buffers_) {
      // M11-007c: before the slot buffers are released.
      readback_pending_.Erase(it->first);
    }
    for (uint32_t i = 0; i < 2; ++i) {
      // l90: with more than kMaxReadbackBuffers keys a recently used slot
      // buffer may still be a copy destination on the GPU.
      ReleaseReadbackSlotBuffer(readback, i);
      readback.sizes[i] = 0;
      readback.submission_written[i] = 0;
      readback.submission_last_gpu[i] = 0;
      readback.written_size[i] = 0;
    }
    it = buffer_map.erase(it);
  }
}

void D3D12CommandProcessor::ReleaseReadbackSlotBuffer(ReadbackBuffer& readback, uint32_t index) {
  ID3D12Resource* buffer = readback.buffers[index];
  if (buffer) {
    if (readback.mapped_data[index]) {
      buffer->Unmap(0, nullptr);
    }
    uint64_t completed = submission_completed_;
    const uint64_t last_gpu = readback.submission_last_gpu[index];
    if (last_gpu > completed && submission_fence_) {
      // Releases are rare (slot growth, eviction): poll for the counter.
      completed = std::max(completed, submission_fence_->GetCompletedValue());
    }
    const ReadbackReleaseDecision decision = PlanReadbackBufferRelease(
        last_gpu, completed, REXCVAR_GET(d3d12_readback_deferred_release));
    readback_release_stats_.Note(decision);
    if (decision.deferred) {
      resources_for_deletion_.emplace_back(GetCurrentSubmission(), buffer);
    } else {
      buffer->Release();
    }
  }
  readback.buffers[index] = nullptr;
  readback.mapped_data[index] = nullptr;
}

ID3D12Resource* D3D12CommandProcessor::RequestReadbackBuffer(uint32_t size) {
  if (size == 0) {
    return nullptr;
  }
  size = rex::align(size, kReadbackBufferSizeIncrement);
  if (size > readback_buffer_size_) {
    const ui::d3d12::D3D12Provider& provider = GetD3D12Provider();
    ID3D12Device* device = provider.GetDevice();
    D3D12_RESOURCE_DESC buffer_desc;
    ui::d3d12::util::FillBufferResourceDesc(buffer_desc, size, D3D12_RESOURCE_FLAG_NONE);
    ID3D12Resource* buffer;
    if (FAILED(device->CreateCommittedResource(
            &ui::d3d12::util::kHeapPropertiesReadback, provider.GetHeapFlagCreateNotZeroed(),
            &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, IID_PPV_ARGS(&buffer)))) {
      REXGPU_ERROR("Failed to create a {} MB readback buffer", size >> 20);
      return nullptr;
    }
    if (readback_buffer_ != nullptr) {
      readback_buffer_->Release();
    }
    readback_buffer_ = buffer;
    readback_buffer_size_ = size;
  }
  return readback_buffer_;
}

bool D3D12CommandProcessor::InitializeOcclusionQueryResources() {
  active_occlusion_query_ = {};
  occlusion_query_cursor_ = 0;
  occlusion_query_resources_available_ = false;
  occlusion_query_heap_.Reset();
  occlusion_query_readback_.Reset();
  occlusion_query_readback_mapping_ = nullptr;

  ID3D12Device* device = GetD3D12Provider().GetDevice();
  if (!device) {
    return false;
  }

  D3D12_QUERY_HEAP_DESC heap_desc;
  heap_desc.Type = D3D12_QUERY_HEAP_TYPE_OCCLUSION;
  heap_desc.Count = kMaxOcclusionQueries;
  heap_desc.NodeMask = 0;
  if (FAILED(device->CreateQueryHeap(&heap_desc, IID_PPV_ARGS(&occlusion_query_heap_)))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to create occlusion query heap, using fake sample counts");
    return false;
  }

  D3D12_RESOURCE_DESC buffer_desc;
  ui::d3d12::util::FillBufferResourceDesc(buffer_desc, sizeof(uint64_t) * kMaxOcclusionQueries,
                                          D3D12_RESOURCE_FLAG_NONE);
  if (FAILED(device->CreateCommittedResource(&ui::d3d12::util::kHeapPropertiesReadback,
                                             GetD3D12Provider().GetHeapFlagCreateNotZeroed(),
                                             &buffer_desc, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                             IID_PPV_ARGS(&occlusion_query_readback_)))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to allocate occlusion query readback buffer, using fake "
        "sample counts");
    occlusion_query_heap_.Reset();
    return false;
  }

  D3D12_RANGE read_range = {0, sizeof(uint64_t) * kMaxOcclusionQueries};
  void* mapping = nullptr;
  if (FAILED(occlusion_query_readback_->Map(0, &read_range, &mapping))) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Failed to map occlusion query readback buffer, using fake sample "
        "counts");
    occlusion_query_readback_.Reset();
    occlusion_query_heap_.Reset();
    return false;
  }

  occlusion_query_readback_mapping_ = reinterpret_cast<uint64_t*>(mapping);
  occlusion_query_resources_available_ = true;
  return true;
}

void D3D12CommandProcessor::ShutdownOcclusionQueryResources() {
  DisableHostOcclusionQueries();

  if (occlusion_query_readback_ && occlusion_query_readback_mapping_) {
    occlusion_query_readback_->Unmap(0, nullptr);
  }
  occlusion_query_readback_mapping_ = nullptr;
  occlusion_query_readback_.Reset();
  occlusion_query_heap_.Reset();
}

bool D3D12CommandProcessor::AcquireOcclusionQueryIndex(uint32_t& host_index_out) {
  if (occlusion_query_cursor_ >= kMaxOcclusionQueries) {
    occlusion_query_cursor_ = 0;
  }
  host_index_out = occlusion_query_cursor_++;
  return true;
}

void D3D12CommandProcessor::DisableHostOcclusionQueries() {
  if (active_occlusion_query_.valid && occlusion_query_heap_) {
    uint32_t host_index = active_occlusion_query_.host_index;
    // Clear before EndSubmission to prevent the EndSubmission safety net from issuing a second
    // EndQuery for the same index.
    active_occlusion_query_ = {};
    if (BeginSubmission(true)) {
      deferred_command_list_.D3DEndQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                         host_index);
      EndSubmission(false);
    }
  } else {
    active_occlusion_query_ = {};
  }
  occlusion_query_cursor_ = 0;
  occlusion_query_resources_available_ = false;
}

bool D3D12CommandProcessor::BeginGuestOcclusionQuery(uint32_t sample_count_address) {
  if (!REXCVAR_GET(occlusion_query_enable) || !occlusion_query_resources_available_) {
    return false;
  }
  if (active_occlusion_query_.valid) {
    REXGPU_WARN(
        "D3D12CommandProcessor: Occlusion query begin issued while another query is active");
    DisableHostOcclusionQueries();
    return false;
  }

  uint32_t host_index = 0;
  if (!AcquireOcclusionQueryIndex(host_index)) {
    return false;
  }
  if (!BeginSubmission(true)) {
    return false;
  }

  deferred_command_list_.D3DBeginQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                       host_index);
  active_occlusion_query_.sample_count_address = sample_count_address;
  active_occlusion_query_.host_index = host_index;
  active_occlusion_query_.valid = true;
  ++occlusion_query_stats_.begins;
  return true;
}

bool D3D12CommandProcessor::EndGuestOcclusionQuery(
    uint32_t sample_count_address, xenos::xe_gpu_depth_sample_counts* sample_counts) {
  if (!REXCVAR_GET(occlusion_query_enable) || !occlusion_query_resources_available_ ||
      !active_occlusion_query_.valid || !occlusion_query_heap_ || !occlusion_query_readback_) {
    return false;
  }

  uint32_t host_index = active_occlusion_query_.host_index;
  active_occlusion_query_ = {};

  if (!BeginSubmission(true)) {
    return false;
  }

  deferred_command_list_.D3DEndQuery(occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION,
                                     host_index);
  deferred_command_list_.D3DResolveQueryData(
      occlusion_query_heap_.Get(), D3D12_QUERY_TYPE_OCCLUSION, host_index, 1,
      occlusion_query_readback_.Get(), sizeof(uint64_t) * host_index);

  if (!EndSubmission(false)) {
    return false;
  }

  ++occlusion_query_stats_.ends;
  uint64_t query_submission = submission_current_ ? submission_current_ - 1 : 0;
  // l92: the drain is counted; d3d12_occlusion_query_bounded_ms bounds it.
  const uint32_t bound_ms = OcclusionQueryBoundMs(REXCVAR_GET(d3d12_occlusion_query_bounded_ms));
  const uint64_t drain_start_us = LiveryDiag2NowUs();
  if (bound_ms) {
    uint64_t waited_us = 0;
    if (AwaitReadbackSubmissionBounded(query_submission, bound_ms, waited_us)) {
      // Completed: observes the fence (reclaims) without waiting.
      CheckSubmissionFence(query_submission);
    } else if (submission_fence_ && submission_fence_->GetCompletedValue() >= query_submission) {
      CheckSubmissionFence(query_submission);
    }
  } else {
    CheckSubmissionFence(query_submission);
  }
  occlusion_query_stats_.NoteDrain(LiveryDiag2NowUs() - drain_start_us);
  auto previous = occlusion_query_previous_.find(sample_count_address);
  const bool reached =
      submission_completed_ >= query_submission && occlusion_query_readback_mapping_;
  switch (
      DecideOcclusionQueryResult(bound_ms, reached, previous != occlusion_query_previous_.end())) {
    case OcclusionQueryResult::kRead:
      break;
    case OcclusionQueryResult::kPrevious:
      ++occlusion_query_stats_.timeouts;
      ++occlusion_query_stats_.previous_results;
      WriteGuestOcclusionResult(sample_counts, previous->second);
      return true;
    case OcclusionQueryResult::kFallback:
      if (bound_ms) {
        ++occlusion_query_stats_.timeouts;
      }
      return false;
  }

  uint64_t samples = occlusion_query_readback_mapping_[host_index];
  samples = NormalizeOcclusionSamples(samples);
  if (bound_ms) {
    if (occlusion_query_previous_.size() >= 4096) {
      occlusion_query_previous_.clear();
    }
    occlusion_query_previous_[sample_count_address] = samples;
  }
  WriteGuestOcclusionResult(sample_counts, samples);
  return true;
}

uint64_t D3D12CommandProcessor::NormalizeOcclusionSamples(uint64_t samples) const {
  if (samples == 0 || !texture_cache_) {
    return samples;
  }
  uint64_t scale_x = texture_cache_->draw_resolution_scale_x();
  uint64_t scale_y = texture_cache_->draw_resolution_scale_y();
  uint64_t scale = scale_x * scale_y;
  if (scale <= 1) {
    return samples;
  }
  return (samples + (scale >> 1)) / scale;
}

void D3D12CommandProcessor::WriteGuestOcclusionResult(
    xenos::xe_gpu_depth_sample_counts* sample_counts, uint64_t samples) {
  if (!sample_counts) {
    return;
  }
  uint32_t clamped = samples > uint64_t(UINT32_MAX) ? UINT32_MAX : uint32_t(samples);
  sample_counts->Total_A = clamped;
  sample_counts->Total_B = 0;
  sample_counts->ZPass_A = clamped;
  sample_counts->ZPass_B = 0;
  sample_counts->ZFail_A = 0;
  sample_counts->ZFail_B = 0;
  sample_counts->StencilFail_A = 0;
  sample_counts->StencilFail_B = 0;
}

void D3D12CommandProcessor::WriteGammaRampSRV(bool is_pwl,
                                              D3D12_CPU_DESCRIPTOR_HANDLE handle) const {
  ID3D12Device* device = GetD3D12Provider().GetDevice();
  D3D12_SHADER_RESOURCE_VIEW_DESC desc;
  desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
  desc.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
  desc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  desc.Buffer.StructureByteStride = 0;
  desc.Buffer.Flags = D3D12_BUFFER_SRV_FLAG_NONE;
  if (is_pwl) {
    desc.Format = DXGI_FORMAT_R16G16_UINT;
    desc.Buffer.FirstElement = 256 * 4 / 4;
    desc.Buffer.NumElements = 128 * 3;
  } else {
    desc.Format = DXGI_FORMAT_R10G10B10A2_UNORM;
    desc.Buffer.FirstElement = 0;
    desc.Buffer.NumElements = 256;
  }
  device->CreateShaderResourceView(gamma_ramp_buffer_.Get(), &desc, handle);
}

}  // namespace rex::graphics::d3d12
