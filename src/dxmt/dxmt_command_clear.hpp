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

#include "dxmt_command_constants.hpp"
#include "dxmt_command_context.hpp"
#include "dxmt_format.hpp"
#include "log/log.hpp"
#include "util_string.hpp"

#include <optional>

namespace dxmt {

template <typename Context> class ClearUAV {
public:
  ClearUAV(WMT::Device device, Context &ctx) : device_(device), ctx_(ctx) {
#define CREATE_COMPUTE_PIPELINE(name) name##_ = ctx_.getComputePipeline(#name);
    CREATE_COMPUTE_PIPELINE(cs_clear_buffer_uint);
    CREATE_COMPUTE_PIPELINE(cs_clear_buffer_float);
    CREATE_COMPUTE_PIPELINE(cs_clear_tbuffer_uint);
    CREATE_COMPUTE_PIPELINE(cs_clear_tbuffer_float);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture2d_uint);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture2d_float);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture2d_array_uint);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture2d_array_float);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture3d_uint);
    CREATE_COMPUTE_PIPELINE(cs_clear_texture3d_float);
#undef CREATE_COMPUTE_PIPELINE
  }

  // Rects are relative to the view, so a buffer's begin() takes where the view starts and how far it goes.
  void
  begin(const std::array<float, 4> &color, Texture *texture, TextureViewKey view, TexturePlanes planes) {
    auto pso = selectPSO(
        texture, view, planes, cs_clear_texture2d_float_, cs_clear_texture2d_array_float_, cs_clear_texture3d_float_
    );
    if (!pso)
      return;
    setClearColor(color);
    beginTexture(texture, view, pso);
  }

  void
  begin(const std::array<uint32_t, 4> &color, Texture *texture, TextureViewKey view, TexturePlanes planes) {
    auto pso = selectPSO(
        texture, view, planes, cs_clear_texture2d_uint_, cs_clear_texture2d_array_uint_, cs_clear_texture3d_uint_
    );
    auto view_format = texture->pixelFormat(view);
    auto uint_format = getClearFormat(view_format);
    if (!pso || uint_format == WMTPixelFormatInvalid)
      return;
    setClearColor(color, view_format);
    beginTexture(texture, view_format == uint_format ? view : texture->checkViewUseFormat(view, uint_format), pso);
  }

  void
  begin(
      const std::array<float, 4> &color, Buffer *buffer, BufferViewKey view, uint32_t first_element,
      uint32_t element_count
  ) {
    setClearColor(color);
    beginBuffer(buffer, view, first_element, element_count, cs_clear_tbuffer_float_);
  }

  void
  begin(
      const std::array<uint32_t, 4> &color, Buffer *buffer, BufferViewKey view, uint32_t first_element,
      uint32_t element_count
  ) {
    auto view_format = buffer->pixelFormat(view);
    auto uint_format = getClearFormat(view_format);
    if (uint_format == WMTPixelFormatInvalid)
      return;
    setClearColor(color, view_format);
    beginBuffer(
        buffer, view_format == uint_format ? view : buffer->createView({uint_format}), first_element, element_count,
        cs_clear_tbuffer_uint_
    );
  }

  void
  begin(const std::array<float, 4> &color, Buffer *buffer, uint32_t byte_offset, uint32_t byte_length) {
    setClearColor(color);
    beginBuffer(buffer, std::nullopt, byte_offset >> 2, byte_length >> 2, cs_clear_buffer_float_);
  }

  void
  begin(const std::array<uint32_t, 4> &color, Buffer *buffer, uint32_t byte_offset, uint32_t byte_length) {
    setClearColor(color, WMTPixelFormatInvalid);
    beginBuffer(buffer, std::nullopt, byte_offset >> 2, byte_length >> 2, cs_clear_buffer_uint_);
  }

  void
  clear() {
    clearWithin(0, 0, width_, height_);
  }

  void
  clear(int32_t left, int32_t top, int32_t right, int32_t bottom) {
    clearWithin(
        std::max(left, 0), std::max(top, 0), std::min<int64_t>(right, width_), std::min<int64_t>(bottom, height_)
    );
  }

  void
  end() {
    if (!clearing_texture_ && !clearing_buffer_)
      return;
    ctx_.endPass();
    clearing_texture_ = nullptr;
    clearing_buffer_ = nullptr;
    clearing_view_ = {};
    dispatch_depth_ = 1;
  };

