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

#include <atomic>
#include <chrono>
#include <cstring>
#include <functional>
#include <memory>
#include <mutex>
#include <optional>
#include <queue>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include <rex/graphics/register_file.h>
#include <rex/graphics/registers.h>
#include <rex/graphics/trace_writer.h>
#include <rex/graphics/util/cp_packet_census.h>
#include <rex/graphics/util/wait_reg_mem_stats.h>
#include <rex/graphics/xenos.h>
#include <rex/memory.h>
#include <rex/memory/ring_buffer.h>
#include <rex/system/xthread.h>
#include <rex/thread.h>
#include <rex/ui/presenter.h>

namespace rex::stream {
class ByteStream;
}  // namespace rex::stream

namespace rex::graphics {

class GraphicsSystem;
class Shader;

enum class ReadbackResolveMode {
  kDisabled,
  kFast,
  kSome,
  kFull,
};

struct SwapState {
  // Lock must be held when changing data in this structure.
  std::mutex mutex;
  // Dimensions of the framebuffer textures. Should match window size.
  uint32_t width = 0;
  uint32_t height = 0;
  // Current front buffer, being drawn to the screen.
  uintptr_t front_buffer_texture = 0;
  // Current back buffer, being updated by the CP.
  uintptr_t back_buffer_texture = 0;
  // Backend data
  void* backend_data = nullptr;
  // Whether the back buffer is dirty and a swap is pending.
  bool pending = false;
};

enum class SwapMode {
  kNormal,
  kIgnored,
};

enum class GammaRampType {
  kUnknown = 0,
  kTable,
  kPWL,
};

// Monotonic, lock-free counters intended for an application-owned diagnostic
// snapshot. Values are totals since graphics backend initialization so two
// snapshots from the same process can be differenced without pausing the GPU
// command thread.
struct GraphicsPerformanceDiagnosticSnapshot {
  enum class Backend : uint32_t {
    kUnknown = 0,
    kD3D12 = 1,
    kVulkan = 2,
  };

