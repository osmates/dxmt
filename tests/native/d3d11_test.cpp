/*
 * Offscreen D3D11 smoke suite for libdxmt-native.
 *
 * Runs the same binary on macOS and on the headless Apple platforms (iOS,
 * tvOS, ...): no window -- every test but the swap chain's renders or computes into
 * ordinary resources and reads the result back through a STAGING copy.
 *
 * Output is line-oriented so runs are diffable across platforms:
 *   [PASS]/[FAIL] <test>: <detail>
 *   [CRC] <test>.<image> = <crc32>      -- payload for cross-platform compare
 *   [INFO] ...                          -- environment, never compared
 * A summary line ends the run.  Exit code is the number of failures.
 */

#define WIN32_LEAN_AND_MEAN
#include <windows.h>
#include <d3d11_4.h>

#include <algorithm>
#include <atomic>
#include <chrono>
#include <cinttypes>
#include <cmath>
#include <cstdarg>
#include <cstdint>
#include <cstdio>
#include <cstring>
#include <fcntl.h>
#include <mutex>
#include <signal.h>
#include <spawn.h>
#include <string>
#include <sys/file.h>
#include <sys/wait.h>
#include <mach/mach.h>
#include <TargetConditionals.h>
#include <thread>
#include <time.h>
#include <unistd.h>
#include <vector>

/* windows.h and the Objective-C runtime each have a BOOL. */
#define BOOL OBJC_BOOL
#include <objc/message.h>
#include <objc/runtime.h>
#undef BOOL

#include "shaders_dxbc.h"
#include "shaders_dxil.h"

#include "../../src/dxmt-native/dxmt_native.h"
#include <sys/mman.h>

extern char **environ;

static FILE *g_out = nullptr;
static int g_fails = 0;
static int g_passes = 0;

static void
emit(const char *fmt, ...) {
  va_list ap;
  va_start(ap, fmt);
  char line[1024];
  vsnprintf(line, sizeof(line), fmt, ap);
  va_end(ap);
  fprintf(g_out, "%s\n", line);
  fflush(g_out);
  if (g_out != stdout) {
    fprintf(stdout, "%s\n", line);
    fflush(stdout);
  }
}

#define CHECK(test, cond, ...)                                                                                         \
  do {                                                                                                                 \
    if (cond) {                                                                                                        \
      g_passes++;                                                                                                      \
      emit("[PASS] %s: %s", test, #cond);                                                                              \
    } else {                                                                                                           \
      g_fails++;                                                                                                       \
      emit("[FAIL] %s: %s", test, #cond);                                                                              \
      __VA_ARGS__;                                                                                                     \
    }                                                                                                                  \
  } while (0)

#define CHECK_HR(test, expr)                                                                                           \
  do {                                                                                                                 \
    HRESULT hr_ = (expr);                                                                                              \
    if (SUCCEEDED(hr_)) {                                                                                              \
      g_passes++;                                                                                                      \
      emit("[PASS] %s: %s", test, #expr);                                                                              \
    } else {                                                                                                           \
      g_fails++;                                                                                                       \
      emit("[FAIL] %s: %s -> hr=0x%08x", test, #expr, (unsigned)hr_);                                                  \
      return;                                                                                                          \
    }                                                                                                                  \
  } while (0)

static uint32_t
crc32_of(const void *data, size_t len) {
  static uint32_t table[256];
  static bool init = false;
  if (!init) {
    for (uint32_t i = 0; i < std::size(table); i++) {
      uint32_t c = i;
      for (int k = 0; k < 8; k++)
        c = (c & 1) ? 0xEDB88320u ^ (c >> 1) : c >> 1;
      table[i] = c;
    }
    init = true;
  }
  uint32_t crc = 0xFFFFFFFFu;
  const uint8_t *p = (const uint8_t *)data;
  while (len--)
    crc = table[(crc ^ *p++) & 0xFF] ^ (crc >> 8);
  return crc ^ 0xFFFFFFFFu;
}

template <typename T> struct Com {
  T *p = nullptr;
  ~Com() {
    if (p)
      p->Release();
  }
  T *operator->() const { return p; }
  T **operator&() { return &p; }
  operator T *() const { return p; }
  explicit operator bool() const { return p != nullptr; }
};

struct Vertex {
  float pos[2];
  float uv[2];
  float color[4];
};

static const D3D11_INPUT_ELEMENT_DESC kLayout[] = {
    {"POSITION", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 0, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"TEXCOORD", 0, DXGI_FORMAT_R32G32_FLOAT, 0, 8, D3D11_INPUT_PER_VERTEX_DATA, 0},
    {"COLOR", 0, DXGI_FORMAT_R32G32B32A32_FLOAT, 0, 16, D3D11_INPUT_PER_VERTEX_DATA, 0},
};

/* Shared state for the render tests */
struct Ctx {
  Com<ID3D11Device> device;
  Com<ID3D11DeviceContext> ctx;
  D3D_FEATURE_LEVEL fl = (D3D_FEATURE_LEVEL)0;
};

static bool
create_device(Ctx &c) {
  const D3D_FEATURE_LEVEL levels[] = {
      D3D_FEATURE_LEVEL_11_1, D3D_FEATURE_LEVEL_11_0, D3D_FEATURE_LEVEL_10_1, D3D_FEATURE_LEVEL_10_0
  };
  HRESULT hr = D3D11CreateDevice(
      nullptr, D3D_DRIVER_TYPE_HARDWARE, nullptr, 0, levels, 4, D3D11_SDK_VERSION, &c.device, &c.fl, &c.ctx
  );
  if (FAILED(hr)) {
    emit("[FAIL] device_create: D3D11CreateDevice -> hr=0x%08x", (unsigned)hr);
    g_fails++;
    return false;
  }
  return true;
}

/* Copy any Texture2D to a fresh STAGING twin and map it. Returns tightly
 * packed bytes (pitch removed). */
static std::vector<uint8_t>
readback_tex2d(Ctx &c, ID3D11Texture2D *tex, UINT subresource, UINT bytes_per_pixel) {
  D3D11_TEXTURE2D_DESC desc;
  tex->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  Com<ID3D11Texture2D> staging;
  if (FAILED(c.device->CreateTexture2D(&desc, nullptr, &staging)))
    return {};
  c.ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(staging, subresource, D3D11_MAP_READ, 0, &map)))
    return {};
  UINT mip = subresource % desc.MipLevels;
  UINT w = desc.Width >> mip ? desc.Width >> mip : 1;
  UINT h = desc.Height >> mip ? desc.Height >> mip : 1;
  std::vector<uint8_t> out(w * h * bytes_per_pixel);
  for (UINT y = 0; y < h; y++)
    memcpy(&out[y * w * bytes_per_pixel], (uint8_t *)map.pData + y * map.RowPitch, w * bytes_per_pixel);
  c.ctx->Unmap(staging, subresource);
  return out;
}

static std::vector<uint8_t>
readback_buffer(Ctx &c, ID3D11Buffer *buf) {
  D3D11_BUFFER_DESC desc;
  buf->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  desc.StructureByteStride = 0;
  Com<ID3D11Buffer> staging;
  if (FAILED(c.device->CreateBuffer(&desc, nullptr, &staging)))
    return {};
  c.ctx->CopyResource(staging, buf);
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
    return {};
  std::vector<uint8_t> out((uint8_t *)map.pData, (uint8_t *)map.pData + desc.ByteWidth);
  c.ctx->Unmap(staging, 0);
  return out;
}

static bool
px_eq(const std::vector<uint8_t> &img, UINT w, UINT x, UINT y, uint8_t r, uint8_t g, uint8_t b, uint8_t a, int tol) {
  const uint8_t *p = &img[(y * w + x) * 4];
  return abs(p[0] - r) <= tol && abs(p[1] - g) <= tol && abs(p[2] - b) <= tol && abs(p[3] - a) <= tol;
}

static void
log_px(const std::vector<uint8_t> &img, UINT w, UINT x, UINT y, const char *tag) {
  const uint8_t *p = &img[(y * w + x) * 4];
  emit("[INFO]   %s px(%u,%u) = %u,%u,%u,%u", tag, x, y, p[0], p[1], p[2], p[3]);
}

/* ============================ tests ============================ */

static void
test_device_info(Ctx &c) {
  const char *T = "device_info";
  emit("[INFO] feature_level = 0x%x", c.fl);
  CHECK(T, c.fl >= D3D_FEATURE_LEVEL_11_0);

  Com<IDXGIDevice> dxgi_dev;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi_dev));
  Com<IDXGIAdapter> adapter;
  CHECK_HR(T, dxgi_dev->GetAdapter(&adapter));
  DXGI_ADAPTER_DESC ad = {};
  CHECK_HR(T, adapter->GetDesc(&ad));
  char name[129] = {};
  for (int i = 0; i < 128 && ad.Description[i]; i++)
    name[i] = (char)(ad.Description[i] < 128 ? ad.Description[i] : '?');
  emit("[INFO] adapter = '%s' vid=0x%04x vram=%zu MB", name, ad.VendorId, (size_t)(ad.DedicatedVideoMemory >> 20));

  D3D11_FEATURE_DATA_THREADING th = {};
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_THREADING, &th, sizeof(th)));
  emit("[INFO] threading: concurrent_creates=%d command_lists=%d", th.DriverConcurrentCreates, th.DriverCommandLists);

  Com<ID3D11Device5> dev5;
  CHECK(T, SUCCEEDED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5)));
}

static void
test_format_support(Ctx &c) {
  const char *T = "format_support";
  struct {
    DXGI_FORMAT fmt;
    const char *name;
    UINT required; /* 0 = informational */
  } formats[] = {
      {DXGI_FORMAT_R8G8B8A8_UNORM, "RGBA8", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, "RGBA8_SRGB", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_B8G8R8A8_UNORM, "BGRA8", D3D11_FORMAT_SUPPORT_TEXTURE2D},
      {DXGI_FORMAT_R32G32B32A32_FLOAT, "RGBA32F", D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_RENDER_TARGET},
      {DXGI_FORMAT_R16G16B16A16_FLOAT, "RGBA16F", D3D11_FORMAT_SUPPORT_TEXTURE2D},
      {DXGI_FORMAT_D32_FLOAT, "D32F", D3D11_FORMAT_SUPPORT_DEPTH_STENCIL},
      {DXGI_FORMAT_D24_UNORM_S8_UINT, "D24S8", D3D11_FORMAT_SUPPORT_DEPTH_STENCIL},
      {DXGI_FORMAT_BC1_UNORM, "BC1", 0},
      {DXGI_FORMAT_BC3_UNORM, "BC3", 0},
      {DXGI_FORMAT_BC7_UNORM, "BC7", 0},
  };
  for (auto &f : formats) {
    UINT support = 0;
    HRESULT hr = c.device->CheckFormatSupport(f.fmt, &support);
    emit("[INFO] format %s: hr=0x%08x support=0x%08x", f.name, (unsigned)hr, support);
    if (f.required) {
      char tn[64];
      snprintf(tn, sizeof(tn), "%s.%s", T, f.name);
      CHECK(tn, SUCCEEDED(hr) && (support & f.required) == f.required);
    }
  }
}

static void
test_buffer_roundtrip(Ctx &c) {
  const char *T = "buffer_roundtrip";
  const UINT N = 65536;
  std::vector<uint8_t> pattern(N);
  for (UINT i = 0; i < N; i++)
    pattern[i] = (uint8_t)(i * 2654435761u >> 13);

  /* DEFAULT + UpdateSubresource */
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  Com<ID3D11Buffer> buf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buf));
  c.ctx->UpdateSubresource(buf, 0, nullptr, pattern.data(), 0, 0);
  auto rb = readback_buffer(c, buf);
  CHECK(T, rb == pattern);

  /* IMMUTABLE with init data */
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  D3D11_SUBRESOURCE_DATA init = {pattern.data(), 0, 0};
  Com<ID3D11Buffer> ibuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &ibuf));
  rb = readback_buffer(c, ibuf);
  CHECK(T, rb == pattern);

  /* DYNAMIC + Map(WRITE_DISCARD) */
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  Com<ID3D11Buffer> dbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &dbuf));
  D3D11_MAPPED_SUBRESOURCE map = {};
  CHECK_HR(T, c.ctx->Map(dbuf, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
  memcpy(map.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* Partial CopySubresourceRegion buffer->buffer */
  Com<ID3D11Buffer> half;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.CPUAccessFlags = 0;
  bd.ByteWidth = N / 2;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &half));
  D3D11_BOX box = {N / 4, 0, 0, N / 4 + N / 2, 1, 1};
  c.ctx->CopySubresourceRegion(half, 0, 0, 0, 0, buf, 0, &box);
  rb = readback_buffer(c, half);
  CHECK(T, rb.size() == N / 2 && memcmp(rb.data(), pattern.data() + N / 4, N / 2) == 0);
}

static void
test_texture_roundtrip(Ctx &c) {
  const char *T = "texture_roundtrip";
  const UINT W = 64, H = 64;
  std::vector<uint8_t> mip0(W * H * 4), mip1(W / 2 * H / 2 * 4);
  for (size_t i = 0; i < mip0.size(); i++)
    mip0[i] = (uint8_t)(i * 40503u >> 9);
  for (size_t i = 0; i < mip1.size(); i++)
    mip1[i] = (uint8_t)(i * 2246822519u >> 17);

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 2;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init[2] = {
      {mip0.data(), W * 4, 0},
      {mip1.data(), W / 2 * 4, 0},
  };
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, init, &tex));

  auto rb0 = readback_tex2d(c, tex, 0, 4);
  auto rb1 = readback_tex2d(c, tex, 1, 4);
  CHECK(T, rb0 == mip0);
  CHECK(T, rb1 == mip1);

  /* Partial CopySubresourceRegion into a second texture */
  td.MipLevels = 1;
  Com<ID3D11Texture2D> tex2;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &tex2));
  D3D11_BOX box = {8, 8, 0, 40, 40, 1};
  c.ctx->CopySubresourceRegion(tex2, 0, 4, 4, 0, tex, 0, &box);
  auto rb2 = readback_tex2d(c, tex2, 0, 4);
  bool region_ok = true;
  for (UINT y = 0; y < 32 && region_ok; y++)
    region_ok = memcmp(&rb2[((y + 4) * W + 4) * 4], &mip0[((y + 8) * W + 8) * 4], 32 * 4) == 0;
  CHECK(T, region_ok);
}

/* Renders `verts` (triangle list) into a fresh RGBA8 RT of size WxH with the
 * given shaders bound; returns the readback. */
static std::vector<uint8_t>
draw_and_read(
    Ctx &c, UINT W, UINT H, const Vertex *verts, UINT nverts, const void *vs, size_t vs_len, const void *ps,
    size_t ps_len, DXGI_FORMAT rt_format = DXGI_FORMAT_R8G8B8A8_UNORM,
    void (*extra)(Ctx &, ID3D11DeviceContext *) = nullptr, ID3D11DeviceContext *record = nullptr, UINT instances = 0,
    UINT vb_slot = 0, UINT drawn = ~0u
) {
  ID3D11DeviceContext *ctx = record ? record : c.ctx.p;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = rt_format;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  if (FAILED(c.device->CreateTexture2D(&td, nullptr, &rt)))
    return {};
  Com<ID3D11RenderTargetView> rtv;
  if (FAILED(c.device->CreateRenderTargetView(rt, nullptr, &rtv)))
    return {};

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(Vertex) * nverts;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {verts, 0, 0};
  Com<ID3D11Buffer> vb;
  if (FAILED(c.device->CreateBuffer(&bd, &init, &vb)))
    return {};

  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  if (FAILED(c.device->CreateVertexShader(vs, vs_len, nullptr, &vshader)))
    return {};
  if (FAILED(c.device->CreatePixelShader(ps, ps_len, nullptr, &pshader)))
    return {};
  D3D11_INPUT_ELEMENT_DESC elems[3];
  memcpy(elems, kLayout, sizeof(elems));
  for (auto &e : elems)
    e.InputSlot = vb_slot;
  if (FAILED(c.device->CreateInputLayout(elems, 3, vs, vs_len, &layout)))
    return {};

  float clear[4] = {0, 0, 0, 1};
  ctx->ClearRenderTargetView(rtv, clear);
  ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  ctx->IASetVertexBuffers(vb_slot, 1, &vb, &stride, &offset);
  ctx->IASetInputLayout(layout);
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  ctx->VSSetShader(vshader, nullptr, 0);
  ctx->PSSetShader(pshader, nullptr, 0);
  if (extra)
    extra(c, ctx);
  if (instances)
    ctx->DrawInstanced(nverts, instances, 0, 0);
  else if (drawn)
    ctx->Draw(std::min(nverts, drawn), 0);

  if (record) {
    Com<ID3D11CommandList> cl;
    if (FAILED(((ID3D11DeviceContext *)record)->FinishCommandList(FALSE, &cl)))
      return {};
    c.ctx->ExecuteCommandList(cl, FALSE);
  }
  auto out = readback_tex2d(c, rt, 0, 4);
  c.ctx->ClearState();
  return out;
}

/* Left half of the RT covered by a rectangle (two triangles), flat color.
 * Colors chosen exactly representable in UNORM8. */
static const Vertex kQuadLeft[6] = {
    {{-1, -1}, {0, 1}, {1, 0.5f, 0.25f, 1}}, {{-1, 1}, {0, 0}, {1, 0.5f, 0.25f, 1}},
    {{0, 1}, {0.5f, 0}, {1, 0.5f, 0.25f, 1}}, {{-1, -1}, {0, 1}, {1, 0.5f, 0.25f, 1}},
    {{0, 1}, {0.5f, 0}, {1, 0.5f, 0.25f, 1}}, {{0, -1}, {0.5f, 1}, {1, 0.5f, 0.25f, 1}},
};

static const Vertex kQuadFull[6] = {
    {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{-1, 1}, {0, 0}, {1, 1, 1, 1}}, {{1, 1}, {1, 0}, {1, 1, 1, 1}},
    {{-1, -1}, {0, 1}, {1, 1, 1, 1}}, {{1, 1}, {1, 0}, {1, 1, 1, 1}},  {{1, -1}, {1, 1}, {1, 1, 1, 1}},
};

/* UpdateSubresource into STAGING resources (legal per MSDN: only IMMUTABLE and
 * DYNAMIC destinations are excluded): full and boxed writes to a buffer, an
 * RGBA8 2D texture (padded source pitch, a mip), a BC1 texture (block box) and
 * a 3D texture, each read back with Map(READ). */
static void
test_staging_update(Ctx &c) {
  const char *T = "staging_update";
  /* buffer */
  {
    const UINT N = 4096;
    std::vector<uint8_t> zero(N, 0), pat(N), pat2(200);
    for (UINT i = 0; i < N; i++) pat[i] = (uint8_t)(i * 7 + 1);
    for (UINT i = 0; i < 200; i++) pat2[i] = (uint8_t)(0xa0 ^ i);
    D3D11_BUFFER_DESC bd = {N, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {zero.data(), 0, 0};
    Com<ID3D11Buffer> sb;
    CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &sb));
    c.ctx->UpdateSubresource(sb, 0, nullptr, pat.data(), 0, 0);
    D3D11_BOX box = {100, 0, 0, 300, 1, 1};
    c.ctx->UpdateSubresource(sb, 0, &box, pat2.data(), 0, 0);
    std::vector<uint8_t> want = pat;
    memcpy(want.data() + 100, pat2.data(), 200);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(sb, 0, D3D11_MAP_READ, 0, &m));
    CHECK(T, memcmp(m.pData, want.data(), N) == 0);
    c.ctx->Unmap(sb, 0);
  }
  /* RGBA8 2D, two mips */
  {
    const UINT W = 64, H = 32, SP = W * 4 + 16;
    D3D11_TEXTURE2D_DESC td = {W, H, 2, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &st));
    std::vector<uint8_t> src(SP * H, 0xee);
    for (UINT y = 0; y < H; y++)
      for (UINT x = 0; x < W * 4; x++) src[y * SP + x] = (uint8_t)(x + y * 3);
    c.ctx->UpdateSubresource(st, 0, nullptr, src.data(), SP, 0);
    /* mip 1 (32x16): zero it, then write the box (8,4)-(24,12) */
    std::vector<uint8_t> z1(32 * 16 * 4, 0), b1(16 * 8 * 4);
    for (UINT i = 0; i < b1.size(); i++) b1[i] = (uint8_t)(0x55 + i);
    c.ctx->UpdateSubresource(st, 1, nullptr, z1.data(), 32 * 4, 0);
    D3D11_BOX box = {8, 4, 0, 24, 12, 1};
    c.ctx->UpdateSubresource(st, 1, &box, b1.data(), 16 * 4, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT y = 0; y < H && ok; y++)
      ok = memcmp((const uint8_t *)m.pData + y * m.RowPitch, src.data() + y * SP, W * 4) == 0;
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
    CHECK_HR(T, c.ctx->Map(st, 1, D3D11_MAP_READ, 0, &m));
    ok = true;
    for (UINT y = 0; y < 16 && ok; y++)
      for (UINT x = 0; x < 32 && ok; x++) {
        const uint8_t *p = (const uint8_t *)m.pData + y * m.RowPitch + x * 4;
        bool in = x >= 8 && x < 24 && y >= 4 && y < 12;
        const uint8_t *e = in ? &b1[((y - 4) * 16 + (x - 8)) * 4] : &z1[0];
        ok = memcmp(p, e, 4) == 0;
      }
    CHECK(T, ok);
    c.ctx->Unmap(st, 1);
  }
  /* BC1 16x16: write the 2x2-block box at (4,4)-(12,12) */
  {
    D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, DXGI_FORMAT_BC1_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &st));
    std::vector<uint8_t> z(4 * 8 * 4, 0), blk(2 * 8 * 2);
    for (UINT i = 0; i < blk.size(); i++) blk[i] = (uint8_t)(0x31 + i);
    c.ctx->UpdateSubresource(st, 0, nullptr, z.data(), 4 * 8, 0);
    D3D11_BOX box = {4, 4, 0, 12, 12, 1};
    c.ctx->UpdateSubresource(st, 0, &box, blk.data(), 2 * 8, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT by = 0; by < 4 && ok; by++)
      for (UINT bx = 0; bx < 4 && ok; bx++) {
        const uint8_t *p = (const uint8_t *)m.pData + by * m.RowPitch + bx * 8;
        bool in = bx >= 1 && bx < 3 && by >= 1 && by < 3;
        ok = in ? memcmp(p, &blk[((by - 1) * 2 + (bx - 1)) * 8], 8) == 0 : memcmp(p, z.data(), 8) == 0;
      }
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
  }
  /* RGBA8 3D 4x4x3 with a depth pitch */
  {
    D3D11_TEXTURE3D_DESC td = {4, 4, 3, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture3D> st;
    CHECK_HR(T, c.device->CreateTexture3D(&td, nullptr, &st));
    const UINT RP = 4 * 4, DP = RP * 4 + 32;
    std::vector<uint8_t> src(DP * 3, 0xcc);
    for (UINT z = 0; z < 3; z++)
      for (UINT i = 0; i < RP * 4; i++) src[z * DP + i] = (uint8_t)(z * 64 + i);
    c.ctx->UpdateSubresource(st, 0, nullptr, src.data(), RP, DP);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    bool ok = true;
    for (UINT z = 0; z < 3 && ok; z++)
      for (UINT y = 0; y < 4 && ok; y++)
        ok = memcmp((const uint8_t *)m.pData + z * m.DepthPitch + y * m.RowPitch, src.data() + z * DP + y * RP, RP) == 0;
    CHECK(T, ok);
    c.ctx->Unmap(st, 0);
  }
}

/* A staging texture made, filled by a GPU copy, read and freed, again and
 * again, as an app does at each frame, reads each copy whole whether its Metal
 * buffer is new or a freed one's.  A freed texture's buffer goes to the next
 * of its size, which without initial data reads what the last one held (the
 * contents are undefined); with initial data it reads that data. */
static void
test_staging_recycle(Ctx &c) {
  const char *T = "staging_recycle";
  const UINT W = 256, H = 64;
  D3D11_TEXTURE2D_DESC dd = {W, H, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_RENDER_TARGET, 0, 0};
  Com<ID3D11Texture2D> rt;
  CHECK_HR(T, c.device->CreateTexture2D(&dd, nullptr, &rt));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt, nullptr, &rtv));
  D3D11_TEXTURE2D_DESC sd = dd;
  sd.Usage = D3D11_USAGE_STAGING;
  sd.BindFlags = 0;
  sd.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
  bool all_read = true;
  for (int i = 0; i < 12; i++) {
    const float color[4] = {i / 16.0f, 0.5f, 0.25f, 1.0f};
    c.ctx->ClearRenderTargetView(rtv, color);
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&sd, nullptr, &st));
    c.ctx->CopyResource(st, rt);
    D3D11_MAPPED_SUBRESOURCE m;
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ_WRITE, 0, &m));
    const int want = (int)(i / 16.0f * 255.0f + 0.5f);
    for (UINT y = 0; y < H && all_read; y++) {
      const uint8_t *row = (const uint8_t *)m.pData + y * m.RowPitch;
      for (UINT x = 0; x < W; x++) {
        if (abs(row[x * 4] - want) > 1 || abs(row[x * 4 + 1] - 128) > 1) {
          all_read = false;
          emit("[INFO] %s: round %d pixel %u,%u reads %u,%u", T, i, x, y, row[x * 4], row[x * 4 + 1]);
          break;
        }
      }
    }
    memset(m.pData, 0xEE, m.RowPitch * H);
    c.ctx->Unmap(st, 0);
    c.ctx->Flush();
  }
  CHECK(T, all_read);

  {
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&sd, nullptr, &st));
    D3D11_MAPPED_SUBRESOURCE m;
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_WRITE, 0, &m));
    memset(m.pData, 0x5A, m.RowPitch * H);
    c.ctx->Unmap(st, 0);
  }
  {
    Com<ID3D11Texture2D> st;
    CHECK_HR(T, c.device->CreateTexture2D(&sd, nullptr, &st));
    D3D11_MAPPED_SUBRESOURCE m;
    CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
    const uint8_t *p = (const uint8_t *)m.pData;
    CHECK(T, p[0] == 0x5A && p[m.RowPitch * (H - 1) + W * 4 - 1] == 0x5A, emit("[INFO] %s: reads %02x", T, p[0]));
    c.ctx->Unmap(st, 0);
  }

  std::vector<uint8_t> data(W * H * 4);
  for (size_t i = 0; i < data.size(); i++)
    data[i] = (uint8_t)(i * 13 + 5);
  D3D11_SUBRESOURCE_DATA init = {data.data(), W * 4, 0};
  Com<ID3D11Texture2D> st;
  CHECK_HR(T, c.device->CreateTexture2D(&sd, &init, &st));
  D3D11_MAPPED_SUBRESOURCE m;
  CHECK_HR(T, c.ctx->Map(st, 0, D3D11_MAP_READ, 0, &m));
  bool initial = true;
  for (UINT y = 0; y < H; y++)
    initial = initial && memcmp((const uint8_t *)m.pData + y * m.RowPitch, data.data() + y * W * 4, W * 4) == 0;
  CHECK(T, initial);
  c.ctx->Unmap(st, 0);
}

/* IMMUTABLE textures made without initial data and filled by UpdateSubresource, as virglrenderer delivers a guest's
 * initial data, each read by the copy right after its fill: the copy gets the fill, not the zeros of creation. */
static void
test_immutable_update(Ctx &c) {
  const char *T = "immutable_update";
  const UINT SIZE = 2048, PIECE = 64, ROUNDS = 8;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = td.Height = SIZE;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_B8G8R8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_TEXTURE2D_DESC dd = td;
  dd.Width = PIECE * ROUNDS;
  dd.Height = PIECE;
  dd.Usage = D3D11_USAGE_DEFAULT;
  Com<ID3D11Texture2D> atlas;
  CHECK_HR(T, c.device->CreateTexture2D(&dd, nullptr, &atlas));

  Com<ID3D11Texture2D> fills[ROUNDS];
  std::vector<uint8_t> texels(SIZE * SIZE * 4);
  for (UINT i = 0; i < ROUNDS; i++) {
    memset(texels.data(), 0x80 + i, texels.size());
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &fills[i]));
    c.ctx->UpdateSubresource(fills[i], 0, nullptr, texels.data(), SIZE * 4, 0);
    D3D11_BOX last = {SIZE - PIECE, SIZE - PIECE, 0, SIZE, SIZE, 1};
    c.ctx->CopySubresourceRegion(atlas, 0, i * PIECE, 0, 0, fills[i], 0, &last);
  }
  auto img = readback_tex2d(c, atlas, 0, 4);
  CHECK(T, img.size() == dd.Width * PIECE * 4, return);
  for (UINT i = 0; i < ROUNDS; i++) {
    const uint8_t want = 0x80 + i;
    CHECK(T, px_eq(img, dd.Width, i * PIECE + PIECE - 1, PIECE - 1, want, want, want, want, 0),
          log_px(img, dd.Width, i * PIECE + PIECE - 1, PIECE - 1, "last texel"));
  }
}

static void
test_draw_basic(Ctx &c) {
  const char *T = "draw_basic";
  const UINT W = 128, H = 128;
  auto img =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  CHECK(T, img.size() == W * H * 4, return);
  /* 0.5 -> 127.5: allow the half-ULP rounding either way; 0.25 -> 63.75 */
  CHECK(T, px_eq(img, W, 16, 64, 255, 128, 64, 255, 1), log_px(img, W, 16, 64, "left"));
  CHECK(T, px_eq(img, W, 100, 64, 0, 0, 0, 255, 0), log_px(img, W, 100, 64, "right"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

/* D3D11 has 32 input slots (D3D11_IA_VERTEX_INPUT_RESOURCE_SLOT_COUNT); the
 * same quad drawn from the last one must match slot 0, and the binding must
 * read back through IAGetVertexBuffers and go away with ClearState. */
static Com<ID3D11Buffer> g_hi_vb;
static UINT g_hi_stride, g_hi_offset;

static void
grab_last_vertex_slot(Ctx &, ID3D11DeviceContext *ctx) {
  ctx->IAGetVertexBuffers(31, 1, &g_hi_vb, &g_hi_stride, &g_hi_offset);
}

static void
test_draw_last_vertex_slot(Ctx &c) {
  const char *T = "draw_last_vertex_slot";
  const UINT W = 128, H = 128;
  auto ref =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  auto img = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, grab_last_vertex_slot, nullptr, 0, 31
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, img == ref);
  CHECK(T, g_hi_vb && g_hi_stride == sizeof(Vertex) && g_hi_offset == 0);
  if (g_hi_vb) {
    g_hi_vb->Release();
    g_hi_vb.p = nullptr;
  }
  /* draw_and_read ends with ClearState */
  ID3D11Buffer *after = nullptr;
  UINT stride = 1, offset = 1;
  c.ctx->IAGetVertexBuffers(31, 1, &after, &stride, &offset);
  CHECK(T, after == nullptr && stride == 0 && offset == 0);
  if (after)
    after->Release();
}

/* ps_compat carries the DXBC patterns whose AIR translation used to emit
 * constructs pre-LLVM-8-era bitcode readers reject (fneg/UNOP, funnel-shift
 * intrinsics): on an affected OS (e.g. iOS 16.3) the un-lowered forms fail
 * pipeline creation with AGX "Failed to materializeAll", and the lowered
 * replacements must still compute the same pixels. */
static void
test_compat_shapes(Ctx &c) {
  const char *T = "compat_shapes";
  const UINT W = 64, H = 64;
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_compat, sizeof(dxbc_ps_compat));
  CHECK(T, img.size() == W * H * 4, return);
  /* color=(1,1,1,1): r = saturate(-(1*1)) + 0.5 = 0.5 (half-ULP window),
   * g = ((200<<3)|(200>>29)) & 255 = 64, b = max(100, 55) = 100 */
  CHECK(T, px_eq(img, W, 32, 32, 128, 64, 100, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static void
test_draw_deferred(Ctx &c) {
  const char *T = "draw_deferred";
  const UINT W = 128, H = 128;
  auto ref =
      draw_and_read(c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color));
  Com<ID3D11DeviceContext> def;
  CHECK_HR(T, c.device->CreateDeferredContext(0, &def));
  auto img = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, def.p
  );
  CHECK(T, !img.empty() && img == ref);
}

static Com<ID3D11Buffer> g_cbuf; /* bound by the cbuf extra */

static void
extra_bind_cbuf(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->PSSetConstantBuffers(0, 1, &g_cbuf);
}

static void
test_draw_cbuffer(Ctx &c) {
  const char *T = "draw_cbuffer";
  const UINT W = 64, H = 64;
  float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(color);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_CONSTANT_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {color, 0, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &g_cbuf));
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_cbuf, sizeof(dxbc_ps_cbuf),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_cbuf
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 64, 128, 191, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_cbuf.p->Release();
  g_cbuf.p = nullptr;
}

/* A DEFAULT constant buffer updated before every draw, for more draws than a page holds updates. Every 50th cell has its
 * green copied in by the GPU, which must land in the update that cell draws with. */
constexpr UINT kUpdateCells = 40, kUpdateCell = 2;
static Com<ID3D11Buffer> g_green;

static void
update_cell_color(UINT i, uint8_t out[4]) {
  out[0] = (uint8_t)(i & 0xff);
  out[1] = i % 50 == 49 ? 200 : 17;
  out[2] = (uint8_t)(i >> 8);
  out[3] = 255;
}

static void
extra_update_per_draw(Ctx &, ID3D11DeviceContext *ctx) {
  ctx->PSSetConstantBuffers(0, 1, &g_cbuf);
  for (UINT i = 0; i < kUpdateCells * kUpdateCells; i++) {
    const float color[4] = {(i & 0xff) / 255.0f, 17 / 255.0f, (i >> 8) / 255.0f, 1};
    ctx->UpdateSubresource(g_cbuf, 0, nullptr, color, 0, 0);
    if (i % 50 == 49)
      ctx->CopySubresourceRegion(g_cbuf, 0, sizeof(float), 0, 0, g_green, 0, nullptr);
    const D3D11_VIEWPORT vp = {
        (float)(i % kUpdateCells * kUpdateCell), (float)(i / kUpdateCells * kUpdateCell), kUpdateCell, kUpdateCell, 0, 1
    };
    ctx->RSSetViewports(1, &vp);
    ctx->Draw(6, 0);
  }
}

static void
test_update_per_draw(Ctx &c) {
  const UINT W = kUpdateCells * kUpdateCell;
  Com<ID3D11DeviceContext> recorder;
  CHECK_HR("update_per_draw", c.device->CreateDeferredContext(0, &recorder));
  const float green = 200 / 255.0f;
  D3D11_BUFFER_DESC gd = {sizeof(green), D3D11_USAGE_IMMUTABLE, D3D11_BIND_VERTEX_BUFFER};
  D3D11_SUBRESOURCE_DATA init = {&green, 0, 0};
  CHECK_HR("update_per_draw", c.device->CreateBuffer(&gd, &init, &g_green));
  for (ID3D11DeviceContext *record : {(ID3D11DeviceContext *)nullptr, recorder.p}) {
    const char *T = record ? "update_per_draw.deferred" : "update_per_draw.immediate";
    D3D11_BUFFER_DESC bd = {16, D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER};
    CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &g_cbuf));
    auto img = draw_and_read(
        c, W, W, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_cbuf, sizeof(dxbc_ps_cbuf),
        DXGI_FORMAT_R8G8B8A8_UNORM, extra_update_per_draw, record, 0, 0, 0
    );
    CHECK(T, img.size() == W * W * 4, return);
    UINT wrong = 0;
    for (UINT i = 0; i < kUpdateCells * kUpdateCells; i++) {
      uint8_t want[4];
      update_cell_color(i, want);
      wrong += !px_eq(img, W, i % kUpdateCells * kUpdateCell, i / kUpdateCells * kUpdateCell, want[0], want[1], want[2], want[3], 0);
    }
    CHECK(T, wrong == 0, emit("[INFO] %s: %u cells with another update's colour", T, wrong));
    auto last = readback_buffer(c, g_cbuf);
    const float want[4] = {(1599 & 0xff) / 255.0f, green, (1599 >> 8) / 255.0f, 1};
    CHECK(T, last.size() == 16 && !memcmp(last.data(), want, 16));
    g_cbuf.p->Release();
    g_cbuf.p = nullptr;
  }
  g_green.p->Release();
  g_green.p = nullptr;
}

