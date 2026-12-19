/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GPU_UTIL_H_
#define GPU_UTIL_H_

#include <vector>

#include "dawn/webgpu.h"
#include "mozilla/dom/TypedArray.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/webgpu/WebGPUTypes.h"
#include "nsTArray.h"

namespace mozilla {
class ErrorResult;

namespace dom {
struct GPUComputePassDescriptor;
enum class PredefinedColorSpace : uint8_t;
template <typename T>
class Sequence;
using GPUExtent3D = RangeEnforcedUnsignedLongSequenceOrGPUExtent3DDict;
using OwningGPUExtent3D =
    OwningRangeEnforcedUnsignedLongSequenceOrGPUExtent3DDict;
}  // namespace dom
namespace webgpu {

class DawnString final {
 public:
  explicit DawnString(const nsAString& aWide) {
    if (!aWide.IsEmpty()) {
      CopyUTF16toUTF8(aWide, mNarrow);
    }
  }
  explicit DawnString(const nsACString& aNarrow) : mNarrow(aNarrow) {}

  DawnString(const DawnString&) = delete;
  DawnString& operator=(const DawnString&) = delete;

  WGPUStringView Get() const {
    WGPUStringView view;
    view.data = mNarrow.get();
    view.length = mNarrow.Length();
    return view;
  }

 private:
  nsCString mNarrow;
};

nsCString ToCString(WGPUStringView aView);
nsString ToString(WGPUStringView aView);

WGPUExtent3D ConvertExtent(const dom::GPUExtent3D& aExtent);
WGPUExtent3D ConvertExtent(const dom::OwningGPUExtent3D& aExtent);

WGPUOrigin3D ConvertOrigin(
    const dom::RangeEnforcedUnsignedLongSequenceOrGPUOrigin3DDict& aOrigin);
WGPUOrigin3D ConvertOrigin(
    const dom::OwningRangeEnforcedUnsignedLongSequenceOrGPUOrigin3DDict&
        aOrigin);
WGPUOrigin3D ConvertOrigin(
    const dom::OwningRangeEnforcedUnsignedLongSequenceOrGPUOrigin2DDict&
        aOrigin);

WGPUColor ConvertColor(const dom::OwningDoubleSequenceOrGPUColorDict& aColor);
WGPUColor ConvertColor(const dom::DoubleSequenceOrGPUColorDict& aColor);

template <typename T>
WGPUPassTimestampWrites ConvertPassTimestampWrites(const T& aWrites) {
  WGPUPassTimestampWrites writes = WGPU_PASS_TIMESTAMP_WRITES_INIT;
  writes.querySet = aWrites.mQuerySet->template GetHandle<WGPUQuerySet>();
  if (aWrites.mBeginningOfPassWriteIndex.WasPassed()) {
    writes.beginningOfPassWriteIndex =
        aWrites.mBeginningOfPassWriteIndex.Value();
  }
  if (aWrites.mEndOfPassWriteIndex.WasPassed()) {
    writes.endOfPassWriteIndex = aWrites.mEndOfPassWriteIndex.Value();
  }
  return writes;
}

WGPUTexelCopyTextureInfo ConvertTexelCopyTexture(
    const dom::GPUTexelCopyTextureInfo& aCopy);
const char* ConvertTexelCopyBufferLayout(
    const dom::GPUTexelCopyBufferLayout& aLayout,
    WGPUTexelCopyBufferLayout* aOut);
const char* ConvertTexelCopyBuffer(const dom::GPUTexelCopyBufferInfo& aCopy,
                                   WGPUTexelCopyBufferInfo* aOut);

class MOZ_STACK_CLASS ConvertTextureDescriptor final {
 public:
  explicit ConvertTextureDescriptor(const dom::GPUTextureDescriptor& aDesc);

  ConvertTextureDescriptor(const ConvertTextureDescriptor&) = delete;
  ConvertTextureDescriptor& operator=(const ConvertTextureDescriptor&) = delete;

  const WGPUTextureDescriptor* Get() const { return &mDesc; }

 private:
  DawnString mLabel;
  std::vector<WGPUTextureFormat> mViewFormats;
  WGPUTextureDescriptor mDesc = WGPU_TEXTURE_DESCRIPTOR_INIT;
};

WGPUMultisampleState ConvertMultisampleState(
    const dom::GPUMultisampleState& aDesc);

WGPUBlendComponent ConvertBlendComponent(const dom::GPUBlendComponent& aDesc);

WGPUStencilFaceState ConvertStencilFaceState(
    const dom::GPUStencilFaceState& aDesc);

WGPUDepthStencilState ConvertDepthStencilState(
    const dom::GPUDepthStencilState& aDesc);

mozilla::Maybe<mozilla::Buffer<uint32_t>> GetDynamicOffsetsFromArray(
    const dom::Uint32Array& aDynamicOffsetsData,
    uint64_t aDynamicOffsetsDataStart, uint64_t aDynamicOffsetsDataLength,
    ErrorResult& aRv);

}  // namespace webgpu
}  // namespace mozilla

#endif  // GPU_UTIL_H_