  Backend backend = Backend::kUnknown;
  uint64_t guest_frames_opened = 0;
  uint64_t guest_frames_closed = 0;
  uint64_t issue_swap_calls = 0;
  uint64_t guest_output_refresh_successes = 0;
  uint64_t guest_output_refresh_failures = 0;
  uint64_t async_placeholder_skips = 0;
  uint64_t swap_source_missing = 0;
  uint64_t submission_count = 0;
  uint64_t frame_fence_wait_us = 0;
  uint64_t pipeline_end_submission_us = 0;
  uint64_t deferred_execute_us = 0;
  uint64_t queue_submit_us = 0;
  uint64_t guest_frame_wall_us = 0;
  // Completed command-thread wait episodes, including yield/sleep time.
  uint64_t command_ring_idle_us = 0;
  uint64_t command_wait_reg_mem_us = 0;
  // Memory-poll episodes (the rest of command_wait_reg_mem_us polls a
  // register, such as a vblank wait).
  uint64_t command_wait_reg_mem_memory_us = 0;
  // Completed inclusive command scopes, not CPU execution time. Primary-buffer
  // time includes its indirect buffers, packet handlers and end-of-buffer
  // submission, but indirect buffers are not added to the primary total again.
  // Packet scopes include backend COPY-mode draws, waits, and synchronous guest
  // interrupt execution. Predicated-out packets never enter their handlers.
  // These totals overlap frame/submission/wait totals and must not be summed.
  uint64_t command_primary_buffer_count = 0;
  uint64_t command_primary_buffer_us = 0;
  uint64_t command_draw_packet_count = 0;
  uint64_t command_draw_packet_us = 0;
  uint64_t command_swap_packet_count = 0;
  uint64_t command_swap_packet_us = 0;
  uint64_t command_interrupt_packet_count = 0;
  uint64_t command_interrupt_packet_us = 0;
  // Actual completed vkWaitForFences calls, including zero-timeout polls and
  // errors. Excludes surrounding submission, bookkeeping and resource cleanup.
  uint64_t vulkan_fence_call_count = 0;
  uint64_t vulkan_fence_call_us = 0;
  // Completed Vulkan IssueCopy calls, including no-op and early-failure paths.
  // Inclusive time overlaps draw/frame/submission, readback and fence totals.
  uint64_t vulkan_resolve_count = 0;
  uint64_t vulkan_resolve_us = 0;
  // Actual resolve readback memcpy operations into guest physical memory.
  // Copy time includes handled write faults; bytes count only completed copies.
  uint64_t vulkan_resolve_readback_copy_count = 0;
  uint64_t vulkan_resolve_readback_bytes = 0;
  uint64_t vulkan_resolve_readback_copy_us = 0;
  // Completed explicit resolve readback waits (full/cold/resource resize),
  // including unsuccessful waits.
  // Includes queue submission and cleanup, unlike native fence-call time above.
  // Memexport readback waits are not included. These are nontransactional totals.
  uint64_t vulkan_resolve_readback_wait_count = 0;
  uint64_t vulkan_resolve_readback_wait_us = 0;
  uint64_t vulkan_binding_update_count = 0;
  // Whole UpdateBindings scope, including constants, failed calls and nested
  // vkUpdateDescriptorSets. Reuse/write count successfully retained/written
  // texture STAGE sets, not individual descriptors. Relaxed, not additive.
  uint64_t vulkan_binding_update_us = 0;
  uint64_t vulkan_texture_descriptor_reuse_count = 0;
  uint64_t vulkan_texture_descriptor_write_count = 0;
  uint64_t vulkan_descriptor_update_count = 0;
  uint64_t vulkan_descriptor_update_us = 0;
  // Successfully handled non-MMIO write faults across all guest threads.
  // These times may overlap each other and command-thread frame wall time.
  uint64_t memory_non_mmio_write_fault_count = 0;
  uint64_t memory_non_mmio_write_fault_us = 0;
  uint64_t memory_write_fault_lock_wait_us = 0;
  uint64_t memory_write_fault_query_us = 0;
  uint64_t memory_write_fault_callback_us = 0;
  uint64_t memory_write_fault_already_cleared_count = 0;
  uint64_t memory_watch_arm_calls = 0;
  uint64_t memory_watch_arm_us = 0;
  uint64_t memory_watch_disarm_calls = 0;
  uint64_t memory_watch_disarm_us = 0;
  uint64_t memory_watch_protect_failures = 0;
  uint64_t memory_watch_arm_gap_splits = 0;
  uint64_t memory_watch_disarm_safe_gap_splits = 0;
  uint64_t memory_watch_disarm_gap_lock_misses = 0;
  uint64_t memory_watch_arm_lock_wait_us = 0;
};

class CommandProcessor {
 public:
  enum class SwapPostEffect {
    kNone,
    kFxaa,
    kFxaaExtreme,
  };

  CommandProcessor(GraphicsSystem* graphics_system, system::KernelState* kernel_state);
  virtual ~CommandProcessor();

  uint32_t counter() const { return counter_; }
  void increment_counter() { counter_++; }

  Shader* active_vertex_shader() const { return active_vertex_shader_; }
  Shader* active_pixel_shader() const { return active_pixel_shader_; }

  virtual bool Initialize();
  virtual void Shutdown();

  void CallInThread(std::function<void()> fn);

  virtual void ClearCaches();
  virtual void InvalidateGpuMemory();

  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect GetDesiredSwapPostEffect() const { return swap_post_effect_desired_; }
  void SetDesiredSwapPostEffect(SwapPostEffect swap_post_effect);
  // Implementations must not make assumptions that the front buffer will
  // necessarily be a resolve destination - it may be a texture generated by any
  // means like written to by the CPU or loaded from a file (the disclaimer
  // screen right in the beginning of 4D530AA4 is not a resolved render target,
  // for instance).
  virtual void IssueSwap(uint32_t frontbuffer_ptr, uint32_t frontbuffer_width,
                         uint32_t frontbuffer_height) = 0;

  virtual GraphicsPerformanceDiagnosticSnapshot GetPerformanceDiagnosticSnapshot() const;

  // May be called not only from the command processor thread when the command
  // processor is paused, and the termination of this function may be explicitly
  // awaited.
  virtual void InitializeShaderStorage(const std::filesystem::path& cache_root, uint32_t title_id,
                                       bool blocking);

