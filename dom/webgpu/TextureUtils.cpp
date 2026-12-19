/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "TextureUtils.h"

#include "mozilla/CheckedInt.h"

namespace mozilla::webgpu {

TexelBlockInfo GetTexelBlockInfoForCopy(WGPUTextureFormat aFormat,
                                        WGPUTextureAspect aAspect) {
  constexpr TexelBlockInfo kInvalid = {0, 0, 0};

  switch (aAspect) {
    case WGPUTextureAspect_All:
      switch (aFormat) {
        case WGPUTextureFormat_R8Unorm:
        case WGPUTextureFormat_R8Snorm:
        case WGPUTextureFormat_R8Uint:
        case WGPUTextureFormat_R8Sint:
          return {1u, 1u, 1u};

        case WGPUTextureFormat_R16Uint:
        case WGPUTextureFormat_R16Sint:
        case WGPUTextureFormat_R16Float:
        case WGPUTextureFormat_R16Snorm:
        case WGPUTextureFormat_R16Unorm:
        case WGPUTextureFormat_RG8Unorm:
        case WGPUTextureFormat_RG8Snorm:
        case WGPUTextureFormat_RG8Uint:
        case WGPUTextureFormat_RG8Sint:
          return {2u, 1u, 1u};

        case WGPUTextureFormat_R32Float:
        case WGPUTextureFormat_R32Uint:
        case WGPUTextureFormat_R32Sint:
        case WGPUTextureFormat_RG16Uint:
        case WGPUTextureFormat_RG16Sint:
        case WGPUTextureFormat_RG16Float:
        case WGPUTextureFormat_RG16Snorm:
        case WGPUTextureFormat_RG16Unorm:
        case WGPUTextureFormat_RGBA8Unorm:
        case WGPUTextureFormat_RGBA8UnormSrgb:
        case WGPUTextureFormat_RGBA8Snorm:
        case WGPUTextureFormat_RGBA8Uint:
        case WGPUTextureFormat_RGBA8Sint:
        case WGPUTextureFormat_BGRA8Unorm:
        case WGPUTextureFormat_BGRA8UnormSrgb:
        case WGPUTextureFormat_RGB10A2Uint:
        case WGPUTextureFormat_RGB10A2Unorm:
        case WGPUTextureFormat_RG11B10Ufloat:
        case WGPUTextureFormat_RGB9E5Ufloat:
          return {4u, 1u, 1u};

        case WGPUTextureFormat_RG32Float:
        case WGPUTextureFormat_RG32Uint:
        case WGPUTextureFormat_RG32Sint:
        case WGPUTextureFormat_RGBA16Uint:
        case WGPUTextureFormat_RGBA16Sint:
        case WGPUTextureFormat_RGBA16Float:
        case WGPUTextureFormat_RGBA16Snorm:
        case WGPUTextureFormat_RGBA16Unorm:
          return {8u, 1u, 1u};

        case WGPUTextureFormat_RGBA32Float:
        case WGPUTextureFormat_RGBA32Uint:
        case WGPUTextureFormat_RGBA32Sint:
          return {16u, 1u, 1u};

        case WGPUTextureFormat_Depth16Unorm:
          return {2u, 1u, 1u};
        case WGPUTextureFormat_Stencil8:
          return {1u, 1u, 1u};

        case WGPUTextureFormat_BC1RGBAUnorm:
        case WGPUTextureFormat_BC1RGBAUnormSrgb:
        case WGPUTextureFormat_BC4RUnorm:
        case WGPUTextureFormat_BC4RSnorm:
          return {8u, 4u, 4u};

        case WGPUTextureFormat_BC2RGBAUnorm:
        case WGPUTextureFormat_BC2RGBAUnormSrgb:
        case WGPUTextureFormat_BC3RGBAUnorm:
        case WGPUTextureFormat_BC3RGBAUnormSrgb:
        case WGPUTextureFormat_BC5RGUnorm:
        case WGPUTextureFormat_BC5RGSnorm:
        case WGPUTextureFormat_BC6HRGBUfloat:
        case WGPUTextureFormat_BC6HRGBFloat:
        case WGPUTextureFormat_BC7RGBAUnorm:
        case WGPUTextureFormat_BC7RGBAUnormSrgb:
          return {16u, 4u, 4u};

        case WGPUTextureFormat_ETC2RGB8Unorm:
        case WGPUTextureFormat_ETC2RGB8UnormSrgb:
        case WGPUTextureFormat_ETC2RGB8A1Unorm:
        case WGPUTextureFormat_ETC2RGB8A1UnormSrgb:
        case WGPUTextureFormat_EACR11Unorm:
        case WGPUTextureFormat_EACR11Snorm:
          return {8u, 4u, 4u};

        case WGPUTextureFormat_ETC2RGBA8Unorm:
        case WGPUTextureFormat_ETC2RGBA8UnormSrgb:
        case WGPUTextureFormat_EACRG11Unorm:
        case WGPUTextureFormat_EACRG11Snorm:
          return {16u, 4u, 4u};

        case WGPUTextureFormat_ASTC4x4Unorm:
        case WGPUTextureFormat_ASTC4x4UnormSrgb:
          return {16u, 4u, 4u};
        case WGPUTextureFormat_ASTC5x4Unorm:
        case WGPUTextureFormat_ASTC5x4UnormSrgb:
          return {16u, 5u, 4u};
        case WGPUTextureFormat_ASTC5x5Unorm:
        case WGPUTextureFormat_ASTC5x5UnormSrgb:
          return {16u, 5u, 5u};
        case WGPUTextureFormat_ASTC6x5Unorm:
        case WGPUTextureFormat_ASTC6x5UnormSrgb:
          return {16u, 6u, 5u};
        case WGPUTextureFormat_ASTC6x6Unorm:
        case WGPUTextureFormat_ASTC6x6UnormSrgb:
          return {16u, 6u, 6u};
        case WGPUTextureFormat_ASTC8x5Unorm:
        case WGPUTextureFormat_ASTC8x5UnormSrgb:
          return {16u, 8u, 5u};
        case WGPUTextureFormat_ASTC8x6Unorm:
        case WGPUTextureFormat_ASTC8x6UnormSrgb:
          return {16u, 8u, 6u};
        case WGPUTextureFormat_ASTC8x8Unorm:
        case WGPUTextureFormat_ASTC8x8UnormSrgb:
          return {16u, 8u, 8u};
        case WGPUTextureFormat_ASTC10x5Unorm:
        case WGPUTextureFormat_ASTC10x5UnormSrgb:
          return {16u, 10u, 5u};
        case WGPUTextureFormat_ASTC10x6Unorm:
        case WGPUTextureFormat_ASTC10x6UnormSrgb:
          return {16u, 10u, 6u};
        case WGPUTextureFormat_ASTC10x8Unorm:
        case WGPUTextureFormat_ASTC10x8UnormSrgb:
          return {16u, 10u, 8u};
        case WGPUTextureFormat_ASTC10x10Unorm:
        case WGPUTextureFormat_ASTC10x10UnormSrgb:
          return {16u, 10u, 10u};
        case WGPUTextureFormat_ASTC12x10Unorm:
        case WGPUTextureFormat_ASTC12x10UnormSrgb:
          return {16u, 12u, 10u};
        case WGPUTextureFormat_ASTC12x12Unorm:
        case WGPUTextureFormat_ASTC12x12UnormSrgb:
          return {16u, 12u, 12u};

        default:
          return kInvalid;
      }

    case WGPUTextureAspect_DepthOnly:
      if (aFormat == WGPUTextureFormat_Depth16Unorm) {
        return GetTexelBlockInfoForCopy(aFormat, WGPUTextureAspect_All);
      }
      return kInvalid;

    case WGPUTextureAspect_StencilOnly:
      switch (aFormat) {
        case WGPUTextureFormat_Depth24PlusStencil8:
        case WGPUTextureFormat_Depth32FloatStencil8:
          return {1u, 1u, 1u};
        case WGPUTextureFormat_Stencil8:
          return GetTexelBlockInfoForCopy(aFormat, WGPUTextureAspect_All);
        default:
          return kInvalid;
      }

    default:
      return kInvalid;
  }
}

size_t EstimateWriteTextureBytesUpperBound(
    const WGPUTexelCopyBufferLayout& aLayout, const WGPUExtent3D& aExtent,
    WGPUTextureFormat aFormat, WGPUTextureAspect aAspect) {
  if (aExtent.depthOrArrayLayers == 0) {
    return 0;
  }

  const TexelBlockInfo blockInfo = GetTexelBlockInfoForCopy(aFormat, aAspect);
  if (blockInfo.byteSize == 0) {
    return 0;
  }

  const uint32_t widthInBlocks = aExtent.width / blockInfo.width;
  const uint32_t heightInBlocks = aExtent.height / blockInfo.height;

  CheckedInt<size_t> requiredBytes = 0;
  if (aExtent.depthOrArrayLayers > 1) {
    requiredBytes = CheckedInt<size_t>(aLayout.bytesPerRow) *
                    aLayout.rowsPerImage * (aExtent.depthOrArrayLayers - 1);
  }

  if (heightInBlocks != 0) {
    const CheckedInt<size_t> lastRowBytes =
        CheckedInt<size_t>(widthInBlocks) * blockInfo.byteSize;
    const CheckedInt<size_t> lastImageBytes =
        CheckedInt<size_t>(aLayout.bytesPerRow) * (heightInBlocks - 1) +
        lastRowBytes;
    requiredBytes += lastImageBytes;
  }

  return requiredBytes.isValid() ? requiredBytes.value() : 0;
}

}  // namespace mozilla::webgpu
