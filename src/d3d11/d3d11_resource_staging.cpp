#include "d3d11_private.h"
#include "d3d11_enumerable.hpp"
#include "dxmt_dynamic.hpp"
#include "dxmt_staging.hpp"
#include "d3d11_resource.hpp"
namespace dxmt {

#pragma region StagingBuffer

class StagingBuffer : public TResourceBase<tag_buffer> {
private:
  Rc<StagingResource> internal;

public:
  StagingBuffer(const tag_buffer::DESC1 *pDesc, MTLD3D11Device *device,
                Rc<StagingResource> &&internal)
      : TResourceBase<tag_buffer>(*pDesc, device),
        internal(std::move(internal)) {}

  void OnSetDebugObjectName(LPCSTR Name) override {
  }

  Rc<StagingResource>
  staging(UINT Subresource) final {
    assert(Subresource == 0);
    return internal;
  }
  Rc<DynamicBuffer>
  dynamicBuffer(UINT*, UINT*) final {
    return {};
  };
  Rc<DynamicLinearTexture>
  dynamicLinearTexture(UINT *, UINT *) final {
    return {};
  };
  Rc<DynamicBuffer>
  dynamicTexture(UINT , UINT *, UINT *) final {
    return {};
  };

  HRESULT CreateSubresourceSurface(UINT Index, IDXGISurface2 **ppSurface) override {
    if (Index != 0)
      return E_INVALIDARG;
    auto surface = Com(new D3D11DXGISurface(this, Index));
    *ppSurface = surface.ref();
    return S_OK;
  }
};

HRESULT
CreateStagingBuffer(MTLD3D11Device *pDevice, const D3D11_BUFFER_DESC *pDesc,
                    const D3D11_SUBRESOURCE_DATA *pInitialData,
                    ID3D11Buffer **ppBuffer) {
  auto metal = pDevice->GetMTLDevice();
  auto byte_width = pDesc->ByteWidth;
  Rc<StagingResource> buffer = new StagingResource(metal, byte_width, byte_width, byte_width);
  if (!buffer->mappedImmediateMemory())
    return E_OUTOFMEMORY;
  if (pInitialData) {
    memcpy(buffer->mappedImmediateMemory(), pInitialData->pSysMem, byte_width);
  }
  *ppBuffer = reinterpret_cast<ID3D11Buffer *>(ref(new StagingBuffer(pDesc, pDevice, std::move(buffer))));
  return S_OK;
}

#pragma endregion

#pragma region StagingTexture

template <typename tag_texture>
class StagingTexture : public TResourceBase<tag_texture> {
  std::vector<Rc<StagingResource>> subresources;
  uint32_t subresource_count;

public:
  StagingTexture(const tag_texture::DESC1 *pDesc, MTLD3D11Device *pDevice,
                 std::vector<Rc<StagingResource>> &&subresources)
      : TResourceBase<tag_texture>(*pDesc, pDevice),
        subresources(std::move(subresources)),
        subresource_count(this->subresources.size()) {}

  void OnSetDebugObjectName(LPCSTR Name) override {
    if (!Name) {
      return;
    }
  }

  Rc<StagingResource>
  staging(UINT Subresource) final {
    if (Subresource >= subresources.size())
      return {};
    return subresources[Subresource];
  }
  Rc<DynamicBuffer>
  dynamicBuffer(UINT *, UINT *) final {
    return {};
  };
  Rc<DynamicLinearTexture>
  dynamicLinearTexture(UINT *, UINT *) final {
    return {};
  };
  Rc<DynamicBuffer>
  dynamicTexture(UINT , UINT *, UINT *) final {
    return {};
  };