  virtual void RequestFrameTrace(const std::filesystem::path& root_path);
  virtual void BeginTracing(const std::filesystem::path& root_path);
  virtual void EndTracing();

  virtual void TracePlaybackWroteMemory(uint32_t base_ptr, uint32_t length) = 0;

  void RestoreRegisters(uint32_t first_register, const uint32_t* register_values,
                        uint32_t register_count, bool execute_callbacks);
  void RestoreGammaRamp(const reg::DC_LUT_30_COLOR* new_gamma_ramp_256_entry_table,
                        const reg::DC_LUT_PWL_DATA* new_gamma_ramp_pwl_rgb,
                        uint32_t new_gamma_ramp_rw_component);
  virtual void RestoreEdramSnapshot(const void* snapshot) = 0;

  void InitializeRingBuffer(uint32_t ptr, uint32_t size_log2);
  void EnableReadPointerWriteBack(uint32_t ptr, uint32_t block_size_log2);

  void UpdateWritePointer(uint32_t value);

  void ExecutePacket(uint32_t ptr, uint32_t count);

  bool is_paused() const { return paused_; }
  void Pause();
  void Resume();

  bool Save(::rex::stream::ByteStream* stream);
  bool Restore(::rex::stream::ByteStream* stream);

  // M10-CPU-B: called after every guest interrupt dispatch. While
  // d3d12_wrm_event_wake is on, sets the WAIT_REG_MEM wake event (not from the
  // command processor thread itself). Any thread.
  void NotifyWaitRegMemWake();

 protected:
  // MCLA_WRM line of the current window (command processor thread); `reset`
  // starts a new window.
  std::string WaitRegMemReport(std::string_view kind, std::string_view reason, uint64_t frame,
                               bool reset);

  // Stack-only diagnostic scope: no allocation, logging or per-iteration
  // clock reads. Completion is recorded on early returns and unwinding too.
  // Separate relaxed counters are intentionally not a transactional snapshot;
  // a sample may straddle a completion, and an in-flight scope appears later.
  class ScopedPerformanceDiagnostic {
   public:
    ScopedPerformanceDiagnostic(std::atomic<uint64_t>& completed_count,
                                std::atomic<uint64_t>& elapsed_us) noexcept
        : completed_count_(completed_count),
          elapsed_us_(elapsed_us),
          start_(std::chrono::steady_clock::now()) {}
    ~ScopedPerformanceDiagnostic() noexcept {
      const auto elapsed = std::chrono::duration_cast<std::chrono::microseconds>(
                               std::chrono::steady_clock::now() - start_)
                               .count();
      elapsed_us_.fetch_add(static_cast<uint64_t>(elapsed), std::memory_order_relaxed);
      completed_count_.fetch_add(1, std::memory_order_relaxed);
    }
    ScopedPerformanceDiagnostic(const ScopedPerformanceDiagnostic&) = delete;
    ScopedPerformanceDiagnostic& operator=(const ScopedPerformanceDiagnostic&) = delete;

   private:
    std::atomic<uint64_t>& completed_count_;
    std::atomic<uint64_t>& elapsed_us_;
    const std::chrono::steady_clock::time_point start_;
  };

  struct IndexBufferInfo {
    xenos::IndexFormat format = xenos::IndexFormat::kInt16;
    xenos::Endian endianness = xenos::Endian::kNone;
    uint32_t count = 0;
    uint32_t guest_base = 0;
    size_t length = 0;
  };

  void WorkerThreadMain();
  virtual bool SetupContext() = 0;
  virtual void ShutdownContext() = 0;

