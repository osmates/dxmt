#ifndef _WIN32

#include "dxmt_shared_texture.hpp"
#include "d3d11.h"
#include "dxmt_format.hpp"
#include "log/log.hpp"
#include "util_math.hpp"

#include <cstdint>
#include <errno.h>
#include <fcntl.h>
#include <mutex>
#include <stdlib.h>
#include <string.h>
#include <sys/mman.h>
#include <sys/stat.h>
#include <unistd.h>
#include <unordered_map>

#include <directx-native/dxn_shm.h>

namespace dxmt {

namespace {

using CreateSharedMemory = int (*)(uint64_t size);
using ReleaseSharedMemory = void (*)(uint64_t size);

struct ProducedMemory {
  uint64_t size;
  ReleaseSharedMemory release;
};

std::mutex shared_memory_mutex;
CreateSharedMemory create_shared_memory = dxn_shm_create;
ReleaseSharedMemory release_shared_memory = nullptr;
// Never destroyed: a texture may go while the process exits.
std::unordered_map<int, ProducedMemory> &produced_memory = *new std::unordered_map<int, ProducedMemory>;

int
ProduceMemory(uint64_t size) {
  CreateSharedMemory create;
  ReleaseSharedMemory release;
  {
    std::lock_guard lock(shared_memory_mutex);
    create = create_shared_memory;
    release = release_shared_memory;
  }
  int fd = create(size);
  if (fd >= 0 && release) {
    std::lock_guard lock(shared_memory_mutex);
    produced_memory[fd] = {size, release};
  }
  return fd;
}

void
CloseMemory(int fd) {
  ProducedMemory produced = {};
  {
    std::lock_guard lock(shared_memory_mutex);
    if (auto found = produced_memory.find(fd); found != produced_memory.end()) {
      produced = found->second;
      produced_memory.erase(found);
    }
  }
  close(fd);
  if (produced.release)
    produced.release(produced.size);
}

} // namespace

bool
SetSharedMemory(CreateSharedMemory create, ReleaseSharedMemory release) {
  if (!create != !release)
    return false;
  std::lock_guard lock(shared_memory_mutex);
  create_shared_memory = create ? create : dxn_shm_create;
  release_shared_memory = release;
  return true;
}

void
CloseSharedTexture(dxn_shared_texture &pod) {
  if (pod.magic == DXN_SHARED_TEXTURE_MAGIC && pod.fd >= 0)
    CloseMemory(pod.fd);
  pod = {};
}

HRESULT
AllocateShmLinearTexture2D(
    WMT::Device device, const dxn_texture_meta &meta, const WMTTextureInfo &info, int import_fd, uint64_t import_stride,
    uint64_t import_size, uint64_t import_offset, Rc<Texture> &out_texture, Rc<TextureAllocation> &out_allocation,
    dxn_shared_texture &out_pod
) {
  /* Metal linear (buffer-backed) textures: 2D, single subresource, no
   * compressed/depth formats, no MSAA.  Real shared-texture traffic is
   * BGRA8-family render targets, which all fit. */
  if (meta.mip_levels != 1 || meta.array_size != 1 || meta.sample_count > 1 ||
      (meta.misc_flags & D3D11_RESOURCE_MISC_TEXTURECUBE)) {
    ERR("shm texture: unsupported layout (mips=", meta.mip_levels, " array=", meta.array_size,
        " samples=", meta.sample_count, ")");
    return E_FAIL;
  }

  MTL_DXGI_FORMAT_DESC format_desc;
  if (FAILED(MTLQueryDXGIFormat(device, meta.dxgi_format, format_desc)) ||
      format_desc.PixelFormat == WMTPixelFormatInvalid || format_desc.BytesPerTexel == 0 ||
      (format_desc.Flag & (MTL_DXGI_FORMAT_BC | MTL_DXGI_FORMAT_DEPTH_PLANER | MTL_DXGI_FORMAT_STENCIL_PLANER))) {
    ERR("shm texture: format ", meta.dxgi_format, " cannot back a linear texture");
    return E_FAIL;
  }

  uint64_t stride, logical_size;
  if (import_fd >= 0) {
    /* Consumer: the producer's layout is the contract; never recompute.
     * Every descriptor field is untrusted: validate without overflowing
     * (stride * Height can wrap in 64 bits) and within the unsigned range
     * the Texture constructor truncates to. */
    stride = import_stride;
    logical_size = import_size;
    if (!stride || !meta.height || stride > UINT32_MAX || logical_size > UINT32_MAX ||
        stride < (uint64_t)meta.width * format_desc.BytesPerTexel || logical_size / stride < meta.height) {
      ERR("shm texture: import descriptor stride/size inconsistent");
      return E_INVALIDARG;
    }
  } else {
    stride = align<uint64_t>(
        (uint64_t)format_desc.BytesPerTexel * meta.width,
        device.minimumLinearTextureAlignmentForPixelFormat(format_desc.PixelFormat)
    );
    logical_size = stride * meta.height;
  }

  /* The surface may start part-way into the object (a texture placed in a
   * shared heap); mmap needs a page-aligned file offset, so map from the page
   * floor and place the texture at the delta inside the buffer. */
  const uint64_t offset = import_fd >= 0 ? import_offset : 0;
  const uint64_t map_floor = offset & ~(dxn_shm_page_align(1) - 1);
  const uint64_t delta = offset - map_floor;
  if (delta > UINT32_MAX || logical_size > UINT64_MAX - delta) {
    ERR("shm texture: import offset out of range");
    return E_INVALIDARG;
  }
  const uint64_t mapped_size = dxn_shm_page_align(delta + logical_size);

  int fd = import_fd >= 0 ? import_fd : ProduceMemory(mapped_size);
  if (fd < 0) {
    ERR("shm texture: no shared memory: ", errno);
    return E_FAIL;
  }

  if (import_fd >= 0) {
    /* Accessing pages past the shm object's actual size raises SIGBUS, so
     * the mapping must be backed in full. */
    struct stat st;
    if (fstat(fd, &st) != 0 || (uint64_t)st.st_size < map_floor + mapped_size) {
      ERR("shm texture: shm object smaller than descriptor size");
      return E_INVALIDARG;
    }
  }

  void *mapped = mmap(nullptr, mapped_size, PROT_READ | PROT_WRITE, MAP_SHARED, fd, (off_t)map_floor);
  if (mapped == MAP_FAILED) {
    ERR("shm texture: mmap failed: ", errno);
    if (import_fd < 0)
      CloseMemory(fd);
    return E_FAIL;
  }

  /* Buffer over the mapping; its deallocator munmaps, so the memory lives
   * exactly as long as the last Metal reference (in-flight command buffers
   * included). */
  WMTBufferInfo buffer_info;
  buffer_info.length = mapped_size;
  buffer_info.options = WMTResourceHazardTrackingModeUntracked; /* StorageModeShared */
  buffer_info.memory.set(mapped);
  buffer_info.gpu_address = 0;
  auto buffer = device.newBufferMapped(buffer_info);
  if (!buffer) {
    ERR("shm texture: newBufferWithBytesNoCopy failed");
    munmap(mapped, mapped_size);
    if (import_fd < 0)
      CloseMemory(fd);
    return E_FAIL;
  }

  WMTTextureInfo linear_info = info;
  linear_info.mach_port = 0;
  linear_info.options = WMTResourceHazardTrackingModeUntracked;

  Flags<TextureAllocationFlag> flags;
  flags.set(TextureAllocationFlag::Shared);
  if (meta.usage == D3D11_USAGE_IMMUTABLE)
    flags.set(TextureAllocationFlag::GpuReadonly);
  if (!(meta.bind_flags & (D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET | D3D11_BIND_DEPTH_STENCIL)))
    flags.set(TextureAllocationFlag::ShaderReadonly);

  Rc<Texture> texture = new Texture((unsigned)logical_size, (unsigned)stride, linear_info, device);
  Rc<TextureAllocation> allocation =
      texture->allocateFromBuffer(std::move(buffer), (uint8_t *)mapped + delta, (unsigned)delta, flags);
  if (!allocation->texture()) {
    ERR("shm texture: linear texture creation failed (stride=", stride, ")");
    /* buffer reference died with `allocation`; its deallocator munmaps. */
    if (import_fd < 0)
      CloseMemory(fd);
    return E_FAIL;
  }

  /* The POD owns a fresh fd in both directions so an opened texture can be
   * re-exported and outlive the descriptor it was opened from. */
  int pod_fd = import_fd >= 0 ? fcntl(fd, F_DUPFD_CLOEXEC, 0) : fd;
  if (pod_fd < 0) {
    ERR("shm texture: dup failed: ", errno);
    return E_FAIL;
  }

  out_pod = {};
  DXN_SHARED_INIT(&out_pod, DXN_SHARED_TEXTURE_MAGIC);
  out_pod.fd = pod_fd;
  out_pod.meta = meta;
  out_pod.plane_count = 1;
  out_pod.planes[0].offset = offset;
  out_pod.planes[0].pitch = stride;
  out_pod.size = logical_size;

  out_texture = std::move(texture);
  out_allocation = std::move(allocation);
  return S_OK;
}

} // namespace dxmt

#endif /* !_WIN32 */
