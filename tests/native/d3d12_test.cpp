#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>

#include <directx-native/dxn_shared.h>

#include <chrono>
#include <cstdio>
#include <cstring>
#include <sys/mman.h>
#include <thread>
#include <vector>

#include "shaders_dxil.h"

// GENERIC_ALL, which the native windows.h leaves out.
static const DWORD kGenericAll = 0x10000000;

static int g_fails = 0;
static int g_passes = 0;

#define CHECK(test, cond)                                                      \
  do {                                                                         \
    if (cond) {                                                                \
      g_passes++;                                                              \
      printf("[PASS] %s: %s\n", test, #cond);                                  \
    } else {                                                                   \
      g_fails++;                                                               \
      printf("[FAIL] %s: %s\n", test, #cond);                                  \
    }                                                                          \
  } while (0)

static void test_wave_lane_counts(ID3D12Device *device) {
  const char *T = "wave_lane_counts";
  D3D12_FEATURE_DATA_D3D12_OPTIONS1 o1 = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS1,
                                                 &o1, sizeof(o1))));
  printf("[INFO] %s: WaveOps %d WaveLaneCountMin %u WaveLaneCountMax %u "
         "TotalLaneCount %u\n",
         T, o1.WaveOps, o1.WaveLaneCountMin, o1.WaveLaneCountMax,
         o1.TotalLaneCount);
  // Windows' D3D12 runtime refuses a driver's device on these three, wave
  // operations or not.
  CHECK(T, o1.WaveLaneCountMin >= 4);
  CHECK(T, o1.WaveLaneCountMin <= o1.WaveLaneCountMax);
  CHECK(T, o1.TotalLaneCount >= o1.WaveLaneCountMax);
  CHECK(T, (o1.WaveLaneCountMin & (o1.WaveLaneCountMin - 1)) == 0);
  CHECK(T, !o1.WaveOps);
}

// Windows' D3D12 runtime refuses a driver's device that claims a feature
// below the shader model the feature arrived with.
static void test_shader_model_gates(ID3D12Device *device) {
  const char *T = "shader_model_gates";
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_2};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,
                                                 &sm, sizeof(sm))));
  // Programs built for 6.2, such as Godot's, are refused by the runtime below
  // it; its 16-bit types stay unclaimed, as the converter does not take them.
  CHECK(T, sm.HighestShaderModel == D3D_SHADER_MODEL_6_2);
  D3D12_FEATURE_DATA_D3D12_OPTIONS3 o3 = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS3,
                                                 &o3, sizeof(o3))));
  D3D12_FEATURE_DATA_D3D12_OPTIONS4 o4 = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS4,
                                                 &o4, sizeof(o4))));
  D3D12_FEATURE_DATA_D3D12_OPTIONS7 o7 = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS7,
                                                 &o7, sizeof(o7))));
  printf(
      "[INFO] %s: HighestShaderModel 0x%x Native16BitShaderOpsSupported %d\n",
      T, sm.HighestShaderModel, o4.Native16BitShaderOpsSupported);
  CHECK(T, !o3.BarycentricsSupported ||
               sm.HighestShaderModel >= D3D_SHADER_MODEL_6_1);
  CHECK(T, o3.ViewInstancingTier == D3D12_VIEW_INSTANCING_TIER_NOT_SUPPORTED ||
               sm.HighestShaderModel >= D3D_SHADER_MODEL_6_1);
  CHECK(T, !o4.Native16BitShaderOpsSupported);
  CHECK(T, o7.MeshShaderTier == D3D12_MESH_SHADER_TIER_NOT_SUPPORTED ||
               sm.HighestShaderModel >= D3D_SHADER_MODEL_6_5);
  CHECK(T,
        o7.SamplerFeedbackTier == D3D12_SAMPLER_FEEDBACK_TIER_NOT_SUPPORTED ||
            sm.HighestShaderModel >= D3D_SHADER_MODEL_6_5);
}

