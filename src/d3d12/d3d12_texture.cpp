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

#include "d3d12_device.hpp"
#include "d3d12_pageable.hpp"
#include "dxmt_format.hpp"
#include "com/com_pointer.hpp"
#ifdef DXMT_NATIVE
#include "d3d11.h"
#include "dxmt_shared_texture.hpp"
#include <unistd.h>
#endif

namespace dxmt {

static bool
IsWithinTextureLimits(const D3D12_RESOURCE_DESC &Desc) {
  if (!Desc.Width || !Desc.Height || !Desc.DepthOrArraySize)
    return false;
  switch (Desc.Dimension) {
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D:
    return Desc.Width <= D3D12_REQ_TEXTURE1D_U_DIMENSION && Desc.Height == 1 && Desc.SampleDesc.Count == 1 &&
           Desc.DepthOrArraySize <= D3D12_REQ_TEXTURE1D_ARRAY_AXIS_DIMENSION;
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D:
    return std::max<UINT64>(Desc.Width, Desc.Height) <= D3D12_REQ_TEXTURE2D_U_OR_V_DIMENSION &&
           Desc.DepthOrArraySize <= D3D12_REQ_TEXTURE2D_ARRAY_AXIS_DIMENSION;
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D:
    return std::max<UINT64>({Desc.Width, Desc.Height, Desc.DepthOrArraySize}) <=
               D3D12_REQ_TEXTURE3D_U_V_OR_W_DIMENSION &&
           Desc.SampleDesc.Count == 1;
  default:
    return false;
  }
}

HRESULT
PopulateWMTTextureInfo(WMT::Device Device, WMTTextureInfo &InfoOut, const D3D12_RESOURCE_DESC &Desc) {
  if (!IsWithinTextureLimits(Desc))
    return E_INVALIDARG;

  MTL_DXGI_FORMAT_DESC Format;
  HRESULT hr = MTLQueryDXGIFormat(Device, Desc.Format, Format);
  if (FAILED(hr))
    return hr;

  InfoOut.pixel_format = Format.PixelFormat;

  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) {
    switch (Format.PixelFormat) {
    case WMTPixelFormatR32Uint:
    case WMTPixelFormatR32Sint:
    case WMTPixelFormatR32Float:
      InfoOut.pixel_format = WMTPixelFormatDepth32Float;
      break;
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
      InfoOut.pixel_format = WMTPixelFormatDepth16Unorm;
      break;
    default:
      break;
    }
  }

