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
#include "d3d12_descriptor_heap.hpp"
#include "d3d12_pageable.hpp"
#include "com/com_pointer.hpp"
#include "dxmt_sampler.hpp"
#include "log/log.hpp"

namespace dxmt {

namespace {

constexpr uint64_t kTagMask = (1ull << DescriptorHeapTable::kTagBits) - 1;
constexpr uint64_t kIndexMask = (1ull << DescriptorHeapTable::kIndexBits) - 1;
constexpr uint64_t kGenerationMask = (1ull << DescriptorHeapTable::kGenerationBits) - 1;
constexpr unsigned kIndexShift = DescriptorHeapTable::kTagBits;
constexpr unsigned kGenerationShift = kIndexShift + DescriptorHeapTable::kIndexBits;
constexpr unsigned kSlotShift = kGenerationShift + DescriptorHeapTable::kGenerationBits;
constexpr uint64_t kMaxSlots = 1ull << DescriptorHeapTable::kSlotBits;

// Never zero, so no live handle reads as a null one.
constexpr uint64_t
HandleTag(D3D12_DESCRIPTOR_HEAP_TYPE Type) {
  return 0x10 | ((uint64_t)Type & 0xF);
}

bool
TypeInClass(D3D12_DESCRIPTOR_HEAP_TYPE Type, DescriptorHeapClass Class) {
  switch (Class) {
  case DescriptorHeapClass::ShaderVisible:
    return Type == D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  case DescriptorHeapClass::Sampler:
    return Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER;
  case DescriptorHeapClass::RenderTarget:
    return Type == D3D12_DESCRIPTOR_HEAP_TYPE_RTV || Type == D3D12_DESCRIPTOR_HEAP_TYPE_DSV;
  }
  return false;
}

} // namespace

D3D12_CPU_DESCRIPTOR_HANDLE
DescriptorHeapTable::Register(ID3D12DescriptorHeap *pHeap, D3D12_DESCRIPTOR_HEAP_TYPE Type, UINT NumDescriptors) {
  std::unique_lock<shared_mutex> lock(mutex_);
  uint32_t slot;
  if (!free_slots_.empty()) {
    slot = free_slots_.front();
    free_slots_.pop_front();
  } else if (entries_.size() < kMaxSlots) {
    slot = entries_.size();
    entries_.emplace_back();
  } else {
    return {};
  }
  auto &entry = entries_[slot];
  entry.heap = pHeap;
  entry.size = NumDescriptors;
  entry.type = Type;
  return {(SIZE_T)(HandleTag(Type) | ((uint64_t)entry.generation << kGenerationShift) | ((uint64_t)slot << kSlotShift))};
}

void
DescriptorHeapTable::Unregister(D3D12_CPU_DESCRIPTOR_HANDLE Start) {
  if (!Start.ptr)
    return;
  std::unique_lock<shared_mutex> lock(mutex_);
  uint32_t slot = Start.ptr >> kSlotShift;
  auto &entry = entries_[slot];
  entry.heap = nullptr;
  entry.size = 0;
  entry.generation = (entry.generation + 1) & kGenerationMask;
  if (!entry.generation)
    entry.generation = 1;
  // FIFO reuse keeps a freed slot's next generation as far away as possible.
  free_slots_.push_back(slot);
}

ID3D12DescriptorHeap *
DescriptorHeapTable::Resolve(
    D3D12_CPU_DESCRIPTOR_HANDLE Handle, DescriptorHeapClass Class, UINT Count, UINT *pIndex, const char *pCaller
) const {
  uint64_t value = Handle.ptr;
  uint64_t slot = value >> kSlotShift;
  uint32_t generation = (value >> kGenerationShift) & kGenerationMask;
  uint32_t index = (value >> kIndexShift) & kIndexMask;
  if (slot >= entries_.size() || !entries_[slot].heap || entries_[slot].generation != generation) {
    Refuse(pCaller, Refusal::NoHeap, Handle.ptr);
    return nullptr;
  }
  auto &entry = entries_[slot];
  if ((value & kTagMask) != HandleTag(entry.type) || !TypeInClass(entry.type, Class)) {
    Refuse(pCaller, Refusal::OtherType, Handle.ptr);
    return nullptr;
  }
  if (index >= entry.size || Count > entry.size - index) {
    Refuse(pCaller, Refusal::PastEnd, Handle.ptr);
    return nullptr;
  }
  *pIndex = index;
  return entry.heap;
}

void
DescriptorHeapTable::Refuse(const char *pCaller, Refusal Reason, SIZE_T Handle) const {
  static const char *const kReasons[] = {
      nullptr,
      "names no live descriptor heap",
      "names a descriptor heap of another type",
      "runs past the end of its descriptor heap",
  };
  refusals_by_reason_[(uint32_t)Reason].fetch_add(1, std::memory_order_relaxed);
  uint64_t n = refusals_.fetch_add(1, std::memory_order_relaxed);
  if (n < 32 || (n & 0xFFF) == 0)
    WARN("D3D12: ", pCaller, ": descriptor handle 0x", std::hex, Handle, std::dec, " ", kReasons[(uint32_t)Reason],
         ", ignored (", n + 1, " so far)");
}

uint64_t
DescriptorHeapTable::Refusals(Refusal Reason) const {
  if (Reason == Refusal::Any)
    return refusals_.load(std::memory_order_relaxed);
  if (!(uint32_t)Reason || (uint32_t)Reason > (uint32_t)Refusal::Any)
    return 0;
  return refusals_by_reason_[(uint32_t)Reason].load(std::memory_order_relaxed);
}

struct SRVTextureGPUStorage {
  uint64_t resource_id;
  uint64_t metadata;
  uint64_t padding[2];
};

using UAVTextureGPUStorage = SRVTextureGPUStorage;

struct UAVTexelBufferGPUStorage {
  uint64_t resource_id;
  uint64_t metadata;
  uint64_t padding[2];
};

using SRVTexelBufferGPUStorage = UAVTexelBufferGPUStorage;

struct UAVBufferGPUStorage {
  uint64_t pointer;
  uint64_t metadata;
  uint64_t counter_pointer;
  uint64_t padding;
};

using SRVBufferGPUStorage = UAVBufferGPUStorage;

struct ShaderVisibleDescriptorGPUStorage {
  union {
    SRVTextureGPUStorage SRVTexture;
    CBVCommonStorage ConstantBuffer;
    UAVTextureGPUStorage UAVTexture;
    UAVTexelBufferGPUStorage UAVTexelBuffer;
    UAVBufferGPUStorage UAVBuffer;
    SRVTexelBufferGPUStorage SRVTexelBuffer;
    SRVBufferGPUStorage SRVBuffer;
    std::array<uint64_t, 4> ZeroFilled;
  };