// Windows' translation layers under D3D9On12 and D3D11On12 bind these again
// after every list reset, apps that never stream out or predicate included.
static void test_list_default_state(ID3D12Device *device) {
  const char *T = "list_default_state";
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  CHECK(T, SUCCEEDED(device->CreateCommandQueue(
               &qd, __uuidof(ID3D12CommandQueue), (void **)&queue)));
  CHECK(T, SUCCEEDED(device->CreateCommandAllocator(
               D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
               (void **)&allocator)));
  CHECK(T, SUCCEEDED(device->CreateCommandList(
               0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
               __uuidof(ID3D12GraphicsCommandList), (void **)&list)));
  CHECK(T,
        SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                      __uuidof(ID3D12Fence), (void **)&fence)));
  if (!queue || !allocator || !list || !fence)
    return;

  D3D12_STREAM_OUTPUT_BUFFER_VIEW none[D3D12_SO_BUFFER_SLOT_COUNT] = {};
  list->SOSetTargets(0, D3D12_SO_BUFFER_SLOT_COUNT, none);
  list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO);
  CHECK(T, SUCCEEDED(list->Close()));
  ID3D12CommandList *lists[] = {list};
  queue->ExecuteCommandLists(1, lists);
  CHECK(T, SUCCEEDED(queue->Signal(fence, 1)));
  for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  CHECK(T, fence->GetCompletedValue() >= 1);

  fence->Release();
  list->Release();
  allocator->Release();
  queue->Release();
}

// Clears `target` to `color` on a direct queue and waits for the GPU.
static bool clear_and_wait(ID3D12Device *device, ID3D12Resource *target,
                           const float color[4]) {
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  ID3D12DescriptorHeap *heap = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  bool done = false;
  if (SUCCEEDED(device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue),
                                           (void **)&queue)) &&
      SUCCEEDED(device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                               __uuidof(ID3D12CommandAllocator),
                                               (void **)&allocator)) &&
      SUCCEEDED(device->CreateCommandList(
          0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
          __uuidof(ID3D12GraphicsCommandList), (void **)&list)) &&
      SUCCEEDED(device->CreateFence(0, D3D12_FENCE_FLAG_NONE,
                                    __uuidof(ID3D12Fence), (void **)&fence)) &&
      SUCCEEDED(device->CreateDescriptorHeap(
          &hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap))) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv =
        heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, rtv);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_TRANSITION;
    barrier.Transition.pResource = target;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    list->ResourceBarrier(1, &barrier);
    list->ClearRenderTargetView(rtv, color, 0, nullptr);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COMMON;
    list->ResourceBarrier(1, &barrier);
    if (SUCCEEDED(list->Close())) {
      ID3D12CommandList *lists[] = {list};
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(fence, 1);
      for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      done = fence->GetCompletedValue() >= 1;
    }
  }
  if (heap)
    heap->Release();
  if (fence)
    fence->Release();
  if (list)
    list->Release();
  if (allocator)
    allocator->Release();
  if (queue)
    queue->Release();
  return done;
}

// The first texel of a shared texture, read from its descriptor's memory.
static uint32_t first_texel(const dxn_shared_texture *shared) {
  const size_t length = shared->planes[0].offset + shared->size;
  void *mapped = mmap(nullptr, length, PROT_READ, MAP_SHARED, shared->fd, 0);
  if (mapped == MAP_FAILED)
    return 0;
  uint32_t texel = 0;
  memcpy(&texel, (const uint8_t *)mapped + shared->planes[0].offset,
         sizeof(texel));
  munmap(mapped, length);
  return texel;
}

// Clears what `handle` shares to `color` through a Direct3D 11 device, as a
// guest's compositor opens a Direct3D 12 swapchain buffer, and waits for it.
static bool clear_through_d3d11(HANDLE handle, const float color[4]) {
  ID3D11Device *device = nullptr;
  ID3D11DeviceContext *context = nullptr;
  ID3D11Texture2D *texture = nullptr;
  ID3D11RenderTargetView *rtv = nullptr;
  ID3D11Query *query = nullptr;
  D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
  bool done = false;
  if (SUCCEEDED(D3D11CreateDevice(nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0,
                                  nullptr, 0, D3D11_SDK_VERSION, &device,
                                  nullptr, &context)) &&
      SUCCEEDED(device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D),
                                           (void **)&texture)) &&
      SUCCEEDED(device->CreateRenderTargetView(texture, nullptr, &rtv)) &&
      SUCCEEDED(device->CreateQuery(&qd, &query))) {
    context->ClearRenderTargetView(rtv, color);
    context->End(query);
    context->Flush();
    BOOL finished = FALSE;
    HRESULT hr = S_FALSE;
    for (int i = 0; i < 500 && hr == S_FALSE; i++) {
      hr = context->GetData(query, &finished, sizeof(finished), 0);
      if (hr == S_FALSE)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    done = hr == S_OK && finished;
  }
  if (query)
    query->Release();
  if (rtv)
    rtv->Release();
  if (texture)
    texture->Release();
  if (context)
    context->Release();
  if (device)
    device->Release();
  return done;
}

