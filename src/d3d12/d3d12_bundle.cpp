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

#include <functional>
#include <memory>
#include <vector>

#include "com/com_pointer.hpp"
#include "d3d12_command_allocator.hpp"
#include "d3d12_device_child.hpp"
#include "thread.hpp"

namespace dxmt {

// Keeps the calls it is given, for ExecuteBundle to make on the calling list.
class MTLD3D12Bundle : public MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList> {
  using Call = std::function<void(ID3D12GraphicsCommandList2 &)>;
  using Calls = std::vector<Call>;

  bool recording_ = false;
  bool valid_ = true;
  Calls calls_;

  // Another thread may execute the bundle while this one records it again.
  dxmt::mutex mutex_;
  std::shared_ptr<const Calls> closed_;

  template <typename F>
  void
  Record(F &&call) {
    if (recording_)
      calls_.emplace_back(std::forward<F>(call));
  }

  void
  Refuse(const char *pCall) {
    RefuseUnsupported(UnsupportedCall::Bundle, pCall);
    valid_ = false;
  }

public:
  MTLD3D12Bundle(MTLD3D12Device *pDevice, ID3D12PipelineState *pInitialState) :
      MTLD3D12DeviceChild<MTLD3D12GraphicsCommandList>(pDevice) {
    Start(pInitialState);
  }

  void
  Start(ID3D12PipelineState *pInitialState) {
    recording_ = true;
    valid_ = true;
    calls_.clear();
    if (pInitialState)
      SetPipelineState(pInitialState);
  }

  bool
  IsExecutable() final {
    return false;
  }