  ShaderVisibleDescriptorGPUStorage();
};

static_assert(sizeof(ShaderVisibleDescriptorGPUStorage) == DescriptorHeapTable::kIncrement);

inline uint64_t
TextureMetadata(uint32_t array_length, float min_lod) {
  return ((uint64_t)array_length << 32) | (uint64_t)std::bit_cast<uint32_t>(min_lod);
}

inline uint64_t
PlanesMetadata(TexturePlanes planes) {
  return ((uint64_t)planes.count << 32) | (uint64_t)planes.first;
}

class MTLD3D12DescriptorHeapImpl : public MTLD3D12Pageable<MTLD3D12DescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  std::vector<ShaderVisibleDescriptorCPUStorage> descriptors_;
  // Guards the references in descriptors_: two rings may write or copy the same descriptor at once.
  dxmt::mutex descriptors_mutex_;
  Rc<Buffer> buffer_;
  ShaderVisibleDescriptorGPUStorage *mapped_argument_buffer_ = nullptr;
  uint64_t argument_buffer_gpu_address_ = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE start_{};

  bool
  InRange(UINT Index, UINT Count) const {
    return Index <= descriptors_.size() && Count <= descriptors_.size() - Index;
  }

public:
  MTLD3D12DescriptorHeapImpl(MTLD3D12Device *pDevice) : MTLD3D12Pageable<MTLD3D12DescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return E_INVALIDARG;
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
      break;
    }
    default:
      return E_INVALIDARG;
    }
    descriptors_.resize(pDesc->NumDescriptors);

    if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
      const size_t length = descriptors_.size() * sizeof(ShaderVisibleDescriptorGPUStorage);
      Rc<Buffer> buffer = new Buffer(length, device_->GetMTLDevice());

      Flags<BufferAllocationFlag> flags;
