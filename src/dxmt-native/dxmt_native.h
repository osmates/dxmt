/*
 * dxmt-native embedder API.
 *
 *  - dxmt_event_*: directx-native's Win32-style events (dxn_event.h),
 *    kqueue-backed, whose dup_fd() view is a pipe fd that survives
 *    SCM_RIGHTS.  create / close / dup_fd are the embedder API
 *    (dxn_embedder.h); wait is for native apps that block on one.
 *  - dxn_shared_texture (dxn_shared.h): the descriptor that
 *    IDXGIResource::GetSharedHandle and ID3D12Device::CreateSharedHandle
 *    return a pointer to and ID3D11Device::OpenSharedResource and
 *    ID3D12Device::OpenSharedHandle accept (see
 *    src/dxmt/dxmt_shared_texture.cpp).
 *  - dxmt_set_shared_memory: where the memory of those textures comes from.
 *  - dxmt_native_abi_version: the DXN_ABI_VERSION this image was built
 *    with (dxn_embedder.h).
 *  - dxmt_unsupported_calls: how many calls the image left undone because
 *    neither it nor Metal can do them.
 *  - dxmt_open_existing_heap_from_fd: directx-native's D3D12 heap import,
 *    exported only when D3D12 is built in (enable_d3d12).
 *  - dxmt_d3d12_descriptor_refusals: how many CPU descriptor handles a
 *    D3D12 device has refused, also only with D3D12.
 */

#ifndef DXMT_NATIVE_H
#define DXMT_NATIVE_H

#include <stdint.h>

#include <directx-native/dxn_embedder.h>
#include <directx-native/dxn_event.h>
#include <directx-native/dxn_shared.h>

#ifdef __cplusplus
extern "C" {
#endif

/* == Win32-style events ==================================================== */

/* Create a Win32-style event. Returns an opaque handle to pass wherever the
 * D3D API takes an event HANDLE (ID3D11Fence::SetEventOnCompletion). */
void* dxmt_event_create(int manual_reset, int initial_state);
void  dxmt_event_close(void* handle);
/* A NEW poll(2)-able fd mirroring the event's signaled state; survives
 * SCM_RIGHTS to another process. Caller closes it. */
int   dxmt_event_dup_fd(void* handle);
/* WaitForSingleObject on one of these events. */
dxn_wait_status dxmt_event_wait(void* handle, uint64_t timeout_ns);

uint32_t dxmt_native_abi_version(void);

/* == Memory of shared textures ============================================= */

/* The embedder's own shared memory in place of shm_open, which a sandbox may
 * refuse.  create returns the fd of a new object of size bytes, whole pages,
 * which the image owns, or -1.  release gets the same size once the texture
 * that create was called for has closed the fd; the last command buffers may
 * still hold the mapping then.  An opened texture calls neither.  Both come
 * from any thread.  Set them before the first device, NULL twice for the
 * default; -1 for one alone. */
int dxmt_set_shared_memory(int (*create)(uint64_t size), void (*release)(uint64_t size));

/* == Calls left undone ===================================================== */

/* Direct3D calls the image refuses, counted over the whole process; the log
 * keeps only the first of each kind. */
enum dxmt_unsupported_call {
  DXMT_UNSUPPORTED_BUNDLE = 1,          /* ExecuteBundle */
  DXMT_UNSUPPORTED_PREDICATION,         /* D3D12 SetPredication with a buffer */
  DXMT_UNSUPPORTED_TILES,               /* tiled resources */
  DXMT_UNSUPPORTED_ATOMIC_COPY,         /* AtomicCopyBufferUINT and UINT64 */
  DXMT_UNSUPPORTED_VIEW_INSTANCING,     /* SetViewInstanceMask */
  DXMT_UNSUPPORTED_SAMPLE_POSITIONS,    /* SetSamplePositions */
  DXMT_UNSUPPORTED_RESOLVE,             /* a resolve Metal cannot do */
  DXMT_UNSUPPORTED_RENDER_TARGET_VIEW,  /* of a buffer, or of a plane past the first */
  DXMT_UNSUPPORTED_COPY,                /* a copy with no path, or of a format with no row layout */
  DXMT_UNSUPPORTED_MAP_DEFAULT,         /* CPU access to a D3D11 DEFAULT resource */
  DXMT_UNSUPPORTED_NESTED_COMMAND_LIST, /* ExecuteCommandList on a deferred context */
  DXMT_UNSUPPORTED_SWAP_CHAIN,          /* D3D12 swap chain colour, rotation and source size */
  DXMT_UNSUPPORTED_SURFACE,             /* IDXGIDevice::CreateSurface */
  DXMT_UNSUPPORTED_ANY,
};

uint64_t dxmt_unsupported_calls(uint32_t kind);

/* == Embedder-shared DYNAMIC buffer storage ================================ */

/* Make the embedder's shared memory fd (its guest's mapping) the storage of
 * one rename allocation of a DYNAMIC ID3D11Buffer, so a guest Map writes
 * the bytes the GPU reads with no host copy.  backing_length must cover the
 * buffer and be page aligned.  The fd is dup'ed; the caller keeps its own.
 * The allocation is tagged with cookie, which the embedder's Map path reads
 * back through dxmt_d3d11_buffer_external_cookie, and queues for a later
 * Map(WRITE_DISCARD) rename.  Once a buffer has one, renames stop reusing
 * its ordinary device-memory allocations; a Map that finds no shared
 * allocation free still succeeds on new device memory, with no cookie. */
int32_t dxmt_d3d11_buffer_bind_external_fd(void *d3d11_buffer, int fd, uint64_t backing_length,
                                           uint32_t cookie);
/* 0 and the cookie if mapped_ptr (from ID3D11DeviceContext::Map) is a shared
 * allocation of that buffer, -1 if it is ordinary device memory. */
int dxmt_d3d11_buffer_external_cookie(void *d3d11_buffer, const void *mapped_ptr, uint32_t *out_cookie);

/* == D3D12 heaps over embedder shared memory =============================== */

/* Only in an image built with D3D12: directx-native's heap import
 * (dxn_embedder.h).  Buffers placed on the heap are no-copy views of the
 * fd's pages; textures can't be placed on it.  heap_type is UPLOAD, READBACK
 * or CUSTOM.  The fd is dup'ed; the caller keeps its own. */
int32_t dxmt_open_existing_heap_from_fd(void *device, int fd, uint64_t offset, uint64_t size, uint32_t heap_type,
                                        uint32_t heap_flags, const void *iid, void **heap);

/* == D3D12 descriptor handles ============================================== */

/* A device logs only some of the handles it refuses; these count all. */
enum dxmt_descriptor_refusal {
  DXMT_DESCRIPTOR_REFUSAL_NO_HEAP = 1,
  DXMT_DESCRIPTOR_REFUSAL_OTHER_TYPE,
  DXMT_DESCRIPTOR_REFUSAL_PAST_END,
  DXMT_DESCRIPTOR_REFUSAL_ANY,
};

uint64_t dxmt_d3d12_descriptor_refusals(void *device, uint32_t reason);

#ifdef __cplusplus
}
#endif

#endif /* DXMT_NATIVE_H */