  bool
  ExecuteOn(ID3D12GraphicsCommandList2 &List) final {
    std::shared_ptr<const Calls> calls;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);
      calls = closed_;
    }
    if (!calls)
      return false;
    for (auto &call : *calls)
      call(List);
    return true;
  }

  HRESULT STDMETHODCALLTYPE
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

    return E_NOINTERFACE;
  }

  D3D12_COMMAND_LIST_TYPE STDMETHODCALLTYPE
  GetType() {
    return D3D12_COMMAND_LIST_TYPE_BUNDLE;
  }

  HRESULT STDMETHODCALLTYPE
  Close() {
    if (!recording_)
      return E_FAIL;
    recording_ = false;
    auto calls = valid_ ? std::make_shared<const Calls>(std::move(calls_)) : nullptr;
    calls_ = {};
    std::lock_guard<dxmt::mutex> lock(mutex_);
    closed_ = std::move(calls);
    return valid_ ? S_OK : E_FAIL;
  }

  HRESULT STDMETHODCALLTYPE
  Reset(ID3D12CommandAllocator *pAllocator, ID3D12PipelineState *pInitialState) {
    if (!pAllocator ||
        static_cast<MTLD3D12CommandAllocatorImpl *>(pAllocator)->Type() != D3D12_COMMAND_LIST_TYPE_BUNDLE)
      return E_INVALIDARG;
    if (recording_)
      return E_FAIL;
    {
      std::lock_guard<dxmt::mutex> lock(mutex_);
      closed_ = nullptr;
    }
    Start(pInitialState);
    return S_OK;
  }

  void STDMETHODCALLTYPE
  DrawInstanced(UINT VertexCount, UINT InstanceCount, UINT StartVertex, UINT StartInstance) {
    Record([=](auto &List) { List.DrawInstanced(VertexCount, InstanceCount, StartVertex, StartInstance); });
  }

  void STDMETHODCALLTYPE
  DrawIndexedInstanced(UINT IndexCount, UINT InstanceCount, UINT StartIndex, INT BaseVertex, UINT StartInstance) {
    Record([=](auto &List) {
      List.DrawIndexedInstanced(IndexCount, InstanceCount, StartIndex, BaseVertex, StartInstance);
    });
  }

  void STDMETHODCALLTYPE
  Dispatch(UINT X, UINT Y, UINT Z) {
    Record([=](auto &List) { List.Dispatch(X, Y, Z); });
  }

  void STDMETHODCALLTYPE
  ExecuteIndirect(
      ID3D12CommandSignature *pSignature, UINT MaxCount, ID3D12Resource *pArgs, UINT64 ArgsOffset,
      ID3D12Resource *pCount, UINT64 CountOffset
  ) {
    Record([=, signature = Com(pSignature), args = Com(pArgs), count = Com(pCount)](auto &List) {
      List.ExecuteIndirect(signature.ptr(), MaxCount, args.ptr(), ArgsOffset, count.ptr(), CountOffset);
    });
  }

  void STDMETHODCALLTYPE
  IASetPrimitiveTopology(D3D12_PRIMITIVE_TOPOLOGY Topology) {
    Record([=](auto &List) { List.IASetPrimitiveTopology(Topology); });
  }

  void STDMETHODCALLTYPE
  IASetIndexBuffer(const D3D12_INDEX_BUFFER_VIEW *pView) {
    Record([has_view = !!pView, view = pView ? *pView : D3D12_INDEX_BUFFER_VIEW{}](auto &List) {
      List.IASetIndexBuffer(has_view ? &view : nullptr);
    });
  }

  void STDMETHODCALLTYPE
  IASetVertexBuffers(UINT StartSlot, UINT Count, const D3D12_VERTEX_BUFFER_VIEW *pViews) {
    if (!pViews || Count > D3D12_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT)
      return;
    Record([StartSlot, views = std::vector(pViews, pViews + Count)](auto &List) {
      List.IASetVertexBuffers(StartSlot, (UINT)views.size(), views.data());
    });
  }

  void STDMETHODCALLTYPE
  OMSetBlendFactor(const FLOAT BlendFactor[4]) {
    if (!BlendFactor)
      return Record([](auto &List) { List.OMSetBlendFactor(nullptr); });
    Record([factor = std::array{BlendFactor[0], BlendFactor[1], BlendFactor[2], BlendFactor[3]}](auto &List) {
      List.OMSetBlendFactor(factor.data());
    });
  }

  void STDMETHODCALLTYPE
  OMSetStencilRef(UINT StencilRef) {
    Record([=](auto &List) { List.OMSetStencilRef(StencilRef); });
  }

  void STDMETHODCALLTYPE
  OMSetDepthBounds(FLOAT Min, FLOAT Max) {
    Record([=](auto &List) { List.OMSetDepthBounds(Min, Max); });
  }

  void STDMETHODCALLTYPE
  SetPipelineState(ID3D12PipelineState *pState) {
    Record([state = Com(pState)](auto &List) { List.SetPipelineState(state.ptr()); });
  }

  void STDMETHODCALLTYPE
  SetDescriptorHeaps(UINT HeapCount, ID3D12DescriptorHeap *const *pHeaps) {
    if (!pHeaps || HeapCount > 2)
      return;
    std::array<Com<ID3D12DescriptorHeap>, 2> heaps;
    for (UINT i = 0; i < HeapCount; i++)
      heaps[i] = pHeaps[i];
    Record([HeapCount, heaps = std::move(heaps)](auto &List) {
      ID3D12DescriptorHeap *const list_heaps[] = {heaps[0].ptr(), heaps[1].ptr()};
      List.SetDescriptorHeaps(HeapCount, list_heaps);
    });
  }

  void STDMETHODCALLTYPE
  SetComputeRootSignature(ID3D12RootSignature *pSignature) {
    Record([signature = Com(pSignature)](auto &List) { List.SetComputeRootSignature(signature.ptr()); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRootSignature(ID3D12RootSignature *pSignature) {
    Record([signature = Com(pSignature)](auto &List) { List.SetGraphicsRootSignature(signature.ptr()); });
  }

  void STDMETHODCALLTYPE
  SetComputeRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE Base) {
    Record([=](auto &List) { List.SetComputeRootDescriptorTable(Index, Base); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRootDescriptorTable(UINT Index, D3D12_GPU_DESCRIPTOR_HANDLE Base) {
    Record([=](auto &List) { List.SetGraphicsRootDescriptorTable(Index, Base); });
  }

  void STDMETHODCALLTYPE
  SetComputeRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    Record([=](auto &List) { List.SetComputeRoot32BitConstant(Index, Data, DstOffset); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstant(UINT Index, UINT Data, UINT DstOffset) {
    Record([=](auto &List) { List.SetGraphicsRoot32BitConstant(Index, Data, DstOffset); });
  }

  void STDMETHODCALLTYPE
  SetComputeRoot32BitConstants(UINT Index, UINT Count, const void *pData, UINT DstOffset) {
    if (!pData || Count > D3D12_MAX_ROOT_COST)
      return;
    auto data = static_cast<const uint32_t *>(pData);
    Record([=, values = std::vector(data, data + Count)](auto &List) {
      List.SetComputeRoot32BitConstants(Index, Count, values.data(), DstOffset);
    });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRoot32BitConstants(UINT Index, UINT Count, const void *pData, UINT DstOffset) {
    if (!pData || Count > D3D12_MAX_ROOT_COST)
      return;
    auto data = static_cast<const uint32_t *>(pData);
    Record([=, values = std::vector(data, data + Count)](auto &List) {
      List.SetGraphicsRoot32BitConstants(Index, Count, values.data(), DstOffset);
    });
  }

  void STDMETHODCALLTYPE
  SetComputeRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetComputeRootConstantBufferView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRootConstantBufferView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetGraphicsRootConstantBufferView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetComputeRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetComputeRootShaderResourceView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRootShaderResourceView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetGraphicsRootShaderResourceView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetComputeRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetComputeRootUnorderedAccessView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetGraphicsRootUnorderedAccessView(UINT Index, D3D12_GPU_VIRTUAL_ADDRESS VA) {
    Record([=](auto &List) { List.SetGraphicsRootUnorderedAccessView(Index, VA); });
  }

  void STDMETHODCALLTYPE
  SetSamplePositions(UINT SamplesPerPixel, UINT PixelCount, D3D12_SAMPLE_POSITION *) {
    Record([=](auto &List) { List.SetSamplePositions(SamplesPerPixel, PixelCount, nullptr); });
  }

  void STDMETHODCALLTYPE
  SetViewInstanceMask(UINT Mask) {
    Record([=](auto &List) { List.SetViewInstanceMask(Mask); });
  }

  void STDMETHODCALLTYPE
  WriteBufferImmediate(
      UINT Count, const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER *pParams, const D3D12_WRITEBUFFERIMMEDIATE_MODE *
  ) {
    if (!pParams)
      return;
    Record([params = std::vector(pParams, pParams + Count)](auto &List) {
      List.WriteBufferImmediate((UINT)params.size(), params.data(), nullptr);
    });
  }

  void STDMETHODCALLTYPE SetMarker(UINT, const void *, UINT) {}
  void STDMETHODCALLTYPE BeginEvent(UINT, const void *, UINT) {}
  void STDMETHODCALLTYPE EndEvent() {}

  // D3D12 allows none of these in a bundle, and fails its Close().
#define REFUSE_IN_BUNDLE(Name, ...)                                                                                    \
  void STDMETHODCALLTYPE Name(__VA_ARGS__) {                                                                           \
    Refuse(#Name " in a bundle");                                                                                      \
  }
  REFUSE_IN_BUNDLE(ClearState, ID3D12PipelineState *)
  REFUSE_IN_BUNDLE(CopyBufferRegion, ID3D12Resource *, UINT64, ID3D12Resource *, UINT64, UINT64)
  REFUSE_IN_BUNDLE(
      CopyTextureRegion, const D3D12_TEXTURE_COPY_LOCATION *, UINT, UINT, UINT, const D3D12_TEXTURE_COPY_LOCATION *,
      const D3D12_BOX *
  )
  REFUSE_IN_BUNDLE(CopyResource, ID3D12Resource *, ID3D12Resource *)
  REFUSE_IN_BUNDLE(
      CopyTiles, ID3D12Resource *, const D3D12_TILED_RESOURCE_COORDINATE *, const D3D12_TILE_REGION_SIZE *,
      ID3D12Resource *, UINT64, D3D12_TILE_COPY_FLAGS
  )
  REFUSE_IN_BUNDLE(ResolveSubresource, ID3D12Resource *, UINT, ID3D12Resource *, UINT, DXGI_FORMAT)
  REFUSE_IN_BUNDLE(
      ResolveSubresourceRegion, ID3D12Resource *, UINT, UINT, UINT, ID3D12Resource *, UINT, D3D12_RECT *, DXGI_FORMAT,
      D3D12_RESOLVE_MODE
  )
  REFUSE_IN_BUNDLE(RSSetViewports, UINT, const D3D12_VIEWPORT *)
  REFUSE_IN_BUNDLE(RSSetScissorRects, UINT, const D3D12_RECT *)
  REFUSE_IN_BUNDLE(ResourceBarrier, UINT, const D3D12_RESOURCE_BARRIER *)
  REFUSE_IN_BUNDLE(ExecuteBundle, ID3D12GraphicsCommandList *)
  REFUSE_IN_BUNDLE(SOSetTargets, UINT, UINT, const D3D12_STREAM_OUTPUT_BUFFER_VIEW *)
  REFUSE_IN_BUNDLE(
      OMSetRenderTargets, UINT, const D3D12_CPU_DESCRIPTOR_HANDLE *, WINBOOL, const D3D12_CPU_DESCRIPTOR_HANDLE *
  )
  REFUSE_IN_BUNDLE(
      ClearDepthStencilView, D3D12_CPU_DESCRIPTOR_HANDLE, D3D12_CLEAR_FLAGS, FLOAT, UINT8, UINT, const D3D12_RECT *
  )
  REFUSE_IN_BUNDLE(ClearRenderTargetView, D3D12_CPU_DESCRIPTOR_HANDLE, const FLOAT[4], UINT, const D3D12_RECT *)
  REFUSE_IN_BUNDLE(
      ClearUnorderedAccessViewUint, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource *,
      const UINT[4], UINT, const D3D12_RECT *
  )
  REFUSE_IN_BUNDLE(
      ClearUnorderedAccessViewFloat, D3D12_GPU_DESCRIPTOR_HANDLE, D3D12_CPU_DESCRIPTOR_HANDLE, ID3D12Resource *,
      const FLOAT[4], UINT, const D3D12_RECT *
  )
  REFUSE_IN_BUNDLE(DiscardResource, ID3D12Resource *, const D3D12_DISCARD_REGION *)
  REFUSE_IN_BUNDLE(BeginQuery, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT)
  REFUSE_IN_BUNDLE(EndQuery, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT)
  REFUSE_IN_BUNDLE(ResolveQueryData, ID3D12QueryHeap *, D3D12_QUERY_TYPE, UINT, UINT, ID3D12Resource *, UINT64)
  REFUSE_IN_BUNDLE(SetPredication, ID3D12Resource *, UINT64, D3D12_PREDICATION_OP)
  REFUSE_IN_BUNDLE(
      AtomicCopyBufferUINT, ID3D12Resource *, UINT64, ID3D12Resource *, UINT64, UINT, ID3D12Resource *const *,
      const D3D12_SUBRESOURCE_RANGE_UINT64 *
  )
  REFUSE_IN_BUNDLE(
      AtomicCopyBufferUINT64, ID3D12Resource *, UINT64, ID3D12Resource *, UINT64, UINT, ID3D12Resource *const *,
      const D3D12_SUBRESOURCE_RANGE_UINT64 *
  )
#undef REFUSE_IN_BUNDLE
};

HRESULT
CreateBundle(MTLD3D12Device *pDevice, ID3D12PipelineState *pInitialState, REFIID riid, void **ppCommandList) {
  return Com(new MTLD3D12Bundle(pDevice, pInitialState))->QueryInterface(riid, ppCommandList);
}

} // namespace dxmt