  switch (Desc.Dimension) {
  default:
    return E_INVALIDARG;
  case D3D12_RESOURCE_DIMENSION_TEXTURE1D: {
    if (Format.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER))
      return E_INVALIDARG;
    InfoOut.width = Desc.Width;
    InfoOut.height = 1;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.DepthOrArraySize > 1)
      InfoOut.type = WMTTextureType2DArray;
    else
      InfoOut.type = WMTTextureType2D;
    InfoOut.sample_count = 1;
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE2D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = 1;
    InfoOut.array_length = Desc.DepthOrArraySize;
    if (Desc.SampleDesc.Count == 0)
      return E_INVALIDARG;
    if (Desc.SampleDesc.Count > 1) {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DMultisampleArray;
      else
        InfoOut.type = WMTTextureType2DMultisample;
      InfoOut.sample_count = Desc.SampleDesc.Count;
    } else {
      if (Desc.DepthOrArraySize > 1)
        InfoOut.type = WMTTextureType2DArray;
      else
        InfoOut.type = WMTTextureType2D;
      InfoOut.sample_count = 1;
    }
    break;
  }
  case D3D12_RESOURCE_DIMENSION_TEXTURE3D: {
    InfoOut.width = Desc.Width;
    InfoOut.height = Desc.Height;
    InfoOut.depth = Desc.DepthOrArraySize;
    InfoOut.array_length = 1;
    InfoOut.type = WMTTextureType3D;
    InfoOut.sample_count = 1;
    break;
  }
  }

  const uint32_t full_chain =
      InfoOut.sample_count > 1 ? 1 : 32 - __builtin_clz(InfoOut.width | InfoOut.height | InfoOut.depth);
  if (Desc.MipLevels > full_chain)
    return E_INVALIDARG;
  InfoOut.mipmap_level_count = Desc.MipLevels ? Desc.MipLevels : full_chain;
  if (!MTLFitsTexelGroups(
          Format, Desc.Width, InfoOut.array_length, InfoOut.mipmap_level_count,
          Desc.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D || InfoOut.sample_count > 1,
          Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL |
                        D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
      ))
    return E_INVALIDARG;

  WMTTextureUsage Usage = WMTTextureUsagePixelFormatView;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
    Usage |= WMTTextureUsageRenderTarget;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    Usage |= WMTTextureUsageRenderTarget;
  if (Desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS) {
    Usage |= WMTTextureUsageShaderRead | WMTTextureUsageShaderWrite;
    if (Format.PixelFormat == WMTPixelFormatR32Uint || Format.PixelFormat == WMTPixelFormatR32Sint ||
        (Format.PixelFormat == WMTPixelFormatRG32Uint && Device.supportsFamily(WMTGPUFamilyApple8)))
      Usage |= WMTTextureUsageShaderAtomic;
  }
  if (!(Desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    Usage |= WMTTextureUsageShaderRead;
  InfoOut.usage = Usage;

  // TODO: decide storage mode
  InfoOut.options = WMTResourceHazardTrackingModeUntracked;

  if (Desc.Alignment) {
    if (Desc.Alignment != D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT &&
        Desc.Alignment != D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT &&
        (Desc.SampleDesc.Count == 1 || Desc.Alignment != D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT))
      return E_INVALIDARG;

    if (Desc.Alignment == D3D12_SMALL_RESOURCE_PLACEMENT_ALIGNMENT) {
      // Textures with UNKNOWN layout without MSAA and without render-target nor depth-stencil flags may be created with
      // 4KB Alignment
      if (Desc.Layout != D3D12_TEXTURE_LAYOUT_UNKNOWN)
        return E_INVALIDARG;
      if (Desc.Flags & (D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL | D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET))
        return E_INVALIDARG;
      if (Desc.SampleDesc.Count > 1)
        return E_INVALIDARG;

      WMTTextureInfo info_one_slice = InfoOut;
      info_one_slice.mipmap_level_count = 1;
      info_one_slice.array_length = 1;
      auto size_and_align = Device.heapTextureSizeAndAlign(info_one_slice);
      // Applications can create smaller aligned resources when the estimated size of the most-detailed mip level is a
      // total of the larger alignment restriction or less.
      if (size_and_align.size > D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT)
        return E_INVALIDARG;
    }
  }

  return S_OK;
};

WMTPixelFormat
EncodeComponentMapping(UINT Shader4ComponentMapping, WMTPixelFormat Format) {

#define DX2MTL_SWIZZLE(x) ((x) + 2) % 6

  auto MappingR = DX2MTL_SWIZZLE(Shader4ComponentMapping & 0x7);
  auto MappingG = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 3) & 0x7);
  auto MappingB = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 6) & 0x7);
  auto MappingA = DX2MTL_SWIZZLE((Shader4ComponentMapping >> 9) & 0x7);
  auto DecodedR = GET_SWIZZLE_RED(Format);
  auto DecodedG = GET_SWIZZLE_GREEN(Format);
  auto DecodedB = GET_SWIZZLE_BLUE(Format);
  auto DecodedA = GET_SWIZZLE_ALPHA(Format);
  uint32_t Map[6] = {0, 1, DecodedR, DecodedG, DecodedB, DecodedA};
  return WMTPixelFormat(ENCODE_FORMAT_SWIZZLE(Format, Map[MappingR], Map[MappingG], Map[MappingB], Map[MappingA]));
}

