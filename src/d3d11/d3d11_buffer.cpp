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

#include "com/com_pointer.hpp"
#include "d3d11_device.hpp"
#include "dxmt_buffer.hpp"
#include "dxmt_dynamic.hpp"
#include "dxmt_format.hpp"
#include "d3d11_resource.hpp"

#include <mutex>
#include <unordered_map>

namespace dxmt {

class D3D11Buffer : public TResourceBase<tag_buffer> {
private:
#ifdef DXMT_DEBUG
  std::string debug_name;
#endif
  bool structured = false;
  bool allow_raw_view = false;

  Rc<DynamicBuffer> dynamic_;
  /* Mapped pointer -> cookie of each external allocation; an allocation
   * lives as long as the buffer, so entries are never removed. */
  std::mutex external_mutex_;
  std::unordered_map<void *, uint32_t> external_cookies_;

  using SRVBase = TResourceViewBase<tag_shader_resource_view<D3D11Buffer>>;

  class TBufferSRV : public SRVBase {

  public:
    TBufferSRV(
        const tag_shader_resource_view<>::DESC1 *pDesc, D3D11Buffer *pResource, MTLD3D11Device *pDevice,
        BufferViewKey view, BufferSlice const &slice
    ) :
        SRVBase(pDesc, pResource, pDevice) {
      buffer_ = pResource->buffer_.ptr();
      view_id_ = view;
      slice_ = slice;
      subset_ = ResourceSubsetState(slice.byteOffset, slice.byteLength);
    }

    ~TBufferSRV() {}
  };

  using UAVBase = TResourceViewBase<tag_unordered_access_view<D3D11Buffer>>;

  class UAVWithCounter : public UAVBase {
  public:
    UAVWithCounter(
        const tag_unordered_access_view<>::DESC1 *pDesc, D3D11Buffer *pResource, MTLD3D11Device *pDevice,
        BufferViewKey view, BufferSlice const &slice, Rc<Counter>&& counter
    ) :
        UAVBase(pDesc, pResource, pDevice) {
      buffer_ = pResource->buffer_.ptr();
      view_id_ = view;
      slice_ = slice;
      counter_ = std::move(counter);
      subset_ = ResourceSubsetState(slice.byteOffset, slice.byteLength);
    }
  };

public:
  bool allocated = false;

