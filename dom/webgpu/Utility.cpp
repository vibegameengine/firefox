/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Utility.h"

#include "Buffer.h"
#include "Texture.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/TypedArray.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/webgpu/WebGPUTypes.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

nsCString ToCString(WGPUStringView aView) {
  const std::string_view view = vge::webgpu::FromStringView(aView);
  return nsCString(view.data(), view.size());
}

nsString ToString(WGPUStringView aView) {
  const std::string_view view = vge::webgpu::FromStringView(aView);
  return NS_ConvertUTF8toUTF16(Span(view.data(), view.size()));
}

namespace {

template <typename E>
WGPUExtent3D ExtentOf(const E& aExtent) {
  WGPUExtent3D extent = {0, 1, 1};
  if (aExtent.IsRangeEnforcedUnsignedLongSequence()) {
    const auto& seq = aExtent.GetAsRangeEnforcedUnsignedLongSequence();
    extent.width = seq.Length() > 0 ? seq[0] : 0;
    extent.height = seq.Length() > 1 ? seq[1] : 1;
    extent.depthOrArrayLayers = seq.Length() > 2 ? seq[2] : 1;
  } else {
    const auto& dict = aExtent.GetAsGPUExtent3DDict();
    extent.width = dict.mWidth;
    extent.height = dict.mHeight;
    extent.depthOrArrayLayers = dict.mDepthOrArrayLayers;
  }
  return extent;
}

template <typename O>
WGPUOrigin3D Origin3DOf(const O& aOrigin) {
  WGPUOrigin3D origin = {0, 0, 0};
  if (aOrigin.IsRangeEnforcedUnsignedLongSequence()) {
    const auto& seq = aOrigin.GetAsRangeEnforcedUnsignedLongSequence();
    origin.x = seq.Length() > 0 ? seq[0] : 0;
    origin.y = seq.Length() > 1 ? seq[1] : 0;
    origin.z = seq.Length() > 2 ? seq[2] : 0;
  } else {
    const auto& dict = aOrigin.GetAsGPUOrigin3DDict();
    origin.x = dict.mX;
    origin.y = dict.mY;
    origin.z = dict.mZ;
  }
  return origin;
}

}

WGPUExtent3D ConvertExtent(const dom::GPUExtent3D& aExtent) {
  return ExtentOf(aExtent);
}

WGPUExtent3D ConvertExtent(const dom::OwningGPUExtent3D& aExtent) {
  return ExtentOf(aExtent);
}

WGPUOrigin3D ConvertOrigin(
    const dom::RangeEnforcedUnsignedLongSequenceOrGPUOrigin3DDict& aOrigin) {
  return Origin3DOf(aOrigin);
}

WGPUOrigin3D ConvertOrigin(
    const dom::OwningRangeEnforcedUnsignedLongSequenceOrGPUOrigin3DDict&
        aOrigin) {
  return Origin3DOf(aOrigin);
}

WGPUOrigin3D ConvertOrigin(
    const dom::OwningRangeEnforcedUnsignedLongSequenceOrGPUOrigin2DDict&
        aOrigin) {
  WGPUOrigin3D origin = {0, 0, 0};
  if (aOrigin.IsRangeEnforcedUnsignedLongSequence()) {
    const auto& seq = aOrigin.GetAsRangeEnforcedUnsignedLongSequence();
    origin.x = seq.Length() > 0 ? seq[0] : 0;
    origin.y = seq.Length() > 1 ? seq[1] : 0;
  } else {
    const auto& dict = aOrigin.GetAsGPUOrigin2DDict();
    origin.x = dict.mX;
    origin.y = dict.mY;
  }
  return origin;
}

namespace {

template <typename C>
WGPUColor ColorOf(const C& aColor) {
  WGPUColor color = {0, 0, 0, 0};
  if (aColor.IsDoubleSequence()) {
    const auto& seq = aColor.GetAsDoubleSequence();
    color.r = seq.Length() > 0 ? seq[0] : 0;
    color.g = seq.Length() > 1 ? seq[1] : 0;
    color.b = seq.Length() > 2 ? seq[2] : 0;
    color.a = seq.Length() > 3 ? seq[3] : 0;
  } else {
    const auto& dict = aColor.GetAsGPUColorDict();
    color.r = dict.mR;
    color.g = dict.mG;
    color.b = dict.mB;
    color.a = dict.mA;
  }
  return color;
}

}

WGPUColor ConvertColor(const dom::OwningDoubleSequenceOrGPUColorDict& aColor) {
  return ColorOf(aColor);
}

WGPUColor ConvertColor(const dom::DoubleSequenceOrGPUColorDict& aColor) {
  return ColorOf(aColor);
}

WGPUTexelCopyTextureInfo ConvertTexelCopyTexture(
    const dom::GPUTexelCopyTextureInfo& aCopy) {
  WGPUTexelCopyTextureInfo info = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  info.texture = aCopy.mTexture->GetHandle<WGPUTexture>();
  info.mipLevel = aCopy.mMipLevel;
  info.origin = ConvertOrigin(aCopy.mOrigin);
  info.aspect = vge::webgpu::ToDawn(aCopy.mAspect);
  return info;
}

const char* ConvertTexelCopyBufferLayout(
    const dom::GPUTexelCopyBufferLayout& aLayout,
    WGPUTexelCopyBufferLayout* aOut) {
  *aOut = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  aOut->offset = aLayout.mOffset;
  if (aLayout.mBytesPerRow.WasPassed()) {
    if (aLayout.mBytesPerRow.Value() == WGPU_COPY_STRIDE_UNDEFINED) {
      return "bytesPerRow must be a multiple of 256";
    }
    aOut->bytesPerRow = aLayout.mBytesPerRow.Value();
  }
  if (aLayout.mRowsPerImage.WasPassed()) {
    if (aLayout.mRowsPerImage.Value() == WGPU_COPY_STRIDE_UNDEFINED) {
      return "rowsPerImage is too large";
    }
    aOut->rowsPerImage = aLayout.mRowsPerImage.Value();
  }
  return nullptr;
}

