#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11.h>
#include <d3d12.h>
#include <dxgi1_4.h>

#include <directx-native/dxn_shared.h>

#include "../../src/dxmt-native/dxmt_native.h"

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstring>
#include <dlfcn.h>
#include <functional>
#include <libproc.h>
#include <new>
#include <random>
#include <string>
#include <signal.h>
#include <spawn.h>
#include <sys/mman.h>
#include <sys/wait.h>
#include <thread>
#include <unistd.h>
#include <vector>

// windows.h and the Objective-C runtime each have a BOOL.
#define BOOL OBJC_BOOL
#include <objc/message.h>
#include <objc/runtime.h>
#undef BOOL

extern char **environ;

#include "shaders_dxbc.h"
#include "shaders_dxil.h"

// GENERIC_ALL, which the native windows.h leaves out.
static const DWORD kGenericAll = 0x10000000;

static int g_fails = 0;
static int g_passes = 0;

// The largest allocation C++ code gets, here and in the library.
static std::atomic<size_t> g_largest_new = SIZE_MAX;

void *operator new(size_t size) {
  void *block = size <= g_largest_new ? malloc(size) : nullptr;
  if (!block)
    throw std::bad_alloc();
  return block;
}
void operator delete(void *block) noexcept { free(block); }
void operator delete(void *block, size_t) noexcept { free(block); }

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
  // Wave operations at Apple GPUs' 32 lanes, which test_wave_ops_compute
  // checks WaveGetLaneCount against.
  CHECK(T, o1.WaveOps);
  CHECK(T, o1.WaveLaneCountMin == 32 && o1.WaveLaneCountMax == 32);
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

// A pipeline with no root signature takes its shader's own; without either there is no pipeline.
static void test_no_root_signature(ID3D12Device *device) {
  const char *T = "no_root_signature";
  D3D12_GRAPHICS_PIPELINE_STATE_DESC gd = {};
  gd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  gd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  gd.SampleMask = UINT_MAX;
  gd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  gd.SampleDesc.Count = 1;
  D3D12_COMPUTE_PIPELINE_STATE_DESC cd = {};
  auto vs = dxil_program_alone(dxil_vs_vertex_id), cs = dxil_program_alone(dxil_cs_bounds_raw_sm62);
  for (bool alone : {false, true}) {
    ID3D12PipelineState *pso = nullptr;
    cd.CS = {dxil_cs_bounds_raw_sm62, dxil_cs_bounds_raw_sm62_len};
    if (alone)
      cd.CS = {cs.data(), cs.size()};
    CHECK(T, SUCCEEDED(device->CreateComputePipelineState(&cd, __uuidof(ID3D12PipelineState), (void **)&pso)) == !alone &&
                 !!pso == !alone);
    if (pso)
      pso->Release();
  }
  ID3D12PipelineState *pso = nullptr;
  gd.VS = {vs.data(), vs.size()};
  CHECK(T, FAILED(device->CreateGraphicsPipelineState(&gd, __uuidof(ID3D12PipelineState), (void **)&pso)) && !pso);

  for (UINT values : {64u, 65u, ~0u}) {
    D3D12_ROOT_PARAMETER param = {};
    param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
    param.Constants.Num32BitValues = values;
    D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param};
    ID3DBlob *blob = nullptr;
    ID3D12RootSignature *rs = nullptr;
    if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
      device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                  (void **)&rs);
      blob->Release();
    }
    CHECK(T, !!rs == (values == 64));
    if (rs)
      rs->Release();
  }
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

// Runs a compute program with one root UAV over `words`, `groups` groups of
// 64 threads or one per 64 words, and reads the words back. False when it
// makes no pipeline, which a program the converter refuses gives.
static bool run_raw_buffer_cs(ID3D12Device *device, const char *T,
                              const unsigned char *code, unsigned length,
                              std::vector<UINT> &words, UINT groups = 0) {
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
    list->Dispatch(groups ? groups : ((UINT)words.size() + 63) / 64, 1, 1);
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

// The views of a table run: an SRV over `in` and a UAV over `out`, raw, of
// `stride` bytes or typed in `format`. With `cbv_bytes`, a CBV of that size
// over `in` takes the SRV's place. With `after`, `out` sits at the start of a
// heap and a buffer of those words right after it, read back into `after`. With
// `counter_bytes`, the UAV's counter is a buffer of that size at
// `counter_offset`, its bytes from and back into `counter_words`; with
// `counter_texture`, a 64x64 R32_UINT texture. `rs` is the root signature's
// container for a program without one.
struct TableViews {
  UINT64 in_first = 0;
  UINT in_view = 0;
  UINT64 out_first = 0;
  UINT out_view = 0;
  UINT stride = 0;
  std::vector<UINT> *after = nullptr;
  DXGI_FORMAT format = DXGI_FORMAT_UNKNOWN;
  UINT cbv_bytes = 0;
  UINT64 counter_bytes = 0;
  bool counter_texture = false;
  UINT64 counter_offset = 0;
  std::vector<UINT> *counter_words = nullptr;
  const unsigned char *rs = nullptr;
  unsigned rs_length = 0;
};

// Runs a compute program whose root signature is its own, a table of the two
// views, and reads `out` back over its whole buffer.
static bool run_table_cs(ID3D12Device *device, const char *T,
                         const unsigned char *code, unsigned length,
                         const std::vector<UINT> &in, std::vector<UINT> &out,
                         const TableViews &views, UINT threads) {
  ID3D12RootSignature *rs = nullptr;
  device->CreateRootSignature(0, views.rs ? views.rs : code,
                              views.rs ? views.rs_length : length,
                              __uuidof(ID3D12RootSignature), (void **)&rs);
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
  auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 bytes, bool uav,
                    D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = bytes;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                   : D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES heap = {type};
    ID3D12Resource *r = nullptr;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, state,
                                    nullptr, __uuidof(ID3D12Resource),
                                    (void **)&r);
    return r;
  };
  const UINT64 in_bytes = in.size() * 4, out_bytes = out.size() * 4;
  const UINT64 after_bytes = views.after ? views.after->size() * 4 : 0;
  ID3D12Resource *src = buffer(D3D12_HEAP_TYPE_UPLOAD, in_bytes, false,
                               D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *init = buffer(D3D12_HEAP_TYPE_UPLOAD, out_bytes + after_bytes,
                                false, D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *back = buffer(D3D12_HEAP_TYPE_READBACK,
                                out_bytes + after_bytes, false,
                                D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12Heap *placed = nullptr;
  ID3D12Resource *dst = nullptr, *next = nullptr;
  if (views.after) {
    D3D12_HEAP_DESC hd = {out_bytes + after_bytes, {D3D12_HEAP_TYPE_DEFAULT}, 0,
                          D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    device->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&placed);
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    bd.Width = out_bytes;
    if (placed)
      device->CreatePlacedResource(placed, 0, &bd,
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                   __uuidof(ID3D12Resource), (void **)&dst);
    bd.Width = after_bytes;
    if (placed)
      device->CreatePlacedResource(placed, out_bytes, &bd,
                                   D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                   __uuidof(ID3D12Resource), (void **)&next);
    CHECK(T, placed && dst && next);
  } else {
    dst = buffer(D3D12_HEAP_TYPE_DEFAULT, out_bytes, true,
                 D3D12_RESOURCE_STATE_COPY_DEST);
  }
  const UINT64 counter_bytes = views.counter_bytes;
  ID3D12Resource *counter = nullptr, *counter_init = nullptr,
                 *counter_back = nullptr;
  if (counter_bytes) {
    counter = buffer(D3D12_HEAP_TYPE_DEFAULT, counter_bytes, true,
                     D3D12_RESOURCE_STATE_COPY_DEST);
    counter_init = buffer(D3D12_HEAP_TYPE_UPLOAD, counter_bytes, false,
                          D3D12_RESOURCE_STATE_GENERIC_READ);
    counter_back = buffer(D3D12_HEAP_TYPE_READBACK, counter_bytes, false,
                          D3D12_RESOURCE_STATE_COPY_DEST);
    CHECK(T, counter && counter_init && counter_back);
  } else if (views.counter_texture) {
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 64;
    td.Height = 64;
    td.DepthOrArraySize = 1;
    td.MipLevels = 1;
    td.Format = DXGI_FORMAT_R32_UINT;
    td.SampleDesc.Count = 1;
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
    D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td,
                                    D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
                                    nullptr, __uuidof(ID3D12Resource),
                                    (void **)&counter);
    CHECK(T, counter);
  }
  ID3D12DescriptorHeap *heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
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
  bool ready = src && init && dst && back && heap && queue && list && fence &&
               (!views.after || next) &&
               (!counter_bytes || (counter && counter_init && counter_back)) &&
               (!views.counter_texture || counter);
  CHECK(T, ready);
  if (ready) {
    void *mapped = nullptr;
    src->Map(0, nullptr, &mapped);
    memcpy(mapped, in.data(), in_bytes);
    src->Unmap(0, nullptr);
    init->Map(0, nullptr, &mapped);
    memcpy(mapped, out.data(), out_bytes);
    if (views.after)
      memcpy((char *)mapped + out_bytes, views.after->data(), after_bytes);
    init->Unmap(0, nullptr);
    if (counter_init) {
      counter_init->Map(0, nullptr, &mapped);
      memcpy(mapped, views.counter_words->data(), counter_bytes);
      counter_init->Unmap(0, nullptr);
    }
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = heap->GetCPUDescriptorHandleForHeapStart();
    UINT step = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const bool raw = !views.stride && views.format == DXGI_FORMAT_UNKNOWN;
    const DXGI_FORMAT format = raw ? DXGI_FORMAT_R32_TYPELESS : views.format;
    D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sd.Format = format;
    sd.Buffer.FirstElement = views.in_first;
    sd.Buffer.NumElements = views.in_view;
    sd.Buffer.StructureByteStride = views.stride;
    sd.Buffer.Flags =
        raw ? D3D12_BUFFER_SRV_FLAG_RAW : D3D12_BUFFER_SRV_FLAG_NONE;
    if (views.cbv_bytes) {
      D3D12_CONSTANT_BUFFER_VIEW_DESC cd = {src->GetGPUVirtualAddress(),
                                            views.cbv_bytes};
      device->CreateConstantBufferView(&cd, cpu);
    } else {
      device->CreateShaderResourceView(src, &sd, cpu);
    }
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = format;
    ud.Buffer.FirstElement = views.out_first;
    ud.Buffer.NumElements = views.out_view;
    ud.Buffer.StructureByteStride = views.stride;
    ud.Buffer.CounterOffsetInBytes = views.counter_offset;
    ud.Buffer.Flags =
        raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
    cpu.ptr += step;
    device->CreateUnorderedAccessView(dst, counter, &ud, cpu);
    list->CopyBufferRegion(dst, 0, init, 0, out_bytes);
    if (next)
      list->CopyBufferRegion(next, 0, init, out_bytes, after_bytes);
    if (counter_init)
      list->CopyBufferRegion(counter, 0, counter_init, 0, counter_bytes);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = dst;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    list->ResourceBarrier(1, &barrier);
    for (ID3D12Resource *also : {next, counter_init ? counter : nullptr})
      if (also) {
        barrier.Transition.pResource = also;
        list->ResourceBarrier(1, &barrier);
        barrier.Transition.pResource = dst;
      }
    list->SetDescriptorHeaps(1, &heap);
    list->SetComputeRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(
        0, heap->GetGPUDescriptorHandleForHeapStart());
    list->Dispatch((threads + 63) / 64, 1, 1);
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(back, 0, dst, 0, out_bytes);
    if (next) {
      barrier.Transition.pResource = next;
      list->ResourceBarrier(1, &barrier);
      list->CopyBufferRegion(back, out_bytes, next, 0, after_bytes);
    }
    if (counter_back) {
      barrier.Transition.pResource = counter;
      list->ResourceBarrier(1, &barrier);
      list->CopyBufferRegion(counter_back, 0, counter, 0, counter_bytes);
    }
    CHECK(T, SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, fence->GetCompletedValue() >= 1);
    D3D12_RANGE all = {0, (SIZE_T)(out_bytes + after_bytes)};
    back->Map(0, &all, &mapped);
    memcpy(out.data(), mapped, out_bytes);
    if (views.after)
      memcpy(views.after->data(), (char *)mapped + out_bytes, after_bytes);
    back->Unmap(0, nullptr);
    if (counter_back) {
      D3D12_RANGE whole = {0, (SIZE_T)counter_bytes};
      counter_back->Map(0, &whole, &mapped);
      memcpy(views.counter_words->data(), mapped, counter_bytes);
      counter_back->Unmap(0, nullptr);
    }
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)heap, (IUnknown *)back,
        (IUnknown *)next, (IUnknown *)dst, (IUnknown *)placed,
        (IUnknown *)counter, (IUnknown *)counter_init,
        (IUnknown *)counter_back,
        (IUnknown *)init, (IUnknown *)src, (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// Shader model 6.2's raw, structured and atomic buffer access through table
// views shorter than their buffers, for 128 threads: inside the views each
// word changes as the program says, a load past the SRV's end gives 0, and
// nothing past the UAV's end changes.
static void test_dxil_sm62_buffer_bounds(ID3D12Device *device) {
  const char *T = "dxil_sm62_buffer_bounds";
  const UINT kFill = 0xA5A5A5A5;
  std::vector<UINT> in(128), out(128, kFill);
  for (UINT i = 0; i < 128; i++)
    in[i] = i + 1;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_raw_sm62,
                        dxil_cs_bounds_raw_sm62_len, in, out, {0, 32, 0, 64},
                        128));
  UINT wrong = 0;
  for (UINT i = 0; i < 128; i++) {
    UINT want = i < 32 ? i + 1 + 1000 : i < 64 ? 1000 : kFill;
    wrong += out[i] != want;
  }
  printf("[INFO] %s: raw, %u of 128 words wrong, word 64 0x%08x\n", T, wrong,
         out[64]);
  CHECK(T, wrong == 0);

  // 128 float3 of 12 bytes; the SRV holds 32, the UAV 64.
  std::vector<UINT> fin(128 * 3), fout(128 * 3, kFill);
  for (UINT i = 0; i < 128 * 3; i++) {
    float v = (float)i;
    memcpy(&fin[i], &v, 4);
  }
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_structured_sm62,
                        dxil_cs_bounds_structured_sm62_len, fin, fout,
                        {0, 32, 0, 64, 12}, 128));
  wrong = 0;
  for (UINT i = 0; i < 128; i++)
    for (UINT c = 0; c < 3; c++) {
      float got;
      memcpy(&got, &fout[i * 3 + c], 4);
      float add = 1000.0f * (c + 1);
      if (i < 32)
        wrong += got != (float)(i * 3 + c) + add;
      else if (i < 64)
        wrong += got != add;
      else
        wrong += fout[i * 3 + c] != kFill;
    }
  printf("[INFO] %s: structured, %u of 384 words wrong\n", T, wrong);
  CHECK(T, wrong == 0);

  std::vector<UINT> aout(128);
  for (UINT i = 0; i < 128; i++)
    aout[i] = i;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_atomic_sm62,
                        dxil_cs_bounds_atomic_sm62_len, in, aout,
                        {0, 32, 0, 64}, 128));
  wrong = 0;
  for (UINT i = 0; i < 128; i++)
    wrong += aout[i] != (i < 64 ? i + 2000 : i);
  printf("[INFO] %s: atomic, %u of 128 words wrong, word 64 0x%08x\n", T,
         wrong, aout[64]);
  CHECK(T, wrong == 0);

  // Four words a thread: the SRV ends two words into thread 8's, the UAV two
  // words into thread 16's.
  std::vector<UINT> out4(128, kFill);
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_raw4_sm62,
                        dxil_cs_bounds_raw4_sm62_len, in, out4,
                        {0, 34, 0, 66}, 32));
  wrong = 0;
  for (UINT i = 0; i < 128; i++)
    wrong += out4[i] != (i < 34 ? i + 1 + 1000 : i < 66 ? 1000 : kFill);
  printf("[INFO] %s: raw4, %u of 128 words wrong, word 66 0x%08x\n", T,
         wrong, out4[66]);
  CHECK(T, wrong == 0);
}

// Buffer views as the device makes them: a view with a first element starts
// there, one that starts past its buffer's end, even by a first element whose
// byte offset is past 32 bits, reads 0 and takes no writes, and one longer than
// its buffer stops at the buffer's end, leaving the buffer placed after it.
static void test_buffer_views_within_their_buffer(ID3D12Device *device) {
  const char *T = "buffer_views_within_their_buffer";
  const UINT kFill = 0xA5A5A5A5;
  std::vector<UINT> in(128), out(128, kFill);
  for (UINT i = 0; i < 128; i++)
    in[i] = i + 1;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_raw_sm62,
                        dxil_cs_bounds_raw_sm62_len, in, out, {16, 16, 32, 32},
                        128));
  UINT wrong = 0;
  for (UINT i = 0; i < 128; i++)
    wrong += out[i] != (i < 32    ? kFill
                        : i < 48 ? (i - 32) + 16 + 1 + 1000
                        : i < 64 ? 1000
                                 : kFill);
  printf("[INFO] %s: first elements, %u of 128 words wrong\n", T, wrong);
  CHECK(T, wrong == 0);

  std::fill(out.begin(), out.end(), kFill);
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_raw_sm62,
                        dxil_cs_bounds_raw_sm62_len, in, out,
                        {1ull << 30, 64, 1ull << 30, 64}, 128));
  wrong = 0;
  for (UINT i = 0; i < 128; i++)
    wrong += out[i] != kFill;
  printf("[INFO] %s: past the end, %u of 128 words written\n", T, wrong);
  CHECK(T, wrong == 0);

  // 64 KiB each, the placement alignment, so the second follows the first.
  const UINT kWords = 16384;
  std::vector<UINT> big_in(kWords), big_out(kWords, kFill), after(kWords, kFill);
  for (UINT i = 0; i < kWords; i++)
    big_in[i] = i;
  TableViews longer = {0, 2 * kWords, 0, 2 * kWords};
  longer.after = &after;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_raw_sm62,
                        dxil_cs_bounds_raw_sm62_len, big_in, big_out, longer,
                        2 * kWords));
  wrong = 0;
  for (UINT i = 0; i < kWords; i++)
    wrong += big_out[i] != i + 1000;
  UINT changed = 0;
  for (UINT i = 0; i < kWords; i++)
    changed += after[i] != kFill;
  printf("[INFO] %s: longer, %u of %u words wrong, %u words after changed\n",
         T, wrong, kWords, changed);
  CHECK(T, wrong == 0);
  CHECK(T, changed == 0);

  // The same through R32_UINT typed views.
  std::fill(out.begin(), out.end(), kFill);
  TableViews typed = {16, 16, 32, 32};
  typed.format = DXGI_FORMAT_R32_UINT;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_typed_sm62,
                        dxil_cs_bounds_typed_sm62_len, in, out, typed, 128));
  wrong = 0;
  for (UINT i = 0; i < 128; i++)
    wrong += out[i] != (i < 32    ? kFill
                        : i < 48 ? (i - 32) + 16 + 1 + 1000
                        : i < 64 ? 1000
                                 : kFill);
  printf("[INFO] %s: typed first elements, %u of 128 words wrong\n", T, wrong);
  CHECK(T, wrong == 0);

  std::fill(big_out.begin(), big_out.end(), kFill);
  std::fill(after.begin(), after.end(), kFill);
  TableViews typed_longer = {0, 2 * kWords, 0, 2 * kWords};
  typed_longer.format = DXGI_FORMAT_R32_UINT;
  typed_longer.after = &after;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_typed_sm62,
                        dxil_cs_bounds_typed_sm62_len, big_in, big_out,
                        typed_longer, 2 * kWords));
  wrong = 0;
  for (UINT i = 0; i < kWords; i++)
    wrong += big_out[i] != i + 1000;
  changed = 0;
  for (UINT i = 0; i < kWords; i++)
    changed += after[i] != kFill;
  printf("[INFO] %s: typed longer, %u of %u words wrong, %u words after "
         "changed\n",
         T, wrong, kWords, changed);
  CHECK(T, wrong == 0);
  CHECK(T, changed == 0);

  // float3 structured views twice as long as their buffers of 16384 elements,
  // 192 KiB, a multiple of the placement alignment.
  std::vector<UINT> fin(3 * kWords), fout(3 * kWords, kFill);
  for (UINT i = 0; i < 3 * kWords; i++) {
    float v = (float)i;
    memcpy(&fin[i], &v, 4);
  }
  std::fill(after.begin(), after.end(), kFill);
  TableViews structured_longer = {0, 2 * kWords, 0, 2 * kWords, 12};
  structured_longer.after = &after;
  CHECK(T, run_table_cs(device, T, dxil_cs_bounds_structured_sm62,
                        dxil_cs_bounds_structured_sm62_len, fin, fout,
                        structured_longer, 2 * kWords));
  wrong = 0;
  for (UINT i = 0; i < 3 * kWords; i++) {
    float got;
    memcpy(&got, &fout[i], 4);
    wrong += got != (float)i + 1000.0f * (i % 3 + 1);
  }
  changed = 0;
  for (UINT i = 0; i < kWords; i++)
    changed += after[i] != kFill;
  printf("[INFO] %s: structured longer, %u of %u words wrong, %u words after "
         "changed\n",
         T, wrong, 3 * kWords, changed);
  CHECK(T, wrong == 0);
  CHECK(T, changed == 0);
}

// A structured UAV's counter as the device takes it: one in a buffer, on the
// 4096-byte placement alignment and with 4 bytes inside the buffer, counts the
// 64 threads there; one that is not a buffer, not on the alignment or not 4
// bytes inside, even by an offset that wraps, is left out, and its buffer is
// not written.
// A counter is taken only from a buffer, on D3D12_UAV_COUNTER_PLACEMENT_ALIGNMENT
// with 4 bytes inside it. Any other is left out, as a view without one: its
// buffer is not written and every IncrementCounter gives 0, which a program
// from DXC and one from fxc's DXBC both store as 1.
static void test_uav_counters(ID3D12Device *device) {
  const char *T = "uav_counters";
  const UINT kStart = 0x10000;
  struct {
    const char *name;
    UINT64 bytes;
    UINT64 offset;
    bool texture;
    bool counts;
  } cases[] = {
      {"inside", 8192, 4096, false, true},
      {"none", 0, 0, false, false},
      {"wrapping", 8192, ~0ull - 3, false, false},
      {"aligned past the end", 8192, ~0ull - 4095, false, false},
      {"two bytes inside", 4096 + 2, 4096, false, false},
      {"width less two", 8192, 8192 - 2, false, false},
      {"misaligned", 8192, 4, false, false},
      {"a texture", 0, 0, true, false},
  };
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
  } programs[] = {
      {"DXIL", dxil_cs_bounds_counter_sm62, dxil_cs_bounds_counter_sm62_len},
      {"DXBC", dxbc_cs_dxbc_counter_sm51, dxbc_cs_dxbc_counter_sm51_len},
  };
  for (auto &p : programs)
    for (auto &c : cases) {
      std::vector<UINT> in(64), out(64, 0xA5A5A5A5);
      std::vector<UINT> words((c.bytes + 3) / 4, kStart);
      TableViews views = {0, 64, 0, 64, 4};
      views.counter_bytes = c.bytes;
      views.counter_texture = c.texture;
      views.counter_offset = c.offset;
      views.counter_words = &words;
      CHECK(T, run_table_cs(device, T, p.code, p.length, in, out, views, 64));
      UINT changed = 0;
      for (UINT i = 0; i < words.size(); i++)
        changed += words[i] != (c.counts && i == c.offset / 4 ? kStart + 64
                                                              : kStart);
      std::vector<UINT> sorted = out;
      std::sort(sorted.begin(), sorted.end());
      bool counted = true, zero = true;
      for (UINT i = 0; i < 64; i++) {
        counted = counted && sorted[i] == kStart + 1 + i;
        zero = zero && out[i] == 1;
      }
      printf("[INFO] %s: %s, %s, %u words of the buffer not as expected, "
             "threads %s\n",
             T, p.name, c.name, changed,
             counted ? "took its counts" : zero ? "got 0" : "got other counts");
      CHECK(T, changed == 0);
      CHECK(T, c.counts ? counted : zero);
    }
}

// A table CBV reads up to its SizeInBytes, 16 of the buffer's 64 rows: a row
// past it reads 0, through cbufferLoadLegacy as DXC emits it, through
// cbufferLoad, which DXIL allows too, and through fxc's DXBC, which reads rows
// 2 and 40 at constant indices after the 64 at the thread's.
static void test_cbv_within_its_size(ID3D12Device *device) {
  const char *T = "cbv_within_its_size";
  std::vector<UINT> in(256);
  for (UINT i = 0; i < 256; i++)
    in[i] = i + 1;
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
    UINT words;
  } programs[] = {
      {"cbufferLoadLegacy", dxil_cs_bounds_cbv_sm62,
       dxil_cs_bounds_cbv_sm62_len, 256},
      {"cbufferLoad", dxil_cs_crafted_cbuffer_load,
       dxil_cs_crafted_cbuffer_load_len, 256},
      {"DXBC", dxbc_cs_dxbc_cbv_sm51, dxbc_cs_dxbc_cbv_sm51_len, 264},
  };
  for (auto &p : programs) {
    std::vector<UINT> out(p.words, 0xA5A5A5A5), expected(p.words);
    for (UINT i = 0; i < 256; i++)
      expected[i] = i < 64 ? in[i] + 1000 : 1000;
    for (UINT i = 256; i < p.words; i++) {
      UINT row = i < 260 ? 2 : 40, word = row * 4 + i % 4;
      expected[i] = row < 16 ? in[word] + 2000 : 2000;
    }
    TableViews views = {0, 0, 0, p.words};
    views.cbv_bytes = 256;
    if (p.code == dxil_cs_crafted_cbuffer_load) {
      views.rs = dxil_cs_bounds_cbv_sm62;
      views.rs_length = dxil_cs_bounds_cbv_sm62_len;
    }
    CHECK(T, run_table_cs(device, T, p.code, p.length, in, out, views, 64));
    UINT wrong = 0;
    for (UINT i = 0; i < p.words; i++)
      wrong += out[i] != expected[i];
    printf("[INFO] %s: %s, %u of %u words wrong, word 64 %u\n", T, p.name,
           wrong, p.words, out[64]);
    CHECK(T, wrong == 0);
  }
}

// What DXMT logs, which goes to stderr, while `run` runs.
template <typename F> static std::string logged_while(F run) {
  fflush(stderr);
  FILE *log = tmpfile();
  int saved = dup(2);
  if (!log || saved < 0) {
    run();
    return "";
  }
  dup2(fileno(log), 2);
  run();
  fflush(stderr);
  dup2(saved, 2);
  close(saved);
  std::string text;
  rewind(log);
  char chunk[4096];
  size_t n;
  while ((n = fread(chunk, 1, sizeof chunk, log)) > 0)
    text.append(chunk, n);
  fclose(log);
  return text;
}

// Programs written by hand from cs_raw_sm62 whose dx.op declarations or entry
// points are not DXIL's: the converter refuses each with the reason, and the
// unchanged one runs.
static void test_dxil_crafted_declarations(ID3D12Device *device) {
  const char *T = "dxil_crafted_declarations";
  std::vector<UINT> words(256);
  for (UINT i = 0; i < words.size(); i++)
    words[i] = i;
  CHECK(T, run_raw_buffer_cs(device, T, dxil_cs_crafted_control,
                             dxil_cs_crafted_control_len, words));
  UINT wrong = 0;
  for (UINT i = 0; i < words.size(); i++)
    wrong += words[i] != i * 3 + 1;
  CHECK(T, wrong == 0);
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
    const char *reason;
    bool cbv;
  } crafted[] = {
      {"short handle", dxil_cs_crafted_short_handle,
       dxil_cs_crafted_short_handle_len, "dxil op 57 with 1 operands, not 5"},
      {"float index", dxil_cs_crafted_float_index,
       dxil_cs_crafted_float_index_len,
       "dxil op 140 with the wrong type of operand 2"},
      {"mixed store", dxil_cs_crafted_mixed_store,
       dxil_cs_crafted_mixed_store_len,
       "dxil op 140 with the wrong type of operand 5"},
      {"byte cbuffer", dxil_cs_crafted_byte_cbuffer,
       dxil_cs_crafted_byte_cbuffer_len,
       "dxil op 59 with an overload DXIL does not allow", true},
      {"no thread group", dxil_cs_crafted_no_threads,
       dxil_cs_crafted_no_threads_len,
       "a compute shader without a thread group"},
      {"no body", dxil_cs_crafted_no_body, dxil_cs_crafted_no_body_len,
       "an entry point without a body"},
      {"null signature element", dxil_cs_crafted_null_element,
       dxil_cs_crafted_null_element_len, "slice requires tuple metadata"},
      {"fp128", dxil_cs_crafted_fp128, dxil_cs_crafted_fp128_len,
       "a type or a constant that DXIL doesn't"},
      {"long vector", dxil_cs_crafted_long_vector,
       dxil_cs_crafted_long_vector_len,
       "a type or a constant that DXIL doesn't"},
      {"deep type", dxil_cs_crafted_deep_type, dxil_cs_crafted_deep_type_len,
       "a type or a constant that DXIL doesn't"},
      {"long array", dxil_cs_crafted_long_array,
       dxil_cs_crafted_long_array_len,
       "a type or a constant that DXIL doesn't"},
      {"array of empty structs", dxil_cs_crafted_empty_structs,
       dxil_cs_crafted_empty_structs_len,
       "a type or a constant that DXIL doesn't"},
      {"struct that holds itself", dxil_cs_crafted_cyclic_type,
       dxil_cs_crafted_cyclic_type_len,
       "a type or a constant that DXIL doesn't"},
      {"huge group memory", dxil_cs_crafted_huge_group_memory,
       dxil_cs_crafted_huge_group_memory_len,
       "a type or a constant that DXIL doesn't"},
      {"sync scope", dxil_cs_crafted_sync_scope, dxil_cs_crafted_sync_scope_len,
       "atomicrmw with a named sync scope"},
      {"domain location", dxil_cs_crafted_domain_location,
       dxil_cs_crafted_domain_location_len,
       "domainLocation outside a domain shader"},
      {"emit stream", dxil_cs_crafted_emit_stream,
       dxil_cs_crafted_emit_stream_len, "a stream outside a geometry shader"},
  };
  for (auto &c : crafted) {
    std::vector<UINT> w(256, 7);
    TableViews views = {0, 0, 0, 256};
    views.cbv_bytes = 256;
    views.rs = dxil_cs_bounds_cbv_sm62;
    views.rs_length = dxil_cs_bounds_cbv_sm62_len;
    bool made = true;
    std::string log = logged_while([&] {
      made = c.cbv ? run_table_cs(device, T, c.code, c.length, w, w, views, 64)
                   : run_raw_buffer_cs(device, T, c.code, c.length, w);
    });
    bool for_its_reason = log.find(c.reason) != std::string::npos;
    printf("[INFO] %s: %s %s\n", T, c.name,
           made             ? "made a pipeline"
           : for_its_reason ? "refused for its reason"
                            : "refused for another reason");
    CHECK(T, !made);
    CHECK(T, for_its_reason);
  }
}

// The value of each arithmetic operation, against D3D's. Floats may be off by
// as much as Metal's fast math is.
static void test_dxil_operations(ID3D12Device *device) {
  const char *T = "dxil_operations";
  struct {
    const char *name;
    UINT operands[8], expected[2];
    bool is_float;
  } rows[] = {
      {"FAbs", {0xc0200000}, {0x40200000}, true},
      {"Saturate", {0x3fe00000}, {0x3f800000}, true},
      {"Saturate", {0xbf000000}, {0}, true},
      {"Cos", {0x3f800000}, {0x3f0a5140}, true},
      {"Sin", {0x3f800000}, {0x3f576aa4}, true},
      {"Tan", {0x3f800000}, {0x3fc75923}, true},
      {"Acos", {0x3f000000}, {0x3f860a92}, true},
      {"Asin", {0x3f000000}, {0x3f060a92}, true},
      {"Atan", {0x3f000000}, {0x3eed6338}, true},
      {"Hcos", {0x3fc00000}, {0x40168de1}, true},
      {"Hsin", {0x3fc00000}, {0x4008461d}, true},
      {"Htan", {0x3f000000}, {0x3eec9a9f}, true},
      {"Exp", {0x40600000}, {0x413504f3}, true},
      {"Frc", {0xbfa00000}, {0x3f400000}, true},
      {"Log", {0x41200000}, {0x40549a78}, true},
      {"Sqrt", {0x40000000}, {0x3fb504f3}, true},
      {"Rsqrt", {0x40e00000}, {0x3ec1848f}, true},
      {"Round_ne", {0x40200000}, {0x40000000}, true},
      {"Round_ne", {0xc0300000}, {0xc0400000}, true},
      {"Round_ni", {0x40300000}, {0x40000000}, true},
      {"Round_ni", {0xc0100000}, {0xc0400000}, true},
      {"Round_pi", {0x40100000}, {0x40400000}, true},
      {"Round_pi", {0xc0300000}, {0xc0000000}, true},
      {"Round_z", {0x40300000}, {0x40000000}, true},
      {"Round_z", {0xc0300000}, {0xc0000000}, true},
      {"Bfrev", {0x12345678}, {0x1e6a2c48}, false},
      {"Countbits", {0xf0f01}, {9}, false},
      {"FirstbitLo", {0x50000}, {0x10}, false},
      {"FirstbitLo", {0}, {0xffffffff}, false},
      {"FirstbitHi", {0x50000}, {0xd}, false},
      {"FirstbitHi", {0}, {0xffffffff}, false},
      {"FirstbitSHi", {0xfffaffff}, {0xd}, false},
      {"FirstbitSHi", {0x50000}, {0xd}, false},
      {"FirstbitSHi", {0xffffffff}, {0xffffffff}, false},
      {"FMax", {0x40000000, 0xc0400000}, {0x40000000}, true},
      {"FMin", {0x40000000, 0xc0400000}, {0xc0400000}, true},
      {"IMax", {2, 0xfffffffd}, {2}, false},
      {"IMin", {2, 0xfffffffd}, {0xfffffffd}, false},
      {"UMax", {2, 0xfffffffd}, {0xfffffffd}, false},
      {"UMin", {2, 0xfffffffd}, {2}, false},
      {"IMul", {0xfffffffd, 0x40000000}, {0xffffffff, 0x40000000}, false},
      {"UMul", {0xfffffffd, 0x40000000}, {0x3fffffff, 0x40000000}, false},
      {"UDiv", {0x64, 7}, {0xe, 2}, false},
      {"UDiv", {0x64, 0}, {0xffffffff, 0xffffffff}, false},
      {"UAddc", {0xffffffff, 2}, {1, 1}, false},
      {"UAddc", {1, 2}, {3, 0}, false},
      {"USubb", {1, 2}, {0xffffffff, 1}, false},
      {"USubb", {2, 1}, {1, 0}, false},
      {"FMad", {0x40000000, 0x40400000, 0x40800000}, {0x41200000}, true},
      {"IMad", {0xfffffffe, 3, 4}, {0xfffffffe}, false},
      {"UMad", {5, 6, 7}, {0x25}, false},
      {"Msad", {0x30201, 0x5030406, 0xa}, {0x11}, false},
      {"Ibfe", {4, 8, 0xf00}, {0xffffffff}, false},
      {"Ibfe", {8, 0x1c, 0xa0000000}, {0xfffffffa}, false},
      {"Ibfe", {0, 8, 0xf00}, {0}, false},
      {"Ubfe", {4, 8, 0xf00}, {0xf}, false},
      {"Ubfe", {8, 0x1c, 0xa0000000}, {0xa}, false},
      {"Ubfe", {0, 8, 0xf00}, {0}, false},
      {"Bfi", {8, 4, 0xab, 0xffffffff}, {0xfffffabf}, false},
      {"Dot2", {0x3f800000, 0x40000000, 0x40a00000, 0x40c00000}, {0x41880000}, true},
      {"Dot3", {0x3f800000, 0x40000000, 0x40400000, 0x40a00000, 0x40c00000, 0x40e00000}, {0x42180000}, true},
      {"Dot4", {0x3f800000, 0x40000000, 0x40400000, 0x40800000, 0x40a00000, 0x40c00000, 0x40e00000, 0x41000000}, {0x428c0000}, true},
      {"IsNaN", {0x7fc00000}, {1}, false},
      {"IsNaN", {0x7f800000}, {0}, false},
      {"IsInf", {0xff800000}, {1}, false},
      {"IsInf", {0x7fc00000}, {0}, false},
      {"IsFinite", {0x3f800000}, {1}, false},
      {"IsFinite", {0x7f800000}, {0}, false},
      {"IsFinite", {0x7fc00000}, {0}, false},
      {"IsNormal", {0x3f800000}, {1}, false},
      {"IsNormal", {0x400000}, {0}, false},
      {"IsNormal", {0x7f800000}, {0}, false},
      {"IsNaN half", {0x7e00}, {1}, false},
      {"IsNaN half", {0x7c00}, {0}, false},
      {"IsInf half", {0xfc00}, {1}, false},
      {"IsInf half", {0x7e00}, {0}, false},
      {"IsFinite half", {0x3c00}, {1}, false},
      {"IsFinite half", {0x7c00}, {0}, false},
      {"IsNormal half", {0x3c00}, {1}, false},
      {"IsNormal half", {0x200}, {0}, false},
      {"IsNormal half", {0x7c00}, {0}, false},
      {"BitcastI32toF32", {0x3fc00000}, {0x3fc00000}, true},
      {"BitcastF32toI32", {0x3fc00000}, {0x3fc00000}, true},
      {"LegacyF32ToF16", {0x3fc00000}, {0x3e00}, false},
      {"LegacyF16ToF32", {0x3e00}, {0x3fc00000}, true},
  };
  std::vector<UINT> words(std::size(rows) * 8);
  for (size_t i = 0; i < std::size(rows); i++)
    memcpy(&words[i * 8], rows[i].operands, sizeof(rows[i].operands));
  CHECK(T, run_raw_buffer_cs(device, T, dxil_cs_crafted_operations,
                             dxil_cs_crafted_operations_len, words, 1));
  for (size_t i = 0; i < std::size(rows); i++) {
    const UINT *got = &words[i * 8], *expected = rows[i].expected;
    bool right = got[0] == expected[0] && got[1] == expected[1];
    if (rows[i].is_float) {
      float a, b;
      memcpy(&a, &got[0], 4);
      memcpy(&b, &expected[0], 4);
      right = fabsf(a - b) <= 1e-4f * std::max(1.0f, fabsf(b));
    }
    if (!right)
      printf("[INFO] %s: row %zu, %s: 0x%x 0x%x, not 0x%x 0x%x\n", T, i,
             rows[i].name, got[0], got[1], expected[0], expected[1]);
    CHECK(T, right);
  }
}

// A structure of minimum precision values, each in 32 bits of its buffer.
static void test_min_precision_store(ID3D12Device *device) {
  const char *T = "min_precision_store";
  // 1.5, 2.5, -7 and 9, and what the program makes of them
  std::vector<UINT> words = {0x3fc00000, 0x40200000, (UINT)-7, 9, 0, 0, 0, 0};
  const UINT expected[4] = {0x40400000, 0x40200000, (UINT)-21, 45};
  CHECK(T, run_raw_buffer_cs(device, T, dxil_cs_min_precision_sm60,
                             dxil_cs_min_precision_sm60_len, words, 1));
  for (int i = 0; i < 4; i++) {
    if (words[4 + i] != expected[i])
      printf("[INFO] %s: member %d is 0x%x\n", T, i, words[4 + i]);
    CHECK(T, words[4 + i] == expected[i]);
  }
}

// Shader model 6.2's 32-bit denormal modes, the smallest normal float halved.
// Each makes a pipeline, as 6.2 has no capability bit for them, and each runs
// with the GPU's own handling: Metal may flush denormals and has no control
// for it. "ftz" must give 0 on a GPU that flushes, which "preserve" shows; a
// GPU that keeps them keeps them for "ftz" too, which the test reports.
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
  UINT results[3] = {};
  for (int i = 0; i < 3; i++) {
    std::vector<UINT> words(64);
    words[0] = 0x00800000;
    bool made = run_raw_buffer_cs(device, T, programs[i].code,
                                  programs[i].length, words);
    results[i] = words[1];
    printf("[INFO] %s: %s made %d, 0x00800000 * 0.5 = 0x%08x\n", T,
           programs[i].mode, made, made ? words[1] : 0);
    CHECK(T, made);
    CHECK(T, words[1] == 0 || words[1] == 0x00400000);
  }
  bool flushes = results[1] == 0;
  printf("[INFO] %s: this GPU %s 32-bit denormals\n", T,
         flushes ? "flushes" : "keeps");
  if (flushes)
    CHECK(T, results[2] == 0);
}

// What a thread of cs_wave_sm60.hlsl writes, reckoned on the CPU over the
// lanes of its 32-lane wave that run the same call as it: slot and word, with
// no word for a lane read that the lanes left inactive.
struct WaveSlot {
  UINT slot;
  UINT word;
};

static UINT wave_wide_lo(UINT a) { return a * 2654435761u; }

static uint64_t wave_wide(UINT a) {
  return ((uint64_t)a << 32) | wave_wide_lo(a);
}

static UINT wave_f32(float f) {
  UINT u;
  memcpy(&u, &f, 4);
  return u;
}

static float wave_pow2(UINT a) {
  return (a & 3) == 0 ? 0.5f : (a & 3) == 2 ? 2.0f : 1.0f;
}

static std::vector<WaveSlot> wave_expected(const char *program, UINT i,
                                           const UINT (&lane_a)[32],
                                           UINT active) {
  std::vector<WaveSlot> out;
  auto put = [&](UINT slot, UINT word) { out.push_back({slot, word}); };
  auto put64 = [&](UINT slot, uint64_t value) {
    put(slot, (UINT)value);
    put(slot + 1, (UINT)(value >> 32));
  };
  const UINT lane = i % 32;
  const UINT first = __builtin_ctz(active);
  const UINT highest = 31 - __builtin_clz(active);
  const UINT below = active & ((1u << lane) - 1);
  const bool even_wave = (i / 32) % 2 == 0;
  auto lanes = [&](auto f) {
    for (UINT l = 0; l < 32; l++)
      if (active & (1u << l))
        f(l, lane_a[l]);
  };
  auto count = [&](UINT mask, auto pred) {
    UINT n = 0;
    for (UINT l = 0; l < 32; l++)
      n += (mask & (1u << l)) && pred(lane_a[l]);
    return n;
  };
  auto ballot = [&](auto pred) {
    UINT bits = 0;
    lanes([&](UINT l, UINT v) { bits |= pred(v) ? 1u << l : 0; });
    return bits;
  };
  auto equal = [&](auto value) {
    bool same = true;
    lanes([&](UINT, UINT v) { same &= value(v) == value(lane_a[first]); });
    return same ? 1u : 0u;
  };
  auto even_equal = [&](UINT v) { return even_wave ? 5u : v & 1; };

  if (!strcmp(program, "vote")) {
    put(0, lane);
    put(1, 32);
    put(2, lane == first);
    put(3, ballot([](UINT v) { return (v & 2) != 0; }) != 0);
    put(4, ballot([](UINT v) { return (v & 4) != 0; }) == active);
    put(5, ballot([](UINT v) { return (v & 8) != 0; }));
    put(6, 0);
    put(7, 0);
    put(8, 0);
    put(9, count(active, [](UINT v) { return (v & 16) != 0; }));
    put(10, count(below, [](UINT v) { return (v & 32) != 0; }));
  } else if (!strcmp(program, "read")) {
    UINT f = lane_a[first], h = lane_a[highest];
    put(0, f);
    put(1, wave_f32(float(f & 0xffff)));
    put(2, h);
    put(3, wave_f32(float(h >> 16)));
    put(4, (f & 64) != 0);
    put64(5, wave_wide(f));
    put64(7, wave_wide(h));
    put(9, (h & 128) != 0);
  } else if (!strcmp(program, "reduce")) {
    UINT sum = 0, sum_s = 0, sum_low = 0, product = 1, and_ = ~0u, or_ = 0,
         xor_ = 0;
    float product_f = 1;
    int min_s = INT32_MAX, max_s = INT32_MIN;
    UINT min_u = UINT32_MAX, max_u = 0;
    float min_f = INFINITY, max_f = -INFINITY;
    uint64_t sum64 = 0, product64 = 1, and64 = ~0ull, or64 = 0, xor64 = 0,
             min64 = UINT64_MAX, max64 = 0;
    int64_t min64s = INT64_MAX, max64s = INT64_MIN;
    lanes([&](UINT, UINT v) {
      int s = (int)v;
      sum += v;
      sum_s += (UINT)(s >> 8);
      sum_low += v & 0xff;
      product *= v | 1;
      product_f *= wave_pow2(v);
      min_s = std::min(min_s, s);
      max_s = std::max(max_s, s);
      min_u = std::min(min_u, v);
      max_u = std::max(max_u, v);
      min_f = std::min(min_f, float(s >> 8));
      max_f = std::max(max_f, float(s >> 8));
      and_ &= v;
      or_ |= v;
      xor_ ^= v;
      uint64_t w = wave_wide(v);
      sum64 += w;
      product64 *= w | 1;
      and64 &= w;
      or64 |= w;
      xor64 ^= w;
      min64 = std::min(min64, w);
      max64 = std::max(max64, w);
      min64s = std::min(min64s, (int64_t)w);
      max64s = std::max(max64s, (int64_t)w);
    });
    put(0, sum);
    put(1, sum_s);
    put(2, wave_f32(float(sum_low)));
    put(3, product);
    put(4, wave_f32(product_f));
    put(5, (UINT)min_s);
    put(6, min_u);
    put(7, (UINT)max_s);
    put(8, max_u);
    put(9, wave_f32(min_f));
    put(10, wave_f32(max_f));
    put(11, and_);
    put(12, or_);
    put(13, xor_);
    put(14, count(active, [](UINT v) { return (v & 1) != 0; }));
    put(15, equal(even_equal));
    put(16, equal(even_equal));
    put64(17, sum64);
    put64(19, (uint64_t)min64s);
    put64(21, max64);
    put64(23, and64);
    put64(25, or64);
    put64(27, xor64);
    put64(29, product64);
    put(31, equal([&](UINT v) { return wave_wide(even_equal(v)); }));
    put64(32, min64);
    put64(34, (uint64_t)max64s);
    put(36, equal([](UINT v) { return (v & 0xff) == 0; }));
  } else if (!strcmp(program, "prefix")) {
    UINT sum = 0, sum_low = 0, product = 1, sum_s = 0;
    float product_f = 1;
    uint64_t sum64 = 0, product64 = 1;
    for (UINT l = 0; l < lane; l++) {
      if (!(active & (1u << l)))
        continue;
      UINT v = lane_a[l];
      sum += v;
      sum_low += v & 0xff;
      product *= v | 1;
      product_f *= wave_pow2(v);
      sum64 += wave_wide(v);
      product64 *= wave_wide(v) | 1;
      sum_s += (UINT)((int)v >> 4);
    }
    put(0, sum);
    put(1, wave_f32(float(sum_low)));
    put(2, product);
    put(3, wave_f32(product_f));
    put(4, count(below, [](UINT v) { return (v & 1) != 0; }));
    put64(5, sum64);
    put64(7, product64);
    put(9, sum_s);
  } else if (!strcmp(program, "quad")) {
    auto from = [&](UINT l) { return (active & (1u << l)) != 0; };
    UINT base = lane & ~3u;
    if (from(lane ^ 1)) {
      put(0, lane_a[lane ^ 1]);
      put64(5, wave_wide(lane_a[lane ^ 1]));
    }
    if (from(lane ^ 2)) {
      put(1, lane_a[lane ^ 2]);
      put(7, wave_f32(float(lane_a[lane ^ 2] & 0xffff)));
    }
    if (from(lane ^ 3))
      put(2, lane_a[lane ^ 3]);
    if (from(base))
      put(3, lane_a[base]);
    if (from(base + 3))
      put(4, lane_a[base + 3]);
    if (from(base + 2))
      put(8, lane_a[base + 2] & 1);
  } else if (!strcmp(program, "small")) {
    UINT sum = 0, prefix = 0, max_h = 0;
    int max_s = INT32_MIN, min_s = INT32_MAX;
    lanes([&](UINT l, UINT v) {
      int s = (int)(v & 0xff) - 128;
      sum += v & 0xff;
      max_s = std::max(max_s, s);
      min_s = std::min(min_s, s);
      max_h = std::max(max_h, v & 0xff);
      if (l < lane)
        prefix += v & 7;
    });
    put(0, sum);
    put(1, (UINT)max_s);
    put(2, (UINT)min_s);
    put(3, lane_a[first] & 0xff);
    put(4, prefix);
    if (active & (1u << (lane ^ 1)))
      put(5, lane_a[lane ^ 1] & 0xff);
    put(6, equal(even_equal));
    put(7, max_h);
    if (active & 2)
      put(8, lane_a[1] & 0xff);
  } else if (!strcmp(program, "range")) {
    const UINT base = lane & ~3u;
    const UINT from[4] = {(lane + 2) % 32, (lane + 61) % 32, base + 1, base + 2};
    for (UINT s = 0; s < 4; s++)
      if (active & (1u << from[s]))
        put(s, lane_a[from[s]]);
  } else if (!strcmp(program, "loop")) {
    UINT remaining = active;
    for (UINT pass = 1; remaining; pass++) {
      UINT key = lane_a[__builtin_ctz(remaining)] & 3, group = 0, sum = 0;
      for (UINT l = 0; l < 32; l++)
        if ((remaining & (1u << l)) && (lane_a[l] & 3) == key) {
          group |= 1u << l;
          sum += lane_a[l];
        }
      if (group & (1u << lane)) {
        put(0, __builtin_popcount(group));
        put(1, pass);
        put(2, sum);
        put(3, __builtin_popcount(group & ((1u << lane) - 1)));
      }
      remaining &= ~group;
    }
  }
  return out;
}

// Each wave program of cs_wave_sm60.hlsl over 256 threads, with all lanes
// active, with the odd and even lanes apart in an if and else, and with a
// third of them returned, against the CPU's reckoning over the same lanes.
static void test_wave_ops_compute(ID3D12Device *device) {
  const char *T = "wave_ops_compute";
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
  } programs[] = {
      {"vote", dxil_cs_wave_vote_sm60, dxil_cs_wave_vote_sm60_len},
      {"read", dxil_cs_wave_read_sm60, dxil_cs_wave_read_sm60_len},
      {"reduce", dxil_cs_wave_reduce_sm60, dxil_cs_wave_reduce_sm60_len},
      {"prefix", dxil_cs_wave_prefix_sm60, dxil_cs_wave_prefix_sm60_len},
      {"quad", dxil_cs_wave_quad_sm60, dxil_cs_wave_quad_sm60_len},
      {"small", dxil_cs_wave_small_sm60, dxil_cs_wave_small_sm60_len},
      {"range", dxil_cs_wave_range_sm60, dxil_cs_wave_range_sm60_len},
      {"loop", dxil_cs_wave_loop_sm60, dxil_cs_wave_loop_sm60_len},
  };
  const UINT kThreads = 256, kMode = 256, kOut = 512, kSlots = 40;
  std::vector<UINT> input(kThreads);
  UINT seed = 0x2545f491;
  for (UINT i = 0; i < kThreads; i++) {
    seed = seed * 1664525 + 1013904223;
    input[i] = seed ^ (seed >> 13);
    // Waves where every lane agrees, for AllTrue and AnyTrue to give both
    // answers.
    if ((i / 32) % 2 == 0)
      input[i] |= 4;
    if (i / 32 == 3)
      input[i] &= ~2u;
  }
  for (auto &program : programs) {
    for (UINT mode = 0; mode < 3; mode++) {
      std::vector<UINT> words(kOut + kThreads * kSlots, 0xdeadbeef);
      std::copy(input.begin(), input.end(), words.begin());
      words[kMode] = mode;
      bool made = run_raw_buffer_cs(device, T, program.code, program.length,
                                    words, kThreads / 64);
      CHECK(T, made);
      if (!made) {
        printf("[INFO] %s: %s makes no pipeline\n", T, program.name);
        break;
      }
      UINT wrong = 0, checked = 0;
      for (UINT i = 0; i < kThreads; i++) {
        auto exited = [&](UINT t) { return mode == 2 && input[t] % 3 == 0; };
        auto site = [&](UINT t) { return mode == 1 ? input[t] & 1 : 0; };
        auto operand = [&](UINT t) {
          return mode == 1 && !(input[t] & 1) ? input[t] * 7 + 3 : input[t];
        };
        const UINT *result = &words[kOut + i * kSlots];
        if (exited(i)) {
          for (UINT s = 0; s < kSlots; s++)
            wrong += result[s] != 0xdeadbeef;
          continue;
        }
        UINT wave = i / 32 * 32, active = 0, lane_a[32];
        for (UINT l = 0; l < 32; l++) {
          lane_a[l] = operand(wave + l);
          if (!exited(wave + l) && site(wave + l) == site(i))
            active |= 1u << l;
        }
        for (auto &e : wave_expected(program.name, i, lane_a, active)) {
          checked++;
          if (result[e.slot] != e.word) {
            if (wrong < 8)
              printf("[INFO] %s: %s mode %u thread %u slot %u: 0x%08x, "
                     "not 0x%08x\n",
                     T, program.name, mode, i, e.slot, result[e.slot],
                     e.word);
            wrong++;
          }
        }
      }
      printf("[INFO] %s: %s mode %u: %u of %u words wrong\n", T, program.name,
             mode, wrong, checked);
      CHECK(T, checked > 0 && wrong == 0);
    }
  }
}

// Runs cs_gather_sm60.hlsl's 16 threads over a 4x4 R32G32B32A32_FLOAT texture
// whose texel (x, y) holds 100 * channel + x + 4 * y, with a point sampler
// that clamps and a shift of (1, 1), and reads its 256 words back. With
// `compare`, the texture is a 32-bit depth one whose texel holds
// (x + 4 * y) / 16 and the sampler compares with LESS. The root signature is
// cs_gather_sm60's. False when it makes no pipeline.
static bool run_gather_cs(ID3D12Device *device, const char *T,
                          const unsigned char *code, unsigned length,
                          std::vector<UINT> &words, bool compare = false) {
  ID3D12RootSignature *rs = nullptr;
  device->CreateRootSignature(0, dxil_cs_gather_sm60, dxil_cs_gather_sm60_len,
                              __uuidof(ID3D12RootSignature), (void **)&rs);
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
  const UINT bytes = (UINT)words.size() * 4, pitch = 256;
  auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 size, bool uav,
                    D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = size;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                   : D3D12_RESOURCE_FLAG_NONE;
    D3D12_HEAP_PROPERTIES heap = {type};
    ID3D12Resource *r = nullptr;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, state,
                                    nullptr, __uuidof(ID3D12Resource),
                                    (void **)&r);
    return r;
  };
  ID3D12Resource *texels = buffer(D3D12_HEAP_TYPE_UPLOAD, pitch * 4, false,
                                  D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, true,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12Resource *back = buffer(D3D12_HEAP_TYPE_READBACK, bytes, false,
                                D3D12_RESOURCE_STATE_COPY_DEST);
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 4;
  td.Height = 4;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = compare ? DXGI_FORMAT_R32_TYPELESS
                      : DXGI_FORMAT_R32G32B32A32_FLOAT;
  td.SampleDesc.Count = 1;
  if (compare)
    td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *texture = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&texture);
  ID3D12DescriptorHeap *views = nullptr, *samplers = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&views);
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&samplers);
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
  bool ready = texels && out && back && texture && views && samplers &&
               queue && list && fence;
  CHECK(T, ready);
  if (ready) {
    char *mapped = nullptr;
    texels->Map(0, nullptr, (void **)&mapped);
    for (UINT y = 0; y < 4; y++)
      for (UINT x = 0; x < 4; x++)
        if (compare)
          ((float *)(mapped + y * pitch))[x] = (x + 4 * y) / 16.0f;
        else
          for (UINT c = 0; c < 4; c++)
            ((float *)(mapped + y * pitch))[x * 4 + c] = 100.0f * c + x + 4 * y;
    texels->Unmap(0, nullptr);
    D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
    from.pResource = texels;
    from.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = {td.Format, 4, 4, 1, pitch};
    to.pResource = texture;
    to.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = texture;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COPY_DEST;
    barrier.Transition.StateAfter =
        D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE;
    list->ResourceBarrier(1, &barrier);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = views->GetCPUDescriptorHandleForHeapStart();
    D3D12_SHADER_RESOURCE_VIEW_DESC sv = {};
    sv.Format = DXGI_FORMAT_R32_FLOAT;
    sv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2D;
    sv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    sv.Texture2D.MipLevels = 1;
    device->CreateShaderResourceView(texture, compare ? &sv : nullptr, cpu);
    cpu.ptr += device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = (UINT)words.size();
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(out, nullptr, &ud, cpu);
    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = compare ? D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT
                        : D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&sd, samplers->GetCPUDescriptorHandleForHeapStart());
    ID3D12DescriptorHeap *heaps[] = {views, samplers};
    list->SetDescriptorHeaps(2, heaps);
    list->SetComputeRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetComputeRootDescriptorTable(
        0, views->GetGPUDescriptorHandleForHeapStart());
    list->SetComputeRootDescriptorTable(
        1, samplers->GetGPUDescriptorHandleForHeapStart());
    const INT shift[2] = {1, 1};
    list->SetComputeRoot32BitConstants(2, 2, shift, 0);
    list->Dispatch(1, 1, 1);
    barrier.Transition.pResource = out;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(back, 0, out, 0, bytes);
    CHECK(T, SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, fence->GetCompletedValue() >= 1);
    D3D12_RANGE all = {0, bytes};
    back->Map(0, &all, (void **)&mapped);
    memcpy(words.data(), mapped, bytes);
    back->Unmap(0, nullptr);
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)samplers, (IUnknown *)views,
        (IUnknown *)texture, (IUnknown *)back, (IUnknown *)out,
        (IUnknown *)texels, (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// A program of views.hlsl over a view of one dimension: mips from `mip` on and `count` layers from `first` on, of a
// texture with two mips, 8 and 4 texels wide, and `layers` layers.
struct ViewCase {
  const char *name;
  UINT dimension;
  UINT layers, mip, first, count;
};

static UINT view_texel(UINT layer, UINT mip, UINT c, INT x, INT y) {
  return 1000 * layer + 500 * mip + 100 * c + x + 8 * y;
}

// Runs the program over a texture whose every texel names its layer, mip, channel and place, and gives the words the
// program stored. `after` is the viewed mip of every layer once the program ran, for R32_UINT textures. False when
// the program makes no pipeline.
static bool run_view_cs(ID3D12Device *device, const char *T,
                        const unsigned char *code, unsigned length,
                        const ViewCase &view, DXGI_FORMAT format, bool is_1d,
                        bool is_uav, UINT samples, std::vector<UINT> &words,
                        std::vector<UINT> *after,
                        D3D12_SHADER_BYTECODE vs = {},
                        const D3D12_SAMPLER_DESC *sampler = nullptr) {
  ID3D12RootSignature *rs = nullptr;
  device->CreateRootSignature(0, code, length, __uuidof(ID3D12RootSignature),
                              (void **)&rs);
  ID3D12PipelineState *pso = nullptr;
  if (rs && vs.pShaderBytecode) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.VS = vs;
    pd.PS = {code, length};
    pd.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    pd.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    pd.SampleMask = UINT_MAX;
    pd.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    pd.NumRenderTargets = 1;
    pd.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    pd.SampleDesc.Count = 1;
    device->CreateGraphicsPipelineState(&pd, __uuidof(ID3D12PipelineState),
                                        (void **)&pso);
  } else if (rs) {
    D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
    pd.pRootSignature = rs;
    pd.CS = {code, length};
    device->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState),
                                       (void **)&pso);
  }
  if (!pso) {
    if (rs)
      rs->Release();
    return false;
  }
  const bool depth = format == DXGI_FORMAT_R32_TYPELESS;
  const UINT channels = format == DXGI_FORMAT_R32G32B32A32_FLOAT ? 4 : 1;
  const UINT mips = samples > 1 ? 1 : 2, pitch = 256, slot = pitch * 8;
  const UINT bytes = (UINT)words.size() * 4;
  auto resource = [&](const D3D12_RESOURCE_DESC &desc, D3D12_HEAP_TYPE type,
                      D3D12_RESOURCE_STATES state) {
    D3D12_HEAP_PROPERTIES heap = {type};
    ID3D12Resource *r = nullptr;
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, state,
                                    nullptr, __uuidof(ID3D12Resource),
                                    (void **)&r);
    return r;
  };
  auto buffer = [&](D3D12_HEAP_TYPE type, UINT64 size, bool uav,
                    D3D12_RESOURCE_STATES state) {
    D3D12_RESOURCE_DESC bd = {};
    bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
    bd.Width = size;
    bd.Height = 1;
    bd.DepthOrArraySize = 1;
    bd.MipLevels = 1;
    bd.SampleDesc.Count = 1;
    bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
    bd.Flags = uav ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
                   : D3D12_RESOURCE_FLAG_NONE;
    return resource(bd, type, state);
  };
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = is_1d ? D3D12_RESOURCE_DIMENSION_TEXTURE1D
                       : D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 8;
  td.Height = is_1d ? 1 : 8;
  td.DepthOrArraySize = view.layers;
  td.MipLevels = mips;
  td.Format = format;
  td.SampleDesc.Count = samples;
  td.Flags = is_uav        ? D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS
             : samples > 1 ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET
             : depth       ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL
                           : D3D12_RESOURCE_FLAG_NONE;
  const D3D12_RESOURCE_STATES first_state =
      samples > 1 ? D3D12_RESOURCE_STATE_RENDER_TARGET
                  : D3D12_RESOURCE_STATE_COPY_DEST;
  ID3D12Resource *texture =
      resource(td, D3D12_HEAP_TYPE_DEFAULT, first_state);
  ID3D12Resource *target = nullptr;
  if (vs.pShaderBytecode) {
    D3D12_RESOURCE_DESC rd = td;
    rd.Width = rd.Height = 2;
    rd.DepthOrArraySize = rd.MipLevels = 1;
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
    target = resource(rd, D3D12_HEAP_TYPE_DEFAULT,
                      D3D12_RESOURCE_STATE_RENDER_TARGET);
  }
  const UINT subresources = mips * view.layers;
  ID3D12Resource *texels =
      buffer(D3D12_HEAP_TYPE_UPLOAD, slot * subresources, false,
             D3D12_RESOURCE_STATE_GENERIC_READ);
  ID3D12Resource *out = buffer(D3D12_HEAP_TYPE_DEFAULT, bytes, true,
                               D3D12_RESOURCE_STATE_UNORDERED_ACCESS);
  ID3D12Resource *back =
      buffer(D3D12_HEAP_TYPE_READBACK, slot + slot * view.layers, false,
             D3D12_RESOURCE_STATE_COPY_DEST);
  ID3D12DescriptorHeap *views = nullptr, *samplers = nullptr, *rtvs = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 3,
                                   D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&views);
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 2,
        D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&samplers);
  hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, view.layers,
        D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&rtvs);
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
  bool ready = texture && texels && out && back && views && samplers && rtvs &&
               queue && list && fence && (target || !vs.pShaderBytecode);
  CHECK(T, ready);
  if (ready) {
    auto barrier = [&](ID3D12Resource *r, D3D12_RESOURCE_STATES before,
                       D3D12_RESOURCE_STATES next) {
      D3D12_RESOURCE_BARRIER b = {};
      b.Transition.pResource = r;
      b.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
      b.Transition.StateBefore = before;
      b.Transition.StateAfter = next;
      list->ResourceBarrier(1, &b);
    };
    auto copy = [&](ID3D12Resource *linear, UINT64 offset, UINT layer, UINT mip,
                    bool upload) {
      D3D12_TEXTURE_COPY_LOCATION a = {}, b = {};
      a.pResource = linear;
      a.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      a.PlacedFootprint.Offset = offset;
      a.PlacedFootprint.Footprint = {depth ? DXGI_FORMAT_R32_FLOAT : format,
                                     8u >> mip, is_1d ? 1 : 8u >> mip, 1,
                                     pitch};
      b.pResource = texture;
      b.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      b.SubresourceIndex = mip + layer * mips;
      if (upload)
        list->CopyTextureRegion(&b, 0, 0, 0, &a, nullptr);
      else
        list->CopyTextureRegion(&a, 0, 0, 0, &b, nullptr);
    };
    char *mapped = nullptr;
    if (samples > 1) {
      D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
      for (UINT layer = 0; layer < view.layers; layer++) {
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = format;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DMSARRAY;
        rd.Texture2DMSArray.FirstArraySlice = layer;
        rd.Texture2DMSArray.ArraySize = 1;
        device->CreateRenderTargetView(texture, &rd, rtv);
        float color[4];
        for (UINT c = 0; c < 4; c++)
          color[c] = (float)view_texel(layer, 0, c, 0, 0);
        list->ClearRenderTargetView(rtv, color, 0, nullptr);
        rtv.ptr += device->GetDescriptorHandleIncrementSize(
            D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
      }
    } else {
      texels->Map(0, nullptr, (void **)&mapped);
      for (UINT layer = 0; layer < view.layers; layer++)
        for (UINT mip = 0; mip < mips; mip++) {
          const UINT64 offset = slot * (mip + layer * mips);
          for (UINT y = 0; y < (is_1d ? 1 : 8u >> mip); y++)
            for (UINT x = 0; x < 8u >> mip; x++)
              for (UINT c = 0; c < channels; c++) {
                UINT at = view_texel(layer, mip, c, x, y);
                float value = depth ? at / 4096.0f : (float)at;
                memcpy(mapped + offset + y * pitch + (x * channels + c) * 4,
                       is_uav ? (void *)&at : (void *)&value, 4);
              }
          copy(texels, offset, layer, mip, true);
        }
      texels->Unmap(0, nullptr);
    }
    barrier(texture, first_state,
            is_uav ? D3D12_RESOURCE_STATE_UNORDERED_ACCESS
                   : D3D12_RESOURCE_STATE_NON_PIXEL_SHADER_RESOURCE);
    const UINT step = device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    D3D12_CPU_DESCRIPTOR_HANDLE cpu = views->GetCPUDescriptorHandleForHeapStart();
    if (!is_uav) {
      D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = depth ? DXGI_FORMAT_R32_FLOAT : format;
      sd.ViewDimension = (D3D12_SRV_DIMENSION)view.dimension;
      sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      const UINT levels = mips - view.mip;
      switch (sd.ViewDimension) {
      case D3D12_SRV_DIMENSION_TEXTURE1D:
        sd.Texture1D = {view.mip, levels, 0};
        break;
      case D3D12_SRV_DIMENSION_TEXTURE1DARRAY:
        sd.Texture1DArray = {view.mip, levels, view.first, view.count, 0};
        break;
      case D3D12_SRV_DIMENSION_TEXTURE2D:
        sd.Texture2D = {view.mip, levels, 0, 0};
        break;
      case D3D12_SRV_DIMENSION_TEXTURE2DARRAY:
        sd.Texture2DArray = {view.mip, levels, view.first, view.count, 0, 0};
        break;
      case D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY:
        sd.Texture2DMSArray = {view.first, view.count};
        break;
      case D3D12_SRV_DIMENSION_TEXTURECUBE:
        sd.TextureCube = {view.mip, levels, 0};
        break;
      case D3D12_SRV_DIMENSION_TEXTURECUBEARRAY:
        sd.TextureCubeArray = {view.mip, levels, view.first, view.count / 6, 0};
        break;
      default:
        break;
      }
      device->CreateShaderResourceView(texture, &sd, cpu);
    }
    cpu.ptr += step;
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = (UINT)words.size();
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    device->CreateUnorderedAccessView(out, nullptr, &ud, cpu);
    cpu.ptr += step;
    if (is_uav) {
      ud = {};
      ud.Format = format;
      ud.ViewDimension = (D3D12_UAV_DIMENSION)view.dimension;
      switch (ud.ViewDimension) {
      case D3D12_UAV_DIMENSION_TEXTURE1D:
        ud.Texture1D = {view.mip};
        break;
      case D3D12_UAV_DIMENSION_TEXTURE1DARRAY:
        ud.Texture1DArray = {view.mip, view.first, view.count};
        break;
      case D3D12_UAV_DIMENSION_TEXTURE2D:
        ud.Texture2D = {view.mip, 0};
        break;
      default:
        ud.Texture2DArray = {view.mip, view.first, view.count, 0};
        break;
      }
      device->CreateUnorderedAccessView(texture, nullptr, &ud, cpu);
    }
    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    cpu = samplers->GetCPUDescriptorHandleForHeapStart();
    device->CreateSampler(sampler ? sampler : &sd, cpu);
    sd.Filter = D3D12_FILTER_COMPARISON_MIN_MAG_MIP_POINT;
    sd.ComparisonFunc = D3D12_COMPARISON_FUNC_LESS;
    cpu.ptr += device->GetDescriptorHandleIncrementSize(
        D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER);
    device->CreateSampler(&sd, cpu);
    ID3D12DescriptorHeap *heaps[] = {views, samplers};
    list->SetDescriptorHeaps(2, heaps);
    list->SetPipelineState(pso);
    if (target) {
      D3D12_CPU_DESCRIPTOR_HANDLE rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
      device->CreateRenderTargetView(target, nullptr, rtv);
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      D3D12_VIEWPORT viewport = {0, 0, 2, 2, 0, 1};
      D3D12_RECT scissor = {0, 0, 2, 2};
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->SetGraphicsRootSignature(rs);
      list->SetGraphicsRootDescriptorTable(
          0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetGraphicsRootDescriptorTable(
          1, samplers->GetGPUDescriptorHandleForHeapStart());
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      list->DrawInstanced(3, 1, 0, 0);
    } else {
      list->SetComputeRootSignature(rs);
      list->SetComputeRootDescriptorTable(
          0, views->GetGPUDescriptorHandleForHeapStart());
      list->SetComputeRootDescriptorTable(
          1, samplers->GetGPUDescriptorHandleForHeapStart());
      list->Dispatch(1, 1, 1);
    }
    barrier(out, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
            D3D12_RESOURCE_STATE_COPY_SOURCE);
    list->CopyBufferRegion(back, 0, out, 0, bytes);
    if (after) {
      barrier(texture, D3D12_RESOURCE_STATE_UNORDERED_ACCESS,
              D3D12_RESOURCE_STATE_COPY_SOURCE);
      for (UINT layer = 0; layer < view.layers; layer++)
        copy(back, slot + slot * layer, layer, view.mip, false);
    }
    CHECK(T, SUCCEEDED(list->Close()));
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, fence->GetCompletedValue() >= 1);
    D3D12_RANGE all = {0, slot + slot * view.layers};
    back->Map(0, &all, (void **)&mapped);
    memcpy(words.data(), mapped, bytes);
    if (after)
      for (UINT layer = 0; layer < view.layers; layer++)
        for (UINT y = 0; y < (is_1d ? 1 : 8u >> view.mip); y++) {
          const UINT *row =
              (const UINT *)(mapped + slot + slot * layer + y * pitch);
          after->insert(after->end(), row, row + (8u >> view.mip));
        }
    back->Unmap(0, nullptr);
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)rtvs, (IUnknown *)samplers,
        (IUnknown *)views, (IUnknown *)back, (IUnknown *)out,
        (IUnknown *)texels, (IUnknown *)target, (IUnknown *)texture,
        (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// Programs that declare a plain texture over views of an array's one layer, which is how an application reaches a
// layer past the first, and over views of their own dimension; and the array program over a plain view. Each must read
// the view's layers and mips, through every way of reading a texture, and write nothing but the texels it names.
static void test_views_of_other_dimensions(ID3D12Device *device) {
  const char *T = "views_of_other_dimensions";
  enum { SRV_1D = D3D12_SRV_DIMENSION_TEXTURE1D,
         SRV_1DARRAY = D3D12_SRV_DIMENSION_TEXTURE1DARRAY,
         SRV_2D = D3D12_SRV_DIMENSION_TEXTURE2D,
         SRV_2DARRAY = D3D12_SRV_DIMENSION_TEXTURE2DARRAY,
         SRV_2DMS = D3D12_SRV_DIMENSION_TEXTURE2DMS,
         SRV_2DMSARRAY = D3D12_SRV_DIMENSION_TEXTURE2DMSARRAY,
         SRV_CUBE = D3D12_SRV_DIMENSION_TEXTURECUBE,
         SRV_CUBEARRAY = D3D12_SRV_DIMENSION_TEXTURECUBEARRAY,
         UAV_1D = D3D12_UAV_DIMENSION_TEXTURE1D,
         UAV_1DARRAY = D3D12_UAV_DIMENSION_TEXTURE1DARRAY,
         UAV_2D = D3D12_UAV_DIMENSION_TEXTURE2D,
         UAV_2DARRAY = D3D12_UAV_DIMENSION_TEXTURE2DARRAY };
  const DXGI_FORMAT color = DXGI_FORMAT_R32G32B32A32_FLOAT;
  enum Kind { Tex1D, Tex1DArray, Tex2D, Tex2DArray, Pixel, Depth2D, Cube, CubeArray, Tex2DMS, Tex2DMSArray, Uav1D, Uav2D, Uav2DArray };
  const struct {
    const char *name;
    Kind kind;
    const unsigned char *dxil;
    unsigned dxil_length;
    const unsigned char *dxbc;
    unsigned dxbc_length;
    DXGI_FORMAT format;
    std::vector<ViewCase> views;
  } programs[] = {
#define VIEWS_PROGRAM(name)                                                    \
  dxil_views_##name##_sm60, dxil_views_##name##_sm60_len,                      \
      dxbc_views_##name##_sm51, dxbc_views_##name##_sm51_len
      {"Texture1D", Tex1D, VIEWS_PROGRAM(tex1d), color,
       {{"TEXTURE1D", SRV_1D, 1, 0, 0, 1},
        {"TEXTURE1D of mip 1", SRV_1D, 1, 1, 0, 1},
        {"TEXTURE1DARRAY of layer 2", SRV_1DARRAY, 3, 0, 2, 1}}},
      {"Texture1DArray", Tex1DArray, VIEWS_PROGRAM(tex1darray), color,
       {{"TEXTURE1DARRAY", SRV_1DARRAY, 3, 0, 0, 3},
        {"TEXTURE1D", SRV_1D, 1, 0, 0, 1}}},
      {"Texture2D", Tex2D, VIEWS_PROGRAM(tex2d), color,
       {{"TEXTURE2D", SRV_2D, 1, 0, 0, 1},
        {"TEXTURE2D of mip 1", SRV_2D, 1, 1, 0, 1},
        {"TEXTURE2D of an array", SRV_2D, 3, 0, 0, 1},
        {"TEXTURE2DARRAY of a plain texture", SRV_2DARRAY, 1, 0, 0, 1},
        {"TEXTURE2DARRAY of layer 0", SRV_2DARRAY, 3, 0, 0, 1},
        {"TEXTURE2DARRAY of layer 2, mip 1", SRV_2DARRAY, 3, 1, 2, 1}}},
      {"Texture2DArray", Tex2DArray, VIEWS_PROGRAM(tex2darray), color,
       {{"TEXTURE2DARRAY", SRV_2DARRAY, 3, 0, 0, 3},
        {"TEXTURE2DARRAY of layers 1 and 2, mip 1", SRV_2DARRAY, 3, 1, 1, 2},
        {"TEXTURE2D", SRV_2D, 1, 0, 0, 1}}},
      {"Texture2D in a pixel shader", Pixel, VIEWS_PROGRAM(ps), color,
       {{"TEXTURE2D", SRV_2D, 1, 0, 0, 1},
        {"TEXTURE2DARRAY of layer 2", SRV_2DARRAY, 3, 0, 2, 1}}},
      {"Texture2D of depth", Depth2D, VIEWS_PROGRAM(depth2d),
       DXGI_FORMAT_R32_TYPELESS,
       {{"TEXTURE2D", SRV_2D, 1, 0, 0, 1},
        {"TEXTURE2DARRAY of layer 2", SRV_2DARRAY, 3, 0, 2, 1}}},
      {"TextureCube", Cube, VIEWS_PROGRAM(texcube), color,
       {{"TEXTURECUBE", SRV_CUBE, 6, 0, 0, 6},
        {"TEXTURECUBEARRAY of cube 1", SRV_CUBEARRAY, 12, 0, 6, 6}}},
      {"TextureCubeArray", CubeArray, VIEWS_PROGRAM(texcubearray), color,
       {{"TEXTURECUBEARRAY", SRV_CUBEARRAY, 12, 0, 0, 12},
        {"TEXTURECUBE", SRV_CUBE, 6, 0, 0, 6}}},
      {"Texture2DMS", Tex2DMS, VIEWS_PROGRAM(tex2dms), color,
       {{"TEXTURE2DMS", SRV_2DMS, 1, 0, 0, 1},
        {"TEXTURE2DMSARRAY of layer 2", SRV_2DMSARRAY, 3, 0, 2, 1}}},
      {"Texture2DMSArray", Tex2DMSArray, VIEWS_PROGRAM(tex2dmsarray), color,
       {{"TEXTURE2DMSARRAY", SRV_2DMSARRAY, 3, 0, 0, 3},
        {"TEXTURE2DMS", SRV_2DMS, 1, 0, 0, 1}}},
      {"RWTexture1D", Uav1D, VIEWS_PROGRAM(uav1d), DXGI_FORMAT_R32_UINT,
       {{"TEXTURE1D", UAV_1D, 1, 0, 0, 1},
        {"TEXTURE1DARRAY of layer 2, mip 1", UAV_1DARRAY, 3, 1, 2, 1}}},
      {"RWTexture2D", Uav2D, VIEWS_PROGRAM(uav2d), DXGI_FORMAT_R32_UINT,
       {{"TEXTURE2D", UAV_2D, 1, 0, 0, 1},
        {"TEXTURE2D of mip 1", UAV_2D, 1, 1, 0, 1},
        {"TEXTURE2DARRAY of layer 2, mip 1", UAV_2DARRAY, 3, 1, 2, 1}}},
      {"RWTexture2DArray", Uav2DArray, VIEWS_PROGRAM(uav2darray),
       DXGI_FORMAT_R32_UINT,
       {{"TEXTURE2DARRAY of layers 1 and 2", UAV_2DARRAY, 3, 0, 1, 2},
        {"TEXTURE2D", UAV_2D, 1, 0, 0, 1}}},
#undef VIEWS_PROGRAM
  };
  for (auto &p : programs)
    for (auto &v : p.views) {
      const bool is_uav = p.kind >= Uav1D, is_1d = p.kind == Tex1D || p.kind == Tex1DArray || p.kind == Uav1D;
      const bool is_ms = p.kind == Tex2DMS || p.kind == Tex2DMSArray;
      const INT w = 8 >> v.mip;
      const UINT levels = 2 - v.mip, last = v.first + v.count - 1;
      std::vector<UINT> expected;
      auto words4 = [&](UINT a, UINT b, UINT c, UINT d) {
        expected.insert(expected.end(), {a, b, c, d});
      };
      auto floats4 = [&](float a, float b, float c, float d) {
        for (float f : {a, b, c, d}) {
          UINT u;
          memcpy(&u, &f, 4);
          expected.push_back(u);
        }
      };
      auto at = [&](UINT layer, UINT level, UINT c, INT x, INT y) {
        return (float)view_texel(layer, v.mip + level, c, x, y);
      };
      auto texel = [&](UINT layer, UINT level, INT x, INT y) {
        floats4(at(layer, level, 0, x, y), at(layer, level, 1, x, y),
                at(layer, level, 2, x, y), at(layer, level, 3, x, y));
      };
      auto gather = [&](UINT layer, UINT c, INT x, INT y) {
        floats4(at(layer, 0, c, x, y + 1), at(layer, 0, c, x + 1, y + 1),
                at(layer, 0, c, x + 1, y), at(layer, 0, c, x, y));
      };
      switch (p.kind) {
      case Tex1D:
      case Tex1DArray:
        words4(w, levels, p.kind == Tex1DArray ? v.count : 0, 0);
        for (INT x : {2, 2, 1, 2, 1})
          texel(last, 0, x, 0);
        break;
      case Tex2D:
      case Tex2DArray: {
        words4(w, w, levels, p.kind == Tex2DArray ? v.count : 0);
        const UINT small = levels - 1;
        texel(last, 0, 1, 2);
        texel(last, 0, 2, 2);
        texel(last, small, 1, 0);
        texel(last, 0, 1, 2);
        texel(last, small, small ? 0 : 1, small ? 1 : 2);
        texel(last, 0, 2, 0);
        texel(last, 0, 1, 2);
        texel(last, 0, 0, 3);
        gather(last, 1, 0, 1);
        gather(last, 0, 1, 2);
        break;
      }
      case Pixel:
        for (INT y = 0; y < 2; y++)
          for (INT x = 0; x < 2; x++) {
            texel(last, 0, x + 1, y + 2);
            texel(last, 0, x + 2, y + 1);
            texel(last, 1, (x + 1) / 2, (y + 2) / 2);
            floats4(0, 1, 2, levels);
          }
        break;
      case Depth2D: {
        auto d = [&](UINT level, INT x, INT y) { return at(last, level, 0, x, y) / 4096.0f; };
        words4(w, w, levels, 0);
        floats4(d(0, 1, 2), d(0, 1, 2), d(0, 2, 0), d(1, 0, 1));
        floats4(1, 0, 1, 0);
        floats4(0, 1, 0, 0);
        floats4(d(0, 0, 2), d(0, 1, 2), d(0, 1, 1), d(0, 0, 1));
        break;
      }
      case Cube:
      case CubeArray: {
        const UINT cube = last - 5;
        words4(w, w, levels, p.kind == CubeArray ? v.count / 6 : 0);
        texel(cube + 0, 0, 3, 3);
        texel(cube + 3, 0, 4, 3);
        texel(cube + 5, 0, 3, 3);
        gather(cube + 2, 1, 3, 3);
        break;
      }
      case Tex2DMS:
      case Tex2DMSArray:
        words4(8, 8, 4, p.kind == Tex2DMSArray ? v.count : 0);
        for (int i = 0; i < 3; i++)
          texel(last, 0, 0, 0);
        break;
      case Uav1D:
      case Uav2D:
      case Uav2DArray:
        if (is_1d)
          words4(w, 0, 0, 0);
        else
          words4(w, w, p.kind == Uav2DArray ? v.count : 0, 0);
        words4(view_texel(last, v.mip, 0, 0, 0), view_texel(last, v.mip, 0, 1, 0),
               view_texel(last, v.mip, 0, 2, 0),
               is_1d ? 0 : view_texel(last, v.mip, 0, 1, 1));
        break;
      }
      std::vector<UINT> expected_after;
      if (is_uav)
        for (UINT layer = 0; layer < v.layers; layer++)
          for (INT y = 0; y < (is_1d ? 1 : w); y++)
            for (INT x = 0; x < w; x++) {
              UINT word = view_texel(layer, v.mip, 0, x, y);
              if (layer == last && y == 0)
                word = x == 1 ? word + 5 : x == 2 ? 77 : x == 3 ? 99 : word;
              expected_after.push_back(word);
            }
      for (bool dxil : {true, false}) {
        std::vector<UINT> words(expected.size(), 0xdeadbeef), after;
        bool made = run_view_cs(
            device, T, dxil ? p.dxil : p.dxbc,
            dxil ? p.dxil_length : p.dxbc_length, v, p.format, is_1d, is_uav,
            is_ms ? 4 : 1, words, is_uav ? &after : nullptr,
            p.kind != Pixel ? D3D12_SHADER_BYTECODE{}
            : dxil ? D3D12_SHADER_BYTECODE{dxil_views_vs_sm60,
                                           dxil_views_vs_sm60_len}
                   : D3D12_SHADER_BYTECODE{dxbc_views_vs_sm51,
                                           dxbc_views_vs_sm51_len});
        CHECK(T, made);
        if (!made)
          continue;
        UINT wrong = 0, misplaced = 0;
        for (size_t i = 0; i < words.size(); i++)
          if (words[i] != expected[i] && !wrong++)
            printf("[INFO] %s: first wrong word %zu, 0x%08x for 0x%08x\n", T, i,
                   words[i], expected[i]);
        for (size_t i = 0; i < expected_after.size(); i++)
          misplaced += i >= after.size() || after[i] != expected_after[i];
        printf("[INFO] %s: %s from %s over %s, %u of %zu words and %u of %zu "
               "texels wrong\n",
               T, p.name, dxil ? "DXIL" : "DXBC", v.name, wrong, words.size(),
               misplaced, expected_after.size());
        CHECK(T, wrong == 0 && misplaced == 0);
      }
    }
}

static float as_float(UINT word) {
  float f;
  memcpy(&f, &word, 4);
  return f;
}

// A layer coordinate is rounded to the nearest even layer, and one before the view's first layer or past its last
// reads that one.
static void test_array_layers(ID3D12Device *device) {
  const char *T = "array_layers";
  const DXGI_FORMAT color = DXGI_FORMAT_R32G32B32A32_FLOAT;
  const struct {
    const char *name;
    const unsigned char *code;
    unsigned length, ways;
    DXGI_FORMAT format;
    ViewCase view;
    UINT last, step;
  } programs[] = {
      {"Texture1DArray", dxil_layers_tex1darray_sm60, dxil_layers_tex1darray_sm60_len, 2, color,
       {"", D3D12_SRV_DIMENSION_TEXTURE1DARRAY, 4, 0, 1, 2}, 1, 1000},
      {"Texture2DArray", dxil_layers_tex2darray_sm60, dxil_layers_tex2darray_sm60_len, 3, color,
       {"", D3D12_SRV_DIMENSION_TEXTURE2DARRAY, 5, 0, 1, 3}, 2, 1000},
      {"TextureCubeArray", dxil_layers_texcubearray_sm60, dxil_layers_texcubearray_sm60_len, 3, color,
       {"", D3D12_SRV_DIMENSION_TEXTURECUBEARRAY, 24, 0, 6, 12}, 1, 6000},
      {"Texture2DArray of depth", dxil_layers_depth2darray_sm60, dxil_layers_depth2darray_sm60_len, 2,
       DXGI_FORMAT_R32_TYPELESS, {"", D3D12_SRV_DIMENSION_TEXTURE2DARRAY, 4, 0, 0, 3}, 2, 1},
  };
  const UINT coordinates[] = {0, 0, 1, 2, 3, 1000};
  for (auto &p : programs) {
    std::vector<UINT> words(6 * p.ways, 0xdeadbeef);
    bool made = run_view_cs(device, T, p.code, p.length, p.view, p.format,
                            p.view.dimension == D3D12_SRV_DIMENSION_TEXTURE1DARRAY, false, 1, words, nullptr);
    CHECK(T, made);
    UINT wrong = 0;
    for (size_t i = 0; made && i < words.size(); i++) {
      const UINT layer = std::min(coordinates[i / p.ways], p.last);
      const float first = p.step == 1 ? 0 : view_texel(p.view.first, 0, 0, 0, 0), expected = first + p.step * layer;
      if (as_float(words[i]) != expected && wrong++ < p.ways)
        printf("[INFO] %s: %s, coordinate %zu by way %zu gave %g, not %g\n", T, p.name, i / p.ways, i % p.ways,
               as_float(words[i]), expected);
    }
    printf("[INFO] %s: %s, %u of %zu wrong\n", T, p.name, wrong, words.size());
    CHECK(T, wrong == 0);
  }
}

// A 1D texture has one row and no second coordinate: a linear filter with a border reads the row alone, and a
// derivative is along it.
static void test_one_row(ID3D12Device *device) {
  const char *T = "one_row";
  D3D12_SAMPLER_DESC sampler = {};
  sampler.Filter = D3D12_FILTER_MIN_MAG_MIP_LINEAR;
  sampler.AddressU = sampler.AddressV = sampler.AddressW = D3D12_TEXTURE_ADDRESS_MODE_BORDER;
  sampler.MaxLOD = D3D12_FLOAT32_MAX;
  const ViewCase plain = {"", D3D12_SRV_DIMENSION_TEXTURE1D, 1, 0, 0, 1},
                 array = {"", D3D12_SRV_DIMENSION_TEXTURE1DARRAY, 3, 0, 0, 3};
  const struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
    const ViewCase &view;
  } programs[] = {
      {"Texture1D from DXIL", dxil_views_tex1d_sm60, dxil_views_tex1d_sm60_len, plain},
      {"Texture1D from DXBC", dxbc_views_tex1d_sm51, dxbc_views_tex1d_sm51_len, plain},
      {"Texture1DArray from DXIL", dxil_views_tex1darray_sm60, dxil_views_tex1darray_sm60_len, array},
      {"Texture1DArray from DXBC", dxbc_views_tex1darray_sm51, dxbc_views_tex1darray_sm51_len, array},
  };
  for (auto &p : programs) {
    std::vector<UINT> words(24, 0xdeadbeef);
    CHECK(T, run_view_cs(device, T, p.code, p.length, p.view, DXGI_FORMAT_R32G32B32A32_FLOAT, true, false, 1, words,
                         nullptr, {}, &sampler));
    const INT columns[] = {2, 2, 1, 2, 1};
    UINT wrong = 0;
    for (UINT i = 4; i < words.size(); i++) {
      const float expected = view_texel(p.view.count - 1, 0, i % 4, columns[i / 4 - 1], 0);
      if (as_float(words[i]) != expected && !wrong++)
        printf("[INFO] %s: %s, word %u is %g, not %g\n", T, p.name, i, as_float(words[i]), expected);
    }
    printf("[INFO] %s: %s, %u of 20 wrong\n", T, p.name, wrong);
    CHECK(T, wrong == 0);
  }
  std::vector<UINT> words(2, 0xdeadbeef);
  CHECK(T, run_view_cs(device, T, dxil_layers_grad1d_sm60, dxil_layers_grad1d_sm60_len, plain,
                       DXGI_FORMAT_R32G32B32A32_FLOAT, true, false, 1, words, nullptr, {}, &sampler));
  printf("[INFO] %s: SampleGrad %g, SampleLevel of its level %g\n", T, as_float(words[0]), as_float(words[1]));
  CHECK(T, std::abs(as_float(words[0]) - as_float(words[1])) < 6);
}

// Gathers without an offset, with a constant one and with one from root
// constants, from DXC and from a program whose offsets are undef, wholly or in
// part, before or once optimized, as other DXIL compilers emit them and Metal's
// compiler crashed on; an undef part is 0. Each thread's four gathers return the
// four texels around the corner they sample, clamped to the texture.
static void test_gather_offsets(ID3D12Device *device) {
  const char *T = "gather_offsets";
  auto texel = [](UINT c, INT x, INT y) {
    x = std::clamp(x, 0, 3);
    y = std::clamp(y, 0, 3);
    return 100.0f * c + x + 4 * y;
  };
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
    INT runtime_dy;
  } programs[] = {
      {"DXC's", dxil_cs_gather_sm60, dxil_cs_gather_sm60_len, 1},
      {"undef offsets", dxil_cs_crafted_gather_undef,
       dxil_cs_crafted_gather_undef_len, 0},
  };
  for (auto &p : programs) {
    std::vector<UINT> words(16 * 16, 0xdeadbeef);
    bool made = run_gather_cs(device, T, p.code, p.length, words);
    CHECK(T, made);
    if (!made)
      continue;
    UINT wrong = 0;
    for (INT id = 0; id < 16; id++) {
      INT x = id & 3, y = id >> 2;
      struct {
        UINT channel;
        INT dx, dy;
      } gathers[4] = {{0, 0, 0},
                      {1, -1, 0},
                      {2, 1, p.runtime_dy},
                      {y & 1 ? 3u : 0u, 0, 0}};
      for (UINT g = 0; g < 4; g++) {
        INT i = x + gathers[g].dx, j = y + gathers[g].dy;
        UINT c = gathers[g].channel;
        const float expected[4] = {texel(c, i, j + 1), texel(c, i + 1, j + 1),
                                   texel(c, i + 1, j), texel(c, i, j)};
        for (UINT k = 0; k < 4; k++) {
          float got;
          memcpy(&got, &words[id * 16 + g * 4 + k], 4);
          wrong += got != expected[k];
        }
      }
    }
    printf("[INFO] %s: %s, %u of 256 words wrong\n", T, p.name, wrong);
    CHECK(T, wrong == 0);
  }
}

// GatherCmp from DXC and from a program whose offset and channel, which
// GatherCmp does not read, are undef. Each thread compares its four texels
// around the corner it samples against 0.1 or 0.5 and gives 1 where the
// reference is less.
static void test_gather_compare(ID3D12Device *device) {
  const char *T = "gather_compare";
  struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
  } programs[] = {
      {"DXC's", dxil_cs_gather_cmp_sm60, dxil_cs_gather_cmp_sm60_len},
      {"undef offset and channel", dxil_cs_crafted_gather_cmp_undef,
       dxil_cs_crafted_gather_cmp_undef_len},
  };
  for (auto &p : programs) {
    std::vector<UINT> words(16 * 16, 0xdeadbeef);
    bool made = run_gather_cs(device, T, p.code, p.length, words, true);
    CHECK(T, made);
    if (!made)
      continue;
    UINT wrong = 0, passed = 0;
    for (INT id = 0; id < 16; id++) {
      INT x = id & 3, y = id >> 2;
      const float reference = id & 1 ? 0.5f : 0.1f;
      auto texel = [](INT i, INT j) {
        return (std::clamp(i, 0, 3) + 4 * std::clamp(j, 0, 3)) / 16.0f;
      };
      const float depths[4] = {texel(x, y + 1), texel(x + 1, y + 1),
                               texel(x + 1, y), texel(x, y)};
      for (UINT k = 0; k < 4; k++) {
        float got, expected = reference < depths[k] ? 1.0f : 0.0f;
        memcpy(&got, &words[id * 16 + k], 4);
        wrong += got != expected;
        passed += expected == 1.0f;
      }
    }
    printf("[INFO] %s: %s, %u of 64 words wrong, %u expected 1\n", T, p.name,
           wrong, passed);
    CHECK(T, wrong == 0);
  }
}

// Draws a quad of `vs` (dxil_vs_vertex_id when null) with `ps` into a 4 by 4
// R8G8B8A8 target and gives its pixel at (1, 1). With `hs` and `ds` it draws a
// patch of the first three vertices instead. False when it makes no pipeline.
static bool draw_with_ps(ID3D12Device *device, const char *T,
                         const unsigned char *ps, unsigned length,
                         UINT *pixel, const unsigned char *vs = nullptr,
                         unsigned vs_length = 0,
                         const float (*vertices)[8] = nullptr,
                         D3D12_SHADER_BYTECODE gs = {},
                         D3D12_SHADER_BYTECODE hs = {},
                         D3D12_SHADER_BYTECODE ds = {},
                         bool in_bundle = false) {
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
  const D3D12_INPUT_ELEMENT_DESC layout[] = {
      {"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0},
      {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16},
  };
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = rs;
  if (vertices)
    desc.InputLayout = {layout, 2};
  desc.VS = vs ? D3D12_SHADER_BYTECODE{vs, vs_length}
              : D3D12_SHADER_BYTECODE{dxil_vs_vertex_id, dxil_vs_vertex_id_len};
  desc.GS = gs;
  desc.HS = hs;
  desc.DS = ds;
  desc.PS = {ps, length};
  desc.BlendState.RenderTarget[0].RenderTargetWriteMask =
      D3D12_COLOR_WRITE_ENABLE_ALL;
  desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  desc.RasterizerState.DepthClipEnable = TRUE;
  desc.SampleMask = UINT_MAX;
  desc.PrimitiveTopologyType = hs.pShaderBytecode
                                   ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                                   : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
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
                        readback = {D3D12_HEAP_TYPE_READBACK},
                        upload = {D3D12_HEAP_TYPE_UPLOAD};
  ID3D12Resource *target = nullptr, *dst = nullptr, *vertex_buffer = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&target);
  device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&dst);
  if (vertices) {
    device->CreateCommittedResource(
        &upload, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_GENERIC_READ,
        nullptr, __uuidof(ID3D12Resource), (void **)&vertex_buffer);
    void *mapped = nullptr;
    if (vertex_buffer && SUCCEEDED(vertex_buffer->Map(0, nullptr, &mapped)))
      memcpy(mapped, vertices, 4 * sizeof(*vertices));
  }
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
    ID3D12CommandAllocator *bundle_allocator = nullptr;
    ID3D12GraphicsCommandList *bundle = nullptr;
    if (in_bundle) {
      device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                     __uuidof(ID3D12CommandAllocator),
                                     (void **)&bundle_allocator);
      if (bundle_allocator)
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE,
                                  bundle_allocator, pso,
                                  __uuidof(ID3D12GraphicsCommandList),
                                  (void **)&bundle);
      CHECK(T, bundle != nullptr);
    }
    auto *recorder = bundle ? bundle : list;
    recorder->SetGraphicsRootSignature(rs);
    if (!bundle)
      recorder->SetPipelineState(pso);
    recorder->IASetPrimitiveTopology(
        hs.pShaderBytecode ? D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST
                           : D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
    if (vertex_buffer) {
      D3D12_VERTEX_BUFFER_VIEW view = {vertex_buffer->GetGPUVirtualAddress(),
                                       4 * sizeof(*vertices),
                                       sizeof(*vertices)};
      recorder->IASetVertexBuffers(0, 1, &view);
    }
    recorder->DrawInstanced(hs.pShaderBytecode ? 3 : 4, 1, 0, 0);
    if (bundle) {
      CHECK(T, bundle->GetType() == D3D12_COMMAND_LIST_TYPE_BUNDLE);
      CHECK(T, SUCCEEDED(bundle->Close()));
      list->ExecuteBundle(bundle);
      // What it recorded is the list's now.
      CHECK(T, SUCCEEDED(bundle->Reset(bundle_allocator, nullptr)));
      bundle->Release();
      bundle_allocator->Release();
    }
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
        (IUnknown *)vertex_buffer, (IUnknown *)target, (IUnknown *)pso,
        (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// Draws `vertices` of `vs` with ps_wave_sm60.hlsl's pixel shader into an 8 by 8
// target with u0 a root UAV over `words`, which it reads back. False when it
// makes no pipeline.
static bool draw_wave_ps(ID3D12Device *device, const char *T,
                         std::vector<UINT> &words, const unsigned char *vs,
                         unsigned vs_length, UINT vertices) {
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
  D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
  desc.pRootSignature = rs;
  desc.VS = {vs, vs_length};
  desc.PS = {dxil_ps_wave_sm60, dxil_ps_wave_sm60_len};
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
  td.Width = 8;
  td.Height = 8;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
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
  ID3D12Resource *target = nullptr, *src = nullptr, *buf = nullptr,
                 *dst = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td,
                                  D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&target);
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
  CHECK(T, target && src && buf && dst && heap && queue && list && fence);
  if (target && src && buf && dst && heap && queue && list && fence) {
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
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, rtv);
    const float black[4] = {0, 0, 0, 1};
    list->ClearRenderTargetView(rtv, black, 0, nullptr);
    list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
    D3D12_VIEWPORT viewport = {0, 0, 8, 8, 0, 1};
    D3D12_RECT scissor = {0, 0, 8, 8};
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->SetGraphicsRootUnorderedAccessView(0, buf->GetGPUVirtualAddress());
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    list->DrawInstanced(vertices, 1, 0, 0);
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
        (IUnknown *)queue, (IUnknown *)heap, (IUnknown *)dst, (IUnknown *)buf,
        (IUnknown *)src, (IUnknown *)target, (IUnknown *)pso, (IUnknown *)rs})
    if (object)
      object->Release();
  return true;
}

// Wave operations in a pixel shader, against what the pixels written say of
// their waves: the pixels with the same first lane share a wave, and only they
// take part in its wave operations, not the helper lanes of the quads on the
// triangle's edge or of the pixels that discarded, for which the shader's
// `inside` is false. The quad operations read the helper lanes too.
static void test_wave_ops_pixel(ID3D12Device *device) {
  const char *T = "wave_ops_pixel";
  const UINT kSlots = 32;
  std::vector<UINT> words(64 * kSlots, 0);
  CHECK(T, draw_wave_ps(device, T, words, dxil_vs_wave_sm60,
                        dxil_vs_wave_sm60_len, 3));
  auto at = [&](UINT pixel, UINT slot) { return words[pixel * kSlots + slot]; };
  UINT written = 0, wrong = 0, helpers_beside = 0;
  for (UINT y = 0; y < 8; y++) {
    for (UINT x = 0; x < 8; x++) {
      UINT id = y * 8 + x;
      bool drawn = x + y <= 7 && (3 * x + y) % 7 != 0;
      if (!drawn) {
        wrong += at(id, 0) != 0;
        continue;
      }
      written += at(id, 0) == 1;
      UINT first = at(id, 8), lane = at(id, 1);
      UINT ballot = 0, count = 0, sum = 0, min = UINT32_MAX, below = 0,
           prefix = 0, lowest = 32, lowest_id = UINT32_MAX, product = 1,
           prefix_product = 1, bits = 0;
      float sum_f = 0, max_f = -INFINITY, prefix_f = 0, product_f = 1;
      uint64_t sum64 = 0, max64 = 0, product64 = 1;
      for (UINT other = 0; other < 64; other++) {
        if (at(other, 0) != 1 || at(other, 8) != first)
          continue;
        UINT l = at(other, 1);
        ballot |= 1u << l;
        count++;
        sum += other;
        min = std::min(min, other);
        product *= 1 + (other & 1);
        bits |= 1u << (other & 31);
        sum_f += float(other);
        max_f = std::max(max_f, float(other));
        product_f *= (other & 1) ? 2.0f : 1.0f;
        sum64 += ((uint64_t)other << 32) | other;
        max64 = std::max(max64, (uint64_t)other << 40);
        product64 *= (other & 3) + 1;
        if (l < lowest) {
          lowest = l;
          lowest_id = other;
        }
        if (l < lane) {
          below++;
          prefix += other;
          prefix_f += float(other);
          prefix_product *= 1 + (other & 1);
        }
      }
      UINT qx = id ^ 1, qy = id ^ 8, qd = id ^ 9, q0 = id & ~9u;
      helpers_beside += (qx % 8) + qx / 8 > 7 || (qy % 8) + qy / 8 > 7;
      const UINT expected[kSlots] = {
          1, lane, count, ballot, 0, sum, below, lane == lowest, lowest_id,
          min, 1, qx, qy, qd, q0, prefix, 0, 1, 1, wave_f32(sum_f),
          wave_f32(max_f), wave_f32(prefix_f), product, wave_f32(product_f),
          prefix_product, (UINT)sum64, (UINT)(sum64 >> 32), (UINT)max64,
          (UINT)(max64 >> 32), (UINT)product64, (UINT)(product64 >> 32), bits};
      for (UINT s = 0; s < kSlots; s++) {
        if (at(id, s) != expected[s]) {
          if (wrong < 8)
            printf("[INFO] %s: pixel (%u, %u) slot %u: %u, not %u\n", T, x, y,
                   s, at(id, s), expected[s]);
          wrong++;
        }
      }
    }
  }
  printf("[INFO] %s: %u pixels written, %u beside a helper lane, %u words "
         "wrong\n",
         T, written, helpers_beside, wrong);
  CHECK(T, written == 30);
  CHECK(T, helpers_beside > 0);
  CHECK(T, wrong == 0);
}

// Wave operations in a vertex shader whose active lanes have gaps: of 96
// vertices every third sits them out. The vertices with the same ballot and
// first lane share a wave; within it each lane is one of the ballot's, reads
// back its own value by its index, and counts, sums and firsts go by the
// ballot's lanes.
static void test_wave_ops_vertex_gaps(ID3D12Device *device) {
  const char *T = "wave_ops_vertex_gaps";
  const UINT kVertices = 96, kSlots = 12;
  std::vector<UINT> words(64 * 32, 0);
  CHECK(T, draw_wave_ps(device, T, words, dxil_vs_wave_gaps_sm60,
                        dxil_vs_wave_gaps_sm60_len, kVertices));
  auto at = [&](UINT v, UINT slot) { return words[v * kSlots + slot]; };
  UINT written = 0, wrong = 0, gapped = 0;
  for (UINT v = 0; v < kVertices; v++) {
    if (v % 3 == 1) {
      wrong += at(v, 0) != 0;
      continue;
    }
    written += at(v, 0) == 1;
    UINT lane = at(v, 1), ballot = at(v, 2), first = at(v, 9);
    UINT count = 0, sum = 0, prefix = 0, lanes = 0, first_id = UINT32_MAX;
    const UINT lowest = ballot ? __builtin_ctz(ballot) : 32;
    for (UINT other = 0; other < kVertices; other++) {
      if (other % 3 == 1 || at(other, 0) != 1 || at(other, 2) != ballot ||
          at(other, 9) != first)
        continue;
      UINT l = at(other, 1);
      count++;
      sum += other;
      lanes |= l < 32 ? 1u << l : 0;
      if (l < lane)
        prefix += other;
      if (l == lowest)
        first_id = other;
    }
    UINT run = ballot >> lowest;
    gapped += (run & (run + 1)) != 0;
    const UINT expected[kSlots] = {
        1, lane, lanes, 0, (UINT)__builtin_popcount(ballot & ((1u << lane) - 1)),
        count, v, 32, lane == lowest, first_id, sum, prefix};
    for (UINT s = 0; s < kSlots; s++) {
      if (at(v, s) != expected[s]) {
        if (wrong < 8)
          printf("[INFO] %s: vertex %u slot %u: %u, not %u\n", T, v, s,
                 at(v, s), expected[s]);
        wrong++;
      }
    }
  }
  printf("[INFO] %s: %u vertices written, %u in a wave with gaps, %u wrong\n",
         T, written, gapped, wrong);
  CHECK(T, written == kVertices / 3 * 2);
  CHECK(T, gapped > 0);
  CHECK(T, wrong == 0);
}

// A pixel shader input that the vertex shader writes and the pixel shader
// leaves unread, as D3D9On12's texture coordinates without a texture are,
// draws the colour the vertex shader gives.
static void test_unread_ps_input(ID3D12Device *device) {
  const char *T = "unread_ps_input";
  UINT pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_unread_input,
                        dxil_ps_unread_input_len, &pixel,
                        dxil_vs_unread_input, dxil_vs_unread_input_len));
  printf("[INFO] %s: pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
}

// `container` with an input signature of TEXCOORD0 and TEXCOORD1, four floats
// each, after its program, as a guest's driver makes a vertex shader's.
static std::vector<unsigned char>
with_texcoord_inputs(const unsigned char *container, unsigned length) {
  uint32_t dxil;
  memcpy(&dxil, container + 32, 4);
  const uint32_t signature[] = {
      0x4e475349u, 68, 2,   8, // ISGN, its size, its elements and where
      56, 0, 0, 3, 0, 0xf0f,   // TEXCOORD0: name, index, value, float, row
      56, 1, 0, 3, 1, 0xf0f,   // TEXCOORD1
      0x43584554u, 0x44524f4fu, 0}; // "TEXCOORD"
  const uint32_t program = length - dxil;
  const uint32_t total = 40 + program + sizeof(signature);
  const uint32_t header[] = {0x43425844u, 0, 0, 0, 0, 1, total, 2, 40,
                             40 + program};
  std::vector<unsigned char> out(total);
  memcpy(out.data(), header, sizeof(header));
  memcpy(out.data() + 40, container + dxil, program);
  memcpy(out.data() + 40 + program, signature, sizeof(signature));
  return out;
}

// A quad over the whole target, each vertex 0xff669933.
static const float kColourQuad[4][8] = {{-1, 1, 0, 1, 0.2f, 0.6f, 0.4f, 1},
                                        {1, 1, 0, 1, 0.2f, 0.6f, 0.4f, 1},
                                        {-1, -1, 0, 1, 0.2f, 0.6f, 0.4f, 1},
                                        {1, -1, 0, 1, 0.2f, 0.6f, 0.4f, 1}};

// Inputs and outputs whose usage masks name x alone while the programs read
// and write all four components, as Mesa's compiler gives its inputs': from a
// vertex buffer, between the shaders, with a geometry shader or a hull and
// domain shader too, through patch constants, SV_Position and SV_Target.
static void test_signature_usage_masks(ID3D12Device *device) {
  const char *T = "signature_usage_masks";
  auto vs = with_texcoord_inputs(dxil_vs_crafted_usage_mask,
                                 dxil_vs_crafted_usage_mask_len);
  UINT pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_crafted_usage_mask,
                        dxil_ps_crafted_usage_mask_len, &pixel, vs.data(),
                        vs.size(), kColourQuad));
  printf("[INFO] %s: pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
  pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_crafted_usage_mask,
                        dxil_ps_crafted_usage_mask_len, &pixel, vs.data(),
                        vs.size(), kColourQuad,
                        {dxil_gs_crafted_usage_mask,
                         dxil_gs_crafted_usage_mask_len}));
  printf("[INFO] %s: with a geometry shader, pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
  const float patch[4][8] = {{-1, 1, 0, 1, 0.2f, 0.6f, 0.4f, 1},
                             {3, 1, 0, 1, 0.2f, 0.6f, 0.4f, 1},
                             {-1, -3, 0, 1, 0.2f, 0.6f, 0.4f, 1}};
  pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_crafted_usage_mask,
                        dxil_ps_crafted_usage_mask_len, &pixel, vs.data(),
                        vs.size(), patch, {},
                        {dxil_hs_crafted_usage_mask,
                         dxil_hs_crafted_usage_mask_len},
                        {dxil_ds_crafted_usage_mask,
                         dxil_ds_crafted_usage_mask_len}));
  printf("[INFO] %s: with hull and domain shaders, pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
  // A pixel shader that gives an input a vertex index.
  bool made = true;
  auto log = logged_while([&] {
    made = draw_with_ps(device, T, dxil_ps_crafted_vertex_index,
                        dxil_ps_crafted_vertex_index_len, &pixel, vs.data(),
                        vs.size(), kColourQuad);
  });
  CHECK(T, !made);
  CHECK(T, log.find("loadInput's vertex index") != std::string::npos);
}

// Signature elements of several rows out of a geometry and a domain shader, and 31 rows beside SV_Position: each row
// holds one component of the colour.
static void test_signature_rows(ID3D12Device *device) {
  const char *T = "signature_rows";
  const D3D12_SHADER_BYTECODE gs = {dxil_gs_rows_sm60, dxil_gs_rows_sm60_len},
                              hs = {dxil_hs_rows_sm60, dxil_hs_rows_sm60_len},
                              ds = {dxil_ds_rows_sm60, dxil_ds_rows_sm60_len};
  UINT geometry = 0, domain = 0, full = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_rows_sm60, dxil_ps_rows_sm60_len, &geometry, nullptr, 0, nullptr, gs));
  CHECK(T, draw_with_ps(device, T, dxil_ps_rows_sm60, dxil_ps_rows_sm60_len, &domain, nullptr, 0, nullptr, {}, hs, ds));
  CHECK(T, draw_with_ps(device, T, dxil_ps_full_sm60, dxil_ps_full_sm60_len, &full, dxil_vs_full_sm60,
                        dxil_vs_full_sm60_len));
  printf("[INFO] %s: geometry shader 0x%08x, domain shader 0x%08x, 32 registers 0x%08x\n", T, geometry, domain, full);
  CHECK(T, geometry == 0xff669933);
  CHECK(T, domain == 0xff669933);
  CHECK(T, full == 0xff669933);
}

// EvaluateAttribute on two inputs DXC packs into one register, and on the rows of a third.
static void test_packed_evaluation(ID3D12Device *device) {
  const char *T = "packed_evaluation";
  const struct {
    const char *name;
    const unsigned char *code;
    unsigned length;
  } programs[] = {
      {"at a sample", dxil_ps_eval_sample_sm60, dxil_ps_eval_sample_sm60_len},
      {"at the centroid", dxil_ps_eval_centroid_sm60, dxil_ps_eval_centroid_sm60_len},
      {"at an offset", dxil_ps_eval_snapped_sm60, dxil_ps_eval_snapped_sm60_len},
      {"of a row", dxil_ps_eval_row_sm60, dxil_ps_eval_row_sm60_len},
  };
  for (auto &p : programs) {
    UINT pixel = 0;
    CHECK(T, draw_with_ps(device, T, p.code, p.length, &pixel, dxil_vs_packed_sm60, dxil_vs_packed_sm60_len));
    printf("[INFO] %s: %s, pixel 0x%08x\n", T, p.name, pixel);
    CHECK(T, pixel == 0xff669933);
  }
}

struct Crafted {
  const char *name;
  D3D12_SHADER_BYTECODE code;
  const char *reason;
};
#define CRAFTED(name) #name, {dxil_##name, dxil_##name##_len}

// Makes a pipeline of each program and the usage mask programs' other stages, without a draw. The converter must
// refuse it for its reason.
static void refuses(ID3D12Device *device, const char *T, const std::vector<Crafted> &programs) {
  D3D12_ROOT_PARAMETER param = {};
  param.ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  D3D12_ROOT_SIGNATURE_DESC rsd = {1, &param, 0, nullptr, D3D12_ROOT_SIGNATURE_FLAG_ALLOW_INPUT_ASSEMBLER_INPUT_LAYOUT};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                (void **)&rs);
    blob->Release();
  }
  CHECK(T, rs != nullptr);
  const auto inputs = [](D3D12_SHADER_BYTECODE vs) {
    return with_texcoord_inputs((const unsigned char *)vs.pShaderBytecode, vs.BytecodeLength);
  };
  auto make = [&](const char *stage, D3D12_SHADER_BYTECODE code) {
    ID3D12PipelineState *pso = nullptr;
    if (!strncmp(stage, "cs", 2)) {
      D3D12_COMPUTE_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = rs;
      desc.CS = code;
      device->CreateComputePipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
    } else {
      const bool tessellated = !strncmp(stage, "hs", 2);
      auto vs = inputs(!strncmp(stage, "vs", 2) ? code : D3D12_SHADER_BYTECODE{dxil_vs_crafted_usage_mask,
                                                                                 dxil_vs_crafted_usage_mask_len});
      const D3D12_INPUT_ELEMENT_DESC layout[] = {{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 0},
                                                 {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16}};
      D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
      desc.pRootSignature = rs;
      desc.InputLayout = {layout, 2};
      desc.VS = {vs.data(), vs.size()};
      desc.PS = {dxil_ps_crafted_usage_mask, dxil_ps_crafted_usage_mask_len};
      if (!strncmp(stage, "ps", 2))
        desc.PS = code;
      if (!strncmp(stage, "gs", 2))
        desc.GS = code;
      if (tessellated) {
        desc.HS = code;
        desc.DS = {dxil_ds_crafted_usage_mask, dxil_ds_crafted_usage_mask_len};
      }
      desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
      desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
      desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
      desc.SampleMask = UINT_MAX;
      desc.PrimitiveTopologyType =
          tessellated ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
      desc.NumRenderTargets = 1;
      desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
      desc.SampleDesc.Count = 1;
      device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
    }
    if (!pso)
      return false;
    pso->Release();
    return true;
  };
  for (Crafted control : {Crafted{CRAFTED(vs_crafted_usage_mask)}, Crafted{CRAFTED(hs_crafted_usage_mask)},
                          Crafted{CRAFTED(gs_crafted_usage_mask)}, Crafted{CRAFTED(ps_crafted_usage_mask)},
                          Crafted{CRAFTED(cs_crafted_control)}})
    CHECK(T, make(control.name, control.code));
  for (auto &p : programs) {
    printf("[INFO] %s: %s\n", T, p.name);
    fflush(stdout);
    bool made = true;
    std::string log = logged_while([&] { made = make(p.name, p.code); });
    const bool for_its_reason = log.find(p.reason) != std::string::npos;
    if (made || !for_its_reason)
      printf("[INFO] %s: %s %s\n", T, p.name, made ? "made a pipeline" : "refused for another reason");
    CHECK(T, !made && for_its_reason);
  }
  if (rs)
    rs->Release();
}

// Programs craft_metadata.py makes, whose metadata no compiler writes. What the converter reads from it sizes its
// arrays and loops, so each is refused before anything is made of it.
static void test_crafted_tess_factors(ID3D12Device *device) {
  refuses(device, "crafted_tess_factors",
          {{CRAFTED(hs_crafted_tess_indices), "fewer semantic indices than rows"},
           {CRAFTED(hs_crafted_tess_rows), "rows out of a signature's range"}});
}

static void test_crafted_signature_places(ID3D12Device *device) {
  refuses(device, "crafted_signature_places",
          {{CRAFTED(hs_crafted_patch_rows), "rows out of a signature's range"},
           {CRAFTED(vs_crafted_no_rows), "rows out of a signature's range"},
           {CRAFTED(vs_crafted_start_row), "rows out of a signature's range"},
           {CRAFTED(ps_crafted_start_col), "columns out of a register's range"}});
}

static void test_crafted_semantic_indices(ID3D12Device *device) {
  refuses(device, "crafted_semantic_indices", {{CRAFTED(ps_crafted_half_indices), "expected array metadata"}});
}

static void test_crafted_null_element(ID3D12Device *device) {
  refuses(device, "crafted_null_element", {{CRAFTED(ps_crafted_null_element), "slice requires tuple metadata"}});
}

static void test_crafted_stage_state(ID3D12Device *device) {
  refuses(device, "crafted_stage_state",
          {{CRAFTED(gs_crafted_instances), "geometry shader vertex or instance count"},
           {CRAFTED(cs_crafted_group_size), "thread group size"},
           {CRAFTED(hs_crafted_points), "hull shader control point count"},
           {CRAFTED(hs_crafted_domain), "hull shader tessellator state"}});
}

static void test_crafted_stage_functions(ID3D12Device *device) {
  refuses(device, "crafted_stage_functions",
          {{CRAFTED(hs_crafted_no_state), "hull shader without its state"},
           {CRAFTED(vs_crafted_hull_state), "a hull state without its shader"},
           {CRAFTED(ps_crafted_no_body), "entry point without a body"},
           {CRAFTED(hs_crafted_no_constants), "hull shader without a patch constant function"}});
}

static void test_shader_model_61_inputs(ID3D12Device *device) {
  const char *T = "shader_model_61_inputs";
  UINT pixel = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_viewid_sm61, dxil_ps_viewid_sm61_len,
                        &pixel));
  printf("[INFO] %s: SV_ViewID pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);
  CHECK(T, !draw_with_ps(device, T, dxil_ps_barycentrics_sm61,
                         dxil_ps_barycentrics_sm61_len, &pixel));
  // Against a vertex shader that writes COLOR0, which the unread-input pair
  // draws with as the control.
  CHECK(T, draw_with_ps(device, T, dxil_ps_unread_input,
                        dxil_ps_unread_input_len, &pixel,
                        dxil_vs_unread_input, dxil_vs_unread_input_len));
  CHECK(T, !draw_with_ps(device, T, dxil_ps_attribute_sm61,
                         dxil_ps_attribute_sm61_len, &pixel,
                         dxil_vs_unread_input, dxil_vs_unread_input_len));
}

// A clip in the middle of a block, with derivatives and 16-bit integer inputs
// after it: the pixel it keeps and the one it drops.
static void test_dxil_clip(ID3D12Device *device) {
  const char *T = "dxil_clip";
  UINT kept = 0, cut = 0;
  CHECK(T, draw_with_ps(device, T, dxil_ps_clip_kept_sm60,
                        dxil_ps_clip_kept_sm60_len, &kept, dxil_vs_clip_sm60,
                        dxil_vs_clip_sm60_len));
  CHECK(T, draw_with_ps(device, T, dxil_ps_clip_cut_sm60,
                        dxil_ps_clip_cut_sm60_len, &cut, dxil_vs_clip_sm60,
                        dxil_vs_clip_sm60_len));
  if (kept != 0xff669933 || cut != 0xff000000)
    printf("[INFO] %s: kept 0x%08x, cut 0x%08x\n", T, kept, cut);
  CHECK(T, kept == 0xff669933);
  CHECK(T, cut == 0xff000000);
}

// A CPU descriptor handle is a value the application computes and hands back,
// which the device must check before it names a heap. These run in a process
// of their own each, so one that crashes the library fails alone.
static const SIZE_T kRandomHandle = 0x4141414141414140ull;

struct HeapKind {
  const char *name;
  D3D12_DESCRIPTOR_HEAP_TYPE type;
  bool visible;
};

static const HeapKind kHeapKinds[] = {
    {"CBV_SRV_UAV", D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, false},
    {"CBV_SRV_UAV visible", D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true},
    {"sampler", D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, false},
    {"sampler visible", D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, true},
    {"RTV", D3D12_DESCRIPTOR_HEAP_TYPE_RTV, false},
    {"DSV", D3D12_DESCRIPTOR_HEAP_TYPE_DSV, false},
};

static ID3D12DescriptorHeap *make_heap(ID3D12Device *device,
                                       D3D12_DESCRIPTOR_HEAP_TYPE type,
                                       UINT count, bool visible) {
  D3D12_DESCRIPTOR_HEAP_DESC hd = {
      type, count,
      visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE
              : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
  ID3D12DescriptorHeap *heap = nullptr;
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap),
                               (void **)&heap);
  return heap;
}

static D3D12_CPU_DESCRIPTOR_HANDLE at(ID3D12Device *device,
                                      D3D12_DESCRIPTOR_HEAP_TYPE type,
                                      D3D12_CPU_DESCRIPTOR_HANDLE start,
                                      INT64 index) {
  start.ptr += index * (INT64)device->GetDescriptorHandleIncrementSize(type);
  return start;
}

// One descriptor of `type` written at `handle`, as an application writes it.
static void write_descriptor(ID3D12Device *device,
                             D3D12_DESCRIPTOR_HEAP_TYPE type,
                             D3D12_CPU_DESCRIPTOR_HANDLE handle) {
  switch (type) {
  case D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV: {
    D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {0, 256};
    device->CreateConstantBufferView(&cbv, handle);
    break;
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER: {
    D3D12_SAMPLER_DESC sd = {};
    sd.Filter = D3D12_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D12_TEXTURE_ADDRESS_MODE_CLAMP;
    sd.MaxLOD = D3D12_FLOAT32_MAX;
    device->CreateSampler(&sd, handle);
    break;
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_RTV: {
    D3D12_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    device->CreateRenderTargetView(nullptr, &rd, handle);
    break;
  }
  case D3D12_DESCRIPTOR_HEAP_TYPE_DSV: {
    D3D12_DEPTH_STENCIL_VIEW_DESC dd = {};
    dd.Format = DXGI_FORMAT_D32_FLOAT;
    dd.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
    device->CreateDepthStencilView(nullptr, &dd, handle);
    break;
  }
  default:
    break;
  }
}

// Whether the device refused a handle for `reason` while `run` ran, and so left
// every heap as it was. Counted, as the device logs only some refusals.
template <typename F> static bool refused(ID3D12Device *device, F run, uint32_t reason) {
  uint64_t before = dxmt_d3d12_descriptor_refusals(device, reason);
  run();
  return dxmt_d3d12_descriptor_refusals(device, reason) > before;
}

template <typename F> static bool accepted(ID3D12Device *device, F run) {
  uint64_t before = dxmt_d3d12_descriptor_refusals(device, DXMT_DESCRIPTOR_REFUSAL_ANY);
  run();
  return dxmt_d3d12_descriptor_refusals(device, DXMT_DESCRIPTOR_REFUSAL_ANY) == before;
}

static void test_handle_random(ID3D12Device *device) {
  const char *T = "descriptor_handle_random";
  const D3D12_CPU_DESCRIPTOR_HANDLE bad = {kRandomHandle}, zero = {0};
  for (auto type : {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV,
                    D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER,
                    D3D12_DESCRIPTOR_HEAP_TYPE_RTV,
                    D3D12_DESCRIPTOR_HEAP_TYPE_DSV}) {
    CHECK(T, refused(device, [&] { write_descriptor(device, type, bad); },
                     DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
    CHECK(T, refused(device, [&] { write_descriptor(device, type, zero); },
                     DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
  }
  ID3D12DescriptorHeap *heap =
      make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, true);
  CHECK(T, heap != nullptr);
  if (!heap)
    return;
  auto start = heap->GetCPUDescriptorHandleForHeapStart();
  CHECK(T, refused(device, 
               [&] {
                 device->CopyDescriptorsSimple(
                     1, start, bad, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
               },
               DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
  CHECK(T, refused(device, 
               [&] {
                 device->CopyDescriptorsSimple(
                     1, bad, start, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
               },
               DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
  heap->Release();
}

static void test_handle_released_heap(ID3D12Device *device) {
  const char *T = "descriptor_handle_released_heap";
  for (auto &kind : kHeapKinds) {
    ID3D12DescriptorHeap *first = make_heap(device, kind.type, 16, kind.visible);
    CHECK(T, first != nullptr);
    if (!first)
      continue;
    auto stale = first->GetCPUDescriptorHandleForHeapStart();
    first->Release();
    bool gone = refused(device, [&] { write_descriptor(device, kind.type, stale); },
                        DXMT_DESCRIPTOR_REFUSAL_NO_HEAP);
    // A heap made in its place, often at the same address, is not named by the
    // released one's handles.
    ID3D12DescriptorHeap *second =
        make_heap(device, kind.type, 16, kind.visible);
    CHECK(T, second != nullptr);
    if (!second)
      continue;
    auto live = second->GetCPUDescriptorHandleForHeapStart();
    bool distinct = live.ptr != stale.ptr;
    bool still_gone =
        refused(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, stale, 3)); },
                DXMT_DESCRIPTOR_REFUSAL_NO_HEAP);
    bool copy_refused = refused(device, 
        [&] { device->CopyDescriptorsSimple(1, live, stale, kind.type); },
        DXMT_DESCRIPTOR_REFUSAL_NO_HEAP);
    printf("[INFO] %s: %s, %s, the next heap's start %s\n", T, kind.name,
           gone ? "refused" : "taken", distinct ? "differs" : "is the same");
    CHECK(T, gone);
    CHECK(T, distinct);
    CHECK(T, still_gone);
    CHECK(T, copy_refused);
    second->Release();
  }
}

static void test_handle_wrong_type(ID3D12Device *device) {
  const char *T = "descriptor_handle_wrong_type";
  auto *view = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, true);
  auto *view_cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, false);
  auto *sampler = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, true);
  auto *rtv = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 4, false);
  auto *dsv = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 4, false);
  CHECK(T, view && view_cpu && sampler && rtv && dsv);
  if (view && view_cpu && sampler && rtv && dsv) {
    auto v = view->GetCPUDescriptorHandleForHeapStart();
    auto vc = view_cpu->GetCPUDescriptorHandleForHeapStart();
    auto s = sampler->GetCPUDescriptorHandleForHeapStart();
    auto r = rtv->GetCPUDescriptorHandleForHeapStart();
    auto d = dsv->GetCPUDescriptorHandleForHeapStart();
    const uint32_t other = DXMT_DESCRIPTOR_REFUSAL_OTHER_TYPE;
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, s); }, other));
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, r); }, other));
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, vc); }, other));
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, d); }, other));
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, v); }, other));
    CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, s); }, other));
    CHECK(T, refused(device, [&] { device->CopyDescriptorsSimple(1, v, s, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); }, other));
    CHECK(T, refused(device, [&] { device->CopyDescriptorsSimple(1, s, vc, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER); }, other));
    CHECK(T, refused(device, [&] { device->CopyDescriptorsSimple(1, r, v, D3D12_DESCRIPTOR_HEAP_TYPE_RTV); }, other));
    CHECK(T, accepted(device, [&] { device->CopyDescriptorsSimple(1, v, vc, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV); }));
  }
  for (auto *heap : {view, view_cpu, sampler, rtv, dsv})
    if (heap)
      heap->Release();
}

static void test_handle_past_end(ID3D12Device *device) {
  const char *T = "descriptor_handle_past_end";
  for (auto &kind : kHeapKinds) {
    ID3D12DescriptorHeap *heap = make_heap(device, kind.type, 4, kind.visible);
    CHECK(T, heap != nullptr);
    if (!heap)
      continue;
    auto start = heap->GetCPUDescriptorHandleForHeapStart();
    bool last = accepted(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, start, 3)); });
    bool one_past = refused(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, start, 4)); },
                            DXMT_DESCRIPTOR_REFUSAL_PAST_END);
    bool far_past = refused(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, start, 0xFFFFF)); },
                            DXMT_DESCRIPTOR_REFUSAL_PAST_END);
    // Indices that run out of their field, up or down, change the handle's
    // other bits and so name no heap at all.
    bool carried = refused(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, start, 1 << 20)); },
                           DXMT_DESCRIPTOR_REFUSAL_ANY);
    bool before = refused(device, [&] { write_descriptor(device, kind.type, at(device, kind.type, start, -1)); },
                          DXMT_DESCRIPTOR_REFUSAL_ANY);
    printf("[INFO] %s: %s, last %d, one past %d, far past %d, carried %d, before %d\n", T,
           kind.name, last, one_past, far_past, carried, before);
    CHECK(T, last && one_past && far_past && carried && before);
    heap->Release();
  }
}

static void test_handle_copy_range(ID3D12Device *device) {
  const char *T = "descriptor_handle_copy_range";
  for (auto &kind : kHeapKinds) {
    ID3D12DescriptorHeap *src = make_heap(device, kind.type, 8, false);
    ID3D12DescriptorHeap *dst = make_heap(device, kind.type, 4, kind.visible);
    CHECK(T, src && dst);
    if (src && dst) {
      auto s = src->GetCPUDescriptorHandleForHeapStart();
      auto d = dst->GetCPUDescriptorHandleForHeapStart();
      const uint32_t past = DXMT_DESCRIPTOR_REFUSAL_PAST_END;
      bool fits = accepted(device, [&] { device->CopyDescriptorsSimple(4, d, at(device, kind.type, s, 4), kind.type); });
      bool dst_over = refused(device, [&] { device->CopyDescriptorsSimple(5, d, s, kind.type); }, past);
      bool src_over = refused(device, 
          [&] { device->CopyDescriptorsSimple(4, d, at(device, kind.type, s, 5), kind.type); }, past);
      UINT four = 4;
      D3D12_CPU_DESCRIPTOR_HANDLE dsts[] = {d, at(device, kind.type, d, 3)};
      UINT dst_sizes[] = {2, 2};
      bool split_over = refused(device, 
          [&] { device->CopyDescriptors(2, dsts, dst_sizes, 1, &s, &four, kind.type); }, past);
      D3D12_CPU_DESCRIPTOR_HANDLE srcs[] = {s, at(device, kind.type, s, 7)};
      UINT src_sizes[] = {2, 2};
      bool src_split_over = refused(device, 
          [&] { device->CopyDescriptors(1, &d, &four, 2, srcs, src_sizes, kind.type); }, past);
      printf("[INFO] %s: %s, fits %d, dst over %d, src over %d, split over %d, src split over %d\n", T,
             kind.name, fits, dst_over, src_over, split_over, src_split_over);
      CHECK(T, fits && dst_over && src_over && split_over && src_split_over);
    }
    if (src)
      src->Release();
    if (dst)
      dst->Release();
  }
}

// Clears a 64-word buffer through a UAV written at `cpu` in a CPU-only heap,
// copied to `visible` in `heap` and bound there at `gpu`. Returns the words that
// came back wrong, or -1 when the run did not finish.
static int clear_through_uav(ID3D12Device *device, ID3D12DescriptorHeap *heap,
                             D3D12_CPU_DESCRIPTOR_HANDLE cpu,
                             D3D12_CPU_DESCRIPTOR_HANDLE visible,
                             D3D12_GPU_DESCRIPTOR_HANDLE gpu) {
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 256;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT},
                        readback = {D3D12_HEAP_TYPE_READBACK};
  ID3D12Resource *buf = nullptr, *dst = nullptr;
  device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&dst);
  bd.Flags = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &bd,
                                  D3D12_RESOURCE_STATE_UNORDERED_ACCESS, nullptr,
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
  int wrong = -1;
  if (buf && dst && queue && list && fence) {
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 64;
    device->CreateUnorderedAccessView(buf, nullptr, &ud, cpu);
    device->CopyDescriptorsSimple(1, visible, cpu,
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    list->SetDescriptorHeaps(1, &heap);
    const UINT value[4] = {0x1234567, 0x1234567, 0x1234567, 0x1234567};
    list->ClearUnorderedAccessViewUint(gpu, cpu, buf, value, 0, nullptr);
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = buf;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
    list->ResourceBarrier(1, &barrier);
    list->CopyBufferRegion(dst, 0, buf, 0, 256);
    if (SUCCEEDED(list->Close())) {
      ID3D12CommandList *lists[] = {list};
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(fence, 1);
      for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
    }
    UINT *mapped = nullptr;
    D3D12_RANGE whole = {0, 256};
    if (fence->GetCompletedValue() >= 1 &&
        SUCCEEDED(dst->Map(0, &whole, (void **)&mapped)) && mapped) {
      wrong = 0;
      for (UINT i = 0; i < 64; i++)
        wrong += mapped[i] != value[0];
      dst->Unmap(0, nullptr);
    }
  }
  for (IUnknown *object :
       {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
        (IUnknown *)queue, (IUnknown *)dst, (IUnknown *)buf})
    if (object)
      object->Release();
  return wrong;
}

// Every index of a heap is reachable by ordinary handle arithmetic, and the
// last one works on the GPU: a UAV written to a CPU-only heap's last slot,
// copied to a shader-visible heap's last slot and cleared through both.
static void test_handle_whole_heap(ID3D12Device *device) {
  const char *T = "descriptor_handle_whole_heap";
  const UINT N = 2048;
  for (auto &kind : kHeapKinds) {
    ID3D12DescriptorHeap *heap = make_heap(device, kind.type, N, kind.visible);
    CHECK(T, heap != nullptr);
    if (!heap)
      continue;
    auto start = heap->GetCPUDescriptorHandleForHeapStart();
    bool all = accepted(device, [&] {
      for (UINT i = 0; i < N; i++)
        write_descriptor(device, kind.type, at(device, kind.type, start, i));
    });
    bool copied = true;
    if (!kind.visible) {
      ID3D12DescriptorHeap *other = make_heap(device, kind.type, N, false);
      std::vector<D3D12_CPU_DESCRIPTOR_HANDLE> ones(N);
      for (UINT i = 0; i < N; i++)
        ones[i] = at(device, kind.type, other->GetCPUDescriptorHandleForHeapStart(), N - 1 - i);
      copied = accepted(device, [&] {
        device->CopyDescriptorsSimple(N, other->GetCPUDescriptorHandleForHeapStart(), start, kind.type);
        device->CopyDescriptors(N, ones.data(), nullptr, 1, &start, &N, kind.type);
      });
      other->Release();
    }
    printf("[INFO] %s: %s, %u written %s, copied %s\n", T, kind.name, N,
           all ? "without a refusal" : "with refusals", copied ? "whole" : "with refusals");
    CHECK(T, all && copied);
    heap->Release();
  }

  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N, false);
  auto *gpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N, true);
  CHECK(T, cpu && gpu);
  if (cpu && gpu) {
    auto last_gpu = gpu->GetGPUDescriptorHandleForHeapStart();
    last_gpu.ptr += (UINT64)(N - 1) * device->GetDescriptorHandleIncrementSize(
                                          D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    int wrong = clear_through_uav(
        device, gpu,
        at(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, cpu->GetCPUDescriptorHandleForHeapStart(), N - 1),
        at(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, gpu->GetCPUDescriptorHandleForHeapStart(), N - 1),
        last_gpu);
    printf("[INFO] %s: a clear through index %u, %d of 64 words wrong\n", T, N - 1, wrong);
    CHECK(T, wrong == 0);
  }
  for (auto *heap : {gpu, cpu})
    if (heap)
      heap->Release();
}

// The x86 guest driver cannot hold a 64-bit handle in its SIZE_T. It gives each
// heap start it learns a window of the heap's size in a 32-bit number space,
// translates handles by the window's offset both ways, and closes the window
// when the heap is destroyed, after it has sent the release. This keeps the
// driver's rules: first fit in [0x10000000, 0xffff0000), 64 KiB granules, and
// a start that falls in an open window is translated through that window.
class GuestWindows {
public:
  uint32_t open(uint64_t host, uint64_t size) {
    for (auto &w : windows_)
      if (host >= w.host && host - w.host < w.size)
        return (uint32_t)(w.guest + (host - w.host));
    size = (size + 0xFFFF) & ~0xFFFFull;
    uint64_t base = 0x10000000;
    size_t at = 0;
    for (; at < windows_.size(); at++) {
      if (windows_[at].guest - base >= size)
        break;
      base = windows_[at].guest + windows_[at].size;
    }
    if (base + size > 0xffff0000)
      return 0;
    windows_.insert(windows_.begin() + at, {base, host, size});
    return (uint32_t)base;
  }

  // An address in no window goes to the host as it is.
  D3D12_CPU_DESCRIPTOR_HANDLE host(uint32_t guest) const {
    for (auto &w : windows_)
      if (guest >= w.guest && guest - w.guest < w.size)
        return {(SIZE_T)(w.host + (guest - w.guest))};
    return {(SIZE_T)guest};
  }

  void close(uint32_t guest) {
    for (size_t i = 0; i < windows_.size(); i++)
      if (windows_[i].guest == guest) {
        windows_.erase(windows_.begin() + i);
        return;
      }
  }

  size_t count() const { return windows_.size(); }

private:
  struct Window {
    uint64_t guest, host, size;
  };
  std::vector<Window> windows_;
};

static void test_handle_32bit_guest(ID3D12Device *device) {
  const char *T = "descriptor_handle_32bit_guest";
  GuestWindows windows;
  auto window_of = [&](ID3D12DescriptorHeap *heap, D3D12_DESCRIPTOR_HEAP_TYPE type, UINT count) {
    return windows.open(heap->GetCPUDescriptorHandleForHeapStart().ptr,
                        (uint64_t)device->GetDescriptorHandleIncrementSize(type) * count);
  };

  // Indices from the guest's own 32-bit arithmetic reach the heap they started
  // in, up to the largest heap; one past the end is refused.
  for (auto &kind : kHeapKinds) {
    for (UINT count : {1u, 7u, 2048u, 0xFFFFFu}) {
      if (count == 0xFFFFF && (kind.type != D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV || kind.visible))
        continue;
      ID3D12DescriptorHeap *heap = make_heap(device, kind.type, count, kind.visible);
      CHECK(T, heap != nullptr);
      if (!heap)
        continue;
      const uint64_t host = heap->GetCPUDescriptorHandleForHeapStart().ptr;
      const uint32_t inc = device->GetDescriptorHandleIncrementSize(kind.type);
      const uint32_t start = window_of(heap, kind.type, count);
      bool exact = start != 0, written = true;
      for (UINT i : {0u, 1u, count / 2, count - 1}) {
        if (i >= count)
          continue;
        const uint32_t guest = start + i * inc;
        exact = exact && windows.host(guest).ptr == host + (uint64_t)i * inc;
        written = written && accepted(device, [&] { write_descriptor(device, kind.type, windows.host(guest)); });
      }
      const uint32_t past = start + count * inc;
      bool past_refused = refused(device, [&] { write_descriptor(device, kind.type, windows.host(past)); },
                                  DXMT_DESCRIPTOR_REFUSAL_ANY);
      printf("[INFO] %s: %s of %u at 0x%08x, exact %d, written %d, past the end refused %d\n", T,
             kind.name, count, start, exact, written, past_refused);
      CHECK(T, exact && written && past_refused);
      windows.close(start);
      heap->Release();
    }
  }

  // Heaps made one after another, as small objects that share a cache line,
  // each get a window of their own.
  std::vector<ID3D12DescriptorHeap *> heaps;
  std::vector<uint32_t> starts;
  for (int i = 0; i < 48; i++) {
    auto &kind = kHeapKinds[i % 6];
    UINT count = 1 + (i * 37) % 300;
    ID3D12DescriptorHeap *heap = make_heap(device, kind.type, count, kind.visible);
    if (!heap)
      continue;
    heaps.push_back(heap);
    starts.push_back(window_of(heap, kind.type, count));
  }
  size_t shared = heaps.size() - windows.count();
  printf("[INFO] %s: %zu heaps, %zu sharing a window\n", T, heaps.size(), shared);
  CHECK(T, heaps.size() == 48 && shared == 0);
  for (size_t i = 0; i < heaps.size(); i++) {
    windows.close(starts[i]);
    heaps[i]->Release();
  }

  // The driver sends a heap's release before it closes the heap's window, so
  // the next heap can be made and fetched while the old window is open. It
  // must not land there: the window closes under it, and the next window
  // opened in that place belongs to another heap.
  for (auto &kind : kHeapKinds) {
    const UINT count = 16;
    const uint32_t inc = device->GetDescriptorHandleIncrementSize(kind.type);
    ID3D12DescriptorHeap *old_heap = make_heap(device, kind.type, count, kind.visible);
    CHECK(T, old_heap != nullptr);
    if (!old_heap)
      continue;
    const uint32_t old_start = window_of(old_heap, kind.type, count);
    old_heap->Release();
    ID3D12DescriptorHeap *heap = make_heap(device, kind.type, count, kind.visible);
    const uint32_t start = heap ? window_of(heap, kind.type, count) : 0;
    windows.close(old_start);
    ID3D12DescriptorHeap *other = make_heap(device, kind.type, count, kind.visible);
    const uint32_t other_start = other ? window_of(other, kind.type, count) : 0;
    bool own = heap && start != old_start;
    bool exact = heap && windows.host(start + 3 * inc).ptr ==
                             heap->GetCPUDescriptorHandleForHeapStart().ptr + 3 * inc;
    bool written = heap && accepted(device, [&] { write_descriptor(device, kind.type, windows.host(start + 3 * inc)); });
    printf("[INFO] %s: %s, next heap at 0x%08x %s, exact %d, written %d\n", T, kind.name, start,
           own ? "in its own window" : "in the closing one", exact, written);
    CHECK(T, own && exact && written);
    if (other) {
      windows.close(other_start);
      other->Release();
    }
    if (heap) {
      windows.close(start);
      heap->Release();
    }
  }

  // End to end on the GPU, every CPU handle from 32-bit arithmetic.
  const UINT N = 4096;
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N, false);
  auto *gpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N, true);
  CHECK(T, cpu && gpu);
  if (cpu && gpu) {
    const uint32_t inc = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    const uint32_t cpu_start = window_of(cpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N);
    const uint32_t gpu_start = window_of(gpu, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, N);
    auto last_gpu = gpu->GetGPUDescriptorHandleForHeapStart();
    last_gpu.ptr += (UINT64)(N - 1) * inc;
    int wrong = clear_through_uav(device, gpu, windows.host(cpu_start + (N - 1) * inc),
                                  windows.host(gpu_start + (N - 1) * inc), last_gpu);
    printf("[INFO] %s: a clear through 32-bit handles at index %u, %d of 64 words wrong\n", T, N - 1,
           wrong);
    CHECK(T, wrong == 0);
  }
  for (auto *heap : {gpu, cpu})
    if (heap)
      heap->Release();
}

static ID3DBlob *serialize_root_signature(const D3D12_ROOT_PARAMETER *params,
                                          UINT count) {
  D3D12_ROOT_SIGNATURE_DESC rsd = {count, params};
  ID3DBlob *blob = nullptr;
  if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1,
                                         &blob, nullptr)))
    return nullptr;
  return blob;
}

// The root signature is the application's blob: its size, cost and the
// offsets inside it are checked before anything reads them.
static void test_root_signature_blob(ID3D12Device *device) {
  const char *T = "root_signature_blob";
  auto create = [&](const void *data, SIZE_T size) {
    ID3D12RootSignature *rs = nullptr;
    HRESULT hr = device->CreateRootSignature(0, data, size, __uuidof(ID3D12RootSignature),
                                             (void **)&rs);
    if (rs)
      rs->Release();
    return hr;
  };

  D3D12_ROOT_PARAMETER constants = {};
  constants.ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  constants.Constants.Num32BitValues = 64;
  ID3DBlob *full = serialize_root_signature(&constants, 1);
  constants.Constants.Num32BitValues = 65;
  ID3DBlob *over = serialize_root_signature(&constants, 1);
  D3D12_ROOT_PARAMETER uavs[33] = {};
  for (UINT i = 0; i < 33; i++) {
    uavs[i].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
    uavs[i].Descriptor.ShaderRegister = i;
  }
  ID3DBlob *descriptors_over = serialize_root_signature(uavs, 33);
  CHECK(T, full && over && descriptors_over);
  if (full && over && descriptors_over) {
    HRESULT at_limit = create(full->GetBufferPointer(), full->GetBufferSize());
    HRESULT past_limit = create(over->GetBufferPointer(), over->GetBufferSize());
    HRESULT root_descriptors =
        create(descriptors_over->GetBufferPointer(), descriptors_over->GetBufferSize());
    HRESULT short_length = create(full->GetBufferPointer(), full->GetBufferSize() - 1);
    printf("[INFO] %s: 64 DWORDs 0x%08x, 65 DWORDs 0x%08x, 33 root UAVs 0x%08x, a byte short 0x%08x\n", T,
           (unsigned)at_limit, (unsigned)past_limit, (unsigned)root_descriptors, (unsigned)short_length);
    CHECK(T, SUCCEEDED(at_limit));
    CHECK(T, past_limit == E_INVALIDARG);
    CHECK(T, root_descriptors == E_INVALIDARG);
    CHECK(T, FAILED(short_length));

    // RootParametersOffset in the RTS0 part, past the part's end.
    std::vector<unsigned char> bytes((unsigned char *)full->GetBufferPointer(),
                                     (unsigned char *)full->GetBufferPointer() + full->GetBufferSize());
    UINT blobs = 0, part = 0;
    memcpy(&blobs, bytes.data() + 28, 4);
    for (UINT i = 0; i < blobs; i++) {
      UINT offset = 0;
      memcpy(&offset, bytes.data() + 32 + 4 * i, 4);
      if (offset + 8 <= bytes.size() && !memcmp(bytes.data() + offset, "RTS0", 4))
        part = offset + 8;
    }
    CHECK(T, part != 0);
    if (part) {
      UINT far = 0x7FFFFFF0;
      memcpy(bytes.data() + part + 8, &far, 4);
      ID3D12RootSignatureDeserializer *deserializer = nullptr;
      HRESULT parsed = D3D12CreateRootSignatureDeserializer(
          bytes.data(), bytes.size(), __uuidof(ID3D12RootSignatureDeserializer),
          (void **)&deserializer);
      if (deserializer)
        deserializer->Release();
      HRESULT created = create(bytes.data(), bytes.size());
      printf("[INFO] %s: parameters offset 0x%x, deserializer 0x%08x, root signature 0x%08x\n", T, far,
             (unsigned)parsed, (unsigned)created);
      CHECK(T, parsed == E_INVALIDARG);
      CHECK(T, FAILED(created));
    }
  }
  for (ID3DBlob *blob : {full, over, descriptors_over})
    if (blob)
      blob->Release();
}

// A list whose allocator was reset after it closed names encoder memory the
// allocator has reused: the queue skips it.
static void test_list_after_allocator_reset(ID3D12Device *device) {
  const char *T = "list_after_allocator_reset";
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  ID3D12Resource *a = nullptr, *b = nullptr;
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 256;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT};
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&a);
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&b);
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
  CHECK(T, queue && allocator && list && fence && a && b);
  if (queue && allocator && list && fence && a && b) {
    for (int i = 0; i < 64; i++)
      list->CopyBufferRegion(i & 1 ? a : b, 0, i & 1 ? b : a, 0, 256);
    CHECK(T, SUCCEEDED(list->Close()));
    CHECK(T, SUCCEEDED(allocator->Reset()));
    ID3D12CommandList *lists[] = {list};
    std::string text = logged_while([&] { queue->ExecuteCommandLists(1, lists); });
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    CHECK(T, text.find("skipped") != std::string::npos);
    CHECK(T, fence->GetCompletedValue() >= 1);
    CHECK(T, SUCCEEDED(list->Reset(allocator, nullptr)));
    CHECK(T, SUCCEEDED(list->Close()));
    text = logged_while([&] { queue->ExecuteCommandLists(1, lists); });
    CHECK(T, text.find("skipped") == std::string::npos);
  }
  for (IUnknown *object : {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
                           (IUnknown *)queue, (IUnknown *)a, (IUnknown *)b})
    if (object)
      object->Release();
}

static void test_write_inverted_box(ID3D12Device *device) {
  const char *T = "write_inverted_box";
  D3D12_HEAP_PROPERTIES cpu = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                               D3D12_MEMORY_POOL_L0};
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64;
  td.Height = 64;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  ID3D12Resource *tex = nullptr;
  CHECK(T, SUCCEEDED(device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &td,
                                                     D3D12_RESOURCE_STATE_COMMON, nullptr,
                                                     __uuidof(ID3D12Resource), (void **)&tex)));
  if (!tex)
    return;
  std::vector<uint8_t> texels(64 * 64 * 4, 0x5a);
  D3D12_BOX whole = {0, 0, 0, 64, 64, 1};
  CHECK(T, SUCCEEDED(tex->WriteToSubresource(0, &whole, texels.data(), 64 * 4, 0)));
  D3D12_BOX inverted = {10, 0, 0, 5, 1, 1};
  CHECK(T, tex->WriteToSubresource(0, &inverted, texels.data(), 64 * 4, 0) == E_INVALIDARG);
  inverted = {0, 10, 0, 64, 5, 1};
  CHECK(T, tex->WriteToSubresource(0, &inverted, texels.data(), 64 * 4, 0) == E_INVALIDARG);
  std::vector<uint8_t> back(64 * 4, 0);
  D3D12_BOX row = {0, 0, 0, 64, 1, 1};
  CHECK(T, SUCCEEDED(tex->ReadFromSubresource(back.data(), 64 * 4, 0, 0, &row)));
  CHECK(T, back[0] == 0x5a && back[64 * 4 - 1] == 0x5a);
  tex->Release();
}

// BC boxes go by 4x4 blocks, not by a block's bytes: a box on 4-texel edges
// is written and read back, one ending at a small mip's edge too, and a box
// off them is refused.
static void test_bc_box_on_blocks(ID3D12Device *device) {
  const char *T = "bc_box_on_blocks";
  D3D12_HEAP_PROPERTIES cpu = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK,
                               D3D12_MEMORY_POOL_L0};
  for (DXGI_FORMAT format : {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC3_UNORM}) {
    const UINT block = format == DXGI_FORMAT_BC1_UNORM ? 8 : 16;
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 24;
    td.Height = 24;
    td.DepthOrArraySize = 1;
    td.MipLevels = 3;
    td.Format = format;
    td.SampleDesc.Count = 1;
    ID3D12Resource *tex = nullptr;
    device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&tex);
    CHECK(T, tex != nullptr);
    if (!tex)
      continue;
    std::vector<uint8_t> blocks(4 * block), back(4 * block, 0);
    for (size_t i = 0; i < blocks.size(); i++)
      blocks[i] = (uint8_t)(i * 13 + block);
    const struct {
      UINT mip;
      D3D12_BOX box;
      bool taken;
    } cases[] = {
        {0, {4, 4, 0, 12, 12, 1}, true},  // 2x2 blocks, off 8 and 16
        {0, {12, 20, 0, 16, 24, 1}, true}, // one block at the bottom edge
        {1, {8, 8, 0, 12, 12, 1}, true},  // mip 1 is 12x12
        {2, {4, 4, 0, 6, 6, 1}, true},    // mip 2 is 6x6: the last block ends at 6
        {2, {0, 0, 0, 6, 6, 1}, true},
        {0, {2, 0, 0, 6, 4, 1}, false},
        {0, {0, 4, 0, 4, 6, 1}, false},
        {2, {4, 4, 0, 5, 6, 1}, false},
    };
    for (auto &c : cases) {
      const UINT wide = (c.box.right - c.box.left + 3) / 4, pitch = wide * block;
      HRESULT written = tex->WriteToSubresource(c.mip, &c.box, blocks.data(), pitch, 0);
      std::fill(back.begin(), back.end(), 0);
      HRESULT read = tex->ReadFromSubresource(back.data(), pitch, 0, c.mip, &c.box);
      const UINT high = (c.box.bottom - c.box.top + 3) / 4;
      bool same = SUCCEEDED(read) && !memcmp(back.data(), blocks.data(), (size_t)pitch * high);
      printf("[INFO] %s: format %d mip %u box [%u,%u)x[%u,%u): write 0x%08x, read 0x%08x%s\n", T, (int)format,
             c.mip, c.box.left, c.box.right, c.box.top, c.box.bottom, (unsigned)written, (unsigned)read,
             same ? ", same blocks" : "");
      if (c.taken) {
        CHECK(T, SUCCEEDED(written) && SUCCEEDED(read));
        CHECK(T, same);
      } else {
        CHECK(T, written == E_INVALIDARG && read == E_INVALIDARG);
      }
    }
    tex->Release();
  }
}

// The two 4:2:2 formats take two bytes a texel, in pairs of four bytes.
static void test_packed_422_footprints(ID3D12Device *device) {
  const char *T = "packed_422_footprints";
  for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8_B8G8_UNORM, DXGI_FORMAT_G8R8_G8B8_UNORM}) {
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
    td.Width = 6;
    td.Height = 4;
    td.DepthOrArraySize = 1;
    td.MipLevels = 2;
    td.Format = format;
    td.SampleDesc.Count = 1;
    D3D12_PLACED_SUBRESOURCE_FOOTPRINT layouts[2] = {};
    UINT rows[2] = {};
    UINT64 row_bytes[2] = {};
    device->GetCopyableFootprints(&td, 0, 2, 0, layouts, rows, row_bytes, nullptr);
    printf("[INFO] %s: format %d mip 0 width %u row %llu, mip 1 width %u row %llu\n", T, (int)format,
           layouts[0].Footprint.Width, (unsigned long long)row_bytes[0], layouts[1].Footprint.Width,
           (unsigned long long)row_bytes[1]);
    CHECK(T, row_bytes[0] == 12 && layouts[0].Footprint.Width == 6);
    CHECK(T, row_bytes[1] == 8 && layouts[1].Footprint.Width == 4);
  }
}

// A queue and one list recording into its own allocator, run once.
struct OneList {
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;

  explicit OneList(ID3D12Device *device) {
    D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
    device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue);
    device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator),
                                   (void **)&allocator);
    if (allocator)
      device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                __uuidof(ID3D12GraphicsCommandList), (void **)&list);
    device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);
  }

  ~OneList() {
    for (IUnknown *object : {(IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator, (IUnknown *)queue})
      if (object)
        object->Release();
  }

  bool ok() const { return queue && allocator && list && fence; }

  // Closes the list, runs it and waits for the GPU.
  bool run() {
    if (FAILED(list->Close()))
      return false;
    ID3D12CommandList *lists[] = {list};
    queue->ExecuteCommandLists(1, lists);
    queue->Signal(fence, 1);
    for (int i = 0; i < 500 && fence->GetCompletedValue() < 1; i++)
      std::this_thread::sleep_for(std::chrono::milliseconds(10));
    return fence->GetCompletedValue() >= 1;
  }
};

static ID3D12Resource *make_buffer(ID3D12Device *device, D3D12_HEAP_TYPE type, UINT64 size,
                                   D3D12_RESOURCE_FLAGS flags = D3D12_RESOURCE_FLAG_NONE) {
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = size;
  bd.Height = 1;
  bd.DepthOrArraySize = 1;
  bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  bd.Flags = flags;
  D3D12_HEAP_PROPERTIES heap = {type};
  D3D12_RESOURCE_STATES state = type == D3D12_HEAP_TYPE_UPLOAD     ? D3D12_RESOURCE_STATE_GENERIC_READ
                                : type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST
                                                                   : D3D12_RESOURCE_STATE_COMMON;
  ID3D12Resource *buffer = nullptr;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &bd, state, nullptr, __uuidof(ID3D12Resource),
                                  (void **)&buffer);
  return buffer;
}

static ID3D12Resource *make_texture(ID3D12Device *device, DXGI_FORMAT format, D3D12_RESOURCE_FLAGS flags) {
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = 64;
  td.Height = 64;
  td.DepthOrArraySize = 1;
  td.MipLevels = 1;
  td.Format = format;
  td.SampleDesc.Count = 1;
  td.Flags = flags;
  D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *texture = nullptr;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&texture);
  return texture;
}

// A 256-byte buffer whose words a list leaves in a readback buffer: zeroed from
// an upload buffer, then changed by `record`.
template <typename F>
static bool words_after(ID3D12Device *device, ID3D12Resource *target, F record, std::vector<UINT> &words) {
  OneList one(device);
  ID3D12Resource *zeros = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
  ID3D12Resource *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
  bool done = false;
  void *mapped = nullptr;
  if (one.ok() && zeros && back && SUCCEEDED(zeros->Map(0, nullptr, &mapped)) && mapped) {
    memset(mapped, 0, 256);
    zeros->Unmap(0, nullptr);
    one.list->CopyBufferRegion(target, 0, zeros, 0, 256);
    record(one.list);
    one.list->CopyBufferRegion(back, 0, target, 0, 256);
    mapped = nullptr;
    D3D12_RANGE whole = {0, 256};
    if (one.run() && SUCCEEDED(back->Map(0, &whole, &mapped)) && mapped) {
      words.assign((const UINT *)mapped, (const UINT *)mapped + 64);
      back->Unmap(0, nullptr);
      done = true;
    }
  }
  for (auto *object : {zeros, back})
    if (object)
      object->Release();
  return done;
}

// WriteBufferImmediate writes four bytes, so a destination needs four bytes of
// its buffer left and four-byte alignment.
static void test_write_buffer_immediate_bounds(ID3D12Device *device) {
  const char *T = "write_buffer_immediate_bounds";
  ID3D12Resource *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256);
  CHECK(T, buffer != nullptr);
  if (!buffer)
    return;
  const D3D12_GPU_VIRTUAL_ADDRESS va = buffer->GetGPUVirtualAddress();
  const D3D12_WRITEBUFFERIMMEDIATE_PARAMETER params[] = {
      {va + 252, 0x11111111}, {va + 255, 0x22222222}, {va + 253, 0x33333333}, {va + 2, 0x44444444},
  };
  std::vector<UINT> words;
  bool ran = words_after(device, buffer, [&](ID3D12GraphicsCommandList *list) {
    ID3D12GraphicsCommandList2 *list2 = nullptr;
    if (SUCCEEDED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list2)) && list2) {
      list2->WriteBufferImmediate(4, params, nullptr);
      list2->Release();
    }
  }, words);
  CHECK(T, ran);
  if (ran) {
    UINT changed = 0;
    for (UINT i = 0; i < 63; i++)
      changed += words[i] != 0;
    printf("[INFO] %s: last word 0x%08x, %u other words changed\n", T, words[63], changed);
    CHECK(T, words[63] == 0x11111111);
    CHECK(T, changed == 0);
  }
  buffer->Release();
}

// A rect is relative to the view it clears, and clipped to it.
static void test_clear_uav_rect_within_view(ID3D12Device *device) {
  const char *T = "clear_uav_rect_within_view";
  ID3D12Resource *buffer =
      make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  CHECK(T, buffer && cpu && visible);
  if (buffer && cpu && visible) {
    struct Case {
      const char *name;
      bool raw;
      D3D12_RECT rect;
      UINT first, last;
    } cases[] = {
        {"typed, rect over the whole buffer", false, {0, 0, 64, 1}, 16, 31},
        {"typed, rect from before the buffer", false, {-8, -8, 20, 4}, 16, 31},
        {"typed, rect inside the view", false, {2, 0, 6, 1}, 18, 21},
        {"raw, rect over the whole buffer", true, {0, 0, 64, 1}, 16, 31},
        {"raw, rect inside the view", true, {2, 0, 6, 1}, 18, 21},
    };
    for (auto &c : cases) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
      ud.Format = c.raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
      ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      ud.Buffer.FirstElement = 16;
      ud.Buffer.NumElements = 16;
      ud.Buffer.Flags = c.raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
      device->CreateUnorderedAccessView(buffer, nullptr, &ud, cpu->GetCPUDescriptorHandleForHeapStart());
      device->CopyDescriptorsSimple(1, visible->GetCPUDescriptorHandleForHeapStart(),
                                    cpu->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      std::vector<UINT> words;
      const UINT value[4] = {7, 7, 7, 7};
      bool ran = words_after(device, buffer, [&](ID3D12GraphicsCommandList *list) {
        list->SetDescriptorHeaps(1, &visible);
        list->ClearUnorderedAccessViewUint(visible->GetGPUDescriptorHandleForHeapStart(),
                                           cpu->GetCPUDescriptorHandleForHeapStart(), buffer, value, 1, &c.rect);
      }, words);
      CHECK(T, ran);
      if (!ran)
        continue;
      UINT wrong = 0, first = 64, last = 0;
      for (UINT i = 0; i < 64; i++) {
        const bool cleared = words[i] == 7;
        wrong += cleared != (i >= c.first && i <= c.last);
        if (cleared) {
          first = std::min(first, i);
          last = i;
        }
      }
      printf("[INFO] %s: %s, words %u..%u cleared\n", T, c.name, first, last);
      CHECK(T, wrong == 0);
    }
  }
  for (IUnknown *object : {(IUnknown *)visible, (IUnknown *)cpu, (IUnknown *)buffer})
    if (object)
      object->Release();
}

// Descriptor tables are recorded as heap addresses, so a heap bound with
// SetDescriptorHeaps lives until its allocator is reset, released or not.
static void test_descriptor_heaps_kept_by_list(ID3D12Device *device) {
  const char *T = "descriptor_heaps_kept_by_list";
  OneList one(device);
  auto *views = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 4, true);
  auto *samplers = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 4, true);
  CHECK(T, one.ok() && views && samplers);
  if (!one.ok() || !views || !samplers)
    return;
  ID3D12DescriptorHeap *heaps[] = {views, samplers};
  one.list->SetDescriptorHeaps(2, heaps);
  one.list->SetDescriptorHeaps(2, heaps);
  auto view = views->GetCPUDescriptorHandleForHeapStart();
  auto sampler = samplers->GetCPUDescriptorHandleForHeapStart();
  ULONG views_left = views->Release();
  ULONG samplers_left = samplers->Release();
  printf("[INFO] %s: %lu and %lu refs left after the application's release\n", T, (unsigned long)views_left,
         (unsigned long)samplers_left);
  CHECK(T, views_left == 1 && samplers_left == 1);
  CHECK(T, accepted(device, [&] {
    write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view);
    write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, sampler);
  }));
  CHECK(T, one.run());
  CHECK(T, SUCCEEDED(one.allocator->Reset()));
  CHECK(T, refused(device, [&] { write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, view); },
                   DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
}

// Every API that takes a CPU descriptor handle beside a live resource, and the
// list calls that read one, refuse a forged handle; the list still runs.
static void test_handle_list_and_views(ID3D12Device *device) {
  const char *T = "descriptor_handle_list_and_views";
  ID3D12Resource *color = make_texture(
      device, DXGI_FORMAT_R8G8B8A8_UNORM,
      D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  ID3D12Resource *depth = make_texture(device, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
  ID3D12Resource *buffer =
      make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *rtv = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  auto *sampler = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, 1, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  auto *released = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
  OneList one(device);
  CHECK(T, color && depth && buffer && rtv && sampler && visible && released && one.ok());
  if (color && depth && buffer && rtv && sampler && visible && released && one.ok()) {
    auto rtv_start = rtv->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(color, nullptr, rtv_start);
    auto stale = released->GetCPUDescriptorHandleForHeapStart();
    released->Release();
    released = nullptr;
    const struct {
      const char *name;
      D3D12_CPU_DESCRIPTOR_HANDLE handle;
    } forged[] = {
        {"random", {kRandomHandle}},
        {"zero", {0}},
        {"released heap", stale},
        {"sampler heap", sampler->GetCPUDescriptorHandleForHeapStart()},
        {"past the end", at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, rtv_start, 1)},
    };
    auto list = one.list;
    const float clear[4] = {1, 0, 0, 1};
    const UINT clear_uint[4] = {1, 1, 1, 1};
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Buffer.NumElements = 64;
    const D3D12_CONSTANT_BUFFER_VIEW_DESC cbv = {buffer->GetGPUVirtualAddress(), 256};
    const auto gpu = visible->GetGPUDescriptorHandleForHeapStart();
    list->SetDescriptorHeaps(1, &visible);
    // OMSetRenderTargets takes a zero handle as an empty slot.
    const struct {
      const char *name;
      std::function<void(D3D12_CPU_DESCRIPTOR_HANDLE)> call;
      bool zero_is_empty = false;
    } calls[] = {
        {"CreateShaderResourceView", [&](auto h) { device->CreateShaderResourceView(color, nullptr, h); }},
        {"CreateUnorderedAccessView texture",
         [&](auto h) { device->CreateUnorderedAccessView(color, nullptr, nullptr, h); }},
        {"CreateUnorderedAccessView buffer", [&](auto h) { device->CreateUnorderedAccessView(buffer, nullptr, &ud, h); }},
        {"CreateConstantBufferView", [&](auto h) { device->CreateConstantBufferView(&cbv, h); }},
        {"CreateRenderTargetView", [&](auto h) { device->CreateRenderTargetView(color, nullptr, h); }},
        {"CreateDepthStencilView", [&](auto h) { device->CreateDepthStencilView(depth, nullptr, h); }},
        {"OMSetRenderTargets RTV", [&](auto h) { list->OMSetRenderTargets(1, &h, FALSE, nullptr); }, true},
        {"OMSetRenderTargets DSV", [&](auto h) { list->OMSetRenderTargets(1, &rtv_start, FALSE, &h); }, true},
        {"ClearRenderTargetView", [&](auto h) { list->ClearRenderTargetView(h, clear, 0, nullptr); }},
        {"ClearDepthStencilView",
         [&](auto h) { list->ClearDepthStencilView(h, D3D12_CLEAR_FLAG_DEPTH, 1.0f, 0, 0, nullptr); }},
        {"ClearUnorderedAccessViewUint",
         [&](auto h) { list->ClearUnorderedAccessViewUint(gpu, h, buffer, clear_uint, 0, nullptr); }},
        {"ClearUnorderedAccessViewFloat",
         [&](auto h) { list->ClearUnorderedAccessViewFloat(gpu, h, color, clear, 0, nullptr); }},
    };
    for (auto &call : calls) {
      UINT taken = 0;
      for (auto &f : forged) {
        if (call.zero_is_empty && !f.handle.ptr)
          continue;
        if (!refused(device, [&] { call.call(f.handle); }, DXMT_DESCRIPTOR_REFUSAL_ANY)) {
          printf("[INFO] %s: %s took a %s handle\n", T, call.name, f.name);
          taken++;
        }
      }
      CHECK(T, taken == 0);
    }
    bool range_refused = refused(device, [&] { list->OMSetRenderTargets(2, &rtv_start, TRUE, nullptr); },
                                 DXMT_DESCRIPTOR_REFUSAL_PAST_END);
    CHECK(T, range_refused);
    CHECK(T, accepted(device, [&] { list->OMSetRenderTargets(1, &rtv_start, FALSE, nullptr); }));
    CHECK(T, one.run());
  }
  for (IUnknown *object : {(IUnknown *)released, (IUnknown *)visible, (IUnknown *)sampler, (IUnknown *)rtv,
                           (IUnknown *)buffer, (IUnknown *)depth, (IUnknown *)color})
    if (object)
      object->Release();
}

// One thread makes and releases heaps while another writes and copies through
// the handles it last saw. Each write lands in a live heap or is refused.
static void test_handle_heap_released_by_other_thread(ID3D12Device *device) {
  const char *T = "descriptor_handle_heap_released_by_other_thread";
  auto *source = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, false);
  CHECK(T, source != nullptr);
  if (!source)
    return;
  write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, source->GetCPUDescriptorHandleForHeapStart());
  std::atomic<SIZE_T> published{0};
  std::atomic<bool> stop{false};
  const UINT kRounds = 2000;
  std::thread churn([&] {
    for (UINT i = 0; i < kRounds; i++) {
      auto *heap = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 64, i & 1);
      if (!heap)
        continue;
      published = heap->GetCPUDescriptorHandleForHeapStart().ptr;
      std::this_thread::yield();
      heap->Release();
    }
    stop = true;
  });
  const uint64_t before = dxmt_d3d12_descriptor_refusals(device, DXMT_DESCRIPTOR_REFUSAL_ANY);
  UINT writes = 0;
  while (!stop) {
    D3D12_CPU_DESCRIPTOR_HANDLE h = {published.load()};
    if (!h.ptr)
      continue;
    write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, at(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, h, 63));
    device->CopyDescriptorsSimple(64, h, source->GetCPUDescriptorHandleForHeapStart(),
                                  D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
    writes += 2;
  }
  churn.join();
  const uint64_t refusals = dxmt_d3d12_descriptor_refusals(device, DXMT_DESCRIPTOR_REFUSAL_ANY) - before;
  printf("[INFO] %s: %u writes and copies over %u heaps, %llu refused\n", T, writes, kRounds,
         (unsigned long long)refusals);
  CHECK(T, writes > 0);
  CHECK(T, refused(device, [&] {
    write_descriptor(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, {published.load()});
  }, DXMT_DESCRIPTOR_REFUSAL_NO_HEAP));
  source->Release();
}

static bool wait_value(ID3D12Fence *fence, UINT64 value) {
  for (int i = 0; i < 1000 && fence->GetCompletedValue() < value; i++)
    std::this_thread::sleep_for(std::chrono::milliseconds(10));
  return fence->GetCompletedValue() >= value;
}

// Two threads execute and signal on one queue while the GPU waits on a
// gate, so both meet the queue full and race for each slot it frees.
static void test_queue_commit_at_capacity(ID3D12Device *device) {
  const char *T = "queue_commit_at_capacity";
  OneList shared(device);
  OneList own[2] = {OneList(device), OneList(device)};
  ID3D12Fence *gate = nullptr;
  device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&gate);
  CHECK(T, shared.ok() && own[0].ok() && own[1].ok() && gate);
  if (!shared.ok() || !own[0].ok() || !own[1].ok() || !gate) {
    if (gate)
      gate->Release();
    return;
  }
  for (auto &one : own)
    CHECK(T, SUCCEEDED(one.list->Close()));
  ID3D12CommandQueue *queue = shared.queue;
  queue->Wait(gate, 1);
  const UINT64 kRounds = 3000;
  std::atomic<int> started{0};
  auto submit = [&](int t) {
    started++;
    while (started.load() < 2)
      std::this_thread::yield();
    ID3D12CommandList *lists[] = {own[t].list};
    for (UINT64 i = 1; i <= kRounds; i++) {
      queue->ExecuteCommandLists(1, lists);
      queue->Signal(own[t].fence, i);
    }
  };
  std::thread a(submit, 0), b(submit, 1);
  std::this_thread::sleep_for(std::chrono::milliseconds(100));
  CHECK(T, own[0].fence->GetCompletedValue() == 0 && own[1].fence->GetCompletedValue() == 0);
  gate->Signal(1);
  a.join();
  b.join();
  CHECK(T, wait_value(own[0].fence, kRounds));
  CHECK(T, wait_value(own[1].fence, kRounds));
  queue->Signal(shared.fence, 1);
  CHECK(T, wait_value(shared.fence, 1));
  gate->Release();
}

// Signal down then up again swaps the fence's event while other threads
// read it; they only ever see a value some Signal set.
static void test_fence_signal_down_up(ID3D12Device *device) {
  const char *T = "fence_signal_down_up";
  ID3D12Fence *fence = nullptr;
  device->CreateFence(5, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);
  OneList one(device);
  CHECK(T, fence && one.ok());
  if (!fence || !one.ok()) {
    if (fence)
      fence->Release();
    return;
  }
  std::atomic<bool> stop{false};
  std::atomic<int> odd{0};
  std::atomic<UINT64> reads{0};
  std::thread signaler([&] {
    for (int i = 0; i < 20000; i++) {
      fence->Signal(10);
      fence->Signal(5);
    }
    stop = true;
  });
  auto read = [&] {
    while (!stop) {
      UINT64 value = fence->GetCompletedValue();
      if (value != 5 && value != 10)
        odd++;
      // A wait on the CPU, which is done at once at 5 or 10.
      fence->SetEventOnCompletion(5, nullptr);
      reads++;
    }
  };
  std::thread r0(read), r1(read);
  // The queue side takes the event too.
  for (UINT64 i = 1; !stop; i++) {
    one.queue->Wait(fence, 5);
    one.queue->Signal(one.fence, i);
  }
  signaler.join();
  r0.join();
  r1.join();
  printf("[INFO] %s: %llu reads\n", T, (unsigned long long)reads.load());
  CHECK(T, reads.load() > 0);
  CHECK(T, odd.load() == 0);
  fence->Signal(7);
  CHECK(T, fence->GetCompletedValue() == 7);
  fence->Release();
}

static ID3D12Resource *make_texture_array(ID3D12Device *device, UINT width, UINT height, UINT16 slices, UINT16 mips,
                                          UINT samples, D3D12_RESOURCE_FLAGS flags) {
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = width;
  td.Height = height;
  td.DepthOrArraySize = slices;
  td.MipLevels = mips;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = samples;
  td.Flags = flags;
  D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *texture = nullptr;
  device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&texture);
  return texture;
}

// The table of "Format Conversion Using Direct3D 10.1", Microsoft's block compression guide, which Direct3D 12 keeps:
// these formats take each other's bytes as they are.
static void test_converted_copies(ID3D12Device *device) {
  const char *T = "converted_copies";
  struct Pair {
    DXGI_FORMAT texels, other;
    UINT bytes, block;
  };
  std::vector<Pair> pairs = {{DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, 4, 1},
                             {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_UINT, 4, 1},
                             {DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_D32_FLOAT, 4, 1},
                             {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_D32_FLOAT, 4, 1},
                             {DXGI_FORMAT_R16_UNORM, DXGI_FORMAT_D16_UNORM, 2, 1}};
  for (auto texels : {DXGI_FORMAT_R32_UINT, DXGI_FORMAT_R32_SINT})
    pairs.push_back({texels, DXGI_FORMAT_R9G9B9E5_SHAREDEXP, 4, 1});
  for (auto texels : {DXGI_FORMAT_R16G16B16A16_UINT, DXGI_FORMAT_R16G16B16A16_SINT, DXGI_FORMAT_R32G32_UINT,
                      DXGI_FORMAT_R32G32_SINT})
    for (auto blocks : {DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB, DXGI_FORMAT_BC4_UNORM, DXGI_FORMAT_BC4_SNORM})
      pairs.push_back({texels, blocks, 8, 4});
  for (auto texels : {DXGI_FORMAT_R32G32B32A32_UINT, DXGI_FORMAT_R32G32B32A32_SINT})
    for (auto blocks : {DXGI_FORMAT_BC2_UNORM, DXGI_FORMAT_BC2_UNORM_SRGB, DXGI_FORMAT_BC3_UNORM,
                        DXGI_FORMAT_BC3_UNORM_SRGB, DXGI_FORMAT_BC5_UNORM, DXGI_FORMAT_BC5_SNORM})
      pairs.push_back({texels, blocks, 16, 4});

  // Levels of 4x4, 2x2 and 1x1 texels or blocks in two slices, each in 4 rows of 256 bytes.
  constexpr UINT kMips = 3, kSubresources = kMips * 2, kBytes = kSubresources * 1024;
  auto *pattern = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kBytes), *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, kBytes);
  auto *zeros = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kBytes);
  uint8_t *bytes = nullptr, *none = nullptr, *got = nullptr;
  CHECK(T, pattern && back && zeros && SUCCEEDED(pattern->Map(0, nullptr, (void **)&bytes)) &&
               SUCCEEDED(zeros->Map(0, nullptr, (void **)&none)) && SUCCEEDED(back->Map(0, nullptr, (void **)&got)));
  if (!bytes || !none || !got)
    return;
  memset(none, 0, kBytes);
  for (UINT i = 0; i < kBytes; i++)
    bytes[i] = uint8_t(i * 37 + i / 1024 + 11);

  for (auto &pair : pairs) {
    for (bool from_texels : {true, false}) {
      for (bool whole : {true, false}) {
        auto make = [&](bool texels) {
          D3D12_RESOURCE_DESC td = {};
          td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
          td.Width = td.Height = texels ? 4 : 4 * pair.block;
          td.DepthOrArraySize = 2;
          td.MipLevels = kMips;
          td.Format = texels ? pair.texels : pair.other;
          td.SampleDesc.Count = 1;
          if (td.Format == DXGI_FORMAT_D32_FLOAT || td.Format == DXGI_FORMAT_D16_UNORM)
            td.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
          D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
          ID3D12Resource *texture = nullptr;
          device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                          __uuidof(ID3D12Resource), (void **)&texture);
          return texture;
        };
        auto *src = make(from_texels), *dst = make(!from_texels);
        OneList one(device);
        bool right = src && dst && one.ok();
        if (right) {
          auto level = [](ID3D12Resource *texture, UINT sub) {
            D3D12_TEXTURE_COPY_LOCATION at = {texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            at.SubresourceIndex = sub;
            return at;
          };
          auto rows = [&](ID3D12Resource *buffer, bool texels, UINT sub) {
            const UINT size = (texels ? 4 : 4 * pair.block) >> (sub % kMips);
            D3D12_TEXTURE_COPY_LOCATION at = {buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            at.PlacedFootprint = {sub * 1024, {texels ? pair.texels : pair.other, size, size, 1, 256}};
            return at;
          };
          for (UINT sub = 0; sub < kSubresources; sub++) {
            auto to = level(src, sub), from = rows(pattern, from_texels, sub);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            to = level(dst, sub), from = rows(zeros, !from_texels, sub);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          }
          if (whole)
            one.list->CopyResource(dst, src);
          for (UINT sub = 0; sub < kSubresources; sub++) {
            auto to = level(dst, sub), from = level(src, sub);
            if (!whole)
              one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          }
          for (UINT sub = 0; sub < kSubresources; sub++) {
            auto to = rows(back, !from_texels, sub), from = level(dst, sub);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          }
          memset(got, 0xee, kBytes);
          right = one.run();
        }
        for (UINT sub = 0; right && sub < kSubresources; sub++)
          for (UINT y = 0; y < 4u >> (sub % kMips); y++)
            right &= !memcmp(got + sub * 1024 + y * 256, bytes + sub * 1024 + y * 256, (4 >> (sub % kMips)) * pair.bytes);
        if (!right)
          printf("[INFO] %s: format %u to %u, %s\n", T, from_texels ? pair.texels : pair.other,
                 from_texels ? pair.other : pair.texels, whole ? "CopyResource" : "CopyTextureRegion");
        CHECK(T, right);
        for (auto *texture : {src, dst})
          if (texture)
            texture->Release();
      }
    }
  }
  for (auto *buffer : {pattern, zeros, back})
    buffer->Release();
}

// The levels of block compressed textures down to 1x1, each copied to every level with as many blocks: without a box,
// with one of whole blocks and with one of the level's own size.
static void test_small_block_levels(ID3D12Device *device) {
  const char *T = "small_block_levels";
  struct Shape {
    UINT width, height;
    UINT across(UINT level) const { return std::max(width >> level, 1u); }
    UINT down(UINT level) const { return std::max(height >> level, 1u); }
  };
  const Shape shapes[] = {{16, 16}, {16, 4}, {4, 16}};
  struct Copy {
    UINT from, to;
  };
  constexpr UINT kLevels = 5, kImage = 1024;
  auto blocks = [](UINT texels) { return (texels + 3) / 4; };
  for (auto [format, block_bytes] : {std::pair{DXGI_FORMAT_BC1_UNORM, 8u}, {DXGI_FORMAT_BC3_UNORM, 16u},
                                     {DXGI_FORMAT_BC7_UNORM_SRGB, 16u}}) {
    for (auto &a : shapes) {
      for (auto &b : shapes) {
        std::vector<Copy> copies;
        for (UINT i = 0; i < kLevels; i++)
          for (UINT j = 0; j < kLevels; j++)
            if (blocks(a.across(i)) == blocks(b.across(j)) && blocks(a.down(i)) == blocks(b.down(j)))
              copies.push_back({i, j});
        const UINT slices = (UINT)copies.size(), size = std::max(slices * 2, kLevels) * kImage;
        for (const char *box : {"no box", "a box of whole blocks", "a box of the level's size"}) {
          auto make = [&](const Shape &shape, UINT count) {
            D3D12_RESOURCE_DESC td = {};
            td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
            td.Width = shape.width;
            td.Height = shape.height;
            td.DepthOrArraySize = count;
            td.MipLevels = kLevels;
            td.Format = format;
            td.SampleDesc.Count = 1;
            D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
            ID3D12Resource *texture = nullptr;
            device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                            __uuidof(ID3D12Resource), (void **)&texture);
            return texture;
          };
          auto *src = make(a, 1), *dst = make(b, slices);
          auto *pattern = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, size),
               *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, size);
          OneList one(device);
          uint8_t *bytes = nullptr, *got = nullptr;
          CHECK(T, src && dst && pattern && back && one.ok() && SUCCEEDED(pattern->Map(0, nullptr, (void **)&bytes)) &&
                       SUCCEEDED(back->Map(0, nullptr, (void **)&got)));
          if (!bytes || !got)
            return;
          for (UINT i = 0; i < size; i++)
            bytes[i] = uint8_t(i * 37 + i / kImage + 11);
          memset(got, 0xee, size);
          auto level = [](ID3D12Resource *texture, UINT sub) {
            D3D12_TEXTURE_COPY_LOCATION at = {texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
            at.SubresourceIndex = sub;
            return at;
          };
          auto rows = [&](ID3D12Resource *buffer, UINT image, const Shape &shape, UINT level) {
            D3D12_TEXTURE_COPY_LOCATION at = {buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
            at.PlacedFootprint = {image * kImage,
                                  {format, blocks(shape.across(level)) * 4, blocks(shape.down(level)) * 4, 1, 256}};
            return at;
          };
          for (UINT i = 0; i < kLevels; i++) {
            auto to = level(src, i), from = rows(pattern, i, a, i);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          }
          for (UINT i = 0; i < slices; i++) {
            auto to = level(dst, i * kLevels + copies[i].to), from = level(src, copies[i].from);
            const UINT across = a.across(copies[i].from), down = a.down(copies[i].from);
            const D3D12_BOX whole = {0, 0, 0, blocks(across) * 4, blocks(down) * 4, 1}, own = {0, 0, 0, across, down, 1};
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, *box == 'n' ? nullptr : strstr(box, "whole") ? &whole : &own);
            to = rows(back, i * 2, b, copies[i].to);
            from = level(dst, i * kLevels + copies[i].to);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
            to = rows(back, i * 2 + 1, a, copies[i].from);
            from = level(src, copies[i].from);
            one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
          }
          const bool ran = one.run();
          CHECK(T, ran);
          for (UINT i = 0; ran && i < slices; i++) {
            const auto [from, to] = copies[i];
            bool copied = true, kept = true;
            for (UINT y = 0; y < blocks(a.down(from)); y++) {
              const UINT length = blocks(a.across(from)) * block_bytes;
              copied &= !memcmp(got + i * 2 * kImage + y * 256, bytes + from * kImage + y * 256, length);
              kept &= !memcmp(got + (i * 2 + 1) * kImage + y * 256, bytes + from * kImage + y * 256, length);
            }
            if (!copied || !kept)
              printf("[INFO] %s: format %u, %ux%u to %ux%u, %s: %s\n", T, format, a.across(from), a.down(from),
                     b.across(to), b.down(to), box, kept ? "not copied" : "not uploaded");
            CHECK(T, copied && kept);
          }
          for (ID3D12Resource *resource : {src, dst, pattern, back})
            resource->Release();
        }
      }
    }
  }
}

// Eight threads that make views of one texture and one buffer, write them to descriptors and record clears through
// them, each level of each slice cleared by one thread.
static void test_views_from_threads(ID3D12Device *device) {
  const char *T = "views_from_threads";
  constexpr UINT kThreads = 8, kSlices = 16, kMips = 4, kViews = kSlices * kMips, kRounds = 40;
  const DXGI_FORMAT formats[] = {
      DXGI_FORMAT_R32_UINT,       DXGI_FORMAT_R32_SINT,     DXGI_FORMAT_R32_FLOAT,    DXGI_FORMAT_R8G8B8A8_UNORM,
      DXGI_FORMAT_R8G8B8A8_UINT,  DXGI_FORMAT_R8G8B8A8_SINT, DXGI_FORMAT_R16G16_FLOAT, DXGI_FORMAT_R16G16_UINT,
      DXGI_FORMAT_R16G16_SINT,    DXGI_FORMAT_R16_UINT,     DXGI_FORMAT_R16_SINT,     DXGI_FORMAT_R16_FLOAT,
      DXGI_FORMAT_R8_UINT,        DXGI_FORMAT_R8_SINT,      DXGI_FORMAT_R8_UNORM,     DXGI_FORMAT_R32G32_UINT,
  };
  constexpr UINT kFormats = sizeof(formats) / sizeof(*formats);
  auto *srvs = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, kThreads * (kViews + kFormats), true);
  auto *rtvs = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, kThreads * kViews, false);
  auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, kViews * 256);
  CHECK(T, srvs && rtvs && back);
  if (!srvs || !rtvs || !back)
    return;
  const UINT srv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
  const UINT rtv_step = device->GetDescriptorHandleIncrementSize(D3D12_DESCRIPTOR_HEAP_TYPE_RTV);
  UINT wrong = 0;
  std::atomic<UINT> failed = 0;
  for (UINT round = 0; round < kRounds; round++) {
    auto *texture = make_texture_array(device, 16, 16, kSlices, kMips, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    auto *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 4096);
    std::atomic<UINT> ready = 0;
    auto record = [&](UINT thread) {
      OneList one(device);
      ready++;
      while (ready < kThreads)
        std::this_thread::yield();
      auto srv = srvs->GetCPUDescriptorHandleForHeapStart();
      auto rtv = rtvs->GetCPUDescriptorHandleForHeapStart();
      srv.ptr += (SIZE_T)srv_step * thread * (kViews + kFormats);
      rtv.ptr += (SIZE_T)rtv_step * thread * kViews;
      for (UINT i = 0; i < kViews; i++, srv.ptr += srv_step, rtv.ptr += rtv_step) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        sd.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Texture2DArray = {i % kMips, 1, i / kMips, 1};
        device->CreateShaderResourceView(texture, &sd, srv);
        D3D12_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rd.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
        rd.Texture2DArray = {i % kMips, i / kMips, 1};
        device->CreateRenderTargetView(texture, &rd, rtv);
        const float color[4] = {(i + round) % 256 / 255.0f, 0, 0, 1};
        if (one.ok() && i % kThreads == thread)
          one.list->ClearRenderTargetView(rtv, color, 0, nullptr);
      }
      for (UINT i = 0; i < kFormats; i++, srv.ptr += srv_step) {
        D3D12_SHADER_RESOURCE_VIEW_DESC sd = {};
        sd.Format = formats[i];
        sd.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
        sd.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
        sd.Buffer.NumElements = 256;
        device->CreateShaderResourceView(buffer, &sd, srv);
      }
      failed += !one.ok() || !one.run();
    };
    std::vector<std::thread> threads;
    for (UINT i = 0; i < kThreads; i++)
      threads.emplace_back(record, i);
    for (auto &thread : threads)
      thread.join();

    OneList one(device);
    if (one.ok()) {
      for (UINT i = 0; i < kViews; i++) {
        D3D12_TEXTURE_COPY_LOCATION from = {texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX}, to = {back};
        from.SubresourceIndex = i;
        to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
        to.PlacedFootprint = {i * 256, {DXGI_FORMAT_R8G8B8A8_UNORM, 1, 1, 1, 256}};
        const D3D12_BOX box = {0, 0, 0, 1, 1, 1};
        one.list->CopyTextureRegion(&to, 0, 0, 0, &from, &box);
      }
      failed += !one.run();
    }
    UINT *words = nullptr;
    if (SUCCEEDED(back->Map(0, nullptr, (void **)&words)) && words) {
      for (UINT i = 0; i < kViews; i++)
        wrong += words[i * 64] != (0xff000000 | (i + round) % 256);
      back->Unmap(0, nullptr);
    }
    texture->Release();
    buffer->Release();
  }
  printf("[INFO] %s: %u of %u levels wrong, %u lists failed\n", T, wrong, kRounds * kViews, failed.load());
  CHECK(T, !wrong && !failed);
  srvs->Release();
  rtvs->Release();
  back->Release();
}

// Views Metal cannot make of a 64x32 texture of 3 levels and 4 slices: levels
// or slices past its end, none of them, a 3D or cube type. Each is left null
// and a view inside it still clears.
static void test_texture_view_ranges(ID3D12Device *device) {
  const char *T = "texture_view_ranges";
  auto *texture = make_texture_array(device, 64, 32, 4, 3, 1,
                                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *views = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 16, true);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 8, false);
  CHECK(T, texture && views && targets);
  if (!texture || !views || !targets) {
    for (IUnknown *object : {(IUnknown *)texture, (IUnknown *)views, (IUnknown *)targets})
      if (object)
        object->Release();
    return;
  }
  auto view_at = [&](UINT i) { return at(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, views->GetCPUDescriptorHandleForHeapStart(), i); };
  auto target_at = [&](UINT i) { return at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets->GetCPUDescriptorHandleForHeapStart(), i); };

  D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
  srv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  srv.Texture2DArray = {1, 5, 0, 4, 0, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(0));
  srv.Texture2DArray = {0, 1, 2, 5, 0, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(1));
  srv.Texture2DArray = {0, 0, 0, 1, 0, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(2));
  srv.Texture2DArray = {4, ~0u, 0, 1, 0, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(3));
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE3D;
  srv.Texture3D = {0, 1, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(4));
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURECUBE;
  srv.TextureCube = {0, 1, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(5));
  srv.ViewDimension = D3D12_SRV_DIMENSION_TEXTURE2DARRAY;
  srv.Texture2DArray = {1, 2, 1, 3, 0, 0};
  device->CreateShaderResourceView(texture, &srv, view_at(6));

  D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
  uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
  uav.Texture2DArray = {7, 0, 1, 0};
  device->CreateUnorderedAccessView(texture, nullptr, &uav, view_at(7));
  uav.Texture2DArray = {0, 3, 4, 0};
  device->CreateUnorderedAccessView(texture, nullptr, &uav, view_at(8));

  D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
  rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
  rtv.Texture2DArray = {5, 0, 1, 0};
  device->CreateRenderTargetView(texture, &rtv, target_at(0));
  rtv.Texture2DArray = {0, 2, 9, 0};
  device->CreateRenderTargetView(texture, &rtv, target_at(1));
  rtv.Texture2DArray = {1, 3, 1, 0};
  device->CreateRenderTargetView(texture, &rtv, target_at(2));

  OneList one(device);
  CHECK(T, one.ok());
  if (one.ok()) {
    const float color[4] = {0, 1, 0, 1};
    D3D12_RESOURCE_BARRIER barrier = {};
    barrier.Transition.pResource = texture;
    barrier.Transition.Subresource = D3D12_RESOURCE_BARRIER_ALL_SUBRESOURCES;
    barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_COMMON;
    barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_RENDER_TARGET;
    one.list->ResourceBarrier(1, &barrier);
    one.list->ClearRenderTargetView(target_at(2), color, 0, nullptr);
    CHECK(T, one.run());
  }
  views->Release();
  targets->Release();
  texture->Release();
}

// A resolve Metal cannot do, from a single-sampled texture, into a
// multisampled one or one of another size, is left out of the list.
static void test_resolve_refused(ID3D12Device *device) {
  const char *T = "resolve_refused";
  auto *single = make_texture_array(device, 64, 64, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto *other = make_texture_array(device, 64, 64, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto *multi = make_texture_array(device, 64, 64, 1, 1, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto *small = make_texture_array(device, 32, 32, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  OneList one(device);
  CHECK(T, single && other && multi && small && one.ok());
  if (single && other && multi && small && one.ok()) {
    one.list->ResolveSubresource(other, 0, single, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    one.list->ResolveSubresource(multi, 0, multi, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    one.list->ResolveSubresource(small, 0, multi, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    one.list->ResolveSubresource(single, 0, multi, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
    CHECK(T, one.run());
  }
  for (IUnknown *object : {(IUnknown *)single, (IUnknown *)other, (IUnknown *)multi, (IUnknown *)small})
    if (object)
      object->Release();
}

// Whether `run` asked for something DXMT does not do, which it counts.
template <typename F> static bool unsupported(uint32_t kind, F run) {
  const uint64_t before = dxmt_unsupported_calls(kind);
  run();
  return dxmt_unsupported_calls(kind) > before;
}

// The first texel of each row of one subresource of `texture`, from a
// readback buffer, after `record`. Words, so 32-bit formats only.
template <typename F>
static bool texels_after(ID3D12Device *device, ID3D12Resource *texture, UINT subresource, F record,
                         std::vector<UINT> &texels) {
  D3D12_RESOURCE_DESC desc = texture->GetDesc();
  D3D12_PLACED_SUBRESOURCE_FOOTPRINT footprint = {};
  UINT rows = 0;
  UINT64 row_size = 0, total = 0;
  device->GetCopyableFootprints(&desc, subresource, 1, 0, &footprint, &rows, &row_size, &total);
  OneList one(device);
  ID3D12Resource *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, total);
  bool done = false;
  if (one.ok() && back) {
    record(one.list);
    D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
    from.pResource = texture;
    from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
    from.SubresourceIndex = subresource;
    to.pResource = back;
    to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    to.PlacedFootprint = footprint;
    one.list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
    void *mapped = nullptr;
    D3D12_RANGE whole = {0, (SIZE_T)total};
    if (one.run() && SUCCEEDED(back->Map(0, &whole, &mapped)) && mapped) {
      const auto &f = footprint.Footprint;
      texels.clear();
      for (UINT z = 0; z < f.Depth; z++)
        for (UINT y = 0; y < rows; y++)
          for (UINT x = 0; x < f.Width; x++) {
            UINT texel;
            memcpy(&texel, (const char *)mapped + ((z * rows + y) * (SIZE_T)f.RowPitch) + x * 4, 4);
            texels.push_back(texel);
          }
      back->Unmap(0, nullptr);
      done = true;
    }
  }
  if (back)
    back->Release();
  return done;
}

static const float kRed[4] = {1, 0, 0, 1}, kGreen[4] = {0, 1, 0, 1};
static const UINT kRedTexel = 0xff0000ff, kGreenTexel = 0xff00ff00;

// Calls Metal has nothing for are left out and counted, and the list they were
// recorded in still runs.
static void test_unsupported_calls(ID3D12Device *device) {
  const char *T = "unsupported_calls";
  ID3D12Resource *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 65536);
  ID3D12Resource *texture = make_texture(device, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  OneList one(device);
  ID3D12GraphicsCommandList2 *list = nullptr;
  if (one.ok())
    one.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list);
  CHECK(T, buffer && texture && targets && list);
  if (buffer && texture && targets && list) {
    CHECK(T, unsupported(DXMT_UNSUPPORTED_PREDICATION,
                         [&] { list->SetPredication(buffer, 0, D3D12_PREDICATION_OP_EQUAL_ZERO); }));
    CHECK(T, !unsupported(DXMT_UNSUPPORTED_ANY,
                          [&] { list->SetPredication(nullptr, 0, D3D12_PREDICATION_OP_EQUAL_ZERO); }));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_ATOMIC_COPY,
                         [&] { list->AtomicCopyBufferUINT(buffer, 0, buffer, 4, 0, nullptr, nullptr); }));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_ATOMIC_COPY,
                         [&] { list->AtomicCopyBufferUINT64(buffer, 0, buffer, 8, 0, nullptr, nullptr); }));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_VIEW_INSTANCING, [&] { list->SetViewInstanceMask(3); }));
    D3D12_SAMPLE_POSITION positions[4] = {{-4, -4}, {4, -4}, {-4, 4}, {4, 4}};
    CHECK(T, unsupported(DXMT_UNSUPPORTED_SAMPLE_POSITIONS, [&] { list->SetSamplePositions(4, 1, positions); }));
    CHECK(T, !unsupported(DXMT_UNSUPPORTED_ANY, [&] { list->SetSamplePositions(0, 0, nullptr); }));
    D3D12_TILED_RESOURCE_COORDINATE tile = {};
    D3D12_TILE_REGION_SIZE region = {1};
    CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] {
            list->CopyTiles(texture, &tile, &region, buffer, 0, D3D12_TILE_COPY_FLAG_NONE);
          }));
    D3D12_TEXTURE_COPY_LOCATION from = {}, to = {};
    from.pResource = to.pResource = buffer;
    from.Type = to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
    from.PlacedFootprint.Footprint = to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UNORM, 4, 4, 1, 256};
    to.PlacedFootprint.Offset = 4096;
    CHECK(T, unsupported(DXMT_UNSUPPORTED_COPY, [&] { list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr); }));
    CHECK(T, !unsupported(DXMT_UNSUPPORTED_ANY, [&] {
            list->SetMarker(0, "marker", 7);
            list->BeginEvent(0, "event", 6);
            list->EndEvent();
          }));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] {
            one.queue->UpdateTileMappings(texture, 1, &tile, &region, nullptr, 0, nullptr, nullptr, nullptr,
                                          D3D12_TILE_MAPPING_FLAG_NONE);
          }));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] {
            one.queue->CopyTileMappings(texture, &tile, texture, &tile, &region, D3D12_TILE_MAPPING_FLAG_NONE);
          }));
    UINT tiles = 1, subresources = 1;
    D3D12_PACKED_MIP_INFO packed = {1, 1, 1, 1};
    D3D12_TILE_SHAPE shape = {1, 1, 1};
    D3D12_SUBRESOURCE_TILING tiling = {};
    CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] {
            device->GetResourceTiling(texture, &tiles, &packed, &shape, &subresources, 0, &tiling);
          }));
    CHECK(T, !tiles && !subresources && !packed.NumTilesForPackedMips && !shape.WidthInTexels);

    const auto target = targets->GetCPUDescriptorHandleForHeapStart();
    D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
    rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rtv.ViewDimension = D3D12_RTV_DIMENSION_BUFFER;
    rtv.Buffer.NumElements = 16;
    CHECK(T, unsupported(DXMT_UNSUPPORTED_RENDER_TARGET_VIEW,
                         [&] { device->CreateRenderTargetView(buffer, &rtv, target); }));
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
    rtv.Texture2D = {0, 1};
    CHECK(T, unsupported(DXMT_UNSUPPORTED_RENDER_TARGET_VIEW,
                         [&] { device->CreateRenderTargetView(texture, &rtv, target); }));
    rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
    rtv.Texture2DArray = {0, 0, 1, 1};
    CHECK(T, unsupported(DXMT_UNSUPPORTED_RENDER_TARGET_VIEW,
                         [&] { device->CreateRenderTargetView(texture, &rtv, target); }));
    list->ClearRenderTargetView(target, kRed, 0, nullptr);

    IDXGIFactory2 *factory = nullptr;
    CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void **)&factory);
    CHECK(T, factory != nullptr);
    if (factory) {
      DXGI_SWAP_CHAIN_DESC1 sd = {};
      sd.Width = sd.Height = 64;
      sd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
      sd.SampleDesc.Count = 1;
      sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
      sd.BufferCount = 2;
      sd.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
      for (HWND window : {(HWND)0, (HWND)kRandomHandle}) {
        IDXGISwapChain1 *chain = nullptr;
        HRESULT hr = factory->CreateSwapChainForHwnd(one.queue, window, &sd, nullptr, nullptr, &chain);
        printf("[INFO] %s: swap chain for window %p, 0x%08x\n", T, (void *)window, (unsigned)hr);
        CHECK(T, FAILED(hr) && !chain);
      }
      factory->Release();
    }
    list->Release();
    CHECK(T, one.run());
  }
  for (IUnknown *object : {(IUnknown *)targets, (IUnknown *)texture, (IUnknown *)buffer})
    if (object)
      object->Release();
}

// A bundle's draw lands in the list that executes it. One that records a call
// bundles cannot make, is still recording, or is no bundle is left out.
static void test_bundle(ID3D12Device *device) {
  const char *T = "bundle";
  UINT pixel = 0;
  auto vs = with_texcoord_inputs(dxil_vs_crafted_usage_mask, dxil_vs_crafted_usage_mask_len);
  CHECK(T, draw_with_ps(device, T, dxil_ps_crafted_usage_mask, dxil_ps_crafted_usage_mask_len, &pixel, vs.data(),
                        vs.size(), kColourQuad, {}, {}, {}, true));
  printf("[INFO] %s: pixel 0x%08x\n", T, pixel);
  CHECK(T, pixel == 0xff669933);

  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *bundle = nullptr;
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, __uuidof(ID3D12CommandAllocator),
                                 (void **)&allocator);
  if (allocator)
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, allocator, nullptr,
                              __uuidof(ID3D12GraphicsCommandList), (void **)&bundle);
  ID3D12Resource *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256);
  OneList one(device), other(device);
  CHECK(T, bundle && buffer && one.ok() && other.ok());
  if (bundle && buffer && one.ok() && other.ok()) {
    auto declined = [&](ID3D12GraphicsCommandList *what) {
      return unsupported(DXMT_UNSUPPORTED_BUNDLE, [&] { one.list->ExecuteBundle(what); });
    };
    CHECK(T, declined(bundle));
    CHECK(T, declined(nullptr));
    CHECK(T, declined(other.list));
    CHECK(T, declined(one.list));
    CHECK(T, unsupported(DXMT_UNSUPPORTED_BUNDLE, [&] { bundle->CopyBufferRegion(buffer, 0, buffer, 128, 64); }));
    CHECK(T, FAILED(bundle->Close()));
    CHECK(T, declined(bundle));
    CHECK(T, SUCCEEDED(bundle->Reset(allocator, nullptr)));
    CHECK(T, SUCCEEDED(bundle->Close()));
    CHECK(T, FAILED(bundle->Close()));
    CHECK(T, !declined(bundle));
    // A queue takes no bundle.
    ID3D12CommandList *lists[] = {bundle};
    one.queue->ExecuteCommandLists(1, lists);
    CHECK(T, one.run());
  }
  for (IUnknown *object : {(IUnknown *)buffer, (IUnknown *)bundle, (IUnknown *)allocator})
    if (object)
      object->Release();
}

// A region lands where the call puts it. A region past the end, a minimum and
// integers, which Metal does not average, are left out.
static void test_resolve_region(ID3D12Device *device) {
  const char *T = "resolve_region";
  const auto flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  auto *multi = make_texture_array(device, 64, 64, 1, 1, 4, flags);
  auto *single = make_texture_array(device, 64, 64, 1, 1, 1, flags);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false);
  CHECK(T, multi && single && targets);
  if (multi && single && targets) {
    const auto from = targets->GetCPUDescriptorHandleForHeapStart();
    const auto to = at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, from, 1);
    device->CreateRenderTargetView(multi, nullptr, from);
    device->CreateRenderTargetView(single, nullptr, to);
    struct Case {
      const char *name;
      UINT x, y;
      D3D12_RECT rect;
      bool has_rect;
      D3D12_RESOLVE_MODE mode;
      DXGI_FORMAT format;
      UINT left, top, right, bottom;
    } cases[] = {
        {"a region", 16, 8, {4, 4, 36, 20}, true, D3D12_RESOLVE_MODE_AVERAGE, DXGI_FORMAT_R8G8B8A8_UNORM, 16, 8, 48, 24},
        {"the whole", 0, 0, {}, false, D3D12_RESOLVE_MODE_AVERAGE, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0, 64, 64},
        {"past the end", 48, 0, {0, 0, 32, 32}, true, D3D12_RESOLVE_MODE_AVERAGE, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0, 0,
         0},
        {"the minimum", 0, 0, {}, false, D3D12_RESOLVE_MODE_MIN, DXGI_FORMAT_R8G8B8A8_UNORM, 0, 0, 0, 0},
        {"integers", 0, 0, {}, false, D3D12_RESOLVE_MODE_AVERAGE, DXGI_FORMAT_R8G8B8A8_UINT, 0, 0, 0, 0},
    };
    for (auto &c : cases) {
      std::vector<UINT> texels;
      const uint64_t before = dxmt_unsupported_calls(DXMT_UNSUPPORTED_RESOLVE);
      bool ran = texels_after(device, single, 0, [&](ID3D12GraphicsCommandList *list) {
        list->ClearRenderTargetView(from, kGreen, 0, nullptr);
        list->ClearRenderTargetView(to, kRed, 0, nullptr);
        ID3D12GraphicsCommandList1 *list1 = nullptr;
        if (FAILED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList1), (void **)&list1)))
          return;
        D3D12_RECT rect = c.rect;
        list1->ResolveSubresourceRegion(single, 0, c.x, c.y, multi, 0, c.has_rect ? &rect : nullptr, c.format, c.mode);
        list1->Release();
      }, texels);
      CHECK(T, ran && texels.size() == 64 * 64);
      if (!ran || texels.size() != 64 * 64)
        continue;
      UINT wrong = 0, resolved = 0;
      for (UINT y = 0; y < 64; y++)
        for (UINT x = 0; x < 64; x++) {
          const bool in = x >= c.left && x < c.right && y >= c.top && y < c.bottom;
          wrong += texels[y * 64 + x] != (in ? kGreenTexel : kRedTexel);
          resolved += texels[y * 64 + x] == kGreenTexel;
        }
      printf("[INFO] %s: %s, %u texels resolved, %u wrong\n", T, c.name, resolved, wrong);
      CHECK(T, wrong == 0);
      CHECK(T, (dxmt_unsupported_calls(DXMT_UNSUPPORTED_RESOLVE) > before) == !c.right);
    }
  }
  for (IUnknown *object : {(IUnknown *)targets, (IUnknown *)single, (IUnknown *)multi})
    if (object)
      object->Release();
}

// View fields too wide for the bits a packed view key has, slices counted from
// the first one, and formats Metal casts to nothing: a clear through each view
// changes what D3D12 says and no more.
static void test_texture_view_fields(ID3D12Device *device) {
  const char *T = "texture_view_fields";
  auto *texture = make_texture_array(device, 16, 16, 4, 3, 1,
                                     D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET |
                                         D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false);
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  CHECK(T, texture && targets && cpu && visible);
  if (texture && targets && cpu && visible) {
    const auto whole = targets->GetCPUDescriptorHandleForHeapStart();
    const auto view = at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, whole, 1);
    struct Case {
      const char *name;
      DXGI_FORMAT format;
      D3D12_TEX2D_ARRAY_RTV range;
      // The slices of level 0 it clears.
      UINT first, count;
    } cases[] = {
        {"level 16", DXGI_FORMAT_R8G8B8A8_UNORM, {16, 0, 4, 0}, 0, 0},
        {"slice 4096", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 4096, 1, 0}, 0, 0},
        {"4097 slices", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 0, 4097, 0}, 0, 0},
        {"the rest from slice 2", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 2, ~0u, 0}, 2, 2},
        {"the rest from slice 4", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 4, ~0u, 0}, 0, 0},
        {"the rest from slice 4097", DXGI_FORMAT_R8G8B8A8_UNORM, {0, 4097, ~0u, 0}, 0, 0},
        {"128-bit texels", DXGI_FORMAT_R32G32B32A32_FLOAT, {0, 0, 4, 0}, 0, 0},
        {"blocks", DXGI_FORMAT_BC1_UNORM, {0, 0, 4, 0}, 0, 0},
        {"its sRGB twin", DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, {0, 1, 1, 0}, 1, 1},
    };
    for (auto &c : cases) {
      UINT wrong = 0;
      bool ran = true;
      for (UINT slice = 0; slice < 4; slice++) {
        std::vector<UINT> texels;
        ran = texels_after(device, texture, slice * 3, [&](ID3D12GraphicsCommandList *list) {
          D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
          rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
          rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2DARRAY;
          rtv.Texture2DArray = {0, 0, 4, 0};
          device->CreateRenderTargetView(texture, &rtv, whole);
          rtv.Format = c.format;
          rtv.Texture2DArray = c.range;
          device->CreateRenderTargetView(texture, &rtv, view);
          list->ClearRenderTargetView(whole, kRed, 0, nullptr);
          list->ClearRenderTargetView(view, kGreen, 0, nullptr);
        }, texels) && texels.size() == 256 && ran;
        const bool cleared = slice >= c.first && slice < c.first + c.count;
        for (UINT texel : texels)
          wrong += texel != (cleared ? kGreenTexel : kRedTexel);
      }
      printf("[INFO] %s: %s, %u texels wrong\n", T, c.name, wrong);
      CHECK(T, ran && wrong == 0);
    }

    const UINT green[4] = {0, 255, 0, 255};
    for (D3D12_TEX2D_ARRAY_UAV range : {D3D12_TEX2D_ARRAY_UAV{16, 0, 4, 0}, D3D12_TEX2D_ARRAY_UAV{0, 4096, 1, 0},
                                        D3D12_TEX2D_ARRAY_UAV{0, 0, ~0u, 0}}) {
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
      uav.Format = DXGI_FORMAT_R8G8B8A8_UINT;
      uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE2DARRAY;
      uav.Texture2DArray = range;
      device->CreateUnorderedAccessView(texture, nullptr, &uav, cpu->GetCPUDescriptorHandleForHeapStart());
      device->CopyDescriptorsSimple(1, visible->GetCPUDescriptorHandleForHeapStart(),
                                    cpu->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      std::vector<UINT> texels;
      bool ran = texels_after(device, texture, 0, [&](ID3D12GraphicsCommandList *list) {
        list->ClearRenderTargetView(whole, kRed, 0, nullptr);
        list->SetDescriptorHeaps(1, &visible);
        list->ClearUnorderedAccessViewUint(visible->GetGPUDescriptorHandleForHeapStart(),
                                           cpu->GetCPUDescriptorHandleForHeapStart(), texture, green, 0, nullptr);
      }, texels);
      const UINT expected = range.MipSlice || range.FirstArraySlice ? kRedTexel : kGreenTexel;
      CHECK(T, ran && texels.size() == 256 &&
                   std::all_of(texels.begin(), texels.end(), [&](UINT texel) { return texel == expected; }));
    }
  }
  for (IUnknown *object : {(IUnknown *)visible, (IUnknown *)cpu, (IUnknown *)targets, (IUnknown *)texture})
    if (object)
      object->Release();
}

// A render target view of a 3D texture's planes: those of its level and no
// others, which Metal does not check.
static void test_volume_target_planes(ID3D12Device *device) {
  const char *T = "volume_target_planes";
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  td.Width = td.Height = 16;
  td.DepthOrArraySize = 8;
  td.MipLevels = 2;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *texture = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&texture);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 2, false);
  CHECK(T, texture && targets);
  if (texture && targets) {
    const auto whole = targets->GetCPUDescriptorHandleForHeapStart();
    const auto view = at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, whole, 1);
    struct Case {
      D3D12_TEX3D_RTV range;
      UINT first, count;
    } cases[] = {
        {{0, 2, 3}, 2, 3},  {{0, 6, ~0u}, 6, 2}, {{1, 1, ~0u}, 1, 3}, {{0, 6, 4}, 0, 0},        {{0, 8, 1}, 0, 0},
        {{0, 8, ~0u}, 0, 0}, {{1, 4, 1}, 0, 0},   {{0, 0, 0}, 0, 0},   {{0, 0x7fffffff, 2}, 0, 0}, {{2, 0, 1}, 0, 0},
    };
    for (auto &c : cases) {
      const UINT level = c.range.MipSlice < 2 ? c.range.MipSlice : 0;
      std::vector<UINT> texels;
      bool ran = texels_after(device, texture, level, [&](ID3D12GraphicsCommandList *list) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
        rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        rtv.Texture3D = {level, 0, ~0u};
        device->CreateRenderTargetView(texture, &rtv, whole);
        rtv.Texture3D = c.range;
        device->CreateRenderTargetView(texture, &rtv, view);
        list->ClearRenderTargetView(whole, kRed, 0, nullptr);
        list->ClearRenderTargetView(view, kGreen, 0, nullptr);
      }, texels);
      const UINT side = 16 >> level, depth = 8 >> level;
      UINT wrong = 0;
      for (UINT i = 0; i < texels.size(); i++) {
        const UINT plane = i / (side * side);
        wrong += texels[i] != (plane >= c.first && plane < c.first + c.count ? kGreenTexel : kRedTexel);
      }
      printf("[INFO] %s: level %u, planes %u+%d, %u texels wrong\n", T, c.range.MipSlice, c.range.FirstWSlice,
             (int)c.range.WSize, wrong);
      CHECK(T, ran && texels.size() == side * side * depth && wrong == 0);
    }
  }
  for (IUnknown *object : {(IUnknown *)targets, (IUnknown *)texture})
    if (object)
      object->Release();
}

// An unordered access view of a 3D texture's planes from any first one: a clear
// through it reaches its planes and no others, and one past the level clears none.
static void test_volume_uav_planes(ID3D12Device *device) {
  const char *T = "volume_uav_planes";
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  td.Width = td.Height = 16;
  td.DepthOrArraySize = 8;
  td.MipLevels = 2;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET | D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *texture = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&texture);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  CHECK(T, texture && targets && cpu && visible);
  if (texture && targets && cpu && visible) {
    const auto whole = targets->GetCPUDescriptorHandleForHeapStart();
    struct Case {
      D3D12_TEX3D_UAV range;
      UINT first, count;
    } cases[] = {
        {{0, 2, 3}, 2, 3}, {{0, 6, ~0u}, 6, 2}, {{1, 1, ~0u}, 1, 3}, {{0, 0, ~0u}, 0, 8},
        {{0, 6, 4}, 0, 0}, {{0, 8, 1}, 0, 0},   {{1, 4, 1}, 0, 0},   {{0, 0, 0}, 0, 0},
    };
    for (auto &c : cases) {
      const UINT level = c.range.MipSlice;
      std::vector<UINT> texels;
      bool ran = texels_after(device, texture, level, [&](ID3D12GraphicsCommandList *list) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
        rtv.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE3D;
        rtv.Texture3D = {level, 0, ~0u};
        device->CreateRenderTargetView(texture, &rtv, whole);
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
        uav.ViewDimension = D3D12_UAV_DIMENSION_TEXTURE3D;
        uav.Texture3D = c.range;
        device->CreateUnorderedAccessView(texture, nullptr, &uav, cpu->GetCPUDescriptorHandleForHeapStart());
        device->CopyDescriptorsSimple(1, visible->GetCPUDescriptorHandleForHeapStart(),
                                      cpu->GetCPUDescriptorHandleForHeapStart(), D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        list->ClearRenderTargetView(whole, kRed, 0, nullptr);
        list->SetDescriptorHeaps(1, &visible);
        list->ClearUnorderedAccessViewFloat(visible->GetGPUDescriptorHandleForHeapStart(),
                                            cpu->GetCPUDescriptorHandleForHeapStart(), texture, kGreen, 0, nullptr);
      }, texels);
      const UINT side = 16 >> level, depth = 8 >> level;
      UINT wrong = 0;
      for (UINT i = 0; i < texels.size(); i++) {
        const UINT plane = i / (side * side);
        wrong += texels[i] != (plane >= c.first && plane < c.first + c.count ? kGreenTexel : kRedTexel);
      }
      printf("[INFO] %s: level %u, planes %u+%d, %u texels wrong\n", T, c.range.MipSlice, c.range.FirstWSlice,
             (int)c.range.WSize, wrong);
      CHECK(T, ran && texels.size() == side * side * depth && wrong == 0);
    }
  }
  for (IUnknown *object : {(IUnknown *)visible, (IUnknown *)cpu, (IUnknown *)targets, (IUnknown *)texture})
    if (object)
      object->Release();
}

// Every DXGI format as a view of textures and a buffer of every kind Metal
// distinguishes, made and cleared: Metal ends the process on a view it refuses,
// so getting to the end is the test.
static void test_every_view_format(ID3D12Device *device) {
  const char *T = "every_view_format";
  const auto target = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET, depth = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL,
             write = D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS;
  struct Case {
    DXGI_FORMAT format;
    D3D12_RESOURCE_FLAGS flags;
  } cases[] = {
      {DXGI_FORMAT_R32G32B32A32_TYPELESS, target | write}, {DXGI_FORMAT_R16G16B16A16_TYPELESS, target | write},
      {DXGI_FORMAT_R32G32_TYPELESS, target | write},       {DXGI_FORMAT_R10G10B10A2_TYPELESS, target | write},
      {DXGI_FORMAT_R11G11B10_FLOAT, target | write},       {DXGI_FORMAT_R8G8B8A8_TYPELESS, target | write},
      {DXGI_FORMAT_B8G8R8A8_TYPELESS, target | write},     {DXGI_FORMAT_B8G8R8X8_TYPELESS, target},
      {DXGI_FORMAT_R32_TYPELESS, target | write},          {DXGI_FORMAT_R32_TYPELESS, depth},
      {DXGI_FORMAT_R32G8X24_TYPELESS, depth},              {DXGI_FORMAT_R24G8_TYPELESS, depth},
      {DXGI_FORMAT_R16_TYPELESS, target | write},          {DXGI_FORMAT_R16_TYPELESS, depth},
      {DXGI_FORMAT_R8G8_TYPELESS, target | write},         {DXGI_FORMAT_R8_TYPELESS, target | write},
      {DXGI_FORMAT_R9G9B9E5_SHAREDEXP, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_B5G6R5_UNORM, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_B5G5R5A1_UNORM, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_B4G4R4A4_UNORM, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_R8G8_B8G8_UNORM, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_BC1_TYPELESS, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_BC3_TYPELESS, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_BC6H_TYPELESS, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_BC7_TYPELESS, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_UNKNOWN, write},
  };
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  auto *depths = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 2, true);
  CHECK(T, targets && depths && cpu && visible);
  UINT made = 0, ended = 0;
  for (auto &c : cases) {
    const bool is_buffer = c.format == DXGI_FORMAT_UNKNOWN;
    ID3D12Resource *resource = is_buffer ? make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 65536, c.flags)
                                         : make_texture(device, c.format, c.flags);
    OneList one(device);
    if (!resource || !one.ok() || !visible) {
      printf("[INFO] %s: no resource of format %u\n", T, (unsigned)c.format);
      if (resource)
        resource->Release();
      continue;
    }
    made++;
    one.list->SetDescriptorHeaps(1, &visible);
    const auto rtv_at = targets->GetCPUDescriptorHandleForHeapStart();
    const auto dsv_at = depths->GetCPUDescriptorHandleForHeapStart();
    const auto uav_at = cpu->GetCPUDescriptorHandleForHeapStart();
    const auto srv_at = at(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, uav_at, 1);
    for (UINT f = 0; f <= 191; f++) {
      const auto format = (DXGI_FORMAT)f;
      D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
      srv.Format = format;
      srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
      srv.ViewDimension = is_buffer ? D3D12_SRV_DIMENSION_BUFFER : D3D12_SRV_DIMENSION_TEXTURE2D;
      if (is_buffer)
        srv.Buffer.NumElements = 16;
      else
        srv.Texture2D.MipLevels = 1;
      device->CreateShaderResourceView(resource, &srv, srv_at);
      if (c.flags & write) {
        D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
        uav.Format = format;
        uav.ViewDimension = is_buffer ? D3D12_UAV_DIMENSION_BUFFER : D3D12_UAV_DIMENSION_TEXTURE2D;
        if (is_buffer)
          uav.Buffer.NumElements = 16;
        device->CreateUnorderedAccessView(resource, nullptr, &uav, uav_at);
        device->CopyDescriptorsSimple(1, visible->GetCPUDescriptorHandleForHeapStart(), uav_at,
                                      D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
        const UINT words[4] = {1, 2, 3, 4};
        const float floats[4] = {0.1f, 0.2f, 0.3f, 0.4f};
        const auto gpu = visible->GetGPUDescriptorHandleForHeapStart();
        one.list->ClearUnorderedAccessViewUint(gpu, uav_at, resource, words, 0, nullptr);
        one.list->ClearUnorderedAccessViewFloat(gpu, uav_at, resource, floats, 0, nullptr);
      }
      if (c.flags & target) {
        D3D12_RENDER_TARGET_VIEW_DESC rtv = {};
        rtv.Format = format;
        rtv.ViewDimension = D3D12_RTV_DIMENSION_TEXTURE2D;
        device->CreateRenderTargetView(resource, &rtv, rtv_at);
        one.list->ClearRenderTargetView(rtv_at, kRed, 0, nullptr);
      }
      if (c.flags & depth) {
        D3D12_DEPTH_STENCIL_VIEW_DESC dsv = {};
        dsv.Format = format;
        dsv.ViewDimension = D3D12_DSV_DIMENSION_TEXTURE2D;
        device->CreateDepthStencilView(resource, &dsv, dsv_at);
        one.list->ClearDepthStencilView(dsv_at, D3D12_CLEAR_FLAG_DEPTH | D3D12_CLEAR_FLAG_STENCIL, 1, 0, 0, nullptr);
      }
    }
    ended += one.run();
    resource->Release();
  }
  printf("[INFO] %s: %u resources, %u lists ran\n", T, made, ended);
  CHECK(T, made > 20 && ended == made);
  for (IUnknown *object : {(IUnknown *)visible, (IUnknown *)cpu, (IUnknown *)depths, (IUnknown *)targets})
    if (object)
      object->Release();
}

// Clears far into a buffer: a raw one at 2 GiB, whose byte offset no LONG
// holds, a typed one in the last of the 2^28 texels a Metal texel buffer has,
// and one past them, which is a null view.
static void test_large_buffer_views(ID3D12Device *device) {
  const char *T = "large_buffer_views";
  const UINT64 far = 1ull << 31;
  auto *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, far + 256, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *cpu = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, false);
  auto *visible = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  CHECK(T, buffer && cpu && visible);
  if (buffer && cpu && visible) {
    const auto slot = cpu->GetCPUDescriptorHandleForHeapStart();
    // All of it in one-byte texels: 2^31 of them, eight times Metal's limit.
    D3D12_SHADER_RESOURCE_VIEW_DESC srv = {};
    srv.Format = DXGI_FORMAT_R8_UNORM;
    srv.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
    srv.ViewDimension = D3D12_SRV_DIMENSION_BUFFER;
    srv.Buffer.NumElements = (UINT)far;
    device->CreateShaderResourceView(buffer, &srv, slot);

    struct Case {
      const char *name;
      bool raw;
      UINT first;
      UINT value;
    } cases[] = {
        {"raw at 2 GiB", true, 1u << 29, 7},
        {"typed, the last texels", false, (1u << 28) - 16, 7},
        {"typed at 2 GiB", false, 1u << 29, 0},
    };
    for (auto &c : cases) {
      const bool raw = c.raw;
      const UINT64 offset = c.first * 4ull;
      D3D12_UNORDERED_ACCESS_VIEW_DESC uav = {};
      uav.Format = raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_R32_UINT;
      uav.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
      uav.Buffer.FirstElement = c.first;
      uav.Buffer.NumElements = 16;
      uav.Buffer.Flags = raw ? D3D12_BUFFER_UAV_FLAG_RAW : D3D12_BUFFER_UAV_FLAG_NONE;
      device->CreateUnorderedAccessView(buffer, nullptr, &uav, slot);
      device->CopyDescriptorsSimple(1, visible->GetCPUDescriptorHandleForHeapStart(), slot,
                                    D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV);
      OneList one(device);
      auto *zeros = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
      auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
      void *mapped = nullptr;
      CHECK(T, one.ok() && zeros && back && SUCCEEDED(zeros->Map(0, nullptr, &mapped)));
      if (one.ok() && back && mapped) {
        memset(mapped, 0, 256);
        const UINT value[4] = {7, 7, 7, 7};
        one.list->CopyBufferRegion(buffer, offset, zeros, 0, 256);
        one.list->SetDescriptorHeaps(1, &visible);
        one.list->ClearUnorderedAccessViewUint(visible->GetGPUDescriptorHandleForHeapStart(), slot, buffer, value, 0,
                                               nullptr);
        one.list->CopyBufferRegion(back, 0, buffer, offset, 256);
        D3D12_RANGE whole = {0, 256};
        UINT wrong = 64;
        UINT *words = nullptr;
        if (one.run() && SUCCEEDED(back->Map(0, &whole, (void **)&words))) {
          wrong = 0;
          for (UINT i = 0; i < 64; i++)
            wrong += words[i] != (i < 16 ? c.value : 0u);
        }
        printf("[INFO] %s: %s, %u words wrong\n", T, c.name, wrong);
        CHECK(T, wrong == 0);
      }
      for (auto *object : {zeros, back})
        if (object)
          object->Release();
    }
  }
  for (IUnknown *object : {(IUnknown *)visible, (IUnknown *)cpu, (IUnknown *)buffer})
    if (object)
      object->Release();
}

// Each logic op between ps_logic_uint.hlsl's a, drawn first, and b, in an integer target.
static void test_logic_op(ID3D12Device *device) {
  const char *T = "logic_op";
  D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options)));
  auto logic_op_format = [&](DXGI_FORMAT format) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT data = {format};
    device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof data);
    return !!(data.Support2 & D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP);
  };
  CHECK(T, logic_op_format(DXGI_FORMAT_R8G8B8A8_UINT) == !!options.OutputMergerLogicOp);
  CHECK(T, !logic_op_format(DXGI_FORMAT_R8G8B8A8_UNORM));

  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                (void **)&rs);
    blob->Release();
  }
  auto pipeline = [&](const unsigned char *ps, unsigned length, int op, bool blend = false) {
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = rs;
    desc.VS = {dxil_vs_vertex_id, dxil_vs_vertex_id_len};
    desc.PS = {ps, length};
    auto &target = desc.BlendState.RenderTarget[0];
    target.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    target.SrcBlend = target.SrcBlendAlpha = D3D12_BLEND_ONE;
    target.BlendOp = target.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    target.BlendEnable = blend;
    target.LogicOpEnable = op >= 0;
    target.LogicOp = op >= 0 ? (D3D12_LOGIC_OP)op : D3D12_LOGIC_OP_NOOP;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UINT;
    desc.SampleDesc.Count = 1;
    ID3D12PipelineState *pso = nullptr;
    device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
    return pso;
  };
  ID3D12PipelineState *both = pipeline(dxbc_ps_logic_uint_b, dxbc_ps_logic_uint_b_len, D3D12_LOGIC_OP_XOR, true);
  CHECK(T, !both);
  if (both)
    both->Release();
  if (!rs || !options.OutputMergerLogicOp) {
    if (rs)
      rs->Release();
    return;
  }

  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = td.Height = 4;
  td.DepthOrArraySize = td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UINT;
  td.SampleDesc.Count = 1;
  td.Flags = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Width = 256 * 4;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  D3D12_HEAP_PROPERTIES defaults = {D3D12_HEAP_TYPE_DEFAULT}, readback = {D3D12_HEAP_TYPE_READBACK};
  ID3D12Resource *target = nullptr, *dst = nullptr;
  device->CreateCommittedResource(&defaults, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_RENDER_TARGET, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&target);
  device->CreateCommittedResource(&readback, D3D12_HEAP_FLAG_NONE, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&dst);
  ID3D12DescriptorHeap *heap = nullptr;
  D3D12_DESCRIPTOR_HEAP_DESC hd = {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1};
  device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
  ID3D12CommandQueue *queue = nullptr;
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *list = nullptr;
  ID3D12Fence *fence = nullptr;
  D3D12_COMMAND_QUEUE_DESC qd = {D3D12_COMMAND_LIST_TYPE_DIRECT};
  device->CreateCommandQueue(&qd, __uuidof(ID3D12CommandQueue), (void **)&queue);
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_DIRECT, __uuidof(ID3D12CommandAllocator), (void **)&allocator);
  device->CreateFence(0, D3D12_FENCE_FLAG_NONE, __uuidof(ID3D12Fence), (void **)&fence);
  ID3D12PipelineState *plain = pipeline(dxbc_ps_logic_uint_a, dxbc_ps_logic_uint_a_len, -1);
  CHECK(T, target && dst && heap && queue && allocator && fence && plain);
  if (target && dst && heap && queue && allocator && fence && plain) {
    D3D12_CPU_DESCRIPTOR_HANDLE rtv = heap->GetCPUDescriptorHandleForHeapStart();
    device->CreateRenderTargetView(target, nullptr, rtv);
    const UINT s = 0x550F3C3Cu, d = 0xFFAA0FF0u;
    const UINT expected[] = {0,      ~0u,      s,       ~s,      d,       ~d,      s & d,  ~(s & d),
                             s | d,  ~(s | d), s ^ d,   ~(s ^ d), s & ~d, ~s & d, s | ~d, ~s | d};
    UINT wrong = 0;
    for (int op = D3D12_LOGIC_OP_CLEAR; op <= D3D12_LOGIC_OP_OR_INVERTED; op++) {
      ID3D12PipelineState *pso = pipeline(dxbc_ps_logic_uint_b, dxbc_ps_logic_uint_b_len, op);
      CHECK(T, pso != nullptr);
      if (!pso)
        continue;
      if (list)
        list->Reset(allocator, nullptr);
      else
        device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, allocator, nullptr,
                                  __uuidof(ID3D12GraphicsCommandList), (void **)&list);
      D3D12_VIEWPORT viewport = {0, 0, 4, 4, 0, 1};
      D3D12_RECT scissor = {0, 0, 4, 4};
      list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      list->RSSetViewports(1, &viewport);
      list->RSSetScissorRects(1, &scissor);
      list->SetGraphicsRootSignature(rs);
      list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
      for (auto *each : {plain, pso}) {
        list->SetPipelineState(each);
        list->DrawInstanced(4, 1, 0, 0);
      }
      D3D12_RESOURCE_BARRIER barrier = {};
      barrier.Transition = {target, 0, D3D12_RESOURCE_STATE_RENDER_TARGET, D3D12_RESOURCE_STATE_COPY_SOURCE};
      list->ResourceBarrier(1, &barrier);
      D3D12_TEXTURE_COPY_LOCATION from = {target}, to = {dst};
      from.Type = D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX;
      to.Type = D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT;
      to.PlacedFootprint.Footprint = {DXGI_FORMAT_R8G8B8A8_UINT, 4, 4, 1, 256};
      list->CopyTextureRegion(&to, 0, 0, 0, &from, nullptr);
      barrier.Transition = {target, 0, D3D12_RESOURCE_STATE_COPY_SOURCE, D3D12_RESOURCE_STATE_RENDER_TARGET};
      list->ResourceBarrier(1, &barrier);
      CHECK(T, SUCCEEDED(list->Close()));
      ID3D12CommandList *lists[] = {list};
      queue->ExecuteCommandLists(1, lists);
      const UINT64 value = op + 1;
      queue->Signal(fence, value);
      for (int i = 0; i < 500 && fence->GetCompletedValue() < value; i++)
        std::this_thread::sleep_for(std::chrono::milliseconds(10));
      CHECK(T, fence->GetCompletedValue() >= value);
      allocator->Reset();
      UINT *mapped = nullptr;
      D3D12_RANGE all = {0, 256 * 4};
      dst->Map(0, &all, (void **)&mapped);
      const UINT got = mapped ? mapped[256 / 4 + 1] : 0;
      dst->Unmap(0, nullptr);
      if (got != expected[op])
        printf("[INFO] %s: op %d gave %08x, not %08x\n", T, op, got, expected[op]);
      wrong += got != expected[op];
      pso->Release();
    }
    printf("[INFO] %s: %u of 16 ops wrong\n", T, wrong);
    CHECK(T, wrong == 0);
  }
  for (IUnknown *object : {(IUnknown *)plain, (IUnknown *)fence, (IUnknown *)list, (IUnknown *)allocator,
                           (IUnknown *)queue, (IUnknown *)heap, (IUnknown *)dst, (IUnknown *)target, (IUnknown *)rs})
    if (object)
      object->Release();
}

// What CheckFeatureSupport claims, a call then does.
static void test_format_support(ID3D12Device *device) {
  const char *T = "format_support";
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, nullptr, sizeof(D3D12_FEATURE_DATA_FORMAT_SUPPORT)) ==
               E_INVALIDARG);
  auto support = [&](DXGI_FORMAT format) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT data = {format};
    device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &data, sizeof data);
    return data;
  };
  UINT targets = 0, refused_targets = 0, claims = 0;
  for (UINT f = 1; f <= 191; f++) {
    const auto data = support((DXGI_FORMAT)f);
    claims += !!(data.Support2 & (D3D12_FORMAT_SUPPORT2_TILED | D3D12_FORMAT_SUPPORT2_MULTIPLANE_OVERLAY));
    // Logic ops take integer targets, which Metal doesn't blend.
    claims += (data.Support2 & D3D12_FORMAT_SUPPORT2_OUTPUT_MERGER_LOGIC_OP) &&
              (data.Support1 & D3D12_FORMAT_SUPPORT1_BLENDABLE);
    claims += !!(data.Support1 & (D3D12_FORMAT_SUPPORT1_DECODER_OUTPUT | D3D12_FORMAT_SUPPORT1_VIDEO_PROCESSOR_OUTPUT |
                                  D3D12_FORMAT_SUPPORT1_VIDEO_PROCESSOR_INPUT | D3D12_FORMAT_SUPPORT1_VIDEO_ENCODER));
    if (!(data.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET) || !(data.Support1 & D3D12_FORMAT_SUPPORT1_TEXTURE2D))
      continue;
    auto *texture = make_texture(device, (DXGI_FORMAT)f, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    targets++;
    refused_targets += !texture;
    if (texture)
      texture->Release();
  }
  printf("[INFO] %s: %u render target formats, %u refused as a texture\n", T, targets, refused_targets);
  CHECK(T, claims == 0);
  CHECK(T, targets > 20 && refused_targets == 0);
  const UINT bc7 = support(DXGI_FORMAT_BC7_UNORM).Support1;
  CHECK(T, (bc7 & D3D12_FORMAT_SUPPORT1_TEXTURE2D) && (bc7 & D3D12_FORMAT_SUPPORT1_SHADER_SAMPLE));
  CHECK(T, !(bc7 & (D3D12_FORMAT_SUPPORT1_RENDER_TARGET | D3D12_FORMAT_SUPPORT1_BLENDABLE | D3D12_FORMAT_SUPPORT1_BUFFER |
                    D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE)));
  CHECK(T, support(DXGI_FORMAT_R8G8B8A8_UNORM).Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE);
  CHECK(T, !(support(DXGI_FORMAT_R8G8B8A8_UINT).Support1 & D3D12_FORMAT_SUPPORT1_MULTISAMPLE_RESOLVE));

  D3D12_FEATURE_DATA_MULTISAMPLE_QUALITY_LEVELS levels = {DXGI_FORMAT_R8G8B8A8_UNORM, 4};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof levels)) &&
               levels.NumQualityLevels == 1);
  levels.Flags = D3D12_MULTISAMPLE_QUALITY_LEVELS_FLAG_TILED_RESOURCE;
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_MULTISAMPLE_QUALITY_LEVELS, &levels, sizeof levels)) &&
               levels.NumQualityLevels == 0);
  D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options)) &&
               options.TiledResourcesTier == D3D12_TILED_RESOURCES_TIER_NOT_SUPPORTED);
}

// Every feature the header names gets an answer: what DXMT has no code for is given as not supported, with the other
// sizes and unknown features refused.
static void test_feature_support(ID3D12Device *device) {
  const char *T = "feature_support";
  struct {
    D3D12_FEATURE feature;
    UINT size;
    UINT inputs; // leading bytes the caller fills, here with 0
  } unsupported[] = {
      {D3D12_FEATURE_D3D12_OPTIONS5, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS5), 0},
      {D3D12_FEATURE_D3D12_OPTIONS6, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS6), 0},
      {D3D12_FEATURE_D3D12_OPTIONS8, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS8), 0},
      {D3D12_FEATURE_D3D12_OPTIONS9, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS9), 0},
      {D3D12_FEATURE_D3D12_OPTIONS10, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS10), 0},
      {D3D12_FEATURE_D3D12_OPTIONS11, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS11), 0},
      {D3D12_FEATURE_D3D12_OPTIONS13, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS13), 0},
      {D3D12_FEATURE_D3D12_OPTIONS14, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS14), 0},
      {D3D12_FEATURE_D3D12_OPTIONS15, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS15), 0},
      {D3D12_FEATURE_D3D12_OPTIONS17, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS17), 0},
      {D3D12_FEATURE_D3D12_OPTIONS18, sizeof(D3D12_FEATURE_DATA_D3D12_OPTIONS18), 0},
      {D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_SUPPORT, sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_SUPPORT),
       4},
      {D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPE_COUNT,
       sizeof(D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPE_COUNT), 4},
      {D3D12_FEATURE_EXISTING_HEAPS, sizeof(D3D12_FEATURE_DATA_EXISTING_HEAPS), 0},
      {D3D12_FEATURE_SERIALIZATION, sizeof(D3D12_FEATURE_DATA_SERIALIZATION), 4},
      {D3D12_FEATURE_CROSS_NODE, sizeof(D3D12_FEATURE_DATA_CROSS_NODE), 0},
      {D3D12_FEATURE_DISPLAYABLE, sizeof(D3D12_FEATURE_DATA_DISPLAYABLE), 0},
  };
  for (const auto &u : unsupported) {
    alignas(8) unsigned char data[64];
    auto reset = [&] {
      memset(data, 0xff, sizeof data);
      memset(data, 0, u.inputs);
    };
    reset();
    const HRESULT hr = device->CheckFeatureSupport(u.feature, data, u.size);
    const bool answered = hr == S_OK && std::all_of(data, data + u.size, [](unsigned char b) { return !b; }) &&
                          std::all_of(data + u.size, data + sizeof data, [](unsigned char b) { return b == 0xff; });
    if (!answered)
      printf("[INFO] %s: feature %u, 0x%08x\n", T, (UINT)u.feature, (UINT)hr);
    CHECK(T, answered);
    for (UINT size : {0u, u.size - 1, u.size + 1, u.size + 4}) {
      reset();
      CHECK(T, device->CheckFeatureSupport(u.feature, data, size) == E_INVALIDARG);
      CHECK(T, std::all_of(data + u.inputs, data + sizeof data, [](unsigned char b) { return b == 0xff; }));
    }
    CHECK(T, device->CheckFeatureSupport(u.feature, nullptr, u.size) == E_INVALIDARG);
  }

  struct {
    D3D12_COMMAND_LIST_TYPE type;
    UINT priority;
    BOOL supported;
  } priorities[] = {
      {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, TRUE},
      {D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, TRUE},
      {D3D12_COMMAND_LIST_TYPE_COPY, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, TRUE},
      {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_HIGH, FALSE},
      {D3D12_COMMAND_LIST_TYPE_DIRECT, D3D12_COMMAND_QUEUE_PRIORITY_GLOBAL_REALTIME, FALSE},
      {D3D12_COMMAND_LIST_TYPE_BUNDLE, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, FALSE},
      {(D3D12_COMMAND_LIST_TYPE)77, D3D12_COMMAND_QUEUE_PRIORITY_NORMAL, FALSE},
  };
  for (const auto &p : priorities) {
    D3D12_FEATURE_DATA_COMMAND_QUEUE_PRIORITY data = {p.type, p.priority, 2};
    CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &data, sizeof data) == S_OK &&
                 data.PriorityForTypeIsSupported == p.supported);
    CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_COMMAND_QUEUE_PRIORITY, &data, sizeof data - 4) ==
                 E_INVALIDARG);
  }

  GUID untouched = {0x12345678};
  D3D12_FEATURE_DATA_PROTECTED_RESOURCE_SESSION_TYPES types = {0, 0, &untouched};
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPES, &types, sizeof types) == S_OK);
  types.Count = 1;
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_PROTECTED_RESOURCE_SESSION_TYPES, &types, sizeof types) ==
               E_INVALIDARG);
  CHECK(T, untouched.Data1 == 0x12345678);
  D3D12_FEATURE_DATA_QUERY_META_COMMAND meta = {};
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_QUERY_META_COMMAND, &meta, sizeof meta) == E_INVALIDARG);
  D3D12_FEATURE_DATA_SERIALIZATION node = {1};
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_SERIALIZATION, &node, sizeof node) == E_INVALIDARG);
  D3D12_FEATURE_DATA_D3D12_OPTIONS options = {};
  CHECK(T, device->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS, &options, sizeof options) == S_OK &&
               !options.StandardSwizzle64KBSupported);

  UINT64 data[8] = {};
  for (UINT unknown : {9u, 11u, 13u, 17u, 26u, 29u, 35u, 38u, 48u, 1000u, 0xFFFFu, ~0u})
    CHECK(T, FAILED(device->CheckFeatureSupport((D3D12_FEATURE)unknown, data, sizeof data)));
}

// A pipeline whose counts or enums DXMT's tables do not hold, or whose formats are no colour target's, makes no
// pipeline, and one forced to more samples than the device has draws with those it has.
static void test_pipeline_fields(ID3D12Device *device) {
  const char *T = "pipeline_fields";
  D3D12_ROOT_SIGNATURE_DESC rsd = {};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  CHECK(T, SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)));
  CHECK(T, blob && SUCCEEDED(device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(),
                                                         __uuidof(ID3D12RootSignature), (void **)&rs)));
  D3D12_GRAPHICS_PIPELINE_STATE_DESC good = {};
  good.pRootSignature = rs;
  good.VS = {dxil_vs_unread_input, dxil_vs_unread_input_len};
  good.PS = {dxil_ps_unread_input, dxil_ps_unread_input_len};
  for (auto &target : good.BlendState.RenderTarget)
    target = {FALSE, FALSE, D3D12_BLEND_ONE, D3D12_BLEND_ZERO, D3D12_BLEND_OP_ADD, D3D12_BLEND_ONE, D3D12_BLEND_ZERO,
              D3D12_BLEND_OP_ADD, D3D12_LOGIC_OP_NOOP, D3D12_COLOR_WRITE_ENABLE_ALL};
  good.SampleMask = UINT_MAX;
  good.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
  good.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
  good.RasterizerState.DepthClipEnable = TRUE;
  good.DepthStencilState.DepthFunc = D3D12_COMPARISON_FUNC_LESS;
  good.DepthStencilState.FrontFace = {D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP, D3D12_STENCIL_OP_KEEP,
                                      D3D12_COMPARISON_FUNC_ALWAYS};
  good.DepthStencilState.BackFace = good.DepthStencilState.FrontFace;
  good.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
  good.NumRenderTargets = 1;
  good.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
  good.SampleDesc.Count = 1;

  using Desc = D3D12_GRAPHICS_PIPELINE_STATE_DESC;
  auto create = [&](const Desc &desc, ID3D12PipelineState **out = nullptr) {
    ID3D12PipelineState *pso = nullptr;
    const HRESULT hr = device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
    if (out)
      *out = pso;
    else if (pso)
      pso->Release();
    return hr;
  };
  auto blend = [](Desc &d) -> auto & {
    d.BlendState.RenderTarget[0].BlendEnable = TRUE;
    return d.BlendState.RenderTarget[0];
  };
  auto stencil = [](Desc &d) -> auto & {
    d.DepthStencilState.StencilEnable = TRUE;
    return d.DepthStencilState.BackFace;
  };
  const struct {
    const char *name;
    HRESULT expected;
    std::function<void(Desc &)> change;
  } cases[] = {
      {"as it is", S_OK, [](Desc &) {}},
      {"9 targets", E_INVALIDARG, [](Desc &d) { d.NumRenderTargets = 9; }},
      {"33 targets", E_INVALIDARG, [](Desc &d) { d.NumRenderTargets = 33; }},
      {"2^32 - 1 targets", E_INVALIDARG, [](Desc &d) { d.NumRenderTargets = ~0u; }},
      {"write mask 255", S_OK, [](Desc &d) { d.BlendState.RenderTarget[0].RenderTargetWriteMask = 0xff; }},
      {"blending", S_OK, [&](Desc &d) { blend(d); }},
      {"blend 22", E_INVALIDARG, [&](Desc &d) { blend(d).SrcBlend = (D3D12_BLEND)22; }},
      {"blend 200", E_INVALIDARG, [&](Desc &d) { blend(d).DestBlend = (D3D12_BLEND)200; }},
      {"alpha blend 20", E_INVALIDARG, [&](Desc &d) { blend(d).SrcBlendAlpha = (D3D12_BLEND)20; }},
      {"alpha blend -1", E_INVALIDARG, [&](Desc &d) { blend(d).DestBlendAlpha = (D3D12_BLEND)-1; }},
      {"blend op 6", E_INVALIDARG, [&](Desc &d) { blend(d).BlendOp = (D3D12_BLEND_OP)6; }},
      {"alpha blend op 70000", E_INVALIDARG, [&](Desc &d) { blend(d).BlendOpAlpha = (D3D12_BLEND_OP)70000; }},
      {"blend 200, not blending", S_OK, [](Desc &d) { d.BlendState.RenderTarget[0].SrcBlend = (D3D12_BLEND)200; }},
      {"depth function 9", E_INVALIDARG,
       [](Desc &d) {
         d.DepthStencilState.DepthEnable = TRUE;
         d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)9;
       }},
      {"depth function 70000, no depth", S_OK,
       [](Desc &d) { d.DepthStencilState.DepthFunc = (D3D12_COMPARISON_FUNC)70000; }},
      {"stencil", S_OK, [&](Desc &d) { stencil(d); }},
      {"stencil op 9", E_INVALIDARG, [&](Desc &d) { stencil(d).StencilPassOp = (D3D12_STENCIL_OP)9; }},
      {"stencil fail op 200", E_INVALIDARG, [&](Desc &d) { stencil(d).StencilFailOp = (D3D12_STENCIL_OP)200; }},
      {"stencil depth fail op 200", E_INVALIDARG,
       [&](Desc &d) { stencil(d).StencilDepthFailOp = (D3D12_STENCIL_OP)200; }},
      {"stencil function 70000", E_INVALIDARG,
       [&](Desc &d) { stencil(d).StencilFunc = (D3D12_COMPARISON_FUNC)70000; }},
      {"3 forced samples", E_INVALIDARG, [](Desc &d) { d.RasterizerState.ForcedSampleCount = 3; }},
      {"32 forced samples", E_INVALIDARG, [](Desc &d) { d.RasterizerState.ForcedSampleCount = 32; }},
  };
  for (const auto &c : cases) {
    Desc desc = good;
    c.change(desc);
    const HRESULT hr = create(desc);
    if (hr != c.expected)
      printf("[INFO] %s: %s, 0x%08x\n", T, c.name, (UINT)hr);
    CHECK(T, hr == c.expected);
  }

  UINT made = 0, refused = 0, wrong = 0;
  for (UINT f = 1; f <= 191; f++) {
    D3D12_FEATURE_DATA_FORMAT_SUPPORT support = {(DXGI_FORMAT)f};
    if (FAILED(device->CheckFeatureSupport(D3D12_FEATURE_FORMAT_SUPPORT, &support, sizeof support)))
      continue;
    Desc desc = good;
    desc.RTVFormats[0] = (DXGI_FORMAT)f;
    const HRESULT hr = create(desc);
    made += SUCCEEDED(hr);
    refused += hr == E_INVALIDARG;
    if ((hr == E_INVALIDARG) == !!(support.Support1 & D3D12_FORMAT_SUPPORT1_RENDER_TARGET)) {
      printf("[INFO] %s: target format %u, 0x%08x\n", T, f, (UINT)hr);
      wrong++;
    }
  }
  printf("[INFO] %s: %u formats drawn to, %u refused\n", T, made, refused);
  CHECK(T, made > 20 && refused > 20 && wrong == 0);

  for (UINT samples : {1u, 2u, 4u, 8u, 16u}) {
    Desc desc = good;
    desc.NumRenderTargets = 0;
    desc.RTVFormats[0] = DXGI_FORMAT_UNKNOWN;
    desc.RasterizerState.ForcedSampleCount = samples;
    ID3D12PipelineState *pso = nullptr;
    CHECK(T, SUCCEEDED(create(desc, &pso)));
    OneList one(device);
    if (pso && one.ok()) {
      const D3D12_VIEWPORT viewport = {0, 0, 4, 4, 0, 1};
      const D3D12_RECT scissor = {0, 0, 4, 4};
      one.list->SetPipelineState(pso);
      one.list->SetGraphicsRootSignature(rs);
      one.list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
      one.list->RSSetViewports(1, &viewport);
      one.list->RSSetScissorRects(1, &scissor);
      one.list->DrawInstanced(3, 1, 0, 0);
      CHECK(T, one.run());
    }
    if (pso)
      pso->Release();
  }
  CHECK(T, device->GetDeviceRemovedReason() == S_OK);
  for (IUnknown *object : {(IUnknown *)blob, (IUnknown *)rs})
    if (object)
      object->Release();
}

// Copies that leave a buffer, a footprint or a subresource change nothing, and the ones up to the end are made.
static void test_copy_bounds(ID3D12Device *device) {
  const char *T = "copy_bounds";
  constexpr UINT64 kSize = 4096;
  auto *pattern = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kSize);
  auto *target = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, kSize);
  auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, kSize);
  auto *texture = make_texture(device, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_NONE);
  auto *blocks = make_texture(device, DXGI_FORMAT_BC1_UNORM, D3D12_RESOURCE_FLAG_NONE);
  UINT *words = nullptr;
  CHECK(T, pattern && target && back && texture && blocks && SUCCEEDED(pattern->Map(0, nullptr, (void **)&words)));
  if (!words)
    return;
  for (UINT i = 0; i < kSize / 4; i++)
    words[i] = 0x01010101 * (i % 251 + 1);
  const UINT extent = (UINT)texture->GetDesc().Width;

  auto at = [](ID3D12Resource *buffer, UINT64 offset, UINT width, UINT height, UINT pitch,
               DXGI_FORMAT format = DXGI_FORMAT_R8G8B8A8_UNORM) {
    D3D12_TEXTURE_COPY_LOCATION location = {buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    location.PlacedFootprint = {offset, {format, width, height, 1, pitch}};
    return location;
  };
  auto whole = [](ID3D12Resource *resource) {
    D3D12_TEXTURE_COPY_LOCATION location = {resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    return location;
  };
  auto of_type = [](D3D12_TEXTURE_COPY_LOCATION location, UINT type) {
    location.Type = (D3D12_TEXTURE_COPY_TYPE)type;
    return location;
  };
  // The words of `target` that `record` leaves changed, from zeros.
  auto changed = [&](auto record) {
    OneList one(device);
    if (!one.ok())
      return ~0u;
    auto *zeros = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kSize);
    one.list->CopyBufferRegion(target, 0, zeros, 0, kSize);
    record(one.list);
    one.list->CopyBufferRegion(back, 0, target, 0, kSize);
    const bool ran = one.run();
    zeros->Release();
    UINT *read = nullptr, count = 0;
    if (!ran || FAILED(back->Map(0, nullptr, (void **)&read)))
      return ~0u;
    for (UINT i = 0; i < kSize / 4; i++)
      count += !!read[i];
    back->Unmap(0, nullptr);
    return count;
  };

  struct {
    UINT64 dst, src, size;
    UINT words;
  } buffers[] = {
      {0, 0, kSize, kSize / 4},      {kSize - 16, 0, 16, 4},   {kSize - 16, 0, 20, 0}, {0, kSize - 16, 20, 0},
      {kSize, 0, 4, 0},              {1ull << 40, 0, 16, 0},   {0, 1ull << 40, 16, 0}, {0, 0, ~0ull, 0},
      {~0ull - 3, 0, 16, 0},         {0, ~0ull - 3, 16, 0},    {0, 0, 0, 0},
  };
  for (const auto &b : buffers) {
    const UINT count = changed([&](auto *list) { list->CopyBufferRegion(target, b.dst, pattern, b.src, b.size); });
    if (count != b.words)
      printf("[INFO] %s: buffer %llx, %llx, %llx: %u words\n", T, (unsigned long long)b.dst, (unsigned long long)b.src,
             (unsigned long long)b.size, count);
    CHECK(T, count == b.words);
  }

  // A 4x4 box through the texture and back, so a refused copy leaves the zeros the texture was cleared with.
  const D3D12_BOX box = {0, 0, 0, 4, 4, 1};
  struct {
    const char *name;
    D3D12_TEXTURE_COPY_LOCATION upload, readback;
    UINT x, y, z, read_x;
    D3D12_BOX box;
    UINT words;
  } textures[] = {
      {"4x4", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 16},
      {"the last bytes", at(pattern, kSize - 784, 4, 4, 256), at(target, kSize - 784, 4, 4, 256), 0, 0, 0, 0, box, 16},
      {"upload 4 bytes past", at(pattern, kSize - 780, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"upload 2^40 past", at(pattern, 1ull << 40, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"upload offset 2^64 - 256", at(pattern, ~0ull - 255, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"upload pitch 2^32 - 256", at(pattern, 0, 4, 4, ~0u - 255), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"upload of 2^20 texels", at(pattern, 0, 1 << 20, 1 << 20, 256), at(target, 0, 4, 4, 256), 0, 0, 0, 0,
       {0, 0, 0, 1 << 20, 1 << 20, 1}, 0},
      {"upload past the width", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 256), extent - 2, 0, 0, 0, box, 0},
      {"upload at 2^32 - 4", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 256), ~0u - 3, 0, 0, 0, box, 0},
      {"upload at depth 1", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 1, 0, box, 0},
      {"readback 4 bytes past", at(pattern, 0, 4, 4, 256), at(target, kSize - 780, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"readback at x 2^32 - 4", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 256), 0, 0, 0, ~0u - 3, box, 0},
      {"upload pitch 0", at(pattern, 0, 4, 4, 0), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"upload pitch under a row", at(pattern, 0, 4, 4, 12), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"readback pitch 0", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 0), 0, 0, 0, 0, box, 0},
      {"readback pitch under a row", at(pattern, 0, 4, 4, 256), at(target, 0, 4, 4, 12), 0, 0, 0, 0, box, 0},
      {"upload of no known type", of_type(at(pattern, 0, 4, 4, 256), 2), at(target, 0, 4, 4, 256), 0, 0, 0, 0, box, 0},
      {"readback of no known type", at(pattern, 0, 4, 4, 256), of_type(at(target, 0, 4, 4, 256), 2), 0, 0, 0, 0, box, 0},
  };
  for (const auto &t : textures) {
    const UINT count = changed([&](auto *list) {
      auto clear = at(target, 0, extent, extent, 256);
      const auto subresource = whole(texture);
      const D3D12_BOX all = {0, 0, 0, std::min(extent, 64u), std::min(extent, 4u), 1};
      list->CopyTextureRegion(&subresource, 0, 0, 0, &clear, &all);
      list->CopyTextureRegion(&subresource, t.x, t.y, t.z, &t.upload, &t.box);
      list->CopyTextureRegion(&t.readback, t.read_x, 0, 0, &subresource, &box);
    });
    if (count != t.words)
      printf("[INFO] %s: %s, %u words\n", T, t.name, count);
    CHECK(T, count == t.words);
  }
  // A texture's box past its width, and one to a buffer with as little room as its blocks take.
  CHECK(T, changed([&](auto *list) {
             const auto out = at(target, 0, 64, 4, 256);
             const auto subresource = whole(texture);
             const D3D12_BOX past = {extent, 0, 0, extent + 4, 4, 1};
             list->CopyTextureRegion(&out, 0, 0, 0, &subresource, &past);
           }) == 0);
  CHECK(T, changed([&](auto *list) {
             const auto in = at(pattern, kSize - 8, 4, 4, 256, DXGI_FORMAT_BC1_UNORM);
             const auto out = at(target, kSize - 8, 4, 4, 256, DXGI_FORMAT_BC1_UNORM);
             const auto subresource = whole(blocks);
             list->CopyTextureRegion(&subresource, 0, 0, 0, &in, nullptr);
             list->CopyTextureRegion(&out, 0, 0, 0, &subresource, &box);
           }) == 2);

  // Half of one block and half of the next.
  CHECK(T, changed([&](auto *list) {
             const auto in = at(pattern, 0, 8, 4, 256, DXGI_FORMAT_BC1_UNORM);
             const auto out = at(target, 0, 8, 4, 256, DXGI_FORMAT_BC1_UNORM);
             const auto subresource = whole(blocks);
             const D3D12_BOX across = {2, 0, 0, 6, 4, 1};
             list->CopyTextureRegion(&subresource, 0, 0, 0, &in, nullptr);
             list->CopyTextureRegion(&out, 0, 0, 0, &subresource, &across);
           }) == 0);
  // Two slices of a volume to a footprint with room for them, then to ones whose height leaves none.
  D3D12_RESOURCE_DESC vd = texture->GetDesc();
  vd.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  vd.Width = vd.Height = 4;
  vd.DepthOrArraySize = 2;
  vd.MipLevels = 1;
  D3D12_HEAP_PROPERTIES local = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *volume = nullptr;
  device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&volume);
  CHECK(T, volume != nullptr);
  for (UINT height : {4u, 3u, 0u})
    CHECK(T, volume && changed([&](auto *list) {
                         auto in = at(pattern, 0, 4, 4, 256), out = at(target, 0, 4, height, 256);
                         in.PlacedFootprint.Footprint.Depth = out.PlacedFootprint.Footprint.Depth = 2;
                         const auto subresource = whole(volume);
                         list->CopyTextureRegion(&subresource, 0, 0, 0, &in, nullptr);
                         list->CopyTextureRegion(&out, 0, 0, 0, &subresource, nullptr);
                       }) == (height == 4 ? 32 : 0));
  // A whole copy to a texture of another size.
  vd = texture->GetDesc();
  vd.Width = vd.Height = extent * 2;
  ID3D12Resource *larger = nullptr;
  device->CreateCommittedResource(&local, D3D12_HEAP_FLAG_NONE, &vd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                  __uuidof(ID3D12Resource), (void **)&larger);
  CHECK(T, larger != nullptr);
  CHECK(T, larger && changed([&](auto *list) {
                       const auto zeros = at(target, 0, 4, 4, 256), in = at(pattern, 0, 4, 4, 256), out = zeros;
                       const auto small = whole(texture), large = whole(larger);
                       list->CopyTextureRegion(&small, 0, 0, 0, &zeros, nullptr);
                       list->CopyTextureRegion(&large, 0, 0, 0, &in, nullptr);
                       list->CopyResource(texture, larger);
                       list->CopyTextureRegion(&out, 0, 0, 0, &small, &box);
                     }) == 0);
  for (auto *object : {volume, larger})
    if (object)
      object->Release();

  // A resolve to the end of the buffer, then past it, and an occlusion query on a heap of timestamps.
  D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_TIMESTAMP, 64};
  ID3D12QueryHeap *heap = nullptr;
  CHECK(T, SUCCEEDED(device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&heap)));
  if (heap) {
    CHECK(T, changed([&](auto *list) {
               list->CopyBufferRegion(target, 0, pattern, 0, kSize);
               for (UINT i = 0; i < 64; i++) {
                 list->BeginQuery(heap, D3D12_QUERY_TYPE_OCCLUSION, i);
                 list->EndQuery(heap, D3D12_QUERY_TYPE_OCCLUSION, i);
               }
               list->ResolveQueryData(heap, D3D12_QUERY_TYPE_OCCLUSION, 0, 64, target, kSize - 64 * 8);
             }) == kSize / 4 - 128);
    for (UINT64 offset : {kSize - 64 * 8 + 8, kSize, 1ull << 50, ~0ull - 7})
      CHECK(T, changed([&](auto *list) {
                 list->CopyBufferRegion(target, 0, pattern, 0, kSize);
                 list->ResolveQueryData(heap, D3D12_QUERY_TYPE_OCCLUSION, 0, 64, target, offset);
               }) == kSize / 4);
    heap->Release();
  }
  CHECK(T, device->GetDeviceRemovedReason() == S_OK);
  for (auto *object : {pattern, target, back, texture, blocks})
    if (object)
      object->Release();
}

// A descriptor never written in a CPU-only heap reads as none once copied where a shader can use it, not as what the
// process had in that memory before: here, the address of a buffer the heap never saw.
static void test_descriptors_never_written(ID3D12Device *device) {
  const char *T = "descriptors_never_written";
  const auto kType = D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV;
  // macOS zeroes smaller blocks as they are freed, so only a heap this large could show the old contents.
  constexpr UINT kDescriptors = 65536, kHeaps = 16, kWords = 64;
  const UINT indices[] = {0, kDescriptors / 2, kDescriptors - 1};
  constexpr UINT kReads = kHeaps * 3;
  auto *secret = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 65536);
  auto *out = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, kReads * kWords * 4, D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, kReads * kWords * 4);
  auto *visible = make_heap(device, kType, kReads * 2, true);
  ID3D12RootSignature *rs = nullptr;
  device->CreateRootSignature(0, dxil_cs_bounds_raw_sm62, dxil_cs_bounds_raw_sm62_len, __uuidof(ID3D12RootSignature),
                              (void **)&rs);
  ID3D12PipelineState *pso = nullptr;
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = rs;
  pd.CS = {dxil_cs_bounds_raw_sm62, dxil_cs_bounds_raw_sm62_len};
  if (rs)
    device->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso);
  OneList one(device);
  UINT *words = nullptr;
  CHECK(T, secret && out && back && visible && pso && one.ok() && SUCCEEDED(secret->Map(0, nullptr, (void **)&words)));
  if (!words || !pso || !one.ok())
    return;
  std::fill_n(words, 65536 / 4, 0xc0deu);

  std::vector<std::vector<UINT64>> before(64);
  for (auto &block : before)
    block.assign(kDescriptors * 4, secret->GetGPUVirtualAddress());
  before.clear();

  const UINT step = device->GetDescriptorHandleIncrementSize(kType);
  std::vector<ID3D12DescriptorHeap *> heaps;
  one.list->SetDescriptorHeaps(1, &visible);
  one.list->SetComputeRootSignature(rs);
  one.list->SetPipelineState(pso);
  for (UINT read = 0; read < kReads; read++) {
    if (read % 3 == 0)
      heaps.push_back(make_heap(device, kType, kDescriptors, false));
    if (!heaps.back())
      break;
    auto cpu = at(device, kType, visible->GetCPUDescriptorHandleForHeapStart(), read * 2);
    device->CopyDescriptorsSimple(
        1, cpu, at(device, kType, heaps.back()->GetCPUDescriptorHandleForHeapStart(), indices[read % 3]), kType);
    D3D12_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.ViewDimension = D3D12_UAV_DIMENSION_BUFFER;
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.Buffer.FirstElement = read * kWords;
    ud.Buffer.NumElements = kWords;
    ud.Buffer.Flags = D3D12_BUFFER_UAV_FLAG_RAW;
    cpu.ptr += step;
    device->CreateUnorderedAccessView(out, nullptr, &ud, cpu);
    auto gpu = visible->GetGPUDescriptorHandleForHeapStart();
    gpu.ptr += (UINT64)read * 2 * step;
    one.list->SetComputeRootDescriptorTable(0, gpu);
    one.list->Dispatch(1, 1, 1);
  }
  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Transition.pResource = out;
  barrier.Transition.StateBefore = D3D12_RESOURCE_STATE_UNORDERED_ACCESS;
  barrier.Transition.StateAfter = D3D12_RESOURCE_STATE_COPY_SOURCE;
  one.list->ResourceBarrier(1, &barrier);
  one.list->CopyBufferRegion(back, 0, out, 0, kReads * kWords * 4);
  CHECK(T, one.run());
  UINT *got = nullptr, leaked = 0, wrong = 0;
  CHECK(T, SUCCEEDED(back->Map(0, nullptr, (void **)&got)));
  for (UINT i = 0; got && i < kReads * kWords; i++) {
    leaked += got[i] == 0xc0de + 1000;
    wrong += got[i] != 1000;
  }
  printf("[INFO] %s: %u of %u words not zero, %u of them the buffer's\n", T, wrong, kReads * kWords, leaked);
  CHECK(T, got && !wrong);
  for (auto *heap : heaps)
    if (heap)
      heap->Release();
  for (IUnknown *object : {(IUnknown *)pso, (IUnknown *)rs, (IUnknown *)visible, (IUnknown *)back, (IUnknown *)out,
                           (IUnknown *)secret})
    object->Release();
}

// A pipeline that draws 0xff669933 over a 64 by 64 target of its own.
struct Quad {
  ID3D12RootSignature *rs = nullptr;
  ID3D12PipelineState *pso = nullptr;
  ID3D12Resource *target = nullptr;
  ID3D12DescriptorHeap *targets = nullptr;

  explicit Quad(ID3D12Device *device) {
    D3D12_ROOT_SIGNATURE_DESC rsd = {};
    ID3DBlob *blob = nullptr;
    if (FAILED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr)))
      return;
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                (void **)&rs);
    blob->Release();
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = rs;
    desc.VS = {dxil_vs_unread_input, dxil_vs_unread_input_len};
    desc.PS = {dxil_ps_unread_input, dxil_ps_unread_input_len};
    desc.BlendState.RenderTarget[0].RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    if (rs)
      device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
    target = make_texture(device, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
    targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
    if (target && targets)
      device->CreateRenderTargetView(target, nullptr, rtv());
  }

  ~Quad() {
    for (IUnknown *object : {(IUnknown *)targets, (IUnknown *)target, (IUnknown *)pso, (IUnknown *)rs})
      if (object)
        object->Release();
  }

  bool ok() const { return rs && pso && target && targets; }

  D3D12_CPU_DESCRIPTOR_HANDLE rtv() const { return targets->GetCPUDescriptorHandleForHeapStart(); }

  void bind(ID3D12GraphicsCommandList *list) const {
    auto at = rtv();
    D3D12_VIEWPORT viewport = {0, 0, 64, 64, 0, 1};
    D3D12_RECT scissor = {0, 0, 64, 64};
    list->ClearRenderTargetView(at, kRed, 0, nullptr);
    list->OMSetRenderTargets(1, &at, FALSE, nullptr);
    list->RSSetViewports(1, &viewport);
    list->RSSetScissorRects(1, &scissor);
    list->SetGraphicsRootSignature(rs);
    list->SetPipelineState(pso);
    list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_TRIANGLESTRIP);
  }
};

enum class Stages { Plain, Geometry, Tessellation };
static const char *const kStageNames[] = {"vertex shader", "geometry shader", "tessellation"};

// Draws a position and a colour, each from a slot of its own, into a 64x64 R8G8B8A8 target. `add` sums the colours.
struct VertexPipeline {
  ID3D12PipelineState *pso = nullptr;

  VertexPipeline(ID3D12Device *device, ID3D12RootSignature *rs, UINT position_slot, UINT colour_slot,
                 Stages stages = Stages::Plain, bool add = false) {
    const auto vs = with_texcoord_inputs(dxil_vs_crafted_usage_mask, dxil_vs_crafted_usage_mask_len);
    const D3D12_INPUT_ELEMENT_DESC layout[] = {{"TEXCOORD", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, position_slot, 0},
                                               {"TEXCOORD", 1, DXGI_FORMAT_R32G32B32A32_FLOAT, colour_slot, 0}};
    D3D12_GRAPHICS_PIPELINE_STATE_DESC desc = {};
    desc.pRootSignature = rs;
    desc.InputLayout = {layout, 2};
    desc.VS = {vs.data(), vs.size()};
    desc.PS = {dxil_ps_crafted_usage_mask, dxil_ps_crafted_usage_mask_len};
    if (stages == Stages::Geometry)
      desc.GS = {dxil_gs_crafted_usage_mask, dxil_gs_crafted_usage_mask_len};
    if (stages == Stages::Tessellation) {
      desc.HS = {dxil_hs_crafted_usage_mask, dxil_hs_crafted_usage_mask_len};
      desc.DS = {dxil_ds_crafted_usage_mask, dxil_ds_crafted_usage_mask_len};
    }
    auto &blend = desc.BlendState.RenderTarget[0];
    blend.BlendEnable = add;
    blend.SrcBlend = blend.DestBlend = blend.SrcBlendAlpha = blend.DestBlendAlpha = D3D12_BLEND_ONE;
    blend.BlendOp = blend.BlendOpAlpha = D3D12_BLEND_OP_ADD;
    blend.RenderTargetWriteMask = D3D12_COLOR_WRITE_ENABLE_ALL;
    desc.RasterizerState.FillMode = D3D12_FILL_MODE_SOLID;
    desc.RasterizerState.CullMode = D3D12_CULL_MODE_NONE;
    desc.RasterizerState.DepthClipEnable = TRUE;
    desc.SampleMask = UINT_MAX;
    desc.PrimitiveTopologyType = stages == Stages::Tessellation ? D3D12_PRIMITIVE_TOPOLOGY_TYPE_PATCH
                                                                : D3D12_PRIMITIVE_TOPOLOGY_TYPE_TRIANGLE;
    desc.NumRenderTargets = 1;
    desc.RTVFormats[0] = DXGI_FORMAT_R8G8B8A8_UNORM;
    desc.SampleDesc.Count = 1;
    device->CreateGraphicsPipelineState(&desc, __uuidof(ID3D12PipelineState), (void **)&pso);
  }

  ~VertexPipeline() {
    if (pso)
      pso->Release();
  }
};

// Makes one call of every kind on `list`, each with arguments a recording list takes.
static void call_everything(ID3D12Device *device, ID3D12GraphicsCommandList *list, const Quad &quad, ID3D12Resource *to,
                            ID3D12Resource *from) {
  auto *views = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, 1, true);
  D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 2};
  ID3D12QueryHeap *queries = nullptr;
  device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&queries);
  ID3D12GraphicsCommandList2 *list2 = nullptr;
  list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list2);
  quad.bind(list);
  list->DrawInstanced(4, 1, 0, 0);
  D3D12_INDEX_BUFFER_VIEW indices = {from->GetGPUVirtualAddress(), 256, DXGI_FORMAT_R16_UINT};
  D3D12_VERTEX_BUFFER_VIEW vertices = {from->GetGPUVirtualAddress(), 256, 16};
  list->IASetIndexBuffer(&indices);
  list->IASetVertexBuffers(0, 1, &vertices);
  list->DrawIndexedInstanced(4, 1, 0, 0, 0);
  list->OMSetBlendFactor(kRed);
  list->OMSetStencilRef(1);
  if (views)
    list->SetDescriptorHeaps(1, &views);
  list->SetComputeRootSignature(quad.rs);
  list->Dispatch(1, 1, 1);
  list->ExecuteBundle(list);
  if (queries) {
    list->BeginQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
    list->EndQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
    list->EndQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 1);
    list->ResolveQueryData(queries, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, to, 0);
  }
  list->ClearRenderTargetView(quad.rtv(), kGreen, 0, nullptr);
  list->CopyBufferRegion(to, 0, from, 0, 256);
  list->CopyResource(to, from);
  list->ResolveSubresource(quad.target, 0, quad.target, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  if (list2) {
    D3D12_WRITEBUFFERIMMEDIATE_PARAMETER word = {to->GetGPUVirtualAddress(), 0x33333333};
    list2->WriteBufferImmediate(1, &word, nullptr);
    list2->Release();
  }
  list->ClearState(nullptr);
  for (IUnknown *object : {(IUnknown *)queries, (IUnknown *)views})
    if (object)
      object->Release();
}

// `recording` draws while `idle`, which is closed, is called in between on the
// same allocator: the draws land and the calls do nothing.
static void draw_beside(ID3D12Device *device, const char *T, OneList &one, ID3D12GraphicsCommandList *recording,
                        ID3D12GraphicsCommandList *idle) {
  Quad quad(device);
  auto *from = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
  auto *to = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
  UINT *words = nullptr;
  CHECK(T, quad.ok() && from && to && SUCCEEDED(from->Map(0, nullptr, (void **)&words)));
  if (words) {
    std::fill_n(words, 64, 0x44444444u);
    quad.bind(recording);
    recording->DrawInstanced(4, 1, 0, 0);
    for (int i = 0; i < 64; i++) {
      idle->CopyBufferRegion(to, 0, from, 0, 256);
      recording->DrawInstanced(4, 1, 0, 0);
    }
    call_everything(device, idle, quad, to, from);
    CHECK(T, FAILED(idle->Close()));
    recording->DrawInstanced(4, 1, 0, 0);
    CHECK(T, SUCCEEDED(recording->Close()));
    ID3D12CommandList *lists[] = {recording};
    one.queue->ExecuteCommandLists(1, lists);
    one.queue->Signal(one.fence, 1);
    CHECK(T, wait_value(one.fence, 1));
    UINT *got = nullptr;
    CHECK(T, SUCCEEDED(to->Map(0, nullptr, (void **)&got)) && got && std::all_of(got, got + 64, [](UINT w) { return !w; }));
    std::vector<UINT> texels;
    CHECK(T, texels_after(device, quad.target, 0, [](ID3D12GraphicsCommandList *) {}, texels));
    printf("[INFO] %s: pixel 0x%08x\n", T, texels.empty() ? 0 : texels[65]);
    CHECK(T, !texels.empty() && std::all_of(texels.begin(), texels.end(), [](UINT t) { return t == 0xff669933; }));
  }
  for (auto *buffer : {from, to})
    if (buffer)
      buffer->Release();
}

// A Reset onto an allocator another list records into fails and leaves the
// list closed, as it was: what it recorded before still runs.
static void test_list_failed_reset(ID3D12Device *device) {
  const char *T = "list_failed_reset";
  OneList one(device), other(device);
  CHECK(T, one.ok() && other.ok());
  if (!one.ok() || !other.ok())
    return;
  auto *from = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
  auto *to = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
  UINT *words = nullptr, *got = nullptr;
  CHECK(T, from && to && SUCCEEDED(from->Map(0, nullptr, (void **)&words)) && SUCCEEDED(to->Map(0, nullptr, (void **)&got)));
  if (!words || !got)
    return;
  std::fill_n(words, 64, 0x55555555u);
  other.list->CopyBufferRegion(to, 0, from, 0, 256);
  CHECK(T, SUCCEEDED(other.list->Close()));
  CHECK(T, FAILED(other.list->Reset(one.allocator, nullptr)));
  draw_beside(device, T, one, one.list, other.list);
  CHECK(T, got[0] == 0);
  ID3D12CommandList *lists[] = {other.list};
  other.queue->ExecuteCommandLists(1, lists);
  other.queue->Signal(other.fence, 1);
  CHECK(T, wait_value(other.fence, 1) && got[0] == 0x55555555 && got[63] == 0x55555555);
  CHECK(T, SUCCEEDED(other.list->Reset(other.allocator, nullptr)));
  CHECK(T, SUCCEEDED(other.list->Close()));
  from->Release();
  to->Release();
}

// A list records nothing once closed, though its allocator goes on with another.
static void test_list_after_close(ID3D12Device *device) {
  const char *T = "list_after_close";
  OneList one(device);
  ID3D12GraphicsCommandList *next = nullptr;
  CHECK(T, one.ok() && SUCCEEDED(one.list->Close()));
  device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_DIRECT, one.allocator, nullptr,
                            __uuidof(ID3D12GraphicsCommandList), (void **)&next);
  CHECK(T, next != nullptr);
  if (!next)
    return;
  draw_beside(device, T, one, next, one.list);
  next->Release();
}

// A list records only into an allocator of its own type. A bundle's has no memory to record into.
static void test_list_allocator_type(ID3D12Device *device) {
  const char *T = "list_allocator_type";
  OneList one(device);
  CHECK(T, one.ok() && SUCCEEDED(one.list->Close()));
  auto *from = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
  auto *to = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
  for (auto type : {D3D12_COMMAND_LIST_TYPE_BUNDLE, D3D12_COMMAND_LIST_TYPE_COMPUTE, D3D12_COMMAND_LIST_TYPE_COPY}) {
    ID3D12CommandAllocator *allocator = nullptr;
    device->CreateCommandAllocator(type, __uuidof(ID3D12CommandAllocator), (void **)&allocator);
    CHECK(T, allocator != nullptr);
    if (!allocator)
      continue;
    CHECK(T, one.list->Reset(allocator, nullptr) == E_INVALIDARG);
    one.list->CopyBufferRegion(to, 0, from, 0, 256);
    allocator->Release();
  }
  CHECK(T, SUCCEEDED(one.list->Reset(one.allocator, nullptr)));
  one.list->CopyBufferRegion(to, 0, from, 0, 256);
  CHECK(T, one.run());
  from->Release();
  to->Release();
}

// Closing a list writes out its queries' results, also when the application has let the query heap go.
static void test_query_heap_released(ID3D12Device *device) {
  const char *T = "query_heap_released";
  OneList one(device);
  Quad quad(device);
  D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 4};
  ID3D12QueryHeap *queries = nullptr;
  device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&queries);
  CHECK(T, one.ok() && quad.ok() && queries);
  if (!one.ok() || !quad.ok() || !queries)
    return;
  quad.bind(one.list);
  one.list->BeginQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
  one.list->DrawInstanced(4, 1, 0, 0);
  one.list->EndQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
  queries->Release();
  CHECK(T, one.run());
}

// Every query gets its own draw's samples, however many a list resolves: in the list, or as it closes.
static void test_many_queries(ID3D12Device *device) {
  const char *T = "many_queries";
  Quad quad(device);
  CHECK(T, quad.ok());
  if (!quad.ok())
    return;
  for (UINT count : {200u, 1000u}) {
    for (bool in_list : {true, false}) {
      OneList one(device), next(device);
      D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, count};
      ID3D12QueryHeap *queries = nullptr;
      device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&queries);
      auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, count * sizeof(UINT64));
      CHECK(T, one.ok() && next.ok() && queries && back);
      if (!one.ok() || !next.ok() || !queries || !back)
        return;
      // Every eighth query has no draw.
      auto samples = [](UINT i) { return i % 8 ? i % 64 + 1 : 0; };
      quad.bind(one.list);
      for (UINT i = 0; i < count; i++) {
        one.list->BeginQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, i);
        D3D12_RECT scissor = {0, 0, (LONG)samples(i), 1};
        one.list->RSSetScissorRects(1, &scissor);
        if (samples(i))
          one.list->DrawInstanced(4, 1, 0, 0);
        one.list->EndQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, i);
      }
      (in_list ? one : next).list->ResolveQueryData(queries, D3D12_QUERY_TYPE_OCCLUSION, 0, count, back, 0);
      CHECK(T, one.run() && (in_list || next.run()));
      UINT64 *got = nullptr;
      CHECK(T, SUCCEEDED(back->Map(0, nullptr, (void **)&got)));
      UINT wrong = 0;
      for (UINT i = 0; got && i < count; i++)
        wrong += got[i] != samples(i);
      printf("[INFO] %s: %u resolved %s, %u wrong\n", T, count, in_list ? "in the list" : "as it closes", wrong);
      CHECK(T, got && !wrong);
      queries->Release();
      back->Release();
    }
  }
}

static void test_queue_null_fence(ID3D12Device *device) {
  const char *T = "queue_null_fence";
  OneList one(device);
  CHECK(T, one.ok());
  if (!one.ok())
    return;
  CHECK(T, one.queue->Signal(nullptr, 1) == E_INVALIDARG);
  CHECK(T, one.queue->Wait(nullptr, 1) == E_INVALIDARG);
  CHECK(T, one.run());
}

static uint64_t footprint() {
  rusage_info_v4 info = {};
  proc_pid_rusage(getpid(), RUSAGE_INFO_V4, (rusage_info_t *)&info);
  return info.ri_phys_footprint;
}

// A list that outgrows what its allocator keeps fails to close, and the memory stops growing there: a bundle
// replayed over and over and a resolve of a large query heap are each one small call, and draws with 512 bytes of
// arguments each are many.
static void test_list_outgrows_allocator(ID3D12Device *device) {
  const char *T = "list_outgrows_allocator";
  constexpr UINT kDraws = 16384, kQueries = 1u << 23;
  OneList one(device), other(device);
  Quad quad(device);
  ID3D12CommandAllocator *allocator = nullptr;
  ID3D12GraphicsCommandList *bundle = nullptr;
  device->CreateCommandAllocator(D3D12_COMMAND_LIST_TYPE_BUNDLE, __uuidof(ID3D12CommandAllocator), (void **)&allocator);
  if (allocator)
    device->CreateCommandList(0, D3D12_COMMAND_LIST_TYPE_BUNDLE, allocator, nullptr,
                              __uuidof(ID3D12GraphicsCommandList), (void **)&bundle);
  D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, kQueries};
  ID3D12QueryHeap *queries = nullptr;
  device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&queries);
  auto *to = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, kQueries * sizeof(UINT64));
  VertexPipeline wide(device, quad.rs, 0, 31);
  CHECK(T, one.ok() && other.ok() && quad.ok() && wide.pso && bundle && queries && to);
  if (!one.ok() || !other.ok() || !quad.ok() || !wide.pso || !bundle || !queries || !to)
    return;
  for (UINT i = 0; i < kDraws; i++)
    bundle->DrawInstanced(4, 1, 0, 0);
  CHECK(T, SUCCEEDED(bundle->Close()));
  const struct {
    const char *name;
    std::function<void()> record;
  } cases[] = {
      {"bundle",
       [&] {
         quad.bind(one.list);
         for (UINT i = 0; i < 1024; i++)
           one.list->ExecuteBundle(bundle);
       }},
      {"queries", [&] { one.list->ResolveQueryData(queries, D3D12_QUERY_TYPE_OCCLUSION, 0, kQueries, to, 0); }},
      {"arguments",
       [&] {
         quad.bind(one.list);
         one.list->SetPipelineState(wide.pso);
         const D3D12_VERTEX_BUFFER_VIEW view = {to->GetGPUVirtualAddress(), 64, 16};
         for (UINT i = 0; i < 600000; i++) {
           one.list->IASetVertexBuffers(0, 1, &view);
           one.list->DrawInstanced(4, 1, 0, 0);
         }
       }},
  };
  for (auto &c : cases) {
    OneList big(device);
    std::swap(one.allocator, big.allocator);
    std::swap(one.list, big.list);
    const int64_t before = footprint();
    c.record();
    const int64_t grown = (int64_t)footprint() - before;
    printf("[INFO] %s: %s, %lld MB\n", T, c.name, (long long)(grown >> 20));
    CHECK(T, grown < 400ll << 20);
    CHECK(T, one.list->Close() == E_OUTOFMEMORY);
    // Nothing more fits until the allocator is reset.
    CHECK(T, SUCCEEDED(other.list->Close()));
    CHECK(T, other.list->Reset(one.allocator, nullptr) == E_OUTOFMEMORY);
    CHECK(T, SUCCEEDED(one.allocator->Reset()));
    CHECK(T, SUCCEEDED(other.list->Reset(one.allocator, nullptr)));
    CHECK(T, SUCCEEDED(other.list->Close()));
    CHECK(T, SUCCEEDED(other.list->Reset(other.allocator, nullptr)));
    // The list that failed to close starts over like any other.
    CHECK(T, SUCCEEDED(one.allocator->Reset()) && SUCCEEDED(one.list->Reset(one.allocator, nullptr)));
    quad.bind(one.list);
    one.list->DrawInstanced(4, 1, 0, 0);
    CHECK(T, one.run());
  }
  for (IUnknown *object : {(IUnknown *)to, (IUnknown *)queries, (IUnknown *)bundle, (IUnknown *)allocator})
    object->Release();
}

// A list whose Close fails can be reset, and then knows nothing of the queries it had, or of their released heap.
static void test_list_reset_after_failed_close(ID3D12Device *device) {
  const char *T = "list_reset_after_failed_close";
  Quad quad(device);
  CHECK(T, quad.ok());
  if (!quad.ok())
    return;
  for (bool begun : {true, false}) {
    OneList one(device);
    D3D12_QUERY_HEAP_DESC qd = {D3D12_QUERY_HEAP_TYPE_OCCLUSION, 4};
    ID3D12QueryHeap *first = nullptr, *queries = nullptr;
    device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&first);
    device->CreateQueryHeap(&qd, __uuidof(ID3D12QueryHeap), (void **)&queries);
    auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, sizeof(UINT64));
    CHECK(T, one.ok() && first && queries && back);
    if (!one.ok() || !first || !queries || !back)
      return;
    quad.bind(one.list);
    if (begun)
      one.list->BeginQuery(first, D3D12_QUERY_TYPE_OCCLUSION, 0);
    one.list->DrawInstanced(4, 1, 0, 0);
    if (!begun)
      one.list->EndQuery(first, D3D12_QUERY_TYPE_OCCLUSION, 0);
    CHECK(T, FAILED(one.list->Close()));
    first->Release();
    CHECK(T, SUCCEEDED(one.allocator->Reset()));
    CHECK(T, SUCCEEDED(one.list->Reset(one.allocator, nullptr)));
    quad.bind(one.list);
    one.list->BeginQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
    one.list->DrawInstanced(4, 1, 0, 0);
    one.list->EndQuery(queries, D3D12_QUERY_TYPE_OCCLUSION, 0);
    one.list->ResolveQueryData(queries, D3D12_QUERY_TYPE_OCCLUSION, 0, 1, back, 0);
    CHECK(T, one.run());
    UINT64 *samples = nullptr;
    CHECK(T, SUCCEEDED(back->Map(0, nullptr, (void **)&samples)) && *samples == 64 * 64);
    queries->Release();
    back->Release();
  }
}

// An allocator released without a Reset gives back what its lists recorded, whether they closed or not.
static void test_allocator_released(ID3D12Device *device) {
  const char *T = "allocator_released";
  constexpr UINT kRounds = 8;
  IDXGIFactory4 *factory = nullptr;
  IDXGIAdapter3 *adapter = nullptr;
  CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&factory);
  if (factory)
    factory->EnumAdapterByLuid(device->GetAdapterLuid(), __uuidof(IDXGIAdapter3), (void **)&adapter);
  Quad quad(device);
  CHECK(T, adapter && quad.ok());
  if (!adapter || !quad.ok())
    return;
  auto used = [&] {
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    return (int64_t)info.CurrentUsage;
  };
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  const auto rtv = targets->GetCPUDescriptorHandleForHeapStart();
  for (bool closed : {true, false}) {
    const int64_t before = used();
    for (UINT i = 0; i < kRounds; i++) {
      OneList one(device);
      auto *target = make_texture_array(device, 2048, 2048, 1, 1, 1, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
      if (!one.ok() || !target)
        return;
      device->CreateRenderTargetView(target, nullptr, rtv);
      quad.bind(one.list);
      one.list->OMSetRenderTargets(1, &rtv, FALSE, nullptr);
      one.list->ClearRenderTargetView(rtv, kRed, 0, nullptr);
      one.list->DrawInstanced(4, 1, 0, 0);
      if (closed)
        CHECK(T, one.run());
      target->Release();
    }
    device->CreateRenderTargetView(quad.target, nullptr, rtv);
    const int64_t grown = used() - before;
    printf("[INFO] %s: %u lists %s, %lld MB\n", T, kRounds, closed ? "run" : "left open", (long long)(grown >> 20));
    CHECK(T, grown < 48ll << 20);
  }
  for (IUnknown *object : {(IUnknown *)targets, (IUnknown *)adapter, (IUnknown *)factory})
    object->Release();
}

// A texture has the levels its description says, so an update names only levels Metal has.
static void test_texture_limits(ID3D12Device *device) {
  const char *T = "texture_limits";
  const auto d1 = D3D12_RESOURCE_DIMENSION_TEXTURE1D, d2 = D3D12_RESOURCE_DIMENSION_TEXTURE2D,
             d3 = D3D12_RESOURCE_DIMENSION_TEXTURE3D;
  const auto rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM;
  auto make = [&](D3D12_RESOURCE_DIMENSION dimension, UINT64 width, UINT height, UINT16 depth, UINT16 mips,
                  DXGI_FORMAT format, UINT samples, D3D12_RESOURCE_FLAGS flags) {
    D3D12_RESOURCE_DESC td = {};
    td.Dimension = dimension;
    td.Width = width;
    td.Height = height;
    td.DepthOrArraySize = depth;
    td.MipLevels = mips;
    td.Format = format;
    td.SampleDesc.Count = samples;
    td.Flags = flags;
    D3D12_HEAP_PROPERTIES cpu = {D3D12_HEAP_TYPE_CUSTOM, D3D12_CPU_PAGE_PROPERTY_WRITE_BACK, D3D12_MEMORY_POOL_L0};
    ID3D12Resource *texture = nullptr;
    device->CreateCommittedResource(&cpu, D3D12_HEAP_FLAG_NONE, &td, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&texture);
    // Windows gives an invalid description no size.
    CHECK(T, (device->GetResourceAllocationInfo(0, 1, &td).SizeInBytes == UINT64_MAX) == !texture);
    return texture;
  };

  const struct {
    const char *name;
    D3D12_RESOURCE_DIMENSION dimension;
    UINT64 width;
    UINT height;
    UINT16 depth, mips, levels; // no levels: refused
    UINT samples = 1;
  } made[] = {
      {"16x16, 31 levels", d2, 16, 16, 1, 31, 0},
      {"16x16, 6 levels", d2, 16, 16, 1, 6, 0},
      {"16x16, 5 levels", d2, 16, 16, 1, 5, 5},
      {"16x16, the full chain", d2, 16, 16, 1, 0, 5},
      {"3 slices of 16x16, the full chain", d2, 16, 16, 3, 0, 5},
      {"64 slices of 16x16, 7 levels", d2, 16, 16, 64, 7, 0},
      {"256x4, 9 levels", d2, 256, 4, 1, 9, 9},
      {"256x4, 10 levels", d2, 256, 4, 1, 10, 0},
      {"32x16x8, 6 levels", d3, 32, 16, 8, 6, 6},
      {"32x16x8, 7 levels", d3, 32, 16, 8, 7, 0},
      {"4x4x64, the full chain", d3, 4, 4, 64, 0, 7},
      {"64 wide, 7 levels", d1, 64, 1, 1, 7, 7},
      {"64 wide, 8 levels", d1, 64, 1, 1, 8, 0},
      {"4 samples", d2, 16, 16, 1, 1, 1, 4},
      {"4 samples, the full chain", d2, 16, 16, 1, 0, 1, 4},
      {"4 samples, 2 levels", d2, 16, 16, 1, 2, 0, 4},
      {"16384 wide 1D", d1, 16384, 1, 1, 1, 1},
      {"16385 wide 1D", d1, 16385, 1, 1, 1, 0},
      {"2 high 1D", d1, 64, 2, 1, 1, 0},
      {"1D of 4 samples", d1, 64, 1, 1, 1, 0, 4},
      {"2049 slices of 1D", d1, 4, 1, 2049, 1, 0},
      {"16384x1", d2, 16384, 1, 1, 1, 1},
      {"1x16384", d2, 1, 16384, 1, 1, 1},
      {"16385x1", d2, 16385, 1, 1, 1, 0},
      {"1x16385", d2, 1, 16385, 1, 1, 0},
      {"2^32 + 16 wide", d2, (1ull << 32) + 16, 16, 1, 1, 0},
      {"2048 slices", d2, 4, 4, 2048, 1, 1},
      {"2049 slices", d2, 4, 4, 2049, 1, 0},
      {"2048x1x1", d3, 2048, 1, 1, 1, 1},
      {"2049x1x1", d3, 2049, 1, 1, 1, 0},
      {"1x2049x1", d3, 1, 2049, 1, 1, 0},
      {"1x1x2048", d3, 1, 1, 2048, 1, 1},
      {"1x1x2049", d3, 1, 1, 2049, 1, 0},
      {"3D of 4 samples", d3, 4, 4, 4, 1, 0, 4},
      {"0 wide", d2, 0, 16, 1, 1, 0},
      {"0 high", d2, 16, 0, 1, 1, 0},
      {"0 slices", d2, 16, 16, 0, 1, 0},
  };
  for (const auto &c : made) {
    auto *texture = make(c.dimension, c.width, c.height, c.depth, c.mips, rgba8, c.samples,
                         c.samples > 1 ? D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET : D3D12_RESOURCE_FLAG_NONE);
    const UINT levels = texture ? texture->GetDesc().MipLevels : 0;
    if (levels != c.levels)
      printf("[INFO] %s: %s has %u levels\n", T, c.name, levels);
    CHECK(T, levels == c.levels);
    if (texture)
      texture->Release();
  }

  std::vector<uint8_t> texels(256 * 4 * 8, 0x5a), back(texels.size());
  const struct {
    const char *name;
    D3D12_RESOURCE_DIMENSION dimension;
    UINT width, height;
    UINT16 depth;
    UINT count; // of subresources
  } updated[] = {
      {"16x16", d2, 16, 16, 1, 5},       {"3 slices of 16x16", d2, 16, 16, 3, 15}, {"256x4", d2, 256, 4, 1, 9},
      {"32x16x8", d3, 32, 16, 8, 6}, {"64 wide", d1, 64, 1, 1, 7},             {"2 slices of 1D", d1, 64, 1, 2, 14},
  };
  for (const auto &c : updated) {
    auto *texture = make(c.dimension, c.width, c.height, c.depth, 0, rgba8, 1, D3D12_RESOURCE_FLAG_NONE);
    CHECK(T, texture);
    if (!texture)
      continue;
    for (UINT i = 0; i < c.count; i++) {
      CHECK(T, SUCCEEDED(texture->WriteToSubresource(i, nullptr, texels.data(), 256 * 4, 256 * 4)));
      back.assign(back.size(), 0);
      CHECK(T, SUCCEEDED(texture->ReadFromSubresource(back.data(), 256 * 4, 256 * 4, i, nullptr)) &&
                   !memcmp(back.data(), texels.data(), 4));
    }
    const D3D12_BOX one = {0, 0, 0, 1, 1, 1};
    for (UINT i : {c.count, c.count + 1, 2 * c.count, 30u, ~0u}) {
      CHECK(T, texture->WriteToSubresource(i, &one, texels.data(), 4, 4) == E_INVALIDARG);
      CHECK(T, texture->ReadFromSubresource(back.data(), 4, 4, i, &one) == E_INVALIDARG);
    }
    texture->Release();
  }

  const struct {
    DXGI_FORMAT format;
    UINT samples;
    D3D12_RESOURCE_FLAGS flags;
  } refused[] = {
      {rgba8, 4, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET},
      {DXGI_FORMAT_D32_FLOAT, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL},
      {DXGI_FORMAT_R32_TYPELESS, 1, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL},
      {DXGI_FORMAT_R24G8_TYPELESS, 1, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_R32G8X24_TYPELESS, 1, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_D32_FLOAT, 1, D3D12_RESOURCE_FLAG_NONE},
      {DXGI_FORMAT_D16_UNORM, 1, D3D12_RESOURCE_FLAG_NONE},
  };
  for (const auto &c : refused) {
    auto *texture = make(d2, 16, 16, 1, 1, c.format, c.samples, c.flags);
    CHECK(T, texture);
    if (!texture)
      continue;
    for (UINT i : {0u, 1u}) {
      CHECK(T, texture->WriteToSubresource(i, nullptr, texels.data(), 256, 0) == E_INVALIDARG);
      CHECK(T, texture->ReadFromSubresource(back.data(), 256, 0, i, nullptr) == E_INVALIDARG);
    }
    texture->Release();
  }
  // Colour of the same texel sizes is written.
  for (auto format : {DXGI_FORMAT_R32_TYPELESS, DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R16_TYPELESS}) {
    auto *texture = make(d2, 16, 16, 1, 1, format, 1, D3D12_RESOURCE_FLAG_NONE);
    CHECK(T, texture && SUCCEEDED(texture->WriteToSubresource(0, nullptr, texels.data(), 256, 0)));
    if (texture)
      texture->Release();
  }
}

// Two buffers next to each other in one heap, with an upload and a readback buffer four times the size of one.
struct Neighbours {
  static constexpr UINT64 kSize = 65536;
  ID3D12Heap *heap = nullptr;
  ID3D12Resource *first = nullptr, *second = nullptr, *upload = nullptr, *back = nullptr;
  uint8_t *up = nullptr, *down = nullptr;

  explicit Neighbours(ID3D12Device *device) {
    D3D12_HEAP_DESC hd = {2 * kSize, {D3D12_HEAP_TYPE_DEFAULT}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
    device->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap);
    upload = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 4 * kSize);
    back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 4 * kSize);
    if (!heap || !upload || !back)
      return;
    D3D12_RESOURCE_DESC bd = upload->GetDesc();
    bd.Width = kSize;
    for (auto **buffer : {&first, &second})
      device->CreatePlacedResource(heap, buffer == &first ? 0 : kSize, &bd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                   __uuidof(ID3D12Resource), (void **)buffer);
    upload->Map(0, nullptr, (void **)&up);
    back->Map(0, nullptr, (void **)&down);
    if (!ok())
      return;
    // Numbers a depth plane keeps, then zeros for the first buffer, then 0xb0 for the second.
    for (UINT i = 0; i < kSize / 4; i++)
      ((float *)up)[i] = (i % 64 + 1) / 64.0f;
    memset(up + kSize, 0, kSize);
    memset(up + 2 * kSize, 0xb0, kSize);
  }

  ~Neighbours() {
    for (IUnknown *object :
         {(IUnknown *)first, (IUnknown *)second, (IUnknown *)heap, (IUnknown *)upload, (IUnknown *)back})
      if (object)
        object->Release();
  }

  bool ok() const { return first && second && up && down; }

  void reset(ID3D12GraphicsCommandList *list) const {
    list->CopyBufferRegion(first, 0, upload, kSize, kSize);
    list->CopyBufferRegion(second, 0, upload, 2 * kSize, kSize);
  }

  // To `down`, after the first kSize bytes.
  void read(ID3D12GraphicsCommandList *list) const {
    list->CopyBufferRegion(back, kSize, first, 0, kSize);
    list->CopyBufferRegion(back, 2 * kSize, second, 0, kSize);
  }

  // The bytes of the second buffer that changed.
  UINT past() const { return kSize - std::count(down + 2 * kSize, down + 3 * kSize, 0xb0); }
};

// A copy between formats of two texel sizes is left out: Metal sizes it by the texture, so it would leave the buffer
// the footprint fits in. One between two formats of the same size moves the bytes.
static void test_copy_texel_sizes(ID3D12Device *device) {
  const char *T = "copy_texel_sizes";
  constexpr UINT64 kSize = Neighbours::kSize;
  struct Plane {
    DXGI_FORMAT format;
    UINT plane, size;
    UINT texels = 64, rows = 1;
  };
  const Plane rgba32 = {DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16}, rgba8 = {DXGI_FORMAT_R8G8B8A8_UNORM, 0, 4},
              r32 = {DXGI_FORMAT_R32_FLOAT, 0, 4}, r8 = {DXGI_FORMAT_R8_UINT, 0, 1},
              bc1 = {DXGI_FORMAT_BC1_UNORM, 0, 8, 64, 4}, d32 = {DXGI_FORMAT_D32_FLOAT, 0, 4},
              depth = {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 0, 4},
              stencil = {DXGI_FORMAT_D32_FLOAT_S8X24_UINT, 1, 1}, depth24 = {DXGI_FORMAT_R24G8_TYPELESS, 0, 4},
              r32t = {DXGI_FORMAT_R32_TYPELESS, 0, 4}, r8t = {DXGI_FORMAT_R8_TYPELESS, 0, 1};
  auto own = [&](const Plane &p) {
    return p.format == depth.format || p.format == depth24.format ? (p.plane ? r8t : r32t) : p;
  };
  auto bytes = [](const Plane &p) { return p.format == DXGI_FORMAT_BC1_UNORM ? 16 * p.size : p.texels * p.size; };
  auto texture_of = [&](const Plane &p) {
    const bool is_depth = p.format == depth.format || p.format == d32.format || p.format == depth24.format;
    return make_texture(device, p.format, is_depth ? D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL : D3D12_RESOURCE_FLAG_NONE);
  };
  auto in_texture = [](ID3D12Resource *texture, const Plane &p) {
    D3D12_TEXTURE_COPY_LOCATION at = {texture, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
    at.SubresourceIndex = p.plane;
    return at;
  };
  auto in_buffer = [](ID3D12Resource *buffer, UINT64 offset, const Plane &p) {
    D3D12_TEXTURE_COPY_LOCATION at = {buffer, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
    at.PlacedFootprint = {offset, {p.format, p.texels, p.rows, 1, 1024}};
    return at;
  };

  Neighbours buffer(device);
  CHECK(T, buffer.ok());
  if (!buffer.ok())
    return;
  auto *upload = buffer.upload, *back = buffer.back, *first = buffer.first;
  const uint8_t *up = buffer.up, *down = buffer.down;

  // 'n' for the numbers, '0' for zeros, 'b' with a byte of the second buffer, '?' for anything else.
  auto kind = [&](const uint8_t *data, size_t size) {
    if (!memcmp(data, up, size))
      return 'n';
    if (!memcmp(data, up + kSize, size))
      return '0';
    return memchr(data, 0xb0, size) ? 'b' : '?';
  };

  const struct {
    const char *name;
    Plane from, to;
    bool copied;
  } textures[] = {
      {"rgba32 to depth", rgba32, depth, false},
      {"depth to rgba32", depth, rgba32, false},
      {"r8 to depth", r8, depth, false},
      {"stencil to r32", stencil, r32, false},
      {"r32 to stencil", r32, stencil, false},
      {"rgba32 to rgba8", rgba32, rgba8, false},
      {"rgba8 to rgba32", rgba8, rgba32, false},
      {"bc1 to rgba8", bc1, rgba8, false},
      {"depth to stencil", depth, stencil, false},
      {"r32 to depth", r32, depth, true},
      {"depth to r32", depth, r32, true},
      {"r8 to stencil", r8, stencil, true},
      {"stencil to r8", stencil, r8, true},
      {"depth to depth", depth, depth, true},
      {"stencil to stencil", stencil, stencil, true},
      {"depth to a 24-bit depth", depth, depth24, true},
      {"rgba8 to r32", rgba8, r32, true},
  };
  for (const auto &t : textures) {
    OneList one(device);
    auto *from = texture_of(t.from), *to = texture_of(t.to);
    CHECK(T, one.ok() && from && to);
    if (!one.ok() || !from || !to)
      continue;
    const auto source = in_texture(from, t.from), target = in_texture(to, t.to);
    const auto numbers = in_buffer(upload, 0, own(t.from)), zeros = in_buffer(upload, kSize, own(t.to)),
               out = in_buffer(back, 0, own(t.to));
    const D3D12_BOX box = {0, 0, 0, t.from.texels, t.from.rows, 1}, to_box = {0, 0, 0, t.to.texels, t.to.rows, 1};
    one.list->CopyTextureRegion(&source, 0, 0, 0, &numbers, nullptr);
    one.list->CopyTextureRegion(&target, 0, 0, 0, &zeros, nullptr);
    one.list->CopyTextureRegion(&target, 0, 0, 0, &source, &box);
    one.list->CopyTextureRegion(&out, 0, 0, 0, &target, &to_box);
    memset(buffer.down, 0xee, kSize);
    const char got = one.run() ? kind(down, bytes(t.to)) : '!';
    if (got != (t.copied ? 'n' : '0'))
      printf("[INFO] %s: %s, %c\n", T, t.name, got);
    CHECK(T, got == (t.copied ? 'n' : '0'));
    from->Release();
    to->Release();
  }

  const struct {
    const char *name;
    Plane texture, footprint;
    bool copied;
  } buffers[] = {
      {"rgba32 as r8", rgba32, r8, false},     {"rgba32 as rgba8", rgba32, rgba8, false},
      {"rgba8 as r8", rgba8, r8, false},       {"rgba8 as rgba32", rgba8, rgba32, false},
      {"depth as r8", depth, r8, false},       {"stencil as r32", stencil, r32, false},
      {"depth as rgba32", depth, rgba32, false}, {"d32 as r8", d32, r8, false},
      {"rgba32", rgba32, rgba32, true},        {"rgba8 as r32", rgba8, r32, true},
      {"depth as r32", depth, r32t, true},     {"stencil as r8", stencil, r8t, true},
      {"depth as r24g8", depth24, depth24, true}, {"d32 as r32", d32, r32, true},
      {"bc1", bc1, bc1, true},
  };
  for (const auto &t : buffers) {
    const UINT64 end = kSize - 1024 + (bytes(t.footprint) < 512 ? 512 : 0);
    auto *texture = texture_of(t.texture);
    OneList out(device), in(device);
    CHECK(T, out.ok() && in.ok() && texture);
    if (!out.ok() || !in.ok() || !texture)
      continue;
    const auto subresource = in_texture(texture, t.texture);
    const auto numbers = in_buffer(upload, 0, own(t.texture)), zeros = in_buffer(upload, kSize, own(t.texture)),
               at_end = in_buffer(first, end, t.footprint), read = in_buffer(back, 0, own(t.texture));
    const D3D12_BOX box = {0, 0, 0, t.texture.texels, t.texture.rows, 1};
    // Out to the end of the first buffer.
    out.list->CopyTextureRegion(&subresource, 0, 0, 0, &numbers, nullptr);
    buffer.reset(out.list);
    out.list->CopyTextureRegion(&at_end, 0, 0, 0, &subresource, &box);
    buffer.read(out.list);
    const bool out_ran = out.run();
    const char written = out_ran ? kind(down + kSize + end, bytes(t.footprint)) : '!';
    const UINT past = buffer.past();
    // In from there.
    in.list->CopyTextureRegion(&subresource, 0, 0, 0, &zeros, nullptr);
    in.list->CopyBufferRegion(first, end, upload, 0, kSize - end);
    in.list->CopyTextureRegion(&subresource, 0, 0, 0, &at_end, nullptr);
    in.list->CopyTextureRegion(&read, 0, 0, 0, &subresource, &box);
    const char taken = in.run() ? kind(down, bytes(t.texture)) : '!';
    const char expected = t.copied ? 'n' : '0';
    if (written != expected || taken != expected || past)
      printf("[INFO] %s: %s, out %c with %u bytes past the buffer, in %c\n", T, t.name, written, past, taken);
    CHECK(T, written == expected && !past);
    CHECK(T, taken == expected);
    texture->Release();
  }
}

// Metal copies every sample of a texel: to a buffer, or to a texture with fewer, that would be more than there is room
// for. One texture of four samples still copies to another.
static void test_copy_multisampled(ID3D12Device *device) {
  const char *T = "copy_multisampled";
  constexpr UINT64 kSize = Neighbours::kSize;
  const auto target = D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET;
  Neighbours buffer(device);
  auto *from = make_texture_array(device, 64, 64, 1, 1, 4, target);
  auto *to = make_texture_array(device, 64, 64, 1, 1, 4, target);
  auto *single = make_texture_array(device, 64, 64, 1, 1, 1, target);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 3, false);
  CHECK(T, buffer.ok() && from && to && single && targets);
  if (!buffer.ok() || !from || !to || !single || !targets)
    return;
  auto rtv = [&](UINT i) {
    return at(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, targets->GetCPUDescriptorHandleForHeapStart(), i);
  };
  UINT views = 0;
  for (auto *texture : {from, to, single})
    device->CreateRenderTargetView(texture, nullptr, rtv(views++));
  auto whole = [](ID3D12Resource *resource) {
    return D3D12_TEXTURE_COPY_LOCATION{resource, D3D12_TEXTURE_COPY_TYPE_SUBRESOURCE_INDEX};
  };
  const auto source = whole(from);

  OneList out(device);
  CHECK(T, out.ok());
  D3D12_TEXTURE_COPY_LOCATION at_end = {buffer.first, D3D12_TEXTURE_COPY_TYPE_PLACED_FOOTPRINT};
  at_end.PlacedFootprint = {kSize - 16 * 256, {DXGI_FORMAT_R8G8B8A8_UNORM, 64, 16, 1, 256}};
  const D3D12_BOX box = {0, 0, 0, 64, 16, 1};
  out.list->ClearRenderTargetView(rtv(0), kRed, 0, nullptr);
  buffer.reset(out.list);
  out.list->CopyTextureRegion(&at_end, 0, 0, 0, &source, &box);
  buffer.read(out.list);
  CHECK(T, out.run());
  CHECK(T, (UINT64)std::count(buffer.down + kSize, buffer.down + 2 * kSize, 0) == kSize);
  CHECK(T, !buffer.past());

  std::vector<UINT> texels;
  auto all = [&](UINT texel) {
    return texels.size() == 64 * 64 && std::count(texels.begin(), texels.end(), texel) == 64 * 64;
  };
  for (bool region : {true, false}) {
    CHECK(T, texels_after(device, single, 0,
                          [&](ID3D12GraphicsCommandList *list) {
                            const auto dst = whole(single);
                            list->ClearRenderTargetView(rtv(0), kRed, 0, nullptr);
                            list->ClearRenderTargetView(rtv(2), kGreen, 0, nullptr);
                            if (region)
                              list->CopyTextureRegion(&dst, 0, 0, 0, &source, nullptr);
                            else
                              list->CopyResource(single, from);
                          },
                          texels) &&
                 all(kGreenTexel));
    CHECK(T, texels_after(device, single, 0,
                          [&](ID3D12GraphicsCommandList *list) {
                            const auto dst = whole(to);
                            list->ClearRenderTargetView(rtv(0), kRed, 0, nullptr);
                            list->ClearRenderTargetView(rtv(1), kGreen, 0, nullptr);
                            if (region)
                              list->CopyTextureRegion(&dst, 0, 0, 0, &source, nullptr);
                            else
                              list->CopyResource(to, from);
                            list->ResolveSubresource(single, 0, to, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
                          },
                          texels) &&
                 all(kRedTexel));
  }

  // Depth goes through a buffer, so its samples have nowhere to go.
  D3D12_RESOURCE_DESC dd = from->GetDesc();
  dd.Format = DXGI_FORMAT_D32_FLOAT_S8X24_UINT;
  dd.Flags = D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL;
  D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  ID3D12Resource *depth[2] = {};
  for (auto &texture : depth)
    device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &dd, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                    __uuidof(ID3D12Resource), (void **)&texture);
  OneList last(device);
  CHECK(T, depth[0] && depth[1] && last.ok());
  if (depth[0] && depth[1] && last.ok()) {
    const auto dst = whole(depth[0]), src = whole(depth[1]);
    CHECK(T, unsupported(DXMT_UNSUPPORTED_COPY,
                         [&] { last.list->CopyTextureRegion(&dst, 0, 0, 0, &src, nullptr); }));
    CHECK(T, last.run());
  }
  for (IUnknown *object : {(IUnknown *)depth[0], (IUnknown *)depth[1], (IUnknown *)from, (IUnknown *)to,
                           (IUnknown *)single, (IUnknown *)targets})
    if (object)
      object->Release();
}

// D3D12 holds a heap shaders read to 1,000,000 views or 2,048 samplers. One that finds no memory says so.
static void test_descriptor_heap_limits(ID3D12Device *device) {
  const char *T = "descriptor_heap_limits";
  const struct {
    D3D12_DESCRIPTOR_HEAP_TYPE type;
    bool visible;
    UINT most;
  } limits[] = {
      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, true, 1000000},
      {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, true, 2048},
      {D3D12_DESCRIPTOR_HEAP_TYPE_CBV_SRV_UAV, false, 1048575},
      {D3D12_DESCRIPTOR_HEAP_TYPE_SAMPLER, false, 1048575},
      {D3D12_DESCRIPTOR_HEAP_TYPE_RTV, false, 1048575},
      {D3D12_DESCRIPTOR_HEAP_TYPE_DSV, false, 1048575},
  };
  auto create = [&](D3D12_DESCRIPTOR_HEAP_TYPE type, bool visible, UINT count) {
    D3D12_DESCRIPTOR_HEAP_DESC hd = {
        type, count, visible ? D3D12_DESCRIPTOR_HEAP_FLAG_SHADER_VISIBLE : D3D12_DESCRIPTOR_HEAP_FLAG_NONE};
    ID3D12DescriptorHeap *heap = nullptr;
    HRESULT hr = device->CreateDescriptorHeap(&hd, __uuidof(ID3D12DescriptorHeap), (void **)&heap);
    CHECK(T, SUCCEEDED(hr) == !!heap);
    if (heap)
      heap->Release();
    return hr;
  };
  for (auto &limit : limits) {
    CHECK(T, create(limit.type, limit.visible, limit.most) == S_OK);
    CHECK(T, create(limit.type, limit.visible, limit.most + 1) == E_INVALIDARG);
    CHECK(T, create(limit.type, limit.visible, UINT_MAX) == E_INVALIDARG);
    g_largest_new = 4096;
    HRESULT hr = create(limit.type, limit.visible, 2048);
    g_largest_new = SIZE_MAX;
    CHECK(T, hr == E_OUTOFMEMORY);
    CHECK(T, create(limit.type, limit.visible, 2048) == S_OK);
  }
}

// A command signature sets no more than a root signature holds, each vertex buffer slot and an index buffer.
static void test_command_signature_limits(ID3D12Device *device) {
  const char *T = "command_signature_limits";
  D3D12_ROOT_PARAMETER parameters[2] = {};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[0].Constants.Num32BitValues = 62;
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_CBV;
  parameters[1].Descriptor.ShaderRegister = 1;
  D3D12_ROOT_SIGNATURE_DESC rsd = {2, parameters};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                (void **)&rs);
    blob->Release();
  }
  CHECK(T, rs != nullptr);
  if (!rs)
    return;

  using Arguments = std::vector<D3D12_INDIRECT_ARGUMENT_DESC>;
  auto create = [&](const Arguments &arguments) {
    D3D12_COMMAND_SIGNATURE_DESC desc = {};
    desc.ByteStride = 2048;
    desc.NumArgumentDescs = (UINT)arguments.size();
    desc.pArgumentDescs = arguments.data();
    ID3D12CommandSignature *signature = nullptr;
    HRESULT hr = device->CreateCommandSignature(&desc, rs, __uuidof(ID3D12CommandSignature), (void **)&signature);
    CHECK(T, SUCCEEDED(hr) == !!signature);
    if (signature)
      signature->Release();
    return hr;
  };
  auto of = [](D3D12_INDIRECT_ARGUMENT_TYPE type) {
    D3D12_INDIRECT_ARGUMENT_DESC argument = {};
    argument.Type = type;
    return argument;
  };
  auto constant = [&](UINT offset, UINT count) {
    auto argument = of(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT);
    argument.Constant.DestOffsetIn32BitValues = offset;
    argument.Constant.Num32BitValuesToSet = count;
    return argument;
  };
  const auto draw = of(D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED);

  Arguments most;
  for (UINT i = 0; i < 62; i++)
    most.push_back(constant(i, 1));
  most.push_back(of(D3D12_INDIRECT_ARGUMENT_TYPE_CONSTANT_BUFFER_VIEW));
  most.back().ConstantBufferView.RootParameterIndex = 1;
  for (UINT slot = 0; slot < 32; slot++) {
    most.push_back(of(D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW));
    most.back().VertexBuffer.Slot = slot;
  }
  most.push_back(of(D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW));
  most.push_back(draw);
  CHECK(T, create(most) == S_OK);

  auto past_slots = of(D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW);
  past_slots.VertexBuffer.Slot = 32;
  auto root_twice = most;
  root_twice.insert(root_twice.begin(), constant(0, 1));
  Arguments empty_constants(1 << 20, constant(0, 0));
  empty_constants.push_back(draw);
  const struct {
    const char *name;
    Arguments arguments;
  } refused[] = {
      {"more than 64 root values", root_twice},
      {"constants past their parameter", {constant(1, 62), draw}},
      {"a constant offset that wraps", {constant(UINT_MAX, 2), draw}},
      {"a million empty constants", std::move(empty_constants)},
      {"vertex buffer slot 32", {past_slots, draw}},
      {"an argument after the draw", {draw, constant(0, 1)}},
      {"two draws", {draw, draw}},
      {"no draw", {constant(0, 1)}},
      {"nothing", {}},
  };
  for (auto &c : refused) {
    HRESULT hr = create(c.arguments);
    printf("[INFO] %s: %s, 0x%08x\n", T, c.name, (unsigned)hr);
    CHECK(T, hr == E_INVALIDARG);
  }
  rs->Release();
}

// Buffers placed over each other on one heap: an address is found while any of them holds it, and only then.
static void test_overlapping_buffers(ID3D12Device *device) {
  const char *T = "overlapping_buffers";
  constexpr UINT64 kSlot = D3D12_DEFAULT_RESOURCE_PLACEMENT_ALIGNMENT, kSlots = 32, kSize = kSlot * kSlots;
  D3D12_HEAP_DESC hd = {kSize, {D3D12_HEAP_TYPE_READBACK}, 0, D3D12_HEAP_FLAG_ALLOW_ONLY_BUFFERS};
  ID3D12Heap *heap = nullptr;
  device->CreateHeap(&hd, __uuidof(ID3D12Heap), (void **)&heap);
  auto *shape = make_buffer(device, D3D12_HEAP_TYPE_READBACK, 256);
  CHECK(T, heap && shape);
  if (!heap || !shape)
    return;
  auto place = [&](UINT64 offset, UINT64 size) {
    D3D12_RESOURCE_DESC bd = shape->GetDesc();
    bd.Width = size;
    ID3D12Resource *buffer = nullptr;
    device->CreatePlacedResource(heap, offset, &bd, D3D12_RESOURCE_STATE_COPY_DEST, nullptr, __uuidof(ID3D12Resource),
                                 (void **)&buffer);
    return buffer;
  };
  auto *whole = place(0, kSize);
  CHECK(T, whole);
  if (!whole)
    return;
  const D3D12_GPU_VIRTUAL_ADDRESS base = whole->GetGPUVirtualAddress();
  whole->Release();

  struct Placed {
    UINT64 offset, size;
    ID3D12Resource *buffer;
  };
  std::vector<Placed> live;
  auto holds = [&](UINT64 at) {
    return std::any_of(live.begin(), live.end(),
                       [&](const Placed &p) { return at >= p.offset && at + 4 <= p.offset + p.size; });
  };
  // The writes at `offsets` that are missing, and those that landed outside every buffer.
  auto write = [&](const std::vector<UINT64> &offsets, UINT &missing, UINT &stray) {
    OneList one(device);
    ID3D12GraphicsCommandList2 *list = nullptr;
    if (one.ok())
      one.list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list);
    auto *before = place(0, kSize);
    UINT *words = nullptr;
    if (!list || !before || FAILED(before->Map(0, nullptr, (void **)&words)) || !words)
      return false;
    memset(words, 0, kSize);
    before->Release();
    std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> params;
    for (UINT i = 0; i < offsets.size(); i++)
      params.push_back({base + offsets[i], 0x10000 + i});
    list->WriteBufferImmediate(params.size(), params.data(), nullptr);
    list->Release();
    bool ran = one.run();
    auto *after = place(0, kSize);
    if (!ran || !after || FAILED(after->Map(0, nullptr, (void **)&words)) || !words)
      return false;
    for (UINT i = 0; i < offsets.size(); i++) {
      bool landed = words[offsets[i] / 4] == 0x10000 + i;
      missing += holds(offsets[i]) && !landed;
      stray += !holds(offsets[i]) && landed;
    }
    after->Release();
    return true;
  };

  struct {
    const char *name;
    std::vector<std::pair<UINT64, UINT64>> placed;
    int released;
    UINT64 at;
  } cases[] = {
      {"past the end of one inside it", {{0, kSize}, {kSlot, 256}}, -1, 4 * kSlot},
      {"past the end of one inside it, placed first", {{kSlot, 256}, {0, kSize}}, -1, 4 * kSlot},
      {"past the end of two inside it", {{0, kSize}, {kSlot, 4 * kSlot}, {2 * kSlot, 256}}, -1, 8 * kSlot},
      {"past the end of one on the same start", {{0, 256}, {0, kSize}}, -1, 4 * kSlot},
      {"the same start, the first released", {{0, 256}, {0, kSize}}, 0, 4 * kSlot},
      {"the same start, the second released", {{0, 256}, {0, kSize}}, 1, 128},
      {"the same range, one released", {{kSlot, 256}, {kSlot, 256}}, 0, kSlot + 252},
      {"one that reached over it released", {{0, kSize}, {kSlot, 2 * kSlot}}, 0, 2 * kSlot},
      {"only in one that is released", {{0, kSize}, {kSlot, 256}}, 0, 4 * kSlot},
  };
  for (auto &c : cases) {
    for (auto [offset, size] : c.placed)
      live.push_back({offset, size, place(offset, size)});
    if (c.released >= 0) {
      live[c.released].buffer->Release();
      live.erase(live.begin() + c.released);
    }
    UINT missing = 0, stray = 0;
    bool ran = write({c.at}, missing, stray);
    printf("[INFO] %s: %s: %u missing, %u stray\n", T, c.name, missing, stray);
    CHECK(T, ran && !missing && !stray);
    for (auto &p : live)
      p.buffer->Release();
    live.clear();
  }

  std::minstd_rand random(12);
  auto below = [&](UINT64 n) { return random() % n; };
  UINT missing = 0, stray = 0, rounds = 0, held = 0, asked = 0, moved = 0;
  for (int round = 0; round < 60; round++) {
    for (int change = 0; change < 8; change++) {
      if (live.size() > 20 || (!live.empty() && below(3) == 0)) {
        auto gone = live.begin() + below(live.size());
        gone->buffer->Release();
        live.erase(gone);
        continue;
      }
      UINT64 offset = below(kSlots) * kSlot, left = kSize - offset;
      UINT64 size = below(2) ? 256 * (1 + below(16)) : std::min<UINT64>(left, kSlot / 2 * (1 + below(16)));
      auto *buffer = place(offset, size);
      if (!buffer)
        continue;
      moved += buffer->GetGPUVirtualAddress() != base + offset;
      live.push_back({offset, size, buffer});
    }
    // Around the ends of the buffers, and anywhere.
    std::vector<UINT64> offsets;
    for (auto &p : live)
      for (UINT64 at : {p.offset, p.offset + p.size - 4, p.offset + p.size, p.offset + p.size / 2 / 4 * 4})
        if (at < kSize)
          offsets.push_back(at);
    for (int i = 0; i < 32; i++)
      offsets.push_back(below(kSize / 4) * 4);
    std::sort(offsets.begin(), offsets.end());
    offsets.erase(std::unique(offsets.begin(), offsets.end()), offsets.end());
    rounds += write(offsets, missing, stray);
    asked += offsets.size();
    held += std::count_if(offsets.begin(), offsets.end(), holds);
  }
  printf("[INFO] %s: %u addresses, %u in a buffer: %u missing, %u stray\n", T, asked, held, missing, stray);
  CHECK(T, rounds == 60 && !moved);
  CHECK(T, held > 1000 && asked - held > 100);
  CHECK(T, !missing);
  CHECK(T, !stray);
  for (auto &p : live)
    p.buffer->Release();

  // A draw takes its indices from the larger buffer, past the end of the one inside it.
  Quad quad(device);
  auto *indices = place(0, kSize), *inside = place(kSlot, 256);
  UINT16 *index = nullptr;
  CHECK(T, quad.ok() && indices && inside && SUCCEEDED(indices->Map(0, nullptr, (void **)&index)) && index);
  if (quad.ok() && inside && index) {
    memset(index, 0, kSize);
    for (UINT16 i = 0; i < 4; i++)
      index[2 * kSlot / 2 + i] = i;
    std::vector<UINT> texels;
    CHECK(T, texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
            D3D12_INDEX_BUFFER_VIEW view = {base + 2 * kSlot, 8, DXGI_FORMAT_R16_UINT};
            quad.bind(list);
            list->IASetIndexBuffer(&view);
            list->DrawIndexedInstanced(4, 1, 0, 0, 0);
          }, texels));
    CHECK(T, !texels.empty() && std::all_of(texels.begin(), texels.end(), [](UINT t) { return t == 0xff669933; }));
  }
  for (IUnknown *object : {(IUnknown *)indices, (IUnknown *)inside, (IUnknown *)shape, (IUnknown *)heap})
    if (object)
      object->Release();
}

// A resource Metal has no memory for isn't made, and the device goes on.
static void test_no_memory(ID3D12Device *device) {
  const char *T = "no_memory";
  D3D12_HEAP_PROPERTIES heap = {D3D12_HEAP_TYPE_DEFAULT};
  D3D12_RESOURCE_DESC bd = {};
  bd.Dimension = D3D12_RESOURCE_DIMENSION_BUFFER;
  bd.Height = bd.DepthOrArraySize = bd.MipLevels = 1;
  bd.SampleDesc.Count = 1;
  bd.Layout = D3D12_TEXTURE_LAYOUT_ROW_MAJOR;
  auto make = [&](const D3D12_RESOURCE_DESC &desc, ID3D12Resource **resource) {
    return device->CreateCommittedResource(&heap, D3D12_HEAP_FLAG_NONE, &desc, D3D12_RESOURCE_STATE_COMMON, nullptr,
                                           __uuidof(ID3D12Resource), (void **)resource);
  };
  for (auto type : {D3D12_HEAP_TYPE_DEFAULT, D3D12_HEAP_TYPE_READBACK})
    for (UINT64 width : {1ull << 40, 1ull << 62}) {
      heap.Type = type;
      bd.Width = width;
      ID3D12Resource *buffer = (ID3D12Resource *)1;
      HRESULT hr = device->CreateCommittedResource(
          &heap, D3D12_HEAP_FLAG_NONE, &bd,
          type == D3D12_HEAP_TYPE_READBACK ? D3D12_RESOURCE_STATE_COPY_DEST : D3D12_RESOURCE_STATE_COMMON, nullptr,
          __uuidof(ID3D12Resource), (void **)&buffer);
      printf("[INFO] %s: a buffer of %llu bytes: 0x%08x\n", T, (unsigned long long)width, (unsigned)hr);
      CHECK(T, hr == E_OUTOFMEMORY && !buffer);
      if (SUCCEEDED(hr) && buffer)
        buffer->Release();
    }
  heap.Type = D3D12_HEAP_TYPE_DEFAULT;
  D3D12_RESOURCE_DESC td = {};
  td.Dimension = D3D12_RESOURCE_DIMENSION_TEXTURE2D;
  td.Width = td.Height = 16384;
  td.DepthOrArraySize = 2048;
  td.MipLevels = 1;
  td.Format = DXGI_FORMAT_R32G32B32A32_FLOAT;
  td.SampleDesc.Count = 1;
  ID3D12Resource *texture = (ID3D12Resource *)1;
  HRESULT hr = make(td, &texture);
  printf("[INFO] %s: a texture of 8 TB: 0x%08x\n", T, (unsigned)hr);
  CHECK(T, hr == E_OUTOFMEMORY && !texture);
  if (SUCCEEDED(hr) && texture)
    texture->Release();

  auto *buffer = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256);
  std::vector<UINT> words;
  CHECK(T, buffer && words_after(device, buffer, [&](ID3D12GraphicsCommandList *list) {
          ID3D12GraphicsCommandList2 *list2 = nullptr;
          D3D12_WRITEBUFFERIMMEDIATE_PARAMETER word = {buffer->GetGPUVirtualAddress(), 0x11111111};
          if (SUCCEEDED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list2)) && list2) {
            list2->WriteBufferImmediate(1, &word, nullptr);
            list2->Release();
          }
        }, words));
  CHECK(T, !words.empty() && words[0] == 0x11111111);
  if (buffer)
    buffer->Release();
}

// An indexed draw without an index buffer is left out, and the list it was recorded in still runs.
static void test_draw_without_indices(ID3D12Device *device) {
  const char *T = "draw_without_indices";
  Quad quad(device);
  auto *buffer = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 256);
  D3D12_INDIRECT_ARGUMENT_DESC argument = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED};
  D3D12_COMMAND_SIGNATURE_DESC sd = {sizeof(D3D12_DRAW_INDEXED_ARGUMENTS), 1, &argument};
  ID3D12CommandSignature *signature = nullptr;
  device->CreateCommandSignature(&sd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&signature);
  D3D12_DRAW_INDEXED_ARGUMENTS *arguments = nullptr;
  CHECK(T, quad.ok() && buffer && signature && SUCCEEDED(buffer->Map(0, nullptr, (void **)&arguments)) && arguments);
  if (!quad.ok() || !signature || !arguments)
    return;
  *arguments = {4, 1, 0, 0, 0};
  const D3D12_INDEX_BUFFER_VIEW set = {buffer->GetGPUVirtualAddress(), 256, DXGI_FORMAT_R16_UINT},
                                none = {0, 0, DXGI_FORMAT_UNKNOWN}, elsewhere = {1ull << 46, 256, DXGI_FORMAT_R16_UINT};
  const struct {
    const char *name;
    std::vector<const D3D12_INDEX_BUFFER_VIEW *> views;
  } cases[] = {
      {"never set", {}}, {"null", {&set, nullptr}}, {"address 0", {&set, &none}}, {"in no buffer", {&set, &elsewhere}},
  };
  for (auto &c : cases)
    for (bool indirect : {false, true}) {
      std::vector<UINT> texels;
      for (bool then : {false, true}) {
        bool ran = texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
          quad.bind(list);
          for (auto *view : c.views)
            list->IASetIndexBuffer(view);
          if (indirect)
            list->ExecuteIndirect(signature, 1, buffer, 0, nullptr, 0);
          else
            list->DrawIndexedInstanced(4, 1, 0, 0, 0);
          if (then)
            list->DrawInstanced(4, 1, 0, 0);
        }, texels);
        const UINT want = then ? 0xff669933 : kRedTexel;
        printf("[INFO] %s: %s, %s%s: pixel 0x%08x\n", T, c.name, indirect ? "indirect" : "direct",
               then ? ", then a draw" : "", texels.empty() ? 0 : texels[65]);
        CHECK(T, ran && !texels.empty() && std::all_of(texels.begin(), texels.end(), [&](UINT t) { return t == want; }));
      }
    }

  // With one bound, or one the signature brings itself, the indirect draw lands.
  struct Commands {
    D3D12_INDEX_BUFFER_VIEW view;
    D3D12_DRAW_INDEXED_ARGUMENTS draw;
  };
  const D3D12_INDEX_BUFFER_VIEW indices = {buffer->GetGPUVirtualAddress() + 128, 8, DXGI_FORMAT_R16_UINT};
  for (UINT16 i = 0; i < 4; i++)
    ((UINT16 *)arguments)[64 + i] = i;
  auto *commands = (Commands *)((char *)arguments + 64);
  *commands = {indices, {4, 1, 0, 0, 0}};
  D3D12_INDIRECT_ARGUMENT_DESC both[] = {{D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW},
                                         {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED}};
  sd = {sizeof(Commands), 2, both};
  ID3D12CommandSignature *brings = nullptr;
  device->CreateCommandSignature(&sd, nullptr, __uuidof(ID3D12CommandSignature), (void **)&brings);
  CHECK(T, brings);
  for (bool own : {false, true}) {
    std::vector<UINT> texels;
    bool ran = brings && texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
      quad.bind(list);
      if (!own)
        list->IASetIndexBuffer(&indices);
      list->ExecuteIndirect(own ? brings : signature, 1, buffer, own ? 64 : 0, nullptr, 0);
    }, texels);
    printf("[INFO] %s: indices %s: pixel 0x%08x\n", T, own ? "from the signature" : "bound",
           texels.empty() ? 0 : texels[65]);
    CHECK(T, ran && !texels.empty() && std::all_of(texels.begin(), texels.end(), [](UINT t) { return t == 0xff669933; }));
  }
  for (IUnknown *object : {(IUnknown *)brings, (IUnknown *)signature, (IUnknown *)buffer})
    if (object)
      object->Release();
}

// The vertices of VertexPipeline's draws: a quad, or a patch, over the target, 0xff669933 or green, and indices.
struct VertexData {
  ID3D12Resource *buffer = nullptr;
  char *mapped = nullptr;

  static constexpr UINT kColour = 256, kGreenColour = 512, kIndices16 = 768, kIndices32 = 1024, kZeros = 1280,
                        kArguments = 2048;

  VertexData(ID3D12Device *device, Stages stages) {
    buffer = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, 4096);
    if (!buffer || FAILED(buffer->Map(0, nullptr, (void **)&mapped)) || !mapped)
      return;
    memset(mapped, 0, 4096);
    const float quad[4][4] = {{-1, 1, 0, 1}, {1, 1, 0, 1}, {-1, -1, 0, 1}, {1, -1, 0, 1}},
                patch[4][4] = {{-1, 1, 0, 1}, {3, 1, 0, 1}, {-1, -3, 0, 1}}, colour[4] = {0.2f, 0.6f, 0.4f, 1};
    memcpy(mapped, stages == Stages::Tessellation ? patch : quad, sizeof(quad));
    for (UINT i = 0; i < 4; i++) {
      memcpy(mapped + kColour + i * 16, colour, 16);
      memcpy(mapped + kGreenColour + i * 16, kGreen, 16);
      ((UINT16 *)(mapped + kIndices16))[i] = i;
      ((UINT *)(mapped + kIndices32))[i] = i;
    }
  }

  ~VertexData() {
    if (buffer)
      buffer->Release();
  }

  D3D12_VERTEX_BUFFER_VIEW vertices(UINT at) const { return {buffer->GetGPUVirtualAddress() + at, 64, 16}; }
};

static bool every_texel(const std::vector<UINT> &texels, UINT want) {
  return !texels.empty() && std::all_of(texels.begin(), texels.end(), [&](UINT t) { return t == want; });
}

// A vertex buffer an indirect command brings goes to the slot it names, also when the pipeline leaves slots out, and
// one for a slot the pipeline doesn't use changes nothing.
static void test_indirect_vertex_buffers(ID3D12Device *device) {
  const char *T = "indirect_vertex_buffers";
  struct Command {
    D3D12_VERTEX_BUFFER_VIEW view;
    D3D12_DRAW_ARGUMENTS draw;
  };
  auto signature = [&](UINT slot) {
    D3D12_INDIRECT_ARGUMENT_DESC arguments[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW},
                                                 {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}};
    arguments[0].VertexBuffer.Slot = slot;
    D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(Command), 2, arguments};
    ID3D12CommandSignature *made = nullptr;
    device->CreateCommandSignature(&desc, nullptr, __uuidof(ID3D12CommandSignature), (void **)&made);
    return made;
  };
  Quad quad(device);
  ID3D12CommandSignature *used = signature(5), *unused = signature(7);
  CHECK(T, quad.ok() && used && unused);
  if (!quad.ok() || !used || !unused)
    return;
  for (auto stages : {Stages::Plain, Stages::Geometry, Stages::Tessellation}) {
    VertexPipeline pipeline(device, quad.rs, 2, 5, stages);
    VertexData data(device, stages);
    CHECK(T, pipeline.pso && data.mapped);
    if (!pipeline.pso || !data.mapped)
      continue;
    const UINT count = stages == Stages::Tessellation ? 3 : 4;
    for (bool brings : {true, false}) {
      const Command commands[2] = {{data.vertices(brings ? data.kColour : data.kGreenColour), {count, brings, 0, 0}},
                                   {data.vertices(brings ? data.kColour : data.kGreenColour), {count, 1, 0, 0}}};
      memcpy(data.mapped + data.kArguments, commands, sizeof(commands));
      std::vector<UINT> texels;
      const bool ran = texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
        quad.bind(list);
        list->SetPipelineState(pipeline.pso);
        if (stages == Stages::Tessellation)
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
        const auto positions = data.vertices(0), colours = data.vertices(brings ? data.kGreenColour : data.kColour);
        list->IASetVertexBuffers(2, 1, &positions);
        list->IASetVertexBuffers(5, 1, &colours);
        list->ExecuteIndirect(brings ? used : unused, 2, data.buffer, data.kArguments, nullptr, 0);
      }, texels);
      printf("[INFO] %s: %s, slot %u: pixel 0x%08x\n", T, kStageNames[(int)stages], brings ? 5 : 7,
             texels.empty() ? 0 : texels[65]);
      CHECK(T, ran && every_texel(texels, 0xff669933));
    }
  }
  used->Release();
  unused->Release();
}

// The indices an indirect command brings are read in the format of its own view, whatever is bound.
static void test_indirect_index_format(ID3D12Device *device) {
  const char *T = "indirect_index_format";
  struct Command {
    D3D12_INDEX_BUFFER_VIEW view;
    D3D12_DRAW_INDEXED_ARGUMENTS draw;
  };
  D3D12_INDIRECT_ARGUMENT_DESC arguments[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_INDEX_BUFFER_VIEW},
                                               {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW_INDEXED}};
  D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(Command), 2, arguments};
  ID3D12CommandSignature *signature = nullptr;
  device->CreateCommandSignature(&desc, nullptr, __uuidof(ID3D12CommandSignature), (void **)&signature);
  Quad quad(device);
  CHECK(T, quad.ok() && signature);
  if (!quad.ok() || !signature)
    return;
  for (auto stages : {Stages::Plain, Stages::Geometry, Stages::Tessellation}) {
    VertexPipeline pipeline(device, quad.rs, 0, 1, stages);
    VertexData data(device, stages);
    CHECK(T, pipeline.pso && data.mapped);
    if (!pipeline.pso || !data.mapped)
      continue;
    const auto base = data.buffer->GetGPUVirtualAddress();
    const D3D12_INDEX_BUFFER_VIEW views[2] = {{base + data.kIndices16, 8, DXGI_FORMAT_R16_UINT},
                                              {base + data.kIndices32, 16, DXGI_FORMAT_R32_UINT}};
    for (UINT brings = 0; brings < 2; brings++) {
      const Command command = {views[brings], {stages == Stages::Tessellation ? 3u : 4u, 1, 0, 0, 0}};
      memcpy(data.mapped + data.kArguments, &command, sizeof(command));
      std::vector<UINT> texels;
      const bool ran = texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
        quad.bind(list);
        list->SetPipelineState(pipeline.pso);
        if (stages == Stages::Tessellation)
          list->IASetPrimitiveTopology(D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
        const D3D12_VERTEX_BUFFER_VIEW vertices[] = {data.vertices(0), data.vertices(data.kColour)};
        list->IASetVertexBuffers(0, 2, vertices);
        const D3D12_INDEX_BUFFER_VIEW bound = {base + data.kZeros, 16, views[!brings].Format};
        list->IASetIndexBuffer(&bound);
        list->ExecuteIndirect(signature, 1, data.buffer, data.kArguments, nullptr, 0);
      }, texels);
      printf("[INFO] %s: %s, %s-bit indices over %s-bit ones: pixel 0x%08x\n", T, kStageNames[(int)stages],
             brings ? "32" : "16", brings ? "16" : "32", texels.empty() ? 0 : texels[65]);
      CHECK(T, ran && every_texel(texels, 0xff669933));
    }
  }
  signature->Release();
}

// The mesh draws and indirect command buffers that reach Metal's render encoders. Big draws and indirect ones are
// counted and go no further, so a draw that would hang the GPU never runs.
struct MeshDraws {
  struct Size {
    unsigned long width, height, depth;
  };
  struct Range {
    unsigned long location, length;
  };
  static inline std::vector<uint64_t> grids;
  static inline UINT indirect = 0;
  static inline void (*draw)(id, SEL, Size, Size, Size) = nullptr;

  static bool watch() {
    auto send = [](id to, const char *name, auto... arguments) {
      return ((id(*)(id, SEL, decltype(arguments)...))objc_msgSend)(to, sel_registerName(name), arguments...);
    };
    auto device = (id(*)())dlsym(RTLD_DEFAULT, "MTLCreateSystemDefaultDevice");
    if (!device)
      return false;
    id commands = send(send(device(), "newCommandQueue"), "commandBuffer");
    id pass = send((id)objc_getClass("MTLRenderPassDescriptor"), "renderPassDescriptor");
    send(pass, "setRenderTargetWidth:", 64ul);
    send(pass, "setRenderTargetHeight:", 64ul);
    send(pass, "setDefaultRasterSampleCount:", 1ul);
    id encoder = send(commands, "renderCommandEncoderWithDescriptor:", pass);
    if (!encoder)
      return false;
    Class type = object_getClass(encoder);
    send(encoder, "endEncoding");
    auto replace = [&](const char *name, auto with) {
      Method method = class_getInstanceMethod(type, sel_registerName(name));
      return method ? method_setImplementation(method, (IMP)with) : nullptr;
    };
    draw = (decltype(draw))replace(
        "drawMeshThreadgroups:threadsPerObjectThreadgroup:threadsPerMeshThreadgroup:",
        +[](id self, SEL name, Size grid, Size object, Size mesh) {
          grids.push_back((uint64_t)grid.width * grid.height * grid.depth);
          if (grids.back() <= 64)
            draw(self, name, grid, object, mesh);
        });
    return draw &&
           replace("drawMeshThreadgroupsWithIndirectBuffer:indirectBufferOffset:threadsPerObjectThreadgroup:"
                   "threadsPerMeshThreadgroup:",
                   +[](id, SEL, id, unsigned long, Size, Size) { indirect++; }) &&
           replace("executeCommandsInBuffer:withRange:", +[](id, SEL, id, Range) { indirect++; });
  }
};

// A tessellation draw of less than one patch, or of a topology without patches, draws nothing.
static void test_tessellation_without_patch(ID3D12Device *device) {
  const char *T = "tessellation_without_patch";
  Quad quad(device);
  VertexPipeline pipeline(device, quad.rs, 0, 1, Stages::Tessellation);
  VertexData data(device, Stages::Tessellation);
  D3D12_INDIRECT_ARGUMENT_DESC argument = {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW};
  D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(D3D12_DRAW_ARGUMENTS), 1, &argument};
  ID3D12CommandSignature *signature = nullptr;
  device->CreateCommandSignature(&desc, nullptr, __uuidof(ID3D12CommandSignature), (void **)&signature);
  const bool watched = MeshDraws::watch();
  CHECK(T, quad.ok() && pipeline.pso && data.mapped && signature && watched);
  if (!quad.ok() || !pipeline.pso || !data.mapped || !signature || !watched)
    return;
  const D3D12_DRAW_ARGUMENTS three = {3, 1, 0, 0};
  memcpy(data.mapped + data.kArguments, &three, sizeof(three));
  const D3D12_INDEX_BUFFER_VIEW indices = {data.buffer->GetGPUVirtualAddress() + data.kIndices16, 8,
                                           DXGI_FORMAT_R16_UINT};
  const auto patches = D3D_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST, triangles = D3D_PRIMITIVE_TOPOLOGY_TRIANGLELIST;
  enum Call { Direct, Indexed, Indirect };
  const struct {
    const char *name;
    Call call;
    D3D12_PRIMITIVE_TOPOLOGY topology;
    UINT count, draws, indirect;
  } cases[] = {
      {"3 vertices", Direct, patches, 3, 1, 0},
      {"3 indices", Indexed, patches, 3, 1, 0},
      {"4 indices", Indexed, patches, 4, 1, 0},
      {"indirect patches", Indirect, patches, 3, 0, 1},
      {"1 vertex", Direct, patches, 1, 0, 0},
      {"2 vertices", Direct, patches, 2, 0, 0},
      {"2 indices", Indexed, patches, 2, 0, 0},
      {"triangles", Direct, triangles, 3, 0, 0},
      {"indexed triangles", Indexed, triangles, 3, 0, 0},
      {"indirect triangles", Indirect, triangles, 3, 0, 0},
  };
  for (auto &c : cases) {
    MeshDraws::grids.clear();
    MeshDraws::indirect = 0;
    std::vector<UINT> texels;
    const bool ran = texels_after(device, quad.target, 0, [&](ID3D12GraphicsCommandList *list) {
      quad.bind(list);
      list->SetPipelineState(pipeline.pso);
      list->IASetPrimitiveTopology(c.topology);
      const D3D12_VERTEX_BUFFER_VIEW vertices[] = {data.vertices(0), data.vertices(data.kColour)};
      list->IASetVertexBuffers(0, 2, vertices);
      list->IASetIndexBuffer(&indices);
      if (c.call == Direct)
        list->DrawInstanced(c.count, 1, 0, 0);
      else if (c.call == Indexed)
        list->DrawIndexedInstanced(c.count, 1, 0, 0, 0);
      else
        list->ExecuteIndirect(signature, 1, data.buffer, data.kArguments, nullptr, 0);
    }, texels);
    const auto &grids = MeshDraws::grids;
    printf("[INFO] %s: %s: %zu draws of %llu threadgroups, %u indirect, pixel 0x%08x\n", T, c.name, grids.size(),
           grids.empty() ? 0ull : (unsigned long long)grids[0], MeshDraws::indirect, texels.empty() ? 0 : texels[65]);
    const bool counted = grids == std::vector<uint64_t>(c.draws, 1) && MeshDraws::indirect == c.indirect;
    CHECK(T, counted);
    // Draws that aren't seen aren't held back either.
    if (c.draws + c.indirect && !counted)
      break;
    CHECK(T, ran && every_texel(texels, c.draws ? 0xff669933 : kRedTexel));
  }
  signature->Release();
}

// A clear takes its rects by their count: none clears the whole view, with a pointer or without.
static void test_clear_without_rects(ID3D12Device *device) {
  const char *T = "clear_without_rects";
  auto *colour = make_texture(device, DXGI_FORMAT_R8G8B8A8_UNORM, D3D12_RESOURCE_FLAG_ALLOW_RENDER_TARGET);
  auto *depth = make_texture(device, DXGI_FORMAT_D32_FLOAT, D3D12_RESOURCE_FLAG_ALLOW_DEPTH_STENCIL);
  auto *targets = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_RTV, 1, false);
  auto *depths = make_heap(device, D3D12_DESCRIPTOR_HEAP_TYPE_DSV, 1, false);
  CHECK(T, colour && depth && targets && depths);
  if (!colour || !depth || !targets || !depths)
    return;
  const auto rtv = targets->GetCPUDescriptorHandleForHeapStart(), dsv = depths->GetCPUDescriptorHandleForHeapStart();
  device->CreateRenderTargetView(colour, nullptr, rtv);
  device->CreateDepthStencilView(depth, nullptr, dsv);
  const D3D12_RECT rect = {0, 0, 32, 64};
  const UINT kOne = 0x3f800000, kQuarter = 0x3e800000;
  const struct {
    const char *name;
    UINT count;
    const D3D12_RECT *rects;
    UINT cleared;
  } cases[] = {{"a pointer and no rects", 0, &rect, 4096}, {"no pointer", 0, nullptr, 4096}, {"one rect", 1, &rect, 2048}};
  for (auto &c : cases) {
    std::vector<UINT> texels, values;
    CHECK(T, texels_after(device, colour, 0, [&](ID3D12GraphicsCommandList *list) {
            list->ClearRenderTargetView(rtv, kRed, 0, nullptr);
            list->ClearRenderTargetView(rtv, kGreen, c.count, c.rects);
          }, texels));
    CHECK(T, texels_after(device, depth, 0, [&](ID3D12GraphicsCommandList *list) {
            list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 1, 0, 0, nullptr);
            list->ClearDepthStencilView(dsv, D3D12_CLEAR_FLAG_DEPTH, 0.25f, 0, c.count, c.rects);
          }, values));
    const auto green = std::count(texels.begin(), texels.end(), kGreenTexel),
               quarter = std::count(values.begin(), values.end(), kQuarter);
    printf("[INFO] %s: %s: %ld of %zu texels, %ld of %zu depths\n", T, c.name, (long)green, texels.size(),
           (long)quarter, values.size());
    CHECK(T, green == c.cleared && std::count(texels.begin(), texels.end(), kRedTexel) == 4096 - c.cleared);
    CHECK(T, quarter == c.cleared && std::count(values.begin(), values.end(), kOne) == 4096 - c.cleared);
  }
  for (IUnknown *object : {(IUnknown *)depths, (IUnknown *)targets, (IUnknown *)depth, (IUnknown *)colour})
    object->Release();
}

// 32768 indirect dispatches in one call, each with 256 bytes of root arguments and a root UAV of its own: each turns 64
// words from 0 to 1.
static void test_many_indirect_dispatches(ID3D12Device *device, const char *T) {
  constexpr UINT kDispatches = 32768, kSlice = 256;
  D3D12_ROOT_PARAMETER parameters[2] = {};
  parameters[0].ParameterType = D3D12_ROOT_PARAMETER_TYPE_UAV;
  parameters[1].ParameterType = D3D12_ROOT_PARAMETER_TYPE_32BIT_CONSTANTS;
  parameters[1].Constants = {1, 0, 62};
  D3D12_ROOT_SIGNATURE_DESC rsd = {2, parameters};
  ID3DBlob *blob = nullptr;
  ID3D12RootSignature *rs = nullptr;
  if (SUCCEEDED(D3D12SerializeRootSignature(&rsd, D3D_ROOT_SIGNATURE_VERSION_1, &blob, nullptr))) {
    device->CreateRootSignature(0, blob->GetBufferPointer(), blob->GetBufferSize(), __uuidof(ID3D12RootSignature),
                                (void **)&rs);
    blob->Release();
  }
  D3D12_COMPUTE_PIPELINE_STATE_DESC pd = {};
  pd.pRootSignature = rs;
  pd.CS = {dxil_cs_raw_sm62, dxil_cs_raw_sm62_len};
  ID3D12PipelineState *pso = nullptr;
  device->CreateComputePipelineState(&pd, __uuidof(ID3D12PipelineState), (void **)&pso);
#pragma pack(push, 4)
  struct Command {
    D3D12_GPU_VIRTUAL_ADDRESS uav;
    D3D12_DISPATCH_ARGUMENTS dispatch;
  };
#pragma pack(pop)
  D3D12_INDIRECT_ARGUMENT_DESC arguments[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_UNORDERED_ACCESS_VIEW},
                                               {D3D12_INDIRECT_ARGUMENT_TYPE_DISPATCH}};
  D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(Command), 2, arguments};
  ID3D12CommandSignature *signature = nullptr;
  device->CreateCommandSignature(&desc, rs, __uuidof(ID3D12CommandSignature), (void **)&signature);
  auto *commands = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kDispatches * sizeof(Command));
  auto *zeros = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kDispatches * kSlice);
  auto *words = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, kDispatches * kSlice,
                            D3D12_RESOURCE_FLAG_ALLOW_UNORDERED_ACCESS);
  auto *back = make_buffer(device, D3D12_HEAP_TYPE_READBACK, kDispatches * kSlice);
  Command *mapped = nullptr;
  void *cleared = nullptr;
  OneList one(device);
  CHECK(T, rs && pso && signature && commands && zeros && words && back && one.ok() &&
               SUCCEEDED(commands->Map(0, nullptr, (void **)&mapped)) && mapped &&
               SUCCEEDED(zeros->Map(0, nullptr, &cleared)) && cleared);
  if (!pso || !signature || !words || !back || !one.ok() || !mapped || !cleared)
    return;
  memset(cleared, 0, kDispatches * kSlice);
  for (UINT i = 0; i < kDispatches; i++)
    mapped[i] = {words->GetGPUVirtualAddress() + i * kSlice, {1, 1, 1}};
  one.list->CopyBufferRegion(words, 0, zeros, 0, kDispatches * kSlice);
  one.list->SetComputeRootSignature(rs);
  one.list->SetPipelineState(pso);
  one.list->ExecuteIndirect(signature, kDispatches, commands, 0, nullptr, 0);
  one.list->CopyBufferRegion(back, 0, words, 0, kDispatches * kSlice);
  UINT *got = nullptr;
  CHECK(T, one.run() && SUCCEEDED(back->Map(0, nullptr, (void **)&got)) && got);
  const auto right = got ? std::count(got, got + kDispatches * kSlice / 4, 1u) : 0;
  printf("[INFO] %s: %u indirect dispatches: %ld of %u words right\n", T, kDispatches, (long)right,
         kDispatches * kSlice / 4);
  CHECK(T, right == kDispatches * kSlice / 4);
  for (IUnknown *object : {(IUnknown *)back, (IUnknown *)words, (IUnknown *)zeros, (IUnknown *)commands,
                           (IUnknown *)signature, (IUnknown *)pso, (IUnknown *)rs})
    object->Release();
}

// The draws of a list whose arguments take several times what an allocator starts with all land, and a Reset gives the
// memory back. Each draw adds one to a texel of its own, so one missing or misplaced shows.
static void test_many_arguments(ID3D12Device *device) {
  const char *T = "many_arguments";
  constexpr UINT kTexels = 64 * 64, kDraws = 6 * kTexels, kCommands = 4 * kTexels, kOver = 1 << 18;
  IDXGIFactory4 *factory = nullptr;
  IDXGIAdapter3 *adapter = nullptr;
  CreateDXGIFactory1(__uuidof(IDXGIFactory4), (void **)&factory);
  if (factory)
    factory->EnumAdapterByLuid(device->GetAdapterLuid(), __uuidof(IDXGIAdapter3), (void **)&adapter);
  auto used = [&] {
    DXGI_QUERY_VIDEO_MEMORY_INFO info = {};
    adapter->QueryVideoMemoryInfo(0, DXGI_MEMORY_SEGMENT_GROUP_LOCAL, &info);
    return (int64_t)info.CurrentUsage;
  };
  struct Command {
    D3D12_VERTEX_BUFFER_VIEW view;
    D3D12_DRAW_ARGUMENTS draw;
  };
  D3D12_INDIRECT_ARGUMENT_DESC arguments[2] = {{D3D12_INDIRECT_ARGUMENT_TYPE_VERTEX_BUFFER_VIEW},
                                               {D3D12_INDIRECT_ARGUMENT_TYPE_DRAW}};
  D3D12_COMMAND_SIGNATURE_DESC desc = {sizeof(Command), 2, arguments};
  ID3D12CommandSignature *signature = nullptr;
  device->CreateCommandSignature(&desc, nullptr, __uuidof(ID3D12CommandSignature), (void **)&signature);
  Quad quad(device);
  // Slots 0 and 31 make the vertex buffer table 512 bytes a draw.
  VertexPipeline plain(device, quad.rs, 0, 31, Stages::Plain, true),
      geometry(device, quad.rs, 0, 31, Stages::Geometry, true);
  auto *vertices = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kTexels * 64 + 64);
  auto *commands = make_buffer(device, D3D12_HEAP_TYPE_UPLOAD, kCommands * sizeof(Command));
  float *positions = nullptr;
  Command *mapped = nullptr;
  CHECK(T, adapter && signature && quad.ok() && plain.pso && geometry.pso && vertices && commands &&
               SUCCEEDED(vertices->Map(0, nullptr, (void **)&positions)) && positions &&
               SUCCEEDED(commands->Map(0, nullptr, (void **)&mapped)) && mapped);
  if (!adapter || !signature || !quad.ok() || !plain.pso || !geometry.pso || !positions || !mapped)
    return;
  for (UINT i = 0; i < kTexels; i++)
    for (UINT corner = 0; corner < 4; corner++) {
      const float vertex[4] = {-1 + (i % 64 + corner % 2) / 32.0f, 1 - (i / 64 + corner / 2) / 32.0f, 0, 1};
      memcpy(positions + (i * 4 + corner) * 4, vertex, sizeof(vertex));
    }
  for (UINT corner = 0; corner < 4; corner++) {
    const float one[4] = {1 / 255.0f, 2 / 255.0f, 4 / 255.0f, 8 / 255.0f};
    memcpy(positions + (kTexels * 4 + corner) * 4, one, sizeof(one));
  }
  auto texel = [&](UINT i) {
    return D3D12_VERTEX_BUFFER_VIEW{vertices->GetGPUVirtualAddress() + i % kTexels * 64, 64, 16};
  };
  for (UINT i = 0; i < kCommands; i++)
    mapped[i] = {texel(i), {4, 1, 0, 0}};
  auto bind = [&](ID3D12GraphicsCommandList *list, const VertexPipeline &pipeline) {
    const float black[4] = {};
    quad.bind(list);
    list->ClearRenderTargetView(quad.rtv(), black, 0, nullptr);
    list->SetPipelineState(pipeline.pso);
    const auto colours = texel(0);
    const D3D12_VERTEX_BUFFER_VIEW colour = {colours.BufferLocation + kTexels * 64, 64, 16};
    list->IASetVertexBuffers(31, 1, &colour);
  };
  auto draw = [&](ID3D12GraphicsCommandList *list, UINT count) {
    for (UINT i = 0; i < count; i++) {
      const auto view = texel(i);
      list->IASetVertexBuffers(0, 1, &view);
      list->DrawInstanced(4, 1, 0, 0);
    }
  };
  const UINT one = 0x08040201;
  const struct {
    const char *name;
    std::function<void(ID3D12GraphicsCommandList *)> record;
    UINT times;
  } cases[] = {
      {"draws", [&](auto *list) { bind(list, plain); draw(list, kDraws); }, kDraws / kTexels},
      {"draws with a geometry shader", [&](auto *list) { bind(list, geometry); draw(list, kDraws); }, kDraws / kTexels},
      {"indirect draws", [&](auto *list) {
         bind(list, plain);
         list->ExecuteIndirect(signature, kCommands, commands, 0, nullptr, 0);
         draw(list, kTexels);
         list->ExecuteIndirect(signature, kCommands, commands, 0, nullptr, 0);
       }, 2 * kCommands / kTexels + 1},
      {"indirect draws with a geometry shader", [&](auto *list) {
         bind(list, geometry);
         draw(list, kTexels);
         list->ExecuteIndirect(signature, kCommands, commands, 0, nullptr, 0);
       }, kCommands / kTexels + 1},
      {"more indirect draws than one call takes", [&](auto *list) {
         bind(list, plain);
         list->ExecuteIndirect(signature, kOver, commands, 0, nullptr, 0);
         draw(list, kTexels);
       }, 1},
  };
  for (auto &c : cases) {
    std::vector<UINT> texels;
    const bool ran = texels_after(device, quad.target, 0, c.record, texels);
    const auto right = std::count(texels.begin(), texels.end(), one * c.times);
    printf("[INFO] %s: %s: %ld of %zu texels right, the first 0x%08x\n", T, c.name, (long)right, texels.size(),
           texels.empty() ? 0 : texels[0]);
    CHECK(T, ran && right == kTexels);
  }

  {
    OneList recorded(device);
    CHECK(T, recorded.ok());
    if (recorded.ok()) {
      const int64_t before = used();
      bind(recorded.list, plain);
      draw(recorded.list, kDraws);
      const int64_t grown = used() - before;
      CHECK(T, SUCCEEDED(recorded.list->Close()) && SUCCEEDED(recorded.allocator->Reset()));
      const int64_t left = used() - before;
      printf("[INFO] %s: %lld MB more while recorded, %lld MB after a reset\n", T, (long long)(grown >> 20),
             (long long)(left >> 20));
      CHECK(T, grown >= 8ll << 20 && left < 1ll << 20);
    }
  }

  test_many_indirect_dispatches(device, T);

  auto *words = make_buffer(device, D3D12_HEAP_TYPE_DEFAULT, 256);
  std::vector<D3D12_WRITEBUFFERIMMEDIATE_PARAMETER> values((1 << 20) + 1, {1, 0});
  values.front() = {words->GetGPUVirtualAddress(), 0x11111111};
  values.back() = {words->GetGPUVirtualAddress() + 4, 0x22222222};
  std::vector<UINT> got;
  CHECK(T, words_after(device, words, [&](ID3D12GraphicsCommandList *list) {
          ID3D12GraphicsCommandList2 *list2 = nullptr;
          if (SUCCEEDED(list->QueryInterface(__uuidof(ID3D12GraphicsCommandList2), (void **)&list2)) && list2) {
            list2->WriteBufferImmediate((UINT)values.size(), values.data(), nullptr);
            list2->Release();
          }
        }, got));
  CHECK(T, got.size() > 2 && got[0] == 0x11111111 && got[1] == 0x22222222 && !got[2]);
  for (IUnknown *object : {(IUnknown *)words, (IUnknown *)commands, (IUnknown *)vertices, (IUnknown *)signature,
                           (IUnknown *)adapter, (IUnknown *)factory})
    object->Release();
}

struct IsolatedTest {
  const char *name;
  void (*run)(ID3D12Device *);
};

static const IsolatedTest kIsolatedTests[] = {
    {"descriptor_handle_random", test_handle_random},
    {"descriptor_handle_released_heap", test_handle_released_heap},
    {"descriptor_handle_wrong_type", test_handle_wrong_type},
    {"descriptor_handle_past_end", test_handle_past_end},
    {"descriptor_handle_copy_range", test_handle_copy_range},
    {"descriptor_handle_whole_heap", test_handle_whole_heap},
    {"descriptor_handle_32bit_guest", test_handle_32bit_guest},
    {"root_signature_blob", test_root_signature_blob},
    {"no_root_signature", test_no_root_signature},
    {"list_after_allocator_reset", test_list_after_allocator_reset},
    {"write_inverted_box", test_write_inverted_box},
    {"write_buffer_immediate_bounds", test_write_buffer_immediate_bounds},
    {"clear_uav_rect_within_view", test_clear_uav_rect_within_view},
    {"descriptor_heaps_kept_by_list", test_descriptor_heaps_kept_by_list},
    {"descriptor_handle_list_and_views", test_handle_list_and_views},
    {"descriptor_handle_heap_released_by_other_thread", test_handle_heap_released_by_other_thread},
    {"queue_commit_at_capacity", test_queue_commit_at_capacity},
    {"fence_signal_down_up", test_fence_signal_down_up},
    {"texture_view_ranges", test_texture_view_ranges},
    {"views_from_threads", test_views_from_threads},
    {"converted_copies", test_converted_copies},
    {"small_block_levels", test_small_block_levels},
    {"dxil_crafted_declarations", test_dxil_crafted_declarations},
    {"signature_usage_masks", test_signature_usage_masks},
    {"dxil_operations", test_dxil_operations},
    {"dxil_clip", test_dxil_clip},
    {"min_precision_store", test_min_precision_store},
    {"resolve_refused", test_resolve_refused},
    {"unsupported_calls", test_unsupported_calls},
    {"bundle", test_bundle},
    {"resolve_region", test_resolve_region},
    {"texture_view_fields", test_texture_view_fields},
    {"volume_target_planes", test_volume_target_planes},
    {"volume_uav_planes", test_volume_uav_planes},
    {"every_view_format", test_every_view_format},
    {"large_buffer_views", test_large_buffer_views},
    {"format_support", test_format_support},
    {"logic_op", test_logic_op},
    {"feature_support", test_feature_support},
    {"pipeline_fields", test_pipeline_fields},
    {"copy_bounds", test_copy_bounds},
    {"descriptors_never_written", test_descriptors_never_written},
    {"list_failed_reset", test_list_failed_reset},
    {"list_after_close", test_list_after_close},
    {"list_allocator_type", test_list_allocator_type},
    {"query_heap_released", test_query_heap_released},
    {"many_queries", test_many_queries},
    {"queue_null_fence", test_queue_null_fence},
    {"list_outgrows_allocator", test_list_outgrows_allocator},
    {"list_reset_after_failed_close", test_list_reset_after_failed_close},
    {"allocator_released", test_allocator_released},
    {"copy_texel_sizes", test_copy_texel_sizes},
    {"copy_multisampled", test_copy_multisampled},
    {"texture_limits", test_texture_limits},
    {"overlapping_buffers", test_overlapping_buffers},
    {"no_memory", test_no_memory},
    {"draw_without_indices", test_draw_without_indices},
    {"descriptor_heap_limits", test_descriptor_heap_limits},
    {"command_signature_limits", test_command_signature_limits},
    {"signature_rows", test_signature_rows},
    {"packed_evaluation", test_packed_evaluation},
    {"array_layers", test_array_layers},
    {"one_row", test_one_row},
    {"crafted_tess_factors", test_crafted_tess_factors},
    {"crafted_signature_places", test_crafted_signature_places},
    {"crafted_semantic_indices", test_crafted_semantic_indices},
    {"crafted_null_element", test_crafted_null_element},
    {"crafted_stage_state", test_crafted_stage_state},
    {"crafted_stage_functions", test_crafted_stage_functions},
    {"indirect_vertex_buffers", test_indirect_vertex_buffers},
    {"indirect_index_format", test_indirect_index_format},
    {"tessellation_without_patch", test_tessellation_without_patch},
    {"clear_without_rects", test_clear_without_rects},
    {"many_arguments", test_many_arguments},
};

// Runs `test` in a copy of this program, `--only <name>`, and takes its counts
// from fd 3; a crash or a hang counts as one failure.
static void run_isolated(const char *self, const IsolatedTest &test) {
  int counts[2];
  if (pipe(counts)) {
    CHECK(test.name, !"pipe");
    return;
  }
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  // The read end first: when it is fd 3, closing it after the dup2 would
  // close the counts' fd.
  posix_spawn_file_actions_addclose(&actions, counts[0]);
  posix_spawn_file_actions_adddup2(&actions, counts[1], 3);
  char *argv[] = {(char *)self, (char *)"--only", (char *)test.name, nullptr};
  fflush(stdout);
  fflush(stderr);
  pid_t pid = -1;
  int spawned = posix_spawn(&pid, self, &actions, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(counts[1]);
  if (spawned) {
    close(counts[0]);
    CHECK(test.name, !"spawn");
    return;
  }
  int status = 0;
  bool hung = true;
  for (int i = 0; i < 1800; i++) {
    if (waitpid(pid, &status, WNOHANG) == pid) {
      hung = false;
      break;
    }
    std::this_thread::sleep_for(std::chrono::milliseconds(100));
  }
  if (hung) {
    kill(pid, SIGKILL);
    waitpid(pid, &status, 0);
  }
  int passes = 0, fails = 0;
  FILE *in = fdopen(counts[0], "r");
  bool reported = in && fscanf(in, "%d %d", &passes, &fails) == 2;
  if (in)
    fclose(in);
  g_passes += passes;
  g_fails += fails;
  if (hung || !reported || !WIFEXITED(status)) {
    g_fails++;
    printf("[FAIL] %s: %s\n", test.name,
           hung                   ? "hung, killed after 180 s"
           : WIFSIGNALED(status) ? (std::string("crashed with signal ") +
                                    std::to_string(WTERMSIG(status)))
                                       .c_str()
                                 : "exited without its counts");
  }
}

int main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--only")) {
    ID3D12Device *device = nullptr;
    D3D12CreateDevice(nullptr, D3D_FEATURE_LEVEL_11_0, __uuidof(ID3D12Device),
                      (void **)&device);
    CHECK(argv[2], device != nullptr);
    for (auto &test : kIsolatedTests)
      if (device && !strcmp(test.name, argv[2]))
        test.run(device);
    if (device)
      device->Release();
    fflush(stdout);
    dprintf(3, "%d %d\n", g_passes, g_fails);
    return g_fails;
  }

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
  test_dxil_sm62_buffer_bounds(device);
  test_buffer_views_within_their_buffer(device);
  test_uav_counters(device);
  test_cbv_within_its_size(device);
  test_views_of_other_dimensions(device);
  test_gather_offsets(device);
  test_gather_compare(device);
  test_unread_ps_input(device);
  test_denorm_modes(device);
  test_shader_model_61_inputs(device);
  test_wave_ops_compute(device);
  test_wave_ops_pixel(device);
  test_wave_ops_vertex_gaps(device);
  test_bc_box_on_blocks(device);
  test_packed_422_footprints(device);
  for (auto &test : kIsolatedTests)
    run_isolated(argv[0], test);

  device->Release();
  printf("[SUMMARY] passed=%d failed=%d\n", g_passes, g_fails);
  return g_fails;
}