static Com<ID3D11ShaderResourceView> g_srv;
static Com<ID3D11SamplerState> g_sampler;

static void
extra_bind_tex(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->PSSetShaderResources(0, 1, &g_srv);
  ctx->PSSetSamplers(0, 1, &g_sampler);
}

static void
test_draw_textured(Ctx &c) {
  const char *T = "draw_textured";
  const UINT W = 64, H = 64;
  /* 2x2 texture, one solid color per quadrant */
  const uint8_t texels[16] = {255, 0, 0, 255, 0, 255, 0, 255, 0, 0, 255, 255, 255, 255, 0, 255};
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 2;
  td.Height = 2;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {texels, 8, 0};
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, &init, &tex));
  CHECK_HR(T, c.device->CreateShaderResourceView(tex, nullptr, &g_srv));
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  CHECK_HR(T, c.device->CreateSamplerState(&sd, &g_sampler));

  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 16, 16, 255, 0, 0, 255, 0), log_px(img, W, 16, 16, "tl"));
  CHECK(T, px_eq(img, W, 48, 16, 0, 255, 0, 255, 0), log_px(img, W, 48, 16, "tr"));
  CHECK(T, px_eq(img, W, 16, 48, 0, 0, 255, 255, 0), log_px(img, W, 16, 48, "bl"));
  CHECK(T, px_eq(img, W, 48, 48, 255, 255, 0, 255, 0), log_px(img, W, 48, 48, "br"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_srv.p->Release();
  g_srv.p = nullptr;
  g_sampler.p->Release();
  g_sampler.p = nullptr;
}

static void
test_draw_instanced(Ctx &c) {
  const char *T = "draw_instanced";
  const UINT W = 128, H = 64;
  /* A narrow quad on the left; instance 1 lands 0.5 NDC (32px) to the right
   * at half intensity (color * 1/2). */
  Vertex verts[6];
  memcpy(verts, kQuadLeft, sizeof(verts));
  for (auto &v : verts) {
    v.pos[0] = v.pos[0] < 0 ? -1.f : -0.5f;
    v.color[0] = 1;
    v.color[1] = 1;
    v.color[2] = 1;
  }
  auto img = draw_and_read(
      c, W, H, verts, 6, dxbc_vs_inst, sizeof(dxbc_vs_inst), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, nullptr, nullptr, 2
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 8, 32, 255, 255, 255, 255, 0), log_px(img, W, 8, 32, "inst0"));
  CHECK(T, px_eq(img, W, 40, 32, 128, 128, 128, 128, 1), log_px(img, W, 40, 32, "inst1"));
  CHECK(T, px_eq(img, W, 80, 32, 0, 0, 0, 255, 0), log_px(img, W, 80, 32, "bg"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static void
test_depth(Ctx &c) {
  const char *T = "depth";
  const UINT W = 64, H = 64;

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &rt));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt, nullptr, &rtv));

  td.Format = DXGI_FORMAT_D32_FLOAT;
  td.BindFlags = D3D11_BIND_DEPTH_STENCIL;
  Com<ID3D11Texture2D> ds;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &ds));
  Com<ID3D11DepthStencilView> dsv;
  CHECK_HR(T, c.device->CreateDepthStencilView(ds, nullptr, &dsv));

  /* Full-screen green at z=0.25 (uv.x carries z for vs_depth), then
   * full-screen red at z=0.75: depth LESS keeps green. */
  Vertex green[6], red[6];
  memcpy(green, kQuadFull, sizeof(green));
  memcpy(red, kQuadFull, sizeof(red));
  for (auto &v : green) {
    v.uv[0] = 0.25f;
    v.color[0] = 0;
    v.color[1] = 1;
    v.color[2] = 0;
  }
  for (auto &v : red) {
    v.uv[0] = 0.75f;
    v.color[0] = 1;
    v.color[1] = 0;
    v.color[2] = 0;
  }
  Vertex all[12];
  memcpy(all, green, sizeof(green));
  memcpy(all + 6, red, sizeof(red));

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(all);
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {all, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &vb));

  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_depth, sizeof(dxbc_vs_depth), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_depth, sizeof(dxbc_vs_depth), &layout));

  D3D11_DEPTH_STENCIL_DESC dsd = {};
  dsd.DepthEnable = TRUE;
  dsd.DepthWriteMask = D3D11_DEPTH_WRITE_MASK_ALL;
  dsd.DepthFunc = D3D11_COMPARISON_LESS;
  Com<ID3D11DepthStencilState> dss;
  CHECK_HR(T, c.device->CreateDepthStencilState(&dsd, &dss));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 1.0f, 0);
  c.ctx->OMSetRenderTargets(1, &rtv, dsv);
  c.ctx->OMSetDepthStencilState(dss, 0);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Draw(12, 0);
  auto img = readback_tex2d(c, rt, 0, 4);
  c.ctx->ClearState();
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 0, 255, 0, 255, 0), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

static Com<ID3D11BlendState> g_blend;

static void
extra_bind_blend(Ctx &c, ID3D11DeviceContext *ctx) {
  float bf[4] = {0, 0, 0, 0};
  ctx->OMSetBlendState(g_blend, bf, 0xFFFFFFFF);
}

static void
test_blend_additive(Ctx &c) {
  const char *T = "blend_additive";
  const UINT W = 64, H = 64;
  D3D11_BLEND_DESC bd = {};
  bd.RenderTarget[0].BlendEnable = TRUE;
  bd.RenderTarget[0].SrcBlend = D3D11_BLEND_ONE;
  bd.RenderTarget[0].DestBlend = D3D11_BLEND_ONE;
  bd.RenderTarget[0].BlendOp = D3D11_BLEND_OP_ADD;
  bd.RenderTarget[0].SrcBlendAlpha = D3D11_BLEND_ONE;
  bd.RenderTarget[0].DestBlendAlpha = D3D11_BLEND_ONE;
  bd.RenderTarget[0].BlendOpAlpha = D3D11_BLEND_OP_ADD;
  bd.RenderTarget[0].RenderTargetWriteMask = D3D11_COLOR_WRITE_ENABLE_ALL;
  CHECK_HR(T, c.device->CreateBlendState(&bd, &g_blend));

  /* Draw the quarter-intensity full quad twice in one Draw call (12 verts):
   * 0.25 + 0.25 = 0.5 over black clear + 1 alpha saturates alpha. */
  Vertex quad[12];
  memcpy(quad, kQuadFull, sizeof(kQuadFull));
  memcpy(quad + 6, kQuadFull, sizeof(kQuadFull));
  for (auto &v : quad) {
    v.color[0] = 0.25f;
    v.color[1] = 0.25f;
    v.color[2] = 0.25f;
    v.color[3] = 0.25f;
  }
  auto img = draw_and_read(
      c, W, H, quad, 12, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_blend
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 32, 32, 128, 128, 128, 255, 1), log_px(img, W, 32, 32, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
  g_blend.p->Release();
  g_blend.p = nullptr;
}

static Com<ID3D11GeometryShader> g_gs;
static Com<ID3D11HullShader> g_hs;
static Com<ID3D11DomainShader> g_ds;

static void
bind_gs(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->GSSetShader(g_gs, nullptr, 0);
}

static void
bind_tessellation(Ctx &c, ID3D11DeviceContext *ctx) {
  ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
  ctx->HSSetShader(g_hs, nullptr, 0);
  ctx->DSSetShader(g_ds, nullptr, 0);
}

/* The stages DXMT links its own code into, a geometry shader and a hull and
 * domain shader pair: the left half drawn through each takes its colour. */
static void
test_geometry_and_tessellation(Ctx &c) {
  const char *T = "geometry_and_tessellation";
  const UINT W = 32, H = 32;
  CHECK_HR(T, c.device->CreateGeometryShader(dxbc_gs_green, sizeof(dxbc_gs_green), nullptr, &g_gs));
  auto gs = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, bind_gs
  );
  CHECK(T, gs.size() == W * H * 4, return);
  CHECK(T, px_eq(gs, W, 8, 16, 0, 255, 0, 255, 1), log_px(gs, W, 8, 16, "gs"));
  CHECK(T, px_eq(gs, W, 24, 16, 0, 0, 0, 255, 1), log_px(gs, W, 24, 16, "gs"));

  CHECK_HR(T, c.device->CreateHullShader(dxbc_hs_tri, sizeof(dxbc_hs_tri), nullptr, &g_hs));
  CHECK_HR(T, c.device->CreateDomainShader(dxbc_ds_tri, sizeof(dxbc_ds_tri), nullptr, &g_ds));
  auto ts = draw_and_read(
      c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, bind_tessellation
  );
  CHECK(T, ts.size() == W * H * 4, return);
  CHECK(T, px_eq(ts, W, 8, 16, 0, 0, 255, 255, 1), log_px(ts, W, 8, 16, "tessellation"));
  CHECK(T, px_eq(ts, W, 24, 16, 0, 0, 0, 255, 1), log_px(ts, W, 24, 16, "tessellation"));
  for (IUnknown **shader : {(IUnknown **)&g_gs.p, (IUnknown **)&g_hs.p, (IUnknown **)&g_ds.p})
    if (*shader) {
      (*shader)->Release();
      *shader = nullptr;
    }
}

/* Draws with 16-bit indices, with none and with 32-bit ones, nothing else
 * changed between them, through a geometry shader and a hull and domain shader:
 * each colours its third of the target. */
static void
test_index_formats(Ctx &c) {
  const char *T = "index_formats";
  const UINT W = 48, H = 16;
  Vertex quads[18];
  for (UINT third = 0; third < 3; third++)
    for (UINT i = 0; i < 6; i++) {
      quads[third * 6 + i] = kQuadLeft[i];
      quads[third * 6 + i].pos[0] = (kQuadLeft[i].pos[0] < -0.5f ? third : third + 1) * 2 / 3.0f - 1;
    }
  CHECK_HR(T, c.device->CreateGeometryShader(dxbc_gs_green, sizeof(dxbc_gs_green), nullptr, &g_gs));
  CHECK_HR(T, c.device->CreateHullShader(dxbc_hs_tri, sizeof(dxbc_hs_tri), nullptr, &g_hs));
  CHECK_HR(T, c.device->CreateDomainShader(dxbc_ds_tri, sizeof(dxbc_ds_tri), nullptr, &g_ds));
  static bool hull;
  for (bool with_hull : {false, true}) {
    hull = with_hull;
    auto img = draw_and_read(
        c, W, H, quads, 18, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
        DXGI_FORMAT_R8G8B8A8_UNORM,
        [](Ctx &c, ID3D11DeviceContext *ctx) {
          (hull ? bind_tessellation : bind_gs)(c, ctx);
          /* Read as 16-bit ones, these 32-bit indices draw nothing. */
          uint16_t shorts[64] = {12, 13, 14, 15, 16, 17};
          uint32_t longs[64] = {0, 1, 2, 3, 4, 5};
          D3D11_BUFFER_DESC bd = {sizeof(shorts), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
          D3D11_SUBRESOURCE_DATA init = {shorts, 0, 0};
          Com<ID3D11Buffer> ib16, ib32;
          if (FAILED(c.device->CreateBuffer(&bd, &init, &ib16)))
            return;
          bd.ByteWidth = sizeof(longs);
          init.pSysMem = longs;
          if (FAILED(c.device->CreateBuffer(&bd, &init, &ib32)))
            return;
          ctx->IASetIndexBuffer(ib16, DXGI_FORMAT_R16_UINT, 0);
          ctx->DrawIndexed(6, 0, 0);
          ctx->Draw(6, 6);
          ctx->IASetIndexBuffer(ib16, DXGI_FORMAT_R16_UINT, 0);
          ctx->DrawIndexed(6, 0, 0);
          ctx->IASetIndexBuffer(ib32, DXGI_FORMAT_R32_UINT, 0);
          ctx->DrawIndexed(6, 0, 0);
        },
        nullptr, 0, 0, 0
    );
    CHECK(T, img.size() == W * H * 4, return);
    for (UINT third = 0; third < 3; third++)
      CHECK(T, px_eq(img, W, third * 16 + 8, 8, 0, hull ? 0 : 255, hull ? 255 : 0, 255, 1),
            log_px(img, W, third * 16 + 8, 8, hull ? "tessellation" : "gs"));
  }
  for (IUnknown **shader : {(IUnknown **)&g_gs.p, (IUnknown **)&g_hs.p, (IUnknown **)&g_ds.p})
    if (*shader) {
      (*shader)->Release();
      *shader = nullptr;
    }
}

static uint32_t
msad4_reference(uint32_t ref, uint64_t src, uint32_t accum, int lane) {
  uint32_t sum = accum;
  for (int j = 0; j < 4; j++) {
    int r = (ref >> (8 * j)) & 0xff;
    int s = (int)((src >> (8 * (lane + j))) & 0xff);
    if (r)
      sum += abs(r - s);
  }
  return sum;
}

/* msad4, which DXMT links from its own library, against the instruction's
 * definition: per lane, the absolute byte differences to the reference, its
 * zero bytes skipped, added to the accumulator. */
static void
test_msad(Ctx &c) {
  const char *T = "msad";
  const uint32_t ref = 0x00f01020, lo = 0x0a1b2c3d, hi = 0x4e5f6071, accum = 7;
  uint32_t io[8] = {ref, lo, hi, accum, 0, 0, 0, 0};
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(io);
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 4;
  D3D11_SUBRESOURCE_DATA init = {io, 0, 0};
  Com<ID3D11Buffer> buf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &buf));
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(buf, nullptr, &uav));
  Com<ID3D11ComputeShader> cs;
  CHECK_HR(T, c.device->CreateComputeShader(dxbc_cs_msad, sizeof(dxbc_cs_msad), nullptr, &cs));
  c.ctx->CSSetShader(cs, nullptr, 0);
  c.ctx->CSSetUnorderedAccessViews(0, 1, &uav.p, nullptr);
  c.ctx->Dispatch(1, 1, 1);
  c.ctx->ClearState();
  auto rb = readback_buffer(c, buf);
  CHECK(T, rb.size() == sizeof(io), return);
  const uint32_t *words = (const uint32_t *)rb.data();
  uint64_t src = ((uint64_t)hi << 32) | lo;
  for (int lane = 0; lane < 4; lane++) {
    uint32_t want = msad4_reference(ref, src, accum, lane);
    CHECK(T, words[4 + lane] == want, emit("[INFO]   lane %d = %u expected %u", lane, words[4 + lane], want));
  }
}

/* A 4x texture's sample positions, which DXMT links from its own library:
 * Direct3D's standard pattern, in pixels from the centre. */
static void
test_sample_position(Ctx &c) {
  const char *T = "sample_position";
  UINT quality = 0;
  if (FAILED(c.device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &quality)) || !quality) {
    emit("[INFO] %s: 4x MSAA unsupported, skipping", T);
    return;
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 8;
  td.Height = 8;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {4, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> ms;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &ms));
  Com<ID3D11ShaderResourceView> srv;
  CHECK_HR(T, c.device->CreateShaderResourceView(ms, nullptr, &srv));
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = 4 * 8;
  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 8;
  Com<ID3D11Buffer> buf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buf));
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(buf, nullptr, &uav));
  Com<ID3D11ComputeShader> cs;
  CHECK_HR(T, c.device->CreateComputeShader(dxbc_cs_samplepos, sizeof(dxbc_cs_samplepos), nullptr, &cs));
  c.ctx->CSSetShader(cs, nullptr, 0);
  c.ctx->CSSetShaderResources(0, 1, &srv.p);
  c.ctx->CSSetUnorderedAccessViews(0, 1, &uav.p, nullptr);
  c.ctx->Dispatch(1, 1, 1);
  c.ctx->ClearState();
  auto rb = readback_buffer(c, buf);
  CHECK(T, rb.size() == 32, return);
  const float *got = (const float *)rb.data();
  const float want[8] = {-2 / 16.f, -6 / 16.f, 6 / 16.f, -2 / 16.f, -6 / 16.f, 2 / 16.f, 2 / 16.f, 6 / 16.f};
  bool same = memcmp(got, want, sizeof(want)) == 0;
  CHECK(T, same, for (int i = 0; i < 4; i++) emit("[INFO]   sample %d = %g, %g", i, got[2 * i], got[2 * i + 1]));
}

static void
test_msaa_resolve(Ctx &c) {
  const char *T = "msaa_resolve";
  const UINT W = 64, H = 64;
  UINT quality = 0;
  HRESULT hr = c.device->CheckMultisampleQualityLevels(DXGI_FORMAT_R8G8B8A8_UNORM, 4, &quality);
  emit("[INFO] msaa4 quality levels = %u (hr=0x%08x)", quality, (unsigned)hr);
  if (FAILED(hr) || quality == 0) {
    emit("[INFO] %s: 4x MSAA unsupported, skipping", T);
    return;
  }
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {4, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> ms;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &ms));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(ms, nullptr, &rtv));
  td.SampleDesc = {1, 0};
  td.BindFlags = 0;
  Com<ID3D11Texture2D> resolved;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &resolved));

  D3D11_BUFFER_DESC bdv = {};
  bdv.ByteWidth = sizeof(kQuadLeft);
  bdv.Usage = D3D11_USAGE_IMMUTABLE;
  bdv.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {kQuadLeft, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bdv, &init, &vb));
  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Draw(6, 0);
  c.ctx->ResolveSubresource(resolved, 0, ms, 0, DXGI_FORMAT_R8G8B8A8_UNORM);
  auto img = readback_tex2d(c, resolved, 0, 4);
  c.ctx->ClearState();
  CHECK(T, img.size() == W * H * 4, return);
  /* interior pixels are fully covered -> exact */
  CHECK(T, px_eq(img, W, 8, 32, 255, 128, 64, 255, 1), log_px(img, W, 8, 32, "interior"));
  CHECK(T, px_eq(img, W, 56, 32, 0, 0, 0, 255, 0), log_px(img, W, 56, 32, "outside"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

/* cs_main, with its buffer in SRV slot `srv_slot` and its output and counter in
 * the UAV slots from `uav_slot`. */
static void
check_compute(Ctx &c, const char *T, const void *bytecode, size_t length, UINT srv_slot, UINT uav_slot) {
  const UINT N = 256;
  std::vector<uint32_t> input(N);
  for (UINT i = 0; i < N; i++)
    input[i] = i * 7 + 3;

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N * 4;
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_STRUCTURED;
  bd.StructureByteStride = 4;
  D3D11_SUBRESOURCE_DATA init = {input.data(), 0, 0};
  Com<ID3D11Buffer> inbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &inbuf));
  Com<ID3D11ShaderResourceView> srv;
  CHECK_HR(T, c.device->CreateShaderResourceView(inbuf, nullptr, &srv));

  bd.Usage = D3D11_USAGE_DEFAULT;
  bd.BindFlags = D3D11_BIND_UNORDERED_ACCESS;
  Com<ID3D11Buffer> outbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &outbuf));
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(outbuf, nullptr, &uav));

  bd.ByteWidth = 4;
  bd.MiscFlags = D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS;
  bd.StructureByteStride = 0;
  uint32_t zero = 0;
  D3D11_SUBRESOURCE_DATA zinit = {&zero, 0, 0};
  Com<ID3D11Buffer> counter;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &zinit, &counter));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 1;
  ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_RAW;
  Com<ID3D11UnorderedAccessView> counter_uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(counter, &ud, &counter_uav));

  Com<ID3D11ComputeShader> cs;
  CHECK_HR(T, c.device->CreateComputeShader(bytecode, length, nullptr, &cs));

  c.ctx->CSSetShader(cs, nullptr, 0);
  c.ctx->CSSetShaderResources(srv_slot, 1, &srv);
  ID3D11UnorderedAccessView *uavs[2] = {uav, counter_uav};
  c.ctx->CSSetUnorderedAccessViews(uav_slot, 2, uavs, nullptr);
  c.ctx->Dispatch(N / 64, 1, 1);
  c.ctx->ClearState();

  auto rb = readback_buffer(c, outbuf);
  CHECK(T, rb.size() == N * 4, return);
  bool values_ok = true;
  const uint32_t *words = (const uint32_t *)rb.data();
  for (UINT i = 0; i < N && values_ok; i++)
    values_ok = words[i] == input[i] * 3 + i;
  CHECK(T, values_ok);

  auto rc = readback_buffer(c, counter);
  CHECK(T, rc.size() == 4, return);
  uint32_t sum = *(const uint32_t *)rc.data();
  CHECK(T, sum == N * (N - 1) / 2, emit("[INFO]   counter = %u expected %u", sum, N * (N - 1) / 2));
}

// Unreal Engine 5's GPU clock calibration (3Shain/dxmt#230): once the later event query reads done, the timestamp and
// disjoint queries ended before it must read done too, as they do on Windows.
static void
test_query_timestamp_before_event(Ctx &c) {
  const char *T = "query_timestamp_before_event";
  D3D11_QUERY_DESC ed = {D3D11_QUERY_EVENT, 0}, dd = {D3D11_QUERY_TIMESTAMP_DISJOINT, 0}, td = {D3D11_QUERY_TIMESTAMP, 0};
  for (int attempt = 0; attempt < 3; attempt++) {
    Com<ID3D11Query> idle, disjoint, stamp, done;
    CHECK_HR(T, c.device->CreateQuery(&ed, &idle));
    CHECK_HR(T, c.device->CreateQuery(&dd, &disjoint));
    CHECK_HR(T, c.device->CreateQuery(&td, &stamp));
    CHECK_HR(T, c.device->CreateQuery(&ed, &done));
    c.ctx->End(idle);
    c.ctx->Flush();
    BOOL signalled = FALSE;
    HRESULT hr = S_FALSE;
    for (int i = 0; i < 1000000 && hr == S_FALSE; i++)
      hr = c.ctx->GetData(idle, &signalled, sizeof(signalled), 0);
    CHECK(T, hr == S_OK, return);

    c.ctx->Begin(disjoint);
    c.ctx->End(stamp);
    c.ctx->End(disjoint);
    c.ctx->End(done);
    c.ctx->Flush();
    hr = S_FALSE;
    for (int i = 0; i < 1000000 && hr == S_FALSE; i++)
      hr = c.ctx->GetData(done, &signalled, sizeof(signalled), 0);
    CHECK(T, hr == S_OK, return);

    D3D11_QUERY_DATA_TIMESTAMP_DISJOINT dj = {};
    hr = c.ctx->GetData(disjoint, &dj, sizeof(dj), 0);
    CHECK(T, hr == S_OK && !dj.Disjoint && dj.Frequency, emit("[INFO]   attempt %d disjoint 0x%08x", attempt, (unsigned)hr));
    UINT64 ticks = 0;
    hr = c.ctx->GetData(stamp, &ticks, sizeof(ticks), 0);
    CHECK(T, hr == S_OK && ticks, emit("[INFO]   attempt %d timestamp 0x%08x", attempt, (unsigned)hr));
  }
}

static void
test_compute(Ctx &c) {
  check_compute(c, "compute", dxbc_cs_main, sizeof(dxbc_cs_main), 0, 0);
}

static void
test_query_event(Ctx &c) {
  const char *T = "query_event";
  D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
  Com<ID3D11Query> q;
  CHECK_HR(T, c.device->CreateQuery(&qd, &q));
  c.ctx->End(q);
  c.ctx->Flush();
  BOOL done = FALSE;
  HRESULT hr = S_FALSE;
  for (int i = 0; i < 10000 && hr == S_FALSE; i++)
    hr = c.ctx->GetData(q, &done, sizeof(done), 0);
  CHECK(T, hr == S_OK && done == TRUE);

  /* Occlusion query around a covered draw.  The draw is inlined: a
   * synchronizing Map between Begin and End would split the command buffer
   * while the visibility counter is live. */
  qd.Query = D3D11_QUERY_OCCLUSION;
  Com<ID3D11Query> oq;
  CHECK_HR(T, c.device->CreateQuery(&qd, &oq));

  const UINT W = 32, H = 32;
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = W;
  td.Height = H;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_RENDER_TARGET;
  Com<ID3D11Texture2D> rt;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &rt));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(rt, nullptr, &rtv));
  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = sizeof(kQuadLeft);
  bd.Usage = D3D11_USAGE_IMMUTABLE;
  bd.BindFlags = D3D11_BIND_VERTEX_BUFFER;
  D3D11_SUBRESOURCE_DATA init = {kQuadLeft, 0, 0};
  Com<ID3D11Buffer> vb;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &vb));
  Com<ID3D11VertexShader> vshader;
  Com<ID3D11PixelShader> pshader;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vshader));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &pshader));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));

  float clear[4] = {0, 0, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, clear);
  c.ctx->OMSetRenderTargets(1, &rtv, nullptr);
  D3D11_VIEWPORT vp = {0, 0, (float)W, (float)H, 0, 1};
  c.ctx->RSSetViewports(1, &vp);
  UINT stride = sizeof(Vertex), offset = 0;
  c.ctx->IASetVertexBuffers(0, 1, &vb, &stride, &offset);
  c.ctx->IASetInputLayout(layout);
  c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
  c.ctx->VSSetShader(vshader, nullptr, 0);
  c.ctx->PSSetShader(pshader, nullptr, 0);
  c.ctx->Begin(oq);
  c.ctx->Draw(6, 0);
  c.ctx->End(oq);
  c.ctx->Flush();
  UINT64 samples = 0;
  hr = S_FALSE;
  for (int i = 0; i < 5000 && hr == S_FALSE; i++) {
    hr = c.ctx->GetData(oq, &samples, sizeof(samples), 0);
    if (hr == S_FALSE)
      usleep(1000);
  }
  c.ctx->ClearState();
  emit("[INFO] occlusion samples = %llu (hr=0x%08x)", (unsigned long long)samples, (unsigned)hr);
  CHECK(T, hr == S_OK && samples == (W / 2) * H); /* left half covered */
}

static void
test_fence_event(Ctx &c) {
  const char *T = "fence_event";
  Com<ID3D11Device5> dev5;
  if (FAILED(c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5))) {
    emit("[INFO] %s: ID3D11Device5 unsupported, skipping", T);
    return;
  }
  Com<ID3D11DeviceContext4> ctx4;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4));
  Com<ID3D11Fence> fence;
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&fence));

  void *event = dxmt_event_create(0, 0);
  CHECK(T, event != nullptr, return);
  CHECK_HR(T, fence->SetEventOnCompletion(1, (HANDLE)event));
  CHECK_HR(T, ctx4->Signal(fence, 1));
  c.ctx->Flush();
  int wait = dxmt_event_wait(event, 5ull * 1000 * 1000 * 1000);
  CHECK(T, wait == 0 /* DXMT_WAIT_SIGNALED */, emit("[INFO]   wait = %d", wait));
  CHECK(T, fence->GetCompletedValue() >= 1);
  dxmt_event_close(event);
}

static void
test_srgb(Ctx &c) {
  const char *T = "srgb_write";
  const UINT W = 32, H = 32;
  Vertex quad[6];
  memcpy(quad, kQuadFull, sizeof(quad));
  for (auto &v : quad) {
    v.color[0] = 0.5f;
    v.color[1] = 0.5f;
    v.color[2] = 0.5f;
  }
  auto img = draw_and_read(
      c, W, H, quad, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM_SRGB
  );
  CHECK(T, img.size() == W * H * 4, return);
  /* sRGB(0.5) = 0.73536 -> 187.5, so 187 or 188 */
  CHECK(T, px_eq(img, W, 16, 16, 188, 188, 188, 255, 1), log_px(img, W, 16, 16, "center"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));
}

/* BC1 sampling.  8x8 IMMUTABLE BC1 texture = 2x2 blocks, each a solid color;
 * point-sample it over a fullscreen quad and expect one color per quadrant.
 *
 * On devices where Metal has no BC support (iOS < 16.4, A-series GPUs) the
 * formats must not reach Metal at all: CheckFormatSupport reports 0 and
 * creation fails cleanly.  Handing MTLPixelFormatBC1_RGBA (130) to such a
 * device is the `pixelFormat (130) is not a valid MTLPixelFormat' validation
 * abort seen in the field. */
static void
test_bc1_texture(Ctx &c) {
  const char *T = "bc1_texture";
  UINT support = 0;
  HRESULT hr = c.device->CheckFormatSupport(DXGI_FORMAT_BC1_UNORM, &support);
  bool supported = SUCCEEDED(hr) && (support & D3D11_FORMAT_SUPPORT_TEXTURE2D);
  emit("[INFO] bc1: support=0x%08x -> %s", support, supported ? "supported" : "unsupported");

  /* A solid BC1 block: color0 == color1 (RGB565), all indices 0. */
  auto solid_block = [](uint8_t *out, uint16_t c565) {
    out[0] = (uint8_t)(c565 & 0xff);
    out[1] = (uint8_t)(c565 >> 8);
    out[2] = out[0];
    out[3] = out[1];
    out[4] = out[5] = out[6] = out[7] = 0;
  };
  /* Block row 0: red, green; block row 1: blue, yellow. */
  uint8_t blocks[4][8];
  solid_block(blocks[0], 0xF800);
  solid_block(blocks[1], 0x07E0);
  solid_block(blocks[2], 0x001F);
  solid_block(blocks[3], 0xFFE0);

  D3D11_TEXTURE2D_DESC td = {};
  td.Width = 8;
  td.Height = 8;
  td.MipLevels = 1;
  td.ArraySize = 1;
  td.Format = DXGI_FORMAT_BC1_UNORM;
  td.SampleDesc = {1, 0};
  td.Usage = D3D11_USAGE_IMMUTABLE;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  D3D11_SUBRESOURCE_DATA init = {blocks, 16 /* 2 blocks per row * 8 bytes */, 0};
  Com<ID3D11Texture2D> tex;
  hr = c.device->CreateTexture2D(&td, &init, &tex);
  if (!supported) {
    /* Must fail cleanly -- reaching Metal with a BC pixel format aborts. */
    CHECK(T, FAILED(hr) && !tex);
    return;
  }
  CHECK(T, SUCCEEDED(hr), return);
  CHECK_HR(T, c.device->CreateShaderResourceView(tex, nullptr, &g_srv));
  D3D11_SAMPLER_DESC sd = {};
  sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  CHECK_HR(T, c.device->CreateSamplerState(&sd, &g_sampler));

  const UINT W = 64, H = 64;
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
      DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
  );
  CHECK(T, img.size() == W * H * 4, return);
  CHECK(T, px_eq(img, W, 16, 16, 255, 0, 0, 255, 1), log_px(img, W, 16, 16, "tl"));
  CHECK(T, px_eq(img, W, 48, 16, 0, 255, 0, 255, 1), log_px(img, W, 48, 16, "tr"));
  CHECK(T, px_eq(img, W, 16, 48, 0, 0, 255, 255, 1), log_px(img, W, 16, 48, "bl"));
  CHECK(T, px_eq(img, W, 48, 48, 255, 255, 0, 255, 1), log_px(img, W, 48, 48, "br"));
  emit("[CRC] %s.rt = 0x%08x", T, crc32_of(img.data(), img.size()));

  /* Same content through the other upload paths; each draw must match the
   * IMMUTABLE image bit-for-bit. */
  auto ref = img;

  /* UpdateSubresource on a DEFAULT texture */
  {
    const char *T2 = "bc1_update";
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> tex2;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &tex2));
    c.ctx->UpdateSubresource(tex2, 0, nullptr, blocks, 16, 0);
    g_srv.p->Release();
    g_srv.p = nullptr;
    CHECK_HR(T2, c.device->CreateShaderResourceView(tex2, nullptr, &g_srv));
    auto img2 = draw_and_read(
        c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
        DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
    );
    CHECK(T2, img2 == ref);
  }

  /* Rebind a texture as PS resource 0 and draw the reference quad. */
  auto draw_tex = [&](ID3D11Texture2D *t) -> std::vector<uint8_t> {
    if (g_srv.p) {
      g_srv.p->Release();
      g_srv.p = nullptr;
    }
    if (FAILED(c.device->CreateShaderResourceView(t, nullptr, &g_srv)))
      return {};
    return draw_and_read(
        c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_tex, sizeof(dxbc_ps_tex),
        DXGI_FORMAT_R8G8B8A8_UNORM, extra_bind_tex
    );
  };

  /* STAGING texture written through Map, copied into a DEFAULT texture */
  {
    const char *T2 = "bc1_staging_copy";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> stage;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &stage));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(stage, 0, D3D11_MAP_WRITE, 0, &map));
    /* two block rows of 2 blocks (8 bytes each) */
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(stage, 0);
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> tex3;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &tex3));
    c.ctx->CopyResource(tex3, stage);
    CHECK(T2, draw_tex(tex3) == ref);
  }

  /* DYNAMIC texture created with initial data: the creation path uploads
   * through replaceRegion, which must decompress under BC emulation. */
  {
    const char *T2 = "bc1_dynamic_init";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, &init, &dtex));
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* DYNAMIC texture filled through Map(WRITE_DISCARD)/Unmap. */
  {
    const char *T2 = "bc1_dynamic_map";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, nullptr, &dtex));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(dtex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(dtex, 0);
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* DYNAMIC texture written on a DEFERRED context: the Unmap must read the
   * allocation the deferred Map handed out, not the immediate name. */
  {
    const char *T2 = "bc1_dynamic_deferred";
    D3D11_TEXTURE2D_DESC dd = td;
    dd.Usage = D3D11_USAGE_DYNAMIC;
    dd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
    dd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dtex;
    CHECK_HR(T2, c.device->CreateTexture2D(&dd, nullptr, &dtex));
    Com<ID3D11DeviceContext> def;
    CHECK_HR(T2, c.device->CreateDeferredContext(0, &def));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, def->Map(dtex, 0, D3D11_MAP_WRITE_DISCARD, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    def->Unmap(dtex, 0);
    Com<ID3D11CommandList> cl;
    CHECK_HR(T2, def->FinishCommandList(FALSE, &cl));
    c.ctx->ExecuteCommandList(cl, FALSE);
    CHECK(T2, draw_tex(dtex) == ref);
  }

  /* A staging->default copy recorded on a DEFERRED context samples the
   * staging contents at ExecuteCommandList time, not at record time. */
  {
    const char *T2 = "bc1_staging_late_write";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> stage;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &stage));
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &dst));
    Com<ID3D11DeviceContext> def;
    CHECK_HR(T2, c.device->CreateDeferredContext(0, &def));
    def->CopyResource(dst, stage); /* recorded while `stage` is still empty */
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(stage, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(stage, 0);
    Com<ID3D11CommandList> cl;
    CHECK_HR(T2, def->FinishCommandList(FALSE, &cl));
    c.ctx->ExecuteCommandList(cl, FALSE);
    CHECK(T2, draw_tex(dst) == ref);
  }

  /* Reinterpreting upload: BC1 blocks staged as R32G32_UINT texels (one
   * texel per block) copied into a BC1 texture -- the texture-streaming
   * alias trick MSDN permits for CopySubresourceRegion. */
  {
    const char *T2 = "bc1_uint_alias_upload";
    D3D11_TEXTURE2D_DESC ud = {};
    ud.Width = 2;
    ud.Height = 2;
    ud.MipLevels = 1;
    ud.ArraySize = 1;
    ud.Format = DXGI_FORMAT_R32G32_UINT;
    ud.SampleDesc = {1, 0};
    ud.Usage = D3D11_USAGE_STAGING;
    ud.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> alias;
    CHECK_HR(T2, c.device->CreateTexture2D(&ud, nullptr, &alias));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(alias, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(alias, 0);
    td.Usage = D3D11_USAGE_DEFAULT;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&td, nullptr, &dst));
    c.ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, alias, 0, nullptr);
    CHECK(T2, draw_tex(dst) == ref);
  }

  /* STAGING -> STAGING copy keeps the block layout on both sides. */
  {
    const char *T2 = "bc1_staging_to_staging";
    D3D11_TEXTURE2D_DESC sd2 = td;
    sd2.Usage = D3D11_USAGE_STAGING;
    sd2.BindFlags = 0;
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> src;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &src));
    D3D11_MAPPED_SUBRESOURCE map = {};
    CHECK_HR(T2, c.ctx->Map(src, 0, D3D11_MAP_WRITE, 0, &map));
    for (unsigned row = 0; row < 2; row++)
      memcpy((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16);
    c.ctx->Unmap(src, 0);
    sd2.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    Com<ID3D11Texture2D> dst;
    CHECK_HR(T2, c.device->CreateTexture2D(&sd2, nullptr, &dst));
    c.ctx->CopyResource(dst, src);
    CHECK_HR(T2, c.ctx->Map(dst, 0, D3D11_MAP_READ, 0, &map));
    bool same = true;
    for (unsigned row = 0; row < 2 && same; row++)
      same = memcmp((char *)map.pData + row * map.RowPitch, blocks[row * 2], 16) == 0;
    c.ctx->Unmap(dst, 0);
    CHECK(T2, same);
  }

  /* FORMAT_SUPPORT2 must not advertise typed-UAV/atomic ops for BC formats
   * (under emulation the stand-in's capabilities must not leak through). */
  {
    const char *T2 = "bc_format_support2";
    D3D11_FEATURE_DATA_FORMAT_SUPPORT2 fs2 = {DXGI_FORMAT_BC7_UNORM, 0};
    HRESULT hr2 = c.device->CheckFeatureSupport(D3D11_FEATURE_FORMAT_SUPPORT2, &fs2, sizeof(fs2));
    emit("[INFO] bc7 format_support2 = 0x%08x (hr=0x%08x)", fs2.OutFormatSupport2, (unsigned)hr2);
    const UINT uav_bits = D3D11_FORMAT_SUPPORT2_UAV_TYPED_LOAD | D3D11_FORMAT_SUPPORT2_UAV_TYPED_STORE |
                          D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_ADD | D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_BITWISE_OPS |
                          D3D11_FORMAT_SUPPORT2_UAV_ATOMIC_EXCHANGE;
    CHECK(T2, SUCCEEDED(hr2) && (fs2.OutFormatSupport2 & uav_bits) == 0);
  }

  g_srv.p->Release();
  g_srv.p = nullptr;
  g_sampler.p->Release();
  g_sampler.p = nullptr;
}