#ifdef __i386__
      IMPLEMENT_ME
#endif
      buffer->rename(buffer->allocate(flags));
      auto mapped = reinterpret_cast<ShaderVisibleDescriptorGPUStorage *>(buffer->current()->mappedMemory(0));
      if (!mapped)
        return E_OUTOFMEMORY;
      argument_buffer_gpu_address_ = buffer->current()->gpuAddress();
      device_->RegisterResidencyAndVA(buffer->current());
      mapped_argument_buffer_ = mapped;
      buffer_ = std::move(buffer);
    } else {
      mapped_argument_buffer_ = reinterpret_cast<ShaderVisibleDescriptorGPUStorage *>(
          calloc(std::max<size_t>(descriptors_.size(), 1), sizeof(ShaderVisibleDescriptorGPUStorage))
      );
      if (!mapped_argument_buffer_)
        return E_OUTOFMEMORY;
    }

    start_ = device_->GetDescriptorHeapTable().Register(this, desc_.Type, desc_.NumDescriptors);
    if (!start_.ptr)
      return E_OUTOFMEMORY;
    return S_OK;
  };

  ~MTLD3D12DescriptorHeapImpl() {
    device_->GetDescriptorHeapTable().Unregister(start_);
    if (buffer_) {
      device_->UnregisterResidencyAndVA(buffer_->current());
    } else {
      free(mapped_argument_buffer_);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = start_;
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = argument_buffer_gpu_address_;
    return __ret;
  }

  virtual HRESULT
  AddShaderResourceView(UINT Index, Texture *Texture, TextureViewKey View, FLOAT ResourceMinLODClamp) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    Store(Index, {ShaderVisibleDescriptorType::SRVTexture});
    if (mapped_argument_buffer_) {
      auto &texture_view = Texture->view(View);
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.SRVTexture.resource_id = texture_view.gpuResourceID;
      gpu_storage.SRVTexture.metadata = TextureMetadata(Texture->arrayLength(View), ResourceMinLODClamp);
    }
    return S_OK;
  }
    virtual HRESULT
  AddConstantBufferView(UINT Index, UINT64 VA, UINT32 SizeInBytes) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    Store(Index, {ShaderVisibleDescriptorType::ConstantBuffer});
    if (mapped_argument_buffer_)
      mapped_argument_buffer_[Index].ConstantBuffer = {VA, SizeInBytes, SizeInBytes / 16};
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, Texture *Texture, TextureViewKey View, TexturePlanes Planes) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    ShaderVisibleDescriptorCPUStorage cpu_storage{ShaderVisibleDescriptorType::UAVTexture};
    cpu_storage.texture = Texture;
    cpu_storage.texture_view = View;
    cpu_storage.planes = Planes;
    Store(Index, std::move(cpu_storage));
    if (mapped_argument_buffer_) {
      auto &texture_view = Texture->view(View);
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.UAVTexture.resource_id = texture_view.gpuResourceID;
      gpu_storage.UAVTexture.metadata =
          Planes.count ? PlanesMetadata(Planes) : TextureMetadata(Texture->arrayLength(View), 0);
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, Buffer *UAVBuffer, BufferViewKey View, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    ShaderVisibleDescriptorCPUStorage cpu_storage{ShaderVisibleDescriptorType::UAVTexelBuffer};
    cpu_storage.buffer = UAVBuffer;
    cpu_storage.buffer_view = View;
    cpu_storage.slice = Slice;
    Store(Index, std::move(cpu_storage));
    if (mapped_argument_buffer_) { 
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (UAVBuffer) {
        auto &buffer_view = UAVBuffer->view_(View);
        gpu_storage.UAVTexelBuffer.resource_id = buffer_view.gpu_resource_id;
        gpu_storage.UAVTexelBuffer.metadata = ((uint64_t)Slice.elementCount << 32) | (uint64_t)(Slice.firstElement);
      } else {
        gpu_storage.UAVTexelBuffer.resource_id = 0;
        gpu_storage.UAVTexelBuffer.metadata = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(
      UINT Index, Buffer *UAVBuffer, BufferSlice Slice, Buffer *Counter, uint64_t CounterOffsetInBytes
  ) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    ShaderVisibleDescriptorCPUStorage cpu_storage{ShaderVisibleDescriptorType::UAVBuffer};
    cpu_storage.buffer = UAVBuffer;
    cpu_storage.slice = Slice;
    Store(Index, std::move(cpu_storage));
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (UAVBuffer) {
        gpu_storage.UAVBuffer.pointer = UAVBuffer->current()->gpuAddress() + Slice.byteOffset;
        gpu_storage.UAVBuffer.metadata = Slice.byteLength;
        gpu_storage.UAVBuffer.counter_pointer = Counter ? Counter->current()->gpuAddress() + CounterOffsetInBytes : 0;
      } else {
        gpu_storage.UAVBuffer.pointer = 0;
        gpu_storage.UAVBuffer.metadata = 0;
        gpu_storage.UAVBuffer.counter_pointer = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    Store(Index, {ShaderVisibleDescriptorType::SRVTexelBuffer});
    if (mapped_argument_buffer_) { 
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (Buffer) {
        auto &buffer_view = Buffer->view_(View);
        gpu_storage.UAVTexelBuffer.resource_id = buffer_view.gpu_resource_id;
        gpu_storage.UAVTexelBuffer.metadata = ((uint64_t)Slice.elementCount << 32) | (uint64_t)(Slice.firstElement);
      } else {
        gpu_storage.UAVTexelBuffer.resource_id = 0;
        gpu_storage.UAVTexelBuffer.metadata = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferSlice Slice) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    Store(Index, {ShaderVisibleDescriptorType::SRVBuffer});
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      if (Buffer) {
        gpu_storage.SRVBuffer.pointer = Buffer->current()->gpuAddress() + Slice.byteOffset;
        gpu_storage.SRVBuffer.metadata = Slice.byteLength;
      } else {
        gpu_storage.SRVBuffer.pointer = 0;
        gpu_storage.SRVBuffer.metadata = 0;
      }
    }
    return S_OK;
  }

  virtual HRESULT
  AddShaderResourceView(UINT Index, D3D12_SHADER_RESOURCE_VIEW_DESC const *pDesc) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    if (!pDesc)
      return E_INVALIDARG;
    /**
     * TODO: support null descriptor properly (respect different view dimensions)
     */
    Store(Index, {});
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.ZeroFilled = {{}};
    }
    return S_OK;
  }

  virtual HRESULT
  AddUnorderedAccessView(UINT Index, D3D12_UNORDERED_ACCESS_VIEW_DESC const *pDesc) {
    if (Index >= descriptors_.size())
      return E_INVALIDARG;
    if (!pDesc)
      return E_INVALIDARG;
    /**
     * TODO: support null descriptor properly (respect different view dimensions)
     */
    Store(Index, {});
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.ZeroFilled = {{}};
    }
    return S_OK;
  }

  void
  Store(UINT Index, ShaderVisibleDescriptorCPUStorage &&Storage) {
    std::lock_guard<dxmt::mutex> lock(descriptors_mutex_);
    descriptors_[Index] = std::move(Storage);
  }

  virtual ShaderVisibleDescriptorCPUStorage
  GetDescriptor(UINT Index) {
    if (Index >= descriptors_.size())
      return {};
    std::lock_guard<dxmt::mutex> lock(descriptors_mutex_);
    return descriptors_[Index];
  }

  virtual void
  CopyDescriptors(UINT From, MTLD3D12DescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    auto to = static_cast<MTLD3D12DescriptorHeapImpl *>(pHeapTo);
    if (!InRange(From, CopyCount) || !to->InRange(DescriptorTo, CopyCount))
      return;
    auto copy = [&] {
      for (unsigned i = 0; i < CopyCount; i++) {
        to->descriptors_[DescriptorTo + i] = descriptors_[From + i];
        to->mapped_argument_buffer_[DescriptorTo + i] = mapped_argument_buffer_[From + i];
      }
    };
    if (to == this) {
      std::lock_guard<dxmt::mutex> lock(descriptors_mutex_);
      copy();
    } else {
      std::scoped_lock lock(descriptors_mutex_, to->descriptors_mutex_);
      copy();
    }
  }
};

