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

#include "d3d12_pageable.hpp"
#include "com/com_pointer.hpp"
#include "dxmt_command_clear.hpp"
#include "dxmt_ring_bump_allocator.hpp"
#include <deque>

namespace dxmt {

constexpr auto kCPUHeapSize = 0x400000u;
constexpr auto kGPUHeapSize = 0x400000u;
// Commands and references between two Resets. A list runs out of kGPUHeapSize of arguments long before.
constexpr size_t kMaxRecordedSize = 0x10000000;

inline std::size_t
align_forward_adjustment(const void *const ptr, const std::size_t &alignment) noexcept {
  const auto iptr = reinterpret_cast<std::uintptr_t>(ptr);
  const auto aligned = (iptr - 1u + alignment) & -alignment;
  return aligned - iptr;
}

inline void *
ptr_add(const void *const p, const std::uintptr_t &amount) noexcept {
  return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(p) + amount);
}

struct IndirectComputeCommandData {
  uint64_t cmd_buf;
  uint64_t max_count;
  uint64_t max_count_buffer;
  uint64_t argument_buffer;
  uint64_t static_samplers;
  uint64_t rootsig_qwords;
  uint32_t rootsig_qwords_stride;
  uint32_t tgsize_x;
  uint32_t tgsize_y;
  uint32_t tgsize_z;
};

constexpr uint32_t kIndirectRenderCommandFlagIsGeometry = 1 << 0;
constexpr uint32_t kIndirectRenderCommandFlagIsTessellation = 1 << 1;

struct IndirectRenderCommandData {
  uint64_t cmd_buf;
  uint64_t max_count;
  uint64_t max_count_buffer;
  uint64_t argument_buffer;
  uint64_t static_samplers;
  uint64_t rootsig_qwords;
  uint32_t rootsig_qwords_stride;
  uint32_t primitive_type;
  uint64_t vertex_buffer;
  uint64_t index_buffer;
  DXGI_FORMAT index_buffer_format;
  uint32_t vertex_argbuf_stride;
  uint64_t dyn_ib_args;
  uint32_t flags;
  union {
    uint32_t vertex_per_warp;
    uint32_t control_point_count;
  };
  union {
    uint32_t vertex_increment_per_warp;
    uint32_t threads_per_patch;
  };
  uint32_t vertex_slot_mask;
};

class MTLD3D12CommandAllocatorImpl : public MTLD3D12Pageable<MTLD3D12CommandAllocator> {
  friend class MTLD3D12GraphicsCommandListImpl;
  friend struct SimpleCommandContext<MTLD3D12CommandAllocatorImpl>;

  D3D12_COMMAND_LIST_TYPE type_;

  std::vector<void *> spilled_cpu_heap_;
  void *cpu_heap_ = nullptr;
  size_t cpu_heap_offset_ = 0;
  size_t recorded_size_ = 0;

  // Metal owns the memory, so a command buffer still in flight keeps it after a reset or release.
  WMT::Reference<WMT::Buffer> gpu_heap_buffer_;
  void *gpu_heap_ = nullptr;
  size_t gpu_heap_offset_ = 0;
  uint64_t gpu_heap_buffer_address_ = 0;
  // What an allocation past the end of the GPU heap writes to; the list recording it fails to close.
  std::unique_ptr<char[]> gpu_heap_overflow_;
  bool gpu_heap_overflowed_ = false;

  // Recorded commands name Metal objects by handle. Holding them until Reset keeps a guest that releases the D3D12
  // object before ExecuteCommandLists from leaving a handle to a freed object.
  std::vector<WMT::Reference<WMT::Object>> retained_;
  std::vector<Rc<Texture>> retained_textures_;
  std::vector<Rc<Buffer>> retained_buffers_;
  // Descriptor tables and query results are recorded as heap addresses.
  std::vector<Com<ID3D12Pageable>> retained_heaps_;
  uint64_t generation_ = 0;

  // The recording in progress, zero without one. No two recordings share a number.
  uint64_t recording_ = 0;
  uint64_t recordings_ = 0;

  EncoderData *encoder_last = nullptr;
  EncoderData *encoder_current = nullptr;
  size_t encoder_count_ = 0;

  // A list keeps a pointer to its head, so recording another list must not move it.
  std::deque<EncoderData> encoder_lists_;

  small_vector<WMT::Reference<WMT::IndirectCommandBuffer>, 4> icb_;

  ClearUAV<MTLD3D12CommandAllocatorImpl> clear_uav_;
  ClearRTV<MTLD3D12CommandAllocatorImpl> clear_rtv_;