  virtual void WriteRegister(uint32_t index, uint32_t value);
  // M11 l100 (cp_reg_write_skip_unchanged / cp_reg_write_skip_verify, set by
  // the backend at every frame start; util/cp_l100_levers.h): the
  // per-register write of the type-0, type-1 and register-range paths. A
  // write that leaves the stored value of a skippable register unchanged
  // returns without the virtual WriteRegister call; with the verify on it
  // takes the normal path, flagged by register_write_would_skip_.
  void WriteRegisterSkipUnchanged(uint32_t index, uint32_t value) {
    if (register_skip_table_ && index < RegisterFile::kRegisterCount &&
        register_skip_table_[index] && register_file_->values[index] == value) {
      if (!register_skip_verify_) {
        ++register_skip_count_;
        if (index >= 0x4000) {
          ++register_skip_const_count_;
        }
        return;
      }
      ++register_would_skip_count_;
      register_write_would_skip_ = true;
      WriteRegister(index, value);
      register_write_would_skip_ = false;
      return;
    }
    WriteRegister(index, value);
  }
  uint32_t ReadRegisterValue(uint32_t index) const;
  virtual void WriteRegistersFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  virtual void WriteRegisterRangeFromRing(memory::RingBuffer* ring, uint32_t base,
                                          uint32_t num_registers);
  void WriteALURangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteFetchRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteBoolRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteLoopRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteREGISTERSRangeFromRing(memory::RingBuffer* ring, uint32_t base, uint32_t num_registers);
  void WriteALURangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteFetchRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteBoolRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteLoopRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);
  void WriteREGISTERSRangeFromMem(uint32_t start_index, uint32_t* base, uint32_t num_registers);

  const reg::DC_LUT_30_COLOR* gamma_ramp_256_entry_table() const {
    return gamma_ramp_256_entry_table_;
  }
  const reg::DC_LUT_PWL_DATA* gamma_ramp_pwl_rgb() const { return gamma_ramp_pwl_rgb_[0]; }
  virtual void OnGammaRamp256EntryTableValueWritten() {}
  virtual void OnGammaRampPWLValueWritten() {}

  virtual void MakeCoherent();
  virtual void PrepareForWait();
  virtual void ReturnFromWait();
  // Called on every iteration of the idle loop (the ring is empty), on the
  // command processor thread. M11-007c: the D3D12 command processor honours
  // a read-back ensure request here (ends the open submission).
  virtual void OnIdlePoll() {}

  // M11-007e deferred fence writes (d3d12_fence_write_deferred); see
  // rex/graphics/util/deferred_fence_writes.h. All on the command processor
  // thread. The base implementation stores at parse time.
  // EVENT_WRITE_SHD: true when the backend queued the store (value already
  // in guest byte order); false = store now.
  virtual bool DeferGuestFenceWrite(uint32_t /*address*/, uint32_t /*value*/) { return false; }
  // Called while deferred_memory_writes_pending_: at every packet boundary
  // (waiting = false) and in every WAIT_REG_MEM poll (waiting = true once
  // the packet really waits, after its first poll).
  virtual void PollDeferredMemoryWrites(bool /*waiting*/) {}
  // M11 l96: the packet-boundary call of the above (a backend may rate-limit
  // it with cp_fence_poll_interval; WAIT_REG_MEM keeps calling the above).
  virtual void PollDeferredMemoryWritesAtPacket() { PollDeferredMemoryWrites(false); }
  // Idle loop, after the spin phase, while deferred_memory_writes_pending_:
  // true when the backend waited itself (bounded, waking on wake too), so
  // the idle loop skips its own ring-only wait.
  virtual bool WaitIdleForDeferredMemoryWrites(rex::thread::WaitHandle* /*wake*/) { return false; }
  // Stores a deferred value (guest byte order) and records it in the trace.
  void StoreDeferredGuestWrite(uint32_t address, uint32_t value);