class MTLD3D12RenderTargetDescriptorHeapImpl : public MTLD3D12Pageable<MTLD3D12RenderTargetDescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  std::vector<MTL_RENDER_TARGET_DESC> render_targets_;
  // Guards the references in render_targets_: two rings may write or copy the same descriptor at once.
  dxmt::mutex render_targets_mutex_;
  D3D12_CPU_DESCRIPTOR_HANDLE start_{};

  bool
  InRange(UINT Index, UINT Count) const {
    return Index <= render_targets_.size() && Count <= render_targets_.size() - Index;
  }

public:
  MTLD3D12RenderTargetDescriptorHeapImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12RenderTargetDescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return E_INVALIDARG;
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_DSV:
    case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: {
      if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
        return E_INVALIDARG;
      render_targets_.resize(pDesc->NumDescriptors);
      break;
    }
    default:
      return E_INVALIDARG;
    }
    start_ = device_->GetDescriptorHeapTable().Register(this, desc_.Type, desc_.NumDescriptors);
    if (!start_.ptr)
      return E_OUTOFMEMORY;
    return S_OK;
  };

  ~MTLD3D12RenderTargetDescriptorHeapImpl() {
    device_->GetDescriptorHeapTable().Unregister(start_);
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = start_;
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = 0;
    return __ret;
  }

  virtual HRESULT
  AddRenderTarget(UINT Index, MTL_RENDER_TARGET_DESC const *pDesc) {
    if (Index >= render_targets_.size())
      return E_INVALIDARG;
    MTL_RENDER_TARGET_DESC desc = pDesc ? *pDesc : MTL_RENDER_TARGET_DESC{};
    std::lock_guard<dxmt::mutex> lock(render_targets_mutex_);
    render_targets_[Index] = std::move(desc);
    return S_OK;
  }

  virtual MTL_RENDER_TARGET_DESC
  GetRenderTarget(UINT Index) {
    if (Index >= render_targets_.size())
      return {};
    std::lock_guard<dxmt::mutex> lock(render_targets_mutex_);
    return render_targets_[Index];
  }

  virtual void
  CopyDescriptors(UINT From, MTLD3D12RenderTargetDescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    auto to = static_cast<MTLD3D12RenderTargetDescriptorHeapImpl *>(pHeapTo);
    if (!InRange(From, CopyCount) || !to->InRange(DescriptorTo, CopyCount))
      return;
    auto copy = [&] {
      for (unsigned i = 0; i < CopyCount; i++)
        to->render_targets_[DescriptorTo + i] = render_targets_[From + i];
    };
    if (to == this) {
      std::lock_guard<dxmt::mutex> lock(render_targets_mutex_);
      copy();
    } else {
      std::scoped_lock lock(render_targets_mutex_, to->render_targets_mutex_);
      copy();
    }
  }
};

