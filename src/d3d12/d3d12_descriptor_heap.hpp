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

#pragma once
#include "d3d12.h"
#include "dxmt_buffer.hpp"
#include "dxmt_texture.hpp"
#include "thread.hpp"
#include <atomic>
#include <cstdint>
#include <deque>
#include <mutex>
#include <shared_mutex>
#include <vector>

namespace dxmt {

enum class DescriptorHeapClass : uint8_t {
  ShaderVisible,
  Sampler,
  RenderTarget,
};

// A CPU descriptor handle is [tag:5][index:20][generation:19][slot:20], low bit first. The guest steps it
// by kIncrement and sends it back, so every field is checked against the live heap in `slot` before use;
// the generation sits right above the index so an index carried past its field never names a live heap.
// A 32-bit guest maps each heap's start into a 32-bit window of kIncrement * NumDescriptors and
// translates by the window's offset. That holds because a heap's handles stay inside its index field,
// any two heaps' starts are at least 1 << 25 apart, and a slot's next heap never repeats its start.
// Slot 0 stays empty, so a value below 1 << 44, as an untranslated 32-bit one is, names no heap.
class DescriptorHeapTable {
public:
  static constexpr unsigned kTagBits = 5;
  static constexpr unsigned kIndexBits = 20;
  static constexpr unsigned kGenerationBits = 19;
  static constexpr unsigned kSlotBits = 64 - kTagBits - kIndexBits - kGenerationBits;
  static constexpr UINT kIncrement = 1u << kTagBits;
  static constexpr UINT kMaxDescriptors = (1u << kIndexBits) - 1;

  DescriptorHeapTable() = default;
  DescriptorHeapTable(const DescriptorHeapTable &) = delete;
  DescriptorHeapTable &operator=(const DescriptorHeapTable &) = delete;

  // Returns the handle of descriptor 0, or a null handle when every slot is taken.
  D3D12_CPU_DESCRIPTOR_HANDLE Register(ID3D12DescriptorHeap *pHeap, D3D12_DESCRIPTOR_HEAP_TYPE Type, UINT NumDescriptors);

  // Waits for every reader holding Lock() to finish.
  void Unregister(D3D12_CPU_DESCRIPTOR_HANDLE Start);

  // Resolve() and every use of the heap it returns happen under this lock. Take it once per call:
  // a second shared lock on the same thread deadlocks against a waiting Unregister().
  std::shared_lock<shared_mutex>
  Lock() const {
    return std::shared_lock<shared_mutex>(mutex_);
  }

  ID3D12DescriptorHeap *Resolve(
      D3D12_CPU_DESCRIPTOR_HANDLE Handle, DescriptorHeapClass Class, UINT Count, UINT *pIndex, const char *pCaller
  ) const;

  enum class Refusal : uint32_t { NoHeap = 1, OtherType, PastEnd, Any };

  void Refuse(const char *pCaller, Refusal Reason, SIZE_T Handle) const;

  // Every refusal for `Reason`, logged or not.
  uint64_t Refusals(Refusal Reason) const;

private:
  struct Entry {
    ID3D12DescriptorHeap *heap = nullptr;
    uint32_t generation = 1;
    uint32_t size = 0;
    D3D12_DESCRIPTOR_HEAP_TYPE type{};
  };

  mutable shared_mutex mutex_;
  std::vector<Entry> entries_ = std::vector<Entry>(1);
  std::deque<uint32_t> free_slots_;
  mutable std::atomic<uint64_t> refusals_{0};
  mutable std::atomic<uint64_t> refusals_by_reason_[(uint32_t)Refusal::Any]{};
};

enum class ShaderVisibleDescriptorType {
  Null,
  SRVTexture,
  ConstantBuffer,
  UAVTexture,
  UAVTexelBuffer,
  UAVBuffer,
  SRVTexelBuffer,
  SRVBuffer,
};

// rows, SizeInBytes' whole 16-byte rows, is what the converter bounds a table CBV's reads by.
struct CBVCommonStorage {
  uint64_t address = 0;
  uint32_t size = 0;
  uint32_t rows = 0;
};

// Only ClearUnorderedAccessView* reads a descriptor back on the CPU, so only UAVs keep their resource alive.
struct ShaderVisibleDescriptorCPUStorage {
  ShaderVisibleDescriptorType type = ShaderVisibleDescriptorType::Null;
  Rc<Texture> texture;
  Rc<Buffer> buffer;
  TextureViewKey texture_view{};
  BufferViewKey buffer_view{};
  BufferSlice slice{};
  TexturePlanes planes{};
};

class MTLD3D12DescriptorHeap : public ID3D12DescriptorHeap {
public:
  virtual HRESULT
  AddShaderResourceView(UINT Index, Texture *Texture, TextureViewKey View, FLOAT ResourceMinLODClamp) = 0;

  virtual HRESULT AddConstantBufferView(UINT Index, UINT64 VA, UINT32 SizeInBytes) = 0;

  virtual HRESULT AddUnorderedAccessView(UINT Index, Texture *Texture, TextureViewKey View, TexturePlanes Planes) = 0;

  virtual HRESULT AddUnorderedAccessView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) = 0;

  virtual HRESULT AddUnorderedAccessView(
      UINT Index, Buffer *UAVBuffer, BufferSlice Slice, Buffer *Counter, uint64_t CounterOffsetInBytes
  ) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferViewKey View, BufferSlice Slice) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, Buffer *Buffer, BufferSlice Slice) = 0;

  virtual HRESULT AddShaderResourceView(UINT Index, D3D12_SHADER_RESOURCE_VIEW_DESC const *pDesc) = 0;

  virtual HRESULT AddUnorderedAccessView(UINT Index, D3D12_UNORDERED_ACCESS_VIEW_DESC const *pDesc) = 0;

  virtual ShaderVisibleDescriptorCPUStorage GetDescriptor(UINT Index) = 0;

  virtual void CopyDescriptors(UINT From, MTLD3D12DescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) = 0;
};

class MTLD3D12SamplerDescriptorHeap : public ID3D12DescriptorHeap {
public:
  virtual HRESULT AddSampler(UINT Index, const D3D12_SAMPLER_DESC *Desc) = 0;

  virtual void CopyDescriptors(UINT From, MTLD3D12SamplerDescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) = 0;
};

struct MTL_RENDER_TARGET_DESC {
  Rc<dxmt::Texture> Texture;
  TextureViewKey View{};
  UINT Width = 0;
  UINT Height = 0;
  UINT DepthPlane = 0;
  UINT RenderTargetArrayLength = 0;
  UINT Flags = 0;
};

class MTLD3D12RenderTargetDescriptorHeap : public ID3D12DescriptorHeap {
public:
  virtual HRESULT AddRenderTarget(UINT Index, MTL_RENDER_TARGET_DESC const *pDesc) = 0;
  virtual MTL_RENDER_TARGET_DESC GetRenderTarget(UINT Index) = 0;

  virtual void CopyDescriptors(UINT From, MTLD3D12RenderTargetDescriptorHeap *pHeapTo, UINT DescriptorTo, UINT CopyCount) = 0;
};

} // namespace dxmt