  uint32_t ExecutePrimaryBuffer(uint32_t start_index, uint32_t end_index);
  virtual void OnPrimaryBufferEnd() {}
  void ExecuteIndirectBuffer(uint32_t ptr, uint32_t length);
  bool ExecutePacket(memory::RingBuffer* reader);
  bool ExecutePacketType0(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType1(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType2(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3(memory::RingBuffer* reader, uint32_t packet);
  bool ExecutePacketType3_ME_INIT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_NOP(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INTERRUPT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_XE_SWAP(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INDIRECT_BUFFER(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_WAIT_REG_MEM(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_REG_RMW(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_REG_TO_MEM(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_MEM_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_COND_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_SHD(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  bool ExecutePacketType3_EVENT_WRITE_EXT(memory::RingBuffer* reader, uint32_t packet,
                                          uint32_t count);
  virtual bool ExecutePacketType3_EVENT_WRITE_ZPD(memory::RingBuffer* reader, uint32_t packet,
                                                  uint32_t count);
  bool ExecutePacketType3Draw(memory::RingBuffer* reader, uint32_t packet, const char* opcode_name,
                              uint32_t viz_query_condition, uint32_t count_remaining);
  bool ExecutePacketType3_DRAW_INDX(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_DRAW_INDX_2(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_SET_CONSTANT2(memory::RingBuffer* reader, uint32_t packet,
                                        uint32_t count);
  bool ExecutePacketType3_LOAD_ALU_CONSTANT(memory::RingBuffer* reader, uint32_t packet,
                                            uint32_t count);
  bool ExecutePacketType3_SET_SHADER_CONSTANTS(memory::RingBuffer* reader, uint32_t packet,
                                               uint32_t count);
  bool ExecutePacketType3_IM_LOAD(memory::RingBuffer* reader, uint32_t packet, uint32_t count);
  bool ExecutePacketType3_IM_LOAD_IMMEDIATE(memory::RingBuffer* reader,

                                            uint32_t packet, uint32_t count);
  bool ExecutePacketType3_INVALIDATE_STATE(memory::RingBuffer* reader, uint32_t packet,
                                           uint32_t count);
  bool ExecutePacketType3_VIZ_QUERY(memory::RingBuffer* reader, uint32_t packet, uint32_t count);

  virtual Shader* LoadShader(xenos::ShaderType shader_type, uint32_t guest_address,
                             const uint32_t* host_address, uint32_t dword_count) = 0;

  virtual bool IssueDraw(xenos::PrimitiveType prim_type, uint32_t index_count,
                         IndexBufferInfo* index_buffer_info, bool major_mode_explicit) = 0;
  virtual bool IssueCopy() = 0;

  // "Actual" is for the command processor thread, to be read by the
  // implementations.
  SwapPostEffect GetActualSwapPostEffect() const { return swap_post_effect_actual_; }

  virtual void InitializeTrace();

  // Shared readback resolve mode with backend legacy-flag alias support.
  ReadbackResolveMode GetReadbackResolveMode(bool legacy_readback_resolve_enabled) const;
  // Shared memexport readback enable state with backend legacy-flag override support.
  bool IsReadbackMemexportEnabled(bool legacy_backend_flag) const;

  memory::Memory* memory_ = nullptr;
  system::KernelState* kernel_state_ = nullptr;
  GraphicsSystem* graphics_system_ = nullptr;
  RegisterFile* register_file_ = nullptr;
  // M11 l100: see WriteRegisterSkipUnchanged (CP thread only).
  const uint8_t* register_skip_table_ = nullptr;
  bool register_skip_verify_ = false;
  bool register_write_would_skip_ = false;
  uint64_t register_skip_count_ = 0;
  uint64_t register_skip_const_count_ = 0;
  uint64_t register_would_skip_count_ = 0;

  TraceWriter trace_writer_;
  enum class TraceState {
    kDisabled,
    kStreaming,
    kSingleFrame,
  };
  TraceState trace_state_ = TraceState::kDisabled;
  std::filesystem::path trace_stream_path_;
  std::filesystem::path trace_frame_path_;

  std::atomic<bool> worker_running_;
  system::object_ref<system::XHostThread> worker_thread_;

  std::queue<std::function<void()>> pending_fns_;

  // MicroEngine binary from PM4_ME_INIT
  std::vector<uint32_t> me_bin_;

  uint32_t counter_ = 0;

  // M11-007e: set by the backend while deferred fence writes are queued.
  bool deferred_memory_writes_pending_ = false;

  uint32_t primary_buffer_ptr_ = 0;
  uint32_t primary_buffer_size_ = 0;

  uint32_t read_ptr_index_ = 0;
  uint32_t read_ptr_update_freq_ = 0;
  uint32_t read_ptr_writeback_ptr_ = 0;

  std::unique_ptr<rex::thread::Event> write_ptr_index_event_;
  std::atomic<uint32_t> write_ptr_index_;

  // M10-CPU-B WAIT_REG_MEM event wake and counters. The event is auto-reset;
  // the window counters are command processor thread only.
  std::unique_ptr<rex::thread::Event> wrm_wake_event_;
  std::atomic<uint32_t> wrm_cp_thread_id_{0};
  // KI-069 freeze watchdog: CpWaitState of the CP thread (0 busy, 1 ring idle,
  // 2 WAIT_REG_MEM); written by the CP thread only.
  std::atomic<uint8_t> cp_wait_state_{0};
  std::atomic<uint64_t> wrm_signals_{0};
  uint64_t wrm_signals_reported_ = 0;
  WrmCounters wrm_window_;
  bool wrm_event_wake_logged_ = false;

  std::atomic<uint64_t> performance_command_ring_idle_us_{0};
  std::atomic<uint64_t> performance_command_wait_reg_mem_us_{0};
  // M10-001: the memory-poll share of performance_command_wait_reg_mem_us_.
  std::atomic<uint64_t> performance_command_wait_reg_mem_memory_us_{0};
  std::atomic<uint64_t> performance_command_primary_buffer_count_{0};
  std::atomic<uint64_t> performance_command_primary_buffer_us_{0};
  std::atomic<uint64_t> performance_command_draw_packet_count_{0};
  std::atomic<uint64_t> performance_command_draw_packet_us_{0};
  std::atomic<uint64_t> performance_command_swap_packet_count_{0};
  std::atomic<uint64_t> performance_command_swap_packet_us_{0};
  std::atomic<uint64_t> performance_command_interrupt_packet_count_{0};
  std::atomic<uint64_t> performance_command_interrupt_packet_us_{0};
  // M11 l96 cp_draw_packet_tsc: draw-packet time measured with the TSC
  // (converted to microseconds in the snapshot with a TSC rate calibrated
  // since the processor was created).
  std::atomic<uint64_t> performance_command_draw_packet_tsc_ticks_{0};
  uint64_t tsc_calibration_tsc_ = 0;
  uint64_t tsc_calibration_ns_ = 0;

  // M11 l96 packet census (command processor thread only; see
  // rex/graphics/util/cp_packet_census.h). Counted always; packets are timed
  // only while packet_perf_ is set (the backend sets it while d3d12_perf_split
  // is on): draw, WAIT_REG_MEM and swap packets every time, the other classes
  // on a 1-in-16 sample, exclusive of the perf-split regions inside them.
  rex::perf::PerfPacketCounters packet_counters_;
  CpPacketSampler packet_sampler_;
  rex::perf::PerfSplitAccumulator* packet_perf_ = nullptr;
  // cp_draw_packet_tsc (latched by the backend at every frame start): the
  // draw-packet diagnostic uses the TSC instead of two steady_clock reads.
  bool draw_packet_tsc_ = false;
  // True during the LoadShader call of a pointer-based IM_LOAD.
  bool shader_load_pointer_based_ = false;
  struct PacketTiming {
    rex::perf::PerfSplitAccumulator* perf = nullptr;
    uint64_t start = 0;
    uint64_t charged = 0;
    bool on = false;
  };
  PacketTiming BeginPacketTiming(rex::perf::PerfPacketClass packet_class);
  void EndPacketTiming(rex::perf::PerfPacketClass packet_class, const PacketTiming& timing);

  // Some titles submit writes beyond the emulated register file range in PM4
  // packets. Preserve these values so dependent packet logic can still observe
  // them instead of dropping the write entirely.
  std::unordered_map<uint32_t, uint32_t> extended_register_values_;

  uint64_t bin_select_ = 0xFFFFFFFFull;
  uint64_t bin_mask_ = 0xFFFFFFFFull;

  Shader* active_vertex_shader_ = nullptr;
  Shader* active_pixel_shader_ = nullptr;

  bool paused_ = false;

  // By default (such as for tools), post-processing is disabled.
  // "Desired" is for the external thread managing the post-processing effect.
  SwapPostEffect swap_post_effect_desired_ = SwapPostEffect::kNone;
  SwapPostEffect swap_post_effect_actual_ = SwapPostEffect::kNone;

  // Set by backend command processors to their legacy memexport readback cvar
  // name (for explicit-override compatibility).
  const char* legacy_readback_memexport_cvar_name_ = nullptr;

 private:
  reg::DC_LUT_30_COLOR gamma_ramp_256_entry_table_[256] = {};
  reg::DC_LUT_PWL_DATA gamma_ramp_pwl_rgb_[128][3] = {};
  uint32_t gamma_ramp_rw_component_ = 0;
};

}  // namespace rex::graphics