struct SamplerGPUStorage {
  uint64_t sampler;
  uint64_t cube_sampler;
  uint64_t metadata;
  uint64_t padding;
};

class MTLD3D12SamplerDescriptorHeapImpl : public MTLD3D12Pageable<MTLD3D12SamplerDescriptorHeap> {

  D3D12_DESCRIPTOR_HEAP_DESC desc_;

  std::vector<Rc<Sampler>> samplers_;
  // Guards the references in samplers_: two rings may write or copy the same descriptor at once.
  dxmt::mutex samplers_mutex_;

  Rc<Buffer> buffer_;
  SamplerGPUStorage *mapped_argument_buffer_ = nullptr;
  uint64_t argument_buffer_gpu_address_ = 0;
  D3D12_CPU_DESCRIPTOR_HANDLE start_{};

  bool
  InRange(UINT Index, UINT Count) const {
    return Index <= samplers_.size() && Count <= samplers_.size() - Index;
  }

public:
  MTLD3D12SamplerDescriptorHeapImpl(MTLD3D12Device *pDevice) :
      MTLD3D12Pageable<MTLD3D12SamplerDescriptorHeap>(pDevice) {}

  HRESULT
  Initialize(const D3D12_DESCRIPTOR_HEAP_DESC *pDesc) {
    if (!pDesc)
      return E_INVALIDARG;
    desc_ = *pDesc;
    switch (pDesc->Type) {
    case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
      break;
    }
    default:
      return E_INVALIDARG;
    }
    samplers_.resize(pDesc->NumDescriptors);