  RingBumpState<GpuPrivateBufferBlockAllocator> copy_temp_allocator_;
  uint64_t copy_temp_version_;

public:
  MTLD3D12CommandAllocatorImpl(MTLD3D12Device *pDevice, D3D12_COMMAND_LIST_TYPE Type);

  ~MTLD3D12CommandAllocatorImpl() {
    DestroyPasses();
    for (auto ptr : spilled_cpu_heap_)
      free(ptr);
    free(cpu_heap_);
    cpu_heap_ = nullptr;
    gpu_heap_buffer_ = {};
    gpu_heap_ = nullptr;
  }

  HRESULT
  Initialize();

  HRESULT
  STDMETHODCALLTYPE
  QueryInterface(REFIID riid, void **ppvObject);

  HRESULT STDMETHODCALLTYPE Reset();

  HRESULT STDMETHODCALLTYPE CreateCommandList(
      UINT NodeMask, D3D12_COMMAND_LIST_TYPE Type, ID3D12PipelineState *pInitialPipelineState, REFIID riid,
      void **ppCommandList
  );

  // Passes live in the CPU heap, which frees them without a destructor.
  void DestroyPasses();

  void
  InvalidateCurrentPass() {
    if (!encoder_current || !encoder_last)
      return;
    encoder_last->next = encoder_current;
    encoder_last = encoder_current;

    encoder_current = nullptr;
    encoder_count_++;
  }

  D3D12_COMMAND_LIST_TYPE
  Type() const {
    return type_;
  }

  // Sets nothing unless it succeeds.
  HRESULT
  StartRecord(EncoderData **pStartEncoder, uint64_t *pRecording, uint64_t *pGeneration) {
    if (encoder_last || !cpu_heap_)
      return E_INVALIDARG;
    Count(sizeof(EncoderData));
    if (recorded_size_ > kMaxRecordedSize)
      return E_OUTOFMEMORY;
    *pStartEncoder = encoder_last = &encoder_lists_.emplace_back(EncoderType::Null, nullptr);
    *pRecording = recording_ = ++recordings_;
    *pGeneration = generation_;
    gpu_heap_overflowed_ = false;
    return S_OK;
  }

  HRESULT
  EndRecord(size_t *pEncoderCount) {
    if (!encoder_last)
      return E_FAIL;
    InvalidateCurrentPass();
    encoder_last = nullptr;
    recording_ = 0;
    *pEncoderCount = encoder_count_;
    encoder_count_ = 0;
    if (recorded_size_ > kMaxRecordedSize) {
      ERR("D3D12CommandList::Close(): the allocator holds more than ", kMaxRecordedSize, " bytes of commands, refused");
      return E_OUTOFMEMORY;
    }
    if (gpu_heap_overflowed_) {
      ERR("D3D12CommandList::Close(): the list needs more than ", kGPUHeapSize, " bytes of arguments, refused");
      return E_OUTOFMEMORY;
    }
    return S_OK;
  }

  // False also once the list has outgrown a heap: it will not close, so it takes no more.
  bool
  Records(uint64_t Recording) const {
    return Recording && Recording == recording_ && !gpu_heap_overflowed_ && recorded_size_ <= kMaxRecordedSize;
  }

  void
  Count(size_t Size) {
    recorded_size_ += std::min(Size, kMaxRecordedSize + 1);
  }

  uint64_t
  Generation() const {
    return generation_;
  }

  void
  Retain(WMT::Object Object) {
    if (!Object.handle)
      return;
    Count(sizeof(retained_[0]));
    retained_.emplace_back(Object);
  }

  void
  Retain(const Rc<Texture> &Texture) {
    if (!Texture)
      return;
    Count(sizeof(retained_textures_[0]));
    retained_textures_.push_back(Texture);
  }

  void
  Retain(const Rc<Buffer> &Buffer) {
    if (!Buffer)
      return;
    Count(sizeof(retained_buffers_[0]));
    retained_buffers_.push_back(Buffer);
  }

  void
  RetainHeap(ID3D12Pageable *Heap) {
    if (!Heap)
      return;
    for (auto &Retained : retained_heaps_) {
      if (Retained.ptr() == Heap)
        return;
    }
    retained_heaps_.push_back(Heap);
  }