// A Windows guest's swapchain buffer: committed on a shared heap with the
// linear-export flag, exported to the embedder, and opened again from the
// descriptor and by Direct3D 11, all on the same memory.
static void test_shared_texture(ID3D12Device *device) {
  const char *T = "shared_texture";
  D3D12_HEAP_PROPERTIES props = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC desc = {};
  desc.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  desc.Width = 64;
  desc.Height = 32;
  desc.DepthOrArraySize = 1;
  desc.MipLevels = 1;
  desc.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  const D3D12_HEAP_FLAGS flags =
      (D3D12_HEAP_FLAGS)(D3D12_HEAP_FLAG_ALLOW_DISPLAY |
                         D3D12_HEAP_FLAG_SHARED | DXN_MISC_LINEAR_EXPORT);
  ID3D12Resource *texture = nullptr, *plain = nullptr, *opened = nullptr;
  CHECK(T, SUCCEEDED(device->CreateCommittedResource(
               &props, flags, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
               __uuidof(ID3D12Resource), (void **)&texture)));
  CHECK(T, SUCCEEDED(device->CreateCommittedResource(
               &props, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON,
               nullptr, __uuidof(ID3D12Resource), (void **)&plain)));
  if (!texture || !plain)
    return;

  D3D12_HEAP_FLAGS reported = D3D12_HEAP_FLAG_NONE;
  CHECK(T, SUCCEEDED(texture->GetHeapProperties(nullptr, &reported)));
  CHECK(T, (reported & D3D12_HEAP_FLAG_SHARED) &&
               !(reported & DXN_MISC_LINEAR_EXPORT));

  HANDLE handle = nullptr, none = nullptr;
  CHECK(T, SUCCEEDED(device->CreateSharedHandle(texture, nullptr, kGenericAll,
                                                nullptr, &handle)));
  CHECK(T, device->CreateSharedHandle(plain, nullptr, kGenericAll, nullptr,
                                      &none) == E_INVALIDARG);
  const auto *shared = (const dxn_shared_texture *)handle;
  CHECK(T, shared && dxn_shared_check(shared, DXN_SHARED_TEXTURE_MAGIC,
                                      sizeof(*shared)));
  if (!shared)
    return;
  printf("[INFO] %s: fd %d pitch %llu size %llu bind 0x%x misc 0x%x\n", T,
         shared->fd, (unsigned long long)shared->planes[0].pitch,
         (unsigned long long)shared->size, shared->meta.bind_flags,
         shared->meta.misc_flags);
  CHECK(T, shared->fd >= 0 && shared->plane_count == 1);
  CHECK(T, shared->meta.width == 64 && shared->meta.height == 32 &&
               shared->meta.dxgi_format == DXGI_FORMAT_B8G8R8A8_UNORM);
  CHECK(T, shared->planes[0].pitch >= 64 * 4 &&
               shared->size >= shared->planes[0].pitch * 32);
  // D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET
  CHECK(T, (shared->meta.bind_flags & 0x28) == 0x28);

  const float red[4] = {1, 0, 0, 1}, green[4] = {0, 1, 0, 1};
  CHECK(T, clear_and_wait(device, texture, red));
  CHECK(T, first_texel(shared) == 0xffff0000u);

  CHECK(T, SUCCEEDED(device->OpenSharedHandle(handle, __uuidof(ID3D12Resource),
                                              (void **)&opened)));
  if (opened) {
    D3D12_RESOURCE_DESC od = opened->GetDesc();
    CHECK(T, od.Width == 64 && od.Height == 32 &&
                 od.Format == DXGI_FORMAT_B8G8R8A8_UNORM &&
                 (od.Flags & D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET));
    CHECK(T, clear_and_wait(device, opened, green));
    CHECK(T, first_texel(shared) == 0xff00ff00u);
    opened->Release();
  }
  const float blue[4] = {0, 0, 1, 1};
  CHECK(T, clear_through_d3d11(handle, blue));
  CHECK(T, first_texel(shared) == 0xff0000ffu);
  plain->Release();
  texture->Release();
}