#ifdef DXMT_NATIVE
// A shared texture's descriptor describes it in Direct3D 11 terms, so a Direct3D 11 device opens it too.
static dxn_texture_meta
SharedTextureMeta(const D3D12_RESOURCE_DESC &desc) {
  dxn_texture_meta meta = {};
  meta.width = desc.Width;
  meta.height = desc.Height;
  meta.mip_levels = desc.MipLevels;
  meta.array_size = desc.DepthOrArraySize;
  meta.dxgi_format = desc.Format;
  meta.sample_count = desc.SampleDesc.Count;
  meta.sample_quality = desc.SampleDesc.Quality;
  meta.usage = D3D11_USAGE_DEFAULT;
  if (!(desc.Flags & D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE))
    meta.bind_flags |= D3D11_BIND_SHADER_RESOURCE;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
    meta.bind_flags |= D3D11_BIND_RENDER_TARGET;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)
    meta.bind_flags |= D3D11_BIND_DEPTH_STENCIL;
  if (desc.Flags & D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS)
    meta.bind_flags |= D3D11_BIND_UNORDERED_ACCESS;
  meta.misc_flags = D3D11_RESOURCE_MISC_SHARED;
  return meta;
}
#endif

class MTLD3D12Texture : public MTLD3D12Pageable<MTLD3D12Resource> {
  D3D12_RESOURCE_DESC desc_;
  D3D12_HEAP_PROPERTIES heap_props_;
  D3D12_HEAP_FLAGS heap_flags_;
#ifdef DXMT_NATIVE
  // A texture committed on a shared heap, or opened from another's descriptor, lives in shared memory this owns.
  dxn_shared_texture shared_ = {};
#endif

  HRESULT
  Describe(WMTTextureInfo &texture_info) {
    HRESULT hr = PopulateWMTTextureInfo(device_->GetMTLDevice(), texture_info, desc_);
    if (FAILED(hr))
      return hr;

    if (!desc_.MipLevels)
      desc_.MipLevels = texture_info.mipmap_level_count;

    if (!desc_.Alignment) {
      desc_.Alignment = desc_.SampleDesc.Count > 1 ? D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT
                                                   : D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
    }
    return S_OK;
  }

