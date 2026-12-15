/*
 * Native (non-Wine) cross-process shared textures over anonymous POSIX shm.
 *
 * On Windows/Wine the MISC_SHARED path rides D3DKMT + mach-port shared
 * IOSurfaces; neither exists in a native macOS build.  Here a shared
 * texture is instead one linear plane of anonymous shared memory: its
 * shared handle is a pointer to a dxn_shared_texture, whose fd travels to
 * the peer process via SCM_RIGHTS.  A peer may mmap the fd directly, so the
 * texture's pixels MUST live in the shm at the recorded stride — achieved
 * with a linear MTLTexture over a newBufferWithBytesNoCopy buffer wrapping
 * the mapping.  Direct3D 11 and 12 share textures the same way, so either
 * opens what the other exports.
 */

#pragma once

#ifndef _WIN32

#include "dxmt_texture.hpp"

#include <directx-native/dxn_shared.h>

namespace dxmt {

/*
 * Build a linear shm-backed 2D texture described by `meta`, in Direct3D 11
 * terms (its usage, bind and misc flags), with `info` the Metal description
 * of the same texture.
 *
 * import_fd < 0: create a fresh anonymous shm region (producer);
 * import_fd >= 0: map the given fd (consumer; the fd is NOT consumed) and
 * use import_stride/import_size/import_offset verbatim — the byte-exact
 * contract with the producer (the surface starts import_offset bytes into
 * the fd).
 *
 * On success out_pod is fully filled and owns a NEW fd (CloseSharedTexture
 * when the owning resource dies), and out_texture/out_allocation hold the
 * linear texture (not yet renamed in).
 */
HRESULT AllocateShmLinearTexture2D(
    WMT::Device device, const dxn_texture_meta &meta, const WMTTextureInfo &info, int import_fd, uint64_t import_stride,
    uint64_t import_size, uint64_t import_offset, Rc<Texture> &out_texture, Rc<TextureAllocation> &out_allocation,
    dxn_shared_texture &out_pod
);

/* Closes the fd of a filled out_pod, and gives a producer's memory back to
 * the embedder's release. */
void CloseSharedTexture(dxn_shared_texture &pod);

/* dxmt_set_shared_memory (dxmt_native.h). */
bool SetSharedMemory(int (*create)(uint64_t size), void (*release)(uint64_t size));

} // namespace dxmt

#endif /* !_WIN32 */