  D3D11Buffer(const tag_buffer::DESC1 *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData, MTLD3D11Device *device) :
      TResourceBase<tag_buffer>(*pDesc, device) {
    buffer_ = new Buffer(pDesc->ByteWidth, device->GetMTLDevice());
    Flags<BufferAllocationFlag> flags;
    if (!m_parent->IsTraced() && pDesc->Usage == D3D11_USAGE_DYNAMIC)
      flags.set(BufferAllocationFlag::CpuWriteCombined);
    // if (pDesc->Usage != D3D11_USAGE_DEFAULT)
    if (pDesc->Usage == D3D11_USAGE_IMMUTABLE)
      flags.set(BufferAllocationFlag::GpuReadonly);
    if (pDesc->Usage != D3D11_USAGE_DYNAMIC) {
      if (pInitialData)
        flags.set(BufferAllocationFlag::GpuManaged);
      else if (pDesc->BindFlags & kD3D11OutputBindFlags)
        flags.set(BufferAllocationFlag::GpuPrivate);
      else
        flags.set(BufferAllocationFlag::GpuManaged);
    } else {
      flags.set(BufferAllocationFlag::SuballocateFromOnePage);
#ifdef __i386__
      flags.set(BufferAllocationFlag::CpuPlaced);
#endif
    }
    auto allocation = buffer_->allocate(flags);
    allocated = allocation->buffer() != nullptr;
    if (!allocated)
      return;
    auto &initializer = device->GetDXMTDevice().queue().initializer;
    if (pInitialData) {
      allocation->updateContents(0, pInitialData->pSysMem, pDesc->ByteWidth);
    } else if (flags.test(BufferAllocationFlag::GpuPrivate)) {
      initializer.initWithZero(allocation.ptr(), 0, buffer_->length());
    }
    auto _ = buffer_->rename(std::move(allocation));
    D3D11_ASSERT(_.ptr() == nullptr);
    structured = pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
    allow_raw_view = pDesc->MiscFlags & D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
    if (!(desc.BindFlags & kD3D11OutputBindFlags)) {
      // UpdateSubresource renames DEFAULT buffers too, often once a draw, and Metal's cost grows with the distinct ones.
      flags.set(BufferAllocationFlag::SuballocateFromOnePage);
      dynamic_ = new DynamicBuffer(buffer_.ptr(), flags);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) override {
    if (ppvObject == nullptr)
      return E_POINTER;

    return TResourceBase<tag_buffer>::QueryInterface(riid, ppvObject);
  }

  Rc<StagingResource>
  staging(UINT Subresource) final {
    return nullptr;
  }
  Rc<DynamicBuffer>
  dynamicBuffer(UINT *pBufferLength, UINT *pBindFlags) override {
    *pBufferLength = desc.ByteWidth;
    *pBindFlags = desc.BindFlags;
    return dynamic_;
  }

  HRESULT
  bindDynamicBufferExternalFd(int fd, uint64_t backing_length, uint32_t cookie) override {
    if (!dynamic_.ptr())
      return E_NOTIMPL;
    if (fd < 0 || backing_length < desc.ByteWidth || cookie == BufferAllocation::kNoExternalCookie)
      return E_INVALIDARG;
    auto allocation = buffer_->allocateExternal(fd, backing_length, dynamic_->allocationFlags(), cookie);
    if (!allocation.ptr())
      return E_OUTOFMEMORY;
    void *mapped = allocation->mappedMemory(0);
    dynamic_->addExternal(std::move(allocation));
    std::lock_guard<std::mutex> lock(external_mutex_);
    external_cookies_[mapped] = cookie;
    return S_OK;
  }

  bool
  dynamicBufferExternalCookie(void *mapped_ptr, uint32_t *out_cookie) override {
    if (!mapped_ptr || !out_cookie)
      return false;
    std::lock_guard<std::mutex> lock(external_mutex_);
    auto it = external_cookies_.find(mapped_ptr);
    if (it == external_cookies_.end())
      return false;
    *out_cookie = it->second;
    return true;
  }
  Rc<DynamicLinearTexture>
  dynamicLinearTexture(UINT *, UINT *) final {
    return {};
  };
  Rc<DynamicBuffer>
  dynamicTexture(UINT , UINT *, UINT *) final {
    return {};
  };

  HRESULT
  SliceView(
      DXGI_FORMAT Format, bool IsRaw, UINT FirstElement, UINT NumElements, WMTPixelFormat &view_format,
      BufferSlice &slice
  ) {
    uint32_t stride;
    view_format = WMTPixelFormatR32Uint;
    if (structured) {
      if (Format != DXGI_FORMAT_UNKNOWN)
        return E_INVALIDARG;
      stride = desc.StructureByteStride;
    } else if (IsRaw) {
      if (!allow_raw_view || Format != DXGI_FORMAT_R32_TYPELESS)
        return E_INVALIDARG;
      stride = sizeof(uint32_t);
    } else {
      MTL_DXGI_FORMAT_DESC format;
      if (FAILED(MTLQueryDXGIFormat(m_parent->GetMTLDevice(), Format, format)))
        return E_FAIL;
      view_format = format.PixelFormat;
      stride = format.BytesPerTexel;
    }
    if (!SliceWithin(desc.ByteWidth, FirstElement, NumElements, stride, slice))
      return E_INVALIDARG;
    if (structured) {
      // for a shader that declares the buffer typed
      slice.firstElement = slice.byteOffset >> 2;
      slice.elementCount = slice.byteLength >> 2;
    } else if (!IsRaw && !Buffer::canView(view_format, slice)) {
      ERR("D3D11Buffer: no texel buffer view of format ", Format);
      return E_INVALIDARG;
    }
    return S_OK;
  }

  HRESULT
  STDMETHODCALLTYPE
  CreateShaderResourceView(const D3D11_SHADER_RESOURCE_VIEW_DESC1 *pDesc, ID3D11ShaderResourceView1 **ppView) override {
    D3D11_SHADER_RESOURCE_VIEW_DESC1 finalDesc;
    if (FAILED(ExtractEntireResourceViewDescription(&this->desc, pDesc, &finalDesc))) {
      return E_INVALIDARG;
    }
    if (finalDesc.ViewDimension != D3D11_SRV_DIMENSION_BUFFER &&
        finalDesc.ViewDimension != D3D11_SRV_DIMENSION_BUFFEREX) {
      return E_FAIL;
    }
    WMTPixelFormat view_format;
    BufferSlice slice;
    const bool is_raw =
        finalDesc.ViewDimension == D3D11_SRV_DIMENSION_BUFFEREX && finalDesc.BufferEx.Flags & D3D11_BUFFEREX_SRV_FLAG_RAW;
    if (HRESULT hr = SliceView(
            finalDesc.Format, is_raw, finalDesc.Buffer.FirstElement, finalDesc.Buffer.NumElements, view_format, slice
        );
        FAILED(hr))
      return hr;

    if (!ppView) {
      return S_FALSE;
    }

    *ppView = ref(new TBufferSRV(&finalDesc, this, m_parent, buffer_->createView({.format = view_format}), slice));
    return S_OK;
  };

  HRESULT
  STDMETHODCALLTYPE
  CreateUnorderedAccessView(const D3D11_UNORDERED_ACCESS_VIEW_DESC1 *pDesc, ID3D11UnorderedAccessView1 **ppView)
      override {
    D3D11_UNORDERED_ACCESS_VIEW_DESC1 finalDesc;
    if (FAILED(ExtractEntireResourceViewDescription(&this->desc, pDesc, &finalDesc))) {
      return E_INVALIDARG;
    }
    if (finalDesc.ViewDimension != D3D11_UAV_DIMENSION_BUFFER) {
      return E_FAIL;
    }
    WMTPixelFormat view_format;
    BufferSlice slice;
    if (HRESULT hr = SliceView(
            finalDesc.Format, finalDesc.Buffer.Flags & D3D11_BUFFER_UAV_FLAG_RAW, finalDesc.Buffer.FirstElement,
            finalDesc.Buffer.NumElements, view_format, slice
        );
        FAILED(hr))
      return hr;
    Rc<Counter> counter = {};
    if (structured && finalDesc.Buffer.Flags & (D3D11_BUFFER_UAV_FLAG_APPEND | D3D11_BUFFER_UAV_FLAG_COUNTER))
      counter = new Counter();

    if (!ppView) {
      return S_FALSE;
    }

    *ppView = ref(new UAVWithCounter(
        &finalDesc, this, m_parent, buffer_->createView({.format = view_format}), slice, std::move(counter)
    ));
    return S_OK;
  };

  void
  OnSetDebugObjectName(LPCSTR Name) override {
    if (!Name) {
      return;
    }
#ifdef DXMT_DEBUG
    debug_name = std::string(Name);
#endif
  }
};

HRESULT
CreateBuffer(
    MTLD3D11Device *pDevice, const D3D11_BUFFER_DESC *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Buffer **ppBuffer
) {
  Com<D3D11Buffer> buffer = new D3D11Buffer(pDesc, pInitialData, pDevice);
  if (!buffer->allocated)
    return E_OUTOFMEMORY;
  *ppBuffer = reinterpret_cast<ID3D11Buffer *>(buffer.takeOwnership());
  return S_OK;
}

} // namespace dxmt