  // A linear texture over a buffer is resident through its buffer.
  WMT::Allocation
  ResidentAllocation() {
    auto allocation = texture->current();
    if (WMT::Buffer buffer = allocation->buffer())
      return buffer;
    return allocation->texture();
  }

#ifdef DXMT_NATIVE
  HRESULT
  AllocateShared(const WMTTextureInfo &texture_info, const dxn_shared_texture *pOpened) {
    Rc<Texture> shared_texture;
    Rc<TextureAllocation> allocation;
    HRESULT hr = AllocateShmLinearTexture2D(
        device_->GetMTLDevice(), SharedTextureMeta(desc_), texture_info, pOpened ? pOpened->fd : -1,
        pOpened ? pOpened->planes[0].pitch : 0, pOpened ? pOpened->size : 0, pOpened ? pOpened->planes[0].offset : 0,
        shared_texture, allocation, shared_
    );
    if (FAILED(hr))
      return hr;
    texture = std::move(shared_texture);
    texture->rename(std::move(allocation));
    device_->RegisterResidency(ResidentAllocation());
    return S_OK;
  }
#endif

public:
  MTLD3D12Texture(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Resource>(pDevice) {}

  HRESULT
  Initialize(
      const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags, const D3D12_RESOURCE_DESC *pDesc,
      D3D12_RESOURCE_STATES InitialState, MTLD3D12Heap *pHeap, UINT64 HeapOffset
  ) {
    // TODO: validate and normalize
    desc_ = *pDesc;
    heap_props_ = *pHeapProps;
    heap_flags_ = HeapFlags;
#ifdef DXMT_NATIVE
    // Every shared texture here is linear, as the flag asks; it is not part of the resource's description.
    heap_flags_ = (D3D12_HEAP_FLAGS)(heap_flags_ & ~DXN_MISC_LINEAR_EXPORT);
#endif

    switch (InitialState) {
    case D3D12_RESOURCE_STATE_RENDER_TARGET: {
      if (desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET)
        break;
      return E_INVALIDARG;
    }
    default:
      break;
    }

    WMTTextureInfo texture_info;
    HRESULT hr = Describe(texture_info);
    if (FAILED(hr))
      return hr;

#ifdef DXMT_NATIVE
    if ((heap_flags_ & D3D12_HEAP_FLAG_SHARED) && !pHeap)
      return AllocateShared(texture_info, nullptr);
#endif

    if (pHeap) {
      auto size_and_align = device_->GetMTLDevice().heapTextureSizeAndAlign(texture_info);
      auto heap_size = pHeap->GetDesc().SizeInBytes;
      if (HeapOffset > heap_size || size_and_align.size > heap_size - HeapOffset)
        return E_INVALIDARG;
    }

    Rc<Texture> created = new Texture(texture_info, device_->GetMTLDevice());
    Flags<TextureAllocationFlag> flags = {};
    auto allocation = pHeap ? created->allocate(flags, pHeap->heap, HeapOffset) : created->allocate(flags);
    if (!allocation->texture()) {
      ERR("D3D12Texture: Metal made no texture of ", desc_.Width, "x", desc_.Height, "x", desc_.DepthOrArraySize);
      return pHeap ? E_INVALIDARG : E_OUTOFMEMORY;
    }
    created->rename(std::move(allocation));
    texture = std::move(created);
    if (!pHeap)
      device_->RegisterResidency(ResidentAllocation());

    return S_OK;
  };

#ifdef DXMT_NATIVE
  HRESULT
  Open(const D3D12_RESOURCE_DESC &desc, const dxn_shared_texture *pShared) {
    desc_ = desc;
    heap_props_ = {D3D12_HEAP_TYPE_DEFAULT, D3D12_CPU_PAGE_PROPERTY_UNKNOWN, D3D12_MEMORY_POOL_UNKNOWN, 1, 1};
    heap_flags_ = D3D12_HEAP_FLAG_SHARED;

    WMTTextureInfo texture_info;
    HRESULT hr = Describe(texture_info);
    if (FAILED(hr))
      return hr;
    return AllocateShared(texture_info, pShared);
  }

  const dxn_shared_texture *
  SharedTexture() final {
    return shared_.magic == DXN_SHARED_TEXTURE_MAGIC ? &shared_ : nullptr;
  }
#endif

  ~MTLD3D12Texture() {
    if (texture && texture->current() && !texture->current()->flags().test(TextureAllocationFlag::AllocatedOnHeap))
      device_->UnregisterResidency(ResidentAllocation());
#ifdef DXMT_NATIVE
    CloseSharedTexture(shared_);
#endif
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12Resource)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12Texture: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual HRESULT STDMETHODCALLTYPE
  Map(UINT Subresource, const D3D12_RANGE *pReadRange, void **ppData) {
    if (!IsCpuVisibleHeap(&heap_props_))
      return E_INVALIDARG;
    UINT subresource_count = desc_.MipLevels;
    if (desc_.Dimension != D3D12_RESOURCE_DIMENSION_TEXTURE3D)
      subresource_count *= desc_.DepthOrArraySize;
    if (Subresource >= subresource_count)
      return E_INVALIDARG;
    if (ppData || (desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D && desc_.MipLevels > 1))
      return E_INVALIDARG;
    return S_OK;
  };

  virtual void STDMETHODCALLTYPE Unmap(UINT Subresource, const D3D12_RANGE *pWrittenRange) {};

  virtual D3D12_RESOURCE_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_RESOURCE_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };

  virtual D3D12_GPU_VIRTUAL_ADDRESS STDMETHODCALLTYPE
  GetGPUVirtualAddress() {
    return 0;
  };

  // A block compressed box covers whole 4x4 blocks, the last of which may end at
  // the mip's edge.
  static bool
  IsBoxOnBlocks(const D3D12_BOX &box, const D3D12_BOX &mip, const MTL_DXGI_FORMAT_DESC &Format) {
    if (!(Format.Flag & MTL_DXGI_FORMAT_BC))
      return true;
    return !((box.left | box.top) & 3) && (!(box.right & 3) || box.right == mip.right) &&
           (!(box.bottom & 3) || box.bottom == mip.bottom);
  }