/* Embedder-shared DYNAMIC buffer storage (dxmt_d3d11_buffer_bind_external_fd):
 * Map(WRITE_DISCARD) renames onto the shared allocations, the GPU reads what
 * was written through the embedder's own mapping, NO_OVERWRITE stays on the
 * current allocation, a DISCARD with no shared allocation free still succeeds
 * on device memory (no cookie), and that device memory is not reused once the
 * buffer has shared allocations. */
static void
test_dynamic_external(Ctx &c) {
  const char *T = "dynamic_external";
  const UINT N = 1u << 20;
  auto make_shm = [&](void **mapping) -> int {
    char name[64];
    snprintf(name, sizeof(name), "/dxmt-test-%d-%x", getpid(), (unsigned)arc4random());
    int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
    if (fd < 0)
      return -1;
    shm_unlink(name);
    if (ftruncate(fd, N) != 0) {
      close(fd);
      return -1;
    }
    *mapping = mmap(nullptr, N, PROT_READ | PROT_WRITE, MAP_SHARED, fd, 0);
    if (*mapping == MAP_FAILED) {
      close(fd);
      return -1;
    }
    return fd;
  };
  std::vector<uint8_t> pattern(N), pattern2(N);
  for (UINT i = 0; i < N; i++) {
    pattern[i] = (uint8_t)(i * 2654435761u >> 13);
    pattern2[i] = (uint8_t)(i * 40503u >> 7);
  }

  D3D11_BUFFER_DESC bd = {};
  bd.ByteWidth = N;
  bd.Usage = D3D11_USAGE_DYNAMIC;
  bd.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  bd.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  Com<ID3D11Buffer> dbuf;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &dbuf));

  void *shm0 = nullptr, *shm1 = nullptr;
  int fd0 = make_shm(&shm0), fd1 = make_shm(&shm1);
  CHECK(T, fd0 >= 0 && fd1 >= 0);
  if (fd0 < 0 || fd1 < 0)
    return;

  auto map = [&](D3D11_MAP type, D3D11_MAPPED_SUBRESOURCE &m) -> uint32_t {
    uint32_t cookie = ~0u;
    if (FAILED(c.ctx->Map(dbuf, 0, type, 0, &m)))
      return 0xbad;
    if (dxmt_d3d11_buffer_external_cookie(dbuf, m.pData, &cookie) != 0)
      cookie = ~0u;
    return cookie;
  };
  D3D11_MAPPED_SUBRESOURCE m = {};

  /* Before any bind the buffer renames onto device memory. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == ~0u);
  memcpy(m.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);

  CHECK_HR(T, (HRESULT)dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N, 7));
  CHECK_HR(T, (HRESULT)dxmt_d3d11_buffer_bind_external_fd(dbuf, fd1, N, 9));
  auto rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* The next rename takes the first queued shared allocation; the GPU reads
   * what the Map wrote, which is the embedder's mapping. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 7);
  memcpy(m.pData, pattern2.data(), N);
  c.ctx->Unmap(dbuf, 0);
  CHECK(T, memcmp(shm0, pattern2.data(), N) == 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern2);

  /* NO_OVERWRITE stays on it; a write through the embedder's mapping alone
   * reaches the GPU. */
  CHECK(T, map(D3D11_MAP_WRITE_NO_OVERWRITE, m) == 7);
  c.ctx->Unmap(dbuf, 0);
  memcpy(shm0, pattern.data(), N / 2);
  rb = readback_buffer(c, dbuf);
  CHECK(T, memcmp(rb.data(), pattern.data(), N / 2) == 0 && memcmp(rb.data() + N / 2, pattern2.data() + N / 2, N / 2) == 0);

  /* Every command buffer has completed: the free device-memory allocation
   * is dropped rather than reused, so the rename takes the other shared one. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 9);
  c.ctx->Unmap(dbuf, 0);

  /* Nothing completed since: no shared allocation is free, and the Map
   * still succeeds on device memory, which carries no cookie. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == ~0u);
  memcpy(m.pData, pattern.data(), N);
  c.ctx->Unmap(dbuf, 0);
  rb = readback_buffer(c, dbuf);
  CHECK(T, rb == pattern);

  /* Both shared allocations are free again and come back in rename order. */
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 7);
  c.ctx->Unmap(dbuf, 0);
  CHECK(T, map(D3D11_MAP_WRITE_DISCARD, m) == 9);
  c.ctx->Unmap(dbuf, 0);

  /* Rejections: a backing too small for the buffer, and an unaligned one. */
  CHECK(T, dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N / 2, 11) != 0);
  CHECK(T, dxmt_d3d11_buffer_bind_external_fd(dbuf, fd0, N - 1, 11) != 0);

  munmap(shm0, N);
  munmap(shm1, N);
  close(fd0);
  close(fd1);
}

// The application's bytecode and counts are checked before DXMT's parsers read
// them: a container longer than the length passed with it, an input slot past
// the 32 the input assembler has, and more stream output strides than buffers
// are refused.
static void
test_bytecode_limits(Ctx &c) {
  const char *T = "bytecode_limits";
  Com<ID3D11InputLayout> whole, short_by_one, far_slot;
  CHECK(T, SUCCEEDED(c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &whole)));
  CHECK(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass) - 1, &short_by_one) ==
               E_INVALIDARG);
  D3D11_INPUT_ELEMENT_DESC far[3];
  memcpy(far, kLayout, sizeof(far));
  far[2].InputSlot = 40;
  far[2].AlignedByteOffset = D3D11_APPEND_ALIGNED_ELEMENT;
  CHECK(T, c.device->CreateInputLayout(far, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &far_slot) == E_INVALIDARG);

  D3D11_SO_DECLARATION_ENTRY so = {0, "SV_POSITION", 0, 0, 4, 0};
  UINT strides[5] = {16, 16, 16, 16, 16};
  Com<ID3D11GeometryShader> four, five;
  CHECK(T, SUCCEEDED(c.device->CreateGeometryShaderWithStreamOutput(
               dxbc_vs_pass, sizeof(dxbc_vs_pass), &so, 1, strides, 4, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &four
           )));
  CHECK(T, c.device->CreateGeometryShaderWithStreamOutput(
               dxbc_vs_pass, sizeof(dxbc_vs_pass), &so, 1, strides, 5, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &five
           ) == E_INVALIDARG);
}

/* Buffer updates and copies whose range leaves a buffer are dropped whole:
 * their in-range part does not land either. */
static void
test_buffer_box_limits(Ctx &c) {
  const char *T = "buffer_box_limits";
  const UINT N = 256;
  std::vector<uint8_t> a(N + 2, 0xab), b(N, 0x11);
  D3D11_BUFFER_DESC bd = {N + 2, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0, 0};
  D3D11_SUBRESOURCE_DATA ia = {a.data(), 0, 0}, ib = {b.data(), 0, 0};
  Com<ID3D11Buffer> dst, src;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &ia, &dst));
  bd.ByteWidth = N;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &ib, &src));

  D3D11_BOX past = {N, 0, 0, N + 8, 1, 1};
  c.ctx->UpdateSubresource(dst, 0, &past, b.data(), 0, 0);
  D3D11_BOX tail = {N - 16, 0, 0, N + 16, 1, 1};
  c.ctx->CopySubresourceRegion(dst, 0, 0, 0, 0, src, 0, &tail);
  D3D11_BOX head = {0, 0, 0, 16, 1, 1};
  c.ctx->CopySubresourceRegion(dst, 0, N - 8, 0, 0, src, 0, &head);

  D3D11_BUFFER_DESC sd = {64, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                          D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4};
  Com<ID3D11Buffer> structured;
  CHECK_HR(T, c.device->CreateBuffer(&sd, nullptr, &structured));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_UNKNOWN;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer.NumElements = 16;
  ud.Buffer.Flags = D3D11_BUFFER_UAV_FLAG_COUNTER;
  Com<ID3D11UnorderedAccessView> counted;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(structured, &ud, &counted));
  c.ctx->CopyStructureCount(dst, N, counted);

  D3D11_MAPPED_SUBRESOURCE m = {};
  CHECK_HR(T, c.ctx->Map(dst, 0, D3D11_MAP_READ, 0, &m));
  CHECK(T, memcmp(m.pData, a.data(), N + 2) == 0);
  c.ctx->Unmap(dst, 0);

  c.ctx->CopySubresourceRegion(dst, 0, N - 16, 0, 0, src, 0, &head);
  c.ctx->CopyStructureCount(dst, N - 4, counted);
  CHECK_HR(T, c.ctx->Map(dst, 0, D3D11_MAP_READ, 0, &m));
  const uint8_t *got = (const uint8_t *)m.pData;
  CHECK(T, got[N - 16] == 0x11 && got[N - 5] == 0x11 && got[N] == 0xab);
  CHECK(T, got[N - 4] == 0 && got[N - 1] == 0);
  c.ctx->Unmap(dst, 0);
}

/* Source bytes that end where a guard page begins. A read into the guard is
 * counted and the page opened for reading, so the read goes on. */
static char *g_guard = nullptr;
static size_t g_guard_size = 0;
static volatile sig_atomic_t g_guard_reads = 0;

static void
guard_fault(int sig, siginfo_t *info, void *) {
  char *at = (char *)info->si_addr;
  if (g_guard && at >= g_guard && at < g_guard + g_guard_size) {
    g_guard_reads = g_guard_reads + 1;
    mprotect(g_guard, g_guard_size, PROT_READ);
    return;
  }
  signal(sig, SIG_DFL);
  raise(sig);
}

struct GuardedSource {
  char *base = nullptr;
  size_t page = 0;
  struct sigaction old_segv = {}, old_bus = {};

  GuardedSource() {
    page = (size_t)getpagesize();
    void *m = mmap(nullptr, page * 2, PROT_READ | PROT_WRITE, MAP_PRIVATE | MAP_ANON, -1, 0);
    if (m == MAP_FAILED)
      return;
    base = (char *)m;
    g_guard = base + page;
    g_guard_size = page;
    struct sigaction sa = {};
    sa.sa_sigaction = guard_fault;
    sa.sa_flags = SA_SIGINFO;
    sigemptyset(&sa.sa_mask);
    sigaction(SIGSEGV, &sa, &old_segv);
    sigaction(SIGBUS, &sa, &old_bus);
  }

  ~GuardedSource() {
    if (!base)
      return;
    sigaction(SIGSEGV, &old_segv, nullptr);
    sigaction(SIGBUS, &old_bus, nullptr);
    g_guard = nullptr;
    munmap(base, page * 2);
  }

  /* `bytes` copied to end at the guard, which is closed again. */
  const void *
  place(const std::vector<uint8_t> &bytes) {
    mprotect(g_guard, page, PROT_NONE);
    g_guard_reads = 0;
    char *at = g_guard - bytes.size();
    memcpy(at, bytes.data(), bytes.size());
    return at;
  }
};

/* R8G8_B8G8 and G8R8_G8B8 take two bytes a texel, in pairs, as D3D lays them
 * out: an update reads no further than its rows, a 3-texel box reads a pair
 * and a half, and a box lands at its texel in a STAGING texture. Textures
 * Metal cannot make of them are refused, and a DYNAMIC one is made. */
static void
test_packed_422(Ctx &c) {
  const char *T = "packed_422";
  GuardedSource guarded;
  CHECK(T, guarded.base != nullptr);
  if (!guarded.base)
    return;
  for (DXGI_FORMAT format : {DXGI_FORMAT_R8G8_B8G8_UNORM, DXGI_FORMAT_G8R8_G8B8_UNORM}) {
    UINT support = 0;
    c.device->CheckFormatSupport(format, &support);
    if (!(support & D3D11_FORMAT_SUPPORT_TEXTURE2D)) {
      emit("[INFO] %s: format %d has no 2D textures here", T, (int)format);
      continue;
    }
    std::vector<uint8_t> texels(8 * 4 * 2);
    for (size_t i = 0; i < texels.size(); i++)
      texels[i] = (uint8_t)(i * 7 + 3);

    D3D11_TEXTURE2D_DESC td = {8, 4, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    Com<ID3D11Texture2D> tex;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &tex));
    c.ctx->UpdateSubresource(tex, 0, nullptr, guarded.place(texels), 8 * 2, 0);
    emit("[INFO] %s: format %d, whole update read %d times into the guard", T, (int)format, (int)g_guard_reads);
    CHECK(T, g_guard_reads == 0);
    auto back = readback_tex2d(c, tex, 0, 2);
    CHECK(T, back == texels);

    std::vector<uint8_t> pairs(2 * 4 * 2);
    for (size_t i = 0; i < pairs.size(); i++)
      pairs[i] = (uint8_t)(0xc0 + i);
    D3D11_BOX box = {2, 1, 0, 6, 3, 1};
    c.ctx->UpdateSubresource(tex, 0, &box, guarded.place(pairs), 4 * 2, 0);
    emit("[INFO] %s: format %d, box update read %d times into the guard", T, (int)format, (int)g_guard_reads);
    CHECK(T, g_guard_reads == 0);
    back = readback_tex2d(c, tex, 0, 2);
    bool boxed = back.size() == texels.size();
    for (UINT y = 0; boxed && y < 4; y++)
      for (UINT x = 0; x < 16; x++) {
        bool inside = y >= 1 && y < 3 && x >= 4 && x < 12;
        uint8_t want = inside ? pairs[(y - 1) * 8 + (x - 4)] : texels[y * 16 + x];
        boxed = boxed && back[y * 16 + x] == want;
      }
    CHECK(T, boxed);

    D3D11_TEXTURE2D_DESC sd = {8, 1, 1, 1, format, {1, 0}, D3D11_USAGE_STAGING, 0,
                               D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE, 0};
    std::vector<uint8_t> zeros(16, 0);
    D3D11_SUBRESOURCE_DATA init = {zeros.data(), 16, 0};
    Com<ID3D11Texture2D> staging;
    CHECK_HR(T, c.device->CreateTexture2D(&sd, &init, &staging));
    D3D11_BOX row = {2, 0, 0, 6, 1, 1};
    c.ctx->UpdateSubresource(staging, 0, &row, pairs.data(), 8, 0);
    D3D11_MAPPED_SUBRESOURCE m = {};
    CHECK_HR(T, c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &m));
    const uint8_t *got = (const uint8_t *)m.pData;
    emit("[INFO] %s: format %d, staging row pitch %u, texel 2 at byte 4: %s", T, (int)format, m.RowPitch,
         !memcmp(got + 4, pairs.data(), 8) ? "yes" : "no");
    CHECK(T, !memcmp(got + 4, pairs.data(), 8) && got[3] == 0 && got[12] == 0);
    c.ctx->Unmap(staging, 0);

    std::vector<uint8_t> pair_and_half = {0x11, 0x22, 0x33, 0x44, 0x55, 0x66, 0x77, 0x88};
    D3D11_BOX odd = {4, 3, 0, 7, 4, 1};
    c.ctx->UpdateSubresource(tex, 0, &odd, guarded.place(pair_and_half), 8, 0);
    emit("[INFO] %s: format %d, 3-texel box read %d times into the guard", T, (int)format, (int)g_guard_reads);
    CHECK(T, g_guard_reads == 0);
    back = readback_tex2d(c, tex, 0, 2);
    CHECK(T, back.size() == texels.size() && !memcmp(&back[3 * 16 + 8], pair_and_half.data(), 6));

    const struct {
      const char *name;
      D3D11_TEXTURE2D_DESC desc;
    } refused_descs[] = {
        {"two mips", {8, 4, 2, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}},
        {"full mip chain", {8, 4, 0, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}},
        {"two slices", {8, 4, 1, 2, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}},
        {"odd width", {7, 4, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}},
        {"render target", {8, 4, 1, 1, format, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0}},
        {"4 samples", {8, 4, 1, 1, format, {4, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0}},
        {"dynamic, two mips",
         {8, 4, 2, 1, format, {1, 0}, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE, 0}},
    };
    for (auto &r : refused_descs) {
      Com<ID3D11Texture2D> refused;
      HRESULT hr = c.device->CreateTexture2D(&r.desc, nullptr, &refused);
      if (SUCCEEDED(hr))
        emit("[INFO] %s: format %d, %s made a texture", T, (int)format, r.name);
      CHECK(T, FAILED(hr));
    }
    D3D11_TEXTURE2D_DESC dd = {8, 4, 1, 1, format, {1, 0}, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
                               D3D11_CPU_ACCESS_WRITE, 0};
    Com<ID3D11Texture2D> dynamic;
    CHECK_HR(T, c.device->CreateTexture2D(&dd, nullptr, &dynamic));
  }
}

/* Sets `value` under `guid`, reads it back and drops it every so often. */
template <typename Object>
static bool
private_data_round(Object *object, const GUID &guid, uint32_t value) {
  uint32_t read = 0;
  UINT size = sizeof(read);
  const bool ok = SUCCEEDED(object->SetPrivateData(guid, sizeof(value), &value)) &&
                  SUCCEEDED(object->GetPrivateData(guid, &size, &read)) && size == sizeof(read) && read == value;
  if (value % 7 == 0)
    object->SetPrivateData(guid, 0, nullptr);
  return ok;
}

/* Two threads set, read and drop private data on one texture and on the
 * DXGI device at once, each under GUIDs of its own. */
static void
test_private_data_threads(Ctx &c) {
  const char *T = "private_data_threads";
  D3D11_TEXTURE2D_DESC td = {};
  td.Width = td.Height = 16;
  td.MipLevels = td.ArraySize = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  td.SampleDesc.Count = 1;
  td.Usage = D3D11_USAGE_DEFAULT;
  td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &tex));
  Com<IDXGIDevice> dxgi;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi));
  std::atomic<int> bad{0};
  auto run = [&](uint32_t t) {
    for (uint32_t i = 0; i < 20000; i++) {
      const GUID guid = {0x6e7c0000u + t * 16 + i % 16, 1, 2, {3, 4, 5, 6, 7, 8, 9, 10}};
      if (!private_data_round(tex.p, guid, i))
        bad++;
      if (!private_data_round(dxgi.p, guid, i))
        bad++;
    }
  };
  std::thread a(run, 0), b(run, 1);
  a.join();
  b.join();
  CHECK(T, bad.load() == 0, emit("[INFO] %s: %d bad reads", T, bad.load()));
}

static double
thread_cpu_ms() {
  timespec ts;
  clock_gettime(CLOCK_THREAD_CPUTIME_ID, &ts);
  return ts.tv_sec * 1e3 + ts.tv_nsec / 1e6;
}

/* ID3D11Multithread::Enter excludes another thread, nested or not, sleeps
 * while it waits, and ignores a Leave from a thread that did not enter,
 * whether or not protection was asked for. */
static void
test_multithread_enter(Ctx &c, BOOL protect) {
  const char *T = protect ? "multithread_enter" : "multithread_enter.unprotected";
  Com<ID3D11Multithread> mt;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt));
  const BOOL was = mt->SetMultithreadProtected(protect);
  CHECK(T, mt->GetMultithreadProtected() == protect);

  long shared = 0;
  auto count = [&] {
    for (int i = 0; i < 100000; i++) {
      mt->Enter();
      mt->Enter();
      shared++;
      mt->Leave();
      mt->Leave();
    }
  };
  std::thread a(count), b(count);
  a.join();
  b.join();
  CHECK(T, shared == 200000, emit("[INFO] %s: %ld counted", T, shared));

  std::atomic<int> stage{0};
  double waited_ms = 0, waited_cpu_ms = 0;
  std::thread holder([&] {
    mt->Enter();
    stage = 1;
    while (stage.load() < 2)
      std::this_thread::yield();
    std::this_thread::sleep_for(std::chrono::milliseconds(200));
    mt->Leave();
  });
  std::thread waiter([&] {
    while (stage.load() < 1)
      std::this_thread::yield();
    mt->Leave();
    CHECK(T, mt->SetMultithreadProtected(!protect) == protect);
    CHECK(T, mt->GetMultithreadProtected() == !protect);
    stage = 2;
    const double cpu = thread_cpu_ms();
    const auto start = std::chrono::steady_clock::now();
    mt->Enter();
    waited_ms = std::chrono::duration<double, std::milli>(std::chrono::steady_clock::now() - start).count();
    waited_cpu_ms = thread_cpu_ms() - cpu;
    mt->Leave();
  });
  holder.join();
  waiter.join();
  emit("[INFO] %s: waited %.1f ms, %.1f ms of it on the CPU", T, waited_ms, waited_cpu_ms);
  CHECK(T, waited_ms >= 150);
  CHECK(T, waited_cpu_ms < 50);
  mt->SetMultithreadProtected(was);
}

/* Whether `run` asked for something DXMT does not do, which it counts. */
template <typename F>
static bool
unsupported(uint32_t kind, F run) {
  const uint64_t before = dxmt_unsupported_calls(kind);
  run();
  return dxmt_unsupported_calls(kind) > before;
}

/* Calls with nothing behind them are left out and counted, and the context
 * goes on. */
static void
test_unsupported_calls(Ctx &c) {
  const char *T = "unsupported_calls";
  Com<ID3D11DeviceContext2> ctx2;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext2), (void **)&ctx2));

  D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0, 0};
  std::vector<uint8_t> init(256, 0x5a);
  D3D11_SUBRESOURCE_DATA data = {init.data(), 0, 0};
  Com<ID3D11Buffer> buffer, bad_usage;
  CHECK_HR(T, c.device->CreateBuffer(&bd, &data, &buffer));
  bd.Usage = (D3D11_USAGE)9;
  CHECK(T, c.device->CreateBuffer(&bd, nullptr, &bad_usage) == E_INVALIDARG);

  D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UINT, {1, 0}, D3D11_USAGE_DEFAULT,
                             D3D11_BIND_RENDER_TARGET, 0, 0};
  Com<ID3D11Texture2D> integers, samples, texture;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &integers));
  td.SampleDesc.Count = 4;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &samples));
  td.SampleDesc.Count = 1;
  td.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &texture));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_RESOLVE, [&] {
          c.ctx->ResolveSubresource(integers, 0, samples, 0, DXGI_FORMAT_R8G8B8A8_UINT);
        }));

  /* Resources of two kinds share no copy. */
  c.ctx->CopyResource(texture, buffer);
  c.ctx->CopyResource(buffer, texture);

  D3D11_FEATURE_DATA_D3D11_OPTIONS1 o1 = {};
  D3D11_FEATURE_DATA_D3D11_OPTIONS2 o2 = {};
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS1, &o1, sizeof(o1)));
  CHECK_HR(T, c.device->CheckFeatureSupport(D3D11_FEATURE_D3D11_OPTIONS2, &o2, sizeof(o2)));
  CHECK(T, !o1.MapOnDefaultBuffers && !o2.MapOnDefaultTextures);
  CHECK(T, o1.TiledResourcesTier == D3D11_TILED_RESOURCES_NOT_SUPPORTED);

  D3D11_TILED_RESOURCE_COORDINATE at = {};
  D3D11_TILE_REGION_SIZE region = {1};
  CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] {
          ctx2->UpdateTileMappings(texture, 1, &at, &region, nullptr, 0, nullptr, nullptr, nullptr, 0);
          ctx2->CopyTileMappings(texture, &at, texture, &at, &region, 0);
        }));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] { ctx2->CopyTiles(texture, &at, &region, buffer, 0, 0); }));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] { ctx2->UpdateTiles(texture, &at, &region, init.data(), 0); }));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] { ctx2->ResizeTilePool(buffer, 65536); }));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_TILES, [&] { ctx2->TiledResourceBarrier(nullptr, nullptr); }));

  Com<ID3D11DeviceContext> deferred, other;
  Com<ID3D11CommandList> commands, outer;
  CHECK_HR(T, c.device->CreateDeferredContext(0, &deferred));
  CHECK_HR(T, c.device->CreateDeferredContext(0, &other));
  CHECK_HR(T, deferred->FinishCommandList(FALSE, &commands));
  CHECK(T, unsupported(DXMT_UNSUPPORTED_NESTED_COMMAND_LIST, [&] { other->ExecuteCommandList(commands, FALSE); }));
  CHECK_HR(T, other->FinishCommandList(FALSE, &outer));
  c.ctx->ExecuteCommandList(outer, FALSE);

  Com<IDXGIDevice> dxgi;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(IDXGIDevice), (void **)&dxgi));
  DXGI_SURFACE_DESC sd = {16, 16, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}};
  Com<IDXGISurface> surface;
  CHECK(T, dxgi->CreateSurface(&sd, 1, DXGI_USAGE_RENDER_TARGET_OUTPUT, nullptr, &surface) == E_NOTIMPL && !surface);

  Com<IDXGIFactory2> factory;
  CHECK_HR(T, CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void **)&factory));
  DXGI_SWAP_CHAIN_DESC1 chain_desc = {};
  chain_desc.Width = chain_desc.Height = 64;
  chain_desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  chain_desc.SampleDesc.Count = 1;
  chain_desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  chain_desc.BufferCount = 2;
  chain_desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  Com<IDXGISwapChain1> chain;
  CHECK(T, FAILED(factory->CreateSwapChainForHwnd(
               c.device, (HWND)0x4141414141414140ull, &chain_desc, nullptr, nullptr, &chain
           )) && !chain);

  auto kept = readback_buffer(c, buffer);
  CHECK(T, kept == init);
}

/* Views Metal would end the process on, or that leave their resource, are
 * refused; those cut at the resource's end are not. */
static void
test_view_limits(Ctx &c) {
  const char *T = "view_limits";
  const UINT both = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS;
  D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, both, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
  Com<ID3D11Buffer> buffer;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
  struct {
    const char *name;
    DXGI_FORMAT format;
    UINT first, count, flags;
    bool made;
  } slices[] = {
      {"whole", DXGI_FORMAT_R32_UINT, 0, 64, 0, true},
      {"cut at the end", DXGI_FORMAT_R32_UINT, 60, 64, 0, true},
      {"from the end", DXGI_FORMAT_R32_UINT, 64, 1, 0, false},
      {"wrapping", DXGI_FORMAT_R32_UINT, 0x40000000, 16, 0, false},
      {"raw, wrapping", DXGI_FORMAT_R32_TYPELESS, 0x40000000, 16, D3D11_BUFFER_UAV_FLAG_RAW, false},
      {"blocks", DXGI_FORMAT_BC7_UNORM, 0, 4, 0, false},
      {"depth", DXGI_FORMAT_D32_FLOAT, 0, 4, 0, false},
  };
  for (auto &v : slices) {
    D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
    sd.Format = v.format;
    sd.ViewDimension = D3D11_SRV_DIMENSION_BUFFEREX;
    sd.BufferEx = {v.first, v.count, v.flags ? (UINT)D3D11_BUFFEREX_SRV_FLAG_RAW : 0u};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = v.format;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer = {v.first, v.count, v.flags};
    Com<ID3D11ShaderResourceView> srv;
    Com<ID3D11UnorderedAccessView> uav;
    const HRESULT srv_hr = c.device->CreateShaderResourceView(buffer, &sd, &srv);
    const HRESULT uav_hr = c.device->CreateUnorderedAccessView(buffer, &ud, &uav);
    emit("[INFO] %s: buffer view, %s: 0x%08x, 0x%08x", T, v.name, (unsigned)srv_hr, (unsigned)uav_hr);
    CHECK(T, SUCCEEDED(srv_hr) == v.made && SUCCEEDED(uav_hr) == v.made);
  }

  D3D11_TEXTURE3D_DESC vd = {16, 16, 8, 2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET,
                             0, 0};
  Com<ID3D11Texture3D> volume;
  CHECK_HR(T, c.device->CreateTexture3D(&vd, nullptr, &volume));
  struct {
    D3D11_TEX3D_RTV range;
    bool made;
  } planes[] = {
      {{0, 0, ~0u}, true}, {{0, 7, 1}, true},  {{0, 7, ~0u}, true},  {{1, 3, 1}, true},
      {{0, 0, 9}, false},  {{1, 0, 8}, false}, {{0, 8, 1}, false},   {{1, 4, 1}, false},
      {{0, 8, ~0u}, false}, {{0, 0, 0}, false}, {{16, 0, 1}, false},
  };
  for (auto &v : planes) {
    D3D11_RENDER_TARGET_VIEW_DESC rd = {};
    rd.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
    rd.Texture3D = v.range;
    Com<ID3D11RenderTargetView> rtv;
    const HRESULT hr = c.device->CreateRenderTargetView(volume, &rd, &rtv);
    emit("[INFO] %s: level %u, planes %u+%d: 0x%08x", T, v.range.MipSlice, v.range.FirstWSlice, (int)v.range.WSize,
         (unsigned)hr);
    CHECK(T, SUCCEEDED(hr) == v.made);
  }

  /* Every format as each kind of view of a colour and of a depth texture. */
  UINT made = 0, refused = 0;
  for (bool depth : {false, true}) {
    D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, depth ? DXGI_FORMAT_R32G8X24_TYPELESS : DXGI_FORMAT_R8G8B8A8_TYPELESS,
                               {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
    td.BindFlags |= depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;
    Com<ID3D11Texture2D> texture;
    CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &texture));
    const float color[4] = {1, 0, 0, 1};
    const UINT words[4] = {1, 2, 3, 4};
    for (UINT f = 1; f <= 191; f++) {
      Com<ID3D11ShaderResourceView> srv;
      Com<ID3D11UnorderedAccessView> uav;
      Com<ID3D11RenderTargetView> rtv;
      Com<ID3D11DepthStencilView> dsv;
      D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
      sd.Format = (DXGI_FORMAT)f;
      sd.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
      sd.Texture2D.MipLevels = 1;
      c.device->CreateShaderResourceView(texture, &sd, &srv);
      if (depth) {
        D3D11_DEPTH_STENCIL_VIEW_DESC dd = {};
        dd.Format = (DXGI_FORMAT)f;
        dd.ViewDimension = D3D11_DSV_DIMENSION_TEXTURE2D;
        c.device->CreateDepthStencilView(texture, &dd, &dsv);
        if (dsv)
          c.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH | D3D11_CLEAR_STENCIL, 1, 0);
      } else {
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        ud.Format = (DXGI_FORMAT)f;
        ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2D;
        c.device->CreateUnorderedAccessView(texture, &ud, &uav);
        if (uav) {
          c.ctx->ClearUnorderedAccessViewUint(uav, words);
          c.ctx->ClearUnorderedAccessViewFloat(uav, color);
        }
        D3D11_RENDER_TARGET_VIEW_DESC rd = {};
        rd.Format = (DXGI_FORMAT)f;
        rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2D;
        c.device->CreateRenderTargetView(texture, &rd, &rtv);
        if (rtv)
          c.ctx->ClearRenderTargetView(rtv, color);
      }
      for (bool view : {(bool)srv, depth ? (bool)dsv : (bool)uav, depth ? (bool)dsv : (bool)rtv})
        (view ? made : refused)++;
    }
    CHECK(T, !readback_tex2d(c, texture, 0, 4).empty() || depth);
  }
  emit("[INFO] %s: %u texture views made, %u refused", T, made, refused);
  CHECK(T, made > 10 && refused > 800);
}

/* ClearView on a buffer's UAV clears the view, or the rects of it, whichever
 * kind of view it is. */
static void
test_clear_view_uav(Ctx &c) {
  const char *T = "clear_view_uav";
  Com<ID3D11DeviceContext1> ctx1;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1));
  struct {
    const char *name;
    DXGI_FORMAT format;
    UINT misc, stride, flags;
  } kinds[] = {
      {"typed", DXGI_FORMAT_R32_FLOAT, 0, 0, 0},
      {"raw", DXGI_FORMAT_R32_TYPELESS, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0, D3D11_BUFFER_UAV_FLAG_RAW},
      {"structured", DXGI_FORMAT_UNKNOWN, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4, 0},
  };
  for (auto &k : kinds) {
    std::vector<uint32_t> zeros(64, 0);
    D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, k.misc, k.stride};
    D3D11_SUBRESOURCE_DATA data = {zeros.data(), 0, 0};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = k.format;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer = {16, 16, k.flags};
    const float one[4] = {1, 1, 1, 1};
    /* No rects clear the whole view, with a pointer to one as well. */
    const struct {
      const char *name;
      bool pointer, with_rect;
    } calls[] = {{"the view", false, false}, {"a pointer and no rects", true, false}, {"a rect", true, true}};
    for (auto [call, pointer, with_rect] : calls) {
      Com<ID3D11Buffer> buffer;
      Com<ID3D11UnorderedAccessView> uav;
      CHECK_HR(T, c.device->CreateBuffer(&bd, &data, &buffer));
      CHECK_HR(T, c.device->CreateUnorderedAccessView(buffer, &ud, &uav));
      const D3D11_RECT rect = {2, 0, 6, 1};
      ctx1->ClearView(uav, one, pointer ? &rect : nullptr, with_rect ? 1 : 0);
      auto bytes = readback_buffer(c, buffer);
      const UINT first = with_rect ? 18 : 16, last = with_rect ? 21 : 31;
      UINT wrong = bytes.size() == 256 ? 0 : 64, cleared = 0;
      for (UINT i = 0; i < bytes.size() / 4; i++) {
        uint32_t word;
        memcpy(&word, &bytes[i * 4], 4);
        cleared += word != 0;
        wrong += (word != 0) != (i >= first && i <= last);
      }
      emit("[INFO] %s: %s, %s: %u words cleared, %u wrong", T, k.name, call, cleared, wrong);
      CHECK(T, wrong == 0);
    }
  }
}

