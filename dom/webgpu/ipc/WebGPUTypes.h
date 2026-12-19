/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WEBGPU_TYPES_H_
#define WEBGPU_TYPES_H_

#include <cstdint>

#include "ipc/IPCMessageUtils.h"
#include "mozilla/GfxMessageUtils.h"
#include "mozilla/Maybe.h"
#include "mozilla/layers/LayersSurfaces.h"
#include "nsString.h"

namespace mozilla::webgpu {

using RawId = uint64_t;
using BufferAddress = uint64_t;

enum class WebGPUCompilationMessageType { Error, Warning, Info };

// TODO: Better name? CompilationMessage alread taken by the dom object.
/// The serializable counterpart of the dom object CompilationMessage.
struct WebGPUCompilationMessage {
  nsString message;
  uint64_t lineNum = 0;
  uint64_t linePos = 0;
  // In utf16 code units.
  uint64_t offset = 0;
  // In utf16 code units.
  uint64_t length = 0;
  WebGPUCompilationMessageType messageType =
      WebGPUCompilationMessageType::Error;
};

struct WireHandle {
  uint32_t mId = 0;
  uint32_t mGeneration = 0;
};

struct SwapChainDescriptor {
  WireHandle mDevice;
  gfx::IntSize mSize;
  gfx::SurfaceFormat mSurfaceFormat = gfx::SurfaceFormat::UNKNOWN;
  uint32_t mTextureFormat = 0;
  uint32_t mUsage = 0;
  nsTArray<uint32_t> mViewFormats;
  bool mUseSharedTexture = false;
};

struct ExternalTextureSourceLayout {
  bool mValid = false;
  bool mRgbConverted = false;
  uint32_t mTextureFormat = 0;
  gfx::IntSize mTextureSize;
  uint32_t mPlaneCount = 0;
  std::array<uint32_t, 2> mViewFormats = {0, 0};
  std::array<uint32_t, 2> mViewAspects = {0, 0};
  gfx::YUVRangedColorSpace mColorSpace = gfx::YUVRangedColorSpace::GbrIdentity;
};

}  // namespace mozilla::webgpu

namespace IPC {

DEFINE_IPC_SERIALIZER_WITH_FIELDS(mozilla::webgpu::WireHandle, mId,
                                  mGeneration);

DEFINE_IPC_SERIALIZER_WITH_FIELDS(mozilla::webgpu::SwapChainDescriptor,
                                  mDevice, mSize, mSurfaceFormat,
                                  mTextureFormat, mUsage, mViewFormats,
                                  mUseSharedTexture);

DEFINE_IPC_SERIALIZER_WITH_FIELDS(mozilla::webgpu::ExternalTextureSourceLayout,
                                  mValid, mRgbConverted, mTextureFormat,
                                  mTextureSize, mPlaneCount, mViewFormats,
                                  mViewAspects, mColorSpace);

}  // namespace IPC

#endif  // WEBGPU_TYPES_H_
