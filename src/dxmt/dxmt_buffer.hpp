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

#include "Metal.hpp"
#include "dxmt_deptrack.hpp"
#include "dxmt_residency.hpp"
#include "dxmt_allocation.hpp"
#include "rc/util_rc_ptr.hpp"
#include "thread.hpp"
#include "util_flags.hpp"
#include "util_svector.hpp"
#include <algorithm>
#include <memory>

namespace dxmt {

enum class BufferAllocationFlag : uint32_t {
  GpuReadonly = 0,
  NoTracking = 0,
  GpuPrivate = 1,
  CpuInvisible = 1,
  CpuWriteCombined = 2,
  OwnedByCommandList = 3,
  GpuManaged = 4,
  /* will allocate at least one page of memory and try to suballocate from that */
  SuballocateFromOnePage = 5,
  CpuPlaced = 6,
  AllocatedOnHeap = 7,
  /* The Metal buffer goes to the next allocation of its length and options
   * once this one is freed, contents and all. */
  Recycled = 8,
};

struct BufferViewKey {
  union {
    struct {
      uint32_t index;
      uint32_t valid_bits;
    };
    uint64_t impl_;
  };

  BufferViewKey() {
    impl_ = 0;
  }
  BufferViewKey(uint64_t impl) {
    impl_ = impl;
  }
  BufferViewKey(uint32_t index, std::nullopt_t ensure_correct_constructor) {
    this->index = index;
    valid_bits = ~0u;
  }
  operator uint64_t() const {
    return impl_;
  }
};

struct BufferViewDescriptor {
  WMTPixelFormat format;
};

struct BufferSlice {
  uint32_t byteOffset = 0;
  uint32_t byteLength = 0;
  uint32_t firstElement = 0;
  uint32_t elementCount = 0;
};

// A view's elements within a buffer of `Bytes`, in 64 bits: a view running past the end is cut at it, and one that
// starts at or past the end, or that BufferSlice cannot hold, is false.
inline bool
SliceWithin(uint64_t Bytes, uint64_t FirstElement, uint64_t ElementCount, uint64_t Stride, BufferSlice &Slice) {
  if (!Stride || FirstElement >= Bytes / Stride)
    return false;
  ElementCount = std::min(ElementCount, Bytes / Stride - FirstElement);
  uint64_t Offset = FirstElement * Stride, Length = ElementCount * Stride;
  if (Offset > UINT32_MAX || Length > UINT32_MAX)
    return false;
  Slice.firstElement = (uint32_t)FirstElement;
  Slice.elementCount = (uint32_t)ElementCount;
  Slice.byteOffset = (uint32_t)Offset;
  Slice.byteLength = (uint32_t)Length;
  return true;
}

// The widest texel buffer Metal makes; a view is of the whole buffer, or of this many texels of it.
constexpr uint64_t kMaxTexelBufferWidth = 1ull << 28;

class Buffer;

/* Guest-shared backing of external BufferAllocations: a dup of the
 * embedder's fd and this process's mapping of it.  Shared by the allocations
 * over it and a D3D12 heap that imports it, so the pages outlive every
 * MTLBuffer over them. */
struct ExternalBufferBacking {
  int fd = -1;
  void *mapping = nullptr;
  uint64_t length = 0;

  ExternalBufferBacking(int fd, void *mapping, uint64_t length) : fd(fd), mapping(mapping), length(length) {}
  ~ExternalBufferBacking();
};

struct BufferView {
  WMT::Reference<WMT::Texture> texture;
  uint64_t gpu_resource_id;
  uint64_t suballocation_texel;
  DXMT_RESOURCE_RESIDENCY_STATE residency{};

  BufferView(WMT::Reference<WMT::Texture> &&texture, uint64_t gpu_resource_id, uint64_t suballocation_texel) :
      texture(std::move(texture)),
      gpu_resource_id(gpu_resource_id),
      suballocation_texel(suballocation_texel) {}
};

class BufferAllocation final : public Allocation {
  friend class Buffer;

public:

  WMT::Buffer
  buffer() const {
    return obj_;
  }

  Flags<BufferAllocationFlag>
  flags() const {
    return flags_;
  }

  void *
  mappedMemory(uint32_t sub) const noexcept {
    return reinterpret_cast<void *>(reinterpret_cast<std::uintptr_t>(mappedMemory_) + sub * suballocation_size_);
  }

  uint64_t
  gpuAddress() const noexcept {
    return gpuAddress_;
  }

  uint64_t
  length() const noexcept {
    return info_.length;
  }

  void
  useSuballocation(uint32_t suballocation) noexcept {
    current_suballocation_ = suballocation;
  };

  bool
  hasSuballocatoin(uint32_t suballocation) const noexcept {
    return suballocation < suballocation_count_;
  }

  uint64_t
  currentSuballocationOffset() const noexcept {
    return current_suballocation_ * suballocation_size_;
  }