/* The same for a render target and a depth view. */
static void
test_clear_view_targets(Ctx &c) {
  const char *T = "clear_view_targets";
  Com<ID3D11DeviceContext1> ctx1;
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext1), (void **)&ctx1));
  for (bool depth : {false, true}) {
    for (auto [pointer, count] : {std::pair(false, 0u), {true, 0u}, {true, 1u}}) {
      D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, depth ? DXGI_FORMAT_D32_FLOAT : DXGI_FORMAT_R32_FLOAT, {1, 0},
                                 D3D11_USAGE_DEFAULT, UINT(depth ? D3D11_BIND_DEPTH_STENCIL : D3D11_BIND_RENDER_TARGET),
                                 0, 0};
      Com<ID3D11Texture2D> texture;
      Com<ID3D11RenderTargetView> rtv;
      Com<ID3D11DepthStencilView> dsv;
      CHECK_HR(T, c.device->CreateTexture2D(&td, nullptr, &texture));
      CHECK_HR(T, depth ? c.device->CreateDepthStencilView(texture, nullptr, &dsv)
                        : c.device->CreateRenderTargetView(texture, nullptr, &rtv));
      const float zero[4] = {}, half[4] = {0.5f, 0.5f, 0.5f, 0.5f};
      if (depth)
        c.ctx->ClearDepthStencilView(dsv, D3D11_CLEAR_DEPTH, 0, 0);
      else
        c.ctx->ClearRenderTargetView(rtv, zero);
      const D3D11_RECT rect = {2, 4, 6, 12};
      ctx1->ClearView(depth ? (ID3D11View *)dsv.p : rtv.p, half, pointer ? &rect : nullptr, count);
      auto texels = readback_tex2d(c, texture, 0, 4);
      UINT wrong = texels.size() == 1024 ? 0 : 256;
      for (UINT i = 0; i < texels.size() / 4; i++) {
        float value;
        memcpy(&value, &texels[i * 4], 4);
        const LONG x = i % 16, y = i / 16;
        const bool cleared = !count || (x >= rect.left && x < rect.right && y >= rect.top && y < rect.bottom);
        wrong += value != (cleared ? 0.5f : 0.0f);
      }
      emit("[INFO] %s: %s, %s, %u rects: %u texels wrong", T, depth ? "depth" : "colour",
           pointer ? "a pointer" : "no pointer", count, wrong);
      CHECK(T, wrong == 0);
    }
  }
}

/* A state whose enums DXMT's tables do not hold makes no state, and a pass
 * with no target takes a viewport and a sample count past the device's. */
static void
test_state_fields(Ctx &c) {
  const char *T = "state_fields";
  Com<ID3D11Device1> device1;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(ID3D11Device1), (void **)&device1));

  auto blend = [&](auto change) {
    D3D11_BLEND_DESC bd = {};
    for (auto &target : bd.RenderTarget)
      target = {FALSE, D3D11_BLEND_ONE, D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE, D3D11_BLEND_ZERO,
                D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
    bd.RenderTarget[0].BlendEnable = TRUE;
    change(bd);
    Com<ID3D11BlendState> state;
    return c.device->CreateBlendState(&bd, &state);
  };
  CHECK_HR(T, blend([](D3D11_BLEND_DESC &) {}));
  CHECK_HR(T, blend([](D3D11_BLEND_DESC &d) { d.RenderTarget[0].RenderTargetWriteMask = 0xff; }));
  CHECK_HR(T, blend([](D3D11_BLEND_DESC &d) { d.RenderTarget[1].SrcBlend = (D3D11_BLEND)200; }));
  CHECK(T, blend([](D3D11_BLEND_DESC &d) { d.RenderTarget[0].SrcBlend = (D3D11_BLEND)200; }) == E_INVALIDARG);
  CHECK(T, blend([](D3D11_BLEND_DESC &d) { d.RenderTarget[0].DestBlendAlpha = (D3D11_BLEND)20; }) == E_INVALIDARG);
  CHECK(T, blend([](D3D11_BLEND_DESC &d) { d.RenderTarget[0].BlendOp = (D3D11_BLEND_OP)6; }) == E_INVALIDARG);
  CHECK(T, blend([](D3D11_BLEND_DESC &d) {
          d.IndependentBlendEnable = TRUE;
          d.RenderTarget[7].BlendEnable = TRUE;
          d.RenderTarget[7].BlendOpAlpha = (D3D11_BLEND_OP)-1;
        }) == E_INVALIDARG);

  auto depth = [&](auto change) {
    const D3D11_DEPTH_STENCILOP_DESC keep = {D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP, D3D11_STENCIL_OP_KEEP,
                                             D3D11_COMPARISON_ALWAYS};
    D3D11_DEPTH_STENCIL_DESC dd = {TRUE, D3D11_DEPTH_WRITE_MASK_ALL, D3D11_COMPARISON_LESS, TRUE, 0xff, 0xff, keep,
                                   keep};
    change(dd);
    Com<ID3D11DepthStencilState> state;
    return c.device->CreateDepthStencilState(&dd, &state);
  };
  CHECK_HR(T, depth([](D3D11_DEPTH_STENCIL_DESC &) {}));
  CHECK(T, depth([](D3D11_DEPTH_STENCIL_DESC &d) { d.DepthFunc = (D3D11_COMPARISON_FUNC)70000; }) == E_INVALIDARG);
  CHECK(T, depth([](D3D11_DEPTH_STENCIL_DESC &d) { d.FrontFace.StencilPassOp = (D3D11_STENCIL_OP)200; }) ==
               E_INVALIDARG);
  CHECK(T, depth([](D3D11_DEPTH_STENCIL_DESC &d) { d.BackFace.StencilFunc = (D3D11_COMPARISON_FUNC)9; }) ==
               E_INVALIDARG);

  auto sampler = [&](UINT mode) {
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_LINEAR;
    sd.AddressU = sd.AddressV = D3D11_TEXTURE_ADDRESS_WRAP;
    sd.AddressW = (D3D11_TEXTURE_ADDRESS_MODE)mode;
    sd.MaxLOD = D3D11_FLOAT32_MAX;
    Com<ID3D11SamplerState> state;
    return c.device->CreateSamplerState(&sd, &state);
  };
  CHECK_HR(T, sampler(D3D11_TEXTURE_ADDRESS_MIRROR_ONCE));
  CHECK(T, sampler(0) == E_INVALIDARG && sampler(6) == E_INVALIDARG && sampler(~0u) == E_INVALIDARG);

  auto rasterizer = [&](UINT samples, ID3D11RasterizerState1 **state) {
    D3D11_RASTERIZER_DESC1 rd = {D3D11_FILL_SOLID, D3D11_CULL_NONE};
    rd.DepthClipEnable = TRUE;
    rd.ForcedSampleCount = samples;
    return device1->CreateRasterizerState1(&rd, state);
  };
  Com<ID3D11RasterizerState1> refused;
  CHECK(T, rasterizer(3, &refused) == E_INVALIDARG && rasterizer(32, &refused) == E_INVALIDARG);

  D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                          D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
  Com<ID3D11Buffer> buffer, vertices;
  Com<ID3D11UnorderedAccessView> uav;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {DXGI_FORMAT_R32_TYPELESS, D3D11_UAV_DIMENSION_BUFFER};
  ud.Buffer = {0, 64, D3D11_BUFFER_UAV_FLAG_RAW};
  CHECK_HR(T, c.device->CreateUnorderedAccessView(buffer, &ud, &uav));
  bd = {sizeof(kQuadLeft), D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER};
  D3D11_SUBRESOURCE_DATA init = {kQuadLeft, 0, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &vertices));
  Com<ID3D11VertexShader> vs;
  Com<ID3D11PixelShader> ps;
  Com<ID3D11InputLayout> layout;
  CHECK_HR(T, c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vs));
  CHECK_HR(T, c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &ps));
  CHECK_HR(T, c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));
  const struct {
    UINT samples;
    float width, height;
  } passes[] = {{0, 4, 4},      {1, 4, 4},     {4, 4, 4},      {8, 4, 4},    {16, 4, 4},
                {0, 70000, 4},  {0, 4, 70000}, {0, 1e30f, 4},  {0, -4, 4},   {0, NAN, 4}};
  for (auto &p : passes) {
    Com<ID3D11RasterizerState1> state;
    CHECK_HR(T, rasterizer(p.samples, &state));
    const UINT stride = sizeof(Vertex), offset = 0;
    const D3D11_VIEWPORT viewport = {0, 0, p.width, p.height, 0, 1};
    c.ctx->OMSetRenderTargetsAndUnorderedAccessViews(0, nullptr, nullptr, 0, 1, &uav, nullptr);
    c.ctx->RSSetState(state);
    c.ctx->RSSetViewports(1, &viewport);
    c.ctx->IASetVertexBuffers(0, 1, &vertices, &stride, &offset);
    c.ctx->IASetInputLayout(layout);
    c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    c.ctx->VSSetShader(vs, nullptr, 0);
    c.ctx->PSSetShader(ps, nullptr, 0);
    c.ctx->Draw(6, 0);
    D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
    Com<ID3D11Query> query;
    CHECK_HR(T, c.device->CreateQuery(&qd, &query));
    c.ctx->End(query);
    c.ctx->Flush();
    BOOL done = FALSE;
    for (int i = 0; i < 300 && c.ctx->GetData(query, &done, sizeof(done), 0) != S_OK; i++)
      usleep(10000);
    CHECK(T, done && c.device->GetDeviceRemovedReason() == S_OK);
    c.ctx->ClearState();
  }
}

/* Counts its references: a device holds one while it lives. */
struct Sentinel final : IUnknown {
  std::atomic<ULONG> refs = 1;
  HRESULT STDMETHODCALLTYPE QueryInterface(REFIID, void **object) override {
    *object = nullptr;
    return E_NOINTERFACE;
  }
  ULONG STDMETHODCALLTYPE AddRef() override { return ++refs; }
  ULONG STDMETHODCALLTYPE Release() override { return --refs; }
  bool device_alive() const { return refs > 1; }
};

static const GUID kSentinel = {0x6a1f0c52, 0x3c5e, 0x4b0e, {0x9d, 0x11, 0x52, 0x7a, 0x0e, 0x33, 0x90, 0x01}};

static bool
create_watched_device(Ctx &c, Sentinel &sentinel) {
  return create_device(c) && SUCCEEDED(c.device->SetPrivateDataInterface(kSentinel, &sentinel));
}

static void
drop_device(Ctx &c) {
  c.ctx.p->Release();
  c.ctx.p = nullptr;
  c.device.p->Release();
  c.device.p = nullptr;
}

struct ChildKind {
  const char *name;
  HRESULT (*make)(Ctx &, ID3D11DeviceChild **);
};

template <typename T>
static ID3D11Buffer *
make_child_buffer(Ctx &c, T usage, UINT bind, UINT cpu, UINT misc = 0, UINT stride = 0) {
  D3D11_BUFFER_DESC bd = {256, usage, bind, cpu, misc, stride};
  ID3D11Buffer *buffer = nullptr;
  c.device->CreateBuffer(&bd, nullptr, &buffer);
  return buffer;
}

static ID3D11Texture2D *
make_child_tex2d(Ctx &c, DXGI_FORMAT format, D3D11_USAGE usage, UINT bind, UINT cpu) {
  D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, format, {1, 0}, usage, bind, cpu, 0};
  ID3D11Texture2D *texture = nullptr;
  c.device->CreateTexture2D(&td, nullptr, &texture);
  return texture;
}

template <typename T>
static HRESULT
as_child(T *object, ID3D11DeviceChild **out) {
  *out = object;
  return object ? S_OK : E_FAIL;
}

static const ChildKind kChildKinds[] = {
    {"buffer",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(make_child_buffer(c, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0), o);
     }},
    {"dynamic_buffer",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(
           make_child_buffer(c, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE), o
       );
     }},
    {"staging_buffer",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(make_child_buffer(c, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ), o);
     }},
    {"texture1d",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_TEXTURE1D_DESC td = {16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_SHADER_RESOURCE, 0, 0};
       return c.device->CreateTexture1D(&td, nullptr, (ID3D11Texture1D **)o);
     }},
    {"texture2d",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(
           make_child_tex2d(c, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0), o
       );
     }},
    {"dynamic_texture",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(
           make_child_tex2d(
               c, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE
           ),
           o
       );
     }},
    {"staging_texture",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return as_child(
           make_child_tex2d(c, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ), o
       );
     }},
    {"texture3d",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_TEXTURE3D_DESC td = {8, 8, 8, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_SHADER_RESOURCE, 0, 0};
       return c.device->CreateTexture3D(&td, nullptr, (ID3D11Texture3D **)o);
     }},
    {"shader_resource_view",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Texture2D> t;
       t.p = make_child_tex2d(c, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0);
       return t ? c.device->CreateShaderResourceView(t, nullptr, (ID3D11ShaderResourceView **)o) : E_FAIL;
     }},
    {"unordered_access_view",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Buffer> b;
       b.p = make_child_buffer(
           c, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4
       );
       return b ? c.device->CreateUnorderedAccessView(b, nullptr, (ID3D11UnorderedAccessView **)o) : E_FAIL;
     }},
    {"render_target_view",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Texture2D> t;
       t.p = make_child_tex2d(c, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
       return t ? c.device->CreateRenderTargetView(t, nullptr, (ID3D11RenderTargetView **)o) : E_FAIL;
     }},
    {"depth_stencil_view",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Texture2D> t;
       t.p = make_child_tex2d(c, DXGI_FORMAT_D32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0);
       return t ? c.device->CreateDepthStencilView(t, nullptr, (ID3D11DepthStencilView **)o) : E_FAIL;
     }},
    {"vertex_shader",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, (ID3D11VertexShader **)o);
     }},
    {"pixel_shader",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return c.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, (ID3D11PixelShader **)o);
     }},
    {"compute_shader",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return c.device->CreateComputeShader(dxbc_cs_main, sizeof(dxbc_cs_main), nullptr, (ID3D11ComputeShader **)o);
     }},
    {"stream_output",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_SO_DECLARATION_ENTRY so = {0, "SV_POSITION", 0, 0, 4, 0};
       UINT stride = 16;
       return c.device->CreateGeometryShaderWithStreamOutput(
           dxbc_vs_pass, sizeof(dxbc_vs_pass), &so, 1, &stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr,
           (ID3D11GeometryShader **)o
       );
     }},
    {"input_layout",
     [](Ctx &c, ID3D11DeviceChild **o) {
       return c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), (ID3D11InputLayout **)o);
     }},
    {"event_query",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
       return c.device->CreateQuery(&qd, (ID3D11Query **)o);
     }},
    {"occlusion_query",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
       return c.device->CreateQuery(&qd, (ID3D11Query **)o);
     }},
    {"timestamp_query",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_QUERY_DESC qd = {D3D11_QUERY_TIMESTAMP, 0};
       return c.device->CreateQuery(&qd, (ID3D11Query **)o);
     }},
    {"predicate",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION_PREDICATE, 0};
       return c.device->CreatePredicate(&qd, (ID3D11Predicate **)o);
     }},
    {"blend_state",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_BLEND_DESC bd = {};
       bd.RenderTarget[0] = {TRUE, D3D11_BLEND_ONE, D3D11_BLEND_ONE, D3D11_BLEND_OP_ADD, D3D11_BLEND_ONE,
                             D3D11_BLEND_ZERO, D3D11_BLEND_OP_ADD, D3D11_COLOR_WRITE_ENABLE_ALL};
       return c.device->CreateBlendState(&bd, (ID3D11BlendState **)o);
     }},
    {"sampler_state",
     [](Ctx &c, ID3D11DeviceChild **o) {
       D3D11_SAMPLER_DESC sd = {};
       sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
       sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
       sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
       return c.device->CreateSamplerState(&sd, (ID3D11SamplerState **)o);
     }},
    {"class_linkage",
     [](Ctx &c, ID3D11DeviceChild **o) { return c.device->CreateClassLinkage((ID3D11ClassLinkage **)o); }},
    {"fence",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Device5> dev5;
       HRESULT hr = c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5);
       return FAILED(hr) ? hr : dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)o);
     }},
    {"context_state",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11Device1> dev1;
       HRESULT hr = c.device->QueryInterface(__uuidof(ID3D11Device1), (void **)&dev1);
       const D3D_FEATURE_LEVEL level = D3D_FEATURE_LEVEL_11_0;
       return FAILED(hr) ? hr
                         : dev1->CreateDeviceContextState(
                               0, &level, 1, D3D11_SDK_VERSION, __uuidof(ID3D11Device1), nullptr,
                               (ID3DDeviceContextState **)o
                           );
     }},
    {"deferred_context",
     [](Ctx &c, ID3D11DeviceChild **o) { return c.device->CreateDeferredContext(0, (ID3D11DeviceContext **)o); }},
    {"command_list",
     [](Ctx &c, ID3D11DeviceChild **o) {
       Com<ID3D11DeviceContext> deferred;
       HRESULT hr = c.device->CreateDeferredContext(0, &deferred);
       return FAILED(hr) ? hr : deferred->FinishCommandList(FALSE, (ID3D11CommandList **)o);
     }},
};

/* A child keeps its device until the child's last reference goes. */
static void
test_child_keeps_device() {
  for (auto &kind : kChildKinds) {
    std::string name = std::string("child_keeps_device.") + kind.name;
    const char *T = name.c_str();
    Sentinel sentinel;
    Ctx own;
    if (!create_watched_device(own, sentinel))
      return;
    ID3D11DeviceChild *child = nullptr;
    HRESULT hr = kind.make(own, &child);
    ID3D11Device *device = own.device.p;
    drop_device(own);
    CHECK(T, SUCCEEDED(hr) && child, continue);
    CHECK(T, sentinel.device_alive());
    ID3D11Device *got = nullptr;
    child->GetDevice(&got);
    CHECK(T, got == device);
    if (got)
      got->Release();
    CHECK(T, sentinel.device_alive());
    child->Release();
    CHECK(T, !sentinel.device_alive());
  }
}

/* What a context has bound doesn't keep the device. */
static void
test_bound_frees_device() {
  auto bind_and_draw = [](Ctx &own, ID3D11DeviceContext *ctx) {
    Com<ID3D11Device> &d = own.device;
    Com<ID3D11VertexShader> vs;
    Com<ID3D11PixelShader> ps;
    Com<ID3D11ComputeShader> cs;
    Com<ID3D11GeometryShader> so;
    Com<ID3D11InputLayout> layout;
    Com<ID3D11ClassLinkage> linkage;
    Com<ID3D11Predicate> predicate;
    Com<ID3D11Query> occlusion, timestamp, event;
    Com<ID3D11Buffer> vb, cb, sob;
    Com<ID3D11Texture2D> tex, rt;
    Com<ID3D11ShaderResourceView> srv;
    Com<ID3D11RenderTargetView> rtv;
    Com<ID3D11SamplerState> sampler;
    d->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vs);
    d->CreatePixelShader(dxbc_ps_tex, sizeof(dxbc_ps_tex), nullptr, &ps);
    d->CreateComputeShader(dxbc_cs_main, sizeof(dxbc_cs_main), nullptr, &cs);
    d->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout);
    D3D11_SO_DECLARATION_ENTRY decl = {0, "SV_POSITION", 0, 0, 4, 0};
    UINT so_stride = 16, stride = sizeof(Vertex), zero = 0;
    d->CreateGeometryShaderWithStreamOutput(
        dxbc_vs_pass, sizeof(dxbc_vs_pass), &decl, 1, &so_stride, 1, D3D11_SO_NO_RASTERIZED_STREAM, nullptr, &so
    );
    D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION_PREDICATE, 0};
    d->CreatePredicate(&qd, &predicate);
    qd.Query = D3D11_QUERY_OCCLUSION;
    d->CreateQuery(&qd, &occlusion);
    qd.Query = D3D11_QUERY_TIMESTAMP;
    d->CreateQuery(&qd, &timestamp);
    qd.Query = D3D11_QUERY_EVENT;
    d->CreateQuery(&qd, &event);
    vb.p = make_child_buffer(own, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0);
    cb.p = make_child_buffer(own, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE);
    sob.p = make_child_buffer(own, D3D11_USAGE_DEFAULT, D3D11_BIND_STREAM_OUTPUT, 0);
    tex.p = make_child_tex2d(own, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0);
    rt.p = make_child_tex2d(own, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
    if (!tex || !rt)
      return false;
    d->CreateShaderResourceView(tex, nullptr, &srv);
    d->CreateRenderTargetView(rt, nullptr, &rtv);
    D3D11_SAMPLER_DESC sd = {};
    sd.Filter = D3D11_FILTER_MIN_MAG_MIP_POINT;
    sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
    sd.ComparisonFunc = D3D11_COMPARISON_NEVER;
    d->CreateSamplerState(&sd, &sampler);

    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    ctx->IASetInputLayout(layout);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetVertexBuffers(0, 1, &vb.p, &stride, &zero);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->VSSetConstantBuffers(0, 1, &cb.p);
    ctx->PSSetShader(ps, nullptr, 0);
    ctx->PSSetShaderResources(0, 1, &srv.p);
    ctx->PSSetSamplers(0, 1, &sampler.p);
    ctx->CSSetShader(cs, nullptr, 0);
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &rtv.p, nullptr);
    ctx->Begin(occlusion);
    ctx->Draw(3, 0);
    ctx->End(occlusion);
    ctx->End(timestamp);
    ctx->End(event);
    ctx->GSSetShader(so, nullptr, 0);
    ctx->SOSetTargets(1, &sob.p, &zero);
    ctx->SetPredication(predicate, TRUE);
    return vs && ps && cs && so && layout && predicate && occlusion && timestamp && event && vb && cb && sob && srv &&
           rtv && sampler;
  };

  for (bool flush : {true, false}) {
    const char *T = flush ? "bound_frees_device.flushed" : "bound_frees_device.pending";
    Sentinel sentinel;
    Ctx own;
    if (!create_watched_device(own, sentinel))
      return;
    CHECK(T, bind_and_draw(own, own.ctx));
    if (flush)
      own.ctx->Flush();
    drop_device(own);
    CHECK(T, !sentinel.device_alive());
  }
  for (bool execute : {true, false}) {
    const char *T = execute ? "bound_frees_device.list_executed" : "bound_frees_device.list_dropped";
    Sentinel sentinel;
    Ctx own;
    if (!create_watched_device(own, sentinel))
      return;
    Com<ID3D11DeviceContext> deferred;
    CHECK(T, SUCCEEDED(own.device->CreateDeferredContext(0, &deferred)), return);
    CHECK(T, bind_and_draw(own, deferred));
    Com<ID3D11CommandList> list;
    CHECK(T, SUCCEEDED(deferred->FinishCommandList(FALSE, &list)) && list, return);
    /* Bound again on a context that outlives the list. */
    CHECK(T, bind_and_draw(own, deferred));
    if (execute)
      own.ctx->ExecuteCommandList(list, FALSE);
    drop_device(own);
    CHECK(T, sentinel.device_alive());
    deferred.p->Release();
    deferred.p = nullptr;
    CHECK(T, sentinel.device_alive());
    list.p->Release();
    list.p = nullptr;
    CHECK(T, !sentinel.device_alive());
  }
}

/* A device let go while its queue still compiles and encodes: the commands
 * must be gone before what they use. */
static void
test_release_with_pending_work() {
  const char *T = "release_with_pending_work";
  for (int round = 0; round < 20; round++) {
    Sentinel sentinel;
    Ctx own;
    if (!create_watched_device(own, sentinel))
      return;
    bool listed = round & 1;
    Com<ID3D11DeviceContext> deferred;
    Com<ID3D11CommandList> list;
    ID3D11DeviceContext *ctx = own.ctx;
    if (listed) {
      own.device->CreateDeferredContext(0, &deferred);
      ctx = deferred;
    }
    {
      Com<ID3D11VertexShader> vs;
      Com<ID3D11PixelShader> ps;
      Com<ID3D11InputLayout> layout;
      Com<ID3D11Texture2D> rt;
      Com<ID3D11RenderTargetView> rtv;
      Com<ID3D11Buffer> vb;
      CHECK_HR(T, own.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vs));
      CHECK_HR(T, own.device->CreatePixelShader(dxbc_ps_color, sizeof(dxbc_ps_color), nullptr, &ps));
      CHECK_HR(T, own.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout));
      rt.p = make_child_tex2d(own, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0);
      vb.p = make_child_buffer(own, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0);
      CHECK(T, rt && vb, return);
      CHECK_HR(T, own.device->CreateRenderTargetView(rt, nullptr, &rtv));
      D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
      UINT stride = sizeof(Vertex), zero = 0;
      ctx->IASetInputLayout(layout);
      ctx->IASetVertexBuffers(0, 1, &vb.p, &stride, &zero);
      ctx->VSSetShader(vs, nullptr, 0);
      ctx->PSSetShader(ps, nullptr, 0);
      ctx->RSSetViewports(1, &vp);
      ctx->OMSetRenderTargets(1, &rtv.p, nullptr);
      for (UINT topology : {D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST, D3D11_PRIMITIVE_TOPOLOGY_LINELIST,
                            D3D11_PRIMITIVE_TOPOLOGY_POINTLIST}) {
        ctx->IASetPrimitiveTopology((D3D11_PRIMITIVE_TOPOLOGY)topology);
        ctx->Draw(3, 0);
      }
      ctx->ClearState();
    }
    if (listed) {
      CHECK_HR(T, deferred->FinishCommandList(FALSE, &list));
      own.ctx->ExecuteCommandList(list, FALSE);
      list.p->Release();
      list.p = nullptr;
      deferred.p->Release();
      deferred.p = nullptr;
    }
    if (round & 2)
      own.ctx->Flush();
    drop_device(own);
    CHECK(T, !sentinel.device_alive());
  }
}

enum OperandType : uint32_t { kSamplerOperand = 6, kResourceOperand = 7, kConstantBufferOperand = 8, kUAVOperand = 30 };

/* A program whose declarations and registers a test changes. */
struct EditedShader {
  std::vector<uint8_t> bytes;
  size_t chunk = 0; /* the SHEX chunk's header */

  EditedShader(const void *bytecode, size_t length) : bytes((const uint8_t *)bytecode, (const uint8_t *)bytecode + length) {
    for (uint32_t i = 0; i < at(28); i++)
      if (!memcmp(&bytes[at(32 + i * 4)], "SHEX", 4))
        chunk = at(32 + i * 4);
  }

  uint32_t &at(size_t offset) { return *(uint32_t *)&bytes[offset]; }

  /* Puts a declaration before the others, after a hull shader's hs_decls. */
  EditedShader &declare(std::vector<uint32_t> tokens) {
    const uint32_t size = (uint32_t)tokens.size() * 4;
    size_t where = chunk + 16;
    if ((at(where) & 0x7ff) == 0x71)
      where += 4;
    bytes.insert(bytes.begin() + where, (uint8_t *)tokens.data(), (uint8_t *)tokens.data() + size);
    at(24) += size;
    at(chunk + 4) += size;
    at(chunk + 12) += size / 4;
    for (uint32_t i = 0; i < at(28); i++)
      if (at(32 + i * 4) > chunk)
        at(32 + i * 4) += size;
    return *this;
  }

  /* Replaces what follows the program's version and length. */
  EditedShader &program(const std::vector<uint32_t> &tokens) {
    const uint32_t old_size = at(chunk + 4), size = (uint32_t)tokens.size() * 4 + 8;
    auto first = bytes.begin() + chunk + 16;
    bytes.erase(first, bytes.begin() + chunk + 8 + old_size);
    bytes.insert(bytes.begin() + chunk + 16, (uint8_t *)tokens.data(), (uint8_t *)tokens.data() + size - 8);
    at(24) += size - old_size;
    at(chunk + 4) = size;
    at(chunk + 12) = size / 4;
    for (uint32_t i = 0; i < at(28); i++)
      if (at(32 + i * 4) > chunk)
        at(32 + i * 4) += size - old_size;
    return *this;
  }

  size_t chunk_at(uint32_t i) { return at(32 + i * 4); }

  /* Adds a copy of another container's chunk as the last one. */
  EditedShader &append(EditedShader from, const char *fourcc) {
    for (uint32_t i = 0; i < from.at(28); i++) {
      auto first = from.bytes.begin() + from.chunk_at(i);
      if (memcmp(&*first, fourcc, 4))
        continue;
      const std::vector<uint8_t> added(first, first + 8 + from.at(from.chunk_at(i) + 4));
      const uint32_t count = at(28), end = (uint32_t)bytes.size() + 4;
      for (uint32_t j = 0; j < count; j++)
        at(32 + j * 4) += 4;
      bytes.insert(bytes.end(), added.begin(), added.end());
      bytes.insert(bytes.begin() + 32 + count * 4, (const uint8_t *)&end, (const uint8_t *)&end + 4);
      at(28) = count + 1;
      at(24) = (uint32_t)bytes.size();
      chunk += 4;
      break;
    }
    return *this;
  }

  EditedShader &renumber(OperandType type, uint32_t from, uint32_t to) {
    const size_t end = chunk + 8 + at(chunk + 4);
    for (size_t i = chunk + 16; i + 4 < end; i += 4)
      if (!(at(i) >> 31) && ((at(i) >> 12) & 0xff) == type && at(i + 4) == from)
        at(i + 4) = to;
    return *this;
  }
};

/* A shader that names a register past the last slot of its kind isn't made, in
 * any stage; the last slot of each kind works. */
static void
test_register_limits() {
  const char *T = "register_limits";
  Ctx c;
  if (!create_device(c))
    return;
  struct {
    const char *name;
    const unsigned char *bytecode;
    size_t length;
    HRESULT (*make)(Ctx &, const EditedShader &, ID3D11DeviceChild **);
  } stages[] = {
#define STAGE(name, array, Stage)                                                                                      \
  {name, array, sizeof(array), [](Ctx &c, const EditedShader &s, ID3D11DeviceChild **out) {                            \
     return c.device->Create##Stage(s.bytes.data(), s.bytes.size(), nullptr, (ID3D11##Stage **)out);                   \
   }}
      STAGE("vs", dxbc_vs_pass, VertexShader),   STAGE("ps", dxbc_ps_color, PixelShader),
      STAGE("gs", dxbc_gs_green, GeometryShader), STAGE("hs", dxbc_hs_tri, HullShader),
      STAGE("ds", dxbc_ds_tri, DomainShader),    STAGE("cs", dxbc_cs_main, ComputeShader),
#undef STAGE
  };
  struct {
    char kind;
    uint32_t reg;
    bool made;
  } registers[] = {
      {'b', 13, true},  {'b', 14, false},  {'b', 300, false}, {'b', 0x10000000, false},
      {'s', 15, true},  {'s', 16, false},  {'s', 0x10000000, false},
      {'t', 127, true}, {'t', 128, false}, {'t', 0x10000000, false},
      {'u', 63, true},  {'u', 64, false},  {'u', 0x10000000, false},
  };
  for (auto &stage : stages) {
    for (auto &r : registers) {
      EditedShader shader(stage.bytecode, stage.length);
      switch (r.kind) {
      case 'b': shader.declare({0x04000059, 0x00208e46, r.reg, 1}); break;          /* dcl_constantbuffer */
      case 's': shader.declare({0x0300005a, 0x00106000, r.reg}); break;             /* dcl_sampler */
      case 't': shader.declare({0x04001858, 0x00107000, r.reg, 0x00005555}); break; /* dcl_resource_texture2d */
      case 'u': shader.declare({0x0300009d, 0x0011e000, r.reg}); break;             /* dcl_uav_raw */
      }
      Com<ID3D11DeviceChild> made, again;
      HRESULT hr = stage.make(c, shader, &made), second = stage.make(c, shader, &again);
      std::string name = std::string(T) + "." + stage.name + "." + r.kind + std::to_string(r.reg);
      CHECK(name.c_str(), SUCCEEDED(hr) == r.made && !!made == r.made);
      CHECK(name.c_str(), SUCCEEDED(second) == r.made && !!again == r.made);
    }
  }

  auto cs = EditedShader(dxbc_cs_main, sizeof(dxbc_cs_main))
                .renumber(kResourceOperand, 0, 127)
                .renumber(kUAVOperand, 1, 63)
                .renumber(kUAVOperand, 0, 62);
  check_compute(c, "register_limits.last_srv_uav", cs.bytes.data(), cs.bytes.size(), 127, 62);

  const UINT W = 16, H = 16;
  float color[4] = {0.25f, 0.5f, 0.75f, 1.0f};
  D3D11_BUFFER_DESC bd = {sizeof(color), D3D11_USAGE_DEFAULT, D3D11_BIND_CONSTANT_BUFFER, 0, 0, 0};
  D3D11_SUBRESOURCE_DATA init = {color, 0, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &g_cbuf));
  auto ps = EditedShader(dxbc_ps_cbuf, sizeof(dxbc_ps_cbuf)).renumber(kConstantBufferOperand, 0, 13);
  auto img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), ps.bytes.data(), ps.bytes.size(),
      DXGI_FORMAT_R8G8B8A8_UNORM, [](Ctx &, ID3D11DeviceContext *ctx) { ctx->PSSetConstantBuffers(13, 1, &g_cbuf); }
  );
  CHECK("register_limits.last_cbuffer", img.size() == W * H * 4 && px_eq(img, W, 8, 8, 64, 128, 191, 255, 1));

  const uint32_t texel = 0xff336699;
  D3D11_TEXTURE2D_DESC td = {1, 1, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_IMMUTABLE,
                             D3D11_BIND_SHADER_RESOURCE, 0, 0};
  init = {&texel, 4, 0};
  Com<ID3D11Texture2D> tex;
  CHECK_HR(T, c.device->CreateTexture2D(&td, &init, &tex));
  CHECK_HR(T, c.device->CreateShaderResourceView(tex, nullptr, &g_srv));
  D3D11_SAMPLER_DESC sd = {};
  sd.AddressU = sd.AddressV = sd.AddressW = D3D11_TEXTURE_ADDRESS_CLAMP;
  CHECK_HR(T, c.device->CreateSamplerState(&sd, &g_sampler));
  ps = EditedShader(dxbc_ps_tex, sizeof(dxbc_ps_tex)).renumber(kResourceOperand, 0, 127).renumber(kSamplerOperand, 0, 15);
  img = draw_and_read(
      c, W, H, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), ps.bytes.data(), ps.bytes.size(),
      DXGI_FORMAT_R8G8B8A8_UNORM, [](Ctx &, ID3D11DeviceContext *ctx) {
        ctx->PSSetShaderResources(127, 1, &g_srv);
        ctx->PSSetSamplers(15, 1, &g_sampler);
      }
  );
  CHECK("register_limits.last_srv_sampler", img.size() == W * H * 4 && px_eq(img, W, 8, 8, 0x99, 0x66, 0x33, 0xff, 0));
}

static std::vector<uint32_t>
tokens(std::initializer_list<std::vector<uint32_t>> parts) {
  std::vector<uint32_t> all;
  for (auto &part : parts)
    all.insert(all.end(), part.begin(), part.end());
  return all;
}

static const std::vector<uint32_t> kDeclareColor = {0x03000065, 0x001020f2, 0};               /* dcl_output o0.xyzw */
static const std::vector<uint32_t> kReturn = {0x0100003e};
/* mov o0.xyzw, l(0.25, 0.5, 0.75, 1) */
static const std::vector<uint32_t> kMoveColor = {0x08000036, 0x001020f2, 0,          0x00004002,
                                                 0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000};
static const std::vector<uint32_t> kMoveZero = {0x08000036, 0x001020f2, 0, 0x00004002, 0, 0, 0, 0};

static bool
pixel_shader_made(Ctx &c, EditedShader &shader) {
  Com<ID3D11PixelShader> ps;
  HRESULT hr = c.device->CreatePixelShader(shader.bytes.data(), shader.bytes.size(), nullptr, &ps);
  return SUCCEEDED(hr) || ps;
}

static bool
draws_color(Ctx &c, EditedShader &shader) {
  auto img = draw_and_read(
      c, 16, 16, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), shader.bytes.data(), shader.bytes.size()
  );
  return img.size() == 16 * 16 * 4 && px_eq(img, 16, 8, 8, 64, 128, 191, 255, 1);
}

static EditedShader
pixel_program(std::initializer_list<std::vector<uint32_t>> parts) {
  return EditedShader(dxbc_ps_color, sizeof(dxbc_ps_color)).program(tokens(parts));
}

