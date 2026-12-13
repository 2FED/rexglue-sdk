/**
 ******************************************************************************
 * Xenia : Xbox 360 Emulator Research Project                                 *
 ******************************************************************************
 * Copyright 2021 Ben Vanik. All rights reserved.                             *
 * Released under the BSD license - see LICENSE in the root for more details. *
 ******************************************************************************
 *
 * @modified    Tom Clay, 2026 - Adapted for ReXGlue runtime
 */

#pragma once

#include <algorithm>
#include <atomic>
#include <array>
#include <cstddef>
#include <cstdint>
#include <deque>
#include <functional>
#include <memory>
#include <unordered_map>
#include <utility>
#include <vector>

#include <rex/assert.h>
#include <rex/graphics/d3d12/shared_memory.h>
#include <rex/graphics/d3d12/texture_cache.h>
#include <rex/graphics/flags.h>
#include <rex/graphics/pipeline/render_target/cache.h>
#include <rex/graphics/trace_writer.h>
#include <rex/graphics/util/draw.h>
#include <rex/graphics/util/draw_extent_rect.h>
#include <rex/graphics/util/transfer_census.h>
#include <rex/graphics/util/transfer_diagnostics.h>
#include <rex/graphics/util/transfer_elision.h>
#include <rex/graphics/util/verify_query_budget.h>
#include <rex/graphics/xenos.h>
#include <rex/memory.h>
#include <rex/ui/d3d12/d3d12_cpu_descriptor_pool.h>
#include <rex/ui/d3d12/d3d12_provider.h>
#include <rex/ui/d3d12/d3d12_upload_buffer_pool.h>
#include <rex/ui/d3d12/d3d12_util.h>
namespace rex::graphics::d3d12 {

class D3D12CommandProcessor;

class D3D12RenderTargetCache final : public RenderTargetCache {
 public:
  D3D12RenderTargetCache(const RegisterFile& register_file, const memory::Memory& memory,
                         TraceWriter& trace_writer, uint32_t draw_resolution_scale_x,
                         uint32_t draw_resolution_scale_y, D3D12CommandProcessor& command_processor,
                         bool bindless_resources_used)
      : RenderTargetCache(register_file, memory, &trace_writer, draw_resolution_scale_x,
                          draw_resolution_scale_y),
        command_processor_(command_processor),
        trace_writer_(trace_writer),
        bindless_resources_used_(bindless_resources_used) {}
  ~D3D12RenderTargetCache() override;

  bool Initialize();
  void Shutdown(bool from_destructor = false);
  void EmitRenderAuditSummaries(const char* phase);
  // l99 MCLA_VRAM_SDK: host render target bytes (tracked at creation and
  // destruction) and the EDRAM buffer.
  uint64_t HostRenderTargetBytes() const;
  uint64_t EdramBufferBytes() const { return edram_buffer_bytes_; }
  // MCLA-R l122 (gpu_edram_extended): whether the extended EDRAM was requested
  // at start-up, why it was refused ("" when not refused or not requested),
  // and the levers this cache forces off in the extended mode (comma list,
  // "none" in the standard mode). For the MCLA_EDRAM v=1 start-up line.
  // MCLA-R l123: "none" in both modes (no lever is forced off any more).
  bool edram_extended_requested() const { return edram_extended_requested_; }
  const char* edram_extended_refusal() const { return edram_extended_refusal_; }
  std::string EdramLeversForcedOff() const;

  void CompletedSubmissionUpdated();
  void BeginSubmission();

  Path GetPath() const override { return path_; }

  bool Update(bool is_rasterization_done, reg::RB_DEPTHCONTROL normalized_depth_control,
              uint32_t normalized_color_mask, const Shader& vertex_shader) override;

  void InvalidateCommandListRenderTargets() {
    are_current_command_list_render_targets_valid_ = false;
  }

  // M11 l107 (MCLA_XFER, d3d12_stencil_transfer_uniform; transfer_census.h).
  // Before the render-target update of a guest draw: whether it is a
  // rectangle list (the census trigger; the scissor is read only when a
  // transfer happens).
  // M11 l108: also starts the transfer-elision state of the draw.
  void SetXferDrawPrimitive(bool rectangle_list) {
    xfer_draw_rectangle_list_ = rectangle_list;
    elide_desc_ = ElideDescriptor();
    elide_evaluated_ = false;
    elide_applied_ = false;
    elide_query_open_ = false;
    // M11 l110 (d3d12_draw_extent_from_rect).
    extent_state_valid_ = false;
    extent_bound_ = ExtentBound();
    extent_bounded_ = false;
  }
  // M11 l108 (d3d12_transfer_elide_full_overwrite, transfer_elision.h).
  // Whether the elision or its verify is on (the proof is evaluated only
  // then).
  bool ElideActive() const;
  // A rectangle-list draw whose render-target update the l101 memo skipped.
  void NoteElideMemoHit();
  // The draw after the update was not issued: performs the transfers the
  // elision left out (all of the update's transfers again; idempotent).
  void RestoreElidedTransfers();
  // Around the draw command, the occlusion queries of the verifies (M11 l108
  // elision, M11 l110 draw extent; guest_query_active: a guest occlusion
  // query is open, D3D12 queries do not nest). DrawVerifyBegin returns the
  // number of parts to issue the draw command in: 1, or 2 when the draw
  // extent verify splits it at the bound (parts_out: the host scissor of each
  // part; the second holds the rows below the bound, which must receive no
  // sample). Each part between DrawVerifyBeginPart and DrawVerifyEndPart, then
  // DrawVerifyEnd.
  uint32_t DrawVerifyBegin(bool guest_query_active, const D3D12_RECT& scissor,
                           D3D12_RECT* parts_out);
  void DrawVerifyBeginPart(uint32_t part);
  void DrawVerifyEndPart(uint32_t part);
  void DrawVerifyEnd();
  // M11 l110 (d3d12_draw_extent_from_rect, draw_extent_rect.h): whether the
  // bound or its verify is on; the MCLA_XFER_EXTENT v=1 line of a perf-split
  // window (empty while both are off), resetting the window.
  bool ExtentActive() const;
  std::string TakeExtentWindowLine(std::string_view reason, uint64_t seq, uint64_t frames);
  // M11 l112 (KI-084, extent_below_audit.h): after MCLA_XFER_EXTENT, the
  // MCLA_XFER_BELOW v=1 line (the most frequent reads of rows a bound left with
  // another owner) and the first MCLA_XFER_BELOW_READ v=1 events of the session.
  // Empty while the bound and its verify are off.
  std::vector<std::string> TakeBelowLines(std::string_view reason, uint64_t seq);
  // M11 l113 (KI-084): performs the queued transfers of completed deferred
  // claims (RenderTargetCache::deferred_claim_transfers), outside the draw's
  // own transfers (no elision, no extent counters).
  void FlushDeferredClaimTransfers();
  // The MCLA_XFER_ELIDE v=1 line of a perf-split window (empty while the
  // elision and its verify are off); resets the window.
  std::string TakeElideWindowLine(std::string_view reason, uint64_t seq, uint64_t frames);
  // After the render-target update of a guest draw (also when the l101 memo
  // skipped it): the bound render targets this draw may write (write
  // sequences of the census) and the stencil bits it may write (uniform
  // stencil tracking). stencil_write_mask: front | back write masks.
  void OnDrawRenderTargetWrites(reg::RB_DEPTHCONTROL normalized_depth_control,
                                uint32_t normalized_color_mask, uint8_t stencil_write_mask);
  // The MCLA_XFER v=1 line of a perf-split window; resets the window.
  std::string TakeXferWindowLine(std::string_view reason, uint64_t seq, uint64_t frames,
                                 double color_ms_pf, double depth_ms_pf);
  // M11 l109 (transfer_diagnostics.h): whether the next-event tracking runs
  // (d3d12_transfer_trigger_profile or d3d12_stencil_transfer_lazy_verify,
  // latched at initialization); every guest draw after its render-target
  // update; the MCLA_XFER_REFUSE / MCLA_XFER_TRIG / MCLA_XFER_LAZY lines of a
  // perf-split window (each only while its switch is on); resets the window.
  bool XferTrackActive() const { return xfer_track_enabled_; }
  void OnDrawXferTrack(const XferDrawClass& draw_class);
  std::vector<std::string> TakeXferDiagnosticLines(std::string_view reason, uint64_t seq,
                                                   uint64_t frames, double color_ms_pf,
                                                   double depth_ms_pf);

