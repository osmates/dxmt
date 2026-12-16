/*
 * Copyright 2026 Feifan He for CodeWeavers
 *
 * This library is free software; you can redistribute it and/or
 * modify it under the terms of the GNU Lesser General Public
 * License as published by the Free Software Foundation; either
 * version 2.1 of the License, or (at your option) any later version.
 *
 * This library is distributed in the hope that it will be useful,
 * but WITHOUT ANY WARRANTY; without even the implied warranty of
 * MERCHANTABILITY or FITNESS FOR A PARTICULAR PURPOSE.  See the GNU
 * Lesser General Public License for more details.
 *
 * You should have received a copy of the GNU Lesser General Public
 * License along with this library; if not, write to the Free Software
 * Foundation, Inc., 51 Franklin St, Fifth Floor, Boston, MA 02110-1301, USA
 */

#include "d3d12_command_allocator.hpp"
#include "d3d12_occlusion_query.hpp"
#include "com/com_pointer.hpp"
#include "dxmt_format.hpp"
#include "dxmt_occlusion_query.hpp"

namespace dxmt {

enum class DirtyState {
  VertexBuffer,
  GraphicsRootArguments,
  GraphicsRootSignature,
  Viewport,
  ScissorRect,
  ComputeRootArguments,
  ComputeRootSignature,
  BlendFactor,
  StencilRef,
  GraphicsPipelineState,
  ComputePipelineState,
  Topology,
};

enum class DrawCallStatus {
  Invalid,
  Ordinary,
  Geometry,
  Tessellation,
};

inline bool
to_metal_primitive_type(D3D12_PRIMITIVE_TOPOLOGY topo, WMTPrimitiveType &primitive, uint32_t &control_point_num) {
  control_point_num = 0;
  switch (topo) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    primitive = WMTPrimitiveTypeLine;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    primitive = WMTPrimitiveTypeLineStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    primitive = WMTPrimitiveTypeTriangle;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    primitive = WMTPrimitiveTypeTriangleStrip;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    // geometry
    primitive = WMTPrimitiveTypePoint;
    break;
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    primitive = WMTPrimitiveTypePoint;
    control_point_num = topo - 32;
    break;
  default:
    return false;
  }
  return true;
}

inline std::pair<uint32_t, uint32_t>
get_gs_vertex_count(D3D12_PRIMITIVE_TOPOLOGY primitive) {
  switch (primitive) {
  case D3D_PRIMITIVE_TOPOLOGY_POINTLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP:
    return {32, 31};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP:
    return {32, 30};
  case D3D_PRIMITIVE_TOPOLOGY_LINELIST_ADJ:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_LINESTRIP_ADJ:
    return {32, 29};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST_ADJ:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP_ADJ:
    return {32, 28};
  case D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_2_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_4_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_5_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_6_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_7_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_8_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_9_CONTROL_POINT_PATCHLIST:
    return {27, 27};
  case D3D_PRIMITIVE_TOPOLOGY_10_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_11_CONTROL_POINT_PATCHLIST:
    return {22, 22};
  case D3D_PRIMITIVE_TOPOLOGY_12_CONTROL_POINT_PATCHLIST:
    return {24, 24};
  case D3D_PRIMITIVE_TOPOLOGY_13_CONTROL_POINT_PATCHLIST:
    return {26, 26};
  case D3D_PRIMITIVE_TOPOLOGY_14_CONTROL_POINT_PATCHLIST:
    return {28, 28};
  case D3D_PRIMITIVE_TOPOLOGY_15_CONTROL_POINT_PATCHLIST:
    return {30, 30};
  case D3D_PRIMITIVE_TOPOLOGY_16_CONTROL_POINT_PATCHLIST:
    return {32, 32};
  case D3D_PRIMITIVE_TOPOLOGY_17_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_18_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_19_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_20_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_21_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_22_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_23_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_24_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_25_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_26_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_27_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_28_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_29_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_30_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_31_CONTROL_POINT_PATCHLIST:
  case D3D_PRIMITIVE_TOPOLOGY_32_CONTROL_POINT_PATCHLIST:
    return {
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1,
        uint32_t(primitive) - uint32_t(D3D_PRIMITIVE_TOPOLOGY_1_CONTROL_POINT_PATCHLIST) + 1
    };
  default:
    break;
  }
  return {}; // unreachable
}

struct CopySize {
  uint64_t width, height, depth;
};

// What Metal moves for a texel, or a block, of a plane.
static uint32_t
PlaneTexelSize(const MTL_DXGI_FORMAT_DESC &Format, uint32_t Plane) {
  if (Format.PlanarCount > 1)
    return Plane ? 1 : 4;
  return Format.BytesPerTexel;
}

static uint32_t
BlockSize(const MTL_DXGI_FORMAT_DESC &Format) {
  return Format.Flag & MTL_DXGI_FORMAT_BC ? 4 : 1;
}

// The size of a box in the texels of a format whose blocks stand for the source's, as a BC block does for a texel.
static CopySize
ConvertCopySize(const D3D12_BOX &Box, uint32_t FromBlock, uint32_t ToBlock) {
  const uint64_t width = Box.right - Box.left, height = Box.bottom - Box.top;
  return {
      align(width, FromBlock) / FromBlock * ToBlock, align(height, FromBlock) / FromBlock * ToBlock, Box.back - Box.front
  };
}

// The same size without what its last blocks have past the level, as Metal takes it.
static WMTSize
ClipCopySize(const CopySize &Size, uint64_t X, uint64_t Y, const D3D12_BOX &Extent) {
  return {
      std::min<uint64_t>(Size.width, Extent.right - X), std::min<uint64_t>(Size.height, Extent.bottom - Y), Size.depth
  };
}

static bool
CopyInSubresource(uint64_t X, uint64_t Y, uint64_t Z, const CopySize &Size, const D3D12_BOX &Extent, uint32_t Block) {
  // Whole blocks, but for what a level's last one covers.
  auto fits = [Block](uint64_t offset, uint64_t size, uint64_t extent) {
    return offset % Block == 0 && offset + size <= align(extent, Block) &&
           ((offset + size) % Block == 0 || offset + size == extent);
  };
  return fits(X, Size.width, Extent.right) && fits(Y, Size.height, Extent.bottom) && Z + Size.depth <= Extent.back;
}

static bool
CopyInFootprint(
    uint64_t X, uint64_t Y, uint64_t Z, const CopySize &Size, const D3D12_PLACED_SUBRESOURCE_FOOTPRINT &At,
    uint32_t Block, uint32_t TexelSize, uint64_t DepthPitch, uint64_t BufferLength
) {
  constexpr uint64_t kMaxExtent = D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION;
  // Keeps the sums below within 64 bits.
  if (At.Offset > BufferLength || At.Footprint.Height > kMaxExtent || X + Size.width > kMaxExtent ||
      Y + Size.height > kMaxExtent || Z + Size.depth > kMaxExtent)
    return false;
  const uint64_t columns = X / Block + align(Size.width, Block) / Block;
  const uint64_t rows = Y / Block + align(Size.height, Block) / Block;
  // Metal packs rows and images itself when a pitch is zero.
  if (columns * TexelSize > At.Footprint.RowPitch ||
      (Z + Size.depth > 1 && rows * At.Footprint.RowPitch > DepthPitch))
    return false;
  return columns * TexelSize + (rows - 1) * At.Footprint.RowPitch + (Z + Size.depth - 1) * DepthPitch <=
         BufferLength - At.Offset;
}

// `Graphics`CommandList is a really confusing name
class MTLD3D12GraphicsCommandListImpl : public MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList> {

  const D3D12_COMMAND_LIST_TYPE type_;

  Com<MTLD3D12CommandAllocatorImpl, false> allocator_;
  // The allocator's number for this recording, zero once closed.
  uint64_t recording_ = 0;

  EncoderType list_current_encoder_type_ = EncoderType::Null;

  /* state */

  Flags<DirtyState> dirty_state_;

  std::array<D3D12_VERTEX_BUFFER_VIEW, D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT> vertex_buffers_;

  uint64_t index_buffer_address;
  WMT::Buffer index_buffer;
  WMTIndexType index_type;
  uint64_t index_offset;