/* Programs whose lengths don't fit what they are in. */
static void
test_program_lengths() {
  const char *T = "program_lengths";
  Ctx c;
  if (!create_device(c))
    return;

  /* dcl_immediateConstantBuffer {{0, 0, 0, 0}, {0.25, 0.5, 0.75, 1}}; mov o0.xyzw, icb[1].xyzw */
  auto with_table = [](uint32_t length) {
    return pixel_program(
        {{0x00001835, length, 0, 0, 0, 0, 0x3e800000, 0x3f000000, 0x3f400000, 0x3f800000},
         kDeclareColor,
         {0x05000036, 0x001020f2, 0, 0x00109e46, 1},
         kReturn}
    );
  };
  auto shader = with_table(10);
  CHECK("program_lengths.table", draws_color(c, shader));
  const uint32_t left = shader.at(shader.chunk + 12) - 2;
  for (uint32_t length : {left + 1, left + 8, 0x400u}) {
    shader = with_table(length);
    CHECK((std::string(T) + ".table_of_" + std::to_string(length)).c_str(), !pixel_shader_made(c, shader));
  }

  auto plain = pixel_program({kDeclareColor, kMoveColor, kReturn});
  CHECK("program_lengths.plain", draws_color(c, plain));
  const uint32_t whole = plain.at(plain.chunk + 12);
  for (uint32_t length : {whole + 1, whole + 8, whole + 0x400, whole - 4, whole - 8, 1u, 0u}) {
    shader = plain;
    shader.at(shader.chunk + 12) = length;
    CHECK((std::string(T) + ".program_of_" + std::to_string(length)).c_str(), !pixel_shader_made(c, shader));
  }

  /* The last instruction or operand is cut. */
  std::vector<uint32_t> cut[] = {
      {0x05000036, 0x001020f2},
      {0x05000036, 0x001020f2, 0, 0x00109e46},
      {0x08000036, 0x001020f2, 0, 0x00004002, 0x3e800000},
      {0x05000036, 0x001020f2, 0, 0x00909e46, 0x0010000a},
      {0x05000036, 0x001020f2, 0, 0x80100e46},
      {0x85000036},
      {0x00001835},
      {0x03000065, 0x001020f2},
      {0x04001858, 0x00107000, 0},
  };
  for (auto &last : cut) {
    shader = pixel_program({kDeclareColor, kMoveColor, last});
    CHECK((std::string(T) + ".cut_" + std::to_string(&last - cut)).c_str(), !pixel_shader_made(c, shader));
  }
  shader = pixel_program({kDeclareColor, {0x010007ff}, kMoveColor, kReturn});
  CHECK("program_lengths.unknown_opcode", !pixel_shader_made(c, shader));
  for (uint32_t length : {1u, 0u}) {
    shader = with_table(length);
    CHECK((std::string(T) + ".table_of_" + std::to_string(length)).c_str(), !pixel_shader_made(c, shader));
  }
  /* Never ends and takes memory all the while where it isn't refused. */
  if (g_fails)
    return;
  shader = pixel_program({kDeclareColor, {0x00000036, 0x001020f2, 0, 0x00004001, 0}, kReturn});
  CHECK("program_lengths.instruction_of_0", !pixel_shader_made(c, shader));
}

/* An index whose register has an index, and so on. */
static void
test_program_nesting() {
  Ctx c;
  if (!create_device(c))
    return;
  std::vector<uint32_t> nested(400000, 0x0090000a);
  auto shader = pixel_program({kDeclareColor, {0x7f000036, 0x001020f2, 0}, nested, kReturn});
  CHECK("program_nesting", !pixel_shader_made(c, shader));
}

/* Containers whose chunks or signatures don't fit what they are in. */
static void
test_container_tables() {
  const char *T = "container_tables";
  Ctx c;
  if (!create_device(c))
    return;
  EditedShader whole(dxbc_ps_color, sizeof(dxbc_ps_color));
  const size_t input = whole.chunk_at(1), last = whole.chunk_at(whole.at(28) - 1);
  CHECK(T, pixel_shader_made(c, whole));
  struct {
    const char *name;
    size_t offset;
    uint32_t value;
  } edits[] = {
      {"last_chunk_one_more", last + 4, whole.at(last + 4) + 4},
      {"first_chunk_moved", 32, whole.at(32) + 4},
      {"input_name_at_end", input + 8 + 8, whole.at(input + 4)},
      {"input_parameters_moved", input + 8 + 4, 0x10000},
      {"input_count", input + 8, 0x10000},
      {"input_count_wraps", input + 8, 0x0aaaaaab},
      {"input_name_far", input + 8 + 8, 0x7ffffff0},
      {"last_chunk_wraps", last + 4, 0xfffffff0},
      {"chunk_count_wraps", 28, 0x40000001},
  };
  for (auto &edit : edits) {
    auto shader = whole;
    shader.at(edit.offset) = edit.value;
    CHECK((std::string(T) + "." + edit.name).c_str(), !pixel_shader_made(c, shader));
  }
  auto shader = whole;
  memcpy(&shader.bytes[input], "ISG1", 4);
  shader.at(input + 8) = 0x08000001;
  CHECK("container_tables.isg1_count_wraps", !pixel_shader_made(c, shader));

  EditedShader gs(dxbc_gs_green, sizeof(dxbc_gs_green));
  Com<ID3D11GeometryShader> made;
  gs.at(gs.chunk_at(2) + 8 + 8) = 7; /* the first output's stream */
  HRESULT hr = c.device->CreateGeometryShader(gs.bytes.data(), gs.bytes.size(), nullptr, &made);
  CHECK("container_tables.stream", FAILED(hr) && !made);
}

/* DXIL is Direct3D 12's alone, next to a DXBC program as well. */
static void
test_dxil_containers() {
  const char *T = "dxil_containers";
  Ctx c;
  if (!create_device(c))
    return;
  auto made = [&](uint32_t call, EditedShader &shader) {
    const void *code = shader.bytes.data();
    const size_t size = shader.bytes.size();
    Com<ID3D11DeviceChild> child;
    HRESULT hr = E_FAIL;
    switch (call) {
    case 0: hr = c.device->CreateVertexShader(code, size, nullptr, (ID3D11VertexShader **)&child); break;
    case 1: hr = c.device->CreatePixelShader(code, size, nullptr, (ID3D11PixelShader **)&child); break;
    case 2: hr = c.device->CreateGeometryShader(code, size, nullptr, (ID3D11GeometryShader **)&child); break;
    case 3: hr = c.device->CreateHullShader(code, size, nullptr, (ID3D11HullShader **)&child); break;
    case 4: hr = c.device->CreateDomainShader(code, size, nullptr, (ID3D11DomainShader **)&child); break;
    case 5: hr = c.device->CreateComputeShader(code, size, nullptr, (ID3D11ComputeShader **)&child); break;
    case 6: {
      const D3D11_SO_DECLARATION_ENTRY entry = {0, "SV_Position", 0, 0, 4, 0};
      const UINT stride = 16;
      hr = c.device->CreateGeometryShaderWithStreamOutput(
          code, size, &entry, 1, &stride, 1, 0, nullptr, (ID3D11GeometryShader **)&child
      );
      break;
    }
    }
    return SUCCEEDED(hr) && child;
  };
  const EditedShader vs(dxil_vs_vertex_id, sizeof(dxil_vs_vertex_id)), ps(dxil_ps_viewid_sm61, sizeof(dxil_ps_viewid_sm61)),
      cs(dxil_cs_bounds_raw_sm62, sizeof(dxil_cs_bounds_raw_sm62));
  struct {
    const char *name;
    EditedShader dxbc, dxil;
  } calls[] = {
      {"vertex", {dxbc_vs_pass, sizeof(dxbc_vs_pass)}, vs},   {"pixel", {dxbc_ps_color, sizeof(dxbc_ps_color)}, ps},
      {"geometry", {dxbc_gs_green, sizeof(dxbc_gs_green)}, vs}, {"hull", {dxbc_hs_tri, sizeof(dxbc_hs_tri)}, vs},
      {"domain", {dxbc_ds_tri, sizeof(dxbc_ds_tri)}, vs},     {"compute", {dxbc_cs_main, sizeof(dxbc_cs_main)}, cs},
      {"stream_output", {dxbc_gs_green, sizeof(dxbc_gs_green)}, vs},
  };
  for (uint32_t i = 0; i < 7; i++) {
    const auto name = std::string(T) + "." + calls[i].name;
    auto other = calls[i].dxbc;
    other.append(calls[i].dxbc, "SHEX");
    CHECK((name + "_dxbc").c_str(), made(i, calls[i].dxbc));
    CHECK((name + "_two_chunks").c_str(), made(i, other));
    CHECK((name + "_dxil").c_str(), !made(i, calls[i].dxil));
    CHECK((name + "_both").c_str(), !made(i, calls[i].dxbc.append(calls[i].dxil, "DXIL")));
  }
}

/* Programs whose blocks don't pair up, or that use what they don't declare. */
static void
test_program_blocks() {
  const char *T = "program_blocks";
  Ctx c;
  if (!create_device(c))
    return;
  const std::vector<uint32_t> one = {0x00004001, 1};
  const std::vector<uint32_t> loop = {0x01000030}, endloop = {0x01000016}, brk = {0x01000002}, endswitch = {0x01000017},
                              endif = {0x01000015}, els = {0x01000012}, dflt = {0x0100000a};
  const auto if_one = tokens({{0x0304001f}, one}), switch_one = tokens({{0x0300004c}, one}),
             case_one = tokens({{0x03000006}, one}), case_zero = std::vector<uint32_t>{0x03000006, 0x00004001, 0}, breakc = tokens({{0x03040003}, one}),
             continuec = tokens({{0x03040008}, one});
  const std::vector<uint32_t> call = {0x03000004, 0x0010a000, 0}, label = {0x0300002c, 0x0010a000, 0};
  const std::vector<uint32_t> callee_one = {0x03000004, 0x0010a000, 1};
  const auto callc = tokens({{0x05040005}, one, {0x0010a000, 0}});
  // Each of 30 functions calls the next twice.
  auto doubling = tokens({kMoveColor, call, kReturn});
  for (uint32_t i = 0; i < 30; i++) {
    const std::vector<uint32_t> next = {0x03000004, 0x0010a000, i + 1};
    doubling = tokens({doubling, {0x0300002c, 0x0010a000, i}, next, next, kReturn});
  }
  doubling = tokens({doubling, {0x0300002c, 0x0010a000, 30}, kMoveColor, kReturn});

  struct {
    const char *name;
    std::vector<uint32_t> body;
  } works[] = {
      {"if_else", tokens({if_one, kMoveColor, els, kMoveZero, endif, kReturn})},
      {"loop", tokens({loop, kMoveColor, breakc, continuec, endloop, kReturn})},
      {"switch", tokens({switch_one, dflt, kMoveZero, brk, case_one, kMoveColor, brk, endswitch, kReturn})},
      {"call", tokens({kMoveZero, call, kReturn, label, kMoveColor, kReturn})},
      {"callc", tokens({kMoveZero, callc, kReturn, label, kMoveColor, kReturn})},
      {"switch_after_return",
       tokens({kMoveColor, kReturn, switch_one, case_one, kMoveZero, brk, dflt, kMoveZero, brk, endswitch, kReturn})},
      {"call_after_return",
       tokens({kMoveColor, kReturn, call, if_one, kReturn, endif, kReturn, label, kMoveZero, kReturn})},
      {"switch_after_break",
       tokens({kMoveColor, loop, brk, switch_one, case_zero, case_one, brk, endswitch, endloop, kReturn})},
      {"call_in_call",
       tokens({kMoveZero, call, kReturn, label, callee_one, kReturn, {0x0300002c, 0x0010a000, 1},
               kMoveColor, kReturn})},
  }, refused[] = {
      {"indexable_temp", tokens({{0x06000036, 0x001020f2, 0, 0x00203e46, 0, 0}, kReturn})},
      {"indexable_temp_written",
       tokens({{0x07000036, 0x002030f2, 3, 0, 0x00004001, 0}, kMoveColor, kReturn})},
      {"indexable_temp_as_index", tokens({{0x07000036, 0x001020f2, 0, 0x00909e46, 0x0020300a, 0, 0}, kReturn})},
      {"constant_table", tokens({{0x05000036, 0x001020f2, 0, 0x00109e46, 1}, kReturn})},
      {"group_memory", tokens({{0x07000037 + 0x6e, 0x001020f2, 0, 0x00004001, 0, 0x0011fe46, 0}, kReturn})},
      {"call_unknown", tokens({kMoveColor, call, kReturn})},
      {"call_itself", tokens({kMoveColor, call, kReturn, label, call, kReturn})},
      {"call_itself_often", tokens({kMoveColor, call, kReturn, label, call, call, call, kReturn})},
      {"call_each_other",
       tokens({kMoveColor, call, kReturn, label, callee_one, kReturn, {0x0300002c, 0x0010a000, 1}, call, kReturn})},
      {"calls_doubling", doubling},
      {"else", tokens({els, kMoveColor, kReturn})},
      {"endif", tokens({endif, kMoveColor, kReturn})},
      {"endloop", tokens({endloop, kMoveColor, kReturn})},
      {"break", tokens({brk, kMoveColor, kReturn})},
      {"breakc", tokens({breakc, kMoveColor, kReturn})},
      {"continue", tokens({{0x01000007}, kMoveColor, kReturn})},
      {"continuec", tokens({continuec, kMoveColor, kReturn})},
      {"case", tokens({case_one, kMoveColor, kReturn})},
      {"default", tokens({dflt, kMoveColor, kReturn})},
      {"endswitch", tokens({endswitch, kMoveColor, kReturn})},
      {"case_after_switch", tokens({switch_one, dflt, brk, endswitch, case_one, kMoveColor, kReturn})},
      {"fork_count", tokens({{0x02000099, 3}, kMoveColor, kReturn})},
      {"fork_count_in_loop",
       tokens({kMoveColor, kReturn, {0x01000073}, label, kReturn, loop, {0x02000099, 3}, endloop, kReturn})},
  };
  // Made only: a draw would loop forever.
  EditedShader empty_loop(dxbc_gs_green, sizeof(dxbc_gs_green));
  empty_loop.program(tokens({{0x0100185d, 0x0100285c, 0x0200005e, 3}, loop, endloop, kReturn}));
  Com<ID3D11GeometryShader> gs;
  CHECK((std::string(T) + ".empty_loop").c_str(),
        SUCCEEDED(c.device->CreateGeometryShader(empty_loop.bytes.data(), empty_loop.bytes.size(), nullptr, &gs)));
  // A block converted wrong can loop forever on the GPU, which every other process then waits for.
  const bool draw = getenv("DXMT_TEST_DRAW_BLOCKS");
  for (auto &body : works) {
    auto shader = pixel_program({kDeclareColor, body.body});
    CHECK((std::string(T) + "." + body.name).c_str(), draw ? draws_color(c, shader) : pixel_shader_made(c, shader));
  }
  for (auto &body : refused) {
    auto shader = pixel_program({kDeclareColor, body.body});
    CHECK((std::string(T) + "." + body.name).c_str(), !pixel_shader_made(c, shader));
  }
}

/* Operands the program doesn't declare, or that its stage doesn't have. */
static void
test_program_operands() {
  const char *T = "program_operands";
  Ctx c;
  if (!create_device(c))
    return;
  const std::vector<uint32_t> temps = {0x02000068, 1};
  struct {
    const char *name;
    std::vector<uint32_t> declaration, body;
  } works[] = {
      {"empty_write_mask", temps, {0x05000036, 0x00100002, 0, 0x00100e46, 0}},
      {"empty_write_mask_of_constant", temps, {0x08000036, 0x00100002, 0, 0x00004002, 0, 0, 0, 0}},
      {"empty_output_write_mask", temps, {0x05000036, 0x00102002, 0, 0x00100e46, 0}},
      {"undeclared_input", temps, {0x05000036, 0x001000f2, 0, 0x00101e46, 1}},
      {"undeclared_coverage", temps, {0x04000036, 0x00100012, 0, 0x0002300a}},
      {"undeclared_depth", temps, {0x04000036, 0x0000c001, 0x00004001, 0}},
      {"undeclared_output_mask", temps, {0x04000036, 0x0000f001, 0x00004001, 0}},
      {"emit", temps, {0x01000013}},
      {"cut", temps, {0x01000009}},
      /* dcl_resource_texture2dms t0; ld r0.xyzw, l(0, 0, 0, 0), t0.xyzw */
      {"no_sample_index", {0x02000068, 1, 0x04002058, 0x00107000, 0, 0x5555},
       {0x0a00002d, 0x001000f2, 0, 0x00004002, 0, 0, 0, 0, 0x00107e46, 0}},
      /* dcl_resource_texture3d t0; dcl_sampler s0, comparison; sample_c r0.x, l(0, 0, 0, 0), t0.x, s0, l(0) */
      {"compare_3d", {0x02000068, 1, 0x04002858, 0x00107000, 0, 0x5555, 0x0300085a, 0x00106000, 0},
       {0x0e000046, 0x00100012, 0, 0x00004002, 0, 0, 0, 0, 0x00107006, 0, 0x00106000, 0, 0x00004001, 0}},
  };
  for (auto &use : works) {
    auto shader = pixel_program({use.declaration, kDeclareColor, use.body, kMoveColor, kReturn});
    CHECK((std::string(T) + "." + use.name).c_str(), draws_color(c, shader));
  }
  const std::pair<const char *, std::vector<uint32_t>> refused[] = {
      {"thread_id", {0x04000036, 0x00100012, 0, 0x0002000a}},
      {"patch_constant", {0x05000036, 0x001000f2, 0, 0x0011be46, 0}},
      {"domain_point", {0x04000036, 0x00100012, 0, 0x0001c00a}},
  };
  for (auto &[name, body] : refused) {
    auto shader = pixel_program({temps, kDeclareColor, body, kMoveColor, kReturn});
    CHECK((std::string(T) + "." + name).c_str(), !pixel_shader_made(c, shader));
  }
  const std::vector<uint32_t> group = {0x0400009b, 1, 1, 1};
  for (auto [made, body] : {std::pair(true, std::vector<uint32_t>{0x05000036, 0x001000f2, 0, 0x00100e46, 0}),
                            {false, {0x05000036, 0x001000f2, 0, 0x00101e46, 0}},
                            {false, {0x05000036, 0x001020f2, 0, 0x00100e46, 0}}}) {
    EditedShader cs(dxbc_cs_main, sizeof(dxbc_cs_main));
    cs.program(tokens({temps, group, body, kReturn}));
    Com<ID3D11ComputeShader> shader;
    CHECK(T, SUCCEEDED(c.device->CreateComputeShader(cs.bytes.data(), cs.bytes.size(), nullptr, &shader)) == made);
  }
}

/* Atomics inside and past the end of a raw and a structured view of 16 of a buffer's 64 words. */
static void
test_atomic_bounds() {
  const char *T = "atomic_bounds";
  Ctx c;
  if (!create_device(c))
    return;
  const uint32_t raw = 1, structured = 0, word = 0x00004001;
  auto add = [&](uint32_t byte, uint32_t value) {
    return std::vector<uint32_t>{0x070000ad, 0x0011e000, raw, word, byte, word, value};
  };
  auto add_at = [&](uint32_t element, uint32_t value) {
    return std::vector<uint32_t>{0x0a0000ad, 0x0011e000, structured, 0x00004002, element, 0, 0, 0, word, value};
  };
  auto exchange = [&](uint32_t byte, uint32_t compared, uint32_t value) {
    return std::vector<uint32_t>{0x090000ac, 0x0011e000, raw, word, byte, word, compared, word, value};
  };
  EditedShader cs(dxbc_cs_main, sizeof(dxbc_cs_main));
  cs.program(tokens({
      {0x0400009e, 0x0011e000, structured, 4},
      {0x0300009d, 0x0011e000, raw},
      {0x02000068, 1},
      {0x0400009b, 1, 1, 1},
      add(2 * 4, 1), add(15 * 4, 2), add(16 * 4, 3), add(63 * 4, 4), add(0xfffffffc, 5),
      add_at(2, 1), add_at(15, 2), add_at(16, 3), add_at(63, 4), add_at(0x40000010, 5),
      exchange(3 * 4, 103, 7), exchange(17 * 4, 117, 7),
      /* imm_atomic_iadd r0.x, u1, l(20 * 4), l(1); atomic_iadd u1, l(4 * 4), r0.x */
      {0x090000b4, 0x00100012, 0, 0x0011e000, raw, word, 20 * 4, word, 1},
      {0x070000ad, 0x0011e000, raw, word, 4 * 4, 0x0010000a, 0},
      kReturn,
  }));
  Com<ID3D11ComputeShader> shader;
  CHECK_HR(T, c.device->CreateComputeShader(cs.bytes.data(), cs.bytes.size(), nullptr, &shader));
  std::vector<uint32_t> words(64);
  for (uint32_t i = 0; i < 64; i++)
    words[i] = 100 + i;
  D3D11_SUBRESOURCE_DATA init = {words.data(), 0, 0};
  Com<ID3D11Buffer> buffers[2];
  Com<ID3D11UnorderedAccessView> views[2];
  for (uint32_t i : {structured, raw}) {
    D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                            UINT(i == raw ? D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS
                                          : D3D11_RESOURCE_MISC_BUFFER_STRUCTURED),
                            4};
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = i == raw ? DXGI_FORMAT_R32_TYPELESS : DXGI_FORMAT_UNKNOWN;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer = {0, 16, UINT(i == raw ? D3D11_BUFFER_UAV_FLAG_RAW : 0)};
    CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &buffers[i]));
    CHECK_HR(T, c.device->CreateUnorderedAccessView(buffers[i], &ud, &views[i]));
  }
  ID3D11UnorderedAccessView *bound[] = {views[0], views[1]};
  c.ctx->CSSetShader(shader, nullptr, 0);
  c.ctx->CSSetUnorderedAccessViews(0, 2, bound, nullptr);
  c.ctx->Dispatch(1, 1, 1);
  for (uint32_t i : {structured, raw}) {
    auto expected = words;
    expected[2] += 1;
    expected[15] += 2;
    if (i == raw)
      expected[3] = 7;
    auto got = readback_buffer(c, buffers[i]);
    CHECK(T, got.size() == 256, return);
    for (uint32_t w = 0; w < 64; w++) {
      const uint32_t value = ((uint32_t *)got.data())[w];
      CHECK(T, value == expected[w],
            emit("[INFO] %s: %s word %u is %u, not %u", T, i == raw ? "raw" : "structured", w, value, expected[w]));
    }
  }
}

/* Level 0 of a 3D texture of 4-byte texels, through a STAGING twin, with rows and planes packed. */
static std::vector<uint32_t>
readback_tex3d(Ctx &c, ID3D11Texture3D *tex) {
  D3D11_TEXTURE3D_DESC desc;
  tex->GetDesc(&desc);
  desc.Usage = D3D11_USAGE_STAGING;
  desc.BindFlags = 0;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  desc.MiscFlags = 0;
  Com<ID3D11Texture3D> staging;
  if (FAILED(c.device->CreateTexture3D(&desc, nullptr, &staging)))
    return {};
  c.ctx->CopyResource(staging, tex);
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)))
    return {};
  std::vector<uint32_t> out(desc.Width * desc.Height * desc.Depth);
  for (UINT z = 0; z < desc.Depth; z++)
    for (UINT y = 0; y < desc.Height; y++)
      memcpy(&out[(z * desc.Height + y) * desc.Width], (uint8_t *)map.pData + z * map.DepthPitch + y * map.RowPitch,
             desc.Width * 4);
  c.ctx->Unmap(staging, 0);
  return out;
}

/* A UAV and a render target of a 3D texture's planes from any first one: the shader sees planes 0 to WSize - 1 from
 * FirstWSlice and none past them, and clears and draws reach those planes only. */
static void
test_volume_planes() {
  const char *T = "volume_planes";
  Ctx c;
  if (!create_device(c))
    return;
  const UINT W = 8, H = 4, D = 16, word = 0x00004001;
  struct Range {
    UINT first, size, count;
  } ranges[] = {{1, ~0u, 15}, {0, ~0u, 16}, {5, 3, 3}, {15, 1, 1}, {4, 12, 12}, {3, 1, 1}};

  auto compute = [&](std::vector<uint32_t> body, ID3D11ComputeShader **shader) {
    EditedShader cs(dxbc_cs_main, sizeof(dxbc_cs_main));
    cs.program(tokens({
        {0x0400289c, 0x0011e000, 0, 0x00004444}, /* dcl_uav_typed_texture3d (uint,uint,uint,uint) u0 */
        {0x0300009d, 0x0011e000, 1},             /* dcl_uav_raw u1 */
        {0x0200005f, 0x00020072},                /* dcl_input vThreadID.xyz */
        {0x02000068, 3},
        {0x0400009b, W, H, D},
        /* r1.x = 4 * (32 * z + 8 * y + x) */
        {0x06000029, 0x00100012, 1, 0x0002002a, word, 5},
        {0x08000023, 0x00100012, 1, 0x0002001a, word, 8, 0x0010000a, 1},
        {0x0600001e, 0x00100012, 1, 0x0010000a, 1, 0x0002000a},
        {0x07000029, 0x00100012, 1, 0x0010000a, 1, word, 2},
        body,
        /* resinfo_uint r2.xyzw, l(0), u0.xyzw; store_raw u1.xyzw, l(2048), r2.xyzw */
        {0x0700103d, 0x001000f2, 2, word, 0, 0x0011ee46, 0},
        {0x070000a6, 0x0011e0f2, 1, word, 2048, 0x00100e46, 2},
        kReturn,
    }));
    return c.device->CreateComputeShader(cs.bytes.data(), cs.bytes.size(), nullptr, shader);
  };
  /* ld_uav_typed r0.xyzw, vThreadID.xyzx, u0.xyzw; store_raw u1.x, r1.x, r0.x;
   * iadd r0.x, r0.x, l(0x10000); store_uav_typed u0.xyzw, vThreadID.xyzx, r0.xxxx */
  Com<ID3D11ComputeShader> load_store, atomic;
  CHECK_HR(T, compute({0x060000a3, 0x001000f2, 0, 0x00020246, 0x0011ee46, 0,
                       0x070000a6, 0x0011e012, 1, 0x0010000a, 1, 0x0010000a, 0,
                       0x0700001e, 0x00100012, 0, 0x0010000a, 0, word, 0x10000,
                       0x060000a4, 0x0011e0f2, 0, 0x00020246, 0x00100006, 0},
                      &load_store));
  /* imm_atomic_iadd r0.x, u0, vThreadID.xyzx, l(0x100); store_raw u1.x, r1.x, r0.x */
  CHECK_HR(T, compute({0x080000b4, 0x00100012, 0, 0x0011e000, 0, 0x00020246, word, 0x100,
                       0x070000a6, 0x0011e012, 1, 0x0010000a, 1, 0x0010000a, 0},
                      &atomic));

  std::vector<uint32_t> initial(W * H * D);
  for (UINT i = 0; i < initial.size(); i++)
    initial[i] = i + 1;
  for (auto &r : ranges) {
    D3D11_TEXTURE3D_DESC td = {W, H, D, 1, DXGI_FORMAT_R32_UINT, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {initial.data(), W * 4, W * H * 4};
    Com<ID3D11Texture3D> volume;
    CHECK_HR(T, c.device->CreateTexture3D(&td, &init, &volume));
    D3D11_BUFFER_DESC bd = {4096, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                            D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
    Com<ID3D11Buffer> out;
    CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &out));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
    ud.Texture3D = {0, r.first, r.size};
    Com<ID3D11UnorderedAccessView> uav, raw;
    CHECK_HR(T, c.device->CreateUnorderedAccessView(volume, &ud, &uav));
    ud.Format = DXGI_FORMAT_R32_TYPELESS;
    ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
    ud.Buffer = {0, 1024, D3D11_BUFFER_UAV_FLAG_RAW};
    CHECK_HR(T, c.device->CreateUnorderedAccessView(out, &ud, &raw));
    ID3D11UnorderedAccessView *bound[] = {uav, raw};
    c.ctx->CSSetUnorderedAccessViews(0, 2, bound, nullptr);

    const auto at = [&](UINT plane, UINT y, UINT x) { return (plane * H + y) * W + x; };
    const auto inside = [&](UINT plane) { return plane >= r.first && plane < r.first + r.count; };
    for (bool atomics : {false, true}) {
      c.ctx->CSSetShader(atomics ? atomic : load_store, nullptr, 0);
      c.ctx->Dispatch(1, 1, 1);
      auto texels = readback_tex3d(c, volume);
      auto bytes = readback_buffer(c, out);
      UINT wrong = texels.size() == initial.size() && bytes.size() == 4096 ? 0 : 1;
      for (UINT i = 0; !wrong && i < texels.size(); i++) {
        const uint32_t plane = i / (W * H), added = atomics ? 0x10100 : 0x10000;
        wrong += texels[i] != initial[i] + (inside(plane) ? added : 0);
      }
      const uint32_t *seen = (const uint32_t *)bytes.data();
      for (UINT z = 0; !wrong && z < D; z++)
        for (UINT y = 0; y < H; y++)
          for (UINT x = 0; x < W; x++) {
            const uint32_t before = initial[at(r.first + z, y, x)] + (atomics ? 0x10000 : 0);
            wrong += seen[at(z, y, x)] != (z < r.count ? before : 0);
          }
      const bool sized = !bytes.empty() && seen[512] == W && seen[513] == H && seen[514] == r.count;
      emit("[INFO] %s: planes %u+%d, %s: %u texels wrong, %u planes seen", T, r.first, (int)r.size,
           atomics ? "atomics" : "loads and stores", wrong, bytes.empty() ? 0 : seen[514]);
      CHECK(T, wrong == 0 && sized);
    }

    const UINT seven[4] = {7, 7, 7, 7};
    c.ctx->ClearUnorderedAccessViewUint(uav, seven);
    auto texels = readback_tex3d(c, volume);
    UINT wrong = texels.size() == initial.size() ? 0 : 1;
    for (UINT i = 0; !wrong && i < texels.size(); i++)
      wrong += texels[i] != (inside(i / (W * H)) ? 7 : initial[i]);
    emit("[INFO] %s: planes %u+%d cleared, %u texels wrong", T, r.first, (int)r.size, wrong);
    CHECK(T, wrong == 0);
    ID3D11UnorderedAccessView *none[2] = {};
    c.ctx->CSSetUnorderedAccessViews(0, 2, none, nullptr);
  }

  /* The vertex shader draws one triangle over the target into the layer of its instance, and the pixel shader
   * writes 100 and the layer it sees. */
  EditedShader vs(dxbc_vs_pass, sizeof(dxbc_vs_pass));
  vs.program(tokens({
      {0x04000060, 0x00101012, 0, 6},          /* dcl_input_sgv v0.x, vertex_id */
      {0x04000060, 0x00101012, 1, 8},          /* dcl_input_sgv v1.x, instance_id */
      {0x04000067, 0x001020f2, 0, 1},          /* dcl_output_siv o0.xyzw, position */
      {0x04000067, 0x00102012, 1, 4},          /* dcl_output_siv o1.x, rendertarget_array_index */
      {0x02000068, 1},
      {0x0a000020, 0x00100032, 0, 0x00101006, 0, 0x00004002, 1, 2, 0, 0},
      {0x0f000037, 0x00102032, 0, 0x00100046, 0, 0x00004002, 0x40400000, 0xc0400000, 0, 0, 0x00004002, 0xbf800000,
       0x3f800000, 0, 0},
      {0x08000036, 0x001020c2, 0, 0x00004002, 0, 0, 0, 0x3f800000},
      {0x05000036, 0x00102012, 1, 0x0010100a, 1},
      kReturn,
  }));
  EditedShader ps(dxbc_ps_color, sizeof(dxbc_ps_color));
  ps.program(tokens({
      {0x04000864, 0x00101012, 1, 4}, /* dcl_input_ps_siv constant v1.x, rendertarget_array_index */
      kDeclareColor,
      {0x02000068, 1},
      {0x05000056, 0x00100012, 0, 0x0010100a, 1},
      {0x0a000000, 0x001020f2, 0, 0x00100006, 0, 0x00004002, 0x42c80000, 0x42c80000, 0x42c80000, 0x42c80000},
      kReturn,
  }));
  Com<ID3D11VertexShader> layered_vs;
  Com<ID3D11PixelShader> layer_ps;
  CHECK_HR(T, c.device->CreateVertexShader(vs.bytes.data(), vs.bytes.size(), nullptr, &layered_vs));
  CHECK_HR(T, c.device->CreatePixelShader(ps.bytes.data(), ps.bytes.size(), nullptr, &layer_ps));

  D3D11_TEXTURE3D_DESC td = {W, H, D, 1, DXGI_FORMAT_R32_FLOAT, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0};
  Com<ID3D11Texture3D> target;
  CHECK_HR(T, c.device->CreateTexture3D(&td, nullptr, &target));
  D3D11_RENDER_TARGET_VIEW_DESC rd = {};
  rd.Format = DXGI_FORMAT_R32_FLOAT;
  rd.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
  rd.Texture3D = {0, 0, ~0u};
  Com<ID3D11RenderTargetView> whole;
  CHECK_HR(T, c.device->CreateRenderTargetView(target, &rd, &whole));
  const D3D11_VIEWPORT viewport = {0, 0, (float)W, (float)H, 0, 1};
  const float one[4] = {1, 1, 1, 1}, two[4] = {2, 2, 2, 2};
  for (auto &r : ranges) {
    rd.Texture3D = {0, r.first, r.size};
    Com<ID3D11RenderTargetView> rtv;
    CHECK_HR(T, c.device->CreateRenderTargetView(target, &rd, &rtv));
    for (bool draw : {false, true}) {
      c.ctx->ClearRenderTargetView(whole, one);
      c.ctx->ClearRenderTargetView(rtv, two);
      if (draw) {
        c.ctx->IASetInputLayout(nullptr);
        c.ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
        c.ctx->VSSetShader(layered_vs, nullptr, 0);
        c.ctx->PSSetShader(layer_ps, nullptr, 0);
        c.ctx->RSSetViewports(1, &viewport);
        c.ctx->OMSetRenderTargets(1, &rtv, nullptr);
        c.ctx->DrawInstanced(3, r.count, 0, 0);
        c.ctx->OMSetRenderTargets(0, nullptr, nullptr);
      }
      auto texels = readback_tex3d(c, target);
      UINT wrong = texels.size() == W * H * D ? 0 : 1;
      for (UINT i = 0; !wrong && i < texels.size(); i++) {
        const UINT plane = i / (W * H);
        const bool in = plane >= r.first && plane < r.first + r.count;
        const float expected = !in ? 1.0f : draw ? 100.0f + (plane - r.first) : 2.0f;
        float value;
        memcpy(&value, &texels[i], 4);
        wrong += value != expected;
      }
      emit("[INFO] %s: target planes %u+%d, %s: %u texels wrong", T, r.first, (int)r.size,
           draw ? "drawn" : "cleared", wrong);
      CHECK(T, wrong == 0);
    }
  }

  /* Ranges that leave the level are refused. */
  struct {
    UINT mip, first, size;
  } refused[] = {{0, 16, 1}, {0, 16, ~0u}, {0, 4, 13}, {0, 0, 0}, {1, 0, 1}, {32, 0, 1}};
  for (auto &v : refused) {
    D3D11_TEXTURE3D_DESC both = {W, H, D, 1, DXGI_FORMAT_R32_UINT, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_UNORDERED_ACCESS | D3D11_BIND_RENDER_TARGET, 0, 0};
    Com<ID3D11Texture3D> volume;
    CHECK_HR(T, c.device->CreateTexture3D(&both, nullptr, &volume));
    D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
    ud.Format = DXGI_FORMAT_R32_UINT;
    ud.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE3D;
    ud.Texture3D = {v.mip, v.first, v.size};
    D3D11_RENDER_TARGET_VIEW_DESC td3 = {};
    td3.Format = DXGI_FORMAT_R32_UINT;
    td3.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE3D;
    td3.Texture3D = {v.mip, v.first, v.size};
    Com<ID3D11UnorderedAccessView> uav;
    Com<ID3D11RenderTargetView> rtv;
    const HRESULT uav_hr = c.device->CreateUnorderedAccessView(volume, &ud, &uav);
    const HRESULT rtv_hr = c.device->CreateRenderTargetView(volume, &td3, &rtv);
    emit("[INFO] %s: level %u, planes %u+%d: 0x%08x, 0x%08x", T, v.mip, v.first, (int)v.size, (unsigned)uav_hr,
         (unsigned)rtv_hr);
    CHECK(T, FAILED(uav_hr) && !uav && FAILED(rtv_hr) && !rtv);
  }
}

/* NV12 as Media Foundation's decoder output takes it: a plane of luma bytes and one of chroma pairs at half its
 * width and height, made with initial data, written through a mapped STAGING texture, copied whole and in parts
 * between DEFAULT and STAGING ones, updated, and read, drawn to and written through views of one plane. */