const char* ConvertTexelCopyBuffer(const dom::GPUTexelCopyBufferInfo& aCopy,
                                   WGPUTexelCopyBufferInfo* aOut) {
  *aOut = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
  aOut->buffer = aCopy.mBuffer->GetHandle<WGPUBuffer>();
  return ConvertTexelCopyBufferLayout(aCopy, &aOut->layout);
}

ConvertTextureDescriptor::ConvertTextureDescriptor(
    const dom::GPUTextureDescriptor& aDesc)
    : mLabel(aDesc.mLabel) {
  mDesc.label = mLabel.Get();
  mDesc.usage = aDesc.mUsage;
  mDesc.dimension = vge::webgpu::ToDawn(aDesc.mDimension);
  mDesc.size = ConvertExtent(aDesc.mSize);
  mDesc.format = vge::webgpu::ToDawn(aDesc.mFormat);
  mDesc.mipLevelCount = aDesc.mMipLevelCount;
  mDesc.sampleCount = aDesc.mSampleCount;
  for (const auto format : aDesc.mViewFormats) {
    mViewFormats.push_back(vge::webgpu::ToDawn(format));
  }
  mDesc.viewFormatCount = mViewFormats.size();
  mDesc.viewFormats = mViewFormats.data();
}

WGPUMultisampleState ConvertMultisampleState(
    const dom::GPUMultisampleState& aDesc) {
  WGPUMultisampleState state = WGPU_MULTISAMPLE_STATE_INIT;
  state.count = aDesc.mCount;
  state.mask = aDesc.mMask;
  state.alphaToCoverageEnabled = aDesc.mAlphaToCoverageEnabled;
  return state;
}

WGPUBlendComponent ConvertBlendComponent(const dom::GPUBlendComponent& aDesc) {
  WGPUBlendComponent component = WGPU_BLEND_COMPONENT_INIT;
  component.operation = vge::webgpu::ToDawn(aDesc.mOperation);
  component.srcFactor = vge::webgpu::ToDawn(aDesc.mSrcFactor);
  component.dstFactor = vge::webgpu::ToDawn(aDesc.mDstFactor);
  return component;
}

WGPUStencilFaceState ConvertStencilFaceState(
    const dom::GPUStencilFaceState& aDesc) {
  WGPUStencilFaceState state = WGPU_STENCIL_FACE_STATE_INIT;
  state.compare = vge::webgpu::ToDawn(aDesc.mCompare);
  state.failOp = vge::webgpu::ToDawn(aDesc.mFailOp);
  state.depthFailOp = vge::webgpu::ToDawn(aDesc.mDepthFailOp);
  state.passOp = vge::webgpu::ToDawn(aDesc.mPassOp);
  return state;
}

WGPUDepthStencilState ConvertDepthStencilState(
    const dom::GPUDepthStencilState& aDesc) {
  WGPUDepthStencilState state = WGPU_DEPTH_STENCIL_STATE_INIT;
  state.format = vge::webgpu::ToDawn(aDesc.mFormat);
  if (aDesc.mDepthWriteEnabled.WasPassed()) {
    state.depthWriteEnabled = aDesc.mDepthWriteEnabled.Value()
                                  ? WGPUOptionalBool_True
                                  : WGPUOptionalBool_False;
  }
  if (aDesc.mDepthCompare.WasPassed()) {
    state.depthCompare = vge::webgpu::ToDawn(aDesc.mDepthCompare.Value());
  }
  state.stencilFront = ConvertStencilFaceState(aDesc.mStencilFront);
  state.stencilBack = ConvertStencilFaceState(aDesc.mStencilBack);
  state.stencilReadMask = aDesc.mStencilReadMask;
  state.stencilWriteMask = aDesc.mStencilWriteMask;
  state.depthBias = aDesc.mDepthBias;
  state.depthBiasSlopeScale = aDesc.mDepthBiasSlopeScale;
  state.depthBiasClamp = aDesc.mDepthBiasClamp;
  return state;
}

mozilla::Maybe<mozilla::Buffer<uint32_t>> GetDynamicOffsetsFromArray(
    const dom::Uint32Array& aDynamicOffsetsData,
    uint64_t aDynamicOffsetsDataStart, uint64_t aDynamicOffsetsDataLength,
    ErrorResult& aRv) {
  auto dynamicOffsets =
      aDynamicOffsetsData.CreateFromData<mozilla::Buffer<uint32_t>>(
          [&](const size_t& aLength)
              -> mozilla::Maybe<std::pair<uint64_t, uint64_t>> {
            auto checkedLength =
                CheckedInt<uint64_t>(aDynamicOffsetsDataStart) +
                aDynamicOffsetsDataLength;
            if (!checkedLength.isValid() || checkedLength.value() > aLength) {
              return mozilla::Nothing();
            }
            return mozilla::Some(std::make_pair(aDynamicOffsetsDataStart,
                                                aDynamicOffsetsDataLength));
          });

  if (dynamicOffsets.isNothing()) {
    aRv.ThrowRangeError<dom::MSG_VALUE_OUT_OF_RANGE>(
        "dynamicOffsetsDataStart/Length");
  }

  return dynamicOffsets;
}

}  // namespace mozilla::webgpu