  bool msaa_2x_supported() const { return msaa_2x_supported_; }

  void WriteEdramRawSRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  void WriteEdramRawUAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle);
  void WriteEdramUintPow2SRVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                       uint32_t element_size_bytes_pow2);
  void WriteEdramUintPow2UAVDescriptor(D3D12_CPU_DESCRIPTOR_HANDLE handle,
                                       uint32_t element_size_bytes_pow2);

  // Performs the resolve to a shared memory area according to the current
  // register values, and also clears the render targets if needed. Must be in a
  // frame for calling.
  bool Resolve(const memory::Memory& memory, D3D12SharedMemory& shared_memory,
               D3D12TextureCache& texture_cache, uint32_t& written_address_out,
               uint32_t& written_length_out);

  // Geometry of the last resolve whose resolve info was valid, for the
  // d3d12_livery_diag diagnostics (MCLA KI-047). Addresses, sizes and formats
  // only.
  struct LastResolveDiagInfo {
    uint32_t copy_dest_base = 0;
    uint32_t copy_dest_extent_start = 0;
    uint32_t copy_dest_extent_length = 0;
    // Resolve rectangle in guest pixels.
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t copy_dest_format = 0;
    // RB_COPY_CONTROL copy_src_select: 0-3 color render target, 4 depth.
    uint32_t copy_src_select = 0;
    // EDRAM base (tiles) of the source render target.
    uint32_t source_edram_base = 0;
  };
  const LastResolveDiagInfo& last_resolve_diag_info() const { return last_resolve_diag_info_; }

  // Returns true if any downloads were submitted to the command processor.
  bool InitializeTraceSubmitDownloads();
  void InitializeTraceCompleteDownloads();
  void RestoreEdramSnapshot(const void* snapshot);

  // For host render targets.

  bool gamma_render_target_as_unorm16() const { return gamma_render_target_as_unorm16_; }

  // Using R16G16[B16A16]_SNORM, which are -1...1, not the needed -32...32.
  // Persistent data doesn't depend on this, so can be overriden by per-game
  // configuration.
  bool IsFixed16TruncatedToMinus1To1() const {
    return GetPath() == Path::kHostRenderTargets && !REXCVAR_GET(snorm16_render_target_full_range);
  }

  bool depth_float24_round() const { return depth_float24_round_; }
  bool depth_float24_convert_in_pixel_shader() const {
    return depth_float24_convert_in_pixel_shader_;
  }

  DXGI_FORMAT GetColorResourceDXGIFormat(xenos::ColorRenderTargetFormat format) const;
  DXGI_FORMAT GetColorDrawDXGIFormat(xenos::ColorRenderTargetFormat format) const;
  DXGI_FORMAT GetColorOwnershipTransferDXGIFormat(xenos::ColorRenderTargetFormat format,
                                                  bool* is_integer_out = nullptr) const;
  static DXGI_FORMAT GetDepthResourceDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthDSVDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthSRVDepthDXGIFormat(xenos::DepthRenderTargetFormat format);
  static DXGI_FORMAT GetDepthSRVStencilDXGIFormat(xenos::DepthRenderTargetFormat format);

 protected:
  uint32_t GetMaxRenderTargetWidth() const override { return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION; }
  uint32_t GetMaxRenderTargetHeight() const override {
    return D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
  }

  RenderTarget* CreateRenderTarget(RenderTargetKey key) override;

  bool IsHostDepthEncodingDifferent(xenos::DepthRenderTargetFormat format) const override;

  bool IsGammaFormatHostStorageSeparate() const override;

  void RequestPixelShaderInterlockBarrier() override;

 private:
  enum class EdramBufferModificationStatus {
    // The values are ordered by how strong the barrier conditions are.
    // No uncommitted ROV/UAV writes.
    kUnmodified,
    // Need to commit before the next ROV usage with overlap.
    kAsROV,
    // Need to commit before any next ROV usage.
    kAsUAV,
  };
  void TransitionEdramBuffer(D3D12_RESOURCE_STATES new_state);
  void MarkEdramBufferModified(
      EdramBufferModificationStatus modification_status = EdramBufferModificationStatus::kAsUAV);
  void CommitEdramBufferUAVWrites(
      EdramBufferModificationStatus commit_status = EdramBufferModificationStatus::kAsROV);

  D3D12CommandProcessor& command_processor_;
  TraceWriter& trace_writer_;
  bool bindless_resources_used_;

  Path path_ = Path::kHostRenderTargets;

  // For host render targets, an EDRAM-sized scratch buffer for:
  // - Guest render target data copied from host render targets during copying
  //   in resolves and in frame trace creation.
  // - Host float32 depth in ownership transfers when the host depth texture and
  //   the destination are the same.
  // For rasterizer-ordered view, the buffer containing the EDRAM data.
  // (Note that if a hybrid RTV / DSV + ROV approach to color render targets is
  //  added, which is, however, unlikely as it would have very complicated
  //  interaction with depth / stencil testing, host depth will need to be
  //  copied to a different buffer - the same range may have ROV-owned color and
  //  host float32 depth at the same time).
  ID3D12Resource* edram_buffer_ = nullptr;
  uint64_t edram_buffer_bytes_ = 0;  // l99
  D3D12_RESOURCE_STATES edram_buffer_state_;
  EdramBufferModificationStatus edram_buffer_modification_status_ =
      EdramBufferModificationStatus::kUnmodified;

  // Non-shader-visible descriptor heap containing pre-created SRV and UAV
  // descriptors of the EDRAM buffer, for faster binding (by copying rather
  // than creation).
  enum class EdramBufferDescriptorIndex : uint32_t {
    kRawSRV,
    kR32UintSRV,
    kR32G32UintSRV,
    kR32G32B32A32UintSRV,
    kRawUAV,
    kR32UintUAV,
    kR32G32UintUAV,
    kR32G32B32A32UintUAV,

    kCount,
  };
  ID3D12DescriptorHeap* edram_buffer_descriptor_heap_ = nullptr;
  D3D12_CPU_DESCRIPTOR_HANDLE edram_buffer_descriptor_heap_start_;

  // Resolve copying root signature and pipelines.
  // Parameter 0 - draw_util::ResolveCopyShaderConstants or its ::DestRelative.
  // Parameter 1 - destination (shared memory or a part of it).
  // Parameter 2 - source (EDRAM).
  ID3D12RootSignature* resolve_copy_root_signature_ = nullptr;
  struct ResolveCopyShaderCode {
    const void* unscaled;
    size_t unscaled_size;
    const void* scaled;
    size_t scaled_size;
  };
  static const ResolveCopyShaderCode
      kResolveCopyShaders[size_t(draw_util::ResolveCopyShaderIndex::kCount)];
  // MCLA-R l122: the same shaders built with XE_EDRAM_EXTENDED (base bit 11 and
  // the wrap period read from the resolve constants), used only in the
  // extended EDRAM mode (shaders/bytecode/d3d12_5_1_edram_extended).
  static const ResolveCopyShaderCode
      kResolveCopyShadersEdramExtended[size_t(draw_util::ResolveCopyShaderIndex::kCount)];
  ID3D12PipelineState* resolve_copy_pipelines_[size_t(draw_util::ResolveCopyShaderIndex::kCount)] =
      {};

  // For traces.
  ID3D12Resource* edram_snapshot_download_buffer_ = nullptr;
  std::unique_ptr<ui::d3d12::D3D12UploadBufferPool> edram_snapshot_restore_pool_;

  // For host render targets.

  class D3D12RenderTarget final : public RenderTarget {
   public:
    // descriptor_load_separate is present when the DXGI formats are different
    // for drawing and bit-exact loading (for NaN pattern preservation across
    // EDRAM tile ownership transfers in floating-point formats, and to
    // distinguish between two -1 representations in snorm formats).
    D3D12RenderTarget(RenderTargetKey key, ID3D12Resource* resource,
                      ui::d3d12::D3D12CpuDescriptorPool::Descriptor&& descriptor_draw,
                      ui::d3d12::D3D12CpuDescriptorPool::Descriptor&& descriptor_load_separate,
                      ui::d3d12::D3D12CpuDescriptorPool::Descriptor&& descriptor_srv,
                      ui::d3d12::D3D12CpuDescriptorPool::Descriptor&& descriptor_srv_stencil,
                      D3D12_RESOURCE_STATES resource_state)
        : RenderTarget(key),
          resource_(resource),
          descriptor_draw_(std::move(descriptor_draw)),
          descriptor_load_separate_(std::move(descriptor_load_separate)),
          descriptor_srv_(std::move(descriptor_srv)),
          descriptor_srv_stencil_(std::move(descriptor_srv_stencil)),
          resource_state_(resource_state) {}

    ~D3D12RenderTarget() override;

    ID3D12Resource* resource() const { return resource_.Get(); }
    // l99: the resource's allocation size, added to the process-wide render
    // target total (subtracted again by the destructor).
    void TrackBytes(uint64_t bytes);
    const ui::d3d12::D3D12CpuDescriptorPool::Descriptor& descriptor_draw() const {
      return descriptor_draw_;
    }
    const ui::d3d12::D3D12CpuDescriptorPool::Descriptor& descriptor_srv() const {
      return descriptor_srv_;
    }
    const ui::d3d12::D3D12CpuDescriptorPool::Descriptor& descriptor_srv_stencil() const {
      return descriptor_srv_stencil_;
    }
    const ui::d3d12::D3D12CpuDescriptorPool::Descriptor& descriptor_load_separate() const {
      return descriptor_load_separate_;
    }

    D3D12_RESOURCE_STATES SetResourceState(D3D12_RESOURCE_STATES new_state) {
      D3D12_RESOURCE_STATES old_state = resource_state_;
      resource_state_ = new_state;
      return old_state;
    }

    uint32_t temporary_srv_descriptor_index() const { return temporary_srv_descriptor_index_; }
    void SetTemporarySRVDescriptorIndex(uint32_t index) { temporary_srv_descriptor_index_ = index; }
    uint32_t temporary_srv_descriptor_index_stencil() const {
      return temporary_srv_descriptor_index_stencil_;
    }
    void SetTemporarySRVDescriptorIndexStencil(uint32_t index) {
      temporary_srv_descriptor_index_stencil_ = index;
    }
    uint32_t temporary_sort_index() const { return temporary_sort_index_; }
    void SetTemporarySortIndex(uint32_t index) { temporary_sort_index_ = index; }

    // M11 l107: the uniform stencil state (depth only), the census write
    // sequence (the cache's sequence number of the last possible write: a
    // draw with writes while bound, a transfer into it, a resolve clear) and
    // the write sequence at its last resolve dump.
    StencilUniformState& stencil_uniform() { return stencil_uniform_; }
    uint64_t write_seq() const { return write_seq_; }
    void SetWriteSeq(uint64_t seq) { write_seq_ = seq; }
    bool DumpedSinceWrite() const { return dumped_seq_ == write_seq_; }
    void MarkDumped() { dumped_seq_ = write_seq_; }

   private:
    StencilUniformState stencil_uniform_;
    uint64_t write_seq_ = 0;
    uint64_t dumped_seq_ = UINT64_MAX;
    Microsoft::WRL::ComPtr<ID3D12Resource> resource_;
    uint64_t tracked_bytes_ = 0;
    ui::d3d12::D3D12CpuDescriptorPool::Descriptor descriptor_draw_;
    ui::d3d12::D3D12CpuDescriptorPool::Descriptor descriptor_load_separate_;
    // Texture SRV non-shader-visible descriptors, to prepare shader-visible
    // descriptors faster, by copying rather than by creating every time.
    // TODO(Triang3l): With bindless resources, persistently store them in the
    // heap.
    ui::d3d12::D3D12CpuDescriptorPool::Descriptor descriptor_srv_;
    ui::d3d12::D3D12CpuDescriptorPool::Descriptor descriptor_srv_stencil_;
    D3D12_RESOURCE_STATES resource_state_;
    // Temporary storage for indices in operations like transfers and dumps.
    uint32_t temporary_srv_descriptor_index_ = UINT32_MAX;
    uint32_t temporary_srv_descriptor_index_stencil_ = UINT32_MAX;
    uint32_t temporary_sort_index_ = 0;
  };

  enum TransferCBVRegister : uint32_t {
    kTransferCBVRegisterStencilMask,
    kTransferCBVRegisterAddress,
    kTransferCBVRegisterHostDepthAddress,
  };
  enum TransferSRVRegister : uint32_t {
    kTransferSRVRegisterColor,
    kTransferSRVRegisterDepth,
    kTransferSRVRegisterStencil,
    kTransferSRVRegisterHostDepth,
    kTransferSRVRegisterCount,
  };
  enum TransferUsedRootParameter : uint32_t {
    // Changed 8 times per transfer.
    kTransferUsedRootParameterStencilMaskConstant,
    kTransferUsedRootParameterColorSRV,
    // Mutually exclusive with ColorSRV.
    kTransferUsedRootParameterDepthSRV,
    // Mutually exclusive with ColorSRV.
    kTransferUsedRootParameterStencilSRV,
    // May happen to be the same for different sources.
    kTransferUsedRootParameterAddressConstant,
    kTransferUsedRootParameterHostDepthSRV,
    kTransferUsedRootParameterHostDepthAddressConstant,
    kTransferUsedRootParameterCount,

    kTransferUsedRootParameterStencilMaskConstantBit =
        uint32_t(1) << kTransferUsedRootParameterStencilMaskConstant,
    kTransferUsedRootParameterColorSRVBit = uint32_t(1) << kTransferUsedRootParameterColorSRV,
    kTransferUsedRootParameterDepthSRVBit = uint32_t(1) << kTransferUsedRootParameterDepthSRV,
    kTransferUsedRootParameterStencilSRVBit = uint32_t(1) << kTransferUsedRootParameterStencilSRV,
    kTransferUsedRootParameterAddressConstantBit = uint32_t(1)
                                                   << kTransferUsedRootParameterAddressConstant,
    kTransferUsedRootParameterHostDepthSRVBit = uint32_t(1)
                                                << kTransferUsedRootParameterHostDepthSRV,
    kTransferUsedRootParameterHostDepthAddressConstantBit =
        uint32_t(1) << kTransferUsedRootParameterHostDepthAddressConstant,

    kTransferUsedRootParametersDescriptorMask =
        kTransferUsedRootParameterColorSRVBit | kTransferUsedRootParameterDepthSRVBit |
        kTransferUsedRootParameterStencilSRVBit | kTransferUsedRootParameterHostDepthSRVBit,
  };
  enum class TransferRootSignatureIndex {
    kColor,
    kDepth,
    kDepthStencil,
    kColorToStencilBit,
    kStencilToStencilBit,
    kColorAndHostDepth,
    kDepthAndHostDepth,
    kDepthStencilAndHostDepth,
    kCount,
  };
  static const uint32_t kTransferUsedRootParameters[size_t(TransferRootSignatureIndex::kCount)];
  enum class TransferMode : uint32_t {
    // 1 SRV (color texture), source constant.
    kColorToDepth,
    // 1 SRV (color texture), source constant.
    kColorToColor,

    // 1 or 2 SRVs (depth texture, stencil texture if SV_StencilRef is
    // supported), source constant.
    kDepthToDepth,
    // 2 SRVs (depth texture, stencil texture), source constant.
    kDepthToColor,

    // 1 SRV (color texture), mask constant (most frequently changed, 8 times
    // per transfer), source constant.
    kColorToStencilBit,
    // 1 SRV (stencil texture), mask constant, source constant.
    kDepthToStencilBit,

    // Two-source modes, using the host depth if it, when converted to the guest
    // format, matches what's in the owner source (not modified, keep host
    // precision), or the guest data otherwise (significantly modified, possibly
    // cleared). Stencil for SV_StencilRef is always taken from the guest
    // source.

    // 2 SRVs (color texture, host depth texture or buffer), source constant,
    // host depth source constant.
    kColorAndHostDepthToDepth,
    // When using different source and destination depth formats. 2 or 3 SRVs
    // (depth texture, stencil texture if SV_StencilRef is supported, host depth
    // texture or buffer), source constant, host depth source constant.
    kDepthAndHostDepthToDepth,

    kCount,
  };
  enum class TransferOutput {
    kColor,
    kDepth,
    // With this output, kTransferCBVRegisterStencilMask is used.
    kStencilBit,
  };
  struct TransferModeInfo {
    TransferOutput output;
    TransferRootSignatureIndex root_signature_no_stencil_ref;
    TransferRootSignatureIndex root_signature_with_stencil_ref;
  };
  static const TransferModeInfo kTransferModes[size_t(TransferMode::kCount)];

  union TransferShaderKey {
    uint32_t key;
    struct {
      xenos::MsaaSamples dest_msaa_samples : xenos::kMsaaSamplesBits;
      uint32_t dest_resource_format : xenos::kRenderTargetFormatBits;
      xenos::MsaaSamples source_msaa_samples : xenos::kMsaaSamplesBits;
      // Always 1x when host_depth_source_is_copy is true not to create the same
      // pipeline for different MSAA sample counts as it doesn't matter in this
      // case.
      xenos::MsaaSamples host_depth_source_msaa_samples : xenos::kMsaaSamplesBits;
      uint32_t source_resource_format : xenos::kRenderTargetFormatBits;
      // If host depth is also fetched, whether it's pre-copied to the EDRAM
      // buffer (but since it's just a scratch buffer, with tiles laid out
      // linearly with the same pitch as in the original render target; also no
      // swapping of 40-sample columns as opposed to the host render target -
      // this is done only for the color source).
      uint32_t host_depth_source_is_copy : 1;

      // Last bits because this affects the root signature - after sorting, only
      // change it as fewer times as possible. Depth buffers have an additional
      // stencil SRV.
      static_assert(size_t(TransferMode::kCount) <= (size_t(1) << 3));
      TransferMode mode : 3;
    };

    TransferShaderKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const TransferShaderKey& key) const {
        return std::hash<uint32_t>{}(key.key);
      }
    };
    bool operator==(const TransferShaderKey& other_key) const { return key == other_key.key; }
    bool operator!=(const TransferShaderKey& other_key) const { return !(*this == other_key); }
    bool operator<(const TransferShaderKey& other_key) const { return key < other_key.key; }
  };

  union TransferAddressConstant {
    uint32_t constant;
    struct {
      // All in tiles.
      uint32_t dest_pitch : xenos::kEdramPitchTilesBits;
      uint32_t source_pitch : xenos::kEdramPitchTilesBits;
      // Destination base in tiles minus source base in tiles (not vice versa
      // because this is a transform of the coordinate system, not addresses
      // themselves).
      // + 1 bit because this is a signed difference between two EDRAM bases.
      // 0 for host_depth_source_is_copy (ignored in this case anyway as
      // destination == source anyway).
      int32_t source_to_dest : xenos::kEdramBaseTilesBits + 1;
    };
    TransferAddressConstant() : constant(0) { static_assert_size(*this, sizeof(constant)); }
    bool operator==(const TransferAddressConstant& other_constant) const {
      return constant == other_constant.constant;
    }
    bool operator!=(const TransferAddressConstant& other_constant) const {
      return !(*this == other_constant);
    }
  };

  struct TransferInvocation {
    Transfer transfer;
    TransferShaderKey shader_key;
    // M11 l107 (d3d12_stencil_transfer_uniform): the stencil bits whose
    // per-bit passes run (0xFF normally); a verify invocation draws only
    // occlusion-counted checks of the bits in stencil_pass_mask against
    // stencil_verify_value (d3d12_stencil_transfer_uniform_verify).
    uint8_t stencil_pass_mask = 0xFF;
    bool stencil_verify = false;
    uint8_t stencil_verify_value = 0;
    TransferInvocation(const Transfer& transfer, const TransferShaderKey& shader_key)
        : transfer(transfer), shader_key(shader_key) {}
    bool operator<(const TransferInvocation& other_invocation) const {
      // TODO(Triang3l): See if it may be better to sort by the source in the
      // first place, especially when reading the same data multiple times (like
      // to write the stencil bits after depth) for better read locality.
      // Sort by the shader key primarily to reduce pipeline state (context)
      // switches.
      if (shader_key != other_invocation.shader_key) {
        return shader_key < other_invocation.shader_key;
      }
      if (stencil_verify != other_invocation.stencil_verify) {
        return !stencil_verify;
      }
      if (stencil_pass_mask != other_invocation.stencil_pass_mask) {
        return stencil_pass_mask > other_invocation.stencil_pass_mask;
      }
      // Host depth render targets are changed rarely if they exist, won't save
      // many binding changes, ignore them for simplicity (their existence is
      // caught by the shader key change).
      assert_not_null(transfer.source);
      assert_not_null(other_invocation.transfer.source);
      uint32_t source_index =
          static_cast<const D3D12RenderTarget*>(transfer.source)->temporary_sort_index();
      uint32_t other_source_index =
          static_cast<const D3D12RenderTarget*>(other_invocation.transfer.source)
              ->temporary_sort_index();
      if (source_index != other_source_index) {
        return source_index < other_source_index;
      }
      return transfer.start_tiles < other_invocation.transfer.start_tiles;
    }
    bool CanBeMergedIntoOneDraw(const TransferInvocation& other_invocation) const {
      return shader_key == other_invocation.shader_key &&
             transfer.AreSourcesSame(other_invocation.transfer) && !stencil_verify &&
             !other_invocation.stencil_verify &&
             stencil_pass_mask == other_invocation.stencil_pass_mask;
    }
  };

  enum {
    kHostDepthStoreRootParameterConstants,
    kHostDepthStoreRootParameterSource,
    kHostDepthStoreRootParameterDest,
    kHostDepthStoreRootParameterCount,
  };

  union DumpPipelineKey {
    uint32_t key;
    struct {
      xenos::MsaaSamples msaa_samples : 2;
      uint32_t resource_format : 4;
      // Last bit because this affects the root signature - after sorting, only
      // change it at most once. Depth buffers have an additional stencil SRV.
      uint32_t is_depth : 1;
    };

    DumpPipelineKey() : key(0) { static_assert_size(*this, sizeof(key)); }

    struct Hasher {
      size_t operator()(const DumpPipelineKey& key) const { return std::hash<uint32_t>{}(key.key); }
    };
    bool operator==(const DumpPipelineKey& other_key) const { return key == other_key.key; }
    bool operator!=(const DumpPipelineKey& other_key) const { return !(*this == other_key); }
    bool operator<(const DumpPipelineKey& other_key) const { return key < other_key.key; }

    xenos::ColorRenderTargetFormat GetColorFormat() const {
      assert_false(is_depth);
      return xenos::ColorRenderTargetFormat(resource_format);
    }
    xenos::DepthRenderTargetFormat GetDepthFormat() const {
      assert_true(is_depth);
      return xenos::DepthRenderTargetFormat(resource_format);
    }
  };

  union DumpOffsets {
    uint32_t offsets;
    struct {
      // May be beyond the EDRAM tile count in case of EDRAM addressing
      // wrapping, thus + 1 bit.
      // MCLA-R l122: the standard-mode layout only; DumpRenderTargets packs
      // `offsets` with edram_ext::PackDumpOffsets at edram_base_tiles_bits()
      // (12 + 11 bits standard = this layout, 13 + 12 extended), and the dump
      // shader extracts the same widths.
      uint32_t dispatch_first_tile : xenos::kEdramBaseTilesBits + 1;
      uint32_t source_base_tiles : xenos::kEdramBaseTilesBits;
    };
    DumpOffsets() : offsets(0) { static_assert_size(*this, sizeof(offsets)); }
    bool operator==(const DumpOffsets& other_offsets) const {
      return offsets == other_offsets.offsets;
    }
    bool operator!=(const DumpOffsets& other_offsets) const { return !(*this == other_offsets); }
  };

  union DumpPitches {
    uint32_t pitches;
    struct {
      // Both in tiles.
      uint32_t dest_pitch : xenos::kEdramPitchTilesBits;
      uint32_t source_pitch : xenos::kEdramPitchTilesBits;
    };
    DumpPitches() : pitches(0) { static_assert_size(*this, sizeof(pitches)); }
    bool operator==(const DumpPitches& other_pitches) const {
      return pitches == other_pitches.pitches;
    }
    bool operator!=(const DumpPitches& other_pitches) const { return !(*this == other_pitches); }
  };

  enum DumpCbuffer : uint32_t {
    kDumpCbufferOffsets,
    kDumpCbufferPitches,
    kDumpCbufferCount,
  };

  enum DumpRootParameter : uint32_t {
    // May be changed multiple times for the same source.
    kDumpRootParameterOffsets,
    // One resolve may need multiple sources.
    kDumpRootParameterSource,

    // May be different for different sources.
    kDumpRootParameterColorPitches = kDumpRootParameterSource + 1,
    // Only changed between 32bpp and 64bpp.
    kDumpRootParameterColorEdram,

    kDumpRootParameterColorCount,

    // Same change frequency than the source (though currently the command
    // processor can't contiguously allocate multiple descriptors with bindless,
    // when such functionality is added, switch to one root signature).
    kDumpRootParameterDepthStencil = kDumpRootParameterSource + 1,
    kDumpRootParameterDepthPitches,
    kDumpRootParameterDepthEdram,

    kDumpRootParameterDepthCount,
  };

  struct DumpInvocation {
    ResolveCopyDumpRectangle rectangle;
    DumpPipelineKey pipeline_key;
    DumpInvocation(const ResolveCopyDumpRectangle& rectangle, const DumpPipelineKey& pipeline_key)
        : rectangle(rectangle), pipeline_key(pipeline_key) {}
    bool operator<(const DumpInvocation& other_invocation) const {
      // Sort by the pipeline key primarily to reduce pipeline state (context)
      // switches.
      if (pipeline_key != other_invocation.pipeline_key) {
        return pipeline_key < other_invocation.pipeline_key;
      }
      assert_not_null(rectangle.render_target);
      uint32_t render_target_index =
          static_cast<const D3D12RenderTarget*>(rectangle.render_target)->temporary_sort_index();
      const ResolveCopyDumpRectangle& other_rectangle = other_invocation.rectangle;
      uint32_t other_render_target_index =
          static_cast<const D3D12RenderTarget*>(other_rectangle.render_target)
              ->temporary_sort_index();
      if (render_target_index != other_render_target_index) {
        return render_target_index < other_render_target_index;
      }
      if (rectangle.row_first != other_rectangle.row_first) {
        return rectangle.row_first < other_rectangle.row_first;
      }
      return rectangle.row_first_start < other_rectangle.row_first_start;
    }
  };

  struct DirectResolvePushConstants {
    draw_util::ResolveCopyShaderConstants resolve;
    uint32_t source_base_tiles;
    uint32_t source_pitch_tiles;
    uint32_t dispatch_first_tile;
  };

  struct DirectResolvePipelineKey {
    DumpPipelineKey dump_pipeline_key;
    draw_util::ResolveCopyShaderIndex copy_shader;
    bool draw_resolution_scaled;

    uint64_t packed() const {
      return uint64_t(dump_pipeline_key.key) | (uint64_t(size_t(copy_shader)) << 32) |
             (uint64_t(draw_resolution_scaled ? 1 : 0) << 40);
    }
    struct Hasher {
      size_t operator()(const DirectResolvePipelineKey& key) const {
        return std::hash<uint64_t>{}(key.packed());
      }
    };
    bool operator==(const DirectResolvePipelineKey& other_key) const {
      return packed() == other_key.packed();
    }
  };

  // Returns:
  // - A pointer to 1 pipeline for writing color or depth (or stencil via
  //   SV_StencilRef).
  // - A pointer to 8 pipelines for writing stencil by discarding samples
  //   depending on whether they have one bit set, from 1 << 0 to 1 << 7.
  // - Null if failed to create.
  ID3D12PipelineState* const* GetOrCreateTransferPipelines(TransferShaderKey key);

  static TransferMode GetTransferMode(bool dest_is_stencil_bit, bool dest_is_depth,
                                      bool source_is_depth, bool source_has_host_depth) {
    assert_true(dest_is_depth || (!dest_is_stencil_bit && !source_has_host_depth));
    if (dest_is_stencil_bit) {
      return source_is_depth ? TransferMode::kDepthToStencilBit : TransferMode::kColorToStencilBit;
    }
    if (dest_is_depth) {
      if (source_is_depth) {
        return source_has_host_depth ? TransferMode::kDepthAndHostDepthToDepth
                                     : TransferMode::kDepthToDepth;
      }
      return source_has_host_depth ? TransferMode::kColorAndHostDepthToDepth
                                   : TransferMode::kColorToDepth;
    }
    return source_is_depth ? TransferMode::kDepthToColor : TransferMode::kColorToColor;
  }

  // Do ownership transfers for render targets - each render target / vector may
  // be null / empty in case there's nothing to do for them.
  // resolve_clear_rectangle is expected to be provided by
  // PrepareHostRenderTargetsResolveClear which should do all the needed size
  // bound checks.
  void PerformTransfersAndResolveClears(
      uint32_t render_target_count, RenderTarget* const* render_targets,
      const std::vector<Transfer>* render_target_transfers,
      const uint64_t* render_target_resolve_clear_values = nullptr,
      const Transfer::Rectangle* resolve_clear_rectangle = nullptr);

  // Accepts an array of (1 + xenos::kMaxColorRenderTargets) render targets,
  // first depth, then color.
  void SetCommandListRenderTargets(RenderTarget* const* depth_and_color_render_targets);

  ID3D12PipelineState* GetOrCreateDumpPipeline(DumpPipelineKey key);
  ID3D12PipelineState* GetOrCreateDirectResolvePipeline(DirectResolvePipelineKey key);
  bool TryResolveCopyDirectly(const draw_util::ResolveInfo& resolve_info,
                              draw_util::ResolveCopyShaderIndex copy_shader,
                              bool draw_resolution_scaled);

  // Writes contents of host render targets within rectangles from
  // ResolveInfo::GetCopyEdramTileSpan to edram_buffer_.
  bool DumpRenderTargets(uint32_t dump_base, uint32_t dump_row_length_used, uint32_t dump_rows,
                         uint32_t dump_pitch);

  bool use_stencil_reference_output_ = false;

  bool gamma_render_target_as_unorm16_ = false;

  bool depth_float24_round_ = false;
  bool depth_float24_convert_in_pixel_shader_ = false;

  bool msaa_2x_supported_ = false;

  static constexpr uint32_t kRenderAuditRenderTargetRecordLimit = 128;
  static constexpr uint32_t kRenderAuditOwnershipModeLimit = 64;
  static constexpr uint32_t kRenderAuditResolveModeLimit = 128;
  LastResolveDiagInfo last_resolve_diag_info_;

  bool render_audit_enabled_ = false;
  bool render_audit_config_emitted_ = false;
  std::atomic<bool> render_audit_summary_emitted_{false};
  uint64_t render_audit_rt_create_attempt_ = 0;
  uint64_t render_audit_rt_create_ok_ = 0;
  uint64_t render_audit_rt_create_fail_ = 0;
  uint64_t render_audit_rt_records_ = 0;
  uint64_t render_audit_rt_overflow_ = 0;
  uint64_t render_audit_host_depth_store_ = 0;
  uint64_t render_audit_ownership_draws_ = 0;
  std::array<uint64_t, kRenderAuditOwnershipModeLimit> render_audit_ownership_mode_keys_ = {};
  uint32_t render_audit_ownership_mode_count_ = 0;
  uint64_t render_audit_ownership_overflow_ = 0;
  uint64_t render_audit_resolve_calls_ = 0;
  uint64_t render_audit_resolve_info_ok_ = 0;
  uint64_t render_audit_resolve_info_fail_ = 0;
  uint64_t render_audit_resolve_zero_area_ = 0;
  uint64_t render_audit_resolve_shader_known_ = 0;
  uint64_t render_audit_resolve_shader_unknown_ = 0;
  uint64_t render_audit_resolve_direct_preflight_ = 0;
  uint64_t render_audit_resolve_direct_preflight_dump_ok_ = 0;
  uint64_t render_audit_resolve_direct_reject_ = 0;
  uint64_t render_audit_resolve_fallback_dump_ok_ = 0;
  uint64_t render_audit_resolve_fallback_dump_fail_ = 0;
  uint64_t render_audit_resolve_copy_dispatch_ = 0;
  uint64_t render_audit_resolve_final_ok_ = 0;
  uint64_t render_audit_resolve_final_fail_ = 0;
  std::array<uint64_t, kRenderAuditResolveModeLimit> render_audit_resolve_mode_keys_ = {};
  uint32_t render_audit_resolve_mode_count_ = 0;
  uint64_t render_audit_resolve_mode_overflow_ = 0;

  std::shared_ptr<ui::d3d12::D3D12CpuDescriptorPool> descriptor_pool_color_;
  std::shared_ptr<ui::d3d12::D3D12CpuDescriptorPool> descriptor_pool_depth_;
  std::shared_ptr<ui::d3d12::D3D12CpuDescriptorPool> descriptor_pool_srv_;
  ui::d3d12::D3D12CpuDescriptorPool::Descriptor null_rtv_descriptor_ss_;
  ui::d3d12::D3D12CpuDescriptorPool::Descriptor null_rtv_descriptor_ms_;

  // Possible tile ownership transfer paths:
  // - To color:
  //   - From color: 1 SRV (color).
  //   - From depth: 2 SRVs (depth, stencil).
  // - To depth / stencil (with SV_StencilRef):
  //   - From color: 1 SRV (color).
  //   - From depth: 2 SRVs (depth, stencil).
  //   - From color and float32 depth: 2 SRVs (color with stencil, depth).
  //     - Different depth buffer: depth SRV is a texture.
  //     - Same depth buffer: depth SRV is a buffer (pre-copied).
  // - To depth (no SV_StencilRef):
  //   - From color: 1 SRV (color).
  //   - From depth: 1 SRV (depth).
  //   - From color and float32 depth: 2 SRVs (color, depth).
  //     - Different depth buffer: depth SRV is a texture.
  //     - Same depth buffer: depth SRV is a buffer (pre-copied).
  // - To stencil (no SV_StencilRef):
  //   - From color: 1 SRV (color).
  //   - From depth: 1 SRV (stencil).

  const RenderTarget* const*
      current_command_list_render_targets_[1 + xenos::kMaxColorRenderTargets];
  bool are_current_command_list_render_targets_valid_ = false;

  // Temporary storage for descriptors used in PerformTransfersAndResolveClears
  // and DumpRenderTargets.
  std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> current_temporary_descriptors_cpu_;
  std::vector<ui::d3d12::util::DescriptorCpuGpuHandlePair> current_temporary_descriptors_gpu_;

  ID3D12RootSignature* host_depth_store_root_signature_ = nullptr;
  ID3D12PipelineState* host_depth_store_pipelines_[size_t(xenos::MsaaSamples::k4X) + 1] = {};

  std::unique_ptr<ui::d3d12::D3D12UploadBufferPool> transfer_vertex_buffer_pool_;

  ID3D12RootSignature* transfer_root_signatures_[size_t(TransferRootSignatureIndex::kCount)] = {};
  std::unordered_map<TransferShaderKey, ID3D12PipelineState*, TransferShaderKey::Hasher>
      transfer_pipelines_;
  std::unordered_map<TransferShaderKey, std::array<ID3D12PipelineState*, 8>,
                     TransferShaderKey::Hasher>
      transfer_stencil_bit_pipelines_;
  // M11 l107: the stencil-bit pipelines with stencil disabled (no writes),
  // for the occlusion-counted verify; created only with the verify latched.
  std::unordered_map<TransferShaderKey, ID3D12PipelineState*, TransferShaderKey::Hasher>
      transfer_stencil_verify_pipelines_;

  // Temporary storage for PerformTransfersAndResolveClears.
  std::vector<TransferInvocation> current_transfer_invocations_;
  // M11 l107: the stencil plan of each transfer of the current destination.
  std::vector<StencilTransferPlan> current_stencil_plans_;
  // The plans as they would be with d3d12_stencil_transfer_uniform on (what
  // the verify checks).
  std::vector<StencilTransferPlan> current_stencil_candidate_plans_;

  // M11 l107 census and uniform stencil (transfer_census.h).
  // Returns the source rectangles (in the source render target) of a tile
  // range, splitting it at the source base for EDRAM addressing wrapping.
  uint32_t GetXferSourceRects(const Transfer& transfer, XferRect* rects_out) const;
  static XferRtDesc XferDescOf(RenderTargetKey key) {
    XferRtDesc d;
    d.base_tiles = key.GetBaseTiles();
    d.pitch_tiles_at_32bpp = key.pitch_tiles_at_32bpp;
    d.msaa_log2 = uint32_t(key.msaa_samples);
    d.is_depth = key.is_depth;
    d.format = key.resource_format;
    return d;
  }
  uint64_t NextWriteSeq() { return ++xfer_write_seq_; }
  void StencilVerifyCollect();
  bool xfer_draw_rectangle_list_ = false;
  // Trigger and overwrite candidates of the draw being updated (bit 0 depth,
  // 1 + i colour i); kResolveClear outside Update.
  XferTrigger xfer_draw_trigger_ = XferTrigger::kResolveClear;
  uint32_t xfer_draw_overwrite_bits_ = 0;
  bool xfer_in_update_ = false;
  uint64_t xfer_write_seq_ = 0;
  // Bumped by an EDRAM snapshot restore: drops every uniform stencil state.
  uint64_t stencil_uniform_epoch_ = 1;
  XferCensus xfer_census_;
  XferRoundTripTracker xfer_round_trips_;
  XferVerifyCounters xfer_verify_;
  // d3d12_stencil_transfer_uniform_verify (latched at initialization).
  bool stencil_verify_enabled_ = false;
  static constexpr uint32_t kStencilVerifyCapacity = 1024;
  static constexpr uint32_t kStencilVerifyLogLimit = 16;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> stencil_verify_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> stencil_verify_readback_;
  const uint64_t* stencil_verify_mapping_ = nullptr;
  struct StencilVerifyPending {
    uint64_t submission;
    uint32_t slot;
    uint32_t bit;
    uint64_t expected;
    uint32_t source_key;
    uint32_t dest_key;
    uint8_t value;
  };
  std::deque<StencilVerifyPending> stencil_verify_pending_;
  uint32_t stencil_verify_next_slot_ = 0;
  uint32_t stencil_verify_logged_ = 0;

  // M11 l108 transfer elision (transfer_elision.h). The proof of the draw
  // being updated (planes 0 when nothing is proven or not evaluated).
  void ElideVerifyCollect();
  ElideDescriptor elide_desc_;
  bool elide_evaluated_ = false;  // the proof ran for this draw (it needs transfers)
  bool elide_applied_ = false;    // transfers of this draw were cut
  bool elide_restoring_ = false;  // RestoreElidedTransfers is running
  bool elide_query_open_ = false;
  uint32_t elide_query_slot_ = 0;
  ElideCounters elide_counters_;
  // d3d12_transfer_elide_full_overwrite_verify (latched at initialization).
  bool elide_verify_enabled_ = false;
  // MCLA-R l122: see edram_extended_requested().
  bool edram_extended_requested_ = false;
  const char* edram_extended_refusal_ = "";
  static constexpr uint32_t kElideVerifyCapacity = 1024;
  static constexpr uint32_t kElideVerifyLogLimit = 16;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> elide_verify_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> elide_verify_readback_;
  const uint64_t* elide_verify_mapping_ = nullptr;
  struct ElideVerifyPending {
    uint64_t submission;
    uint32_t slot;
    uint64_t expected;
    uint64_t expected_max;  // M11 l109: the snapping range of the edges
    uint32_t planes;
    ElideRect rect;
    // M11 l110: the query of the second part when the draw extent verify
    // split the draw (in extent_verify_heap_), -1 otherwise.
    int32_t extent_slot = -1;
  };
  std::deque<ElideVerifyPending> elide_verify_pending_;
  uint32_t elide_verify_next_slot_ = 0;
  uint32_t elide_verify_logged_ = 0;
  // M11 l110 draw extent bound (draw_extent_rect.h). The proof state of the
  // draw being updated, gathered before the common Update (with the vertices
  // interpreted: then reused by the elision proof), its bound, and whether the
  // bound was below the old extent.
  ElideDrawState extent_state_;
  uint64_t extent_vs_hash_ = 0;
  bool extent_state_valid_ = false;
  ExtentBound extent_bound_;
  bool extent_bounded_ = false;
  ExtentCounters extent_counters_;
  // M11 l112: the below audit's last window (for TakeBelowLines).
  BelowWindow below_window_;
  // M11 l113 (KI-085, verify_query_budget.h): the admission of the verify
  // queries (d3d12_verify_query_every, d3d12_verify_query_frame_budget).
  VerifyQueryBudget extent_query_budget_;
  VerifyQueryBudget elide_query_budget_;
  void ConfigureVerifyQueryBudgets();
  // M11 l114: the effective deferred mode (0 off, 1 resolve-only, 2 exact).
  uint32_t ExtentDeferredMode() const;
  BelowResolveDetail MakeBelowResolveDetail(const draw_util::ResolveInfo& resolve_info,
                                            bool copy) const;
  void ExtentVerifyCollect();
  // d3d12_draw_extent_from_rect_verify (latched at initialization).
  bool extent_verify_enabled_ = false;
  static constexpr uint32_t kExtentVerifyCapacity = 1024;
  static constexpr uint32_t kExtentVerifyLogLimit = 16;
  Microsoft::WRL::ComPtr<ID3D12QueryHeap> extent_verify_heap_;
  Microsoft::WRL::ComPtr<ID3D12Resource> extent_verify_readback_;
  const uint64_t* extent_verify_mapping_ = nullptr;
  struct ExtentVerifyPending {
    uint64_t submission;
    uint32_t slot;
    uint32_t guest_rows;
    LONG host_row;
    D3D12_RECT scissor;
  };
  std::deque<ExtentVerifyPending> extent_verify_pending_;
  uint32_t extent_verify_next_slot_ = 0;
  uint32_t extent_verify_logged_ = 0;
  // The draw command being verified (DrawVerifyBegin .. DrawVerifyEnd).
  bool dv_elide_ = false;   // the elision verify measures this draw (part 0 and 1)
  bool dv_extent_ = false;  // the extent verify measures part 1
  uint32_t dv_extent_slot_ = 0;
  LONG dv_host_row_ = 0;
  D3D12_RECT dv_scissor_ = {};
  // M11 l109 (transfer_diagnostics.h).
  XferRefuseTable xfer_refuse_;
  bool xfer_profile_enabled_ = false;      // d3d12_transfer_trigger_profile (latched)
  bool xfer_lazy_verify_enabled_ = false;  // d3d12_stencil_transfer_lazy_verify (latched)
  bool xfer_track_enabled_ = false;
  XferTriggerProfile xfer_profile_;
  XferLazyCounters xfer_lazy_;
  XferPendingTracker xfer_tracker_{&xfer_profile_, &xfer_lazy_};
  XferDrawClass xfer_draw_class_;  // the triggering draw of the current update

  // Temporary storage for DumpRenderTargets.
  std::vector<ResolveCopyDumpRectangle> dump_rectangles_;
  std::vector<DumpInvocation> dump_invocations_;
  std::vector<ResolveCopyDispatch> direct_resolve_dispatches_;

  ID3D12RootSignature* dump_root_signature_color_ = nullptr;
  ID3D12RootSignature* dump_root_signature_depth_ = nullptr;
  // Compute pipelines for copying host render target contents to the EDRAM
  // buffer. May be null if failed to create.
  std::unordered_map<DumpPipelineKey, ID3D12PipelineState*, DumpPipelineKey::Hasher>
      dump_pipelines_;
  ID3D12RootSignature* direct_resolve_root_signature_color_ = nullptr;
  ID3D12RootSignature* direct_resolve_root_signature_depth_ = nullptr;
  std::unordered_map<DirectResolvePipelineKey, ID3D12PipelineState*,
                     DirectResolvePipelineKey::Hasher>
      direct_resolve_pipelines_;
  uint64_t direct_resolve_attempt_count_ = 0;
  uint64_t direct_resolve_success_count_ = 0;
  uint64_t direct_resolve_fallback_count_ = 0;

  // Parameter 0 - 2 root constants (red, green).
  ID3D12RootSignature* uint32_rtv_clear_root_signature_ = nullptr;
  // [32 or 32_32][MSAA samples].
  ID3D12PipelineState* uint32_rtv_clear_pipelines_[2][size_t(xenos::MsaaSamples::k4X) + 1] = {};

  std::vector<Transfer> clear_transfers_[2];

  // Temporary storage for DXBC building.
  std::vector<uint32_t> built_shader_;

  // For rasterizer-ordered view (pixel shader interlock).

  ID3D12RootSignature* resolve_rov_clear_root_signature_ = nullptr;
  // Clearing 32bpp color or depth.
  ID3D12PipelineState* resolve_rov_clear_32bpp_pipeline_ = nullptr;
  // Clearing 64bpp color.
  ID3D12PipelineState* resolve_rov_clear_64bpp_pipeline_ = nullptr;
};

}  // namespace rex::graphics::d3d12