static void
test_nv12_textures() {
  const char *T = "nv12_textures";
  Ctx c;
  if (!create_device(c))
    return;
  Com<ID3D11Device3> device3;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(ID3D11Device3), (void **)&device3));
  if (!device3)
    return;
  const UINT W = 16, H = 8, rows = H + H / 2, word = 0x00004001;

  UINT support = 0;
  CHECK_HR(T, c.device->CheckFormatSupport(DXGI_FORMAT_NV12, &support));
  const UINT wanted = D3D11_FORMAT_SUPPORT_TEXTURE2D | D3D11_FORMAT_SUPPORT_SHADER_LOAD |
                      D3D11_FORMAT_SUPPORT_SHADER_SAMPLE | D3D11_FORMAT_SUPPORT_RENDER_TARGET |
                      D3D11_FORMAT_SUPPORT_CPU_LOCKABLE;
  const UINT unwanted = D3D11_FORMAT_SUPPORT_BUFFER | D3D11_FORMAT_SUPPORT_TEXTURE1D | D3D11_FORMAT_SUPPORT_TEXTURE3D |
                        D3D11_FORMAT_SUPPORT_TEXTURECUBE | D3D11_FORMAT_SUPPORT_MIP |
                        D3D11_FORMAT_SUPPORT_DEPTH_STENCIL | D3D11_FORMAT_SUPPORT_MULTISAMPLE_RENDERTARGET |
                        D3D11_FORMAT_SUPPORT_DISPLAY;
  emit("[INFO] %s: format support 0x%08x", T, support);
  CHECK(T, (support & wanted) == wanted && !(support & unwanted));

  /* An image is W bytes a row: H rows of luma, then H / 2 rows of chroma pairs. */
  using Image = std::vector<uint8_t>;
  auto pattern = [&](UINT seed) {
    Image image(W * rows);
    for (UINT i = 0; i < image.size(); i++)
      image[i] = (uint8_t)(seed * 61 + i * 7 + 1);
    return image;
  };
  auto describe = [&](UINT slices, D3D11_USAGE usage, UINT bind) {
    D3D11_TEXTURE2D_DESC desc = {W, H, 1, slices, DXGI_FORMAT_NV12, {1, 0}, usage, bind, 0, 0};
    if (usage == D3D11_USAGE_STAGING)
      desc.CPUAccessFlags = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
    return desc;
  };
  const UINT bind = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET | D3D11_BIND_UNORDERED_ACCESS;

  Com<ID3D11Texture2D> reader;
  auto staging_desc = describe(1, D3D11_USAGE_STAGING, 0);
  CHECK_HR(T, c.device->CreateTexture2D(&staging_desc, nullptr, &reader));
  auto read_map = [&](ID3D11Texture2D *staging) {
    D3D11_MAPPED_SUBRESOURCE map = {};
    Image image;
    if (FAILED(c.ctx->Map(staging, 0, D3D11_MAP_READ, 0, &map)) || map.RowPitch < W)
      return image;
    image.resize(W * rows);
    for (UINT row = 0; row < rows; row++)
      memcpy(&image[row * W], (uint8_t *)map.pData + row * map.RowPitch, W);
    c.ctx->Unmap(staging, 0);
    return image;
  };
  auto read = [&](ID3D11Texture2D *texture, UINT slice) {
    c.ctx->CopySubresourceRegion(reader, 0, 0, 0, 0, texture, slice, nullptr);
    return read_map(reader);
  };
  auto same = [&](const char *what, const Image &seen, const Image &expected) {
    const bool sized = seen.size() == expected.size();
    UINT wrong = !sized;
    for (UINT i = 0; sized && i < seen.size(); i++)
      wrong += seen[i] != expected[i];
    emit("[INFO] %s: %s, %u bytes wrong", T, what, wrong);
    CHECK(T, wrong == 0);
  };
  /* Bytes of a region given in luma texels, in both planes. */
  auto region = [&](Image &to, UINT to_x, UINT to_y, const Image &from, UINT from_x, UINT from_y, UINT w, UINT h,
                    UINT from_pitch, UINT from_rows) {
    for (UINT plane = 0; plane < 2; plane++)
      for (UINT y = 0; y < h >> plane; y++)
        memcpy(&to[(H * plane + (to_y >> plane) + y) * W + to_x],
               &from[(from_rows * plane + (from_y >> plane) + y) * from_pitch + from_x], w);
  };

  Image model[2] = {pattern(1), pattern(2)};
  D3D11_SUBRESOURCE_DATA init[2];
  std::vector<uint8_t> padded[2];
  for (UINT slice = 0; slice < 2; slice++) {
    padded[slice].assign(32 * rows, 0xee);
    for (UINT row = 0; row < rows; row++)
      memcpy(&padded[slice][row * 32], &model[slice][row * W], W);
    init[slice] = {padded[slice].data(), 32, 0};
  }
  Com<ID3D11Texture2D> video;
  auto video_desc = describe(2, D3D11_USAGE_DEFAULT, bind);
  CHECK_HR(T, c.device->CreateTexture2D(&video_desc, init, &video));
  if (!video || !reader)
    return;
  D3D11_TEXTURE2D_DESC got;
  video->GetDesc(&got);
  CHECK(T, got.Format == DXGI_FORMAT_NV12 && got.Width == W && got.Height == H && got.ArraySize == 2);
  same("initial data, slice 0", read(video, 0), model[0]);
  same("initial data, slice 1", read(video, 1), model[1]);

  /* Written through a mapped STAGING texture, as Media Foundation does, then copied into slice 1. */
  Com<ID3D11Texture2D> upload, upload_copy;
  CHECK_HR(T, c.device->CreateTexture2D(&staging_desc, nullptr, &upload));
  CHECK_HR(T, c.device->CreateTexture2D(&staging_desc, nullptr, &upload_copy));
  D3D11_MAPPED_SUBRESOURCE map = {};
  CHECK_HR(T, c.ctx->Map(upload, 0, D3D11_MAP_READ_WRITE, 0, &map));
  model[1] = pattern(3);
  if (map.pData) {
    emit("[INFO] %s: mapped %u bytes a row, %u in all", T, map.RowPitch, map.DepthPitch);
    CHECK(T, map.RowPitch >= W && map.DepthPitch >= map.RowPitch * rows);
    for (UINT row = 0; row < rows; row++)
      memcpy((uint8_t *)map.pData + row * map.RowPitch, &model[1][row * W], W);
    c.ctx->Unmap(upload, 0);
  }
  c.ctx->CopySubresourceRegion(video, 1, 0, 0, 0, upload, 0, nullptr);
  same("written through a map", read(video, 1), model[1]);
  c.ctx->CopyResource(upload_copy, upload);
  same("staging copied to staging", read_map(upload_copy), model[1]);
  same("slice 0 kept", read(video, 0), model[0]);

  /* Copies between DEFAULT textures: whole, and a part of chroma pairs. An odd box or origin copies nothing. */
  Com<ID3D11Texture2D> whole, part;
  CHECK_HR(T, c.device->CreateTexture2D(&video_desc, nullptr, &whole));
  auto part_desc = describe(1, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE);
  CHECK_HR(T, c.device->CreateTexture2D(&part_desc, nullptr, &part));
  if (!whole || !part)
    return;
  c.ctx->CopyResource(whole, video);
  same("copied whole, slice 0", read(whole, 0), model[0]);
  same("copied whole, slice 1", read(whole, 1), model[1]);
  Image part_model(W * rows, 0);
  same("zeroed", read(part, 0), part_model);
  const D3D11_BOX box = {2, 2, 0, 10, 6, 1}, odd_box = {1, 2, 0, 9, 6, 1};
  c.ctx->CopySubresourceRegion(part, 0, 6, 2, 0, video, 1, &box);
  region(part_model, 6, 2, model[1], 2, 2, 8, 4, W, H);
  same("a part copied", read(part, 0), part_model);
  c.ctx->CopySubresourceRegion(part, 0, 0, 0, 0, video, 0, &odd_box);
  c.ctx->CopySubresourceRegion(part, 0, 1, 0, 0, video, 0, &box);
  same("odd boxes copy nothing", read(part, 0), part_model);

  /* Updates: the source holds the box's chroma rows after its luma rows, at its pitch. */
  Image source(20 * 6);
  for (UINT i = 0; i < source.size(); i++)
    source[i] = (uint8_t)(200 - i);
  const D3D11_BOX update_box = {4, 2, 0, 12, 6, 1};
  c.ctx->UpdateSubresource(video, 0, &update_box, source.data(), 20, 0);
  region(model[0], 4, 2, source, 0, 0, 8, 4, 20, 4);
  same("a part updated", read(video, 0), model[0]);
  c.ctx->UpdateSubresource(video, 0, &odd_box, source.data(), 20, 0);
  same("an odd box updates nothing", read(video, 0), model[0]);
  Image full = pattern(4);
  c.ctx->UpdateSubresource(upload_copy, 0, nullptr, full.data(), W, 0);
  same("a STAGING texture updated", read_map(upload_copy), full);

  /* Views of one plane: R8 for luma, R8G8 for chroma, chosen by format or by PlaneSlice. */
  D3D11_SHADER_RESOURCE_VIEW_DESC1 srv = {};
  srv.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  srv.Texture2D = {0, 1, 0};
  struct {
    DXGI_FORMAT format;
    UINT plane;
    bool made;
  } srvs[] = {
      {DXGI_FORMAT_R8_UNORM, 0, true},     {DXGI_FORMAT_R8_UINT, 0, true},      {DXGI_FORMAT_R8G8_UNORM, 1, true},
      {DXGI_FORMAT_R8G8_UINT, 0, true},    {DXGI_FORMAT_R8_UNORM, 1, false},    {DXGI_FORMAT_R8G8_UNORM, 2, false},
      {DXGI_FORMAT_NV12, 0, false},        {DXGI_FORMAT_R16_UNORM, 0, false},   {DXGI_FORMAT_R8G8B8A8_UNORM, 0, false},
  };
  for (auto &v : srvs) {
    srv.Format = v.format;
    srv.Texture2D.PlaneSlice = v.plane;
    Com<ID3D11ShaderResourceView1> view;
    const HRESULT hr = device3->CreateShaderResourceView1(video, &srv, &view);
    emit("[INFO] %s: view of format %u, plane %u: 0x%08x", T, v.format, v.plane, (unsigned)hr);
    CHECK(T, SUCCEEDED(hr) == v.made && !!view == v.made);
  }
  Com<ID3D11ShaderResourceView> no_desc;
  CHECK(T, FAILED(c.device->CreateShaderResourceView(video, nullptr, &no_desc)) && !no_desc);
  {
    D3D11_TEXTURE2D_DESC plain = {W, H, 1, 1, DXGI_FORMAT_R8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                  D3D11_BIND_SHADER_RESOURCE, 0, 0};
    Com<ID3D11Texture2D> r8;
    CHECK_HR(T, c.device->CreateTexture2D(&plain, nullptr, &r8));
    srv.Format = DXGI_FORMAT_R8_UNORM;
    srv.Texture2D.PlaneSlice = 1;
    Com<ID3D11ShaderResourceView1> view;
    CHECK(T, r8 && FAILED(device3->CreateShaderResourceView1(r8, &srv, &view)) && !view);
  }

  /* A compute shader reads luma at (x, y) and chroma at (x / 2, y / 2) through R8_UINT and R8G8_UINT views. */
  EditedShader cs(dxbc_cs_main, sizeof(dxbc_cs_main));
  cs.program(tokens({
      {0x04001858, 0x00107000, 0, 0x00004444}, /* dcl_resource_texture2d (uint,uint,uint,uint) t0 */
      {0x04001858, 0x00107000, 1, 0x00004444}, /* dcl_resource_texture2d (uint,uint,uint,uint) t1 */
      {0x0300009d, 0x0011e000, 0},             /* dcl_uav_raw u0 */
      {0x0200005f, 0x00020032},                /* dcl_input vThreadID.xy */
      {0x02000068, 4},
      {0x0400009b, W, H, 1},
      {0x04000036, 0x00100032, 0, 0x00020046},                      /* mov r0.xy, vThreadID.xyxx */
      {0x08000036, 0x001000c2, 0, 0x00004002, 0, 0, 0, 0},          /* mov r0.zw, l(0) */
      {0x0700002d, 0x001000f2, 1, 0x00100e46, 0, 0x00107e46, 0},    /* ld r1, r0, t0 */
      {0x09000055, 0x00100032, 3, 0x00020046, 0x00004002, 1, 1, 0, 0}, /* ushr r3.xy, vThreadID.xyxx, l(1) */
      {0x08000036, 0x001000c2, 3, 0x00004002, 0, 0, 0, 0},          /* mov r3.zw, l(0) */
      {0x0700002d, 0x001000f2, 2, 0x00100e46, 3, 0x00107e46, 1},    /* ld r2, r3, t1 */
      {0x07000023, 0x00100012, 0, 0x0002001a, word, W, 0x0002000a}, /* imad r0.x, vThreadID.y, l(W), vThreadID.x */
      {0x07000029, 0x00100012, 0, 0x0010000a, 0, word, 4},          /* ishl r0.x, r0.x, l(4) */
      {0x05000036, 0x00100022, 1, 0x0010000a, 2},                   /* mov r1.y, r2.x */
      {0x05000036, 0x00100042, 1, 0x0010001a, 2},                   /* mov r1.z, r2.y */
      {0x05000036, 0x00100082, 1, word, 0x1234},                    /* mov r1.w, l(0x1234) */
      {0x070000a6, 0x0011e0f2, 0, 0x0010000a, 0, 0x00100e46, 1},    /* store_raw u0.xyzw, r0.x, r1 */
      kReturn,
  }));
  Com<ID3D11ComputeShader> planes_cs;
  CHECK_HR(T, c.device->CreateComputeShader(cs.bytes.data(), cs.bytes.size(), nullptr, &planes_cs));
  D3D11_BUFFER_DESC bd = {W * H * 16, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0,
                          D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
  Com<ID3D11Buffer> texels;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &texels));
  D3D11_SHADER_RESOURCE_VIEW_DESC luma_desc = {};
  luma_desc.Format = DXGI_FORMAT_R8_UINT;
  luma_desc.ViewDimension = D3D11_SRV_DIMENSION_TEXTURE2D;
  luma_desc.Texture2D = {0, 1};
  srv.Format = DXGI_FORMAT_R8G8_UINT;
  srv.Texture2D.PlaneSlice = 1;
  Com<ID3D11ShaderResourceView> luma_view;
  Com<ID3D11ShaderResourceView1> chroma_view;
  CHECK_HR(T, c.device->CreateShaderResourceView(video, &luma_desc, &luma_view));
  CHECK_HR(T, device3->CreateShaderResourceView1(video, &srv, &chroma_view));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer = {0, W * H * 4, D3D11_BUFFER_UAV_FLAG_RAW};
  Com<ID3D11UnorderedAccessView> texels_uav;
  CHECK_HR(T, c.device->CreateUnorderedAccessView(texels, &ud, &texels_uav));
  if (planes_cs && texels_uav && luma_view && chroma_view) {
    ID3D11ShaderResourceView *views[] = {luma_view, chroma_view};
    c.ctx->CSSetShader(planes_cs, nullptr, 0);
    c.ctx->CSSetShaderResources(0, 2, views);
    c.ctx->CSSetUnorderedAccessViews(0, 1, &texels_uav, nullptr);
    c.ctx->Dispatch(1, 1, 1);
    ID3D11ShaderResourceView *no_views[2] = {};
    c.ctx->CSSetShaderResources(0, 2, no_views);
    auto bytes = readback_buffer(c, texels);
    UINT wrong = bytes.size() == W * H * 16 ? 0 : 1;
    for (UINT y = 0; !wrong && y < H; y++)
      for (UINT x = 0; x < W; x++) {
        const uint32_t *seen = (const uint32_t *)&bytes[(y * W + x) * 16];
        const uint8_t *pair = &model[0][(H + y / 2) * W + x / 2 * 2];
        wrong += seen[0] != model[0][y * W + x] || seen[1] != pair[0] || seen[2] != pair[1] || seen[3] != 0x1234;
      }
    emit("[INFO] %s: planes read in a shader, %u texels wrong", T, wrong);
    CHECK(T, wrong == 0);
  }

  /* Drawn to and written through views of one plane of slice 1. */
  D3D11_RENDER_TARGET_VIEW_DESC1 rtv = {};
  rtv.Format = DXGI_FORMAT_R8_UNORM;
  rtv.ViewDimension = D3D11_RTV_DIMENSION_TEXTURE2DARRAY;
  rtv.Texture2DArray = {0, 1, 1, 0};
  Com<ID3D11RenderTargetView1> luma_target;
  CHECK_HR(T, device3->CreateRenderTargetView1(video, &rtv, &luma_target));
  D3D11_UNORDERED_ACCESS_VIEW_DESC1 uav = {};
  uav.Format = DXGI_FORMAT_R8G8_UINT;
  uav.ViewDimension = D3D11_UAV_DIMENSION_TEXTURE2DARRAY;
  uav.Texture2DArray = {0, 1, 1, 1};
  Com<ID3D11UnorderedAccessView1> chroma_uav;
  CHECK_HR(T, device3->CreateUnorderedAccessView1(video, &uav, &chroma_uav));
  rtv.Format = DXGI_FORMAT_R8G8_UNORM;
  rtv.Texture2DArray.PlaneSlice = 0;
  Com<ID3D11RenderTargetView1> chroma_target;
  CHECK_HR(T, device3->CreateRenderTargetView1(video, &rtv, &chroma_target));
  if (luma_target && chroma_uav) {
    const float luma[4] = {51 / 255.0f, 0, 0, 0};
    const UINT pair[4] = {7, 9, 0, 0};
    c.ctx->ClearRenderTargetView(luma_target, luma);
    c.ctx->ClearUnorderedAccessViewUint(chroma_uav, pair);
    for (UINT i = 0; i < W * rows; i++)
      model[1][i] = i < W * H ? 51 : i % 2 ? 9 : 7;
    same("a plane drawn to and one written", read(video, 1), model[1]);
    same("slice 0 kept", read(video, 0), model[0]);
  }
  Com<ID3D11DepthStencilView> dsv;
  CHECK(T, FAILED(c.device->CreateDepthStencilView(video, nullptr, &dsv)) && !dsv);

  /* What D3D11 refuses: odd sizes, levels, samples, bindings and uses NV12 has no meaning for. */
  struct {
    const char *what;
    D3D11_TEXTURE2D_DESC desc;
  } refused[] = {
      {"odd width", {W - 1, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0}},
      {"odd height", {W, H - 1, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0}},
      {"two levels", {W, H, 2, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0}},
      {"every level", {W, H, 0, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, 0}},
      {"4 samples", {W, H, 1, 1, DXGI_FORMAT_NV12, {4, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_RENDER_TARGET, 0, 0}},
      {"depth", {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_DEPTH_STENCIL, 0, 0}},
      {"vertices", {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0}},
      {"dynamic",
       {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE,
        D3D11_CPU_ACCESS_WRITE, 0}},
      {"cube", {W, W, 1, 6, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, D3D11_RESOURCE_MISC_TEXTURECUBE}},
      {"mipmaps made",
       {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_DEFAULT, bind, 0, D3D11_RESOURCE_MISC_GENERATE_MIPS}},
      {"bound STAGING",
       {W, H, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_STAGING, D3D11_BIND_SHADER_RESOURCE,
        D3D11_CPU_ACCESS_READ, 0}},
      {"odd STAGING", {W, H - 1, 1, 1, DXGI_FORMAT_NV12, {1, 0}, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0}},
  };
  for (auto &r : refused) {
    Com<ID3D11Texture2D> texture;
    const HRESULT hr = c.device->CreateTexture2D(&r.desc, nullptr, &texture);
    emit("[INFO] %s: %s: 0x%08x", T, r.what, (unsigned)hr);
    CHECK(T, FAILED(hr) && !texture);
  }
  D3D11_TEXTURE3D_DESC volume = {W, H, 2, 1, DXGI_FORMAT_NV12, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE, 0, 0};
  Com<ID3D11Texture3D> volume_texture;
  CHECK(T, FAILED(c.device->CreateTexture3D(&volume, nullptr, &volume_texture)) && !volume_texture);
}

/* Textures past D3D11's limits, or whose linear size doesn't fit 32 bits. */
static void
test_texture_limits() {
  const char *T = "texture_limits";
  Ctx c;
  if (!create_device(c))
    return;
  auto made_1d = [&](UINT width, UINT mips, UINT array, D3D11_USAGE usage) {
    D3D11_TEXTURE1D_DESC desc = {width, mips, array, DXGI_FORMAT_R8_UNORM, usage, 0, 0, 0};
    desc.BindFlags = usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ
                          : usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    Com<ID3D11Texture1D> texture;
    return SUCCEEDED(c.device->CreateTexture1D(&desc, nullptr, &texture)) && texture;
  };
  auto made_2d = [&](UINT width, UINT height, UINT mips, UINT array, DXGI_FORMAT format, D3D11_USAGE usage, UINT misc) {
    D3D11_TEXTURE2D_DESC desc = {width, height, mips, array, format, {1, 0}, usage, 0, 0, misc};
    desc.BindFlags = usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ
                          : usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    Com<ID3D11Texture2D> texture;
    return SUCCEEDED(c.device->CreateTexture2D(&desc, nullptr, &texture)) && texture;
  };
  auto made_3d = [&](UINT width, UINT height, UINT depth, DXGI_FORMAT format, D3D11_USAGE usage) {
    D3D11_TEXTURE3D_DESC desc = {width, height, depth, 1, format, usage, 0, 0, 0};
    desc.BindFlags = usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ
                          : usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    Com<ID3D11Texture3D> texture;
    return SUCCEEDED(c.device->CreateTexture3D(&desc, nullptr, &texture)) && texture;
  };
  const auto rgba8 = DXGI_FORMAT_R8G8B8A8_UNORM, r8 = DXGI_FORMAT_R8_UNORM, rgba32 = DXGI_FORMAT_R32G32B32A32_FLOAT;
  const auto staging = D3D11_USAGE_STAGING, dynamic = D3D11_USAGE_DYNAMIC, dflt = D3D11_USAGE_DEFAULT;
  const UINT cube = D3D11_RESOURCE_MISC_TEXTURECUBE;

  CHECK(T, made_1d(16384, 1, 1, staging));
  CHECK(T, made_1d(16384, 15, 1, staging));
  CHECK(T, made_1d(16384, 1, 1, dynamic));
  CHECK(T, made_2d(16384, 1, 1, 1, rgba8, staging, 0));
  CHECK(T, made_2d(1, 16384, 1, 1, rgba8, staging, 0));
  CHECK(T, made_2d(16384, 1, 1, 1, rgba8, dynamic, 0));
  CHECK(T, made_2d(4, 4, 3, 1, rgba8, staging, 0));
  CHECK(T, made_2d(4, 4, 0, 1, rgba8, staging, 0));
  CHECK(T, made_2d(1, 1, 1, 2048, r8, staging, 0));
  CHECK(T, made_2d(8, 8, 1, 12, rgba8, dflt, cube));
  CHECK(T, made_3d(2048, 1, 1, r8, staging));
  CHECK(T, made_3d(1, 1, 2048, r8, dynamic));

  CHECK(T, !made_1d(16385, 1, 1, staging));
  CHECK(T, !made_1d(16384, 16, 1, staging));
  CHECK(T, !made_1d(16385, 1, 1, dynamic));
  CHECK(T, !made_2d(16385, 1, 1, 1, rgba8, staging, 0));
  CHECK(T, !made_2d(1, 16385, 1, 1, rgba8, staging, 0));
  CHECK(T, !made_2d(16385, 1, 1, 1, rgba8, dynamic, 0));
  CHECK(T, !made_2d(4, 4, 4, 1, rgba8, staging, 0));
  CHECK(T, !made_2d(1, 1, 1, 2049, r8, staging, 0));
  CHECK(T, !made_2d(8, 4, 1, 6, rgba8, dflt, cube));
  CHECK(T, !made_2d(8, 8, 1, 7, rgba8, dflt, cube));
  CHECK(T, !made_3d(2049, 1, 1, r8, staging));
  CHECK(T, !made_3d(1, 1, 2049, r8, dynamic));
  // 65536 x 65537 x 4 and 2048 x 2048 x 65 x 16 are 256 KiB and 64 MiB in 32 bits.
  CHECK(T, !made_2d(65536, 65537, 1, 1, rgba8, staging, 0));
  CHECK(T, !made_3d(2048, 2048, 65, rgba32, staging));
  CHECK(T, !made_3d(2048, 2048, 65, rgba32, dynamic));
  // Each subresource fits and all of them don't. One that takes them reserves terabytes, so only after the rest.
  if (!g_fails) {
    CHECK(T, !made_2d(16384, 8192, 1, 2048, rgba8, staging, 0));
    CHECK(T, !made_2d(16384, 8192, 1, 2048, rgba8, dynamic, 0));
  }
}

/* Rows of initial data further apart than a row is long. */
static void
test_initial_row_pitch() {
  const char *T = "initial_row_pitch";
  Ctx c;
  if (!create_device(c))
    return;
  const UINT size = 16, pitch = 4 << 20;
  std::vector<uint8_t> source(size * (size_t)pitch, 0xee);
  std::vector<uint32_t> expected;
  for (UINT y = 0; y < size; y++)
    for (UINT x = 0; x < size; x++) {
      uint32_t texel = 0xff000000 | y << 8 | x;
      expected.push_back(texel);
      memcpy(&source[y * (size_t)pitch + x * 4], &texel, 4);
    }
  for (auto usage : {D3D11_USAGE_STAGING, D3D11_USAGE_DYNAMIC, D3D11_USAGE_DEFAULT}) {
    D3D11_TEXTURE2D_DESC desc = {size, size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, usage, 0, 0, 0};
    desc.BindFlags = usage == D3D11_USAGE_STAGING ? 0 : D3D11_BIND_SHADER_RESOURCE;
    desc.CPUAccessFlags = usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ
                          : usage == D3D11_USAGE_DYNAMIC ? D3D11_CPU_ACCESS_WRITE : 0;
    D3D11_SUBRESOURCE_DATA data = {source.data(), pitch, 0};
    Com<ID3D11Texture2D> texture;
    CHECK_HR(T, c.device->CreateTexture2D(&desc, &data, &texture));
    auto image = readback_tex2d(c, texture, 0, 4);
    CHECK(T, image.size() == expected.size() * 4 && !memcmp(image.data(), expected.data(), image.size()));
  }
  // A 1D texture has no pitch.
  D3D11_TEXTURE1D_DESC desc = {size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ, 0};
  D3D11_SUBRESOURCE_DATA data = {source.data(), 0, 0};
  Com<ID3D11Texture1D> row, dynamic;
  CHECK_HR(T, c.device->CreateTexture1D(&desc, &data, &row));
  desc.Usage = D3D11_USAGE_DYNAMIC;
  desc.BindFlags = D3D11_BIND_SHADER_RESOURCE;
  desc.CPUAccessFlags = D3D11_CPU_ACCESS_WRITE;
  CHECK_HR(T, c.device->CreateTexture1D(&desc, &data, &dynamic));
  for (int i = 0; i < 2; i++) {
    D3D11_MAPPED_SUBRESOURCE mapped;
    CHECK_HR(T, c.ctx->Map(row, 0, D3D11_MAP_READ, 0, &mapped));
    CHECK(T, !memcmp(mapped.pData, expected.data(), size * 4));
    c.ctx->Unmap(row, 0);
    c.ctx->CopyResource(row, dynamic);
  }
}

/* A texture made without data after one of its size was freed. Each is larger than any before it. */
static void
test_new_textures_zeroed() {
  const char *T = "new_textures_zeroed";
  Ctx c;
  if (!create_device(c))
    return;
  for (UINT size = 64; size <= 1024; size *= 2) {
    D3D11_TEXTURE2D_DESC desc = {size, size, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_SHADER_RESOURCE, 0, 0};
    std::vector<uint8_t> ones(size * size * 4, 0xff), zeros(size * size * 4, 0);
    D3D11_SUBRESOURCE_DATA data = {ones.data(), size * 4, 0};
    for (int i = 0; i < 8; i++) {
      Com<ID3D11Texture2D> filled;
      CHECK_HR(T, c.device->CreateTexture2D(&desc, &data, &filled));
      CHECK(T, readback_tex2d(c, filled, 0, 4) == ones);
    }
    Com<ID3D11Texture2D> fresh;
    CHECK_HR(T, c.device->CreateTexture2D(&desc, nullptr, &fresh));
    CHECK(T, readback_tex2d(c, fresh, 0, 4) == zeros);
  }
}

/* More textures at once than the initializer holds commands for. */
static void
test_many_initial_textures() {
  const char *T = "many_initial_textures";
  Ctx c;
  if (!create_device(c))
    return;
  D3D11_TEXTURE2D_DESC desc = {4, 4, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE, 0, 0};
  std::vector<Com<ID3D11Texture2D>> textures(20000);
  std::vector<uint32_t> texels(16);
  int wrong = 0;
  for (uint32_t i = 0; i < textures.size(); i++) {
    std::fill(texels.begin(), texels.end(), 0xff000000 | i);
    D3D11_SUBRESOURCE_DATA data = {texels.data(), 16, 0};
    if (FAILED(c.device->CreateTexture2D(&desc, &data, &textures[i])))
      wrong++;
  }
  for (uint32_t i = 0; i < textures.size(); i++) {
    std::fill(texels.begin(), texels.end(), 0xff000000 | i);
    auto image = readback_tex2d(c, textures[i], 0, 4);
    if (image.size() != 64 || memcmp(image.data(), texels.data(), 64))
      wrong++;
  }
  CHECK(T, wrong == 0, emit("[INFO] %s: %d textures without their data", T, wrong));
}

/* Updates of more than 4 GiB. */
static void
test_update_sizes() {
  const char *T = "update_sizes";
  Ctx c;
  if (!create_device(c))
    return;
  std::vector<uint8_t> row(16384 * 16, 0x3f);
  {
    // More than Metal can allocate.
    D3D11_TEXTURE3D_DESC desc = {2048, 2048, 2048, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_SHADER_RESOURCE, 0, 0};
    Com<ID3D11Texture3D> texture;
    if (SUCCEEDED(c.device->CreateTexture3D(&desc, nullptr, &texture)))
      c.ctx->UpdateSubresource(texture, 0, nullptr, row.data(), 0, 0);
  }
  if (getenv("DXMT_TEST_LARGE")) {
    // 4 GiB, 0 in 32 bits. Takes twice that.
    D3D11_TEXTURE2D_DESC desc = {16384, 16384, 1, 1, DXGI_FORMAT_R32G32B32A32_FLOAT, {1, 0}, D3D11_USAGE_DEFAULT,
                                 D3D11_BIND_SHADER_RESOURCE, 0, 0};
    Com<ID3D11Texture2D> texture;
    if (SUCCEEDED(c.device->CreateTexture2D(&desc, nullptr, &texture)))
      c.ctx->UpdateSubresource(texture, 0, nullptr, row.data(), 0, 0);
  }
  D3D11_TEXTURE2D_DESC desc = {16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_SHADER_RESOURCE, 0, 0};
  Com<ID3D11Texture2D> texture;
  CHECK_HR(T, c.device->CreateTexture2D(&desc, nullptr, &texture));
  c.ctx->UpdateSubresource(texture, 0, nullptr, row.data(), 64, 0);
  auto image = readback_tex2d(c, texture, 0, 4);
  CHECK(T, image.size() == 1024 && !memcmp(image.data(), row.data(), image.size()));
}

/* Registers past the last one between stages, and past the last render target. */
static void
test_signature_registers() {
  const char *T = "signature_registers";
  Ctx c;
  if (!create_device(c))
    return;
  struct {
    const char *name;
    std::vector<uint32_t> body;
    bool made;
  } pixel[] = {
      {"target_7", tokens({{0x03000065, 0x001020f2, 7}, kDeclareColor, kMoveColor, kReturn}), true},
      {"target_8", tokens({{0x03000065, 0x001020f2, 8}, kDeclareColor, kMoveColor, kReturn}), false},
      {"target_far", tokens({{0x03000065, 0x001020f2, 0x10000000}, kDeclareColor, kMoveColor, kReturn}), false},
      {"target_wraps", tokens({{0x03000065, 0x001020f2, ~0u}, kDeclareColor, kMoveColor, kReturn}), false},
      {"target_indexed", tokens({{0x04000065, 0x005020f2, 0, 0x0010000a, 0}, kDeclareColor, kMoveColor, kReturn}), false},
      {"target_no_index", tokens({{0x02000065, 0x000020f2}, kDeclareColor, kMoveColor, kReturn}), false},
      {"input_31", tokens({{0x03001062, 0x001010f2, 31}, kDeclareColor, kMoveColor, kReturn}), true},
      {"input_32", tokens({{0x03001062, 0x001010f2, 32}, kDeclareColor, kMoveColor, kReturn}), false},
      {"depth", tokens({{0x02000065, 0x0000c001}, kDeclareColor, {0x04000036, 0x0000c001, 0x00004001, 0x3f000000},
                        kMoveColor, kReturn}), true},
      {"coverage", tokens({{0x02000065, 0x0000f000}, kDeclareColor, {0x04000036, 0x0000f001, 0x00004001, 1},
                           kMoveColor, kReturn}), true},
      {"stencil", tokens({{0x02000065, 0x00029001}, kDeclareColor, {0x04000036, 0x00029001, 0x00004001, 1},
                          kMoveColor, kReturn}), true},
  };
  for (auto &p : pixel) {
    auto shader = pixel_program({p.body});
    CHECK((std::string(T) + "." + p.name).c_str(), pixel_shader_made(c, shader) == p.made);
  }
  for (uint32_t reg : {31u, 32u, 0x10000000u, ~0u}) {
    Com<ID3D11VertexShader> in, out;
    auto input = EditedShader(dxbc_vs_pass, sizeof(dxbc_vs_pass)).declare({0x0300005f, 0x001010f2, reg});
    auto output = EditedShader(dxbc_vs_pass, sizeof(dxbc_vs_pass)).declare({0x03000065, 0x001020f2, reg});
    std::string name = std::string(T) + ".vertex_" + std::to_string(reg);
    CHECK(name.c_str(), SUCCEEDED(c.device->CreateVertexShader(input.bytes.data(), input.bytes.size(), nullptr, &in)) == (reg < 32));
    CHECK(name.c_str(), SUCCEEDED(c.device->CreateVertexShader(output.bytes.data(), output.bytes.size(), nullptr, &out)) == (reg < 32));
  }
  for (uint32_t reg : {31u, 32u, 0x10000000u, ~0u}) {
    EditedShader shader(dxbc_ps_color, sizeof(dxbc_ps_color));
    shader.at(shader.chunk_at(1) + 8 + 8 + 2 * 24 + 16) = reg; /* the last input's register */
    CHECK((std::string(T) + ".signature_" + std::to_string(reg)).c_str(), pixel_shader_made(c, shader) == (reg < 32 || reg == ~0u));
  }
}