  void *
  AllocateCPUHeap(size_t Length, size_t Alignment) {
    Count(Length);
    if (unlikely(Length + Alignment >= kCPUHeapSize)) {
      auto block = aligned_alloc(std::max<size_t>(Alignment, 16), align(Length, std::max<size_t>(Alignment, 16)));
      spilled_cpu_heap_.push_back(block);
      return block;
    }
    for (;;) {
      std::size_t adjustment = align_forward_adjustment((void *)cpu_heap_offset_, Alignment);
      auto aligned = cpu_heap_offset_ + adjustment;
      cpu_heap_offset_ = aligned + Length;
      if (unlikely(cpu_heap_offset_ >= kCPUHeapSize)) {
        spilled_cpu_heap_.push_back(cpu_heap_);
        cpu_heap_ = malloc(kCPUHeapSize);
        cpu_heap_offset_ = 0;
        continue;
      }
      return ptr_add(cpu_heap_, aligned);
    }
  }

  template <typename T>
  T *
  AllocatePass() {
    InvalidateCurrentPass();
    auto p = (new (AllocateCPUHeap(sizeof(T), alignof(T))) T());
    encoder_current = p;
    return p;
  };

  template <typename T>
  T *
  AllocateCommandData(size_t Count) {
    return (T *)AllocateCPUHeap(sizeof(T) * Count, alignof(T));
  };

  // Null when the pass being recorded is of another type.
  template <typename T, EncoderType Type>
  T *
  CurrentPass() {
    return encoder_current && encoder_current->type == Type ? static_cast<T *>(encoder_current) : nullptr;
  }

  // Without a tail the command is in no pass, and never runs.
  template <typename cmd_struct>
  cmd_struct &
  AppendCommand(wmtcmd_base **pTail) {
    auto storage = (cmd_struct *)AllocateCPUHeap(sizeof(cmd_struct), 16);
    if (pTail) {
      (*pTail)->next.set(storage);
      *pTail = (wmtcmd_base *)storage;
    }
    storage->next.set(nullptr);
    return *storage;
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeRenderCommand() {
    auto pass = CurrentPass<RenderEncoderData, EncoderType::Render>();
    return AppendCommand<cmd_struct>(pass ? &pass->cmd_tail : nullptr);
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeRenderPrepassCommand() {
    auto pass = CurrentPass<RenderEncoderData, EncoderType::Render>();
    return AppendCommand<cmd_struct>(pass ? &pass->cmd_prepass_tail : nullptr);
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeBlitCommand() {
    auto pass = CurrentPass<BlitEncoderData, EncoderType::Blit>();
    return AppendCommand<cmd_struct>(pass ? &pass->cmd_tail : nullptr);
  }

  template <typename cmd_struct>
  cmd_struct &
  EncodeComputeCommand() {
    auto pass = CurrentPass<ComputeEncoderData, EncoderType::Compute>();
    return AppendCommand<cmd_struct>(pass ? &pass->cmd_tail : nullptr);
  }

  // Callers keep Length at or below kGPUHeapSize; past the free space the caller writes to scratch.
  std::tuple<void *, size_t>
  AllocateGPUHeap(size_t Length, size_t Alignment) {
    if (!Length)
      return {nullptr, 0};
    if (unlikely(Length > kGPUHeapSize))
      abort();
    std::size_t adjustment = align_forward_adjustment((void *)gpu_heap_offset_, Alignment);
    auto aligned = gpu_heap_offset_ + adjustment;
    if (unlikely(aligned > kGPUHeapSize - Length)) {
      gpu_heap_overflowed_ = true;
      if (!gpu_heap_overflow_)
        gpu_heap_overflow_ = std::make_unique<char[]>(kGPUHeapSize);
      return {gpu_heap_overflow_.get(), 0};
    }
    gpu_heap_offset_ = aligned + Length;
    return {ptr_add(gpu_heap_, aligned), aligned};
  }

  // A null buffer when there is none to give.
  std::tuple<WMT::Buffer, uint64_t>
  AllocateTempBuffer(size_t Size, size_t Alignment) {
    if (!copy_temp_version_)
      return {};
    auto [block, offset] = copy_temp_allocator_.allocate(copy_temp_version_, copy_temp_version_ - 1, Size, Alignment);
    return {block.buffer, offset};
  }

  IndirectComputeCommandData *EncodeIndirectComputeCommand(MTLD3D12CommandSignature *pCmdSig, MTLD3D12ComputePipelineState *pPSO, size_t MaxCount);

  IndirectRenderCommandData * EncodeIndirectRenderCommand(
      MTLD3D12CommandSignature *pCmdSig, MTLD3D12GraphicsPipelineState *pPSO, size_t MaxCount,
      D3D12_PRIMITIVE_TOPOLOGY Topology
  );
};

} // namespace dxmt