private:
  static WMTPixelFormat
  getClearFormat(WMTPixelFormat view_format) {
    if (view_format == WMTPixelFormatRG11B10Float || view_format == WMTPixelFormatRGB9E5Float)
      return WMTPixelFormatR32Uint;
    auto uint_format = MTLGetUnsignedIntegerFormat(view_format);
    if (uint_format == WMTPixelFormatInvalid)
      WARN("ClearUAV: no integer format to clear format ", view_format, " with");
    return uint_format;
  }

  WMT::ComputePipelineState
  selectPSO(
      Texture *texture, TextureViewKey view, TexturePlanes planes, WMT::ComputePipelineState tex2d,
      WMT::ComputePipelineState tex2d_array, WMT::ComputePipelineState tex3d
  ) {
    meta_temp_.first_plane = 0;
    switch (texture->textureType(view)) {
    case WMTTextureType1DArray:
    case WMTTextureType2DArray:
      dispatch_depth_ = texture->arrayLength(view);
      return tex2d_array;
    case WMTTextureType3D:
      meta_temp_.first_plane = planes.first;
      dispatch_depth_ = planes.count ? planes.count : texture->depth(view);
      return tex3d;
    case WMTTextureTypeCube:
    case WMTTextureTypeCubeArray:
    case WMTTextureType2DMultisample:
    case WMTTextureType2DMultisampleArray:
      return {};
    default:
      dispatch_depth_ = 1;
      return tex2d;
    }
  }

  void
  beginTexture(Texture *texture, TextureViewKey view, WMT::ComputePipelineState pso) {
    clearing_texture_ = texture;
    clearing_view_ = view;
    origin_ = 0;
    width_ = texture->width(view);
    height_ = texture->height(view);
    ctx_.startComputePass();
    ctx_.setComputePSO(pso, {32, 1, 1});
  }

  void
  beginBuffer(
      Buffer *buffer, std::optional<uint64_t> view, uint32_t origin, uint32_t width, WMT::ComputePipelineState pso
  ) {
    clearing_buffer_ = buffer;
    clearing_view_ = view;
    origin_ = origin;
    width_ = width;
    height_ = 1;
    dispatch_depth_ = 1;
    ctx_.startComputePass();
    ctx_.setComputePSO(pso, {32, 1, 1});
  }

  void
  clearWithin(int64_t left, int64_t top, int64_t right, int64_t bottom) {
    if ((!clearing_texture_ && !clearing_buffer_) || left >= right || top >= bottom)
      return;
    const uint32_t width = right - left, height = bottom - top;
    meta_temp_.offset[0] = origin_ + left;
    meta_temp_.offset[1] = top;
    meta_temp_.size[0] = width;
    meta_temp_.size[1] = height;

    if (clearing_texture_) {
      ctx_.setComputeTexture(0, clearing_texture_, *clearing_view_, ResourceAccess::Write);
    } else if (clearing_view_) {
      ctx_.setComputeTexelBuffer(0, clearing_buffer_, *clearing_view_, ResourceAccess::Write);
      meta_temp_.offset[0] += clearing_buffer_->current()->currentSuballocationOffset(
          clearing_buffer_->view_(*clearing_view_).suballocation_texel
      );
    } else {
      ctx_.setComputeBuffer(0, clearing_buffer_, meta_temp_.offset[0] << 2, width << 2, ResourceAccess::Write);
      meta_temp_.offset[0] += clearing_buffer_->current()->currentSuballocationOffset() >> 2;
    }

    void *temp = ctx_.setComputeBytes(1, sizeof(meta_temp_));
    memcpy(temp, &meta_temp_, sizeof(meta_temp_));

    ctx_.dispatch({width, height, dispatch_depth_});
  }

  void
  setClearColor(const std::array<float, 4> &color) {
    meta_temp_.color_f32[0] = color[0];
    meta_temp_.color_f32[1] = color[1];
    meta_temp_.color_f32[2] = color[2];
    meta_temp_.color_f32[3] = color[3];
  };
  void
  setClearColor(const std::array<uint32_t, 4> &color, WMTPixelFormat source_format) {
    switch (source_format) {
    case WMTPixelFormatA8Unorm:
      meta_temp_.color_u32[0] = color[3] & 0xff;
      break;
    case WMTPixelFormatR8Unorm:
    case WMTPixelFormatR8Unorm_sRGB:
    case WMTPixelFormatR8Snorm:
    case WMTPixelFormatR8Uint:
    case WMTPixelFormatR8Sint:
    case WMTPixelFormatRG8Unorm_sRGB:
    case WMTPixelFormatRG8Snorm:
    case WMTPixelFormatRG8Unorm:
    case WMTPixelFormatRG8Uint:
    case WMTPixelFormatRG8Sint:
    case WMTPixelFormatRGBA8Unorm:
    case WMTPixelFormatRGBA8Unorm_sRGB:
    case WMTPixelFormatRGBA8Snorm:
    case WMTPixelFormatRGBA8Uint:
    case WMTPixelFormatRGBA8Sint:
      meta_temp_.color_u32[0] = color[0] & 0xff;
      meta_temp_.color_u32[1] = color[1] & 0xff;
      meta_temp_.color_u32[2] = color[2] & 0xff;
      meta_temp_.color_u32[3] = color[3] & 0xff;
      break;
    case WMTPixelFormatBGRA8Unorm:
    case WMTPixelFormatBGRA8Unorm_sRGB:
    case WMTPixelFormatBGRX8Unorm:
    case WMTPixelFormatBGRX8Unorm_sRGB:
      meta_temp_.color_u32[0] = color[2] & 0xff;
      meta_temp_.color_u32[1] = color[1] & 0xff;
      meta_temp_.color_u32[2] = color[0] & 0xff;
      meta_temp_.color_u32[3] = color[3] & 0xff;
      break;
    case WMTPixelFormatR16Unorm:
    case WMTPixelFormatR16Snorm:
    case WMTPixelFormatR16Uint:
    case WMTPixelFormatR16Sint:
    case WMTPixelFormatR16Float:
    case WMTPixelFormatRG16Unorm:
    case WMTPixelFormatRG16Snorm:
    case WMTPixelFormatRG16Uint:
    case WMTPixelFormatRG16Sint:
    case WMTPixelFormatRG16Float:
    case WMTPixelFormatRGBA16Unorm:
    case WMTPixelFormatRGBA16Snorm:
    case WMTPixelFormatRGBA16Uint:
    case WMTPixelFormatRGBA16Sint:
    case WMTPixelFormatRGBA16Float:
      meta_temp_.color_u32[0] = color[0] & 0xffff;
      meta_temp_.color_u32[1] = color[1] & 0xffff;
      meta_temp_.color_u32[2] = color[2] & 0xffff;
      meta_temp_.color_u32[3] = color[3] & 0xffff;
      break;
    case WMTPixelFormatRGB10A2Unorm:
    case WMTPixelFormatRGB10A2Uint:
      meta_temp_.color_u32[0] = color[0] & 0x3ff;
      meta_temp_.color_u32[1] = color[1] & 0x3ff;
      meta_temp_.color_u32[2] = color[2] & 0x3ff;
      meta_temp_.color_u32[3] = color[3] & 0x3;
      break;
    case WMTPixelFormatBGR10A2Unorm:
    case WMTPixelFormatBGR10_XR:
    case WMTPixelFormatBGR10_XR_sRGB:
      meta_temp_.color_u32[0] = color[2] & 0x3ff;
      meta_temp_.color_u32[1] = color[1] & 0x3ff;
      meta_temp_.color_u32[2] = color[0] & 0x3ff;
      meta_temp_.color_u32[3] = color[3] & 0x3;
      break;
    case WMTPixelFormatRG11B10Float:
      // interpreted as R32Uint
      meta_temp_.color_u32[0] = ((color[0] & 0x7FF) << 0) | ((color[1] & 0x7FF) << 11) | ((color[2] & 0x3FF) << 22);
      meta_temp_.color_u32[1] = 0;
      meta_temp_.color_u32[2] = 0;
      meta_temp_.color_u32[3] = 0;
      break;
    case WMTPixelFormatRGB9E5Float:
      // interpreted as R32Uint
      meta_temp_.color_u32[0] = ((color[0] & 0x1FF) << 0) | ((color[1] & 0x1FF) << 9) | ((color[2] & 0x1FF) << 18) |
                                ((color[3] & 0b11111) << 27);
      meta_temp_.color_u32[1] = 0;
      meta_temp_.color_u32[2] = 0;
      meta_temp_.color_u32[3] = 0;
      break;
    default:
      meta_temp_.color_u32[0] = color[0];
      meta_temp_.color_u32[1] = color[1];
      meta_temp_.color_u32[2] = color[2];
      meta_temp_.color_u32[3] = color[3];
      break;
    }
  };

  WMT::Device device_;
  SimpleCommandContext<Context> ctx_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_buffer_uint_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_buffer_float_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_tbuffer_uint_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_tbuffer_float_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture2d_uint_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture2d_float_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture2d_array_uint_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture2d_array_float_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture3d_uint_;
  WMT::Reference<WMT::ComputePipelineState> cs_clear_texture3d_float_;
  Rc<Texture> clearing_texture_;
  Rc<Buffer> clearing_buffer_;
  std::optional<uint64_t> clearing_view_; // a texture's or a typed buffer's; a raw buffer has none
  uint32_t dispatch_depth_ = 1;
  uint32_t origin_ = 0;
  uint32_t width_ = 0;
  uint32_t height_ = 0;

  struct DXMTClearMetadata {
    union {
      float color_f32[4];
      uint32_t color_u32[4];
    };
    uint32_t offset[2];
    uint32_t size[2];
    uint32_t first_plane;
    uint32_t padding[3];
  };
  DXMTClearMetadata meta_temp_;
};