/* A hull shader's thread counts and tessellation factor. */
static void
test_hull_limits() {
  const char *T = "hull_limits";
  alarm(30);
  Ctx c;
  if (!create_device(c))
    return;
  auto made = [&](std::vector<uint32_t> after_fork, float factor) {
    EditedShader shader(dxbc_hs_tri, sizeof(dxbc_hs_tri));
    size_t i = shader.chunk + 16;
    while (shader.at(i) != 0x01000073) { /* hs_fork_phase */
      if ((shader.at(i) & 0x7ff) == 0x98 && factor) /* dcl_hs_max_tessfactor */
        memcpy(&shader.at(i + 4), &factor, 4);
      i += (shader.at(i) >> 24 & 0x7f) * 4;
    }
    i += 4;
    uint32_t *first = &shader.at(shader.chunk + 16), *fork = &shader.at(i);
    uint32_t *end = fork + (shader.chunk + 8 + shader.at(shader.chunk + 4) - i) / 4;
    std::vector<uint32_t> before(first, fork), after(fork, end);
    if (!after_fork.empty() && after[0] == 0x02000099)
      after.erase(after.begin(), after.begin() + 2);
    shader.program(tokens({before, after_fork, after}));
    Com<ID3D11HullShader> hs;
    return SUCCEEDED(c.device->CreateHullShader(shader.bytes.data(), shader.bytes.size(), nullptr, &hs));
  };
  CHECK(T, made({}, 0));
  CHECK("hull_limits.forks_32", made({0x02000099, 32}, 0));
  CHECK("hull_limits.forks_33", !made({0x02000099, 33}, 0));
  CHECK("hull_limits.forks_wrap", !made({0x02000099, 0x80000001}, 0));
  CHECK("hull_limits.factor_64", made({}, 64));
  for (float factor : {0.5f, -1.0f, 1e30f, HUGE_VALF, NAN})
    CHECK("hull_limits.factor", made({}, factor));

  /* A tessellation factor declared before the phases, none of which has an output. */
  EditedShader shader(dxbc_hs_tri, sizeof(dxbc_hs_tri));
  size_t fork = shader.chunk + 16;
  while (shader.at(fork) != 0x01000073)
    fork += (shader.at(fork) >> 24 & 0x7f) * 4;
  const std::vector<uint32_t> before(&shader.at(shader.chunk + 16), &shader.at(fork));
  shader.program(tokens({before, {0x04000067, 0x00102012, 0, 13}, {0x01000073}, kReturn}));
  CHECK_HR(T, c.device->CreateHullShader(shader.bytes.data(), shader.bytes.size(), nullptr, &g_hs));
  CHECK_HR(T, c.device->CreateDomainShader(dxbc_ds_tri, sizeof(dxbc_ds_tri), nullptr, &g_ds));
  auto img = draw_and_read(
      c, 16, 16, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
      DXGI_FORMAT_R8G8B8A8_UNORM, bind_tessellation
  );
  CHECK("hull_limits.factor_outside_a_phase", img.size() == 16 * 16 * 4 && px_eq(img, 16, 8, 8, 0, 0, 0, 255, 1));
  g_hs.p->Release();
  g_ds.p->Release();
  g_hs.p = nullptr;
  g_ds.p = nullptr;
}

/* Ends the process at 2 GB, so a shader that takes memory without end fails its test and not the Mac. */
static void
cap_memory() {
  std::thread([] {
    for (;; usleep(2000)) {
      task_vm_info_data_t info;
      mach_msg_type_number_t count = TASK_VM_INFO_COUNT;
      if (task_info(mach_task_self(), TASK_VM_INFO, (task_info_t)&info, &count) == KERN_SUCCESS &&
          info.phys_footprint > 2ull << 30) {
        emit("[FAIL] the process took 2 GB");
        _exit(1);
      }
    }
  }).detach();
}

/* What a call writes to the log. */
template <typename Call>
static std::string
logged(Call call) {
  FILE *file = tmpfile();
  const int kept = dup(2);
  dup2(fileno(file), 2);
  call();
  fflush(stderr);
  dup2(kept, 2);
  close(kept);
  std::string text(lseek(fileno(file), 0, SEEK_END), 0);
  pread(fileno(file), text.data(), text.size(), 0);
  fclose(file);
  return text;
}

/* Registers, vertices and instances past D3D11's limits, each a count the converter goes by. */
static void
test_declared_counts() {
  const char *T = "declared_counts";
  cap_memory();
  alarm(60);
  Ctx c;
  if (!create_device(c))
    return;
  const EditedShader vs(dxbc_vs_pass, sizeof(dxbc_vs_pass)), gs(dxbc_gs_green, sizeof(dxbc_gs_green));
  auto draw = [&](const EditedShader &vertex, const EditedShader &geometry) {
    if (FAILED(c.device->CreateGeometryShader(geometry.bytes.data(), geometry.bytes.size(), nullptr, &g_gs)))
      return std::vector<uint8_t>{};
    auto img = draw_and_read(
        c, 16, 16, kQuadFull, 6, vertex.bytes.data(), vertex.bytes.size(), dxbc_ps_color, sizeof(dxbc_ps_color),
        DXGI_FORMAT_R8G8B8A8_UNORM, bind_gs
    );
    g_gs.p->Release();
    g_gs.p = nullptr;
    return img;
  };
  CHECK(T, draw(vs, gs).size() == 16 * 16 * 4);
  for (uint32_t type : {0x06u, 0x07u, 0x08u, 0xffu})
    for (uint32_t reg : {0x4e475349u, 0x100000u, 0x4000u, 1u}) {
      auto output = EditedShader(vs).declare({0x04000067, 0x001000f2 | type << 12, reg, 1});
      auto input = EditedShader(vs).declare({0x0300005f, 0x001010f2 & ~0xff000 | type << 12, reg});
      std::string name = std::string(T) + ".type_" + std::to_string(type) + "_" + std::to_string(reg);
      CHECK(name.c_str(), draw(output, gs).empty());
      CHECK(name.c_str(), draw(input, gs).empty());
    }

  auto geometry_made = [&](const EditedShader &shader) {
    Com<ID3D11GeometryShader> made;
    return SUCCEEDED(c.device->CreateGeometryShader(shader.bytes.data(), shader.bytes.size(), nullptr, &made));
  };
  auto geometry = [&](std::vector<uint32_t> declaration) { return geometry_made(EditedShader(gs).declare(declaration)); };
  for (auto [vertices, made] : {std::pair(1024u, true), {1025u, false}, {0x80000000u, false}, {~0u, false}})
    CHECK("declared_counts.vertices", geometry({0x0200005e, vertices}) == made);
  for (auto [instances, made] : {std::pair(1u, true), {32u, true}, {0u, false}, {33u, false}, {~0u, false}})
    CHECK("declared_counts.instances", geometry({0x020000ce, instances}) == made);

  /* The program up to its first instruction, with o2 declared 9 times, 60000 emit_stream m0, ret. */
  std::vector<uint32_t> emits;
  for (size_t i = gs.chunk + 16; (EditedShader(gs).at(i) & 0x7ff) != 0x36;) {
    const uint32_t length = EditedShader(gs).at(i) >> 24 & 0x7f;
    for (uint32_t j = 0; j < length; j++, i += 4)
      emits.push_back(EditedShader(gs).at(i));
  }
  for (uint32_t i = 0; i < 8; i++)
    emits.insert(emits.end(), {0x03000065, 0x001020f2, 2});
  for (uint32_t i = 0; i < 60000; i++)
    emits.insert(emits.end(), {0x03000075, 0x00110000, 0});
  emits.push_back(0x0100003e);
  CHECK("declared_counts.emits_made", geometry_made(EditedShader(gs).program(emits)));
  auto img = draw(vs, EditedShader(gs).program(emits));
  CHECK("declared_counts.emits", img.size() == 16 * 16 * 4 && px_eq(img, 16, 8, 8, 0, 0, 0, 255, 1));

  const std::vector<uint32_t> temps = {0x02000068, 1}, use_x0 = {0x06000036, 0x00100012, 0, 0x0020300a, 0, 0};
  struct {
    const char *name;
    std::vector<uint32_t> declaration, body;
    bool made;
  } pixel[] = {
      {"temps_4096", {0x02000068, 4096}, {0x05000036, 0x001000f2, 4095, 0x00100e46, 4095}, true},
      {"temps_4097", {0x02000068, 4097}, {}, false},
      {"temps_wrap", {0x02000068, 0x40000001}, {}, false},
      {"undeclared_temp", temps, {0x05000036, 0x001000f2, 4095, 0x00100e46, 0}, true},
      {"far_temp", temps, {0x05000036, 0x001000f2, 4096, 0x00100e46, 0}, false},
      {"last_temp", temps, {0x05000036, 0x001000f2, ~0u, 0x00100e46, 0}, false},
      {"indexable_4096", {0x02000068, 1, 0x04000069, 0, 4096, 4}, use_x0, true},
      {"indexable_4097", {0x02000068, 1, 0x04000069, 0, 4097, 4}, use_x0, false},
      {"indexable_wrap", {0x02000068, 1, 0x04000069, 0, 0x40000001, 4}, use_x0, false},
      /* mov r0.x, x0[r4096.x + 0].x */
      {"far_index", {0x02000068, 1, 0x04000069, 0, 4, 4},
       {0x08000036, 0x00100012, 0, 0x0620300a, 0, 0, 0x0010000a, 4096}, false},
  };
  for (auto &p : pixel) {
    auto shader = pixel_program({p.declaration, kDeclareColor, p.body, kMoveColor, kReturn});
    CHECK((std::string(T) + "." + p.name).c_str(), pixel_shader_made(c, shader) == p.made);
  }
  for (auto [count, made] : {std::pair(4000u, true), {5000u, false}}) {
    std::vector<uint32_t> body;
    for (uint32_t i = 0; i < count; i++)
      body.insert(body.end(), kDeclareColor.begin(), kDeclareColor.end());
    auto shader = pixel_program({body, kMoveColor, kReturn});
    CHECK("declared_counts.declarations", pixel_shader_made(c, shader) == made);
  }

  for (auto [count, made] : {std::pair(60000u, true), {70000u, false}}) {
    std::vector<uint32_t> body;
    for (uint32_t i = 0; i < count; i++)
      body.insert(body.end(), kMoveColor.begin(), kMoveColor.end());
    auto shader = pixel_program({kDeclareColor, body, kReturn});
    const std::string log = logged([&] { CHECK("declared_counts.instructions", pixel_shader_made(c, shader) == made); });
    CHECK("declared_counts.logged", (log.find("more than 65536 instructions") != log.npos) == !made);
    CHECK("declared_counts.logged_once", std::count(log.begin(), log.end(), '\n') == !made);
  }
  for (auto [declaration, why] : {std::pair(std::vector<uint32_t>{0x02000068, 4097}, "more than 4096 temporaries"),
                                  {{0x03000065, 0x001020f2, 8}, "a declared register past the last one"}}) {
    auto shader = pixel_program({declaration, kDeclareColor, kMoveColor, kReturn});
    const std::string log = logged([&] { CHECK("declared_counts.refused", !pixel_shader_made(c, shader)); });
    CHECK("declared_counts.reason", log.find(why) != log.npos, emit("%s", log.c_str()));
  }

  /* A hull shader without its input or its output control point count. */
  for (uint32_t left_out : {0u, 0x93u, 0x94u}) {
    EditedShader hull(dxbc_hs_tri, sizeof(dxbc_hs_tri));
    std::vector<uint32_t> program;
    for (size_t i = hull.chunk + 16, end = hull.chunk + 8 + hull.at(hull.chunk + 4); i < end;) {
      const uint32_t token = hull.at(i), length = std::max(token >> 24 & 0x7f, 1u);
      for (uint32_t j = 0; j < length; j++, i += 4)
        if ((token & 0x7ff) != left_out)
          program.push_back(hull.at(i));
    }
    hull.program(program);
    Com<ID3D11HullShader> made;
    HRESULT hr = c.device->CreateHullShader(hull.bytes.data(), hull.bytes.size(), nullptr, &made);
    CHECK("declared_counts.control_points", SUCCEEDED(hr) == !left_out);
  }
}

/* One context used from several threads, with protection never asked for. */
static void
test_context_threads() {
  const char *T = "context_threads";
  Ctx c;
  if (!create_device(c))
    return;
  D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DYNAMIC, D3D11_BIND_CONSTANT_BUFFER, D3D11_CPU_ACCESS_WRITE, 0, 0};
  Com<ID3D11Buffer> dynamic, from, to;
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &dynamic));
  bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &from));
  CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &to));
  D3D11_QUERY_DESC qd = {D3D11_QUERY_EVENT, 0};
  Com<ID3D11Query> event, occlusion;
  CHECK_HR(T, c.device->CreateQuery(&qd, &event));
  qd.Query = D3D11_QUERY_OCCLUSION;
  CHECK_HR(T, c.device->CreateQuery(&qd, &occlusion));

  std::atomic<int> bad{0};
  auto use = [&](ID3D11DeviceContext *ctx, bool deferred) {
    for (int i = 0; i < 2000; i++) {
      D3D11_MAPPED_SUBRESOURCE map = {};
      bad += FAILED(ctx->Map(dynamic, 0, D3D11_MAP_WRITE_DISCARD, 0, &map)) || !map.pData;
      ctx->Unmap(dynamic, 0);
      ctx->CSSetConstantBuffers(i & 7, 1, &dynamic);
      ctx->CopyResource(to, from);
      if (deferred) {
        if (i % 64 == 63) {
          Com<ID3D11CommandList> list;
          bad += FAILED(ctx->FinishCommandList(FALSE, &list));
        }
        continue;
      }
      ctx->Begin(occlusion);
      ctx->End(occlusion);
      ctx->End(event);
      // Another thread's Begin may have reopened it.
      UINT64 samples;
      BOOL done;
      ctx->GetData(occlusion, &samples, sizeof(samples), 0);
      ctx->GetData(event, &done, sizeof(done), 0);
      if (i % 64 == 63)
        ctx->Flush();
    }
  };
  Com<ID3D11DeviceContext> recorder;
  CHECK_HR(T, c.device->CreateDeferredContext(0, &recorder));
  for (ID3D11DeviceContext *ctx : {c.ctx.p, recorder.p}) {
    std::vector<std::thread> threads;
    for (int i = 0; i < 4; i++)
      threads.emplace_back(use, ctx, ctx == recorder.p);
    for (auto &thread : threads)
      thread.join();
  }
  CHECK(T, bad.load() == 0, emit("[INFO] %s: %d failed calls", T, bad.load()));
  auto img = draw_and_read(
      c, 16, 16, kQuadFull, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color)
  );
  CHECK(T, img.size() == 16 * 16 * 4);
}

/* Deferred contexts on their own threads that need variants of one pixel shader:
 * one draws with it alone, one behind a geometry shader, one behind a hull. */
static void
test_variant_threads() {
  const char *T = "variant_threads";
  Ctx c;
  if (!create_device(c))
    return;
  EditedShader coverage = pixel_program({kDeclareColor, {0x02000065, 0x0000f000}, {0x04000036, 0x0000f001, 0x00004001, 1},
                                         kMoveColor, kReturn});
  std::atomic<int> bad{0}, ready{0};
  auto record = [&](uint32_t thread) {
    Com<ID3D11DeviceContext> ctx;
    Com<ID3D11CommandList> list;
    Com<ID3D11VertexShader> vs;
    Com<ID3D11PixelShader> ps;
    Com<ID3D11GeometryShader> gs;
    Com<ID3D11HullShader> hs;
    Com<ID3D11DomainShader> ds;
    Com<ID3D11InputLayout> layout;
    Com<ID3D11Texture2D> rt;
    Com<ID3D11RenderTargetView> rtv;
    D3D11_TEXTURE2D_DESC td = {16, 16, 1, 1, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET, 0, 0};
    if (FAILED(c.device->CreateDeferredContext(0, &ctx)) ||
        FAILED(c.device->CreateVertexShader(dxbc_vs_pass, sizeof(dxbc_vs_pass), nullptr, &vs)) ||
        FAILED(c.device->CreateInputLayout(kLayout, 3, dxbc_vs_pass, sizeof(dxbc_vs_pass), &layout)) ||
        FAILED(c.device->CreatePixelShader(coverage.bytes.data(), coverage.bytes.size(), nullptr, &ps)) ||
        FAILED(c.device->CreateGeometryShader(dxbc_gs_green, sizeof(dxbc_gs_green), nullptr, &gs)) ||
        FAILED(c.device->CreateHullShader(dxbc_hs_tri, sizeof(dxbc_hs_tri), nullptr, &hs)) ||
        FAILED(c.device->CreateDomainShader(dxbc_ds_tri, sizeof(dxbc_ds_tri), nullptr, &ds)) ||
        FAILED(c.device->CreateTexture2D(&td, nullptr, &rt)) ||
        FAILED(c.device->CreateRenderTargetView(rt, nullptr, &rtv))) {
      bad++;
      ready++;
      return;
    }
    D3D11_VIEWPORT vp = {0, 0, 16, 16, 0, 1};
    ctx->RSSetViewports(1, &vp);
    ctx->OMSetRenderTargets(1, &rtv, nullptr);
    ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_TRIANGLELIST);
    ctx->IASetInputLayout(layout);
    ctx->VSSetShader(vs, nullptr, 0);
    ctx->PSSetShader(ps, nullptr, 0);
    if (thread == 1)
      ctx->GSSetShader(gs, nullptr, 0);
    if (thread == 2) {
      ctx->HSSetShader(hs, nullptr, 0);
      ctx->DSSetShader(ds, nullptr, 0);
      ctx->IASetPrimitiveTopology(D3D11_PRIMITIVE_TOPOLOGY_3_CONTROL_POINT_PATCHLIST);
    }
    for (ready++; ready < 3;)
      std::this_thread::yield();
    for (uint32_t i = 0; i < 4096; i++) {
      ctx->OMSetBlendState(nullptr, nullptr, 0xff000000u | (i * 3 + thread));
      ctx->Draw(3, 0);
    }
    bad += FAILED(ctx->FinishCommandList(FALSE, &list));
  };
  std::vector<std::thread> threads;
  for (uint32_t i = 0; i < 3; i++)
    threads.emplace_back(record, i);
  for (auto &thread : threads)
    thread.join();
  CHECK(T, bad.load() == 0);
}

/* Draws of fewer vertices than a patch takes draw nothing, indirect ones too. A draw of no patches can hang the GPU. */
static void
test_short_patches() {
  const char *T = "short_patches";
  if (!getenv("DXMT_TEST_DRAW_SHORT_PATCHES")) {
    emit("[INFO] %s: left out, DXMT_TEST_DRAW_SHORT_PATCHES=1 runs it", T);
    return;
  }
  Ctx c;
  if (!create_device(c))
    return;
  const UINT W = 32, H = 32;
  CHECK_HR(T, c.device->CreateHullShader(dxbc_hs_tri, sizeof(dxbc_hs_tri), nullptr, &g_hs));
  CHECK_HR(T, c.device->CreateDomainShader(dxbc_ds_tri, sizeof(dxbc_ds_tri), nullptr, &g_ds));
  auto with_indices = [](Ctx &c, ID3D11DeviceContext *ctx) {
    bind_tessellation(c, ctx);
    const uint16_t indices[6] = {0, 1, 2, 0, 1, 2};
    D3D11_BUFFER_DESC bd = {sizeof(indices), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
    D3D11_SUBRESOURCE_DATA init = {indices, 0, 0};
    Com<ID3D11Buffer> ib;
    if (FAILED(c.device->CreateBuffer(&bd, &init, &ib)))
      return;
    ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
    for (UINT count = 0; count < 3; count++)
      ctx->DrawIndexed(count, 0, 0);
  };
  for (auto bind : {+bind_tessellation, +with_indices})
    for (UINT vertices : {1u, 2u, 3u})
      for (UINT instances : {0u, 2u}) {
        auto img = draw_and_read(c, W, H, kQuadLeft, vertices, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color,
                                 sizeof(dxbc_ps_color), DXGI_FORMAT_R8G8B8A8_UNORM, bind, nullptr, instances);
        UINT drawn = 0;
        for (size_t i = 0; i < img.size(); i += 4)
          drawn += img[i] || img[i + 1] || img[i + 2];
        CHECK(T, img.size() == W * H * 4 && (drawn != 0) == (vertices == 3));
      }
  static UINT count;
  static bool indexed;
  for (bool with_index : {false, true})
    for (UINT vertices : {0u, 1u, 2u, 3u}) {
      indexed = with_index;
      count = vertices;
      auto img = draw_and_read(
          c, W, H, kQuadLeft, 6, dxbc_vs_pass, sizeof(dxbc_vs_pass), dxbc_ps_color, sizeof(dxbc_ps_color),
          DXGI_FORMAT_R8G8B8A8_UNORM,
          [](Ctx &c, ID3D11DeviceContext *ctx) {
            bind_tessellation(c, ctx);
            const uint16_t indices[6] = {0, 1, 2, 0, 1, 2};
            const UINT arguments[5] = {count, 2, 0, 0, 0};
            D3D11_BUFFER_DESC bd = {sizeof(indices), D3D11_USAGE_IMMUTABLE, D3D11_BIND_INDEX_BUFFER, 0, 0, 0};
            D3D11_SUBRESOURCE_DATA init = {indices, 0, 0};
            Com<ID3D11Buffer> ib, args;
            if (FAILED(c.device->CreateBuffer(&bd, &init, &ib)))
              return;
            bd = {sizeof(arguments), D3D11_USAGE_DEFAULT, 0, 0, D3D11_RESOURCE_MISC_DRAWINDIRECT_ARGS, 0};
            init.pSysMem = arguments;
            if (FAILED(c.device->CreateBuffer(&bd, &init, &args)))
              return;
            ctx->IASetIndexBuffer(ib, DXGI_FORMAT_R16_UINT, 0);
            if (indexed)
              ctx->DrawIndexedInstancedIndirect(args, 0);
            else
              ctx->DrawInstancedIndirect(args, 0);
          },
          nullptr, 0, 0, 0
      );
      UINT drawn = 0;
      for (size_t i = 0; i < img.size(); i += 4)
        drawn += img[i] || img[i + 1] || img[i + 2];
      CHECK(T, img.size() == W * H * 4 && (drawn != 0) == (vertices == 3));
    }
  for (IUnknown **shader : {(IUnknown **)&g_hs.p, (IUnknown **)&g_ds.p}) {
    (*shader)->Release();
    *shader = nullptr;
  }
}

/* A command list finished with queries begun and not ended. */
static void
test_command_list_open_queries() {
  const char *T = "command_list_open_queries";
  Ctx c;
  if (!create_device(c))
    return;
  Com<ID3D11DeviceContext> recorder;
  CHECK_HR(T, c.device->CreateDeferredContext(0, &recorder));
  D3D11_QUERY_DESC qd = {D3D11_QUERY_OCCLUSION, 0};
  Com<ID3D11Query> queries[16];
  for (auto &query : queries) {
    CHECK_HR(T, c.device->CreateQuery(&qd, &query));
    recorder->Begin(query);
  }
  Com<ID3D11CommandList> list;
  CHECK_HR(T, recorder->FinishCommandList(FALSE, &list));
  c.ctx->ExecuteCommandList(list, FALSE);
  c.ctx->Flush();
  for (auto &query : queries) {
    UINT64 samples = 1;
    HRESULT hr;
    while ((hr = c.ctx->GetData(query, &samples, sizeof(samples), 0)) == S_FALSE)
      std::this_thread::yield();
    CHECK(T, hr == S_OK && samples == 0);
  }
}

/* A thread that ends inside Enter doesn't hold up the device's release. */
static void
test_enter_kept() {
  const char *T = "enter_kept";
  alarm(30);
  Sentinel sentinel;
  Ctx own;
  if (!create_watched_device(own, sentinel))
    return;
  std::thread([&] {
    Com<ID3D11Multithread> mt;
    own.device->QueryInterface(__uuidof(ID3D11Multithread), (void **)&mt);
    mt->Enter();
  }).join();
  drop_device(own);
  CHECK(T, !sentinel.device_alive());
}

/* Staging buffers written, copied and mapped again before the GPU is done, so
 * each map takes new memory while the encode thread still runs the last one. */
static void
test_staging_renames() {
  const char *T = "staging_renames";
  Ctx c;
  if (!create_device(c))
    return;
  const uint32_t kBuffers = 64, kMaps = 10;
  D3D11_BUFFER_DESC bd = {256, D3D11_USAGE_DEFAULT, D3D11_BIND_VERTEX_BUFFER, 0, 0, 0};
  Com<ID3D11Buffer> to[kBuffers], large[2];
  for (auto &buffer : to)
    CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
  bd.ByteWidth = 64 << 20;
  for (auto &buffer : large)
    CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
  bd = {256, D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_WRITE, 0, 0};
  uint32_t bad = 0;
  for (uint32_t round = 0; round < 300; round++) {
    Com<ID3D11Buffer> staging[kBuffers];
    for (auto &buffer : staging)
      CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
    for (int i = 0; i < 4; i++)
      c.ctx->CopyResource(large[i & 1], large[~i & 1]);
    for (uint32_t i = 0; i < kMaps; i++) {
      for (uint32_t b = 0; b < kBuffers; b++) {
        D3D11_MAPPED_SUBRESOURCE map = {};
        if (FAILED(c.ctx->Map(staging[b], 0, D3D11_MAP_WRITE, 0, &map))) {
          bad++;
          continue;
        }
        *(uint32_t *)map.pData = round + i * b;
        c.ctx->Unmap(staging[b], 0);
        c.ctx->CopyResource(to[b], staging[b]);
      }
      c.ctx->Flush();
    }
    if (round % 100 == 99) {
      for (uint32_t b = 0; b < kBuffers; b++) {
        auto bytes = readback_buffer(c, to[b]);
        bad += bytes.size() != 256 || *(uint32_t *)bytes.data() != round + (kMaps - 1) * b;
      }
    }
  }
  CHECK(T, bad == 0, emit("[INFO] %s: %u wrong", T, bad));
}

/* A fence wait after a dispatch that had no shader, then one that has. */
static void
test_wait_after_empty_dispatch() {
  const char *T = "wait_after_empty_dispatch";
  Ctx c;
  if (!create_device(c))
    return;
  Com<ID3D11Device5> dev5;
  Com<ID3D11DeviceContext4> ctx4;
  Com<ID3D11Fence> fence;
  CHECK_HR(T, c.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&dev5));
  CHECK_HR(T, c.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&ctx4));
  CHECK_HR(T, dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&fence));
  for (UINT64 value = 1; value <= 4; value++) {
    CHECK_HR(T, ctx4->Signal(fence, value));
    c.ctx->Dispatch(1, 1, 1);
    CHECK_HR(T, ctx4->Wait(fence, value));
    check_compute(c, T, dxbc_cs_main, sizeof(dxbc_cs_main), 0, 0);
  }
}

/* A dispatch whose shader takes more group memory than Metal has runs nothing,
 * also right after one that works. */
static void
test_failed_compute_pipeline() {
  const char *T = "failed_compute_pipeline";
  Ctx c;
  if (!create_device(c))
    return;
  Com<ID3D11ComputeShader> good, bad;
  CHECK_HR(T, c.device->CreateComputeShader(dxbc_cs_main, sizeof(dxbc_cs_main), nullptr, &good));
  auto made = [&](EditedShader &cs) {
    Com<ID3D11ComputeShader> shader;
    return SUCCEEDED(c.device->CreateComputeShader(cs.bytes.data(), cs.bytes.size(), nullptr, &shader));
  };
  for (uint32_t bytes : {32768u, 32772u, 6u, 0x80000000u})
    CHECK(T, made(EditedShader(dxbc_cs_main, sizeof(dxbc_cs_main)).declare({0x0400009f, 0x0011f000, 0, bytes})) ==
                 (bytes == 32768));
  for (uint32_t count : {2048u, 2049u, 0x10000001u})
    CHECK(T, made(EditedShader(dxbc_cs_main, sizeof(dxbc_cs_main)).declare({0x050000a0, 0x0011f000, 0, 16, count})) ==
                 (count == 2048));
  const uint32_t groups[][3] = {{1024, 1, 1}, {64, 4, 4}, {1025, 1, 1}, {64, 5, 4}, {0, 1, 1}, {65536, 65536, 1}};
  for (auto &group : groups) {
    EditedShader cs(dxbc_cs_main, sizeof(dxbc_cs_main));
    for (size_t i = cs.chunk + 16; i + 16 <= cs.chunk + 8 + cs.at(cs.chunk + 4); i += 4)
      if (cs.at(i) == 0x0400009b)
        memcpy(&cs.at(i + 4), group, 12);
    CHECK(T, made(cs) == (group[0] * group[1] * group[2] == 1024));
  }
  EditedShader groupless(dxbc_cs_main, sizeof(dxbc_cs_main));
  for (size_t i = groupless.chunk + 16; i + 16 <= groupless.chunk + 8 + groupless.at(groupless.chunk + 4); i += 4)
    if (groupless.at(i) == 0x0400009b)
      std::fill_n(&groupless.at(i), 4, 0x0100003a); /* nop */
  CHECK(T, !made(groupless));

  EditedShader big(dxbc_cs_main, sizeof(dxbc_cs_main));
  big.declare({0x0400009f, 0x0011f000, 0, 32768}).declare({0x0400009f, 0x0011f000, 1, 32768});
  const uint32_t *first = &big.at(big.chunk + 16), *end = first + (big.at(big.chunk + 4) - 8) / 4;
  std::vector<uint32_t> before(first, end - 1);
  /* atomic_iadd g0 and g1, at the first value the buffer at t0 gave */
  big.program(tokens({before, {0x070000ad, 0x0011f000, 0, 0x00004001, 0, 0x00004001, 1},
                      {0x070000ad, 0x0011f000, 1, 0x00004001, 0, 0x00004001, 1}, kReturn}));
  CHECK_HR(T, c.device->CreateComputeShader(big.bytes.data(), big.bytes.size(), nullptr, &bad));
  std::vector<uint32_t> input(256, 1);
  D3D11_BUFFER_DESC bd = {1024, D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0,
                          D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, 4};
  D3D11_SUBRESOURCE_DATA init = {input.data(), 0, 0};
  Com<ID3D11Buffer> from, to, counter;
  Com<ID3D11ShaderResourceView> srv;
  Com<ID3D11UnorderedAccessView> uavs[2];
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &from));
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &to));
  CHECK_HR(T, c.device->CreateShaderResourceView(from, nullptr, &srv));
  CHECK_HR(T, c.device->CreateUnorderedAccessView(to, nullptr, &uavs[0]));
  uint32_t zero = 0;
  init.pSysMem = &zero;
  bd = {4, D3D11_USAGE_DEFAULT, D3D11_BIND_UNORDERED_ACCESS, 0, D3D11_RESOURCE_MISC_BUFFER_ALLOW_RAW_VIEWS, 0};
  CHECK_HR(T, c.device->CreateBuffer(&bd, &init, &counter));
  D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
  ud.Format = DXGI_FORMAT_R32_TYPELESS;
  ud.ViewDimension = D3D11_UAV_DIMENSION_BUFFER;
  ud.Buffer = {0, 1, D3D11_BUFFER_UAV_FLAG_RAW};
  CHECK_HR(T, c.device->CreateUnorderedAccessView(counter, &ud, &uavs[1]));
  ID3D11UnorderedAccessView *views[2] = {uavs[0], uavs[1]};
  c.ctx->CSSetShaderResources(0, 1, &srv);
  c.ctx->CSSetUnorderedAccessViews(0, 2, views, nullptr);
  for (ID3D11ComputeShader *cs : {good.p, bad.p, good.p}) {
    c.ctx->CSSetShader(cs, nullptr, 0);
    c.ctx->Dispatch(4, 1, 1);
  }
  c.ctx->ClearState();
  auto bytes = readback_buffer(c, counter);
  const uint32_t sum = bytes.size() == 4 ? *(uint32_t *)bytes.data() : 0;
  CHECK(T, sum == 2 * (256 * 255 / 2), emit("[INFO] %s: counted %u", T, sum));
}

/* What CopySubresourceRegion changes of a zeroed texture, if anything. */
static bool
copy_changes(
    Ctx &c, const D3D11_TEXTURE2D_DESC &from, const D3D11_TEXTURE2D_DESC &to, const D3D11_BOX *box = nullptr, UINT x = 0,
    UINT y = 0
) {
  std::vector<uint8_t> ones(64 * 64 * 16, 0x01), zeros(64 * 64 * 16);
  D3D11_SUBRESOURCE_DATA init = {ones.data(), 64 * 16, 0}, zero = {zeros.data(), 64 * 16, 0};
  auto filled = from, empty = to;
  filled.CPUAccessFlags = filled.Usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_WRITE : 0;
  empty.CPUAccessFlags = empty.Usage == D3D11_USAGE_STAGING ? D3D11_CPU_ACCESS_READ : 0;
  Com<ID3D11Texture2D> src, dst, read;
  if (FAILED(c.device->CreateTexture2D(&filled, &init, &src)) ||
      FAILED(c.device->CreateTexture2D(&empty, empty.Usage == D3D11_USAGE_STAGING ? &zero : nullptr, &dst))) {
    emit("[FAIL] copy_changes: no texture of format %u or %u", from.Format, to.Format);
    g_fails++;
    return false;
  }
  c.ctx->CopySubresourceRegion(dst, 0, x, y, 0, src, 0, box);
  if (to.Usage != D3D11_USAGE_STAGING) {
    empty.Usage = D3D11_USAGE_STAGING;
    empty.BindFlags = 0;
    empty.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
    if (FAILED(c.device->CreateTexture2D(&empty, &zero, &read)))
      return false;
    c.ctx->CopyResource(read, dst);
  } else {
    read.p = dst.p;
    read->AddRef();
  }
  D3D11_MAPPED_SUBRESOURCE map = {};
  if (FAILED(c.ctx->Map(read, 0, D3D11_MAP_READ, 0, &map)))
    return false;
  bool changed = false;
  for (uint32_t i = 0; i < map.DepthPitch; i++)
    changed |= ((uint8_t *)map.pData)[i] != 0;
  c.ctx->Unmap(read, 0);
  return changed;
}

/* The table of "Format Conversion Using Direct3D 10.1", Microsoft's block
 * compression guide: these formats take each other's bytes as they are. */
struct ConvertedPair {
  DXGI_FORMAT texels, other;
  UINT bytes, block;
};

static std::vector<ConvertedPair>
converted_pairs() {
  std::vector<ConvertedPair> pairs;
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
  return pairs;
}

static void
test_converted_copies() {
  const char *T = "converted_copies";
  Ctx c;
  if (!create_device(c))
    return;
  const UINT kMips = 3;
  std::vector<uint8_t> pattern(4 * 4 * 16), zeros(pattern.size());
  for (size_t i = 0; i < pattern.size(); i++)
    pattern[i] = uint8_t(i * 37 + 11);
  for (auto &pair : converted_pairs()) {
    /* 4x4, 2x2 and 1x1 texels or blocks */
    auto make = [&](bool texels, D3D11_USAGE usage, const std::vector<uint8_t> &bytes, ID3D11Texture2D **out) {
      const UINT size = texels ? 4 : 4 * pair.block;
      D3D11_TEXTURE2D_DESC td = {size, size, kMips, 1, texels ? pair.texels : pair.other, {1, 0}, usage, 0, 0, 0};
      if (usage == D3D11_USAGE_STAGING)
        td.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
      else
        td.BindFlags = D3D11_BIND_SHADER_RESOURCE;
      D3D11_SUBRESOURCE_DATA init[kMips];
      for (UINT mip = 0; mip < kMips; mip++)
        init[mip] = {bytes.data(), (4 >> mip) * pair.bytes, 0};
      return SUCCEEDED(c.device->CreateTexture2D(&td, init, out));
    };
    for (bool from_texels : {true, false}) {
      for (auto [from, to] : {std::pair(D3D11_USAGE_DEFAULT, D3D11_USAGE_DEFAULT),
                              std::pair(D3D11_USAGE_STAGING, D3D11_USAGE_DEFAULT),
                              std::pair(D3D11_USAGE_DEFAULT, D3D11_USAGE_STAGING)}) {
        for (bool whole : {true, false}) {
          Com<ID3D11Texture2D> src, dst, read;
          bool right = make(from_texels, from, pattern, &src) && make(!from_texels, to, zeros, &dst) &&
                       make(!from_texels, D3D11_USAGE_STAGING, zeros, &read);
          if (right && whole)
            c.ctx->CopyResource(dst, src);
          for (UINT mip = 0; right && !whole && mip < kMips; mip++)
            c.ctx->CopySubresourceRegion(dst, mip, 0, 0, 0, src, mip, nullptr);
          if (right)
            c.ctx->CopyResource(read, dst);
          for (UINT mip = 0; right && mip < kMips; mip++) {
            const UINT rows = 4 >> mip, length = rows * pair.bytes;
            D3D11_MAPPED_SUBRESOURCE map = {};
            if (FAILED(c.ctx->Map(read, mip, D3D11_MAP_READ, 0, &map))) {
              right = false;
              break;
            }
            for (UINT y = 0; y < rows; y++)
              right &= !memcmp((uint8_t *)map.pData + y * map.RowPitch, &pattern[y * length], length);
            c.ctx->Unmap(read, mip);
          }
          CHECK(T, right, emit("[INFO] %s: format %u to %u, usage %u to %u, %s", T, from_texels ? pair.texels : pair.other,
                               from_texels ? pair.other : pair.texels, from, to,
                               whole ? "CopyResource" : "CopySubresourceRegion"));
        }
      }
    }
  }
}

