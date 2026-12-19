/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GPU_TextureUtils_H_
#define GPU_TextureUtils_H_

#include <cstddef>
#include <cstdint>

#include "dawn/webgpu.h"

namespace mozilla::webgpu {

struct TexelBlockInfo {
  uint32_t byteSize;
  uint32_t width;
  uint32_t height;
};

TexelBlockInfo GetTexelBlockInfoForCopy(WGPUTextureFormat aFormat,
                                        WGPUTextureAspect aAspect);

size_t EstimateWriteTextureBytesUpperBound(
    const WGPUTexelCopyBufferLayout& aLayout, const WGPUExtent3D& aExtent,
    WGPUTextureFormat aFormat, WGPUTextureAspect aAspect);

}  // namespace mozilla::webgpu

#endif  // GPU_TextureUtils_H_