    if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE) {
      const size_t length = samplers_.size() * sizeof(SamplerGPUStorage);
      Rc<Buffer> buffer = new Buffer(length, device_->GetMTLDevice());

      Flags<BufferAllocationFlag> flags;
#ifdef __i386__
      IMPLEMENT_ME
#endif
      buffer->rename(buffer->allocate(flags));
      auto mapped = reinterpret_cast<SamplerGPUStorage *>(buffer->current()->mappedMemory(0));
      if (!mapped)
        return E_OUTOFMEMORY;
      argument_buffer_gpu_address_ = buffer->current()->gpuAddress();
      // FIXME: is residency required for descriptor heap? Should be the case for Metal 4
      device_->RegisterResidencyAndVA(buffer->current());
      mapped_argument_buffer_ = mapped;
      buffer_ = std::move(buffer);
    } else {
      mapped_argument_buffer_ = reinterpret_cast<SamplerGPUStorage *>(
          calloc(std::max<size_t>(samplers_.size(), 1), sizeof(SamplerGPUStorage))
      );
      if (!mapped_argument_buffer_)
        return E_OUTOFMEMORY;
    }

    start_ = device_->GetDescriptorHeapTable().Register(this, desc_.Type, desc_.NumDescriptors);
    if (!start_.ptr)
      return E_OUTOFMEMORY;
    return S_OK;
  };

  ~MTLD3D12SamplerDescriptorHeapImpl() {
    device_->GetDescriptorHeapTable().Unregister(start_);
    if (buffer_) {
      device_->UnregisterResidencyAndVA(buffer_->current());
    } else {
      free(mapped_argument_buffer_);
    }
  }

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject) {
    if (ppvObject == nullptr)
      return E_POINTER;

    *ppvObject = nullptr;

    if (riid == __uuidof(IUnknown) || riid == __uuidof(ID3D12Object) || riid == __uuidof(ID3D12DeviceChild) ||
        riid == __uuidof(ID3D12Pageable) || riid == __uuidof(ID3D12DescriptorHeap)) {
      *ppvObject = ref(this);
      return S_OK;
    }

    if (logQueryInterfaceError(__uuidof(ID3D12DescriptorHeap), riid)) {
      WARN("D3D12DescriptorHeap: Unknown interface query ", str::format(riid));
    }

    return E_NOINTERFACE;
  }

  virtual D3D12_DESCRIPTOR_HEAP_DESC *STDMETHODCALLTYPE
  GetDesc(D3D12_DESCRIPTOR_HEAP_DESC *__ret) {
    *__ret = desc_;
    return __ret;
  }

  virtual D3D12_CPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetCPUDescriptorHandleForHeapStart(D3D12_CPU_DESCRIPTOR_HANDLE *__ret) {
    *__ret = start_;
    return __ret;
  }

  virtual D3D12_GPU_DESCRIPTOR_HANDLE *STDMETHODCALLTYPE
  GetGPUDescriptorHandleForHeapStart(D3D12_GPU_DESCRIPTOR_HANDLE *__ret) {
    __ret->ptr = argument_buffer_gpu_address_;
    return __ret;
  }


  virtual HRESULT
  AddSampler(UINT Index, const D3D12_SAMPLER_DESC *pDesc) {
    if (!pDesc)
      return E_INVALIDARG;
    if (Index >= samplers_.size())
      return E_INVALIDARG;
  
    WMTSamplerInfo info;
    PopulateWMTSamplerInfo(device_->GetMTLDevice(), info, *pDesc);
    auto sampler = Sampler::createSampler(device_->GetMTLDevice(), info, pDesc->MipLODBias);
    if (!sampler)
      return E_FAIL;

    {
      std::lock_guard<dxmt::mutex> lock(samplers_mutex_);
      samplers_[Index] = sampler;
    }
    if (mapped_argument_buffer_) {
      auto &gpu_storage = mapped_argument_buffer_[Index];
      gpu_storage.sampler = sampler->sampler_state_handle;
      gpu_storage.cube_sampler = sampler->sampler_state_cube_handle;
      gpu_storage.metadata = (uint64_t)std::bit_cast<uint32_t>(sampler->lod_bias);
    }

    return S_OK;
  }

  virtual void
  CopyDescriptors(UINT From, MTLD3D12SamplerDescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) {
    auto to = static_cast<MTLD3D12SamplerDescriptorHeapImpl *>(pHeapTo);
    if (!InRange(From, CopyCount) || !to->InRange(DescriptorTo, CopyCount))
      return;
    auto copy = [&] {
      for (unsigned i = 0; i < CopyCount; i++) {
        to->samplers_[DescriptorTo + i] = samplers_[From + i];
        to->mapped_argument_buffer_[DescriptorTo + i] = mapped_argument_buffer_[From + i];
      }
    };
    if (to == this) {
      std::lock_guard<dxmt::mutex> lock(samplers_mutex_);
      copy();
    } else {
      std::scoped_lock lock(samplers_mutex_, to->samplers_mutex_);
      copy();
    }
  }
};