  uint64_t
  currentSuballocationOffset(uint64_t stride) const noexcept {
    return current_suballocation_ * stride;
  }

  uint32_t currentSuballocation() {
    return current_suballocation_;
  }

  /* Embedder cookie of an external allocation; kNoExternalCookie otherwise. */
  static constexpr uint32_t kNoExternalCookie = ~0u;
  uint32_t
  externalCookie() const noexcept {
    return external_cookie_;
  }

  void
  updateContents(uint64_t offset, const void *data, uint64_t length, uint32_t suballocation = 0) noexcept {
    if (likely(mappedMemory_ != nullptr && !flags_.test(BufferAllocationFlag::GpuManaged))) {
      memcpy(reinterpret_cast<char *>(mappedMemory_) + suballocation * suballocation_size_ + offset, data, length);
      return;
    }
    obj_.updateContents(suballocation * suballocation_size_ + offset, data, length);
  }

  DXMT_RESOURCE_RESIDENCY_STATE residencyState;
  small_vector<GenericAccessTracker, 1> fenceTrackers;

private:
  BufferAllocation(WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags);
  BufferAllocation(
      WMT::Device device, const WMTBufferInfo &info, Flags<BufferAllocationFlag> flags, WMT::Heap heap,
      uint64_t heap_offset
  );
  void free();

  BufferAllocation(const BufferAllocation &) = delete;
  BufferAllocation(BufferAllocation &&) = delete;

  /* Before obj_: destroyed after it, so the mapping outlives the MTLBuffer. */
  std::shared_ptr<ExternalBufferBacking> external_backing_;
  uint32_t external_cookie_ = kNoExternalCookie;
  WMT::Reference<WMT::Buffer> obj_;
  WMTBufferInfo info_;
  uint32_t version_ = 0;
  Flags<BufferAllocationFlag> flags_;
  small_vector<std::unique_ptr<BufferView>, 1> cached_view_;
  void *mappedMemory_;
  uint64_t gpuAddress_;
  uint32_t current_suballocation_ = 0;
  uint64_t suballocation_size_;
  uint32_t suballocation_count_ = 1;

  void * placed_buffer = nullptr;
};

class Buffer {
public:
  void incRef();
  void decRef();

  BufferViewKey createView(BufferViewDescriptor const &);

  /* Whether a texel buffer of `format` reaches the slice.  createView()
   * must not be given another format: Metal aborts on it. */
  static bool canView(WMTPixelFormat format, BufferSlice const &slice);

  constexpr BufferAllocation *
  current() {
    return current_.ptr();
  }

  Rc<BufferAllocation> allocate(Flags<BufferAllocationFlag> flags);
  Rc<BufferAllocation> allocate(Flags<BufferAllocationFlag> flags, WMT::Heap heap, uint64_t heap_offset);

  /* An allocation whose storage is the embedder's shared memory fd (mapped
   * here, wrapped as a no-copy MTLBuffer) instead of fresh device memory.
   * backing_length must cover the buffer and be page aligned.  Empty on
   * failure, and for CpuInvisible flags, which have no CPU storage to share. */
  Rc<BufferAllocation> allocateExternal(int fd, uint64_t backing_length, Flags<BufferAllocationFlag> flags, uint32_t cookie);

  /* A no-copy allocation at a page-aligned offset of a mapped backing, for a
   * D3D12 buffer placed on a heap that imports it.  Empty on failure. */
  Rc<BufferAllocation> allocateExternal(
      std::shared_ptr<ExternalBufferBacking> backing, uint64_t offset, Flags<BufferAllocationFlag> flags
  );

  Rc<BufferAllocation> rename(Rc<BufferAllocation> &&newAllocation);

  Buffer(uint64_t length, WMT::Device device) : length_(length), device_(device) {}

  WMT::Texture view(BufferViewKey key);
  WMT::Texture view(BufferViewKey key, BufferAllocation *allocation);

  BufferView const &view_(BufferViewKey key); 
  BufferView const &view_(BufferViewKey key, BufferAllocation *allocation);

  DXMT_RESOURCE_RESIDENCY_STATE &residency(BufferViewKey key);
  DXMT_RESOURCE_RESIDENCY_STATE &residency(BufferViewKey key, BufferAllocation *allocation);

  constexpr uint64_t
  length() {
    return length_;
  };

  WMTPixelFormat pixelFormat(BufferViewKey view) {
    std::lock_guard<dxmt::mutex> lock(mutex_);
    return viewDescriptors_[view.index].format;
  }

private:
  void prepareAllocationViews(BufferAllocation *allocation);

  uint64_t length_;

  Rc<BufferAllocation> current_;
  uint32_t version_ = 0;
  std::atomic<uint32_t> refcount_ = {0u};

  small_vector<BufferViewDescriptor, 1> viewDescriptors_;
  dxmt::mutex mutex_;
  WMT::Device device_;
};

} // namespace dxmt