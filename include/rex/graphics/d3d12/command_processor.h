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

#pragma once

#include <algorithm>
#include <array>
#include <atomic>
#include <chrono>
#include <condition_variable>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <string>
#include <thread>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/graphics/command_processor.h>
#include <rex/graphics/d3d12/deferred_command_list.h>
#include <rex/graphics/d3d12/graphics_system.h>
#include <rex/graphics/d3d12/pipeline_cache.h>
#include <rex/graphics/d3d12/primitive_processor.h>
#include <rex/graphics/d3d12/render_target_cache.h>
#include <rex/graphics/d3d12/shared_memory.h>
#include <rex/graphics/d3d12/texture_cache.h>
#include <rex/graphics/pipeline/shader/dxbc.h>
#include <rex/graphics/pipeline/shader/dxbc_translator.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/util/bulk_register_writes.h>
#include <rex/graphics/util/cp_l100_levers.h>
#include <rex/graphics/util/cp_freeze_watchdog.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/util/fetch_identity.h>
#include <rex/graphics/util/cp_l101_levers.h>
#include <rex/graphics/util/cp_l117_levers.h>
#include <rex/graphics/util/rt_memo2.h>
#include <rex/graphics/util/vb_slot_check.h>
#include <rex/graphics/util/gpu_category_timing.h>
#include <rex/perf/frame_dip.h>
#include <rex/graphics/util/livery_diag.h>
#include <rex/graphics/readback_range.h>
#include <rex/graphics/util/livery_diag2.h>
#include <rex/graphics/util/occlusion_query_stats.h>
#include <rex/graphics/util/deferred_fence_writes.h>
#include <rex/graphics/util/readback_pending.h>
#include <rex/graphics/util/readback_slots.h>
#include <rex/graphics/util/readback_sync.h>
#include <rex/graphics/util/frame_lead_limit.h>
#include <rex/graphics/util/vram_census.h>
#include <rex/perf/frame_hitch.h>
#include <rex/graphics/util/submission_stats.h>
#include <rex/graphics/util/transfer_elision.h>
#include <rex/graphics/util/transfer_diagnostics.h>
#include <rex/graphics/pipeline/shader/interpreter.h>
#include <rex/graphics/xenos.h>
#include <rex/memory/read_watch.h>
#include <rex/perf/perf_split.h>
#include <rex/system/kernel_state.h>
#include <rex/ui/d3d12/d3d12_descriptor_heap_pool.h>
#include <rex/ui/d3d12/d3d12_provider.h>
#include <rex/ui/d3d12/d3d12_upload_buffer_pool.h>
#include <rex/ui/d3d12/d3d12_util.h>

namespace rex::graphics::d3d12 {

class D3D12CommandProcessor : public CommandProcessor {
 public:
  explicit D3D12CommandProcessor(D3D12GraphicsSystem* graphics_system,
                                 system::KernelState* kernel_state);
  ~D3D12CommandProcessor();

  void ClearCaches() override;
  void InvalidateGpuMemory() override;

  void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                               bool blocking) override;

  void RequestFrameTrace(const std::filesystem::path& root_path) override;
  // MCLA-R l122: refused (logged) with the extended EDRAM, whose 20 MiB
  // snapshot the trace format cannot hold.
  void BeginTracing(const std::filesystem::path& root_path) override;
  void RequestRenderAuditCheckpoint() {
    render_audit_checkpoint_requested_.store(true, std::memory_order_release);
  }

