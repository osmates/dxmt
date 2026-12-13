#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include <chrono>
#include <cstdio>
#include <thread>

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
  D3D12_FEATURE_DATA_SHADER_MODEL sm = {D3D_SHADER_MODEL_6_0};
  CHECK(T, SUCCEEDED(device->CheckFeatureSupport(D3D12_FEATURE_SHADER_MODEL,
                                                 &sm, sizeof(sm))));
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
  CHECK(T, !o4.Native16BitShaderOpsSupported ||
               sm.HighestShaderModel >= D3D_SHADER_MODEL_6_2);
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

  device->Release();
  printf("[SUMMARY] passed=%d failed=%d\n", g_passes, g_fails);
  return g_fails;
}