  // OMSetRenderTargets reads the descriptors when it is called, as D3D12 specifies, so a heap freed or rewritten
  // before the draw changes nothing.
  UINT num_rtvs;
  bool rtv_bound_[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
  MTL_RENDER_TARGET_DESC rtv_descs_[D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT];
  bool dsv_bound_;
  MTL_RENDER_TARGET_DESC dsv_desc_;

  D3D12_PRIMITIVE_TOPOLOGY topology_;

  UINT num_viewports;
  D3D12_VIEWPORT
  viewports[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  UINT num_scissors;
  D3D12_RECT
  scissors[D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE] = {{}};

  Com<MTLD3D12GraphicsPipelineState, false> pso_graphics_;
  Com<MTLD3D12RootSignature, false> rootsig_graphics_;
  uint64_t rootarg_graphics_staging_[64];

  Com<MTLD3D12ComputePipelineState, false> pso_compute_;
  Com<MTLD3D12RootSignature, false> rootsig_compute_;
  uint64_t rootarg_compute_staging_[64];

  FLOAT blend_factor_[4];
  UINT8 stencil_ref_;

  bool cmdlist_valid_ = true;
  uint64_t allocator_generation_ = 0;

  VisibilityResultOffsetBumpState vro_state_;
  CommandListOcclusionQueryState occlusion_query_state_;

public:
  MTLD3D12GraphicsCommandListImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type) :
      MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList>(pDevice),
      type_(Type) {}

  ~MTLD3D12GraphicsCommandListImpl() {}

  void
  ResetState(ID3D12PipelineState *pInitialPipelineState) {
    pso_graphics_ = nullptr;
    pso_compute_ = nullptr;
    if (auto pso = static_cast<MTLD3D12PipelineState *>(pInitialPipelineState)) {
      if (!pso->IsComputePipelineState)
        pso_graphics_ = static_cast<MTLD3D12GraphicsPipelineState *>(pInitialPipelineState);
      else
        pso_compute_ = static_cast<MTLD3D12ComputePipelineState *>(pInitialPipelineState);
    }

    num_rtvs = {};
    for (unsigned i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
      rtv_bound_[i] = false;
      rtv_descs_[i] = {};
    }
    dsv_bound_ = false;
    dsv_desc_ = {};

    topology_ = {};

    num_viewports = {};
    memset(viewports, 0, sizeof(viewports));

    num_scissors = {};
    memset(scissors, 0, sizeof(scissors));

    blend_factor_[0] = 1.0f;
    blend_factor_[1] = 1.0f;
    blend_factor_[2] = 1.0f;
    blend_factor_[3] = 1.0f;
    stencil_ref_ = 0;

    rootsig_graphics_ = nullptr;
    memset(rootarg_graphics_staging_, 0, sizeof(rootarg_graphics_staging_));

    rootsig_compute_ = nullptr;
    memset(rootarg_compute_staging_, 0, sizeof(rootarg_compute_staging_));

    memset(vertex_buffers_.data(), 0, sizeof(vertex_buffers_));

    index_buffer_address = 0;
    index_buffer = {};
    index_type = {};
    index_offset = 0;

    dirty_state_.clrAll();
  }

  // On failure the list stays as it was: closed, with what it recorded last.
  HRESULT
  Initialize(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialPipelineState) {
    auto allocator = static_cast<MTLD3D12CommandAllocatorImpl *>(pAllocator);
    if (allocator->Type() != type_)
      return E_INVALIDARG;
    HRESULT hr = allocator->StartRecord(&entry, &recording_, &allocator_generation_);
    if (FAILED(hr))
      return hr;

    if (allocator_ != allocator)
      allocator_ = allocator;
    ResetState(pInitialPipelineState);
    encoder_count = 0;
    visibility_result_count = 0;
    cmdlist_valid_ = true;
    return S_OK;
  }

  // Every call that records starts with this: another list may be recording into the allocator by now.
  bool
  Recording() const {
    return recording_ && allocator_->Records(recording_);
  }

  bool
  IsExecutable() final {
    return !recording_ && entry && cmdlist_valid_ && allocator_->Generation() == allocator_generation_;
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12CommandList) || riid == __uuidof(ID3D12GraphicsCommandList) ||
        riid == __uuidof(ID3D12GraphicsCommandList1) || riid == __uuidof(ID3D12GraphicsCommandList2)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12GraphicsCommandList), riid)) {
      WARN("D3D12GraphicsCommandList: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE
  GetType() {
    return type_;
  }

  HRESULT STDMETHODCALLTYPE
  Close() {
    if (!recording_)
      return E_FAIL; // the command list has already been closed

    if (!occlusion_query_state_.Flush([this](auto info) { ResolveOcclusionQueryData(info); })) {
      ERR("D3D12CommandList::Close(): exists outstanding `BeginQuery()` of occlusion queries");
      cmdlist_valid_ = false;
    }

    EndCommandListPass();
    visibility_result_count = vro_state_.reset();
    HRESULT hr = allocator_->EndRecord(&encoder_count);
    recording_ = 0;
    if (FAILED(hr))
      cmdlist_valid_ = false;
    if (!cmdlist_valid_)
      return FAILED(hr) ? hr : E_FAIL;
    return hr;
  };

  HRESULT STDMETHODCALLTYPE
  Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
    if (!pAllocator)
      return E_INVALIDARG;
    if (recording_)
      return E_FAIL; // still recording
    return Initialize(pAllocator, pInitialState);
  };

  void STDMETHODCALLTYPE
  ClearState(ID3D12PipelineState *pPipelineState) {
    if (!Recording())
      return;
    EndCommandListPass();
    ResetState(pPipelineState);
  };

  void
  EndCommandListPass() {
    assert((list_current_encoder_type_ == EncoderType::Null) ^ !!allocator_->encoder_current);
    assert(!allocator_->encoder_current || allocator_->encoder_current->type == list_current_encoder_type_);

    if (list_current_encoder_type_ != EncoderType::Null) {
      if (list_current_encoder_type_ == EncoderType::Render)
        vro_state_.endEncoder();
      list_current_encoder_type_ = EncoderType::Null;
      allocator_->InvalidateCurrentPass();
    }
  }

  template <typename EncoderDataType>
  EncoderDataType *
  StartCommandListPass() {
    if (list_current_encoder_type_ != EncoderType::Null)
      EndCommandListPass();
    auto encoder = allocator_->AllocatePass<EncoderDataType>();
    list_current_encoder_type_ = encoder->type;
    if (list_current_encoder_type_ == EncoderType::Render)
      vro_state_.beginEncoder();
    return encoder;
  }

  uint64_t
  VertexBufferTableStride() {
    auto slot_mask = pso_graphics_ ? pso_graphics_->slot_mask : 0;
    if (!slot_mask)
      return 0;
    return align(16 * (32 - __builtin_clz(slot_mask)), 16);
  }

  std::tuple<GPUHeapSlice, uint64_t>
  PopulateVertexBufferTable(uint32_t Count) {
    auto slot_mask = pso_graphics_ ? pso_graphics_->slot_mask : 0;
    if (!slot_mask)
      return {allocator_->AllocateGPUHeap(0, 16), 0};
    uint32_t max_slot = 32 - __builtin_clz(slot_mask);
    struct VERTEX_BUFFER_ENTRY {
      uint64_t buffer_handle;
      uint32_t stride;
      uint32_t length;
    };
    auto stride = align(sizeof(VERTEX_BUFFER_ENTRY) * max_slot, 16);

    auto table = allocator_->AllocateGPUHeap(stride * Count, 16);

    for (unsigned i = 0; i < Count; i++) {
      VERTEX_BUFFER_ENTRY *entries = (VERTEX_BUFFER_ENTRY *)(reinterpret_cast<char *>(table.mapped) + i * stride);
      for (unsigned slot = 0, index = 0; slot < max_slot; slot++) {
        if (!(slot_mask & (1 << slot)))
          continue;
        auto &state = vertex_buffers_[slot];
        entries[index].buffer_handle = state.BufferLocation;
        entries[index].stride = state.StrideInBytes;
        entries[index++].length = state.SizeInBytes;
      };
    }

    return {table, stride};
  }

  DrawCallStatus
  PreDraw(bool SkipResourceBinding = false) {
    if (list_current_encoder_type_ != EncoderType::Render) {

      auto render = StartCommandListPass<RenderEncoderData>();
      render->render_target_count = num_rtvs;

      unsigned render_target_width = 16384, render_target_height = 16384, render_target_array_length = 0;

      unsigned effective_rtvs = 0;
      for (unsigned i = 0; i < num_rtvs; i++) {
        if (!rtv_bound_[i])
          continue;
        effective_rtvs++;
        auto &AttachmentDesc = rtv_descs_[i];
        if (!AttachmentDesc.Texture)
          continue;
        auto &rt = render->colors[i];
        rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
        rt.depth_plane = AttachmentDesc.DepthPlane;
        rt.load_action = WMTLoadActionLoad;
        rt.store_action = WMTStoreActionStore;
        render_target_width = std::min(render_target_width, AttachmentDesc.Width);
        render_target_height = std::min(render_target_height, AttachmentDesc.Height);
        render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
      }
      if (dsv_bound_) {
        effective_rtvs++;
        auto &AttachmentDesc = dsv_desc_;
        if (AttachmentDesc.Texture) {
          auto dsv_planar_flags = DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
          if (dsv_planar_flags & 1) {
            auto &rt = render->depth;
            rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
            rt.depth_plane = 0; // DSV cannot be 3D
            rt.load_action = WMTLoadActionLoad;
            rt.store_action = WMTStoreActionStore;
          }
          if (dsv_planar_flags & 2) {
            auto &rt = render->stencil;
            rt.attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
            rt.depth_plane = 0; // DSV cannot be 3D
            rt.load_action = WMTLoadActionLoad;
            rt.store_action = WMTStoreActionStore;
          }
          render->dsv_planar_flags = dsv_planar_flags;
          render->dsv_readonly_flags = AttachmentDesc.Flags;
          render_target_width = std::min(render_target_width, AttachmentDesc.Width);
          render_target_height = std::min(render_target_height, AttachmentDesc.Height);
          render_target_array_length = std::max(render_target_array_length, AttachmentDesc.RenderTargetArrayLength);
        }
      }
      render->render_target_width = render_target_width;
      render->render_target_height = render_target_height;
      render->render_target_array_length = render_target_array_length;
      if (effective_rtvs == 0) {
        render->default_raster_sample_count = std::max(1u, pso_graphics_ ? pso_graphics_->forced_sample_count : 1u);
      }

      dirty_state_.set(DirtyState::VertexBuffer, DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
      dirty_state_.set(DirtyState::Viewport, DirtyState::ScissorRect);
      dirty_state_.set(DirtyState::BlendFactor, DirtyState::StencilRef);
      dirty_state_.set(DirtyState::Topology);
      dirty_state_.set(DirtyState::GraphicsPipelineState);
    }

    // Without a root signature the pipeline reads root arguments nobody bound.
    auto pass = allocator_->CurrentPass<RenderEncoderData, EncoderType::Render>();
    if (!pass || !pso_graphics_ || !rootsig_graphics_)
      return DrawCallStatus::Invalid;

    if (pso_graphics_->is_geometry && dirty_state_.test(DirtyState::Topology)) {
      dirty_state_.set(DirtyState::GraphicsPipelineState);
      dirty_state_.clr(DirtyState::Topology);
    }

    if (dirty_state_.test(DirtyState::GraphicsPipelineState)) {
      auto &cmd_setpso = allocator_->EncodeRenderCommand<wmtcmd_render_setpso>();
      cmd_setpso.type = WMTRenderCommandSetPSO;
      cmd_setpso.pso = pso_graphics_->GetRenderPipelineVariant(topology_);
      allocator_->Retain(cmd_setpso.pso);

      auto &cmd_setdsso = allocator_->EncodeRenderCommand<wmtcmd_render_setdepthstencilstate>();
      cmd_setdsso.type = WMTRenderCommandSetDepthStencilState;
      cmd_setdsso.depth_stencil_state =
          pso_graphics_->GetDepthStencilState(pass->dsv_planar_flags, pass->dsv_readonly_flags);
      allocator_->Retain(cmd_setdsso.depth_stencil_state);

      auto &cmd_setrs = allocator_->EncodeRenderCommand<wmtcmd_render_setrasterizerstate>();
      cmd_setrs.type = WMTRenderCommandSetRasterizerState;
      cmd_setrs.cull_mode = pso_graphics_->cull_mode;
      cmd_setrs.depth_clip_mode = pso_graphics_->depth_clip_mode;
      cmd_setrs.fill_mode = pso_graphics_->fill_mode;
      cmd_setrs.depth_bias = pso_graphics_->depth_bias;
      cmd_setrs.depth_bias_clamp = pso_graphics_->depth_bias_clamp;
      cmd_setrs.scole_scale = pso_graphics_->scole_scale;
      cmd_setrs.winding = pso_graphics_->winding;

      dirty_state_.clr(DirtyState::GraphicsPipelineState);
    }

    auto status = pso_graphics_->is_geometry ? DrawCallStatus::Geometry
                  : pso_graphics_->is_tess   ? DrawCallStatus::Tessellation
                                             : DrawCallStatus::Ordinary;

    if (dirty_state_.test(DirtyState::VertexBuffer)) {
      auto [Table, Stride] = PopulateVertexBufferTable(1);
      if (Stride) {
        auto &cmd_vsvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsvb.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsvb.buffer = Table.buffer;
        cmd_vsvb.offset = Table.offset;
        cmd_vsvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
        auto &cmd_osvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osvb.type = WMTRenderCommandSetObjectBuffer;
        cmd_osvb.buffer = Table.buffer;
        cmd_osvb.offset = Table.offset;
        cmd_osvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;
      }
      dirty_state_.clr(DirtyState::VertexBuffer);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootArguments) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Arguments = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_);
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = Arguments.buffer;
        cmd_vsargbuf.offset = Arguments.offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = Arguments.buffer;
        cmd_fsargbuf.offset = Arguments.offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = Arguments.buffer;
        cmd_osargbuf.offset = Arguments.offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = Arguments.buffer;
        cmd_msargbuf.offset = Arguments.offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootArguments);
    }

    if (dirty_state_.test(DirtyState::GraphicsRootSignature) && !SkipResourceBinding) {
      if (rootsig_graphics_) {
        auto Arguments = EncodeStaticSamplers(rootsig_graphics_.ptr());
        auto &cmd_vsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_vsargbuf.type = WMTRenderCommandSetVertexBuffer;
        cmd_vsargbuf.buffer = Arguments.buffer;
        cmd_vsargbuf.offset = Arguments.offset;
        cmd_vsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
        cmd_fsargbuf.buffer = Arguments.buffer;
        cmd_fsargbuf.offset = Arguments.offset;
        cmd_fsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
        cmd_osargbuf.buffer = Arguments.buffer;
        cmd_osargbuf.offset = Arguments.offset;
        cmd_osargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
        auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
        cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
        cmd_msargbuf.buffer = Arguments.buffer;
        cmd_msargbuf.offset = Arguments.offset;
        cmd_msargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::GraphicsRootSignature);
    }

    if (dirty_state_.test(DirtyState::Viewport)) {
      auto metal_viewport = allocator_->AllocateCommandData<WMTViewport>(num_viewports);
      for (auto i = 0u; i < num_viewports; i++) {
        auto &viewport = viewports[i];
        metal_viewport[i] = {viewport.TopLeftX, viewport.TopLeftY, viewport.Width,
                             viewport.Height,   viewport.MinDepth, viewport.MaxDepth};
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setviewports>();
      cmd.type = WMTRenderCommandSetViewports;
      cmd.viewports.set(metal_viewport);
      cmd.viewport_count = num_viewports;
      dirty_state_.clr(DirtyState::Viewport);
    }

    if (dirty_state_.test(DirtyState::ScissorRect)) {
      auto metal_scissors = allocator_->AllocateCommandData<WMTScissorRect>(num_viewports /* yes */);
      for (auto i = 0u; i < num_viewports; i++) {
        if (i < num_scissors) {
          auto &d3d_rect = scissors[i];
          LONG left = std::clamp(d3d_rect.left, (LONG)0, (LONG)16384);
          LONG top = std::clamp(d3d_rect.top, (LONG)0, (LONG)16384);
          LONG right = std::clamp(d3d_rect.right, left, (LONG)16384);
          LONG bottom = std::clamp(d3d_rect.bottom, top, (LONG)16384);
          metal_scissors[i] = {uint32_t(left), uint32_t(top), uint32_t(right - left), uint32_t(bottom - top)};
        } else {
          metal_scissors[i] = {0, 0, 16384, 16384};
        }
      }
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setscissorrects>();
      cmd.type = WMTRenderCommandSetScissorRects;
      cmd.scissor_rects.set(metal_scissors);
      cmd.rect_count = num_viewports;
      dirty_state_.clr(DirtyState::ScissorRect);
    }

    if (dirty_state_.test(DirtyState::BlendFactor)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setblendcolor>();
      cmd.type = WMTRenderCommandSetBlendFactor;
      cmd.red = blend_factor_[0];
      cmd.green = blend_factor_[1];
      cmd.blue = blend_factor_[2];
      cmd.alpha = blend_factor_[3];
      dirty_state_.clr(DirtyState::BlendFactor);
    }

    if (dirty_state_.test(DirtyState::StencilRef)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setstencilref>();
      cmd.type = WMTRenderCommandSetStencilRef;
      cmd.stencil_ref = stencil_ref_;
      dirty_state_.clr(DirtyState::StencilRef);
    }

    return status;
  }

  struct DXMT_DRAW_DYNAMIC_IB_ARGUMENTS {
    UINT VertexOrIndexCountPerInstance;
    UINT InstanceCount;
    UINT StartVertexOrIndexLocation;
    INT BaseVertexLocation;
    UINT StartInstanceLocation;
    DXGI_FORMAT IndexFormat;
    D3D12_GPU_VIRTUAL_ADDRESS IndexBuffer;
  };

  void STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, UINT StartInstanceLocation) {
    if (!Recording())
      return;
    if(!VertexCountPerInstance || !InstanceCount)
      return;
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;

    BumpVisibilityResultOffset();
    if (status == DrawCallStatus::Geometry) {
      auto Arguments = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      auto *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Arguments.mapped);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (VertexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = Arguments.buffer;
      cmd_update_draw_args.offset = Arguments.offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
      cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
      cmd.mesh_threadgroup_size = {1, 1, 1};
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto PatchCountPerInstance = cp_count ? VertexCountPerInstance / cp_count : 0;
      if (!PatchCountPerInstance)
        return;

      auto Arguments = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      auto *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Arguments.mapped);
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->VertexOrIndexCountPerInstance = VertexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->BaseVertexLocation = 0;
      draw_argument->IndexFormat = DXGI_FORMAT_UNKNOWN;
      draw_argument->IndexBuffer = 0;

      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = Arguments.buffer;
      cmd_update_draw_args.offset = Arguments.offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
      cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
      cmd.mesh_threadgroup_size = {32, 1, 1};
      return;
    }

    auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw>();
    cmd_draw.type = WMTRenderCommandDraw;
    cmd_draw.primitive_type = primitive_type;
    cmd_draw.base_instance = StartInstanceLocation;
    cmd_draw.instance_count = InstanceCount;
    cmd_draw.vertex_start = StartVertexLocation;
    cmd_draw.vertex_count = VertexCountPerInstance;
  };

  void STDMETHODCALLTYPE
  DrawIndexedInstanced(
      UINT IndexCountPerInstance, UINT InstanceCount, UINT StartVertexLocation, INT BaseVertexLocation,
      UINT StartInstanceLocation
  ) {
    if (!Recording())
      return;
    if (!IndexCountPerInstance || !InstanceCount || !index_buffer)
      return;
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    DrawCallStatus status = PreDraw();
    if (status == DrawCallStatus::Invalid)
      return;

    BumpVisibilityResultOffset();
    if (status == DrawCallStatus::Geometry) {
      auto Arguments = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 32);
      auto *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Arguments.mapped);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto [vertex_per_warp, vertex_increment_per_wrap] = get_gs_vertex_count(topology_);
      auto warp_count = (IndexCountPerInstance - 1) / vertex_increment_per_wrap + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = Arguments.buffer;
      cmd_update_draw_args.offset = Arguments.offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {warp_count, InstanceCount, 1};
      cmd.object_threadgroup_size = {vertex_per_warp, 1, 1};
      cmd.mesh_threadgroup_size = {1, 1, 1};
      return;
    }

    if (status == DrawCallStatus::Tessellation) {
      auto PatchCountPerInstance = cp_count ? IndexCountPerInstance / cp_count : 0;
      if (!PatchCountPerInstance)
        return;

      auto Arguments = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS), 64);
      auto *draw_argument = reinterpret_cast<DXMT_DRAW_DYNAMIC_IB_ARGUMENTS *>(Arguments.mapped);
      draw_argument->VertexOrIndexCountPerInstance = IndexCountPerInstance;
      draw_argument->InstanceCount = InstanceCount;
      draw_argument->StartVertexOrIndexLocation = StartVertexLocation;
      draw_argument->BaseVertexLocation = BaseVertexLocation;
      draw_argument->StartInstanceLocation = StartInstanceLocation;
      draw_argument->IndexFormat = index_type == WMTIndexTypeUInt16 ? DXGI_FORMAT_R16_UINT : DXGI_FORMAT_R32_UINT;
      draw_argument->IndexBuffer = index_buffer_address;

      auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
      auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
      auto PatchPerObjectInstance = (PatchCountPerInstance - 1) / PatchPerGroup + 1;

      auto &cmd_update_draw_args = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_update_draw_args.type = WMTRenderCommandSetObjectBuffer;
      cmd_update_draw_args.buffer = Arguments.buffer;
      cmd_update_draw_args.offset = Arguments.offset;
      cmd_update_draw_args.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups>();
      cmd.type = WMTRenderCommandDrawMeshThreadgroups;
      cmd.threadgroup_per_grid = {PatchPerObjectInstance, InstanceCount, 1};
      cmd.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
      cmd.mesh_threadgroup_size = {32, 1, 1};
      return;
    }

    auto &cmd_draw = allocator_->EncodeRenderCommand<wmtcmd_render_draw_indexed>();
    cmd_draw.type = WMTRenderCommandDrawIndexed;
    cmd_draw.primitive_type = primitive_type;
    cmd_draw.index_type = index_type;
    cmd_draw.index_count = IndexCountPerInstance;
    cmd_draw.index_buffer = index_buffer;
    cmd_draw.index_buffer_offset = index_offset + StartVertexLocation * (index_type == WMTIndexTypeUInt32 ? 4 : 2);
    cmd_draw.instance_count = InstanceCount;
    cmd_draw.base_vertex = BaseVertexLocation;
    cmd_draw.base_instance = StartInstanceLocation;
  };

  GPUHeapSlice
  EncodeRootArgument(MTLD3D12RootSignature *pRootSig, uint64_t const pStaging[64], UINT Count = 1) {
    auto arguments = allocator_->AllocateGPUHeap(sizeof(uint64_t) * pRootSig->UploadQwords * Count, 64);
    for (unsigned i = 0; i < Count; i++)
      memcpy(
          reinterpret_cast<uint64_t *>(arguments.mapped) + i * pRootSig->UploadQwords, pStaging,
          pRootSig->UploadQwords * sizeof(uint64_t)
      );
    return arguments;
  }

  GPUHeapSlice
  EncodeStaticSamplers(MTLD3D12RootSignature *pRootSig) {
    auto static_sampler_encode_size = sizeof(uint64_t) * pRootSig->NumStaticSamplers * 4;
    auto samplers = allocator_->AllocateGPUHeap(static_sampler_encode_size, 64);
    memcpy(samplers.mapped, pRootSig->EncodedStaticSamplers, static_sampler_encode_size);
    return samplers;
  }

  bool
  PreDispatch(bool SkipResourceBinding = false) {
    if (list_current_encoder_type_ != EncoderType::Compute) {
      StartCommandListPass<ComputeEncoderData>();
      dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
      dirty_state_.set(DirtyState::ComputePipelineState);
    }

    if (!pso_compute_ || !rootsig_compute_)
      return false;

    if (dirty_state_.test(DirtyState::ComputePipelineState)) {
      auto &cmd_setpso = allocator_->EncodeComputeCommand<wmtcmd_compute_setpso>();
      cmd_setpso.type = WMTComputeCommandSetPSO;
      cmd_setpso.pso = pso_compute_->pso;
      allocator_->Retain(cmd_setpso.pso);
      cmd_setpso.threadgroup_size = pso_compute_->threadgroup_size;
      dirty_state_.clr(DirtyState::ComputePipelineState);
    }

    if (dirty_state_.test(DirtyState::ComputeRootArguments) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Arguments = EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_);
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = Arguments.buffer;
        cmd_argbuf.offset = Arguments.offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      }
      dirty_state_.clr(DirtyState::ComputeRootArguments);
    }

    if (dirty_state_.test(DirtyState::ComputeRootSignature) && !SkipResourceBinding) {
      if (rootsig_compute_) {
        auto Arguments = EncodeStaticSamplers(rootsig_compute_.ptr());
        auto &cmd_argbuf = allocator_->EncodeComputeCommand<wmtcmd_compute_setbuffer>();
        cmd_argbuf.type = WMTComputeCommandSetBuffer;
        cmd_argbuf.buffer = Arguments.buffer;
        cmd_argbuf.offset = Arguments.offset;
        cmd_argbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      }
      dirty_state_.clr(DirtyState::ComputeRootSignature);
    }

    return true;
  }

  void STDMETHODCALLTYPE
  Dispatch(UINT X, UINT Y, UINT Z) {
    if (!Recording())
      return;
    if (!PreDispatch())
      return;

    auto &cmd_dispatch = allocator_->EncodeComputeCommand<wmtcmd_compute_dispatch>();
    cmd_dispatch.type = WMTComputeCommandDispatch;
    cmd_dispatch.size = {X, Y, Z};
  };

  bool
  PreBlit() {
    if (list_current_encoder_type_ != EncoderType::Blit) {
      StartCommandListPass<BlitEncoderData>();
    }
    return true;
  }

  void STDMETHODCALLTYPE
  CopyBufferRegion(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT64 ByteCount
  ) {
    if (!Recording())
      return;
    if (!pDstBuffer || !pSrcBuffer)
      return;
    auto &src = static_cast<MTLD3D12Resource *>(pSrcBuffer)->buffer;
    auto &dst = static_cast<MTLD3D12Resource *>(pDstBuffer)->buffer;
    if (!src || !dst || !ByteCount || SrcOffset > src->length() || ByteCount > src->length() - SrcOffset ||
        DstOffset > dst->length() || ByteCount > dst->length() - DstOffset)
      return;
    if (!PreBlit())
      return;

    allocator_->Retain(src);
    allocator_->Retain(dst);
    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
    cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
    cmd_cp.src = src->current()->buffer();
    cmd_cp.dst = dst->current()->buffer();
    cmd_cp.src_offset = SrcOffset;
    cmd_cp.dst_offset = DstOffset;
    cmd_cp.copy_length = ByteCount;
  };

  // Between textures, in a blit pass already begun.
  void
  CopySubresource(
      MTLD3D12Resource *pDst, UINT DstSubresource, UINT DstX, UINT DstY, UINT DstZ, MTLD3D12Resource *pSrc,
      UINT SrcSubresource, const D3D12_BOX &SrcBox
  ) {
    auto &dst = pDst->texture;
    auto &src = pSrc->texture;
    if (!dst || !src)
      return;
    const auto dst_desc = pDst->GetDesc(), src_desc = pSrc->GetDesc();
    MTL_DXGI_FORMAT_DESC dst_format, src_format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), dst_desc.Format, dst_format)) ||
        FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
      WARN("CopySubresource: unsupported format ", src_desc.Format, " to ", dst_desc.Format);
      return;
    }
    uint32_t dst_level = 0, dst_slice = 0, dst_planar = 0;
    uint32_t src_level = 0, src_slice = 0, src_planar = 0;
    DecomposeSubresource(dst_desc, DstSubresource, &dst_level, &dst_slice, &dst_planar);
    DecomposeSubresource(src_desc, SrcSubresource, &src_level, &src_slice, &src_planar);

    const uint32_t texel_size = PlaneTexelSize(src_format, src_planar);
    if (texel_size != PlaneTexelSize(dst_format, dst_planar))
      return;
    const uint32_t src_block = BlockSize(src_format), dst_block = BlockSize(dst_format);
    const auto src_extent = GetResourceExtent(src_desc, src_level), dst_extent = GetResourceExtent(dst_desc, dst_level);
    const auto src_size = ConvertCopySize(SrcBox, 1, 1), dst_size = ConvertCopySize(SrcBox, src_block, dst_block);
    if (!CopyInSubresource(SrcBox.left, SrcBox.top, SrcBox.front, src_size, src_extent, src_block) ||
        !CopyInSubresource(DstX, DstY, DstZ, dst_size, dst_extent, dst_block))
      return;

    const auto read = ClipCopySize(src_size, SrcBox.left, SrcBox.top, src_extent);
    const auto written = ClipCopySize(dst_size, DstX, DstY, dst_extent);
    const bool planar = dst_format.PlanarCount > 1 || src_format.PlanarCount > 1;
    if (!planar && src_block == dst_block && read.width == written.width && read.height == written.height) {
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
      cmd_cp.type = WMTBlitCommandCopyFromTextureToTexture;
      cmd_cp.src = src->current()->texture();
      cmd_cp.src_level = src_level;
      cmd_cp.src_slice = src_slice;
      cmd_cp.src_origin = {SrcBox.left, SrcBox.top, SrcBox.front};
      cmd_cp.src_size = read;
      cmd_cp.dst = dst->current()->texture();
      cmd_cp.dst_level = dst_level;
      cmd_cp.dst_slice = dst_slice;
      cmd_cp.dst_origin = {DstX, DstY, DstZ};
      return;
    }

    // Metal copies between texels and blocks, one plane alone, and a block some of which is past one of the levels, only
    // through a buffer.
    if (dst_format.PlanarCount > 1 && src_format.PlanarCount > 1 && dst_planar != src_planar) {
      WARN("CopySubresource: unmatched planar"); // just in case
      return;
    }
    if (src_desc.SampleDesc.Count > 1)
      return RefuseUnsupported(UnsupportedCall::Copy, "a multisampled copy through a buffer");

    auto plane_option = [](const MTL_DXGI_FORMAT_DESC &format, uint32_t plane) {
      return format.PlanarCount > 1 ? (plane ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                                    : WMTBlitOptionNone;
    };
    const uint64_t bytes_per_row = align(align(src_size.width, src_block) / src_block * texel_size, 256);
    const uint64_t bytes_per_image = align(src_size.height, src_block) / src_block * bytes_per_row;
    const uint64_t depth = src_size.depth;
    auto [temp_buffer, temp_buffer_offset] = allocator_->AllocateTempBuffer(bytes_per_image * depth, 256);
    if (!temp_buffer)
      return;

    auto &cmd_to_tmp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
    cmd_to_tmp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
    cmd_to_tmp.src = src->current()->texture();
    cmd_to_tmp.level = src_level;
    cmd_to_tmp.slice = src_slice;
    cmd_to_tmp.origin = {SrcBox.left, SrcBox.top, SrcBox.front};
    cmd_to_tmp.size = read;
    cmd_to_tmp.dst = temp_buffer;
    cmd_to_tmp.offset = temp_buffer_offset;
    cmd_to_tmp.bytes_per_image = depth > 1 ? bytes_per_image : 0;
    cmd_to_tmp.bytes_per_row = bytes_per_row;
    cmd_to_tmp.options = plane_option(src_format, src_planar);

    auto &cmd_to_tex = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
    cmd_to_tex.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
    cmd_to_tex.src = temp_buffer;
    cmd_to_tex.src_offset = temp_buffer_offset;
    cmd_to_tex.bytes_per_image = depth > 1 ? bytes_per_image : 0;
    cmd_to_tex.bytes_per_row = bytes_per_row;
    cmd_to_tex.dst = dst->current()->texture();
    cmd_to_tex.level = dst_level;
    cmd_to_tex.slice = dst_slice;
    cmd_to_tex.origin = {DstX, DstY, DstZ};
    cmd_to_tex.size = written;
    cmd_to_tex.options = plane_option(dst_format, dst_planar);
  }

  void STDMETHODCALLTYPE
  CopyTextureRegion(
      const D3D12_TEXTURE_COPY_LOCATION *pDst, UINT DstX, UINT DstY, UINT DstZ, const D3D12_TEXTURE_COPY_LOCATION *pSrc,
      const D3D12_BOX *pSrcBox
  ) {
    if (!Recording())
      return;
    if (!pDst || !pSrc || !pDst->pResource || !pSrc->pResource)
      return;

    auto src_desc = pSrc->pResource->GetDesc();
    auto dst_desc = pDst->pResource->GetDesc();
    auto valid = [](const D3D12_TEXTURE_COPY_LOCATION &location, const D3D12_RESOURCE_DESC &desc) {
      return location.Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX
                 ? location.SubresourceIndex < GetSubresourceCount(desc)
                 : location.Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    };
    if (!valid(*pSrc, src_desc) || !valid(*pDst, dst_desc))
      return;
    // Metal moves every sample, which a buffer or a texture with fewer has no room for.
    if (src_desc.SampleDesc.Count != dst_desc.SampleDesc.Count)
      return;
    allocator_->Retain(static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture);
    allocator_->Retain(static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer);
    allocator_->Retain(static_cast<MTLD3D12Resource *>(pDst->pResource)->texture);
    allocator_->Retain(static_cast<MTLD3D12Resource *>(pDst->pResource)->buffer);
    if (!PreBlit())
      return;
    uint32_t src_level = 0, src_slice = 0, src_planar = 0;
    uint32_t dst_level = 0, dst_slice = 0, dst_planar = 0;
    D3D12_BOX src_box, full_src_box;

    if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      full_src_box = {
          0, 0, 0,
          pSrc->PlacedFootprint.Footprint.Width,
          pSrc->PlacedFootprint.Footprint.Height,
          pSrc->PlacedFootprint.Footprint.Depth
      };
    } else {
      DecomposeSubresource(src_desc, pSrc->SubresourceIndex, &src_level, &src_slice, &src_planar);
      full_src_box = GetResourceExtent(src_desc, src_level);
    }
    src_box = pSrcBox ? *pSrcBox : full_src_box;

    // discard invalid & empty box
    if (src_box.left >= src_box.right || src_box.front >= src_box.back || src_box.top >= src_box.bottom)
      return;

    if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->texture;
      if (!dst)
        return;

      DecomposeSubresource(dst_desc, pDst->SubresourceIndex, &dst_level, &dst_slice, &dst_planar);

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), dst_desc.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", dst_desc.Format);
        return;
      }
      auto dst_planar_count = dst_format.PlanarCount;

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->buffer;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pSrc->PlacedFootprint.Footprint.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", pSrc->PlacedFootprint.Footprint.Format);
          return;
        }

        const uint64_t block_width = BlockSize(src_format);
        const uint32_t texel_size = PlaneTexelSize(dst_format, dst_planar);
        // Metal sizes the copy by the texture.
        if (PlaneTexelSize(src_format, dst_planar) != texel_size)
          return;
        const uint64_t src_depth_pitch = dst->textureType() == WMTTextureType3D
                                   ? (pSrc->PlacedFootprint.Footprint.Height / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch
                                   : 0;
        const auto dst_size = ConvertCopySize(src_box, block_width, BlockSize(dst_format));
        const auto dst_extent = GetResourceExtent(dst_desc, dst_level);
        if (!CopyInFootprint(
                src_box.left, src_box.top, src_box.front, ConvertCopySize(src_box, 1, 1), pSrc->PlacedFootprint,
                block_width, texel_size, src_depth_pitch, src->length()
            ) ||
            !CopyInSubresource(DstX, DstY, DstZ, dst_size, dst_extent, BlockSize(dst_format)))
          return;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_texture_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToTextureWithBlitOption;
        cmd_cp.src = src->current()->buffer();
        cmd_cp.src_offset = pSrc->PlacedFootprint.Offset + (src_box.left / block_width) * texel_size +
                            (src_box.top / block_width) * pSrc->PlacedFootprint.Footprint.RowPitch + src_box.front * src_depth_pitch;
        cmd_cp.bytes_per_row = pSrc->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = src_depth_pitch;
        cmd_cp.size = ClipCopySize(dst_size, DstX, DstY, dst_extent);
        cmd_cp.dst = dst->current()->texture();
        cmd_cp.level = dst_level;
        cmd_cp.slice = dst_slice;
        cmd_cp.options = (dst_planar_count > 1)
                             ? (dst_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
        cmd_cp.origin = {DstX, DstY, DstZ};
      } else {
        CopySubresource(
            static_cast<MTLD3D12Resource *>(pDst->pResource), pDst->SubresourceIndex, DstX, DstY, DstZ,
            static_cast<MTLD3D12Resource *>(pSrc->pResource), pSrc->SubresourceIndex, src_box
        );
      }
    } else if (pDst->Type == D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT) {
      auto &dst = static_cast<MTLD3D12Resource *>(pDst->pResource)->buffer;
      if (!dst)
        return;

      MTL_DXGI_FORMAT_DESC dst_format;
      if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), pDst->PlacedFootprint.Footprint.Format, dst_format))) {
        WARN("CopyTextureRegion: unsupported format ", pDst->PlacedFootprint.Footprint.Format);
        return;
      }

      if (pSrc->Type == D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX) {
        auto &src = static_cast<MTLD3D12Resource *>(pSrc->pResource)->texture;
        if (!src)
          return;

        MTL_DXGI_FORMAT_DESC src_format;
        if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), src_desc.Format, src_format))) {
          WARN("CopyTextureRegion: unsupported format ", src_desc.Format);
          return;
        }
        auto src_planar_count = src_format.PlanarCount;

        const uint64_t block_width = BlockSize(dst_format);
        const uint32_t texel_size = PlaneTexelSize(src_format, src_planar);
        // Metal sizes the copy by the texture.
        if (PlaneTexelSize(dst_format, src_planar) != texel_size)
          return;
        const uint64_t dst_depth_pitch = src->textureType() == WMTTextureType3D
                                   ? (pDst->PlacedFootprint.Footprint.Height / block_width) * pDst->PlacedFootprint.Footprint.RowPitch
                                   : 0;
        const auto src_size = ConvertCopySize(src_box, 1, 1);
        if (!CopyInSubresource(
                src_box.left, src_box.top, src_box.front, src_size, full_src_box, BlockSize(src_format)
            ) ||
            !CopyInFootprint(
                DstX, DstY, DstZ, ConvertCopySize(src_box, BlockSize(src_format), block_width), pDst->PlacedFootprint,
                block_width, texel_size, dst_depth_pitch, dst->length()
            ))
          return;

        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_buffer_withblitoption>();
        cmd_cp.type = WMTBlitCommandCopyFromTextureToBufferWithBlitOption;
        cmd_cp.src = src->current()->texture();
        cmd_cp.level = src_level;
        cmd_cp.slice = src_slice;
        cmd_cp.origin = {src_box.left, src_box.top, src_box.front};
        cmd_cp.size = ClipCopySize(src_size, src_box.left, src_box.top, full_src_box);
        cmd_cp.dst = dst->current()->buffer();
        cmd_cp.offset = pDst->PlacedFootprint.Offset + (DstX / block_width) * texel_size +
                        (DstY / block_width) * pDst->PlacedFootprint.Footprint.RowPitch + DstZ * dst_depth_pitch;
        cmd_cp.bytes_per_row = pDst->PlacedFootprint.Footprint.RowPitch;
        cmd_cp.bytes_per_image = dst_depth_pitch;
        cmd_cp.options = (src_planar_count > 1)
                             ? (src_planar ? WMTBlitOptionStencilFromDepthStencil : WMTBlitOptionDepthFromDepthStencil)
                             : WMTBlitOptionNone;
      } else {
        RefuseUnsupported(UnsupportedCall::Copy, "CopyTextureRegion between two buffers");
      }
    }
  };

  void STDMETHODCALLTYPE
  CopyResource(ID3D12Resource *pDstResource, ID3D12Resource *pSrcResource) {
    if (!Recording())
      return;
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);
    if (!pDst || !pSrc || (pDst == pSrc))
      return;

    auto DstDesc = pDst->GetDesc();
    auto SrcDesc = pSrc->GetDesc();
    if (DstDesc.Dimension != SrcDesc.Dimension || DstDesc.SampleDesc.Count != SrcDesc.SampleDesc.Count)
      return;

    if (DstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER ? (!pDst->buffer || !pSrc->buffer)
                                                             : (!pDst->texture || !pSrc->texture))
      return;
    allocator_->Retain(pSrc->texture);
    allocator_->Retain(pSrc->buffer);
    allocator_->Retain(pDst->texture);
    allocator_->Retain(pDst->buffer);

    if (!PreBlit())
      return;

    if (DstDesc.Dimension == D3D12_RESOURCE_DIMENSION_BUFFER) {
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.copy_length = std::min(SrcDesc.Width, DstDesc.Width);
      cmd_cp.src = pSrc->buffer->current()->buffer();
      cmd_cp.src_offset = 0;
      cmd_cp.dst = pDst->buffer->current()->buffer();
      cmd_cp.dst_offset = 0;
      return;
    }

    const UINT count = GetSubresourceCount(SrcDesc);
    if (SrcDesc.MipLevels != DstDesc.MipLevels || SrcDesc.DepthOrArraySize != DstDesc.DepthOrArraySize ||
        count != GetSubresourceCount(DstDesc))
      return;
    if (pDst->texture->pixelFormat() != pSrc->texture->pixelFormat()) {
      for (UINT i = 0; i < count; i++) {
        UINT level = 0, slice = 0, plane = 0;
        DecomposeSubresource(SrcDesc, i, &level, &slice, &plane);
        CopySubresource(pDst, i, 0, 0, 0, pSrc, i, GetResourceExtent(SrcDesc, level));
      }
      return;
    }
    if (SrcDesc.Width != DstDesc.Width || SrcDesc.Height != DstDesc.Height)
      return;

    auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_texture>();
    cmd_cp.type = WMTBlitCommandCopyTexture;
    cmd_cp.src = pSrc->texture->current()->texture();
    cmd_cp.dst = pDst->texture->current()->texture();
  };

  void STDMETHODCALLTYPE CopyTiles(
      ID3D12Resource *tiled_resource, const D3D12_TILED_RESOURCE_COORDINATE *tile_region_start_coordinate,
      const D3D12_TILE_REGION_SIZE *tile_region_size, ID3D12Resource *buffer, UINT64 buffer_offset,
      D3D12_TILE_COPY_FLAGS flags
  ) {
    if (!Recording())
      return;
    RefuseUnsupported(UnsupportedCall::Tiles, "CopyTiles");
  };

  // Averages the samples of `pSrcRect`, or of the whole slice, into `pDstResource` at (DstX, DstY).
  // False, with nothing recorded, when Metal cannot: it aborts on such a pass or view.
  bool
  EncodeResolve(
      ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, ID3D12Resource *pSrcResource,
      UINT SrcSubresource, const D3D12_RECT *pSrcRect, DXGI_FORMAT Format
  ) {
    auto *pDst = static_cast<MTLD3D12Resource *>(pDstResource);
    auto *pSrc = static_cast<MTLD3D12Resource *>(pSrcResource);

    if (!pDst || !pSrc || !pDst->texture || !pSrc->texture)
      return false;
    if (DstSubresource >= GetSubresourceCount(pDst->GetDesc()) ||
        SrcSubresource >= GetSubresourceCount(pSrc->GetDesc()))
      return false;

    MTL_DXGI_FORMAT_DESC format_desc;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), Format, format_desc)))
      return false;
    auto format = ORIGINAL_FORMAT(format_desc.PixelFormat);
    auto capability = device_->GetMTLPixelFormatCapability(format);
    if (!any_bit_set(capability & FormatCapability::Color) || !any_bit_set(capability & FormatCapability::Resolve))
      return false;

    auto &src = pSrc->texture;
    auto &dst = pDst->texture;
    if (src->sampleCount() < 2 || dst->sampleCount() != 1)
      return false;

    auto DstMips = dst->miplevelCount();
    auto DstLevel = DstSubresource % DstMips;
    auto DstSlice = DstSubresource / DstMips;

    const D3D12_RECT whole = {0, 0, (LONG)src->width(), (LONG)src->height()};
    const D3D12_RECT rect = pSrcRect ? *pSrcRect : whole;
    if (rect.left < 0 || rect.top < 0 || rect.left >= rect.right || rect.top >= rect.bottom ||
        rect.right > whole.right || rect.bottom > whole.bottom)
      return false;
    const uint32_t width = rect.right - rect.left, height = rect.bottom - rect.top;
    const uint32_t dst_width = std::max(dst->width() >> DstLevel, 1u);
    const uint32_t dst_height = std::max(dst->height() >> DstLevel, 1u);
    if (width > dst_width || height > dst_height || DstX > dst_width - width || DstY > dst_height - height)
      return false;

    TextureViewDescriptor src_desc;
    src_desc.format = format;
    src_desc.type = src->textureType();
    src_desc.arraySize = 1;
    src_desc.firstArraySlice = SrcSubresource; // src must be a MS(Array) texture which has exactly 1 mipmap level
    src_desc.miplevelCount = 1;
    src_desc.firstMiplevel = 0;

    TextureViewDescriptor dst_desc;
    dst_desc.format = format;
    dst_desc.type = WMTTextureType2D;
    dst_desc.arraySize = 1;
    dst_desc.firstArraySlice = DstSlice;
    dst_desc.miplevelCount = 1;
    dst_desc.firstMiplevel = DstLevel;

    if (!src->canView(src_desc) || !dst->canView(dst_desc))
      return false;

    // A resolve pass covers whole textures of one size, so any other rect goes through a texture of the source's size.
    Rc<Texture> whole_resolve;
    if (width != src->width() || height != src->height() || width != dst_width || height != dst_height) {
      WMTTextureInfo info = {};
      info.pixel_format = dst->pixelFormat();
      info.width = src->width();
      info.height = src->height();
      info.depth = 1;
      info.array_length = 1;
      info.type = WMTTextureType2D;
      info.mipmap_level_count = 1;
      info.sample_count = 1;
      info.usage = WMTTextureUsageRenderTarget | WMTTextureUsagePixelFormatView;
      whole_resolve = new Texture(info, device_->GetMTLDevice());
      whole_resolve->rename(whole_resolve->allocate(TextureAllocationFlag::GpuPrivate));
      if (!whole_resolve->current()->texture())
        return false;
      dst_desc.firstArraySlice = 0;
      dst_desc.firstMiplevel = 0;
    }
    auto &target = whole_resolve ? whole_resolve : dst;

    auto resolve = StartCommandListPass<ResolveEncoderData>();
    resolve->src = src->view(src->createView(src_desc));
    resolve->dst = target->view(target->createView(dst_desc));
    EndCommandListPass();

    if (whole_resolve) {
      PreBlit();
      allocator_->Retain(whole_resolve);
      allocator_->Retain(dst);
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_texture_to_texture>();
      cmd_cp.type = WMTBlitCommandCopyFromTextureToTexture;
      cmd_cp.src = whole_resolve->current()->texture();
      cmd_cp.src_level = 0;
      cmd_cp.src_slice = 0;
      cmd_cp.src_origin = {(uint32_t)rect.left, (uint32_t)rect.top, 0};
      cmd_cp.src_size = {width, height, 1};
      cmd_cp.dst = dst->current()->texture();
      cmd_cp.dst_level = DstLevel;
      cmd_cp.dst_slice = DstSlice;
      cmd_cp.dst_origin = {DstX, DstY, 0};
    }
    return true;
  }

  void STDMETHODCALLTYPE ResolveSubresource(
      ID3D12Resource *pDstResource, UINT DstSubresource, ID3D12Resource *pSrcResource, UINT SrcSubresource,
      DXGI_FORMAT Format
  ) {
    if (!Recording())
      return;
    if (!EncodeResolve(pDstResource, DstSubresource, 0, 0, pSrcResource, SrcSubresource, nullptr, Format))
      RefuseUnsupported(UnsupportedCall::Resolve, "ResolveSubresource");
  };

  void STDMETHODCALLTYPE
  IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    if (!Recording())
      return;
    if (topology_ != Topology) {
      topology_ = Topology;
      dirty_state_.set(DirtyState::Topology);
    }
  };

  void STDMETHODCALLTYPE
  RSSetViewports(UINT NumViewports, const D3D12_VIEWPORT *pViewports) {
    if (!Recording())
      return;
    if (NumViewports > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_viewports = NumViewports;
    for (auto i = 0u; i < NumViewports; i++) {
      viewports[i] = pViewports[i];
    }
    dirty_state_.set(DirtyState::Viewport);
  };

  void STDMETHODCALLTYPE
  RSSetScissorRects(UINT NumRects, const D3D12_RECT *rects) {
    if (!Recording())
      return;
    if (NumRects > D3D12_VIEWPORT_AND_SCISSORRECT_OBJECT_COUNT_PER_PIPELINE)
      return;
    num_scissors = NumRects;
    for (auto i = 0u; i < NumRects; i++) {
      scissors[i] = rects[i];
    }
    dirty_state_.set(DirtyState::ScissorRect);
  };

  void STDMETHODCALLTYPE
  OMSetBlendFactor(const FLOAT BlendFactors[4]) {
    if (!Recording())
      return;
    if (BlendFactors) {
      memcpy(blend_factor_, BlendFactors, std::size(blend_factor_) * sizeof(blend_factor_[0]));
    } else {
      blend_factor_[0] = 1.0f;
      blend_factor_[1] = 1.0f;
      blend_factor_[2] = 1.0f;
      blend_factor_[3] = 1.0f;
    }
    dirty_state_.set(DirtyState::BlendFactor);
  };

  void STDMETHODCALLTYPE
  OMSetStencilRef(UINT StencilRef) {
    if (!Recording())
      return;
    if (stencil_ref_ == (UINT8)StencilRef)
      return;
    stencil_ref_ = (UINT8)StencilRef;
    dirty_state_.set(DirtyState::StencilRef);
  };

  void STDMETHODCALLTYPE
  SetPipelineState(ID3D12PipelineState *pPSO) {
    if (!Recording())
      return;
    if (!pPSO) {
      pso_graphics_ = nullptr;
      pso_compute_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto pso = static_cast<MTLD3D12PipelineState *>(pPSO);
    if (pso->IsComputePipelineState) {
      auto compute_pso = static_cast<MTLD3D12ComputePipelineState *>(pPSO);
      if (pso_compute_.ptr() == compute_pso)
        return;
      pso_compute_ = compute_pso;
      pso_graphics_ = nullptr;
      dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState);
      return;
    }

    auto graphics_pso = static_cast<MTLD3D12GraphicsPipelineState *>(pPSO);
    if (pso_graphics_.ptr() == graphics_pso)
      return;
    pso_graphics_ = graphics_pso;
    pso_compute_ = nullptr;
    dirty_state_.set(DirtyState::GraphicsPipelineState, DirtyState::ComputePipelineState, DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE ResourceBarrier(UINT Count, const D3D12_RESOURCE_BARRIER *barriers) {
    // TODO: in the initial implementation, we force synchronize everything and ignore barriers (which can be used as
    // optimization hints later)
  };

  void STDMETHODCALLTYPE ExecuteBundle(ID3D12GraphicsCommandList *CommandList) {
    if (!Recording())
      return;
    if (!CommandList || !static_cast<MTLD3D12GraphicsCommandList *>(CommandList)->ExecuteOn(*this))
      RefuseUnsupported(UnsupportedCall::Bundle, "ExecuteBundle of a list that is not a closed bundle");
  };

  void STDMETHODCALLTYPE SetDescriptorHeaps(UINT HeapCount, ID3D12DescriptorHeap *const *Heaps) {
    if (!Recording())
      return;
    // At most one CBV/SRV/UAV heap and one sampler heap.
    if (!Heaps || HeapCount > 2)
      return;
    for (UINT i = 0; i < HeapCount; i++)
      allocator_->RetainHeap(Heaps[i]);
  };

  void STDMETHODCALLTYPE
  SetComputeRootSignature(ID3D12RootSignature *pRootSignature) {
    if (!Recording())
      return;
    if (rootsig_compute_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_compute_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      if (rootsig_compute_->UploadQwords > std::size(rootarg_compute_staging_))
        rootsig_compute_ = nullptr;
    } else {
      rootsig_compute_ = nullptr;
    }
    dirty_state_.set(DirtyState::ComputeRootArguments, DirtyState::ComputeRootSignature);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootSignature(ID3D12RootSignature *pRootSignature) {
    if (!Recording())
      return;
    if (rootsig_graphics_.ptr() == pRootSignature)
      return;
    if (pRootSignature) {
      rootsig_graphics_ = static_cast<MTLD3D12RootSignature *>(pRootSignature);
      if (rootsig_graphics_->UploadQwords > std::size(rootarg_graphics_staging_))
        rootsig_graphics_ = nullptr;
    } else {
      rootsig_graphics_ = nullptr;
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments, DirtyState::GraphicsRootSignature);
  };

  void STDMETHODCALLTYPE SetComputeRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = BaseDescriptor.ptr;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE BaseDescriptor) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = BaseDescriptor.ptr;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    if (DstOffset >= rootsig_compute_->SlotDwordCounts[Index])
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    if (DstOffset >= rootsig_graphics_->SlotDwordCounts[Index])
      return;
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    dst[DstOffset] = Data;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  SetComputeRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    auto slot_dwords = rootsig_compute_->SlotDwordCounts[Index];
    if (!pData || DstOffset > slot_dwords || ConstantCount > slot_dwords - DstOffset)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_compute_staging_ + rootsig_compute_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstants(UINT Index, UINT ConstantCount, const void *pData, UINT DstOffset) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    auto slot_dwords = rootsig_graphics_->SlotDwordCounts[Index];
    if (!pData || DstOffset > slot_dwords || ConstantCount > slot_dwords - DstOffset)
      return;
    auto src = reinterpret_cast<const uint32_t *>(pData);
    auto dst = reinterpret_cast<uint32_t *>(rootarg_graphics_staging_ + rootsig_graphics_->SlotQwordOffsets[Index]);
    for (unsigned i = 0; i < ConstantCount; i++) {
      dst[i + DstOffset] = src[i];
    }
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE SetComputeRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_compute_)
      return;
    if (Index >= rootsig_compute_->ParameterSlots)
      return;
    rootarg_compute_staging_[rootsig_compute_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::ComputeRootArguments);
  };

  void STDMETHODCALLTYPE
  SetGraphicsRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    if (!Recording())
      return;
    if (!rootsig_graphics_)
      return;
    if (Index >= rootsig_graphics_->ParameterSlots)
      return;
    rootarg_graphics_staging_[rootsig_graphics_->SlotQwordOffsets[Index]] = VA;
    dirty_state_.set(DirtyState::GraphicsRootArguments);
  };

  void STDMETHODCALLTYPE
  IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) {
    if (!Recording())
      return;
    WMT::Reference<WMT::Buffer> buffer;
    if (pView)
      buffer = device_->LookupBufferByVA(pView->BufferLocation, 1, &index_offset);
    if (buffer) {
      allocator_->Retain(buffer);
      index_buffer_address = pView->BufferLocation;
      index_buffer = buffer;
      index_type = pView->Format == DXGI_FORMAT_R32_UINT ? WMTIndexTypeUInt32 : WMTIndexTypeUInt16;
    } else {
      index_buffer_address = 0;
      index_buffer = {};
      index_type = {};
      index_offset = {};
    }
  };

  void STDMETHODCALLTYPE
  IASetVertexBuffers(UINT StartSlot, UINT Count, const D3D12_VERTEX_BUFFER_VIEW *Views) {
    if (!Recording())
      return;
    if (!Views || StartSlot >= vertex_buffers_.size() || Count > vertex_buffers_.size() - StartSlot)
      return;

    for (unsigned Slot = StartSlot; Slot < StartSlot + Count; Slot++) {
      vertex_buffers_[Slot] = Views[Slot - StartSlot];
    }
    dirty_state_.set(DirtyState::VertexBuffer);
  };

  void STDMETHODCALLTYPE SOSetTargets(UINT StartSlot, UINT Count, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *Views) {
    // No pipeline streams out, as CreatePipelineState refuses one, so a bound target is never written.
  };

  void STDMETHODCALLTYPE
  OMSetRenderTargets(
      UINT NumRTV, const D3D12_CPU_DESCRIPTOR_HANDLE *RTVs, WINBOOL SingleDescriptor,
      const D3D12_CPU_DESCRIPTOR_HANDLE *DSV
  ) {
    if (!Recording())
      return;
    if (NumRTV > D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT || (NumRTV && !RTVs)) {
      ERR("OMSetRenderTargets: ", NumRTV, " render targets, refused");
      return;
    }
    EndCommandListPass();

    auto &table = device_->GetDescriptorHeapTable();
    auto lock = table.Lock();
    num_rtvs = NumRTV;
    for (unsigned i = 0; i < D3D12_SIMULTANEOUS_RENDER_TARGET_COUNT; i++) {
      rtv_bound_[i] = false;
      rtv_descs_[i] = {};
    }
    if (SingleDescriptor && NumRTV) {
      UINT index;
      if (auto heap = table.Resolve(RTVs[0], DescriptorHeapClass::RenderTarget, NumRTV, &index, "OMSetRenderTargets")) {
        for (unsigned i = 0; i < NumRTV; i++) {
          rtv_bound_[i] = true;
          rtv_descs_[i] = static_cast<MTLD3D12RenderTargetDescriptorHeap *>(heap)->GetRenderTarget(index + i);
        }
      }
    } else {
      for (unsigned i = 0; i < NumRTV; i++) {
        if (!RTVs[i].ptr)
          continue;
        UINT index;
        if (auto heap = table.Resolve(RTVs[i], DescriptorHeapClass::RenderTarget, 1, &index, "OMSetRenderTargets")) {
          rtv_bound_[i] = true;
          rtv_descs_[i] = static_cast<MTLD3D12RenderTargetDescriptorHeap *>(heap)->GetRenderTarget(index);
        }
      }
    }
    dsv_bound_ = false;
    dsv_desc_ = {};
    if (DSV && DSV->ptr) {
      UINT index;
      if (auto heap = table.Resolve(*DSV, DescriptorHeapClass::RenderTarget, 1, &index, "OMSetRenderTargets")) {
        dsv_bound_ = true;
        dsv_desc_ = static_cast<MTLD3D12RenderTargetDescriptorHeap *>(heap)->GetRenderTarget(index);
      }
    }
  };

  void STDMETHODCALLTYPE
  ClearDepthStencilView(
      D3D12_CPU_DESCRIPTOR_HANDLE DSV, D3D12_CLEAR_FLAGS Flags, FLOAT Depth, UINT8 Stencil, UINT RectCount,
      const D3D12_RECT *Rects
  ) {
    if (!Recording())
      return;
    MTL_RENDER_TARGET_DESC AttachmentDesc;
    {
      auto [lock, Heap, Index] = LockRenderTargetDescriptor(device_, DSV, "ClearDepthStencilView");
      if (!Heap)
        return;
      AttachmentDesc = Heap->GetRenderTarget(Index);
    }
    if (!AttachmentDesc.Texture || (RectCount && !Rects))
      return;
    auto CheckedFlags = Flags & DepthStencilPlanarFlags(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View));
    if (!CheckedFlags)
      return;
    if (RectCount) {
      EndCommandListPass();
      allocator_->Retain(AttachmentDesc.Texture);
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, 0, CheckedFlags);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(rect_offset_x, rect_offset_y, rect_width, rect_height, Depth, Stencil);
      }
      allocator_->clear_rtv_.end();
      return;
    }
    auto encoder_info = StartCommandListPass<ClearEncoderData>();
    encoder_info->clear_dsv = CheckedFlags;
    encoder_info->depth_stencil = {Depth, Stencil};
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = 0;

    EndCommandListPass();
  };

  void STDMETHODCALLTYPE
  ClearRenderTargetView(
      D3D12_CPU_DESCRIPTOR_HANDLE RTV, const FLOAT Color[4], UINT RectCount, const D3D12_RECT *Rects
  ) {
    if (!Recording())
      return;
    MTL_RENDER_TARGET_DESC AttachmentDesc;
    {
      auto [lock, Heap, Index] = LockRenderTargetDescriptor(device_, RTV, "ClearRenderTargetView");
      if (!Heap)
        return;
      AttachmentDesc = Heap->GetRenderTarget(Index);
    }
    if (!AttachmentDesc.Texture || !Color || (RectCount && !Rects))
      return;
    if (RectCount) {
      EndCommandListPass();
      allocator_->Retain(AttachmentDesc.Texture);
      allocator_->clear_rtv_.begin(AttachmentDesc.Texture, AttachmentDesc.View, AttachmentDesc.DepthPlane);
      for (unsigned i = 0; i < RectCount; i++) {
        auto rect = Rects[i];
        uint32_t rect_offset_x = std::max(rect.left, (LONG)0);
        uint32_t rect_offset_y = std::max(rect.top, (LONG)0);
        int32_t rect_width = rect.right - rect_offset_x;
        int32_t rect_height = rect.bottom - rect_offset_y;
        if (rect_height <= 0 || rect_width <= 0)
          continue;
        allocator_->clear_rtv_.clear(
            rect_offset_x, rect_offset_y, rect_width, rect_height, AttachmentDesc.RenderTargetArrayLength,
            {Color[0], Color[1], Color[2], Color[3]}
        );
      }
      allocator_->clear_rtv_.end();
      return;
    }
    auto encoder_info = StartCommandListPass<ClearEncoderData>();
    encoder_info->clear_dsv = 0;
    encoder_info->color = {Color[0], Color[1], Color[2], Color[3]};
    SanitizeRTVClearColor(AttachmentDesc.Texture->pixelFormat(AttachmentDesc.View), encoder_info->color);
    encoder_info->attachment = AttachmentDesc.Texture->view(AttachmentDesc.View);
    encoder_info->array_length = AttachmentDesc.RenderTargetArrayLength;
    encoder_info->width = AttachmentDesc.Width;
    encoder_info->height = AttachmentDesc.Height;
    encoder_info->depth_plane = AttachmentDesc.DepthPlane;
    EndCommandListPass();
  };

  template <typename T>
  void
  ClearUnorderedAccessView(
      D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, const T Values[4], UINT RectCount, const D3D12_RECT *pRects,
      const char *pCall
  ) {
    ShaderVisibleDescriptorCPUStorage Descriptor;
    {
      auto [lock, Heap, Index] = LockShaderVisibleDescriptor(device_, CpuHandle, pCall);
      if (!Heap)
        return;
      Descriptor = Heap->GetDescriptor(Index);
    }
    if (!Values || (RectCount && !pRects))
      return;
    const std::array<T, 4> color{Values[0], Values[1], Values[2], Values[3]};
    const auto &Slice = Descriptor.slice;
    auto &clear_uav = allocator_->clear_uav_;
    EndCommandListPass();
    switch (Descriptor.type) {
    case ShaderVisibleDescriptorType::UAVBuffer:
      if (!Descriptor.buffer)
        return;
      allocator_->Retain(Descriptor.buffer);
      clear_uav.begin(color, Descriptor.buffer.ptr(), Slice.byteOffset, Slice.byteLength);
      break;
    case ShaderVisibleDescriptorType::UAVTexture:
      if (!Descriptor.texture)
        return;
      allocator_->Retain(Descriptor.texture);
      clear_uav.begin(color, Descriptor.texture.ptr(), Descriptor.texture_view, Descriptor.planes);
      break;
    case ShaderVisibleDescriptorType::UAVTexelBuffer:
      if (!Descriptor.buffer)
        return;
      allocator_->Retain(Descriptor.buffer);
      clear_uav.begin(color, Descriptor.buffer.ptr(), Descriptor.buffer_view, Slice.firstElement, Slice.elementCount);
      break;
    default:
      return;
    }

    if (!RectCount)
      clear_uav.clear();
    for (unsigned i = 0; i < RectCount; i++)
      clear_uav.clear(pRects[i].left, pRects[i].top, pRects[i].right, pRects[i].bottom);
    clear_uav.end();
  }

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewUint(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const UINT Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    if (!Recording())
      return;
    ClearUnorderedAccessView(CpuHandle, Values, RectCount, pRects, "ClearUnorderedAccessViewUint");
  };

  void STDMETHODCALLTYPE
  ClearUnorderedAccessViewFloat(
      D3D12_GPU_DESCRIPTOR_HANDLE GpuHandle, D3D12_CPU_DESCRIPTOR_HANDLE CpuHandle, ID3D12Resource *pResource,
      const float Values[4], UINT RectCount, const D3D12_RECT *pRects
  ) {
    if (!Recording())
      return;
    ClearUnorderedAccessView(CpuHandle, Values, RectCount, pRects, "ClearUnorderedAccessViewFloat");
  };

  void STDMETHODCALLTYPE DiscardResource(ID3D12Resource *pResource, const D3D12_DISCARD_REGION *pRegion) {
    // do nothing for now
  };

  void STDMETHODCALLTYPE
  BeginQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    if (!Recording())
      return;
    if (!pHeap || Index >= static_cast<MTLD3D12QueryHeap *>(pHeap)->query_count)
      return;
    switch (Type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION: {
      allocator_->RetainHeap(pHeap);
      if (!occlusion_query_state_.Begin(
              static_cast<MTLD3D12QueryHeap *>(pHeap), Index, vro_state_.getNextReadOffset()
          )) {
        ERR("D3D12CommandList::BeginQuery(): exists outstanding `BeginQuery()` of occlusion query at index ", Index);
        cmdlist_valid_ = false;
      }
      break;
    }
    default: {
      DEBUG("BeginQuery ", Type);
      break;
    }
    }
  };

  void STDMETHODCALLTYPE
  EndQuery(ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT Index) {
    if (!Recording())
      return;
    if (!pHeap || Index >= static_cast<MTLD3D12QueryHeap *>(pHeap)->query_count)
      return;
    switch (Type) {
    case D3D12_QUERY_TYPE_OCCLUSION:
    case D3D12_QUERY_TYPE_BINARY_OCCLUSION: {
      if (!occlusion_query_state_.End(static_cast<MTLD3D12QueryHeap *>(pHeap), Index, vro_state_.getNextReadOffset())) {
        ERR("D3D12CommandList::EndQuery(): called without corresponding `BeginQuery()` at index ", Index);
        cmdlist_valid_ = false;
      }
      break;
    }
    default: {
      DEBUG("EndQuery ", Type);
      break;
    }
    }
  };

  void STDMETHODCALLTYPE
  ResolveQueryData(
      ID3D12QueryHeap *pHeap, D3D12_QUERY_TYPE Type, UINT StartIndex, UINT QueryCount, ID3D12Resource *pDstBuffer,
      UINT64 AlignedDstBufferOffset
  ) {
    if (!Recording())
      return;
    if (Type == D3D12_QUERY_TYPE_OCCLUSION || Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION) {
      auto heap = static_cast<MTLD3D12QueryHeap *>(pHeap);
      auto Dst = static_cast<MTLD3D12Resource *>(pDstBuffer);
      if (!heap || !Dst || !Dst->buffer || StartIndex > heap->query_count ||
          QueryCount > heap->query_count - StartIndex)
        return;
      const uint64_t length = Dst->buffer->length(), size = QueryCount * sizeof(uint64_t);
      if (AlignedDstBufferOffset > length || size > length - AlignedDstBufferOffset)
        return;
      allocator_->RetainHeap(heap);
      allocator_->Retain(Dst->buffer);
      OcclusionQueryResolveInfo info;
      for (unsigned i = 0; i < QueryCount && Recording(); i++) {
        if (occlusion_query_state_.GetResolveInfo(heap, StartIndex + i, info)) {
          if (~info.visibility_offset_start)
            ResolveOcclusionQueryData(info);
        } else {
          ERR("D3D12CommandList::ResolveQueryData(): `BeginQuery()` without corresponding `EndQuery()` at index ", StartIndex + i);
          cmdlist_valid_ = false;
        }
      }

      if (!PreBlit())
        return;

      for (unsigned i = 0; i < QueryCount && Recording(); i++) {
        auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
        cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
        cmd_cp.src = heap->query_heap;
        cmd_cp.dst = Dst->buffer->current()->buffer();
        cmd_cp.src_offset = sizeof(uint64_t) * ((StartIndex + i) * 2 + (Type == D3D12_QUERY_TYPE_BINARY_OCCLUSION));
        cmd_cp.dst_offset = AlignedDstBufferOffset + sizeof(uint64_t) * i;
        cmd_cp.copy_length = sizeof(uint64_t);
      }

      return;
    }
    DEBUG("ResolveQueryData ", Type);
  };

  void
  BumpVisibilityResultOffset() {
    auto encoder = allocator_->CurrentPass<RenderEncoderData, EncoderType::Render>();
    if (!encoder)
      return;
    bool has_outstanding_query = occlusion_query_state_.HasOutstandingQuery();
    encoder->use_visibility_result = encoder->use_visibility_result || has_outstanding_query;

    uint64_t offset;
    if (vro_state_.tryGetNextWriteOffset(has_outstanding_query, offset)) {
      auto &cmd = allocator_->EncodeRenderCommand<wmtcmd_render_setvisibilitymode>();
      cmd.type = WMTRenderCommandSetVisibilityMode;
      if (~offset == 0) {
        cmd.mode = WMTVisibilityResultModeDisabled;
        cmd.offset = 0;
      } else {
        cmd.mode = WMTVisibilityResultModeCounting;
        cmd.offset = offset * sizeof(uint64_t);
      }
    }
  }

  void
  ResolveOcclusionQueryData(OcclusionQueryResolveInfo const &info) {
    if (list_current_encoder_type_ != EncoderType::OcclusionQueryResolve)
      StartCommandListPass<OcclusionQueryResolveEncoderData>();
    auto encoder = allocator_->CurrentPass<OcclusionQueryResolveEncoderData, EncoderType::OcclusionQueryResolve>();
    if (!encoder)
      return;
    allocator_->Count(sizeof(info));
    encoder->info.push_back(info);
  }

  void STDMETHODCALLTYPE SetPredication(ID3D12Resource *pBuffer, UINT64 AlignedBufferOffset, D3D12_PREDICATION_OP Op) {
    if (!Recording())
      return;
    // No buffer turns predication off, the state every list starts in.
    if (pBuffer)
      RefuseUnsupported(UnsupportedCall::Predication, "SetPredication with a buffer");
  };

  void STDMETHODCALLTYPE SetMarker(UINT Metadata, const void *data, UINT size) {
    // TODO: no-op for now
  };

  void STDMETHODCALLTYPE BeginEvent(UINT Metadata, const void *data, UINT size) {
    // TODO: no-op for now
  };

  void STDMETHODCALLTYPE EndEvent() {
    // TODO: no-op for now
  };

  void STDMETHODCALLTYPE ExecuteIndirect(
      ID3D12CommandSignature *pCommandSignature, UINT MaxCommandCount, ID3D12Resource *pArgBuffer,
      UINT64 ArgBufferOffset, ID3D12Resource *pCountBuffer, UINT64 CountBufferOffset
  ) {
    if (!Recording())
      return;
    auto sig = static_cast<MTLD3D12CommandSignature *>(pCommandSignature);
    auto arg_buffer = static_cast<MTLD3D12Resource *>(pArgBuffer);
    if (!sig || !arg_buffer || !arg_buffer->buffer || !MaxCommandCount)
      return;
    bool dispatch = sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH;
    auto rootsig = dispatch ? rootsig_compute_.ptr() : rootsig_graphics_.ptr();
    if (dispatch ? !pso_compute_ : !pso_graphics_)
      return;
    if ((!dispatch || sig->UpdateRootArguments) && !rootsig)
      return;
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED && !sig->UpdateIndexBuffer && !index_buffer)
      return;
    if (MaxCommandCount > kMaxIndirectCommands) {
      ERR("ExecuteIndirect: ", MaxCommandCount, " commands, over ", kMaxIndirectCommands, ", refused");
      return;
    }
    allocator_->Retain(arg_buffer->buffer);
    allocator_->Retain(sig->resolver);
    auto ArgBufferAddress = arg_buffer->buffer->current()->gpuAddress() + ArgBufferOffset;
    uint64_t CountBufferAddress = 0;
    if (auto count_buffer = static_cast<MTLD3D12Resource *>(pCountBuffer)) {
      if (!count_buffer->buffer)
        return;
      allocator_->Retain(count_buffer->buffer);
      CountBufferAddress = count_buffer->buffer->current()->gpuAddress() + CountBufferOffset;
    }
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH) {
      if (!PreDispatch(sig->UpdateRootArguments))
        return;
      if (!ReserveIndirectArguments(sig->UpdateRootArguments ? rootsig : nullptr, 0, MaxCommandCount))
        return;

      auto cmd = allocator_->EncodeIndirectComputeCommand(sig, pso_compute_.ptr(), MaxCommandCount);
      if (!cmd) {
        ERR("ExecuteIndirect: no indirect command buffer for ", MaxCommandCount, " dispatches, refused");
        return;
      }
      cmd->max_count_buffer = CountBufferAddress;
      cmd->argument_buffer = ArgBufferAddress;

      if (sig->UpdateRootArguments) {
        cmd->rootsig_qwords =
            EncodeRootArgument(rootsig_compute_.ptr(), rootarg_compute_staging_, MaxCommandCount).address;
        cmd->rootsig_qwords_stride = rootsig_compute_->UploadQwords;
        cmd->static_samplers = EncodeStaticSamplers(rootsig_compute_.ptr()).address;
      }

      return;
    }
    WMTPrimitiveType primitive_type;
    uint32_t cp_count;
    if (!to_metal_primitive_type(topology_, primitive_type, cp_count))
      return;
    bool encode_binding = sig->UpdateRootArguments || sig->UpdateIndexBuffer || sig->UpdateVertexBuffers ||
                          pso_graphics_->is_geometry || pso_graphics_->is_tess;
    if (pso_graphics_->is_tess && !cp_count)
      return;
    DrawCallStatus status = PreDraw(encode_binding);
    if (status == DrawCallStatus::Invalid)
      return;
    uint64_t per_command = encode_binding ? VertexBufferTableStride() : 0;
    if (status != DrawCallStatus::Ordinary)
      per_command += sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) + sizeof(D3D12_DISPATCH_ARGUMENTS);
    if (!ReserveIndirectArguments(encode_binding ? rootsig : nullptr, per_command, MaxCommandCount))
      return;

    BumpVisibilityResultOffset();
    auto cmd = allocator_->EncodeIndirectRenderCommand(sig, pso_graphics_.ptr(), MaxCommandCount, topology_);
    if (!cmd) {
      ERR("ExecuteIndirect: no indirect command buffer for ", MaxCommandCount, " draws, refused");
      return;
    }
    cmd->max_count_buffer = CountBufferAddress;
    cmd->argument_buffer = ArgBufferAddress;
    cmd->primitive_type = primitive_type;
    if (sig->CommandType == D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED) {
      cmd->index_buffer = index_buffer_address;
      cmd->index_buffer_format = index_type == WMTIndexTypeUInt32 ? DXGI_FORMAT_R32_UINT : DXGI_FORMAT_R16_UINT;
    } else {
      cmd->index_buffer = 0;
      cmd->index_buffer_format = DXGI_FORMAT_UNKNOWN;
    }
    if (status == DrawCallStatus::Geometry) {
      std::tie(cmd->vertex_per_warp, cmd->vertex_increment_per_warp) = get_gs_vertex_count(topology_);
    }
    if (status == DrawCallStatus::Tessellation) {
      cmd->control_point_count = cp_count;
      cmd->threads_per_patch = pso_graphics_->tess_threads_per_patch;
    }
    if (status != DrawCallStatus::Ordinary) {
      if (!device_->mesh_icb_supported)
        return ExecuteIndirectMeshUnroll(cmd, MaxCommandCount);
      cmd->dyn_ib_args =
          allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) * MaxCommandCount, 32).address;
    }
    if (!encode_binding)
      return;
    cmd->rootsig_qwords =
        EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount).address;
    cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
    cmd->static_samplers = EncodeStaticSamplers(rootsig_graphics_.ptr()).address;
    auto [VertexTables, VBStride] = PopulateVertexBufferTable(MaxCommandCount);
    cmd->vertex_buffer = VertexTables.address;
    cmd->vertex_argbuf_stride = VBStride;
  };

  // The resolver binds one buffer and reaches the rest by address, so what a call allocates has to share it.
  bool
  ReserveIndirectArguments(MTLD3D12RootSignature *pRootSig, uint64_t PerCommand, UINT MaxCommandCount) {
    constexpr uint64_t kAlignments = 6 * 64;
    uint64_t size = sizeof(IndirectRenderCommandData) + kAlignments;
    if (pRootSig) {
      PerCommand += sizeof(uint64_t) * pRootSig->UploadQwords;
      size += sizeof(uint64_t) * 4 * pRootSig->NumStaticSamplers;
    }
    if (allocator_->ReserveGPUHeap(size + PerCommand * MaxCommandCount))
      return true;
    ERR("ExecuteIndirect: no room for the arguments of ", MaxCommandCount, " commands, refused");
    return false;
  }

  void
  ExecuteIndirectMeshUnroll(IndirectRenderCommandData *cmd, UINT MaxCommandCount) {
    auto IBArgs = allocator_->AllocateGPUHeap(sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS) * MaxCommandCount, 32);
    cmd->dyn_ib_args = IBArgs.address;
    auto DrawArgs = allocator_->AllocateGPUHeap(sizeof(D3D12_DISPATCH_ARGUMENTS) * MaxCommandCount, 32);
    cmd->static_samplers = DrawArgs.address;
    auto RootArgs = EncodeRootArgument(rootsig_graphics_.ptr(), rootarg_graphics_staging_, MaxCommandCount);
    cmd->rootsig_qwords = RootArgs.address;
    cmd->rootsig_qwords_stride = rootsig_graphics_->UploadQwords;
    auto [VertexTables, VBStride] = PopulateVertexBufferTable(MaxCommandCount);
    cmd->vertex_buffer = VertexTables.address;
    cmd->vertex_argbuf_stride = VBStride;

    {
      auto Samplers = EncodeStaticSamplers(rootsig_graphics_.ptr());
      auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
      cmd_fsargbuf.buffer = Samplers.buffer;
      cmd_fsargbuf.offset = Samplers.offset;
      cmd_fsargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
      cmd_osargbuf.buffer = Samplers.buffer;
      cmd_osargbuf.offset = Samplers.offset;
      cmd_osargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
      auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
      cmd_msargbuf.buffer = Samplers.buffer;
      cmd_msargbuf.offset = Samplers.offset;
      cmd_msargbuf.index = SM50_BINDING_INDEX_STATIC_SAMPLERS;
    }

    for (unsigned i = 0; i < MaxCommandCount; i++) {

      auto IBArgOffsetLocal = IBArgs.offset + i * sizeof(DXMT_DRAW_DYNAMIC_IB_ARGUMENTS);
      auto VBOffsetLocal = VertexTables.offset + i * VBStride;
      auto RAOffsetLocal = RootArgs.offset + i * sizeof(uint64_t) * rootsig_graphics_->UploadQwords;

      auto &cmd_osvb = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osvb.type = WMTRenderCommandSetObjectBuffer;
      cmd_osvb.buffer = VertexTables.buffer;
      cmd_osvb.offset = VBOffsetLocal;
      cmd_osvb.index = SM50_BINDING_INDEX_VERTEX_BUFFER;

      auto &cmd_osdrawarg = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osdrawarg.type = WMTRenderCommandSetObjectBuffer;
      cmd_osdrawarg.buffer = IBArgs.buffer;
      cmd_osdrawarg.offset = IBArgOffsetLocal;
      cmd_osdrawarg.index = SM50_BINDING_INDEX_DRAW_ARGUMENTS;

      auto &cmd_fsargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_fsargbuf.type = WMTRenderCommandSetFragmentBuffer;
      cmd_fsargbuf.buffer = RootArgs.buffer;
      cmd_fsargbuf.offset = RAOffsetLocal;
      cmd_fsargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      auto &cmd_osargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_osargbuf.type = WMTRenderCommandSetObjectBuffer;
      cmd_osargbuf.buffer = RootArgs.buffer;
      cmd_osargbuf.offset = RAOffsetLocal;
      cmd_osargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;
      auto &cmd_msargbuf = allocator_->EncodeRenderCommand<wmtcmd_render_setbuffer>();
      cmd_msargbuf.type = WMTRenderCommandSetMeshBuffer;
      cmd_msargbuf.buffer = RootArgs.buffer;
      cmd_msargbuf.offset = RAOffsetLocal;
      cmd_msargbuf.index = SM50_BINDING_INDEX_ROOT_ARGUMENTS;

      auto &cmd_mesh = allocator_->EncodeRenderCommand<wmtcmd_render_draw_meshthreadgroups_indirect>();
      cmd_mesh.type = WMTRenderCommandDrawMeshThreadgroupsIndirect;
      cmd_mesh.indirect_args_buffer = DrawArgs.buffer;
      cmd_mesh.indirect_args_offset = DrawArgs.offset + i * sizeof(D3D12_DISPATCH_ARGUMENTS);
      if (pso_graphics_->is_geometry) {
        auto [vertex_per_warp, _] = get_gs_vertex_count(topology_);
        cmd_mesh.object_threadgroup_size = {vertex_per_warp, 1, 1};
        cmd_mesh.mesh_threadgroup_size = {1, 1, 1};
      } else if (pso_graphics_->is_tess) {
        auto PatchPerGroup = 32 / pso_graphics_->tess_threads_per_patch;
        auto ThreadsPerPatch = pso_graphics_->tess_threads_per_patch;
        cmd_mesh.object_threadgroup_size = {ThreadsPerPatch, PatchPerGroup, 1};
        cmd_mesh.mesh_threadgroup_size = {32, 1, 1};
      } else {
        // unreachable
        cmd_mesh.object_threadgroup_size = {0, 0, 0};
        cmd_mesh.mesh_threadgroup_size = {0, 0, 0};
      }
    }
  }

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    if (!Recording())
      return;
    RefuseUnsupported(UnsupportedCall::AtomicCopy, "AtomicCopyBufferUINT");
  }

  void STDMETHODCALLTYPE
  AtomicCopyBufferUINT64(
      ID3D12Resource *pDstBuffer, UINT64 DstOffset, ID3D12Resource *pSrcBuffer, UINT64 SrcOffset, UINT Dependencies,
      ID3D12Resource *const *ppDependentResources, const D3D12_SUBRESOURCE_RANGE_UINT64 *pDependentSubresourceRanges
  ) {
    if (!Recording())
      return;
    RefuseUnsupported(UnsupportedCall::AtomicCopy, "AtomicCopyBufferUINT64");
  }

  void STDMETHODCALLTYPE
  OMSetDepthBounds(FLOAT Min, FLOAT Max) {
    if (!Recording())
      return;
    WARN("OMSetDepthBounds: ignoring (", Min, ", ", Max, ")");
  }

  void STDMETHODCALLTYPE
  SetSamplePositions(UINT NumSamplesPerPixel, UINT NumPixels, D3D12_SAMPLE_POSITION *pSamplePositions) {
    if (!Recording())
      return;
    // No samples restores the standard positions, the ones every pass uses.
    if (NumSamplesPerPixel)
      RefuseUnsupported(UnsupportedCall::SamplePositions, "SetSamplePositions");
  }

  void STDMETHODCALLTYPE
  ResolveSubresourceRegion(
      ID3D12Resource *pDstResource, UINT DstSubresource, UINT DstX, UINT DstY, ID3D12Resource *pSrcResource,
      UINT SrcSubresource, D3D12_RECT *pSrcRect, DXGI_FORMAT Format, D3D12_RESOLVE_MODE ResolveMode
  ) {
    if (!Recording())
      return;
    // Metal's resolve only averages colour.
    if (ResolveMode != D3D12_RESOLVE_MODE_AVERAGE ||
        !EncodeResolve(pDstResource, DstSubresource, DstX, DstY, pSrcResource, SrcSubresource, pSrcRect, Format))
      RefuseUnsupported(UnsupportedCall::Resolve, "ResolveSubresourceRegion");
  }

  void STDMETHODCALLTYPE
  SetViewInstanceMask(UINT Mask) {
    if (!Recording())
      return;
    RefuseUnsupported(UnsupportedCall::ViewInstancing, "SetViewInstanceMask");
  }

  void STDMETHODCALLTYPE
  WriteBufferImmediate(
      UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams, const D3D12_WRITEBUFFERIMMEDIATE_MODE *pModes
  ) {
    if (!Recording())
      return;
    /**
    FIXME: mode is deliberately ignored for now
    TODO(fence): needs guarantee of this blit pass waiting all previous commands
    */
    if (!pParams || !Count || !PreBlit())
      return;
    const uint64_t size = Count * sizeof(uint32_t);
    if (!allocator_->ReserveGPUHeap(size + 16)) {
      ERR("WriteBufferImmediate: no room for ", Count, " values, refused");
      return;
    }

    auto values = allocator_->AllocateGPUHeap(size, 16);
    for (unsigned i = 0; i < Count; i++) {
      uint64_t DstOffset;
      if (pParams[i].Dest & 3)
        continue;
      auto Dst = device_->LookupBufferByVA(pParams[i].Dest, sizeof(uint32_t), &DstOffset);
      if (!Dst)
        continue;
      allocator_->Retain(Dst);

      reinterpret_cast<uint32_t *>(values.mapped)[i] = pParams[i].Value;
      auto &cmd_cp = allocator_->EncodeBlitCommand<wmtcmd_blit_copy_from_buffer_to_buffer>();
      cmd_cp.type = WMTBlitCommandCopyFromBufferToBuffer;
      cmd_cp.src = values.buffer;
      cmd_cp.dst = Dst;
      cmd_cp.src_offset = values.offset + i * sizeof(uint32_t);
      cmd_cp.dst_offset = DstOffset;
      cmd_cp.copy_length = sizeof(uint32_t);
    }
  }
};

HRESULT STDMETHODCALLTYPE
MTLD3D12CommandAllocatorImpl::CreateCommandList(
    UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
    void **ppCommandList
) {
  if (Type != type_)
    return E_INVALIDARG;
  if (Type == D3D12_COMMAND_LIST_TYPE_BUNDLE)
    return CreateBundle(device_, pInitialPipelineState, riid, ppCommandList);

  auto cmd_list = Com(new MTLD3D12GraphicsCommandListImpl(device_, Type));
  HRESULT hr = cmd_list->Initialize(this, pInitialPipelineState);
  if (FAILED(hr))
    return hr;
  return cmd_list->QueryInterface(riid, ppCommandList);
}

}; // namespace dxmt