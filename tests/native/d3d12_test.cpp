#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d12.h>

#include <cstdio>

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

  device->Release();
  printf("[SUMMARY] passed=%d failed=%d\n", g_passes, g_fails);
  return g_fails;
}