template <typename Context> class ClearRTV {
public:
  ClearRTV(WMT::Device device, Context &ctx) : device_(device), ctx_(ctx) {
    auto library = ctx_.getDefaultLibrary();
    vs_clear_ = library.newFunction("vs_clear_rt");
    fs_clear_depth_ = library.newFunction("fs_clear_rt_depth");
    fs_clear_float_ = library.newFunction("fs_clear_rt_float");
    fs_clear_sint_ = library.newFunction("fs_clear_rt_sint");
    fs_clear_uint_ = library.newFunction("fs_clear_rt_uint");

    WMTDepthStencilInfo ds_info;
    ds_info.front_stencil.enabled = false;
    ds_info.back_stencil.enabled = false;
    ds_info.depth_compare_function = WMTCompareFunctionAlways;
    ds_info.depth_write_enabled = false;
    depth_readonly_state_ = device.newDepthStencilState(ds_info);

    ds_info.depth_write_enabled = true;
    depth_write_state_ = device.newDepthStencilState(ds_info);

    ds_info.front_stencil.enabled = true;
    ds_info.front_stencil.depth_stencil_pass_op = WMTStencilOperationReplace;
    ds_info.front_stencil.depth_fail_op = WMTStencilOperationReplace;
    ds_info.front_stencil.stencil_fail_op = WMTStencilOperationReplace;
    ds_info.front_stencil.stencil_compare_function = WMTCompareFunctionAlways;
    ds_info.front_stencil.read_mask = 0xff;
    ds_info.front_stencil.write_mask = 0xff;
    depth_stencil_write_state_ = device.newDepthStencilState(ds_info);

    ds_info.depth_write_enabled = false;
    stencil_write_state_ = device.newDepthStencilState(ds_info);
  }

  void
  begin(Rc<Texture> texture, TextureViewKey view, uint32_t depth_plane, uint32_t dsv_flag = 0) {
    assert(!clearing_texture_);

    WMT::Reference<WMT::Error> err;

    auto format = texture->pixelFormat(view);

    union {
      uint64_t u64;
      struct {
        uint32_t dsv_flag     : 2;
        uint32_t sample_count : 30;
        WMTPixelFormat format;
      };
    } key;
    static_assert(sizeof(key) == sizeof(uint64_t));
    key.dsv_flag = dsv_flag;
    key.sample_count = texture->sampleCount();
    key.format = format;

    if (!pso_cache_.contains(key.u64)) {
      WMTRenderPipelineInfo pipeline_info;
      WMT::InitializeRenderPipelineInfo(pipeline_info);
      pipeline_info.raster_sample_count = texture->sampleCount();
      pipeline_info.vertex_function = vs_clear_;
      if (dsv_flag) {
        pipeline_info.fragment_function = fs_clear_depth_;
        pipeline_info.depth_pixel_format = dsv_flag & 1 ? format : WMTPixelFormatInvalid;
        pipeline_info.stencil_pixel_format = dsv_flag & 2 ? format : WMTPixelFormatInvalid;
      } else if (IsIntegerFormat(format)) {
        pipeline_info.colors[0].pixel_format = format;
        if (MTLGetUnsignedIntegerFormat(format) == format) {
          pipeline_info.fragment_function = fs_clear_uint_;
        } else {
          pipeline_info.fragment_function = fs_clear_sint_;
        }
      } else {
        pipeline_info.colors[0].pixel_format = format;
        pipeline_info.fragment_function = fs_clear_float_;
      }
      pipeline_info.rasterization_enabled = true;
      pipeline_info.input_primitive_topology = WMTPrimitiveTopologyClassTriangle;
      auto pso = device_.newRenderPipelineState(pipeline_info, err);
      pso_cache_.emplace(key.u64, std::move(pso));
    }

    WMT::RenderPipelineState pso = pso_cache_.at(key.u64);

    if (!pso)
      return;

    auto width = texture->width(view);
    auto height = texture->height(view);

    ctx_.startRenderPass();
    if (dsv_flag)
      ctx_.setDepthStencilAttachment(texture, view, dsv_flag);
    else
      ctx_.setColorAttachment(0, texture, view, depth_plane);
    ctx_.setRenderPSO(pso);
    ctx_.setViewport({0.0, 0.0, (double)width, (double)height, 0.0, 1.0});

    switch (dsv_flag) {
    case 3:
      ctx_.setDepthStencilState(depth_stencil_write_state_);
      break;
    case 2:
      ctx_.setDepthStencilState(stencil_write_state_);
      break;
    case 1:
      ctx_.setDepthStencilState(depth_write_state_);
      break;
    default:
      ctx_.setDepthStencilState(depth_readonly_state_);
      break;
    }

    clearing_texture_ = std::move(texture);
    clearing_texture_view_ = view;
  }

  void
  clear(
      uint32_t offset_x, uint32_t offset_y, uint32_t width, uint32_t height, uint32_t array_length,
      const std::array<float, 4> &color
  ) {
    if (!clearing_texture_)
      return;
    ctx_.setScissorRect({offset_x, offset_y, width, height});
    auto temp = ctx_.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(color));
    memcpy(temp, color.data(), sizeof(color));
    ctx_.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, std::max(array_length, 1u));
  }

  void
  clear(uint32_t offset_x, uint32_t offset_y, uint32_t width, uint32_t height, float depth, uint8_t stencil) {
    if (!clearing_texture_)
      return;
    ctx_.setScissorRect({offset_x, offset_y, width, height});
    const std::array<float, 4> color = {depth, depth, depth, depth};
    auto temp = ctx_.setFragmentBytes(kCustomBufferArgumentIndex0, sizeof(color));
    memcpy(temp, color.data(), sizeof(color));
    ctx_.setStencilReference(stencil);
    ctx_.draw(WMTPrimitiveTypeTriangle, 0, 3, 0, std::max(clearing_texture_->arrayLength(clearing_texture_view_), 1u));
  }

  void
  end() {
    if (!clearing_texture_)
      return;
    ctx_.endPass();
    clearing_texture_ = nullptr;
    clearing_texture_view_ = 0;
  }

  WMT::Device device_;
  SimpleCommandContext<Context> ctx_;
  WMT::Reference<WMT::Function> vs_clear_;
  WMT::Reference<WMT::Function> fs_clear_float_;
  WMT::Reference<WMT::Function> fs_clear_uint_;
  WMT::Reference<WMT::Function> fs_clear_sint_;
  WMT::Reference<WMT::Function> fs_clear_depth_;
  WMT::Reference<WMT::DepthStencilState> depth_write_state_;
  WMT::Reference<WMT::DepthStencilState> depth_stencil_write_state_;
  WMT::Reference<WMT::DepthStencilState> stencil_write_state_;
  WMT::Reference<WMT::DepthStencilState> depth_readonly_state_;
  std::unordered_map<uint64_t, WMT::Reference<WMT::RenderPipelineState>> pso_cache_;
  Rc<Texture> clearing_texture_;
  TextureViewKey clearing_texture_view_;
};

} // namespace dxmt