/* Copies between formats that aren't of one family, and of more blocks or
 * texels than the destination has, change nothing. */
static void
test_copy_formats() {
  const char *T = "copy_formats";
  Ctx c;
  if (!create_device(c))
    return;
  auto texture = [](DXGI_FORMAT format, D3D11_USAGE usage, UINT size = 16, UINT bind = D3D11_BIND_SHADER_RESOURCE) {
    return D3D11_TEXTURE2D_DESC{size, size, 1, 1, format, {1, 0}, usage, usage == D3D11_USAGE_STAGING ? 0 : bind, 0, 0};
  };
  struct {
    const char *name;
    DXGI_FORMAT from, to;
    bool copied;
  } formats[] = {
      {"rgba8_srgb", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R8G8B8A8_UNORM_SRGB, true},
      {"rgba8_uint", DXGI_FORMAT_R8G8B8A8_TYPELESS, DXGI_FORMAT_R8G8B8A8_UINT, true},
      {"r32_float_uint", DXGI_FORMAT_R32_FLOAT, DXGI_FORMAT_R32_UINT, true},
      {"bgra8_typeless", DXGI_FORMAT_B8G8R8A8_UNORM, DXGI_FORMAT_B8G8R8A8_TYPELESS, true},
      {"bc1_srgb", DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC1_UNORM_SRGB, true},
      {"bc7_typeless", DXGI_FORMAT_BC7_UNORM, DXGI_FORMAT_BC7_TYPELESS, true},
      {"rgba8_bgra8", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_B8G8R8A8_UNORM, false},
      {"rgba8_r32", DXGI_FORMAT_R8G8B8A8_UNORM, DXGI_FORMAT_R32_FLOAT, false},
      {"r8_rgba32", DXGI_FORMAT_R8_UNORM, DXGI_FORMAT_R32G32B32A32_FLOAT, false},
      {"rgba32_r8", DXGI_FORMAT_R32G32B32A32_FLOAT, DXGI_FORMAT_R8_UNORM, false},
      {"bc1_bc4", DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC4_UNORM, false},
      {"bc1_bc3", DXGI_FORMAT_BC1_UNORM, DXGI_FORMAT_BC3_UNORM, false},
  };
  for (auto &f : formats)
    for (auto [from, to, kinds] : {std::tuple(D3D11_USAGE_STAGING, D3D11_USAGE_STAGING, "staging_staging"),
                                   std::tuple(D3D11_USAGE_STAGING, D3D11_USAGE_DEFAULT, "staging_default"),
                                   std::tuple(D3D11_USAGE_DEFAULT, D3D11_USAGE_STAGING, "default_staging"),
                                   std::tuple(D3D11_USAGE_DEFAULT, D3D11_USAGE_DEFAULT, "default_default")})
      CHECK(
          (std::string(T) + "." + f.name + "." + kinds).c_str(),
          copy_changes(c, texture(f.from, from), texture(f.to, to)) == f.copied
      );

  const auto bc1 = texture(DXGI_FORMAT_BC1_UNORM, D3D11_USAGE_STAGING), bc1_gpu = texture(DXGI_FORMAT_BC1_UNORM, D3D11_USAGE_DEFAULT),
             bc3 = texture(DXGI_FORMAT_BC3_UNORM, D3D11_USAGE_DEFAULT);
  const D3D11_BOX blocks_4 = {0, 0, 0, 16, 16, 1}, blocks_2 = {0, 0, 0, 8, 8, 1}, off_block = {2, 0, 0, 6, 4, 1},
                  part_of_block = {0, 0, 0, 5, 4, 1}, texels_2 = {0, 0, 0, 2, 2, 1};
  for (auto usage : {D3D11_USAGE_STAGING, D3D11_USAGE_DEFAULT}) {
    const auto from = usage == D3D11_USAGE_STAGING ? bc1 : bc1_gpu;
    const auto rg32 = [&](UINT size, D3D11_USAGE to = D3D11_USAGE_DEFAULT) { return texture(DXGI_FORMAT_R32G32_UINT, to, size); };
    CHECK("copy_formats.blocks_to_texels", copy_changes(c, from, rg32(4)));
    CHECK("copy_formats.blocks_to_texels_at", copy_changes(c, from, rg32(4), &blocks_2, 2, 2));
    CHECK("copy_formats.blocks_past_texels", !copy_changes(c, from, rg32(2)));
    CHECK("copy_formats.blocks_past_texels_at", !copy_changes(c, from, rg32(4), &blocks_2, 3, 0));
    CHECK("copy_formats.blocks_past_texels_at", !copy_changes(c, from, rg32(4), &blocks_4, 0, 1));
    CHECK("copy_formats.blocks_off_block", !copy_changes(c, from, rg32(4), &off_block));
    CHECK("copy_formats.part_of_block", !copy_changes(c, from, rg32(4), &part_of_block));
    CHECK("copy_formats.blocks_of_other_size", !copy_changes(c, from, texture(DXGI_FORMAT_R32G32B32A32_UINT, D3D11_USAGE_DEFAULT, 4)));
    CHECK("copy_formats.texels_to_blocks", copy_changes(c, rg32(4, usage), bc1_gpu));
    CHECK("copy_formats.texels_to_blocks_at", copy_changes(c, rg32(4, usage), bc1_gpu, &texels_2, 8, 8));
    CHECK("copy_formats.texels_past_blocks", !copy_changes(c, rg32(5, usage), bc1_gpu));
    CHECK("copy_formats.texels_past_blocks_at", !copy_changes(c, rg32(4, usage), bc1_gpu, &texels_2, 12, 0));
    CHECK("copy_formats.texels_off_block", !copy_changes(c, rg32(4, usage), bc1_gpu, &texels_2, 2, 0));
    CHECK("copy_formats.texels_of_other_size", !copy_changes(c, rg32(4, usage), bc3));
  }

  for (auto [from, to] : {std::pair(DXGI_FORMAT_R24G8_TYPELESS, DXGI_FORMAT_R24G8_TYPELESS),
                          std::pair(DXGI_FORMAT_R32G8X24_TYPELESS, DXGI_FORMAT_R32G8X24_TYPELESS)}) {
    auto ds = [&](DXGI_FORMAT format, D3D11_USAGE usage, UINT size = 16) {
      return texture(format, usage, size, D3D11_BIND_DEPTH_STENCIL | D3D11_BIND_SHADER_RESOURCE);
    };
    const D3D11_BOX half = {0, 0, 0, 8, 16, 1};
    CHECK("copy_formats.depth_stencil", copy_changes(c, ds(from, D3D11_USAGE_STAGING), ds(to, D3D11_USAGE_DEFAULT)));
    CHECK("copy_formats.depth_stencil_smaller", !copy_changes(c, ds(from, D3D11_USAGE_STAGING, 8), ds(to, D3D11_USAGE_DEFAULT)));
    CHECK("copy_formats.depth_stencil_part", !copy_changes(c, ds(from, D3D11_USAGE_STAGING), ds(to, D3D11_USAGE_DEFAULT), &half));
  }
  CHECK("copy_formats.depth_from_color", !copy_changes(c, texture(DXGI_FORMAT_R32_UINT, D3D11_USAGE_STAGING), texture(DXGI_FORMAT_R24G8_TYPELESS, D3D11_USAGE_DEFAULT, 16, D3D11_BIND_DEPTH_STENCIL)));

  auto samples = texture(DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_DEFAULT, 16, D3D11_BIND_RENDER_TARGET);
  samples.SampleDesc.Count = 4;
  Com<ID3D11Texture2D> msaa, single;
  CHECK_HR(T, c.device->CreateTexture2D(&samples, nullptr, &msaa));
  samples.SampleDesc.Count = 1;
  CHECK_HR(T, c.device->CreateTexture2D(&samples, nullptr, &single));
  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(msaa, nullptr, &rtv));
  const float white[4] = {1, 1, 1, 1};
  c.ctx->ClearRenderTargetView(rtv, white);
  c.ctx->CopyResource(single, msaa);
  auto image = readback_tex2d(c, single, 0, 4);
  CHECK("copy_formats.samples", image.size() == 1024 && image[0] == 0);
}

static std::mutex g_shared_mutex;
static std::vector<uint64_t> g_shared_created, g_shared_released;
static bool g_shared_unmappable = false;

static int
create_shared_memory(uint64_t size) {
  std::lock_guard lock(g_shared_mutex);
  g_shared_created.push_back(size);
  if (g_shared_unmappable)
    return open("/dev/null", O_RDWR);
  char name[32];
  snprintf(name, sizeof(name), "/dxmt-test-%d-%zu", getpid(), g_shared_created.size());
  int fd = shm_open(name, O_CREAT | O_EXCL | O_RDWR, 0600);
  shm_unlink(name);
  return fd >= 0 && ftruncate(fd, size) == 0 ? fd : -1;
}

static void
release_shared_memory(uint64_t size) {
  std::lock_guard lock(g_shared_mutex);
  g_shared_released.push_back(size);
}

/* Shared textures on the embedder's memory: one release of its size for each
 * create, none for a texture opened from another. */
static void
test_shared_memory() {
  const char *T = "shared_memory";
  auto drop = [](auto &object) {
    object->Release();
    object.p = nullptr;
  };
  CHECK(T, dxmt_set_shared_memory(create_shared_memory, nullptr) == -1);
  CHECK(T, dxmt_set_shared_memory(nullptr, release_shared_memory) == -1);
  CHECK(T, dxmt_set_shared_memory(create_shared_memory, release_shared_memory) == 0);
  Ctx c;
  if (!create_device(c))
    return;
  auto desc = [](UINT width, UINT height) {
    return D3D11_TEXTURE2D_DESC{width, height, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                                D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED};
  };
  const auto small = desc(64, 32), large = desc(1000, 700);
  Com<ID3D11Texture2D> first, second, opened;
  CHECK_HR(T, c.device->CreateTexture2D(&small, nullptr, &first));
  CHECK_HR(T, c.device->CreateTexture2D(&large, nullptr, &second));
  CHECK(T, g_shared_created.size() == 2 && g_shared_released.empty(), return);
  const uint64_t first_size = g_shared_created[0], second_size = g_shared_created[1];
  CHECK(T, first_size >= 64 * 32 * 4 && first_size % getpagesize() == 0);
  CHECK(T, second_size >= 1000 * 700 * 4 && second_size % getpagesize() == 0);

  Com<IDXGIResource> resource;
  CHECK_HR(T, first->QueryInterface(__uuidof(IDXGIResource), (void **)&resource));
  HANDLE handle = nullptr;
  CHECK_HR(T, resource->GetSharedHandle(&handle));
  drop(resource);
  CHECK_HR(T, c.device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), (void **)&opened));
  CHECK(T, g_shared_created.size() == 2);

  Com<ID3D11RenderTargetView> rtv;
  CHECK_HR(T, c.device->CreateRenderTargetView(first, nullptr, &rtv));
  const float green[4] = {0, 1, 0, 1};
  c.ctx->ClearRenderTargetView(rtv, green);
  drop(rtv);
  drop(first);
  CHECK(T, g_shared_released == std::vector{first_size});
  auto image = readback_tex2d(c, opened, 0, 4);
  CHECK(T, image.size() == 64 * 32 * 4 && image[0] == 0 && image[1] == 0xff && image[3] == 0xff);
  CHECK(T, opened->Release() == 0);
  opened.p = nullptr;
  drop(second);
  CHECK(T, (g_shared_released == std::vector{first_size, second_size}));

  g_shared_unmappable = true;
  CHECK(T, FAILED(c.device->CreateTexture2D(&small, nullptr, &first)));
  CHECK(T, g_shared_created.size() == 3 && g_shared_released.size() == 3 && g_shared_released[2] == g_shared_created[2]);
  CHECK(T, dxmt_set_shared_memory(nullptr, nullptr) == 0);
  CHECK_HR(T, c.device->CreateTexture2D(&small, nullptr, &first));
  drop(first);
  CHECK(T, g_shared_created.size() == 3 && g_shared_released.size() == 3);
}

/* Two devices that share textures, as an app's own device and its compositor's do: the GPU runs their flushed work in
 * the order it was flushed. */
static void
test_shared_order() {
  const char *T = "shared_order";
  const UINT SIZE = 1024, CELL = 64, CELLS = (SIZE / CELL) * (SIZE / CELL);
  Ctx a, b;
  if (!create_device(a) || !create_device(b))
    return;
  D3D11_TEXTURE2D_DESC desc = {SIZE, SIZE, 1, 1, DXGI_FORMAT_B8G8R8A8_UNORM, {1, 0}, D3D11_USAGE_DEFAULT,
                               D3D11_BIND_RENDER_TARGET | D3D11_BIND_SHADER_RESOURCE, 0, D3D11_RESOURCE_MISC_SHARED};
  auto open_on_b = [&](ID3D11Texture2D *texture, ID3D11Texture2D **opened) {
    Com<IDXGIResource> resource;
    HANDLE handle = nullptr;
    HRESULT hr = texture->QueryInterface(__uuidof(IDXGIResource), (void **)&resource);
    if (SUCCEEDED(hr))
      hr = resource->GetSharedHandle(&handle);
    return FAILED(hr) ? hr : b.device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), (void **)opened);
  };

  /* b copies cells out of the scratch a just cleared, while a clears it again: each copy has the clear before it. */
  Com<ID3D11Texture2D> scratch, scratch_on_b, atlas;
  Com<ID3D11RenderTargetView> scratch_rtv;
  CHECK_HR(T, a.device->CreateTexture2D(&desc, nullptr, &scratch));
  CHECK_HR(T, a.device->CreateRenderTargetView(scratch, nullptr, &scratch_rtv));
  CHECK_HR(T, open_on_b(scratch, &scratch_on_b));
  auto private_desc = desc;
  private_desc.MiscFlags = 0;
  CHECK_HR(T, b.device->CreateTexture2D(&private_desc, nullptr, &atlas));
  auto cell_box = [&](UINT cell) {
    const UINT x = cell % (SIZE / CELL) * CELL, y = cell / (SIZE / CELL) * CELL;
    return D3D11_BOX{x, y, 0, x + CELL, y + CELL, 1};
  };
  for (UINT cell = 0; cell < CELLS; cell++) {
    const float value = cell / 255.f, color[4] = {value, value, value, value};
    a.ctx->ClearRenderTargetView(scratch_rtv, color);
    a.ctx->Flush();
    const auto box = cell_box(cell);
    b.ctx->CopySubresourceRegion(atlas, 0, box.left, box.top, 0, scratch_on_b, 0, &box);
    b.ctx->Flush();
  }
  auto image = readback_tex2d(b, atlas, 0, 4);
  CHECK(T, image.size() == SIZE * SIZE * 4, return);
  UINT wrong = 0;
  for (UINT cell = 0; cell < CELLS; cell++) {
    const auto box = cell_box(cell);
    for (UINT corner : {(box.top * SIZE + box.left) * 4, ((box.bottom - 1) * SIZE + box.right - 1) * 4})
      wrong += image[corner] != cell;
  }
  CHECK(T, wrong == 0, emit("[INFO] %s: %u of %u corners hold another clear", T, wrong, CELLS * 2));

  /* What b writes to a texture a just made stays, with and without initial data. */
  std::vector<uint8_t> initial(SIZE * SIZE * 4, 0x40);
  const D3D11_SUBRESOURCE_DATA data = {initial.data(), SIZE * 4, 0};
  for (const D3D11_SUBRESOURCE_DATA *first : {(const D3D11_SUBRESOURCE_DATA *)nullptr, &data}) {
    Com<ID3D11Texture2D> made, made_on_b;
    Com<ID3D11RenderTargetView> rtv;
    CHECK_HR(T, a.device->CreateTexture2D(&desc, first, &made));
    CHECK_HR(T, open_on_b(made, &made_on_b));
    auto fresh = readback_tex2d(b, made_on_b, 0, 4);
    CHECK(T, fresh.size() == initial.size() && fresh.front() == (first ? 0x40 : 0) && fresh.back() == fresh.front());
    CHECK_HR(T, b.device->CreateRenderTargetView(made_on_b, nullptr, &rtv));
    const float white[4] = {1, 1, 1, 1};
    b.ctx->ClearRenderTargetView(rtv, white);
    b.ctx->Flush();
    auto kept = readback_tex2d(a, made, 0, 4);
    CHECK(T, kept.size() == initial.size() && kept.front() == 0xff && kept.back() == 0xff);
  }

  /* b waits for a fence that a signals after more work on the shared texture. */
  Com<ID3D11Device5> device5;
  Com<ID3D11DeviceContext4> a4, b4;
  Com<ID3D11Fence> fence;
  CHECK_HR(T, a.device->QueryInterface(__uuidof(ID3D11Device5), (void **)&device5));
  CHECK_HR(T, a.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&a4));
  CHECK_HR(T, b.ctx->QueryInterface(__uuidof(ID3D11DeviceContext4), (void **)&b4));
  CHECK_HR(T, device5->CreateFence(0, D3D11_FENCE_FLAG_NONE, __uuidof(ID3D11Fence), (void **)&fence));
  const float dark[4] = {0.2f, 0.2f, 0.2f, 0.2f}, light[4] = {0.8f, 0.8f, 0.8f, 0.8f};
  a.ctx->ClearRenderTargetView(scratch_rtv, dark);
  a.ctx->Flush();
  const auto box = cell_box(0);
  CHECK_HR(T, b4->Wait(fence, 1));
  b.ctx->CopySubresourceRegion(atlas, 0, 0, 0, 0, scratch_on_b, 0, &box);
  b.ctx->Flush();
  a.ctx->ClearRenderTargetView(scratch_rtv, light);
  CHECK_HR(T, a4->Signal(fence, 1));
  const auto deadline = std::chrono::steady_clock::now() + std::chrono::seconds(10);
  while (fence->GetCompletedValue() < 1 && std::chrono::steady_clock::now() < deadline)
    usleep(1000);
  CHECK(T, fence->GetCompletedValue() == 1, fflush(nullptr); _exit(1));
  image = readback_tex2d(b, atlas, 0, 4);
  CHECK(T, image.size() == SIZE * SIZE * 4 && image[0] == 204, log_px(image, SIZE, 0, 0, "after the fence"));

  /* A device that goes with work just flushed holds up no other. */
  bool finished = true;
  for (UINT i = 0; i < 20 && finished; i++) {
    {
      Ctx gone;
      Com<ID3D11Texture2D> opened;
      Com<ID3D11RenderTargetView> rtv;
      Com<IDXGIResource> resource;
      HANDLE handle = nullptr;
      CHECK(T, create_device(gone), return);
      CHECK_HR(T, scratch->QueryInterface(__uuidof(IDXGIResource), (void **)&resource));
      CHECK_HR(T, resource->GetSharedHandle(&handle));
      CHECK_HR(T, gone.device->OpenSharedResource(handle, __uuidof(ID3D11Texture2D), (void **)&opened));
      CHECK_HR(T, gone.device->CreateRenderTargetView(opened, nullptr, &rtv));
      gone.ctx->ClearRenderTargetView(rtv, dark);
      gone.ctx->Flush();
      a.ctx->ClearRenderTargetView(scratch_rtv, light);
      a.ctx->Flush();
    }
    Com<ID3D11Query> done;
    const D3D11_QUERY_DESC query = {D3D11_QUERY_EVENT, 0};
    CHECK_HR(T, a.device->CreateQuery(&query, &done));
    a.ctx->ClearRenderTargetView(scratch_rtv, light);
    a.ctx->End(done);
    a.ctx->Flush();
    const auto limit = std::chrono::steady_clock::now() + std::chrono::seconds(10);
    BOOL value = FALSE;
    while (a.ctx->GetData(done, &value, sizeof(value), 0) != S_OK && std::chrono::steady_clock::now() < limit)
      usleep(1000);
    finished = value;
  }
  CHECK(T, finished, fflush(nullptr); _exit(1));
}

/* Map takes a staging texture's own subresources and refuses any other. */
static void
test_staging_subresources() {
  const char *T = "staging_subresources";
  Ctx c;
  CHECK(T, create_device(c), return);
  const UINT access = D3D11_CPU_ACCESS_READ | D3D11_CPU_ACCESS_WRITE;
  D3D11_TEXTURE1D_DESC line_desc = {8, 2, 2, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, access, 0};
  D3D11_TEXTURE2D_DESC plane_desc = {8, 8, 2, 2, DXGI_FORMAT_R8G8B8A8_UNORM, {1, 0}, D3D11_USAGE_STAGING, 0, access, 0};
  D3D11_TEXTURE3D_DESC volume_desc = {8, 8, 8, 4, DXGI_FORMAT_R8G8B8A8_UNORM, D3D11_USAGE_STAGING, 0, access, 0};
  Com<ID3D11Texture1D> line;
  Com<ID3D11Texture2D> plane;
  Com<ID3D11Texture3D> volume;
  CHECK_HR(T, c.device->CreateTexture1D(&line_desc, nullptr, &line));
  CHECK_HR(T, c.device->CreateTexture2D(&plane_desc, nullptr, &plane));
  CHECK_HR(T, c.device->CreateTexture3D(&volume_desc, nullptr, &volume));
  for (ID3D11Resource *texture : {(ID3D11Resource *)line, (ID3D11Resource *)plane, (ID3D11Resource *)volume}) {
    D3D11_MAPPED_SUBRESOURCE map = {};
    for (UINT subresource : {4u, 1000u, ~0u}) {
      CHECK(T, c.ctx->Map(texture, subresource, D3D11_MAP_READ, 0, &map) == E_INVALIDARG && !map.pData);
      c.ctx->Unmap(texture, subresource);
    }
    CHECK(T, c.ctx->Map(texture, 3, D3D11_MAP_READ, 0, &map) == S_OK && map.pData);
    c.ctx->Unmap(texture, 3);
  }
}

/* A structured buffer has a stride of 4 to 2048 bytes in steps of 4, and a view
 * without a description has as many elements as fit. */
static void
test_structured_strides() {
  const char *T = "structured_strides";
  Ctx c;
  CHECK(T, create_device(c), return);
  const struct {
    D3D11_USAGE usage;
    UINT bind, access;
  } kinds[] = {
      {D3D11_USAGE_DEFAULT, D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_UNORDERED_ACCESS, 0},
      {D3D11_USAGE_DYNAMIC, D3D11_BIND_SHADER_RESOURCE, D3D11_CPU_ACCESS_WRITE},
      {D3D11_USAGE_STAGING, 0, D3D11_CPU_ACCESS_READ},
  };
  for (auto &kind : kinds) {
    for (UINT stride : {0u, 2u, 6u, 2052u, 0x80000000u}) {
      D3D11_BUFFER_DESC bd = {4096, kind.usage, kind.bind, kind.access, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED, stride};
      Com<ID3D11Buffer> buffer;
      CHECK(T, c.device->CreateBuffer(&bd, nullptr, &buffer) == E_INVALIDARG && !buffer);
    }
    for (UINT stride : {4u, 12u, 2048u}) {
      D3D11_BUFFER_DESC bd = {stride * 2, kind.usage, kind.bind, kind.access, D3D11_RESOURCE_MISC_BUFFER_STRUCTURED,
                              stride};
      Com<ID3D11Buffer> buffer;
      CHECK_HR(T, c.device->CreateBuffer(&bd, nullptr, &buffer));
      if (kind.bind & D3D11_BIND_SHADER_RESOURCE) {
        Com<ID3D11ShaderResourceView> srv;
        CHECK_HR(T, c.device->CreateShaderResourceView(buffer, nullptr, &srv));
        D3D11_SHADER_RESOURCE_VIEW_DESC sd = {};
        srv->GetDesc(&sd);
        CHECK(T, sd.Buffer.NumElements == 2);
      }
      if (kind.bind & D3D11_BIND_UNORDERED_ACCESS) {
        Com<ID3D11UnorderedAccessView> uav;
        CHECK_HR(T, c.device->CreateUnorderedAccessView(buffer, nullptr, &uav));
        D3D11_UNORDERED_ACCESS_VIEW_DESC ud = {};
        uav->GetDesc(&ud);
        CHECK(T, ud.Buffer.NumElements == 2);
      }
    }
  }
}

/* What DXMT asks Wine's Mac driver for, which a process without Wine can have
 * too: a layer for this one window, which nothing shows. */
static const HWND kWindow = (HWND)0x1000;

extern "C" {
int32_t CFRunLoopRunInMode(const void *mode, double seconds, unsigned char after_one);
extern const void *const kCFRunLoopDefaultMode;

__attribute__((used, visibility("default"))) void *
get_win_data(void *hwnd) {
  static thread_local void *data[4];
  data[0] = data[3] = hwnd;
  return data;
}

__attribute__((used, visibility("default"))) void
release_win_data(void *) {}

__attribute__((used, visibility("default"))) void *
macdrv_view_create_metal_view(void *view, void *device) {
  if (view != kWindow)
    return nullptr;
  id layer = ((id(*)(Class, SEL))objc_msgSend)(objc_getClass("CAMetalLayer"), sel_registerName("new"));
  ((void (*)(id, SEL, void *))objc_msgSend)(layer, sel_registerName("setDevice:"), device);
  return layer;
}

__attribute__((used, visibility("default"))) void *
macdrv_view_get_metal_layer(void *view) {
  return view;
}

__attribute__((used, visibility("default"))) void
macdrv_view_release_metal_view(void *view) {
  ((void (*)(void *, SEL))objc_msgSend)(view, sel_registerName("release"));
}
}

/* A swap chain whose new size can't be made keeps the buffer it has, and one
 * that never had a buffer isn't made. */
static void
test_swap_chain_resize() {
  const char *T = "swap_chain_resize";
  Ctx c;
  CHECK(T, create_device(c), return);
  Com<IDXGIFactory2> factory;
  CHECK_HR(T, CreateDXGIFactory1(__uuidof(IDXGIFactory2), (void **)&factory));
  DXGI_SWAP_CHAIN_DESC1 desc = {};
  desc.Width = desc.Height = 64;
  desc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
  desc.SampleDesc.Count = 1;
  desc.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
  desc.BufferCount = 2;
  desc.SwapEffect = DXGI_SWAP_EFFECT_FLIP_DISCARD;
  Com<IDXGISwapChain1> chain, refused;
  desc.Width = 65536;
  CHECK(T, factory->CreateSwapChainForHwnd(c.device, kWindow, &desc, nullptr, nullptr, &refused) ==
                   DXGI_ERROR_INVALID_CALL && !refused);
  desc.Width = 64;
  CHECK_HR(T, factory->CreateSwapChainForHwnd(c.device, kWindow, &desc, nullptr, nullptr, &chain));

  const float green[4] = {0, 1, 0, 1};
  auto frame = [&](ID3D11DeviceContext *ctx, UINT &width, UINT &height) -> HRESULT {
    Com<ID3D11Texture2D> buffer;
    Com<ID3D11RenderTargetView> rtv;
    if (HRESULT hr = chain->GetBuffer(0, __uuidof(ID3D11Texture2D), (void **)&buffer); FAILED(hr))
      return hr;
    D3D11_TEXTURE2D_DESC td = {};
    buffer->GetDesc(&td);
    width = td.Width;
    height = td.Height;
    if (HRESULT hr = c.device->CreateRenderTargetView(buffer, nullptr, &rtv); FAILED(hr))
      return hr;
    ctx->ClearRenderTargetView(rtv, green);
    return chain->Present(0, 0);
  };
  UINT width = 0, height = 0;
  CHECK(T, frame(c.ctx, width, height) == S_OK && width == 64 && height == 64);
  CHECK(T, chain->ResizeBuffers(2, 65536, 32, DXGI_FORMAT_R10G10B10A2_UNORM, 0) == DXGI_ERROR_INVALID_CALL);
  DXGI_SWAP_CHAIN_DESC1 kept = {};
  CHECK_HR(T, chain->GetDesc1(&kept));
  CHECK(T, kept.Width == 64 && kept.Height == 64 && kept.Format == DXGI_FORMAT_R8G8B8A8_UNORM);
  CHECK(T, frame(c.ctx, width, height) == S_OK && width == 64 && height == 64);
  CHECK_HR(T, chain->ResizeBuffers(2, 128, 32, DXGI_FORMAT_UNKNOWN, 0));
  CHECK(T, frame(c.ctx, width, height) == S_OK && width == 128 && height == 32);

  std::atomic_uint frames = 0;
  std::atomic_bool done = false;
  UINT resizes = 0, failed = 0;
  std::thread presenting([&] {
    for (; frames < 200; frames++)
      failed += frame(c.ctx, width, height) != S_OK;
  });
  std::thread resizing([&] {
    const UINT widths[] = {64, 65536, 96, 128};
    for (; frames < 200 || resizes % 4; resizes++) {
      chain->ResizeBuffers(2, widths[resizes % 4], 64, DXGI_FORMAT_UNKNOWN, 0);
      std::this_thread::sleep_for(std::chrono::microseconds(100));
    }
    done = true;
  });
  /* The layer's size is set on the main thread. */
  while (!done)
    CFRunLoopRunInMode(kCFRunLoopDefaultMode, 0.01, false);
  presenting.join();
  resizing.join();
  emit("[INFO] %s: 200 frames beside %u resizes, %u failed", T, resizes, failed);
  CHECK(T, failed == 0);
  CHECK(T, frame(c.ctx, width, height) == S_OK && width == 128 && height == 64);
}

/* Each of these makes its own device and runs in a process of its own: a crash
 * is one failure and the suite goes on. */
struct IsolatedTest {
  const char *name;
  void (*run)();
};

static const IsolatedTest kIsolatedTests[] = {
    {"register_limits", test_register_limits},
    {"program_lengths", test_program_lengths},
    {"program_nesting", test_program_nesting},
    {"container_tables", test_container_tables},
    {"dxil_containers", test_dxil_containers},
    {"program_blocks", test_program_blocks},
    {"program_operands", test_program_operands},
    {"atomic_bounds", test_atomic_bounds},
    {"volume_planes", test_volume_planes},
    {"nv12_textures", test_nv12_textures},
    {"texture_limits", test_texture_limits},
    {"initial_row_pitch", test_initial_row_pitch},
    {"new_textures_zeroed", test_new_textures_zeroed},
    {"many_initial_textures", test_many_initial_textures},
    {"update_sizes", test_update_sizes},
    {"signature_registers", test_signature_registers},
    {"hull_limits", test_hull_limits},
    {"declared_counts", test_declared_counts},
    {"copy_formats", test_copy_formats},
    {"converted_copies", test_converted_copies},
    {"context_threads", test_context_threads},
    {"variant_threads", test_variant_threads},
    {"short_patches", test_short_patches},
    {"command_list_open_queries", test_command_list_open_queries},
    {"enter_kept", test_enter_kept},
    {"staging_renames", test_staging_renames},
    {"wait_after_empty_dispatch", test_wait_after_empty_dispatch},
    {"failed_compute_pipeline", test_failed_compute_pipeline},
    {"child_keeps_device", test_child_keeps_device},
    {"bound_frees_device", test_bound_frees_device},
    {"release_with_pending_work", test_release_with_pending_work},
    {"shared_memory", test_shared_memory},
    {"shared_order", test_shared_order},
    {"staging_subresources", test_staging_subresources},
    {"structured_strides", test_structured_strides},
    {"swap_chain_resize", test_swap_chain_resize},
};

static int
run_only(const char *name) {
  g_out = stdout;
  alarm(180);
  for (auto &test : kIsolatedTests)
    if (!strcmp(test.name, name))
      test.run();
  dprintf(3, "%d %d\n", g_passes, g_fails);
  return g_fails;
}

static void
run_isolated(const char *self, const IsolatedTest &test) {
#if TARGET_OS_OSX
  int counts[2], output[2];
  CHECK(test.name, pipe(counts) == 0 && pipe(output) == 0, return);
  for (int fd : {counts[0], output[0]})
    fcntl(fd, F_SETFD, FD_CLOEXEC);
  posix_spawn_file_actions_t actions;
  posix_spawn_file_actions_init(&actions);
  posix_spawn_file_actions_adddup2(&actions, output[1], 1);
  posix_spawn_file_actions_adddup2(&actions, counts[1], 3);
  char *argv[] = {(char *)self, (char *)"--only", (char *)test.name, nullptr};
  pid_t pid = -1;
  int spawned = posix_spawn(&pid, self, &actions, nullptr, argv, environ);
  posix_spawn_file_actions_destroy(&actions);
  close(counts[1]);
  close(output[1]);
  CHECK(test.name, spawned == 0, close(counts[0]); close(output[0]); return);

  FILE *lines = fdopen(output[0], "r");
  char line[1024];
  while (lines && fgets(line, sizeof(line), lines)) {
    line[strcspn(line, "\n")] = 0;
    emit("%s", line);
  }
  if (lines)
    fclose(lines);
  int status = 0, passes = 0, fails = 0;
  waitpid(pid, &status, 0);
  FILE *in = fdopen(counts[0], "r");
  bool reported = in && fscanf(in, "%d %d", &passes, &fails) == 2;
  if (in)
    fclose(in);
  g_passes += passes;
  g_fails += fails;
  if (!reported || !WIFEXITED(status)) {
    g_fails++;
    if (WIFSIGNALED(status))
      emit("[FAIL] %s: crashed with signal %d", test.name, WTERMSIG(status));
    else
      emit("[FAIL] %s: exited without its counts", test.name);
  }
#else
  test.run();
#endif
}

int
main(int argc, char **argv) {
  if (argc == 3 && !strcmp(argv[1], "--only"))
    return run_only(argv[2]);

  g_out = stdout;
  std::string out_path;
  if (argc > 1) {
    out_path = argv[1];
  } else if (const char *home = getenv("HOME")) {
    /* On the sandboxed platforms results also go to Documents so they can be
     * pulled off the device; harmless on a Mac when no path is given. */
    out_path = std::string(home) + "/Documents/dxmt_results.txt";
    /* Mirror stderr there too: Metal validation aborts print the failure
     * reason to stderr, and syslog redacts it as <private>. */
    std::string err_path = std::string(home) + "/Documents/dxmt_stderr.txt";
    FILE *ef = fopen(err_path.c_str(), "w");
    if (ef) {
      setvbuf(ef, nullptr, _IONBF, 0);
      dup2(fileno(ef), 2);
    }
  }
  if (!out_path.empty()) {
    FILE *f = fopen(out_path.c_str(), "w");
    if (f)
      g_out = f;
    else
      fprintf(stderr, "cannot open %s, using stdout\n", out_path.c_str());
  }
#if defined(__APPLE__)
  emit("[INFO] dxmt-native d3d11 offscreen suite");
#endif

  Ctx c;
  if (!create_device(c)) {
    emit("[SUMMARY] passed=0 failed=1 (no device)");
    return 1;
  }
  g_passes++;
  emit("[PASS] device_create");

  test_device_info(c);
  test_format_support(c);
  test_buffer_roundtrip(c);
  test_dynamic_external(c);
  test_texture_roundtrip(c);
  test_staging_update(c);
  test_staging_recycle(c);
  test_immutable_update(c);
  test_draw_basic(c);
  test_compat_shapes(c);
  test_draw_deferred(c);
  test_draw_last_vertex_slot(c);
  test_draw_cbuffer(c);
  test_update_per_draw(c);
  test_draw_textured(c);
  test_draw_instanced(c);
  test_depth(c);
  test_blend_additive(c);
  test_msaa_resolve(c);
  test_compute(c);
  test_geometry_and_tessellation(c);
  test_index_formats(c);
  test_msad(c);
  test_sample_position(c);
  test_query_event(c);
  test_query_timestamp_before_event(c);
  test_fence_event(c);
  test_srgb(c);
  test_bc1_texture(c);
  test_buffer_box_limits(c);
  test_bytecode_limits(c);
  test_packed_422(c);
  test_private_data_threads(c);
  test_multithread_enter(c, TRUE);
  test_multithread_enter(c, FALSE);
  test_unsupported_calls(c);
  test_view_limits(c);
  test_clear_view_uav(c);
  test_clear_view_targets(c);
  test_state_fields(c);

  for (auto &test : kIsolatedTests)
    run_isolated(argv[0], test);

  emit("[SUMMARY] passed=%d failed=%d", g_passes, g_fails);
  if (g_out != stdout)
    fclose(g_out);
  return g_fails;
}