  void TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) override;

  void RestoreEdramSnapshot(const void* snapshot) override;

  ui::d3d12::D3D12Provider& GetD3D12Provider() const {
    return *static_cast<ui::d3d12::D3D12Provider*>(graphics_system_->provider());
  }

  // Returns the deferred drawing command list for the currently open
  // submission.
  // M11 l108 (d3d12_transfer_elide_full_overwrite, transfer_elision.h): the
  // full-overwrite proof of the guest draw being issued; called by the
  // render-target cache from Update when the draw needs transfers.
  // M11 l109: diag (MCLA_XFER_REFUSE) and state_out receive the details.
  ElideDescriptor ProveFullOverwriteForCurrentDraw(reg::RB_DEPTHCONTROL normalized_depth_control,
                                                   uint32_t normalized_color_mask,
                                                   ElideDiag* diag = nullptr,
                                                   ElideDrawState* state_out = nullptr);
  // M11 l110 (d3d12_draw_extent_from_rect, draw_extent_rect.h): the proof
  // state of the guest draw being issued, called by the render-target cache
  // before the common Update; the 3 vertices are interpreted whenever the
  // rectangle bound can use them (a clip-disabled rectangle list of 3
  // auto-indexed vertices, not tessellated, with an interpretable vertex
  // shader). Returns whether they were; vs_hash_out: the vertex shader's ucode
  // hash (MCLA_XFER_REFUSE).
  bool GatherExtentDrawState(reg::RB_DEPTHCONTROL normalized_depth_control,
                             uint32_t normalized_color_mask, ElideDrawState& state_out,
                             uint64_t& vs_hash_out);
  // M11 l109 (MCLA_XFER_TRIG, MCLA_XFER_LAZY, transfer_diagnostics.h): the
  // class of the guest draw being issued.
  XferDrawClass DescribeCurrentDrawForXfer(reg::RB_DEPTHCONTROL normalized_depth_control,
                                           uint32_t normalized_color_mask) const;

  DeferredCommandList& GetDeferredCommandList() {
    assert_true(submission_open_);
    return deferred_command_list_;
  }

  uint64_t GetCurrentSubmission() const { return submission_current_; }
  uint64_t GetCompletedSubmission() const { return submission_completed_; }

  // Must be called when a subsystem does something like UpdateTileMappings so
  // it can be awaited in CheckSubmissionFence(submission_current_) if it was
  // done after the latest ExecuteCommandLists + Signal.
  void NotifyQueueOperationsDoneDirectly() {
    queue_operations_done_since_submission_signal_ = true;
  }

  uint64_t GetCurrentFrame() const { return frame_current_; }
  uint64_t GetCompletedFrame() const { return frame_completed_; }

  // Returns true if the barrier has been inserted (the new state is different).
  bool PushTransitionBarrier(ID3D12Resource* resource, D3D12_RESOURCE_STATES old_state,
                             D3D12_RESOURCE_STATES new_state,
                             UINT subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES);
  void PushAliasingBarrier(ID3D12Resource* old_resource, ID3D12Resource* new_resource);
  void PushUAVBarrier(ID3D12Resource* resource);
  void SubmitBarriers();

  // Finds or creates root signature for a pipeline.
  ID3D12RootSignature* GetRootSignature(const DxbcShader* vertex_shader,
                                        const DxbcShader* pixel_shader, bool tessellated);

  ui::d3d12::D3D12UploadBufferPool& GetConstantBufferPool() const { return *constant_buffer_pool_; }

  D3D12_CPU_DESCRIPTOR_HANDLE GetViewBindlessHeapCPUStart() const {
    assert_true(bindless_resources_used_);
    return view_bindless_heap_cpu_start_;
  }
  D3D12_GPU_DESCRIPTOR_HANDLE GetViewBindlessHeapGPUStart() const {
    assert_true(bindless_resources_used_);
    return view_bindless_heap_gpu_start_;
  }
  // Returns UINT32_MAX if no free descriptors. If the unbounded SRV range for
  // bindless resources is also used in the root signature of the draw /
  // dispatch referencing this descriptor, this must only be used to allocate
  // SRVs, otherwise it won't work on Nvidia Fermi (root signature creation will
  // fail)!
  uint32_t RequestPersistentViewBindlessDescriptor();
  void ReleaseViewBindlessDescriptorImmediately(uint32_t descriptor_index);
  // Request non-contiguous CBV/SRV/UAV descriptors for use only within the next
  // draw or dispatch command done for internal purposes. May change the current
  // descriptor heap. If the unbounded SRV range for bindless resources is also
  // used in the root signature of the draw / dispatch referencing these
  // descriptors, this must only be used to allocate SRVs, otherwise it won't
  // work on Nvidia Fermi (root signature creation will fail)!
  bool RequestOneUseSingleViewDescriptors(uint32_t count,
                                          ui::d3d12::util::DescriptorCpuGpuHandlePair* handles_out);
  // These are needed often, so they are always allocated.
  enum class SystemBindlessView : uint32_t {
    // Both may be bound as one root parameter.
    kSharedMemoryRawSRVAndNullRawUAVStart,
    kSharedMemoryRawSRV = kSharedMemoryRawSRVAndNullRawUAVStart,
    kNullRawUAV,

    // Both may be bound as one root parameter.
    kNullRawSRVAndSharedMemoryRawUAVStart,
    kNullRawSRV = kNullRawSRVAndSharedMemoryRawUAVStart,
    kSharedMemoryRawUAV,

    kSharedMemoryR32UintSRV,
    kSharedMemoryR32G32UintSRV,
    kSharedMemoryR32G32B32A32UintSRV,
    kSharedMemoryR32UintUAV,
    kSharedMemoryR32G32UintUAV,
    kSharedMemoryR32G32B32A32UintUAV,

    kEdramRawSRV,
    kEdramR32UintSRV,
    kEdramR32G32UintSRV,
    kEdramR32G32B32A32UintSRV,
    kEdramRawUAV,
    kEdramR32UintUAV,
    kEdramR32G32UintUAV,
    kEdramR32G32B32A32UintUAV,

    kGammaRampTableSRV,
    kGammaRampPWLSRV,

    // Beyond this point, SRVs are accessible to shaders through an unbounded
    // range - no descriptors of other types bound to shaders alongside
    // unbounded ranges - must be located beyond this point.
    kUnboundedSRVsStart,
    kNullTexture2DArray = kUnboundedSRVsStart,
    kNullTexture3D,
    kNullTextureCube,

    kCount,
  };
  ui::d3d12::util::DescriptorCpuGpuHandlePair GetSystemBindlessViewHandlePair(
      SystemBindlessView view) const;
  ui::d3d12::util::DescriptorCpuGpuHandlePair GetSharedMemoryUintPow2BindlessSRVHandlePair(
      uint32_t element_size_bytes_pow2) const;
  ui::d3d12::util::DescriptorCpuGpuHandlePair GetSharedMemoryUintPow2BindlessUAVHandlePair(
      uint32_t element_size_bytes_pow2) const;
  ui::d3d12::util::DescriptorCpuGpuHandlePair GetEdramUintPow2BindlessSRVHandlePair(
      uint32_t element_size_bytes_pow2) const;
  ui::d3d12::util::DescriptorCpuGpuHandlePair GetEdramUintPow2BindlessUAVHandlePair(
      uint32_t element_size_bytes_pow2) const;

  // Returns a single temporary GPU-side buffer within a submission for tasks
  // like texture untiling and resolving.
  ID3D12Resource* RequestScratchGPUBuffer(uint32_t size, D3D12_RESOURCE_STATES state);
  // This must be called when done with the scratch buffer, to notify the
  // command processor about the new state in case the buffer was transitioned
  // by its user.
  void ReleaseScratchGPUBuffer(ID3D12Resource* buffer, D3D12_RESOURCE_STATES new_state);

  // Returns a pipeline with deferred creation by its handle. May return nullptr
  // if failed to create the pipeline.
  ID3D12PipelineState* GetD3D12PipelineByHandle(void* handle) const {
    return pipeline_cache_->GetD3D12PipelineByHandle(handle);
  }

  // Sets the current cached values to external ones. This is for cache
  // invalidation primarily. A submission must be open.
  void SetExternalPipeline(ID3D12PipelineState* pipeline);
  void SetExternalGraphicsRootSignature(ID3D12RootSignature* root_signature);
  void SetViewport(const D3D12_VIEWPORT& viewport);
  void SetScissorRect(const D3D12_RECT& scissor_rect);
  void SetStencilReference(uint32_t stencil_ref);
  void SetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY primitive_topology);

  // M11 l105 (MCLA_GPU_CAT, gpu_category_timing.h): the category of the
  // commands recorded next (use GpuCatScope) and the always-on counters.
  GpuCat GpuCatPush(GpuCat category) {
    const GpuCat previous = gpu_cat_recorder_.pending();
    gpu_cat_recorder_.SetPending(category);
    return previous;
  }
  void GpuCatPop(GpuCat previous) { gpu_cat_recorder_.SetPending(previous); }
  GpuCatCounters& gpu_cat_counters() { return gpu_cat_counters_; }

  // Returns the text to display in the GPU backend name in the window title.
  std::string GetWindowTitleText() const;

 protected:
  bool SetupContext() override;
  void ShutdownContext() override;

  void WriteRegister(uint32_t index, uint32_t value) override;
  void WriteRegistersFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers) override;
  bool ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count) override;

  void OnGammaRamp256EntryTableValueWritten() override;
  void OnGammaRampPWLValueWritten() override;

  void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                 uint32_t frontbuffer_height) override;

  void OnPrimaryBufferEnd() override;
  // M11-007c: honours a read-back ensure request while the ring is empty.
  // M11-007e: also services the deferred fence writes.
  void OnIdlePoll() override;
  // M11-007e d3d12_fence_write_deferred (deferred_fence_writes.h).
  bool DeferGuestFenceWrite(uint32_t address, uint32_t value) override;
  void PollDeferredMemoryWrites(bool waiting) override;
  void PollDeferredMemoryWritesAtPacket() override;
  bool WaitIdleForDeferredMemoryWrites(rex::thread::WaitHandle* wake) override;

  Shader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                     const uint32_t* host_address, uint32_t dword_count) override;

  bool IssueDraw(xenos::PrimitiveType primitive_type, uint32_t index_count,
                 IndexBufferInfo* index_buffer_info, bool major_mode_explicit) override;
  bool IssueCopy() override;

  void InitializeTrace() override;

 private:
  static constexpr uint32_t kQueueFrames = 3;

  // With d3d12_async_pipeline_wait or d3d12_async_pipeline_wait_always on,
  // waits (bounded) for a pipeline that is still being created. Returns true if the pipeline is now usable.
  bool WaitForPendingPipeline(void* pipeline_handle);
  // Applies the current d3d12_async_pipeline_wait_always value to the minute
  // budget and logs the summary of a window that ended.
  void ObserveAlwaysPipelineWait();

  // d3d12_livery_diag diagnostics (MCLA KI-047), command processor thread.
  // Lines are tagged MCLA_LIVERY_DIAG v=1 and contain only frame and draw
  // numbers, guest addresses, sizes, formats and hashes.
  bool LiveryDiagEnabled();
  void LiveryDiagOnPipelineSkip(void* pipeline_handle, bool failed,
                                uint32_t normalized_color_mask,
                                reg::RB_DEPTHCONTROL normalized_depth_control);
  std::string LiveryDiagMinuteReport();
  // State of one read-back resolve, reported when the scope ends (every exit
  // of IssueCopy_ReadbackResolvePath after the resolve itself).
  struct LiveryResolveDiagScope {
    D3D12CommandProcessor* processor = nullptr;
    ReadbackResolveMode mode = ReadbackResolveMode::kDisabled;
    bool scaled = false;
    uint32_t written_address = 0;
    uint32_t written_length = 0;
    bool should_copy = true;
    bool copied = false;
    const char* reason = "early_exit";
    bool cache_miss = false;
    bool read_previous_slot = false;
    // The previous slot holds a recorded copy of its last resolve (false:
    // elided or never recorded; see ClassifyReadbackPreviousSlot).
    bool previous_slot_written = false;
    bool previous_slot_complete = false;
    bool previous_slot_length_ok = false;
    uint64_t previous_slot_age = 0;
    uint32_t resolves_since_copy = 0;
    // Which diagnostics this scope reports to (v1 d3d12_livery_diag, v2
    // d3d12_livery_diag2).
    bool diag1 = false;
    bool diag2 = false;
    // The read-back slot written by this resolve was created in this call
    // (CreateNotZeroed: it held recycled memory before the GPU copy).
    bool slot_created = false;
    // d3d12_readback_sync_composite: the rules were evaluated for this
    // resolve, which of them matched, and whether it was forced synchronous
    // (with the wait in microseconds).
    bool sync_evaluated = false;
    ReadbackSyncRules sync_rules;
    bool sync_forced = false;
    uint64_t sync_wait_us = 0;
    // M11-007c: the steady fast delivery of an exempt resolve
    // (ReadbackSteadyDeliveryName; nullptr: not a steady fast resolve, the
    // line is unchanged) and its bounded fence wait.
    const char* steady_delivery = nullptr;
    bool steady_wait_timed_out = false;
    uint64_t steady_wait_us = 0;
    ~LiveryResolveDiagScope();
  };
  void LiveryDiagReportResolve(const LiveryResolveDiagScope& scope);
  void LiveryDiag1ReportResolve(const LiveryResolveDiagScope& scope);

  // d3d12_livery_diag2 diagnostics (MCLA KI-047 diag v2), command processor
  // thread. Lines are tagged MCLA_LIVERY_DIAG2 v=1; see livery_diag2.h.
  bool LiveryDiag2Enabled();
  void LiveryDiag2ReportResolve(const LiveryResolveDiagScope& scope);
  void LiveryDiag2OnPipelineWait(void* pipeline_handle, uint64_t wait_us, PendingWaitResult result,
                                 bool window);
  std::string LiveryDiag2MinuteReport();
  // diag v3 flight recorder: writes the kept composite/sporadic resolve lines
  // and atlas-shaped texture-load lines to the log (F10).
  void LiveryDiag2DumpFlightRecorder(const std::string& reason);

  // d3d12_readback_sync_composite (MCLA KI-047 fix candidate), command
  // processor thread; see readback_sync.h. Logs a start/stop line when the
  // switch changes and one MCLA_READBACK_SYNC v=1 line per minute.
  bool ReadbackSyncEnabled();
  std::string ReadbackSyncMinuteReport();
  // d3d12_readback_sync_targeted (readback_sync.h): logs a line when the
  // switch changes and returns it.
  bool ReadbackSyncTargetedEnabled();
  std::string ReadbackSyncTargetedReport();
  // d3d12_readback_sync_steady_exempt (readback_sync.h): logs a line when the
  // switch changes.
  bool ReadbackSyncSteadyExemptEnabled();
  // Resets the per-minute read-back sync counters.
  void ResetReadbackSyncMinute();
  // Ends the open submission holding a forced resolve's GPU copy and waits
  // for exactly its fence value; `wait` gets the timings. Requires an open
  // submission.
  ReadbackTargetedResult AwaitReadbackCopySubmission(ReadbackTargetedWait& wait);
  // d3d12_readback_sync_steady_fast_wait_ms (M11-007c): waits at most
  // `wait_ms` for submission_fence_ to reach `submission`, which must have
  // been executed already (below submission_current_). Only the fence is
  // waited for: no submission is ended, no queue operation is awaited and
  // submission_completed_ is not updated (CheckSubmissionFence reclaims as
  // usual). Returns true when the value was reached; `elapsed_us` gets the
  // wait.
  bool AwaitReadbackSubmissionBounded(uint64_t submission, uint32_t wait_ms, uint64_t& elapsed_us);
  // Before a draw: executes the open submission early when
  // ShouldKickReadbackSyncSubmission allows it.
  void MaybeKickReadbackSyncSubmission();
  // M11-007c (rex::gpu::ReadbackSyncEnsureRange): ends the open submission
  // when a caller asked for it (readback_ensure_submit_request_) and it can
  // be ended now; else keeps the request for the next opportunity (before a
  // draw, the idle loop; the frame end ends the submission anyway).
  void HonourReadbackEnsureSubmitRequest();
  // M11-007e: stores the due deferred fence writes (completed = the
  // submission fence value just observed).
  void FlushDeferredFenceWrites(uint64_t completed, bool waiting);
  // l88 (KI-074, d3d12_readback_fenced_delivery): copies every tracked
  // read-back copy whose submission is <= completed into guest memory (no
  // waits; only when completed advanced since the last call).
  void DeliverCompletedReadbacks(uint64_t completed);
  // l92 (KI-074, d3d12_readback_read_watch): arms the read watch of a key
  // just copied to guest memory (any thread; nothing while the switch is off).
  void ReadWatchDeliver(uint64_t key, uint32_t base, uint32_t length);
  // Command processor thread, every frame open: switch changes, the clock,
  // hit lines; with `minute` the MCLA_RB_READ minute line.
  void ReadWatchService(bool minute);
  // M11-007e: polls the fence, flushes, and (may_submit) ends the open
  // submission when the queue head waits for it and the command processor
  // is waiting or the GPU has run out of work.
  void ServiceDeferredFenceWrites(bool waiting, bool may_submit);
  bool FenceDeferEnabled();

  void EmitRenderAuditSummary(const char* phase);

  enum RootParameter : UINT {
    // Keep the size of the root signature at each stage 13 dwords or less
    // (better 12 or less) so it fits in user data on AMD. Descriptor tables are
    // 1 dword, root descriptors are 2 dwords (however, root descriptors require
    // less setup on the CPU - balance needs to be maintained).

    // CBVs are set in both bindful and bindless cases via root descriptors.

    // - Bindful resources - multiple root signatures depending on extra
    //   parameters.

    // These are always present.

    // Very frequently changed, especially for UI draws, and for models drawn in
    // multiple parts - contains vertex and texture fetch constants.
    kRootParameter_Bindful_FetchConstants = 0,  // +2 dwords = 2 in all.
    // Quite frequently changed (for one object drawn multiple times, for
    // instance - may contain projection matrices).
    kRootParameter_Bindful_FloatConstantsVertex,  // +2 = 4 in VS.
    // Less frequently changed (per-material).
    kRootParameter_Bindful_FloatConstantsPixel,  // +2 = 4 in PS.
    // May stay the same across many draws.
    kRootParameter_Bindful_SystemConstants,  // +2 = 6 in all.
    // Pretty rarely used and rarely changed - flow control constants.
    kRootParameter_Bindful_BoolLoopConstants,  // +2 = 8 in all.
    // Changed only when starting a new descriptor heap or when switching
    // between shared memory as SRV and UAV - shared memory byte address buffer
    // (as SRV and as UAV, either may be null if not used), and, if ROV is used
    // for EDRAM, EDRAM R32_UINT UAV.
    kRootParameter_Bindful_SharedMemoryAndEdram,  // +1 = 9 in all.

    kRootParameter_Bindful_Count_Base,

    // Extra parameter that may or may not exist:
    // - Pixel textures (+1 = 10 in PS).
    // - Pixel samplers (+1 = 11 in PS).
    // - Vertex textures (+1 = 10 in VS).
    // - Vertex samplers (+1 = 11 in VS).

    kRootParameter_Bindful_Count_Max = kRootParameter_Bindful_Count_Base + 4,

    // - Bindless resources - two global root signatures (for non-tessellated
    //   and tessellated drawing), so these are always present.

    kRootParameter_Bindless_FetchConstants = 0,    // +2 = 2 in all.
    kRootParameter_Bindless_FloatConstantsVertex,  // +2 = 4 in VS.
    kRootParameter_Bindless_FloatConstantsPixel,   // +2 = 4 in PS.
    // Changed per-material, texture and sampler descriptor indices.
    kRootParameter_Bindless_DescriptorIndicesPixel,   // +2 = 6 in PS.
    kRootParameter_Bindless_DescriptorIndicesVertex,  // +2 = 6 in VS.
    kRootParameter_Bindless_SystemConstants,          // +2 = 8 in all.
    kRootParameter_Bindless_BoolLoopConstants,        // +2 = 10 in all.
    // Changed only when switching between shared memory as SRV and UAV - shared
    // memory byte address buffer (as SRV and as UAV, either may be null if not
    // used).
    kRootParameter_Bindless_SharedMemory,  // +1 = 11 in all.
    // Unbounded sampler descriptor table - changed in case of overflow.
    kRootParameter_Bindless_SamplerHeap,  // +1 = 12 in all.
    // Unbounded SRV/UAV descriptor table - never changed.
    kRootParameter_Bindless_ViewHeap,  // +1 = 13 in all.

    kRootParameter_Bindless_Count,
  };

  struct RootBindfulExtraParameterIndices {
    uint32_t textures_pixel;
    uint32_t samplers_pixel;
    uint32_t textures_vertex;
    uint32_t samplers_vertex;
    static constexpr uint32_t kUnavailable = UINT32_MAX;
  };
  // Gets the indices of optional root parameters. Returns the total parameter
  // count.
  static uint32_t GetRootBindfulExtraParameterIndices(
      const DxbcShader* vertex_shader, const DxbcShader* pixel_shader,
      RootBindfulExtraParameterIndices& indices_out);

  // BeginSubmission and EndSubmission may be called at any time. If there's an
  // open non-frame submission, BeginSubmission(true) will promote it to a
  // frame. EndSubmission(true) will close the frame no matter whether the
  // submission has already been closed.
  // Submission (ExecuteCommandLists) boundaries are implicit full UAV and
  // aliasing barriers, and also result in common resource state promotion and
  // decay.

  // Rechecks submission number and reclaims per-submission resources. Pass 0 as
  // the submission to await to simply check status, or pass submission_current_
  // to wait for all queue operations to be completed.
  void CheckSubmissionFence(uint64_t await_submission);
  // If is_guest_command is true, a new full frame - with full cleanup of
  // resources and, if needed, starting capturing - is opened if pending (as
  // opposed to simply resuming after mid-frame synchronization). Returns
  // whether a submission is open currently and the device is not removed.
  bool BeginSubmission(bool is_guest_command);
  // If is_swap is true, a full frame is closed - with, if needed, cache
  // clearing and stopping capturing. Returns whether the submission was done
  // successfully, if it has failed, leaves it open.
  bool EndSubmission(bool is_swap);
  // EndSubmission(false) counted under `reason` in submission_stats_ (l78).
  bool EndSubmissionFor(SubmissionEndReason reason);

  bool InitializePerformanceTelemetry();
  void ShutdownPerformanceTelemetry();
  void ConsumePerformanceTimestamp(uint32_t slot);
  // Checks if ending a submission right now would not cause potentially more
  // delay than it would reduce by making the GPU start working earlier - such
  // as when there are unfinished graphics pipeline creation requests that would
  // need to be fulfilled before actually submitting the command list.
  bool CanEndSubmissionImmediately() const;
  bool AwaitAllQueueOperationsCompletion() {
    CheckSubmissionFence(submission_current_);
    return submission_completed_ + 1 >= submission_current_;
  }
  void LogDeviceRemovalDiagnostics(ID3D12Device* device, HRESULT reason);

  void UpdateDebugMarkersEnabled();
  void PushDebugMarker(const char* format, ...);
  void PopDebugMarker();
  void InsertDebugMarker(const char* format, ...);
  bool debug_markers_enabled() const { return debug_markers_enabled_; }

  // Need to await submission completion before calling.
  void ClearCommandAllocatorCache();

  // Request descriptors and automatically rebind the descriptor heap on the
  // draw command list. Refer to D3D12DescriptorHeapPool::Request for partial /
  // full update explanation. Doesn't work when bindless descriptors are used.
  uint64_t RequestViewBindfulDescriptors(uint64_t previous_heap_index,
                                         uint32_t count_for_partial_update,
                                         uint32_t count_for_full_update,
                                         D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out,
                                         D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out);
  uint64_t RequestSamplerBindfulDescriptors(uint64_t previous_heap_index,
                                            uint32_t count_for_partial_update,
                                            uint32_t count_for_full_update,
                                            D3D12_CPU_DESCRIPTOR_HANDLE& cpu_handle_out,
                                            D3D12_GPU_DESCRIPTOR_HANDLE& gpu_handle_out);

  void UpdateFixedFunctionState(const draw_util::ViewportInfo& viewport_info,
                                const draw_util::Scissor& scissor, bool primitive_polygonal,
                                reg::RB_DEPTHCONTROL normalized_depth_control);
  void UpdateSystemConstantValues(bool shared_memory_is_uav, bool primitive_polygonal,
                                  uint32_t line_loop_closing_index, xenos::Endian index_endian,
                                  const draw_util::ViewportInfo& viewport_info,
                                  uint32_t used_texture_mask,
                                  reg::RB_DEPTHCONTROL normalized_depth_control,
                                  uint32_t normalized_color_mask);
  bool UpdateBindings(const D3D12Shader* vertex_shader, const D3D12Shader* pixel_shader,
                      ID3D12RootSignature* root_signature, bool shared_memory_is_uav);
  bool IssueCopy_ReadbackResolvePath();
  bool IssueDraw_MemexportReadbackFullPath(uint32_t total_size);
  bool IssueDraw_MemexportReadbackFastPath(uint32_t total_size);

  // Returns a buffer for reading GPU data back to the CPU. Assuming
  // synchronizing immediately after use. Always in COPY_DEST state.
  ID3D12Resource* RequestReadbackBuffer(uint32_t size);
  struct ReadbackBuffer {
    ID3D12Resource* buffers[2] = {nullptr, nullptr};
    uint32_t sizes[2] = {0, 0};
    void* mapped_data[2] = {nullptr, nullptr};
    uint64_t submission_written[2] = {0, 0};
    // l90: the submission of the last GPU copy recorded into the slot buffer
    // (not cleared by an elided resolve, unlike submission_written).
    uint64_t submission_last_gpu[2] = {0, 0};
    uint32_t written_size[2] = {0, 0};
    uint32_t current_index = 0;
    uint64_t last_used_frame = 0;
    // Resolves since the last CPU copy, for the "some" readback mode.
    uint32_t resolves_since_copy = 0;
    // M10-002 (d3d12_readback_elide_unread): the last resolve that wrote the
    // slot elided its GPU copy (see readback_slots.h).
    bool slot_elided[2] = {false, false};
    // d3d12_readback_sync_steady_exempt (readback_sync.h): consecutive frames
    // in which the key was resolved, whether its last evaluated resolve was
    // exempt, and the counter epoch of its last exempt resolve.
    uint32_t consecutive_frames = 0;
    bool steady_exempt = false;
    uint64_t steady_exempt_epoch = 0;
    // M11-007c (readback_slots.h ReadbackSteadyDelivery): the l75 cadence
    // shadow counter (steady_unfenced_avoided) and the current skip run
    // (steady_skip_episodes / steady_skip_longest) of the key.
    uint32_t steady_shadow_since_copy = 0;
    uint32_t steady_skip_run = 0;
    // l92 (d3d12_readback_age_inject): the frame the key's held cadence copy
    // first fell due (kReadbackAgeInjectNone: none).
    uint64_t age_inject_due_frame = kReadbackAgeInjectNone;
    // M11-007b shape filter: the shape of the key's last evaluated resolve.
    bool shape_known = false;
    ReadbackSyncKeyShape shape;
  };
  // In "some" mode a resolve target is copied to guest memory on a cache miss
  // and additionally every this many resolves, so CPU readers such as Photo
  // Mode (which keeps resolving the same frozen frame) see a recent frame
  // instead of whatever the first resolve of that address contained.
  static constexpr uint32_t kReadbackSomeRefreshInterval = 4;
  void EvictOldReadbackBuffers(std::unordered_map<uint64_t, ReadbackBuffer>& buffer_map);
  // l90: releases (after unmapping) the buffer of slot `index`, immediately or
  // with d3d12_readback_deferred_release through resources_for_deletion_;
  // counted in readback_release_stats_. Clears the slot's buffer and mapping.
  void ReleaseReadbackSlotBuffer(ReadbackBuffer& readback, uint32_t index);
  static constexpr uint32_t kReadbackBufferSizeIncrement = 16 * 1024 * 1024;
  static constexpr size_t kMaxReadbackBuffers = 256;
  static constexpr uint64_t kReadbackBufferEvictionAgeFrames = 60;
  static inline uint32_t AlignReadbackBufferSize(uint32_t size) {
    if (size < 1 * 1024 * 1024) {
      return rex::align(size, 256u * 1024u);
    }
    if (size < 4 * 1024 * 1024) {
      return rex::align(size, 1u * 1024u * 1024u);
    }
    return rex::align(size, kReadbackBufferSizeIncrement);
  }
  static inline uint64_t MakeReadbackResolveKey(uint32_t address, uint32_t length) {
    return (uint64_t(address) << 32) | uint64_t(length);
  }
  static inline uint64_t MakeMemexportReadbackKey(uint32_t first_base_address_dwords,
                                                  uint32_t total_size) {
    return (uint64_t(first_base_address_dwords) << 32) | uint64_t(total_size);
  }

  bool InitializeOcclusionQueryResources();
  void ShutdownOcclusionQueryResources();
  bool BeginGuestOcclusionQuery(uint32_t sample_count_address);
  bool EndGuestOcclusionQuery(uint32_t sample_count_address,
                              xenos::xe_gpu_depth_sample_counts* sample_counts);
  bool AcquireOcclusionQueryIndex(uint32_t& host_index_out);
  void DisableHostOcclusionQueries();
  uint64_t NormalizeOcclusionSamples(uint64_t samples) const;
  void WriteGuestOcclusionResult(xenos::xe_gpu_depth_sample_counts* sample_counts,
                                 uint64_t samples);
  void InvalidateAllVertexBufferResidency();
  void InvalidateVertexBufferResidency(uint32_t vfetch_index);
  void InvalidateVertexBufferResidencyRange(uint32_t first_vfetch, uint32_t last_vfetch);

  void WriteGammaRampSRV(bool is_pwl, D3D12_CPU_DESCRIPTOR_HANDLE handle) const;

  bool device_removed_ = false;

  bool cache_clear_requested_ = false;

  HANDLE fence_completion_event_ = nullptr;
  // d3d12_readback_sync_steady_fast_wait_ms: a separate auto-reset event for
  // the bounded fence wait. A timed-out SetEventOnCompletion stays
  // registered and sets its event later; on fence_completion_event_ that
  // late signal would end a later INFINITE wait early.
  HANDLE readback_steady_wait_event_ = nullptr;
  // M11-007e: auto-reset event for the idle wait on the deferred fence head
  // (late signals of earlier registrations only cause an extra re-poll).
  HANDLE fence_defer_event_ = nullptr;
  DeferredFenceWriteQueue fence_defer_queue_;
  bool fence_defer_was_enabled_ = false;
  // Waiting with the head in the open submission while an occlusion query
  // is active: when the wait began (0 = not blocked). The submission is
  // ended anyway after kFenceDeferQueryGraceUs.
  uint64_t fence_defer_query_block_us_ = 0;
  // l78: submissions by end reason and the CP lead gauge of the current
  // minute (MCLA readback minute/mark line), the reason of the
  // EndSubmission in progress, the closing submissions of the last frames,
  // and when the open submission began (d3d12_fence_defer_min_gap_us).
  SubmissionStats submission_stats_;
  SubmissionEndReason submission_end_reason_ = SubmissionEndReason::kOther;
  FrameEndSubmissionRing<kCpLeadFrameRing> frame_end_submissions_;
  uint64_t submission_begin_us_ = 0;
  // l90 (KI-074): d3d12_frame_lead_limit waits and the open lead, and the
  // read-back slot buffer releases, of the current minute.
  FrameLeadLimitStats frame_lead_limit_stats_;
  ReadbackReleaseStats readback_release_stats_;
  // l91 (KI-074): d3d12_frame_lead_strict waits of the current minute, the
  // adaptive hold, and the frame-end gauge of the last closed frame (frames in
  // flight, the closed frame included; the adaptive trigger).
  FrameLeadStrictStats frame_lead_strict_stats_;
  // l92 (KI-074 probes): occlusion query drains of the minute and the last
  // result per guest address (bounded mode), held cadence copies of the
  // minute (d3d12_readback_age_inject), and the read watch state.
  OcclusionQueryStats occlusion_query_stats_;
  std::unordered_map<uint32_t, uint64_t> occlusion_query_previous_;
  uint64_t readback_age_injected_ = 0;
  bool read_watch_was_enabled_ = false;
  std::atomic<bool> read_watch_arm_allowed_{true};
  rex::memory::ReadWatchBudget read_watch_budget_;
  std::unordered_map<uint64_t, uint64_t> read_watch_minute_keys_;
  std::unordered_map<std::string, uint64_t> read_watch_minute_readers_;
  std::vector<rex::memory::ReadWatchHit> read_watch_hits_scratch_;
  std::vector<std::pair<uint32_t, uint32_t>> read_watch_delivered_;
  FrameLeadAdaptiveState frame_lead_adaptive_;
  uint64_t last_frame_end_gauge_ = 0;
  // l97 (KI-074 / KI-076): d3d12_frame_lead_strict_low_latency (the per-frame
  // decision, the lead-2 guard latched for the session, minute counters).
  FrameLeadLowLatencyState frame_lead_ll_;

  bool submission_open_ = false;
  // Values of submission_fence_.
  uint64_t submission_current_ = 1;
  uint64_t submission_completed_ = 0;
  ID3D12Fence* submission_fence_ = nullptr;

  // For awaiting non-submission queue operations such as UpdateTileMappings in
  // AwaitAllQueueOperationsCompletion when they're queued after the latest
  // ExecuteCommandLists + Signal, thus won't be awaited by just awaiting the
  // submission.
  ID3D12Fence* queue_operations_since_submission_fence_ = nullptr;
  uint64_t queue_operations_since_submission_fence_last_ = 0;
  bool queue_operations_done_since_submission_signal_ = false;

  bool frame_open_ = false;
  // Guest frame index, since some transient resources can be reused across
  // submissions. Values updated in the beginning of a frame.
  uint64_t frame_current_ = 1;
  uint64_t frame_completed_ = 0;
  // Submission indices of frames that have already been submitted.
  uint64_t closed_frame_submissions_[kQueueFrames] = {};

  // Per-submission GPU execution timestamps (start and end of every command
  // list), summed into the per-minute frame pacing report.
  static constexpr uint32_t kSubmissionTimestampSlots = 1024;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> submission_timestamp_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> submission_timestamp_readback_;
  uint64_t* submission_timestamp_mapping_ = nullptr;
  uint64_t submission_timestamp_frequency_ = 0;
  bool submission_timestamp_init_failed_ = false;
  uint32_t submission_timestamp_next_slot_ = 0;
  uint32_t submission_timestamp_open_slot_ = UINT32_MAX;
  std::deque<std::pair<uint64_t, uint32_t>> submission_timestamp_pending_;
  uint64_t gpu_busy_ticks_accumulated_ = 0;
  uint64_t gpu_busy_submissions_accumulated_ = 0;
  void WriteSubmissionStartTimestamp();
  void WriteSubmissionEndTimestamp();
  void CollectSubmissionTimestamps();

  // M10-002 step 0: MCLA_READBACK v=1 counters (always on) and GPU
  // timestamps around each recorded read-back block (d3d12_readback_gpu_timing),
  // command processor thread. Pairs of timestamps live in a ring; the pairs of
  // a submission are contiguous (modulo the ring) and resolved at its end.
  ReadbackCounters readback_counters_;
  // l88 (KI-074): cadence / completion delivery counters (always on) and the
  // completed value of the last DeliverCompletedReadbacks.
  ReadbackFencedCounters readback_fenced_counters_;
  uint64_t readback_fenced_completed_seen_ = 0;
  static constexpr uint32_t kReadbackTimestampPairs = 2048;
  struct ReadbackTimestampBatch {
    uint64_t submission;
    uint32_t first;
    uint32_t count;
  };
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> readback_timestamp_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> readback_timestamp_readback_;
  uint64_t* readback_timestamp_mapping_ = nullptr;
  uint64_t readback_timestamp_frequency_ = 0;
  bool readback_timestamp_init_failed_ = false;
  uint32_t readback_timestamp_next_ = 0;
  uint32_t readback_timestamp_in_flight_ = 0;
  uint32_t readback_timestamp_open_first_ = 0;
  uint32_t readback_timestamp_open_count_ = 0;
  std::deque<ReadbackTimestampBatch> readback_timestamp_pending_;
  // Returns the pair index, or UINT32_MAX when timing is off or the ring is
  // full. Submits the pending barriers first so that they are not attributed
  // to the block.
  uint32_t BeginReadbackGpuTimer();
  void EndReadbackGpuTimer(uint32_t pair);
  // On command_list_ at the end of a submission, after its commands.
  void ResolveReadbackGpuTimers();
  void CollectReadbackGpuTimers();
  void ShutdownReadbackGpuTimers();
  std::string ReadbackCountersReport(const char* kind, const char* reason);

  // M11 l105 d3d12_gpu_category_timing (gpu_category_timing.h): timestamps
  // at category changes inside the command processor's lists, in their own
  // ring (GpuCatRecorder::kCapacity), resolved at every submission end; the
  // always-on counters and the tiling audit.
  GpuCatRecorder gpu_cat_recorder_;
  GpuCatCounters gpu_cat_counters_;
  GpuCatCounters gpu_cat_counters_previous_;
  GpuCatTimes gpu_cat_times_;
  GpuCatTimes gpu_cat_times_previous_;
  GpuSurfaceAudit gpu_surf_audit_;
  GpuSurfCounters gpu_surf_previous_;
  GpuSurfKey gpu_surf_last_key_;
  bool gpu_surf_last_valid_ = false;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> gpu_cat_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> gpu_cat_readback_;
  uint64_t* gpu_cat_mapping_ = nullptr;
  uint64_t gpu_cat_frequency_ = 0;
  // M11 l107: the category times at the previous MCLA_XFER line.
  GpuCatTimes gpu_cat_times_previous_xfer_;
  bool gpu_cat_init_failed_ = false;
  bool gpu_cat_enabled_ = false;
  int32_t gpu_cat_config_logged_ = -1;
  std::deque<GpuCatRecorder::Batch> gpu_cat_pending_;
  bool GpuCatEnsureHeap();
  // At every frame open: latches the switch, decides sampling, sets the hook.
  void GpuCatFrameOpen();
  // On command_list_ at the end of a submission, after its commands.
  void GpuCatEndSubmission(bool frame_end);
  void GpuCatCollect();
  void GpuCatShutdown();
  static void GpuCatCommandHook(void* context, DeferredCommandList& command_list);

  Microsoft::WRL::ComPtr<ID3D12QueryHeap> performance_timestamp_query_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> performance_timestamp_readback_;
  uint64_t* performance_timestamp_mapping_ = nullptr;
  uint64_t performance_timestamp_frequency_ = 0;
  uint64_t performance_timestamp_submissions_[kQueueFrames] = {};
  uint64_t performance_timestamp_frames_[kQueueFrames] = {};
  bool performance_timestamp_begin_pending_ = false;
  bool performance_timestamp_frame_active_ = false;
  std::chrono::steady_clock::time_point performance_cpu_frame_start_{};

  struct CommandAllocator {
    ID3D12CommandAllocator* command_allocator;
    uint64_t last_usage_submission;
    CommandAllocator* next;
  };
  CommandAllocator* command_allocator_writable_first_ = nullptr;
  CommandAllocator* command_allocator_writable_last_ = nullptr;
  CommandAllocator* command_allocator_submitted_first_ = nullptr;
  CommandAllocator* command_allocator_submitted_last_ = nullptr;
  ID3D12GraphicsCommandList* command_list_ = nullptr;
  ID3D12GraphicsCommandList1* command_list_1_ = nullptr;
  DeferredCommandList deferred_command_list_;
  // Whether the open submission is being replayed by the streaming worker
  // (the command list has been reset in BeginSubmission).
  bool streaming_submission_ = false;
  bool EnsureWritableCommandAllocator();

  bool debug_markers_enabled_ = false;

  // Viewport info caching - avoids redundant GetHostViewportInfo recalculation
  // when viewport-affecting register state hasn't changed between draws.
  struct ViewportCacheKey {
    uint32_t pa_cl_clip_cntl;
    uint32_t pa_cl_vte_cntl;
    uint32_t pa_su_sc_mode_cntl;
    uint32_t pa_su_vtx_cntl;
    uint32_t pa_sc_window_offset;
    uint32_t normalized_depth_control;
    uint32_t vport_regs[6];  // XSCALE, XOFFSET, YSCALE, YOFFSET, ZSCALE, ZOFFSET
    uint32_t flags;          // packed: convert_z_to_float24, full_float24, ps_writes_depth
    bool operator==(const ViewportCacheKey&) const = default;
  };
  ViewportCacheKey previous_viewport_key_{};
  draw_util::ViewportInfo previous_viewport_info_{};
  bool viewport_cache_valid_ = false;

  // Should bindless textures and samplers be used - many times faster
  // UpdateBindings than bindful (that becomes a significant bottleneck with
  // bindful - mainly because of CopyDescriptorsSimple, which takes the majority
  // of UpdateBindings time, and that's outside the emulator's control even).
  bool bindless_resources_used_ = false;

  std::unique_ptr<D3D12SharedMemory> shared_memory_;

  std::unique_ptr<D3D12RenderTargetCache> render_target_cache_;

  std::unique_ptr<ui::d3d12::D3D12UploadBufferPool> constant_buffer_pool_;

  static constexpr uint32_t kViewBindfulHeapSize = 32768;
  static_assert(kViewBindfulHeapSize <= D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_1);
  std::unique_ptr<ui::d3d12::D3D12DescriptorHeapPool> view_bindful_heap_pool_;
  // Currently bound descriptor heap - updated by RequestViewBindfulDescriptors.
  ID3D12DescriptorHeap* view_bindful_heap_current_;
  // Rationale: textures have 4 KB alignment in guest memory, and there can be
  // 512 MB / 4 KB in total of them at most, and multiply by 3 for different
  // swizzles, signedness, and multiple host textures for one guest texture, and
  // transient descriptors. Though in reality there will be a lot fewer of
  // course, this is just a "safe" value. The limit is 1000000 for resource
  // binding tier 2.
  static constexpr uint32_t kViewBindlessHeapSize = 262144;
  static_assert(kViewBindlessHeapSize <= D3D12_MAX_SHADER_VISIBLE_DESCRIPTOR_HEAP_SIZE_TIER_2);
  ID3D12DescriptorHeap* view_bindless_heap_ = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE view_bindless_heap_cpu_start_;
  D3D12_GPU_DESCRIPTOR_HANDLE view_bindless_heap_gpu_start_;
  uint32_t view_bindless_heap_allocated_ = 0;
  std::vector<uint32_t> view_bindless_heap_free_;
  // <Descriptor index, submission where requested>, sorted by the submission
  // number.
  std::deque<std::pair<uint32_t, uint64_t>> view_bindless_one_use_descriptors_;

  // Direct3D 12 only allows shader-visible heaps with no more than 2048
  // samplers (due to Nvidia addressing). However, there's also possibly a weird
  // bug in the Nvidia driver (tested on 440.97 and earlier on Windows 10 1803)
  // that caused the sampler with index 2047 not to work if a heap with 8 or
  // less samplers also exists - in case of Xenia, it's the immediate drawer's
  // sampler heap.
  // FIXME(Triang3l): Investigate the issue with the sampler 2047 on Nvidia.
  static constexpr uint32_t kSamplerHeapSize = 2000;
  static_assert(kSamplerHeapSize <= D3D12_MAX_SHADER_VISIBLE_SAMPLER_HEAP_SIZE);
  std::unique_ptr<ui::d3d12::D3D12DescriptorHeapPool> sampler_bindful_heap_pool_;
  ID3D12DescriptorHeap* sampler_bindful_heap_current_;
  ID3D12DescriptorHeap* sampler_bindless_heap_current_ = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE sampler_bindless_heap_cpu_start_;
  D3D12_GPU_DESCRIPTOR_HANDLE sampler_bindless_heap_gpu_start_;
  // Currently the sampler heap is used only for texture cache samplers, so
  // individual samplers are never freed, and using a simple linear allocator
  // inside the current heap without a free list.
  uint32_t sampler_bindless_heap_allocated_ = 0;
  // <Heap, overflow submission number>, if total sampler count used so far
  // exceeds kSamplerHeapSize, and the heap has been switched (this is not a
  // totally impossible situation considering Direct3D 9 has sampler parameter
  // state instead of sampler objects, and having one "unimportant" parameter
  // changed may result in doubling of sampler count). Sorted by the submission
  // number (so checking if the first can be reused is enough).
  std::deque<std::pair<ID3D12DescriptorHeap*, uint64_t>> sampler_bindless_heaps_overflowed_;
  // D3D12TextureCache::SamplerParameters::value -> indices within the current
  // bindless sampler heap.
  std::unordered_map<uint32_t, uint32_t> texture_cache_bindless_sampler_map_;

  // Root signatures for different descriptor counts.
  std::unordered_map<uint32_t, ID3D12RootSignature*> root_signatures_bindful_;
  ID3D12RootSignature* root_signature_bindless_vs_ = nullptr;
  ID3D12RootSignature* root_signature_bindless_ds_ = nullptr;

  std::unique_ptr<D3D12PrimitiveProcessor> primitive_processor_;

  std::unique_ptr<PipelineCache> pipeline_cache_;
  // d3d12_async_pipeline_wait episode bookkeeping (command processor thread).
  PendingWaitEpisode async_pipeline_wait_episode_;
  // d3d12_async_pipeline_wait_always minute budget (command processor thread).
  PendingWaitMinuteBudget async_pipeline_wait_always_;

  // d3d12_perf_split (M10-001) state, command processor thread only.
  // perf_split_active_ is null while the split is off, so every per-draw and
  // slow-path probe is one branch on it.
  rex::perf::PerfSplitAccumulator perf_split_;
  rex::perf::PerfSplitAccumulator* perf_split_active_ = nullptr;
  uint32_t perf_split_mode_ = 0;
  uint64_t perf_split_seq_ = 0;
  rex::perf::PerfSplitInputs perf_split_previous_;
  uint64_t perf_gpu_busy_ticks_total_ = 0;
  uint64_t perf_gpu_busy_submissions_total_ = 0;
  void* perf_split_render_thread_ = nullptr;
  uint32_t perf_split_render_thread_tid_ = 0;
  bool perf_split_tsc_logged_ = false;
  // Applies a d3d12_perf_split change and emits pending mark and minute lines
  // (called at every frame close).
  void PerfSplitFrameClose(bool minute_boundary);
  rex::perf::PerfSplitInputs PerfSplitCollectInputs();

  // l99 MCLA_HITCH (frame_hitch.h, always on): the running median of the frame
  // intervals, the rate limiter, the counters at the previous frame end and
  // the strict / limit wait total (the minute stats reset every minute).
  rex::perf::FrameIntervalMedian hitch_median_;
  rex::perf::HitchReporter hitch_reporter_;
  rex::perf::HitchCounters hitch_previous_;
  bool hitch_have_previous_ = false;
  uint64_t hitch_strict_wait_us_ = 0;
  // At every frame end (EndSubmission): interval_us is the frame pacing
  // interval (valid when have_interval), draws the frame's draws.
  void HitchFrameEnd(uint64_t interval_us, bool have_interval, uint64_t draws);
  rex::perf::HitchCounters HitchCollectCounters();
  // l116 (M11 KI-087 / KI-086, play_state.h): the play state of every frame
  // end (the host's focus and pause signals, outliers against the play
  // baselines), computed before the lead-2 guard and used by the guard, the
  // MCLA_HITCH / MCLA_DIP cause and the thin-frame probe; the guard's skip
  // span (kind=guard_skip lines); the repeat-present and black-frame probes.
  rex::perf::PlayFrameResult PlayFrameEnd();
  void PlayGuardSkipSpan(rex::perf::PlaySkip skip, uint64_t frames_in_flight);
  void PlaySwap(uint32_t swap_base, uint32_t frontbuffer_ptr, bool format_8888);
  rex::perf::PlayFrameFilter play_filter_;
  rex::perf::PlayFrameResult play_result_;
  uint64_t play_last_end_ns_ = 0;
  uint64_t play_frame_interval_us_ = 0;
  uint64_t play_last_gpu_ticks_ = 0;
  rex::perf::PlaySkip play_span_reason_ = rex::perf::PlaySkip::kNone;
  uint64_t play_span_frames_ = 0;
  uint64_t play_span_lead2_ = 0;
  uint32_t play_skip_lines_minute_ = 0;
  uint64_t play_skip_lines_suppressed_ = 0;
  rex::perf::ThinFrameDetector thin_detector_;
  rex::perf::SwapWriteTracker swap_writes_;
  rex::perf::BlackFrameDetector black_detector_;
  uint64_t play_swaps_ = 0;
  uint32_t play_repeat_lines_ = 0;
  // l99 MCLA_VRAM_SDK (vram_census.h), once per minute.
  std::string VramCensusLine(const char* reason);

  // M11-016 (d3d12_fetch_identity_cache, latched at setup and at every frame
  // start): compare-before-invalidate of fetch-constant writes, the texture
  // cache's raw-fetch memo and lock-free scaled-resolve check, and the sampler
  // memo. False restores the pre-M11-016 behaviour.
  bool fetch_identity_cache_ = false;
  FetchIdentityCounters fetch_identity_counters_;
  void LatchFetchIdentityOptions();
  void InvalidateFetchDwords(uint32_t first_fetch_dword, uint32_t last_fetch_dword);

  // M11 l82 (cp_bulk_register_writes, latched at setup and at every frame
  // start): register range writes outside the shader-constant blocks store
  // the side-effect-free runs in one copy (bulk_register_writes.h). The
  // counters are always kept and reported by the perf split.
  bool bulk_register_writes_ = false;
  BulkRegisterWriteCounters bulk_register_counters_;
  void PerfSplitEmit(const std::string& reason);
  void PerfSplitShutdown();

  // M11 l96 lever 1 (latched with LatchFetchIdentityOptions): the fence poll
  // gate of cp_fence_poll_interval, the IM_LOAD memo of shader_im_load_memo
  // (shader_im_load_memo_verify), the draw identity census, the MCLA_CP_PACKETS
  // line's run-queue statistics (Wine only) and the start-up MCLA_CLOCK line.
  FencePollGate fence_poll_gate_;
  ShaderLoadMemo shader_load_memo_;
  bool shader_load_memo_on_ = false;
  bool shader_load_memo_verify_ = false;
  bool cp_lever_latched_ = false;
  DrawIdentityTracker draw_identity_;

  // M11 l100 (latched with LatchFetchIdentityOptions; util/cp_l100_levers.h):
  // A cp_reg_write_skip_unchanged / cp_reg_write_skip_verify, B
  // cp_draw_const_only_verify (verify only), the MCLA_CP_L100 line.
  bool reg_skip_ = false;
  bool reg_skip_verify_ = false;
  bool draw_fast_verify_ = false;
  bool l100_latched_ = false;
  CpL100Counters l100_counters_;
  CpL100Counters l100_previous_;
  std::unique_ptr<ConstantSkipVerifier> cb_skip_verifier_ =
      std::make_unique<ConstantSkipVerifier>();
  std::array<uint8_t, ConstantSkipVerifier::kMaxBytes> cb_verify_scratch_{};
  DrawFastVerifier draw_fast_verifier_;
  // A fetch constant was invalidated since the previous identity draw.
  bool draw_fast_fetch_changed_ = true;
  // Resolves (IssueCopy) so far.
  uint64_t draw_fast_copy_epoch_ = 0;
  void LatchL100Options();
  // The state a skippable register write must not change (verify).
  uint32_t L100SideState() const;
  // The float constants of a constant map, as UpdateBindings uploads them,
  // into cb_verify_scratch_; returns the byte count.
  size_t GatherFloatConstantsForVerify(const Shader::ConstantRegisterMap& map,
                                       uint32_t first_register);
  CpL100Counters L100Snapshot() const;

  // M11 l101 (latched with LatchFetchIdentityOptions; util/cp_l101_levers.h):
  // the texture memo options and the MCLA_TEXMEMO window line, the
  // render-target Update memo d3d12_rt_update_memo (+ _verify) and the
  // MCLA_CP_L101 line.
  TexMemoOptions tex_memo_options_;
  bool tex_memo_latched_ = false;
  TexMemoCounters tex_memo_previous_;
  RtMemoOptions rt_memo_options_;
  bool rt_memo_latched_ = false;
  RtUpdateMemo rt_update_memo_;
  RtMemoCounters rt_memo_counters_;
  RtMemoCounters rt_memo_previous_;
  // M11 l118 (util/rt_memo2.h): the second-level memo d3d12_rt_update_memo2
  // (projected inputs) and the per-input census of the MCLA_CP_L118 line; the
  // raw inputs of the last recorded Update for the census.
  RtMemo2Options rt_memo2_options_;
  bool rt_memo2_latched_ = false;
  RtCensusCounters rt_census_counters_;
  RtCensusCounters rt_census_previous_;
  RtUpdateInputs rt_census_last_;
  bool rt_census_last_valid_ = false;
  // M11 l118 (util/vb_slot_check.h): the vertex-slot skips only while the
  // range is valid (d3d12_vb_skip_validate, latched per frame with the l101
  // options), the always-on MCLA_VB counters and the first MCLA_VB_STALE
  // lines of the session.
  bool vb_validate_ = true;
  bool vb_validate_latched_ = false;
  VbSlotCounters vb_counters_;
  VbSlotCounters vb_previous_;
  uint64_t vb_draw_seq_ = 0;
  uint32_t vb_stale_lines_ = 0;
  void NoteVbStale(uint32_t slot, uint32_t address_dwords, uint32_t size_dwords, VbSkipKind kind);
  // M11 l119 (util/shm_census.h): the MCLA_SHM line of each perf-split window
  // and its kind=config line whenever the census, the single-range fast path
  // or the unwatched invalidation switch changes.
  shm::Counters shm_previous_;
  shm::LineOptions shm_options_logged_;
  bool shm_config_logged_ = false;
  // M11 l120 (a2): the MCLA_SHM_HOT line of the same window.
  shm_hot::Counters shm_hot_previous_;
  bool shm_hot_line_seen_ = false;
  // M11 l121: the MCLA_SHM_HOT_PAGES list of the window.
  std::vector<shm_hot::WindowPage> shm_hot_window_pages_;
  void LatchL101Options();
  // The Update / extent-estimator inputs of the current draw.
  RtUpdateInputs GatherRtUpdateInputs(bool is_rasterization_done,
                                      reg::RB_DEPTHCONTROL normalized_depth_control,
                                      uint32_t normalized_color_mask,
                                      const Shader& vertex_shader) const;
  RtUpdateContext RtUpdateContextNow() const;
  RtUpdateState RtUpdateStateNow() const;
  // Runs (or, with the memo, may skip) render_target_cache_->Update.
  bool UpdateRenderTargetsMemo(bool is_rasterization_done,
                               reg::RB_DEPTHCONTROL normalized_depth_control,
                               uint32_t normalized_color_mask, const Shader& vertex_shader);

  // M11 l117 (latched with LatchFetchIdentityOptions; util/cp_l117_levers.h):
  // L1 d3d12_cb_reuse (constant buffers), L2 d3d12_ib_view_cache (index
  // buffer view), L3 d3d12_tex_outdated_narrow (texture cache), each with a
  // verify; the MCLA_CP_L117 line.
  CpL117Options l117_options_;
  bool l117_latched_ = false;
  CpL117Counters l117_counters_;
  CpL117Counters l117_previous_;
  std::array<CbContentMemo<4>, 4> cb_memo_;  // system, float vertex, float pixel, bool / loop
  // Verify only: the bytes of each memo entry.
  std::array<std::array<std::vector<uint8_t>, 4>, 4> cb_memo_bytes_;
  FetchCbTracker fetch_cb_tracker_;
  // Verify only: the fetch block as the buffer the lever would keep bound.
  std::array<uint32_t, 32 * 6> fetch_cb_shadow_{};
  // Packed float constants (256 x float4) before the upload while L1 is on.
  std::array<uint8_t, 256 * 16> cb_pack_scratch_{};
  IbViewCache ib_view_cache_;
  void LatchL117Options();
  void InvalidateL117ConstantMemo();
  // L1 for the memo kinds: returns true and sets address_out when the bytes
  // (already packed) can reuse an upload of this frame (lever on, not
  // verify); with the verify also compares a would-hit with the entry bytes.
  // On false the caller uploads and calls CbL117StoreUpload.
  bool CbL117TryReuse(CbL117Kind kind, const void* bytes, uint32_t size, uint64_t* hash_out,
                      uint64_t* address_out);
  void CbL117StoreUpload(CbL117Kind kind, const void* bytes, uint32_t size, uint64_t hash,
                         uint64_t address);
  CpL117Counters L117Snapshot() const;

  // M11 l101 MCLA_DIP (frame_dip.h, always on): the one-second accumulator,
  // the detector and the counters at the start of the current second.
  rex::perf::DipAccumulator dip_accumulator_;
  rex::perf::DipDetector dip_detector_;
  rex::perf::HitchCounters dip_second_start_;
  bool dip_have_start_ = false;
  void DipFrameEnd(uint64_t interval_us, uint64_t draws, const rex::perf::HitchCounters& current);
  bool cp_sched_available_ = true;
  bool cp_sched_have_previous_ = false;
  CpSchedstat cp_sched_previous_;
  std::optional<CpSchedstat> ReadCpSchedstat();
  void LogCpClockBench();
  // The optional fence poll points (packet boundary, draw) through the gate,
  // with the census counts and the sampled cost.
  void ServiceDeferredFenceWritesGated(FencePollPoint point, bool waiting, bool may_submit);

  // KI-069 CP freeze watchdog (d3d12_cp_freeze_watchdog_ms). The CP thread
  // publishes the frame counter and the IssueCopy state; the watchdog thread
  // reads them and the perf-split scope stack.
  void FreezeWatchdogStart();
  void FreezeWatchdogStop();
  void FreezeWatchdogMain();
  void FreezeWatchdogReport(uint64_t episode, uint64_t stall_ms, uint64_t frames);
  std::atomic<uint64_t> freeze_frames_{0};
  std::atomic<uint64_t> freeze_last_frame_ns_{0};
  // M11 l113 (KI-085): the last submission signalled on the queue (for the
  // kind=gpu line: how far the GPU is behind when the CP stalls).
  std::atomic<uint64_t> freeze_submission_signaled_{0};
  std::atomic<uint32_t> freeze_cp_tid_{0};
  std::atomic<uint64_t> freeze_cp_stack_low_{0};
  std::atomic<uint64_t> freeze_cp_stack_high_{0};
  std::atomic<bool> freeze_copy_active_{false};
  std::atomic<uint64_t> freeze_copy_seq_{0};
  std::atomic<uint64_t> freeze_copy_begin_ns_{0};
  std::atomic<uint32_t> freeze_copy_address_{0};
  std::atomic<uint32_t> freeze_copy_length_{0};
  std::mutex freeze_watchdog_mutex_;
  std::condition_variable freeze_watchdog_cv_;
  bool freeze_watchdog_stop_ = false;
  std::thread freeze_watchdog_thread_;
  // Counts the CPU-copy outcome of one read-back resolve on scope exit.
  struct PerfReadbackOutcome {
    rex::perf::PerfSplitAccumulator* accumulator = nullptr;
    bool should_copy = true;
    bool copied = false;
    ~PerfReadbackOutcome() {
      if (accumulator) {
        accumulator->CountCopy(rex::perf::ClassifyPerfCopy(should_copy, copied));
      }
    }
  };

  // d3d12_livery_diag state (command processor thread; untouched while off).
  static constexpr uint32_t kLiveryDiagLinesPerMinute = 64;
  static constexpr uint64_t kLiveryDiagQuietFrames = 120;
  static constexpr uint32_t kLiveryDiagSkipBaseLimit = 64;
  bool livery_diag_was_enabled_ = false;
  WindowRateLimiter livery_diag_skip_lines_{kLiveryDiagLinesPerMinute};
  WindowRateLimiter livery_diag_resolve_lines_{kLiveryDiagLinesPerMinute};
  RecentKeyFilter livery_diag_skip_keys_{kLiveryDiagQuietFrames};
  RecentKeyFilter livery_diag_resolve_keys_{kLiveryDiagQuietFrames};
  LiveryDiagCounters livery_diag_minute_;
  uint64_t livery_diag_skip_frame_ = 0;
  uint32_t livery_diag_frame_skips_ = 0;
  // Draws skipped since the previous read-back resolve, with the EDRAM bases
  // (RT0 color, depth) of the first kLiveryDiagSkipBaseLimit of them.
  uint32_t livery_diag_skips_since_resolve_ = 0;
  uint32_t livery_diag_skip_base_count_ = 0;
  std::array<uint32_t, kLiveryDiagSkipBaseLimit> livery_diag_skip_color_bases_ = {};
  std::array<uint32_t, kLiveryDiagSkipBaseLimit> livery_diag_skip_depth_bases_ = {};

  // d3d12_livery_diag2 state (command processor thread; untouched while off,
  // except the tracker, which the texture cache also uses and which therefore
  // is declared before texture_cache_ to outlive it).
  bool livery_diag2_was_enabled_ = false;
  PacedLineBudget livery_diag2_resolve_lines_{kLiveryDiag2LinesPerSecond, kLiveryDiag2LineBurst};
  PacedLineBudget livery_diag2_overlap_lines_{kLiveryDiag2LinesPerSecond, kLiveryDiag2LineBurst};
  PacedLineBudget livery_diag2_wait_lines_{kLiveryDiag2LinesPerSecond, kLiveryDiag2LineBurst};
  PacedLineBudget livery_diag2_wait_resolve_lines_{kLiveryDiag2LinesPerSecond,
                                                   kLiveryDiag2LineBurst};
  PacedLineBudget livery_diag2_composite_lines_{kLiveryDiag2CompositeLinesPerSecond,
                                                kLiveryDiag2CompositeLineBurst};
  DiagResolveLineRing livery_diag2_resolve_ring_;
  RecentKeyFilter livery_diag2_overlap_pairs_{kLiveryDiag2OverlapQuietFrames};
  ReadbackKeyHistory livery_diag2_keys_;
  PendingLongWaits livery_diag2_pending_waits_;
  FrameWaitWindow livery_diag2_fence_waits_;
  FrameWaitWindow livery_diag2_pipeline_waits_;
  LiveryDiag2Counters livery_diag2_minute_;
  LiveryDiag2TextureTracker livery_diag2_textures_;

  // d3d12_readback_sync_composite state (command processor thread).
  bool readback_sync_was_enabled_ = false;
  ReadbackSyncScope readback_sync_scope_ = ReadbackSyncScope::kComposite;
  ReadbackSyncCounters readback_sync_minute_;
  bool readback_sync_targeted_was_enabled_ = false;
  // Draws recorded into the open submission (reset when one is opened).
  uint64_t readback_sync_submission_draws_ = 0;
  // d3d12_readback_sync_steady_exempt state: the switch, the epoch of the
  // per-minute counters (incremented when they are reset; starts at 1 so a
  // new ReadbackBuffer is never counted as already seen) and the line budget
  // of the kind=steady_key lines.
  bool readback_sync_steady_was_enabled_ = false;
  uint64_t readback_sync_minute_epoch_ = 1;
  PacedLineBudget readback_sync_steady_lines_{2, 16};
  // M11-007b: keys that ever matched rule a or b (cleared with the read-back
  // cache in ShutdownContext), the single-key cap and its line budget.
  ReadbackSyncStickySet readback_sync_steady_sticky_;
  ReadbackSyncSteadyCap readback_sync_steady_cap_;
  PacedLineBudget readback_sync_steady_cap_lines_{2, 16};

  // M11-007c: rex::gpu::ReadbackSyncQueryRange / ReadbackSyncEnsureRange.
  //
  // Thread safety. readback_pending_ (readback_pending.h) mirrors, per
  // read-back key, the newest recorded GPU copy not yet in guest RAM: slot,
  // submission, mapped pointer, generation. The command processor updates it
  // under its lock at every read-back resolve (BeginResolve before it
  // allocates or records into its own slot, its own guest memcpy under the
  // lock, EndResolve after) and erases entries before slot buffers are
  // released (eviction, shutdown). A caller copies a pending slot under the
  // same lock only after it saw the copy's fence reached and only if the
  // generation is unchanged and undelivered. So while it copies, the slot is
  // neither rewritten by a later GPU copy (that would need a BeginResolve)
  // nor released, and guest RAM never goes back to an older resolve.
  //
  // Deadlock analysis. The caller is a guest thread that may hold the
  // game's own locks (the lock core runs inside D3D/rage critical
  // sections). The command processor never waits for a caller: the table
  // lock is held on either side only for map updates or one slot memcpy, no
  // wait or call out happens inside it, and nothing else is shared. The
  // caller waits only on the host GPU fence, with its own event and its
  // timeout; the GPU progresses without the command processor once the
  // submission was executed. A copy in the still open submission needs the
  // command processor to execute it: the caller only sets
  // readback_ensure_submit_request_; the command processor honours it
  // before the next draw or in its idle loop (OnIdlePoll), so it also
  // progresses when the ring is empty because this very guest thread is
  // blocked. If the command processor is itself blocked (for example in a
  // guest-memory wait packet that the caller would satisfy later), the
  // caller times out and proceeds; the request stays set and is honoured
  // later. Provider removal (shutdown) waits at most one caller timeout.
  class ReadbackRangeBridge : public rex::gpu::IReadbackRangeProvider {
   public:
    explicit ReadbackRangeBridge(D3D12CommandProcessor& processor) : processor_(processor) {}
    bool QueryRange(uint32_t guest_phys, uint32_t len, rex::gpu::ReadbackRangeInfo* out) override;
    rex::gpu::ReadbackSyncEnsureResult EnsureRange(uint32_t guest_phys, uint32_t len,
                                                   uint32_t timeout_ms) override;

   private:
    D3D12CommandProcessor& processor_;
  };
  ReadbackPendingTable readback_pending_;
  ReadbackEnsureCounters readback_ensure_counters_;
  std::atomic<bool> readback_ensure_submit_request_{false};
  std::unique_ptr<ReadbackRangeBridge> readback_range_bridge_;

  std::unique_ptr<D3D12TextureCache> texture_cache_;

  // Bytes 0x0...0x3FF - 256-entry gamma ramp table with B10G10R10X2 data (read
  // as R10G10B10X2 with swizzle).
  // Bytes 0x400...0x9FF - 128-entry PWL R16G16 gamma ramp (R - base, G - delta,
  // low 6 bits of each are zero, 3 elements per entry).
  Microsoft::WRL::ComPtr<ID3D12Resource> gamma_ramp_buffer_;
  D3D12_RESOURCE_STATES gamma_ramp_buffer_state_;
  // Upload buffer for an image that is the same as gamma_ramp_, but with
  // kQueueFrames array layers.
  Microsoft::WRL::ComPtr<ID3D12Resource> gamma_ramp_upload_buffer_;
  uint8_t* gamma_ramp_upload_buffer_mapping_ = nullptr;
  bool gamma_ramp_256_entry_table_up_to_date_ = false;
  bool gamma_ramp_pwl_up_to_date_ = false;

  static constexpr uint32_t kRenderAuditGammaRecordLimit = 16;
  static constexpr uint32_t kRenderAuditBindRecordLimit = 128;
  bool render_audit_enabled_ = false;
  std::atomic<bool> render_audit_summary_emitted_{false};
  std::atomic<bool> render_audit_checkpoint_requested_{false};
  uint64_t render_audit_draw_issued_ = 0;
  uint64_t render_audit_draw_indexed_ = 0;
  uint64_t render_audit_draw_nonindexed_ = 0;
  uint64_t render_audit_pso_pending_skip_ = 0;
  uint64_t render_audit_pso_failed_skip_ = 0;
  uint64_t render_audit_depth_test_ = 0;
  uint64_t render_audit_depth_write_ = 0;
  uint64_t render_audit_stencil_ = 0;
  uint64_t render_audit_depth_bound_ = 0;
  uint64_t render_audit_depth_without_bound_ = 0;
  std::array<uint64_t, kRenderAuditBindRecordLimit> render_audit_bind_keys_ = {};
  uint32_t render_audit_bind_record_count_ = 0;
  uint64_t render_audit_bind_overflow_ = 0;
  uint64_t render_audit_msaa_[3] = {};
  uint64_t render_audit_gamma_table_dispatch_ = 0;
  uint64_t render_audit_gamma_pwl_dispatch_ = 0;
  uint64_t render_audit_gamma_identity_dispatch_ = 0;
  uint64_t render_audit_gamma_nonidentity_dispatch_ = 0;
  uint64_t render_audit_gamma_table_writes_ = 0;
  uint64_t render_audit_gamma_pwl_writes_ = 0;
  uint64_t render_audit_gamma_uploads_ = 0;
  std::array<uint64_t, kRenderAuditGammaRecordLimit> render_audit_gamma_keys_ = {};
  uint32_t render_audit_gamma_record_count_ = 0;
  uint64_t render_audit_gamma_overflow_ = 0;
  uint64_t render_audit_refresh_fail_ = 0;

  struct ApplyGammaConstants {
    uint32_t size[2];
  };
  enum class ApplyGammaRootParameter : UINT {
    kConstants,
    kDestination,
    kSource,
    kRamp,

    kCount,
  };
  Microsoft::WRL::ComPtr<ID3D12RootSignature> apply_gamma_root_signature_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> apply_gamma_table_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> apply_gamma_table_fxaa_luma_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> apply_gamma_pwl_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> apply_gamma_pwl_fxaa_luma_pipeline_;

  struct FxaaConstants {
    uint32_t size[2];
    float size_inv[2];
  };
  enum class FxaaRootParameter : UINT {
    kConstants,
    kDestination,
    kSource,

    kCount,
  };
  Microsoft::WRL::ComPtr<ID3D12RootSignature> fxaa_root_signature_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> fxaa_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> fxaa_extreme_pipeline_;

  struct ResolveDownscaleConstants {
    uint32_t scale_x;
    uint32_t scale_y;
    uint32_t pixel_size_log2;
    uint32_t tile_count;
    uint32_t half_pixel_offset;
  };
  enum class ResolveDownscaleRootParameter : UINT {
    kConstants,
    kSource,
    kDestination,

    kCount,
  };
  Microsoft::WRL::ComPtr<ID3D12RootSignature> resolve_downscale_root_signature_;
  Microsoft::WRL::ComPtr<ID3D12PipelineState> resolve_downscale_pipeline_;
  Microsoft::WRL::ComPtr<ID3D12Resource> resolve_downscale_buffer_;
  uint32_t resolve_downscale_buffer_size_ = 0;

  // PWL gamma ramp can result in values with more precision than 10bpc. Though
  // those sub-10bpc bits don't have any noticeable visual effect, so normally
  // R10G10B10A2_UNORM is enough. But what's the most important is that for the
  // original FXAA shader, the luma needs to be written to the alpha channel.
  // For simplicity (to avoid modifying the FXAA shader and adding more texture
  // fetches into it), and for the highest quality (preserving all 13 bits that
  // may be generated by applying the PWL gamma ramp with an increment of 2^3,
  // and also leaving some space for the result of applying fractional weights
  // to calculate the luma), using R16G16B16A16_UNORM instead of
  // R10G10B10X2_UNORM with a separate alpha texture.
  static constexpr DXGI_FORMAT kFxaaSourceTextureFormat = DXGI_FORMAT_R16G16B16A16_UNORM;
  // Kept in NON_PIXEL_SHADER_RESOURCE state.
  Microsoft::WRL::ComPtr<ID3D12Resource> fxaa_source_texture_;
  uint64_t fxaa_source_texture_submission_ = 0;

  // Unsubmitted barrier batch.
  std::vector<D3D12_RESOURCE_BARRIER> barriers_;

  // <Submission where requested, resource>, sorted by the submission number.
  std::deque<std::pair<uint64_t, ID3D12Resource*>> resources_for_deletion_;

  static constexpr uint32_t kScratchBufferSizeIncrement = 16 * 1024 * 1024;
  ID3D12Resource* scratch_buffer_ = nullptr;
  uint32_t scratch_buffer_size_ = 0;
  D3D12_RESOURCE_STATES scratch_buffer_state_;
  bool scratch_buffer_used_ = false;

  ID3D12Resource* readback_buffer_ = nullptr;
  uint32_t readback_buffer_size_ = 0;
  std::unordered_map<uint64_t, ReadbackBuffer> readback_buffers_;
  std::unordered_map<uint64_t, ReadbackBuffer> memexport_readback_buffers_;

  static constexpr uint32_t kMaxOcclusionQueries = 8192;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> occlusion_query_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> occlusion_query_readback_;
  uint64_t* occlusion_query_readback_mapping_ = nullptr;
  uint32_t occlusion_query_cursor_ = 0;
  bool occlusion_query_resources_available_ = false;
  struct ActiveOcclusionQuery {
    uint32_t sample_count_address = 0;
    uint32_t host_index = UINT32_MAX;
    bool valid = false;
  } active_occlusion_query_;
  struct VertexBufferState {
    uint32_t address = UINT32_MAX;
    uint32_t size = UINT32_MAX;
  };
  std::array<VertexBufferState, 96> vertex_buffer_states_{};

  // M11 l108: the inputs of ProveFullOverwriteForCurrentDraw, set by IssueDraw
  // before the render-target update.
  struct ElideDrawInputs {
    const Shader* vertex_shader = nullptr;
    const Shader* pixel_shader = nullptr;
    xenos::PrimitiveType primitive_type = xenos::PrimitiveType::kNone;
    uint32_t index_count = 0;
    bool indexed = false;
    bool major_mode_explicit = false;
    bool memexport = false;
  } elide_draw_;
  std::unique_ptr<ShaderInterpreter> elide_interpreter_;
  // M11 l110: the register part of the proof state, and the 3 vertices.
  ElideDrawState GatherElideDrawState(reg::RB_DEPTHCONTROL normalized_depth_control,
                                      uint32_t normalized_color_mask);
  void InterpretElideVertices(ElideDrawState& s);
  uint64_t vertex_buffers_in_sync_[2] = {};

  std::atomic<bool> pix_capture_requested_ = false;
  bool pix_capturing_;

  // The current fixed-function drawing state.
  D3D12_VIEWPORT ff_viewport_;
  D3D12_RECT ff_scissor_;
  float ff_blend_factor_[4];
  uint32_t ff_stencil_ref_;
  bool ff_viewport_update_needed_;
  bool ff_scissor_update_needed_;
  bool ff_blend_factor_update_needed_;
  bool ff_stencil_ref_update_needed_;

  // Currently bound pipeline, either a graphics pipeline from the pipeline
  // cache (with potentially deferred creation - current_external_pipeline_ is
  // nullptr in this case) or a non-Xenos graphics or compute pipeline
  // (current_guest_pipeline_ is nullptr in this case).
  void* current_guest_pipeline_;
  ID3D12PipelineState* current_external_pipeline_;

  // Currently bound graphics root signature.
  ID3D12RootSignature* current_graphics_root_signature_;
  // Extra parameters which may or may not be present.
  RootBindfulExtraParameterIndices current_graphics_root_bindful_extras_;
  // Whether root parameters are up to date - reset if a new signature is bound.
  uint32_t current_graphics_root_up_to_date_;

  // System shader constants.
  DxbcShaderTranslator::SystemConstants system_constants_;

  // Float constant usage masks of the last draw call.
  uint64_t current_float_constant_map_vertex_[4];
  uint64_t current_float_constant_map_pixel_[4];

  // Constant buffer bindings.
  struct ConstantBufferBinding {
    D3D12_GPU_VIRTUAL_ADDRESS address;
    bool up_to_date;
  };
  ConstantBufferBinding cbuffer_binding_system_;
  ConstantBufferBinding cbuffer_binding_float_vertex_;
  ConstantBufferBinding cbuffer_binding_float_pixel_;
  ConstantBufferBinding cbuffer_binding_bool_loop_;
  ConstantBufferBinding cbuffer_binding_fetch_;
  ConstantBufferBinding cbuffer_binding_descriptor_indices_vertex_;
  ConstantBufferBinding cbuffer_binding_descriptor_indices_pixel_;

  // Whether the latest shared memory and EDRAM buffer binding contains the
  // shared memory UAV rather than the SRV.
  // Separate descriptor tables for the SRV and the UAV, even though only one is
  // accessed dynamically in the shaders, are used to prevent a validation
  // message about missing resource states in PIX.
  std::optional<bool> current_shared_memory_binding_is_uav_;

  // Pages with the descriptors currently used for handling Xenos draw calls.
  uint64_t draw_view_bindful_heap_index_;
  uint64_t draw_sampler_bindful_heap_index_;

  // Whether the last used texture sampler bindings have been written to the
  // current view descriptor heap.
  bool bindful_textures_written_vertex_;
  bool bindful_textures_written_pixel_;
  bool bindful_samplers_written_vertex_;
  bool bindful_samplers_written_pixel_;
  // Layout UIDs and last texture and sampler bindings written to the current
  // descriptor heaps (for bindful) or descriptor index constant buffer (for
  // bindless) with the last used descriptor layout. Valid only when:
  // - For bindful, when bindful_#_written_#_ is true.
  // - For bindless, when cbuffer_binding_descriptor_indices_#_.up_to_date is
  //   true.
  size_t current_texture_layout_uid_vertex_;
  size_t current_texture_layout_uid_pixel_;
  size_t current_sampler_layout_uid_vertex_;
  size_t current_sampler_layout_uid_pixel_;
  // Size of these should be ignored when checking whether these are up to date,
  // layout UID should be checked first (they will be different for different
  // binding counts).
  std::vector<D3D12TextureCache::TextureSRVKey> current_texture_srv_keys_vertex_;
  std::vector<D3D12TextureCache::TextureSRVKey> current_texture_srv_keys_pixel_;
  std::vector<D3D12TextureCache::SamplerParameters> current_samplers_vertex_;
  std::vector<D3D12TextureCache::SamplerParameters> current_samplers_pixel_;
  // M11-016 sampler memo: last inputs and result per sampler binding position.
  std::vector<SamplerMemoSlot> sampler_memo_vertex_;
  std::vector<SamplerMemoSlot> sampler_memo_pixel_;
  D3D12TextureCache::SamplerParameters GetSamplerParametersMemo(
      const D3D12Shader::SamplerBinding& binding, SamplerMemoSlot& slot);
  std::vector<uint32_t> current_sampler_bindless_indices_vertex_;
  std::vector<uint32_t> current_sampler_bindless_indices_pixel_;

  // Latest bindful descriptor handles used for handling Xenos draw calls.
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_shared_memory_srv_and_edram_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_shared_memory_uav_and_edram_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_textures_vertex_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_textures_pixel_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_samplers_vertex_;
  D3D12_GPU_DESCRIPTOR_HANDLE gpu_handle_samplers_pixel_;

  // Current primitive topology.
  D3D_PRIMITIVE_TOPOLOGY primitive_topology_;

  // Temporary storage for memexport stream constants used in the draw.
  std::vector<draw_util::MemExportRange> memexport_ranges_;
};

// M11 l105 (MCLA_GPU_CAT): the GPU time category of the commands recorded
// while the scope lives; the previous category is restored at its end.
class GpuCatScope {
 public:
  GpuCatScope(D3D12CommandProcessor& command_processor, GpuCat category)
      : command_processor_(command_processor), previous_(command_processor.GpuCatPush(category)) {}
  ~GpuCatScope() { command_processor_.GpuCatPop(previous_); }
  GpuCatScope(const GpuCatScope&) = delete;
  GpuCatScope& operator=(const GpuCatScope&) = delete;

 private:
  D3D12CommandProcessor& command_processor_;
  GpuCat previous_;
};

}  // namespace rex::graphics::d3d12