  // Where a CPU copy goes, S_FALSE for an empty box. Windows takes no multisampled or depth-stencil texture either.
  HRESULT
  FindCpuCopy(UINT Subresource, const D3D12_BOX *pBox, D3D12_BOX &Box, uint32_t &Level, uint32_t &Slice) {
    MTL_DXGI_FORMAT_DESC Format;
    if (FAILED(MTLQueryDXGIFormat(device_->GetMTLDevice(), desc_.Format, Format)))
      return E_INVALIDARG;
    if ((desc_.Flags & D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL) || desc_.SampleDesc.Count > 1 ||
        (Format.Flag & (MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER)))
      return E_INVALIDARG;
    if (Subresource >= GetSubresourceCount(desc_))
      return E_INVALIDARG;
    uint32_t Plane = 0;
    DecomposeSubresource(desc_, Subresource, &Level, &Slice, &Plane);
    if (Plane || Level >= texture->miplevelCount() || Slice >= texture->arrayLength())
      return E_INVALIDARG;

    const D3D12_BOX full_box = GetResourceExtent(desc_, Level);
    Box = pBox ? *pBox : full_box;
    if (!IsD3D12BoxInBounds(Box, full_box))
      return E_INVALIDARG;
    if (Box.left == Box.right || Box.top == Box.bottom || Box.front == Box.back)
      return S_FALSE;
    return IsBoxOnBlocks(Box, full_box, Format) ? S_OK : E_INVALIDARG;
  }

