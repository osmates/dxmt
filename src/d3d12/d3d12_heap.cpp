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
#include "com/com_pointer.hpp"
#ifdef DXMT_NATIVE
#include <directx-native/dxn_embedder.h>
#include <sys/mman.h>
#include <type_traits>
#include <unistd.h>
#endif

namespace dxmt {

class MTLD3D12HeapImpl : public MTLD3D12Pageable<MTLD3D12Heap> {

  D3D12_HEAP_DESC desc_;

public:
  MTLD3D12HeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12Heap>(pDevice) {}

  ~MTLD3D12HeapImpl() {
    if (heap)
      device_->UnregisterResidency(heap);
    heap = {};
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12Heap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12Resource), riid)) {
      WARN("D3D12Heap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  HRESULT
  Initialize(const D3D12_HEAP_DESC *pDesc) {
    if (pDesc->Flags & D3D12_HEAP_FLAG_ALLOW_DISPLAY)
      return E_INVALIDARG; // must be committed resource

    desc_ = *pDesc;
    desc_.Properties.CreationNodeMask = 1;
    desc_.Properties.VisibleNodeMask = 1;


    switch (pDesc->Alignment) {
    case 0:
      desc_.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
      [[fallthrough]];
    case D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT:
    case D3D12_DEFAULT_MSAA_RESOURCE_PLACEMENT_ALIGNMENT:
      break;
    default:
      return E_INVALIDARG;
    }

    auto size_aligned = align(pDesc->SizeInBytes, desc_.Alignment);
    if (!size_aligned)
      return E_INVALIDARG;

    WMTHeapInfo info;
    info.options = {}; // FIXME: ensure this agrees with {Buffer|Texture}AllocationFlag?
    info.size = size_aligned;
    info.sparse_page_size = WMTSparsePageSize16;
    info.type = WMTHeapTypePlacement;

    heap = device_->GetMTLDevice().newHeap(info);
    if (!heap)
      return E_OUTOFMEMORY;

    device_->RegisterResidency(heap);

    return S_OK;
  }

  HRESULT
  InitializeExternal(const D3D12_HEAP_DESC *pDesc, std::shared_ptr<ExternalBufferBacking> backing) {
    desc_ = *pDesc;
    external = std::move(backing);
    return S_OK;
  }

  virtual D3D12_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  };
};

HRESULT
CreateHeap(MTLD3D12Device *pDevice, const D3D12_HEAP_DESC *pDesc, REFIID riid, void **ppHeap) {
  InitReturnPtr(ppHeap);
  auto heap = Com(new MTLD3D12HeapImpl(pDevice));
  HRESULT hr = heap->Initialize(pDesc);
  if (FAILED(hr))
    return hr;
  if (!ppHeap)
    return S_FALSE;
  return heap->QueryInterface(riid, ppHeap);
}

#ifdef DXMT_NATIVE

// directx-native's heap import: [offset, offset + size) of the embedder's
// shared memory fd as an ID3D12Heap whose placed buffers alias those pages.
extern "C" __attribute__((visibility("default"))) int32_t
dxmt_open_existing_heap_from_fd(
    void *device, int fd, uint64_t offset, uint64_t size, uint32_t heap_type, uint32_t heap_flags, const void *iid,
    void **heap
) {
  static_assert(std::is_same_v<decltype(&dxmt_open_existing_heap_from_fd), PFN_dxn_open_existing_heap_from_fd>);

  if (!heap || !iid)
    return E_POINTER;
  *heap = nullptr;

  const uint64_t page = (uint64_t)getpagesize();
  if (!device || fd < 0 || !size || size > (1ull << 32) || (offset & (page - 1)))
    return E_INVALIDARG;

  Com<ID3D12Device> d3d12_device;
  if (FAILED(static_cast<IUnknown *>(device)->QueryInterface(IID_PPV_ARGS(&d3d12_device))))
    return E_INVALIDARG;
  auto mtl_device = static_cast<MTLD3D12Device *>(static_cast<ID3D12Device5 *>(d3d12_device.ptr()));

  D3D12_HEAP_DESC desc = {};
  desc.SizeInBytes = size;
  desc.Alignment = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT;
  desc.Flags = (D3D12_HEAP_FLAGS)heap_flags;
  desc.Properties.Type = (D3D12_HEAP_TYPE)heap_type;
  desc.Properties.CreationNodeMask = 1;
  desc.Properties.VisibleNodeMask = 1;
  switch (desc.Properties.Type) {
  case D3D12_HEAP_TYPE_UPLOAD:
  case D3D12_HEAP_TYPE_READBACK:
    break;
  case D3D12_HEAP_TYPE_CUSTOM:
    // The app's page properties don't travel; the pages are the guest's, cached and in system memory.
    desc.Properties.CPUPageProperty = D3D12_CPU_PAGE_PROPERTY_WRITE_BACK;
    desc.Properties.MemoryPoolPreference = D3D12_MEMORY_POOL_L0;
    break;
  default:
    return E_INVALIDARG;
  }
  if (desc.Flags & (D3D12_HEAP_FLAG_SHARED | D3D12_HEAP_FLAG_SHARED_CROSS_ADAPTER | D3D12_HEAP_FLAG_ALLOW_DISPLAY))
    return E_INVALIDARG;
  if (FAILED(ValidateHeapProperties(&desc.Properties, desc.Flags, false)))
    return E_INVALIDARG;

  const uint64_t length = align(size, page);
  int owned_fd = dup(fd);
  if (owned_fd < 0)
    return E_FAIL;
  void *mapping = mmap(nullptr, length, PROT_READ | PROT_WRITE, MAP_SHARED, owned_fd, (off_t)offset);
  if (mapping == MAP_FAILED) {
    close(owned_fd);
    return E_FAIL;
  }
  auto backing = std::make_shared<ExternalBufferBacking>(owned_fd, mapping, length);

  auto imported = Com(new MTLD3D12HeapImpl(mtl_device));
  HRESULT hr = imported->InitializeExternal(&desc, std::move(backing));
  if (FAILED(hr))
    return hr;
  return imported->QueryInterface(*static_cast<const IID *>(iid), heap);
}

#endif

}; // namespace dxmt