HRESULT
CreateDescriptorHeap(
    MTLD3D12Device *pDevice, const D3D12_DESCRIPTOR_HEAP_DESC *pDesc, REFIID riid, void **ppDescriptorHeap
) try {
  InitReturnPtr(ppDescriptorHeap);
  if (!pDesc)
    return E_INVALIDARG;
  // D3D12 limits only the heaps shaders read; a handle's index bits limit the rest.
  constexpr UINT kMaxShaderVisibleViews = 1000000, kMaxShaderVisibleSamplers = 2048;
  UINT limit = DescriptorHeapTable::kMaxDescriptors;
  if (pDesc->Flags & D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE)
    limit = pDesc->Type == D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER ? kMaxShaderVisibleSamplers : kMaxShaderVisibleViews;
  if (pDesc->NumDescriptors > limit) {
    ERR("CreateDescriptorHeap: ", pDesc->NumDescriptors, " descriptors, refused above ", limit);
    return E_INVALIDARG;
  }
  switch (pDesc->Type) {
  case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
    auto descriptor_heap = Com(new MTLD3D12DescriptorHeapImpl(pDevice));
    HRESULT hr = descriptor_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return descriptor_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
    auto sampler_heap = Com(new MTLD3D12SamplerDescriptorHeapImpl(pDevice));
    HRESULT hr = sampler_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return sampler_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_RTV:
  case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: {
    auto descriptor_heap = Com(new MTLD3D12RenderTargetDescriptorHeapImpl(pDevice));
    HRESULT hr = descriptor_heap->Initialize(pDesc);
    if (FAILED(hr))
      return hr;
    if (!ppDescriptorHeap)
      return S_FALSE;
    return descriptor_heap->QueryInterface(riid, ppDescriptorHeap);
  }
  default:
    break;
  }
  return E_INVALIDARG;
} catch (const std::bad_alloc &) {
  ERR("CreateDescriptorHeap: no memory for ", pDesc->NumDescriptors, " descriptors");
  return E_OUTOFMEMORY;
}

#ifdef DXMT_NATIVE

extern "C" __attribute__((visibility("default"))) uint64_t
dxmt_d3d12_descriptor_refusals(void *device, uint32_t reason) {
  Com<ID3D12Device> d3d12_device;
  if (!device || FAILED(static_cast<IUnknown *>(device)->QueryInterface(IID_PPV_ARGS(&d3d12_device))))
    return 0;
  auto mtl_device = static_cast<MTLD3D12Device *>(static_cast<ID3D12Device5 *>(d3d12_device.ptr()));
  return mtl_device->GetDescriptorHeapTable().Refusals((DescriptorHeapTable::Refusal)reason);
}

#endif

} // namespace dxmt