  virtual HRESULT STDMETHODCALLTYPE
  WriteToSubresource(
      UINT DstSubresource, const D3D12_BOX *pDstBox, const void *pSrcData, UINT SrcRowPitch, UINT SrcSlicePitch
  ) {
    if (!pSrcData)
      return E_INVALIDARG;
    D3D12_BOX box;
    uint32_t level = 0, slice = 0;
    HRESULT hr = FindCpuCopy(DstSubresource, pDstBox, box, level, slice);
    if (hr != S_OK)
      return FAILED(hr) ? hr : S_OK;
    texture->current()->texture().replaceRegion(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, level,
        slice, pSrcData, SrcRowPitch, desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? SrcSlicePitch : 0
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  ReadFromSubresource(
      void *pDstData, UINT DstRowPitch, UINT DstSlicePitch, UINT SrcSubresource, const D3D12_BOX *pSrcBox
  ) {
    if (!pDstData)
      return E_INVALIDARG;
    D3D12_BOX box;
    uint32_t level = 0, slice = 0;
    HRESULT hr = FindCpuCopy(SrcSubresource, pSrcBox, box, level, slice);
    if (hr != S_OK)
      return FAILED(hr) ? hr : S_OK;
    texture->current()->texture().getBytes(
        {box.left, box.top, box.front}, {box.right - box.left, box.bottom - box.top, box.back - box.front}, level,
        slice, pDstData, DstRowPitch, desc_.Dimension == D3D12_RESOURCE_DIMENSION_TEXTURE3D ? DstSlicePitch : 0
    );
    return S_OK;
  };

  virtual HRESULT STDMETHODCALLTYPE
  GetHeapProperties(D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS *pFlags) {
    if (pHeapProps)
      *pHeapProps = heap_props_;
    if (pFlags)
      *pFlags = heap_flags_;
    return S_OK;
  };

  // Metal aborts on a view it cannot make, so the descriptor is written null.
  template <typename WriteNull>
  HRESULT
  RefuseView(TextureViewDescriptor const &view, WriteNull write_null) {
    static std::atomic<uint32_t> logged{0};
    if (logged.fetch_add(1, std::memory_order_relaxed) < 32)
      WARN(
          "D3D12Texture: refused a view of type ", (unsigned)view.type, ", format ", (unsigned)view.format, ", levels ",
          view.firstMiplevel, "+", view.miplevelCount, ", slices ", view.firstArraySlice, "+", view.arraySize,
          " on type ", (unsigned)texture->textureType(), ", format ", (unsigned)texture->pixelFormat(), ", levels ",
          texture->miplevelCount(), ", slices ", texture->arrayLength()
      );
    write_null();
    return E_INVALIDARG;
  }

  virtual HRESULT STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D12_SHADER_RESOURCE_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_SHADER_RESOURCE_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [lock, Heap, Index] = LockShaderVisibleDescriptor(device_, Descriptor, "D3D12Texture::CreateShaderResourceView");
    if (!Heap)
      return E_INVALIDARG;
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, metal_format.PixelFormat);

    if (texture->pixelFormat() == WMTPixelFormatDepth32Float || texture->pixelFormat() == WMTPixelFormatDepth16Unorm) {
      view_descriptor.format = EncodeComponentMapping(ViewDesc.Shader4ComponentMapping, texture->pixelFormat());
    }

    FLOAT ResourceMinLODClamp = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_SRV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MostDetailedMip;
      if (ViewDesc.Texture1D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MostDetailedMip;
      if (ViewDesc.Texture1DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture1DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture1DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture1DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MostDetailedMip;
      if (ViewDesc.Texture2D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2D.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MostDetailedMip;
      if (ViewDesc.Texture2DArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture2DArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture2DArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture2DArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBE: {
      view_descriptor.type = WMTTextureTypeCubeArray;
      view_descriptor.firstMiplevel = ViewDesc.TextureCube.MostDetailedMip;
      if (ViewDesc.TextureCube.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCube.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCube.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 6;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCube.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY: {
      view_descriptor.type = WMTTextureTypeCubeArray;
      view_descriptor.firstMiplevel = ViewDesc.TextureCubeArray.MostDetailedMip;
      if (ViewDesc.TextureCubeArray.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.TextureCubeArray.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.TextureCubeArray.MipLevels;
      view_descriptor.firstArraySlice = ViewDesc.TextureCubeArray.First2DArrayFace;
      if (ViewDesc.TextureCubeArray.NumCubes == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.TextureCubeArray.First2DArrayFace;
      else
        view_descriptor.arraySize = std::min(ViewDesc.TextureCubeArray.NumCubes, 4096u) * 6;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.TextureCubeArray.ResourceMinLODClamp;
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      if (ViewDesc.Texture2DMSArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DMSArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_SRV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MostDetailedMip;
      if (ViewDesc.Texture3D.MipLevels == ~0u)
        view_descriptor.miplevelCount = desc_.MipLevels - ViewDesc.Texture3D.MostDetailedMip;
      else
        view_descriptor.miplevelCount = ViewDesc.Texture3D.MipLevels;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddShaderResourceView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      ResourceMinLODClamp = ViewDesc.Texture3D.ResourceMinLODClamp;
      break;
    }
    default:
      return E_INVALIDARG;
    }

    ResourceMinLODClamp = FLOAT((INT)ResourceMinLODClamp - view_descriptor.firstMiplevel);

    return Heap->AddShaderResourceView(Index, texture.ptr(), View, ResourceMinLODClamp);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateUnorderedAccessView(
      ID3D12Resource *pCounter, const D3D12_UNORDERED_ACCESS_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor
  ) {
    HRESULT hr;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [lock, Heap, Index] = LockShaderVisibleDescriptor(device_, Descriptor, "D3D12Texture::CreateUnorderedAccessView");
    if (!Heap)
      return E_INVALIDARG;
    TextureViewKey View = texture->fullView;
    TexturePlanes Planes;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = metal_format.PixelFormat;

    switch (ViewDesc.ViewDimension) {
    case D3D12_UAV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddUnorderedAccessView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddUnorderedAccessView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddUnorderedAccessView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = desc_.DepthOrArraySize - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddUnorderedAccessView(Index, &ViewDesc); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_UAV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddUnorderedAccessView(Index, &ViewDesc); });
      const uint32_t Depth = std::max(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      Planes.first = ViewDesc.Texture3D.FirstWSlice;
      Planes.count = ViewDesc.Texture3D.WSize == ~0u ? Depth - Planes.first : ViewDesc.Texture3D.WSize;
      if (Planes.first >= Depth || !Planes.count || Planes.count > Depth - Planes.first) {
        Heap->AddUnorderedAccessView(Index, &ViewDesc);
        return E_INVALIDARG;
      }
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    return Heap->AddUnorderedAccessView(Index, texture.ptr(), View, Planes);
  };

  HRESULT
  RefusePlane(MTLD3D12RenderTargetDescriptorHeap &Heap, UINT Index) {
    RefuseUnsupported(UnsupportedCall::RenderTargetView, "CreateRenderTargetView of a plane past the first");
    Heap.AddRenderTarget(Index, nullptr);
    return E_NOTIMPL;
  }

  virtual HRESULT STDMETHODCALLTYPE
  CreateRenderTargetView(const D3D12_RENDER_TARGET_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_RENDER_TARGET_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [lock, Heap, Index] = LockRenderTargetDescriptor(device_, Descriptor, "D3D12Texture::CreateRenderTargetView");
    if (!Heap)
      return E_INVALIDARG;
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;

    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = 0;

    switch (ViewDesc.ViewDimension) {
    case D3D12_RTV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2D: {
      if (ViewDesc.Texture2D.PlaneSlice)
        return RefusePlane(*Heap, Index);
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DARRAY: {
      if (ViewDesc.Texture2DArray.PlaneSlice)
        return RefusePlane(*Heap, Index);
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      if (ViewDesc.Texture2DMSArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture2DMSArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_RTV_DIMENSION_TEXTURE3D: {
      view_descriptor.type = WMTTextureType3D;
      view_descriptor.firstMiplevel = ViewDesc.Texture3D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      const uint32_t Depth = std::max(desc_.DepthOrArraySize >> ViewDesc.Texture3D.MipSlice, 1);
      const uint32_t First = ViewDesc.Texture3D.FirstWSlice;
      const uint32_t Count = ViewDesc.Texture3D.WSize == ~0u ? Depth - First : ViewDesc.Texture3D.WSize;
      // Metal does not check the planes of a pass against the attachment.
      if (First >= Depth || !Count || Count > Depth - First) {
        Heap->AddRenderTarget(Index, nullptr);
        return E_INVALIDARG;
      }
      RenderTargetDesc.DepthPlane = First;
      RenderTargetDesc.RenderTargetArrayLength = Count;
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture;
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };

  virtual HRESULT STDMETHODCALLTYPE
  CreateDepthStencilView(const D3D12_DEPTH_STENCIL_VIEW_DESC *pDesc, D3D12_CPU_DESCRIPTOR_HANDLE Descriptor) {
    HRESULT hr;
    D3D12_DEPTH_STENCIL_VIEW_DESC ViewDesc;
    if (!pDesc) {
      hr = ExtractEntireResourceViewDescription(desc_, &ViewDesc);
      if (FAILED(hr))
        return hr;
    } else {
      ViewDesc = *pDesc;
      if (ViewDesc.Format == DXGI_FORMAT_UNKNOWN)
        ViewDesc.Format = desc_.Format;
    }

    auto [lock, Heap, Index] = LockRenderTargetDescriptor(device_, Descriptor, "D3D12Texture::CreateDepthStencilView");
    if (!Heap)
      return E_INVALIDARG;
    TextureViewKey View = texture->fullView;

    TextureViewDescriptor view_descriptor;
    MTL_DXGI_FORMAT_DESC metal_format;
    hr = MTLQueryDXGIFormat(device_->GetMTLDevice(), ViewDesc.Format, metal_format);
    if (FAILED(hr))
      return hr;
    view_descriptor.format = metal_format.PixelFormat;

    MTL_RENDER_TARGET_DESC RenderTargetDesc;
    RenderTargetDesc.DepthPlane = 0;
    RenderTargetDesc.RenderTargetArrayLength = 0;
    RenderTargetDesc.Flags = ViewDesc.Flags;

    switch (ViewDesc.ViewDimension) {
    case D3D12_DSV_DIMENSION_TEXTURE1D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture1D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE1DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture1DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture1DArray.FirstArraySlice;
      if (ViewDesc.Texture1DArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture1DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture1DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2D: {
      view_descriptor.type = WMTTextureType2D; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = ViewDesc.Texture2D.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DARRAY: {
      view_descriptor.type = WMTTextureType2DArray;
      view_descriptor.firstMiplevel = ViewDesc.Texture2DArray.MipSlice;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DArray.FirstArraySlice;
      if (ViewDesc.Texture2DArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture2DArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMS: {
      view_descriptor.type = WMTTextureType2DMultisample; // FIXME: lowering to 2d array
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = 0;
      view_descriptor.arraySize = 1;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    case D3D12_DSV_DIMENSION_TEXTURE2DMSARRAY: {
      view_descriptor.type = WMTTextureType2DMultisampleArray;
      view_descriptor.firstMiplevel = 0;
      view_descriptor.miplevelCount = 1;
      view_descriptor.firstArraySlice = ViewDesc.Texture2DMSArray.FirstArraySlice;
      if (ViewDesc.Texture2DMSArray.ArraySize == ~0u)
        view_descriptor.arraySize = texture->arrayLength() - ViewDesc.Texture2DMSArray.FirstArraySlice;
      else
        view_descriptor.arraySize = ViewDesc.Texture2DMSArray.ArraySize;
      RenderTargetDesc.RenderTargetArrayLength = view_descriptor.arraySize;
      if (!texture->canView(view_descriptor))
        return RefuseView(view_descriptor, [&] { Heap->AddRenderTarget(Index, nullptr); });
      View = texture->createView(view_descriptor);
      break;
    }
    default:
      return E_INVALIDARG;
    }

    RenderTargetDesc.Texture = texture;
    RenderTargetDesc.View = View;
    RenderTargetDesc.Width = std::max<uint32_t>(1u, texture->width() >> view_descriptor.firstMiplevel);
    RenderTargetDesc.Height = std::max<uint32_t>(1u, texture->height() >> view_descriptor.firstMiplevel);

    return Heap->AddRenderTarget(Index, &RenderTargetDesc);
  };
};

HRESULT
CreateCommittedTexture(
    MTLD3D12Device *pDevice, const D3D12_HEAP_PROPERTIES *pHeapProps, D3D12_HEAP_FLAGS HeapFlags,
    const D3D12_RESOURCE_DESC *pDesc, D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue,
    REFIID riid, void **ppResource
) {
  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->Initialize(pHeapProps, HeapFlags, pDesc, InitialState, nullptr, 0);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

#ifdef DXMT_NATIVE
HRESULT
OpenSharedTexture(MTLD3D12Device *pDevice, const dxn_shared_texture *pShared, REFIID riid, void **ppResource) {
  if (!dxn_shared_check(pShared, DXN_SHARED_TEXTURE_MAGIC, sizeof(*pShared)) || pShared->fd < 0 ||
      pShared->plane_count != 1)
    return E_INVALIDARG;

  const dxn_texture_meta &meta = pShared->meta;
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = meta.width;
  desc.Height = meta.height;
  desc.DepthOrArraySize = meta.array_size;
  desc.MipLevels = meta.mip_levels;
  desc.Format = (DXGI_FORMAT)meta.dxgi_format;
  desc.SampleDesc.Count = meta.sample_count;
  desc.Layout = D3D12_TEXTURE_LAYOUT_UNKNOWN;
  if (meta.bind_flags & D3D11_BIND_RENDER_TARGET)
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  if (meta.bind_flags & D3D11_BIND_UNORDERED_ACCESS)
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  if (meta.bind_flags & D3D11_BIND_DEPTH_STENCIL) {
    desc.Flags |= D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
    if (!(meta.bind_flags & D3D11_BIND_SHADER_RESOURCE))
      desc.Flags |= D3D12_RESOURCE_FLAG_DENY_SHADER_RESOURCE;
  }

  auto texture = Com(new MTLD3D12Texture(pDevice));
  HRESULT hr = texture->Open(desc, pShared);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}
#endif

HRESULT
CreatePlacedTexture(
    MTLD3D12Device *pDevice, MTLD3D12Heap *pHeap, UINT64 HeapOffset, const D3D12_RESOURCE_DESC *pDesc,
    D3D12_RESOURCE_STATES InitialState, const D3D12_CLEAR_VALUE *OptimizedClearValue, REFIID riid, void **ppResource
) {
  if (pHeap->external) {
    ERR("CreatePlacedTexture: An imported heap holds buffers only");
    return E_INVALIDARG;
  }

  auto texture = Com(new MTLD3D12Texture(pDevice));
  D3D12_HEAP_DESC heap_desc = pHeap->GetDesc();

  if (pDesc->Flags & (D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL)) {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_RT_DS_TEXTURES)
      return E_INVALIDARG;
  } else {
    if (heap_desc.Flags & D3D12_HEAP_FLAG_DENY_NON_RT_DS_TEXTURES)
      return E_INVALIDARG;
  }

  HRESULT hr = texture->Initialize(&heap_desc.Properties, heap_desc.Flags, pDesc, InitialState, pHeap, HeapOffset);
  if (FAILED(hr))
    return hr;
  if (!ppResource)
    return S_FALSE;
  return texture->QueryInterface(riid, ppResource);
}

} // namespace dxmt