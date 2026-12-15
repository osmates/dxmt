#pragma once

#include "Metal.hpp"
#include <map>

namespace dxmt {
enum class FormatCapability : int {
  None = 0,
  Atomic = 0x1,
  Filter = 0x2,
  Write = 0x4,
  Color = 0x8,
  Blend = 0x10,
  MSAA = 0x20,
  Sparse = 0x40,
  Resolve = 0x80,
  DepthStencil = 0x100,
  TextureBufferRead = 0x200,
  TextureBufferWrite = 0x400,
  TextureBufferReadWrite = 0x800
};

class FormatCapabilityInspector {
public:
  std::map<WMTPixelFormat, FormatCapability> textureCapabilities{};
  void Inspect(WMT::Device device);
};

// A ForcedSampleCount as Direct3D defines it, 0 for none.
inline bool
IsForcedSampleCount(uint32_t count) {
  return count <= 16 && !(count & (count - 1));
}

// The driver ends the process on a pass of a sample count the device lacks, 8 on an M4.
inline uint32_t
SupportedSampleCount(WMT::Device device, uint32_t count) {
  while (count > 1 && !device.supportsTextureSampleCount(count))
    count /= 2;
  return count;
}

WMTPixelFormat Forget_sRGB(WMTPixelFormat format);
WMTPixelFormat Recall_sRGB(WMTPixelFormat format);

inline bool
Is_sRGBVariant(WMTPixelFormat format) {
  return Forget_sRGB(format) != format;
}

bool IsBlockCompressionFormat(WMTPixelFormat format);

/* Metal statically type-checks shader outputs against attachment
 * formats, so pipelines that mix float outputs with integer
 * attachments (undefined but legal in D3D11) need the output register
 * redeclared with the attachment's component type. */
inline bool
IsUintColorFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Uint:
  case WMTPixelFormatR16Uint:
  case WMTPixelFormatRG8Uint:
  case WMTPixelFormatR32Uint:
  case WMTPixelFormatRG16Uint:
  case WMTPixelFormatRGBA8Uint:
  case WMTPixelFormatRGB10A2Uint:
  case WMTPixelFormatRG32Uint:
  case WMTPixelFormatRGBA16Uint:
  case WMTPixelFormatRGBA32Uint:
    return true;
  default:
    return false;
  }
}

inline bool
IsSintColorFormat(WMTPixelFormat format) {
  switch (format) {
  case WMTPixelFormatR8Sint:
  case WMTPixelFormatR16Sint:
  case WMTPixelFormatRG8Sint:
  case WMTPixelFormatR32Sint:
  case WMTPixelFormatRG16Sint:
  case WMTPixelFormatRGBA8Sint:
  case WMTPixelFormatRG32Sint:
  case WMTPixelFormatRGBA16Sint:
  case WMTPixelFormatRGBA32Sint:
    return true;
  default:
    return false;
  }
}

inline bool
IsIntegerColorFormat(WMTPixelFormat format) {
  return IsUintColorFormat(format) || IsSintColorFormat(format);
}

uint32_t DepthStencilPlanarFlags(WMTPixelFormat format);

enum MTL_DXGI_FORMAT_FLAG {
  MTL_DXGI_FORMAT_TYPELESS = 1,
  MTL_DXGI_FORMAT_BC = 2,
  MTL_DXGI_FORMAT_BACKBUFFER = 4,
  MTL_DXGI_FORMAT_DEPTH_PLANER = 16,
  MTL_DXGI_FORMAT_STENCIL_PLANER = 32,
  MTL_DXGI_FORMAT_EMULATED_D24 = 256,
  MTL_DXGI_FORMAT_EMULATED_LINEAR_DEPTH_STENCIL = 512,
  /* device has no BC support: PixelFormat is the uncompressed stand-in,
   * EmulatedBC the original BC format; uploads decompress on the CPU */
  MTL_DXGI_FORMAT_EMULATED_BC = 1024,
};

struct MTL_DXGI_FORMAT_DESC {
  WMTPixelFormat PixelFormat;
  WMTAttributeFormat AttributeFormat;
  union {
    uint32_t BytesPerTexel;
    uint32_t BlockSize;
  };
  uint16_t PlanarCount;
  uint16_t Flag;
  /* the BC format PixelFormat stands in for, when MTL_DXGI_FORMAT_EMULATED_BC */
  WMTPixelFormat EmulatedBC;
};

int32_t MTLQueryDXGIFormat(WMT::Device device, uint32_t format, MTL_DXGI_FORMAT_DESC &description);

// Texels that share their bytes along a row of a format that is not block
// compressed: the two 4:2:2 formats keep texels in pairs.
inline uint32_t
MTLTexelGroupWidth(const MTL_DXGI_FORMAT_DESC &format) {
  return format.PixelFormat == WMTPixelFormatBGRG422 || format.PixelFormat == WMTPixelFormatGBGR422 ? 2 : 1;
}

// Metal takes the 4:2:2 formats only as one single-sampled 2D image of even
// width that shaders read: a texture of them with more fails an assertion.
inline bool
MTLFitsTexelGroups(
    const MTL_DXGI_FORMAT_DESC &format, uint64_t width, uint32_t slices, uint32_t mips, bool volume_or_samples,
    bool written
) {
  if (MTLTexelGroupWidth(format) == 1)
    return true;
  return !(width & 1) && slices == 1 && mips == 1 && !volume_or_samples && !written;
}

inline uint32_t
MTLRowBytes(const MTL_DXGI_FORMAT_DESC &format, uint32_t width) {
  const uint32_t group = MTLTexelGroupWidth(format);
  return (width + group - 1) / group * group * format.BytesPerTexel;
}

uint32_t MTLGetTexelSize(WMTPixelFormat format);

// Whether Metal makes a `view` view of a `texture` texture that allows pixel format views; it aborts on the others.
bool MTLCanViewAs(WMTPixelFormat texture, WMTPixelFormat view);

// The same for a texture of a buffer's texels.
bool MTLCanViewAsTexelBuffer(WMTPixelFormat format);

WMTPixelFormat MTLGetUnsignedIntegerFormat(WMTPixelFormat format);

bool IsUnorm8RenderTargetFormat(WMTPixelFormat format);

bool IsIntegerFormat(WMTPixelFormat format);

void SanitizeRTVClearColor(WMTPixelFormat format, WMTClearColor &color);

} // namespace dxmt