// The DXIL part of a container alone, in a container of its own, as a guest's
// driver gets it from Windows' runtime.
static std::vector<unsigned char>
dxil_program_alone(const unsigned char *container) {
  uint32_t count, offset;
  memcpy(&count, container + 28, 4);
  for (uint32_t i = 0; i < count; i++) {
    memcpy(&offset, container + 32 + 4 * i, 4);
    if (memcmp(container + offset, "DXIL", 4))
      continue;
    uint32_t size;
    memcpy(&size, container + offset + 4, 4);
    std::vector<unsigned char> out(44 + size, 0);
    uint32_t header[] = {0x43425844u,          0, 0, 0, 0, 1,
                         uint32_t(out.size()), 1, 36};
    memcpy(out.data(), header, sizeof(header));
    memcpy(out.data() + 36, container + offset, 8 + size);
    return out;
  }
  return {};
}

static void test_dxil_program_alone(ID3D12Device *device) {
  const char *T = "dxil_program_alone";
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  CHECK(T, SUCCEEDED(D3D12SerializeRootSignature(
               &rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
  CHECK(T, SUCCEEDED(device->CreateRootSignature(
               0, blob->GetBufferPointer(), blob->GetBufferSize(),
               __uuidof(ID3D12RootSignature), (void **)&rs)));
  blob->Release();
  std::vector<unsigned char> alone = dxil_program_alone(dxil_vs_vertex_id);
  CHECK(T, !alone.empty());

  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = rs;
  desc.VS = {dxil_vs_vertex_id, dxil_vs_vertex_id_len};
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.SampleMask = UINT_MAX;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  CHECK(T, SUCCEEDED(device->CreateGraphicsPipelineState(
               &desc, __uuidof(ID3D12PipelineState), (void **)&pso)));
  if (pso)
    pso->Release();
  pso = nullptr;
  desc.VS = {alone.data(), alone.size()};
  CHECK(T, SUCCEEDED(device->CreateGraphicsPipelineState(
               &desc, __uuidof(ID3D12PipelineState), (void **)&pso)));
  if (pso)
    pso->Release();
  rs->Release();
}

// Runs a compute program with one root UAV over `words`, one group of 64
// threads per 64 words, and reads the words back. False when it makes no
// pipeline, which a program the converter refuses gives.
static bool run_raw_buffer_cs(ID3D12Device *device, const char *T,
                              const unsigned char *code, unsigned length,
                              std::vector<UINT> &words) {
  const UINT bytes = (UINT)words.size() * 4;
  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  param.ShaderVisibility = D3D12_SHADER_VISIBILITY_ALL;
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1,
                                         &blob, nullptr)))
    return false;
  device->CreateRootSignature(0, blob->GetBufferPointer(),
                              blob->GetBufferSize(),
                              __uuidof(ID3D12RootSignature), (void **)&rs);
  blob->Release();
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = rs;
  pd.CS = {code, length};
  ID3D12PipelineState *pso = nullptr;
  if (!rs || FAILED(device->CreateComputePipelineState(
                 &pd, __uuidof(ID3D12PipelineState), (void **)&pso))) {
    if (rs)
      rs->Release();
    return false;
  }

  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = bytes;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES upload = {D3D12_HEAP_TYPE_UPLOAD},
                        defaults = {D3D12_HEAP_TYPE_DEFAULT},
                        readback = {D3D12_HEAP_TYPE_READBACK};
  ID3D12Resource *src = nullptr, *buf = nullptr, *dst = nullptr;
  device->CreateCommittedResource(&upload, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_GENERIC_READ, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&src);
  device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&dst);
  bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&buf);
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue);
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                 __uuidof(ID3D12CommandAllocator),
                                 (void **)&allocator);
  if (allocator)
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
                              nullptr, __uuidof(ID3D12GraphicsCommandList),
                              (void **)&list);
  device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                      (void **)&fence);
  CHECK(T, src && buf && dst && queue && list && fence);
  if (src && buf && dst && queue && list && fence) {
    UINT *mapped = nullptr;
    src->Map(0, nullptr, (void **)&mapped);
    memcpy(mapped, words.data(), bytes);
    src->Unmap(0, nullptr);
    list->CopyBufferRegion(buf, 0, src, 0, bytes);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = buf;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &barrier);
    list->SetComputeRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetComputeRootUnorderedAccessView(0, buf->GetGPUVirtualAddress());
    list->Dispatch(((UINT)words.size() + 63) / 64, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(dst, 0, buf, 0, bytes);
    CHECK(T, SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, fence->GetCompletedValue() >= 1);
    D3D12_RANGE all = {0, bytes};
    dst->Map(0, &all, (void **)&mapped);
    memcpy(words.data(), mapped, bytes);
    dst->Unmap(0, nullptr);
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)dst, (IUnknown *)buf, (IUnknown *)src,
        (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// A shader model 6.2 compute program, whose byte address buffer access is
// DXIL's RawBufferLoad and RawBufferStore, makes a pipeline and runs: each of
// 256 words becomes 3 * word + 1.
static void test_dxil_sm62_raw_buffer(ID3D12Device *device) {
  const char *T = "dxil_sm62_raw_buffer";
  std::vector<UINT> words(256);
  for (UINT i = 0; i < words.size(); i++)
    words[i] = i;
  CHECK(T, run_raw_buffer_cs(device, T, dxil_cs_raw_sm62,
                             dxil_cs_raw_sm62_len, words));
  UINT wrong = 0;
  for (UINT i = 0; i < words.size(); i++)
    wrong += words[i] != i * 3 + 1;
  printf("[INFO] %s: %u of %zu words wrong\n", T, wrong, words.size());
  CHECK(T, wrong == 0);
}

// Shader model 6.2's 32-bit denormal modes: the smallest normal float halved
// flushes to 0 under "any" and "ftz", as programs run here flush denormals,
// and a program that asks to keep them is refused.
static void test_denorm_modes(ID3D12Device *device) {
  const char *T = "denorm_modes";
  struct {
    const char *mode;
    const unsigned char *code;
    unsigned length;
  } programs[] = {
      {"any", dxil_cs_denorm_any_sm62, dxil_cs_denorm_any_sm62_len},
      {"preserve", dxil_cs_denorm_preserve_sm62,
       dxil_cs_denorm_preserve_sm62_len},
      {"ftz", dxil_cs_denorm_ftz_sm62, dxil_cs_denorm_ftz_sm62_len},
  };
  for (auto &program : programs) {
    std::vector<UINT> words(64);
    words[0] = 0x00800000;
    bool made =
        run_raw_buffer_cs(device, T, program.code, program.length, words);
    printf("[INFO] %s: %s made %d, 0x00800000 * 0.5 = 0x%08x\n", T,
           program.mode, made, made ? words[1] : 0);
    if (!strcmp(program.mode, "preserve")) {
      CHECK(T, !made);
    } else {
      CHECK(T, made && words[1] == 0);
    }
  }
}

// A pixel shader input that the vertex shader writes and the pixel shader
// leaves unread, as D3D9On12's texture coordinates without a texture are,
// makes a pipeline.
static void test_unread_ps_input(ID3D12Device *device) {
  const char *T = "unread_ps_input";
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  CHECK(T, SUCCEEDED(D3D12SerializeRootSignature(
               &rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
  if (!blob)
    return;
  CHECK(T, SUCCEEDED(device->CreateRootSignature(
               0, blob->GetBufferPointer(), blob->GetBufferSize(),
               __uuidof(ID3D12RootSignature), (void **)&rs)));
  blob->Release();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = rs;
  desc.VS = {dxil_vs_unread_input, dxil_vs_unread_input_len};
  desc.PS = {dxil_ps_unread_input, dxil_ps_unread_input_len};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.SampleMask = UINT_MAX;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  CHECK(T, SUCCEEDED(device->CreateGraphicsPipelineState(
               &desc, __uuidof(ID3D12PipelineState), (void **)&pso)));
  if (pso)
    pso->Release();
  if (rs)
    rs->Release();
}

// Draws a quad of dxil_vs_vertex_id with `ps` into a 4 by 4 R8G8B8A8 target
// and gives its pixel at (1, 1). False when it makes no pipeline.
static bool draw_with_ps(ID3D12Device *device, const char *T,
                         const unsigned char *ps, unsigned length,
                         UINT *pixel) {
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1,
                                         &blob, nullptr)))
    return false;
  device->CreateRootSignature(0, blob->GetBufferPointer(),
                              blob->GetBufferSize(),
                              __uuidof(ID3D12RootSignature), (void **)&rs);
  blob->Release();
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = rs;
  desc.VS = {dxil_vs_vertex_id, dxil_vs_vertex_id_len};
  desc.PS = {ps, length};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.SampleMask = UINT_MAX;
  desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  desc.NumRenderTargets = 1;
  desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  ID3D12PipelineState *pso = nullptr;
  if (!rs || FAILED(device->CreateGraphicsPipelineState(
                 &desc, __uuidof(ID3D12PipelineState), (void **)&pso))) {
    if (rs)
      rs->Release();
    return false;
  }
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 4;
  td.Height = 4;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 256 * 4;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT},
                        readback = {D3D12_HEAP_TYPE_READBACK};
  ID3D12Resource *target = nullptr, *dst = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&target);
  device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&dst);
  ID3D12DescriptorHeap *heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&heap);
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue);
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT,
                                 __uuidof(ID3D12CommandAllocator),
                                 (void **)&allocator);
  if (allocator)
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator,
                              nullptr, __uuidof(ID3D12GraphicsCommandList),
                              (void **)&list);
  device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence),
                      (void **)&fence);
  CHECK(T, target && dst && heap && queue && list && fence);
  if (target && dst && heap && queue && list && fence) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, rtv);
    const float black[4] = {0, 0, 0, 1};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport = {0, 0, 4, 4, 0, 1};
    D3D12_RECT scissor = {0, 0, 4, 4};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    list->DrawInstanced(4, 1, 0, 0);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = target;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_RENDER_TARGET;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
    from.pResource = target;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    to.pResource = dst;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256};
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    CHECK(T, SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, fence->GetCompletedValue() >= 1);
    UINT *mapped = nullptr;
    D3D12_RANGE all = {0, 256 * 4};
    dst->Map(0, &all, (void **)&mapped);
    *pixel = mapped[256 / 4 + 1];
    dst->Unmap(0, nullptr);
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)heap, (IUnknown *)dst,
        (IUnknown *)target, (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// Shader model 6.1's pixel shader inputs: SV_ViewID is 0, as no pipeline has
// view instancing here, and SV_Barycentrics and GetAttributeAtVertex, which
// the device does not offer, make no pipeline.
static void test_shader_model_61_inputs(ID3D12Device *device) {
  const char *T = "shader_model_61_inputs";
  UINT pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_viewid_sm61, dxil_ps_viewid_sm61_len,
                        &pixel));
  printf("[INFO] %s: SV_ViewID pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
  CHECK(T, !draw_with_ps(device, T, dxil_ps_barycentrics_sm61,
                         dxil_ps_barycentrics_sm61_len, &pixel));
  CHECK(T, !draw_with_ps(device, T, dxil_ps_attribute_sm61,
                         dxil_ps_attribute_sm61_len, &pixel));
}

int main() {
  ID3D12Device *device = nullptr;
  HRESULT hr = D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0,
                                 __uuidof(ID3D12Device), (void **)&device);
  CHECK("device_create", SUCCEEDED(hr) && device);
  if (!device) {
    printf("[SUMMARY] passed=%d failed=%d (no device, 0x%08x)\n", g_passes,
           g_fails, (unsigned)hr);
    return g_fails;
  }

  test_wave_lane_counts(device);
  test_shader_model_gates(device);
  test_list_default_state(device);
  test_shared_texture(device);
  test_dxil_program_alone(device);
  test_dxil_sm62_raw_buffer(device);
  test_unread_ps_input(device);
  test_denorm_modes(device);
  test_shader_model_61_inputs(device);

  device->Release();
  printf("[SUMMARY] passed=%d failed=%d\n", g_passes, g_fails);
  return g_fails;
}