  HRESULT CreateSubresourceSurface(UINT Index, IDXGISurface2 **ppSurface) override {
    if constexpr (std::is_same_v<typename tag_texture::DESC1, D3D11_TEXTURE3D_DESC1>) {
      if (this->desc.Depth > 1)
        return E_INVALIDARG;
    }
    if (Index >= subresources.size())
      return E_INVALIDARG;
    auto surface = Com(new D3D11DXGISurface(this, Index));
    *ppSurface = surface.ref();
    return S_OK;
  }
};

#pragma endregion

template <typename tag>
HRESULT CreateStagingTextureInternal(MTLD3D11Device *pDevice,
                                     const typename tag::DESC1 *pDesc,
                                     const D3D11_SUBRESOURCE_DATA *pInitialData,
                                     typename tag::COM_IMPL **ppTexture) {
  auto metal = pDevice->GetMTLDevice();
  typename tag::DESC1 finalDesc;
  WMTTextureInfo texDesc; // unused
  if (FAILED(CreateMTLTextureDescriptor(pDevice, pDesc, &finalDesc, &texDesc))) {
    return E_INVALIDARG;
  }
  if (HRESULT hr = CheckLinearTextureSize(pDevice, finalDesc); FAILED(hr))
    return hr;
  std::vector<Rc<StagingResource>> subresources;
  bool is_1d_tex = tag::dimension == D3D11_RESOURCE_DIMENSION_TEXTURE1D;
  bool is_3d_tex = tag::dimension == D3D11_RESOURCE_DIMENSION_TEXTURE3D;
  for (auto &sub : EnumerateSubresources(finalDesc)) {
    uint32_t w, h, d;
    GetMipmapSize(&finalDesc, sub.MipLevel, &w, &h, &d);
    uint32_t bpr, bpi, buf_len;
    if (HRESULT hr = GetLinearTextureLayout(pDevice, finalDesc, sub.MipLevel, bpr, bpi, buf_len); FAILED(hr))
      return hr;
    D3D11_ASSERT(subresources.size() == sub.SubresourceId);
    Rc<StagingResource> buffer = new StagingResource(metal, buf_len, bpr, bpi);
    auto mapped = buffer->mappedImmediateMemory();
    if (!mapped)
      return E_OUTOFMEMORY;
    if (pInitialData) {
      uint32_t row_bytes, _, __;
      if (HRESULT hr = GetLinearTextureLayout(pDevice, finalDesc, sub.MipLevel, row_bytes, _, __, false); FAILED(hr))
        return hr;
      size_t bpi_read = is_3d_tex ? pInitialData[sub.SubresourceId].SysMemSlicePitch : 0;
      size_t bpr_read = is_1d_tex ? row_bytes : pInitialData[sub.SubresourceId].SysMemPitch;
      for (size_t image = 0; image < d; image++) {
        for (size_t row = 0; row < (bpi / bpr); row++) {
          auto dst_data = ptr_add(mapped, image * bpi + row * bpr);
          auto src_data = ptr_add(pInitialData[sub.SubresourceId].pSysMem, image * bpi_read + row * bpr_read);
          memcpy(dst_data, src_data, std::min<size_t>(row_bytes, bpr_read));
        }
      }
    }
    subresources.push_back(std::move(buffer));
  }

  *ppTexture = reinterpret_cast<typename tag::COM_IMPL *>(ref(
      new StagingTexture<tag>(&finalDesc, pDevice, std::move(subresources))));
  return S_OK;
}

HRESULT
CreateStagingTexture1D(MTLD3D11Device *pDevice,
                       const D3D11_TEXTURE1D_DESC *pDesc,
                       const D3D11_SUBRESOURCE_DATA *pInitialData,
                       ID3D11Texture1D **ppTexture) {
  return CreateStagingTextureInternal<tag_texture_1d>(pDevice, pDesc,
                                                      pInitialData, ppTexture);
}

static HRESULT
CreatePlanarStagingTexture2D(
    MTLD3D11Device *pDevice, const D3D11_TEXTURE2D_DESC1 *pDesc, const D3D11_SUBRESOURCE_DATA *pInitialData,
    ID3D11Texture2D1 **ppTexture
) {
  if (FAILED(CheckPlanarYUVDescription(pDesc)))
    return E_INVALIDARG;
  D3D11_TEXTURE2D_DESC1 luma = *pDesc;
  luma.Format = DXGI_FORMAT_R8_UNORM;
  uint32_t bpr, _, __;
  if (HRESULT hr = GetLinearTextureLayout(pDevice, luma, 0, bpr, _, __); FAILED(hr))
    return hr;
  // A chroma row has as many bytes as a luma row, and there are half as many.
  const uint32_t rows = pDesc->Height + pDesc->Height / 2;
  if ((uint64_t)bpr * rows * pDesc->ArraySize > UINT32_MAX)
    return E_OUTOFMEMORY;
  std::vector<Rc<StagingResource>> subresources;
  for (UINT slice = 0; slice < pDesc->ArraySize; slice++) {
    Rc<StagingResource> buffer = new StagingResource(pDevice->GetMTLDevice(), bpr * rows, bpr, bpr * rows);
    auto mapped = buffer->mappedImmediateMemory();
    if (!mapped)
      return E_OUTOFMEMORY;
    if (pInitialData) {
      auto &data = pInitialData[slice];
      for (uint32_t row = 0; row < rows; row++)
        memcpy(ptr_add(mapped, row * bpr), ptr_add(data.pSysMem, (size_t)row * data.SysMemPitch),
               std::min(pDesc->Width, data.SysMemPitch));
    }
    subresources.push_back(std::move(buffer));
  }
  *ppTexture = reinterpret_cast<ID3D11Texture2D1 *>(
      ref(new StagingTexture<tag_texture_2d>(pDesc, pDevice, std::move(subresources)))
  );
  return S_OK;
}

HRESULT
CreateStagingTexture2D(MTLD3D11Device *pDevice,
                       const D3D11_TEXTURE2D_DESC1 *pDesc,
                       const D3D11_SUBRESOURCE_DATA *pInitialData,
                       ID3D11Texture2D1 **ppTexture) {
  if (IsPlanarYUV(pDesc->Format))
    return CreatePlanarStagingTexture2D(pDevice, pDesc, pInitialData, ppTexture);
  return CreateStagingTextureInternal<tag_texture_2d>(pDevice, pDesc,
                                                      pInitialData, ppTexture);
}

HRESULT
CreateStagingTexture3D(MTLD3D11Device *pDevice,
                       const D3D11_TEXTURE3D_DESC1 *pDesc,
                       const D3D11_SUBRESOURCE_DATA *pInitialData,
                       ID3D11Texture3D1 **ppTexture) {
  return CreateStagingTextureInternal<tag_texture_3d>(pDevice, pDesc,
                                                      pInitialData, ppTexture);
}

} // namespace dxmt