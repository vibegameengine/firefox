/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Queue.h"

#include <algorithm>
#include <vector>

#include "CommandBuffer.h"
#include "CommandEncoder.h"
#include "Device.h"
#include "ExternalTexture.h"
#include "PromiseHelpers.h"
#include "TextureUtils.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnEnums.h"
#include "mozilla/Casting.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/BufferSourceBinding.h"
#include "mozilla/dom/HTMLCanvasElement.h"
#include "mozilla/dom/HTMLImageElement.h"
#include "mozilla/dom/HTMLVideoElement.h"
#include "mozilla/dom/ImageBitmap.h"
#include "mozilla/dom/OffscreenCanvas.h"
#include "mozilla/dom/VideoFrame.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/PromiseNativeHandler.h"
#include "mozilla/dom/UnionTypes.h"
#include "mozilla/dom/WebGLTexelConversions.h"
#include "mozilla/dom/WebGLTypes.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/gfx/Swizzle.h"
#include "mozilla/ipc/SharedMemoryHandle.h"
#include "mozilla/ipc/SharedMemoryMapping.h"
#include "nsLayoutUtils.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(Queue, mParent)
GPU_IMPL_JS_WRAP(Queue)

Queue::Queue(Device* const aParent, WGPUQueue aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuQueueRelease),
      ChildOf(aParent) {}

Queue::~Queue() = default;

struct ExternalTextureWorkDoneHandler : dom::PromiseNativeHandler {
  NS_DECL_ISUPPORTS

  explicit ExternalTextureWorkDoneHandler(
      nsTArray<RefPtr<ExternalTexture>>&& aExternalTextures,
      uint64_t aSubmissionId)
      : mExternalTextures(std::move(aExternalTextures)),
        mSubmissionId(aSubmissionId) {}

  void ResolvedCallback(JSContext* aCx, JS::Handle<JS::Value> aValue,
                        ErrorResult& aRv) override {
    for (const auto& externalTexture : mExternalTextures) {
      externalTexture->OnSubmittedWorkDone(mSubmissionId);
    }
  }
  void RejectedCallback(JSContext* aCx, JS::Handle<JS::Value> aValue,
                        ErrorResult& aRv) override {
    MOZ_ASSERT_UNREACHABLE("Work done promise should not be rejected");
  }

 private:
  ~ExternalTextureWorkDoneHandler() = default;
  // We must hold a strong reference to the external textures to ensure that
  // they are not released before all work involving them is done.
  const nsTArray<RefPtr<ExternalTexture>> mExternalTextures;
  const uint64_t mSubmissionId;
};

NS_IMPL_ISUPPORTS0(ExternalTextureWorkDoneHandler)

void Queue::Submit(
    const dom::Sequence<OwningNonNull<CommandBuffer>>& aCommandBuffers) {
  std::vector<WGPUCommandBuffer> list;
  list.reserve(aCommandBuffers.Length());
  nsTArray<RefPtr<ExternalTexture>> externalTextures;
  for (uint32_t i = 0; i < aCommandBuffers.Length(); ++i) {
    for (const auto& externalTexture :
         aCommandBuffers[i]->GetExternalTextures()) {
      if (externalTexture->IsExpired()) {
        mParent->InjectValidationError("External texture is expired");
        return;
      }
    }
    externalTextures.AppendElements(aCommandBuffers[i]->GetExternalTextures());
    list.push_back(aCommandBuffers[i]->Commit());
  }

  wgpuQueueSubmit(GetHandle<WGPUQueue>(), list.size(), list.data());
  GetChild()->ScheduleDawnFlush();

  if (!externalTextures.IsEmpty()) {
    for (const auto& externalTexture : externalTextures) {
      externalTexture->OnSubmit(mNextExternalTextureSubmissionIndex);
    }
    ErrorResult rv;
    RefPtr<dom::Promise> promise = OnSubmittedWorkDone(rv);
    // Without this promise we have no way of knowing when work involving the
    // external textures is done. This would lead to us holding on to the
    // external texture's resources indefinitely, which we don't want.
    // The alternative of releasing the resources immediately is unacceptable
    // while there is still pending work, so just crash.
    MOZ_RELEASE_ASSERT(promise);
    RefPtr<ExternalTextureWorkDoneHandler> handler =
        new ExternalTextureWorkDoneHandler(std::move(externalTextures),
                                           mNextExternalTextureSubmissionIndex);
    promise->AppendNativeHandler(handler);

    mNextExternalTextureSubmissionIndex++;
  }
}

already_AddRefed<dom::Promise> Queue::OnSubmittedWorkDone(ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  wgpuQueueOnSubmittedWorkDone(
      GetHandle<WGPUQueue>(),
      vge::webgpu::OnceCallback<WGPUQueueWorkDoneCallbackInfo>(
          [promise](WGPUQueueWorkDoneStatus, WGPUStringView) {
            promise::MaybeResolveWithUndefined(RefPtr(promise));
          }));
  GetChild()->ScheduleDawnFlush();

  return promise.forget();
}

void Queue::WriteBuffer(
    const Buffer& aBuffer, uint64_t aBufferOffset,
    const dom::MaybeSharedArrayBufferOrMaybeSharedArrayBufferView& aData,
    uint64_t aDataOffset, const dom::Optional<uint64_t>& aSize,
    ErrorResult& aRv) {
  size_t elementByteSize = 1;
  if (aData.IsArrayBufferView()) {
    auto type = aData.GetAsArrayBufferView().Type();
    if (type != JS::Scalar::MaxTypedArrayViewType) {
      elementByteSize = byteSize(type);
    }
  }
  dom::ProcessTypedArraysFixed(aData, [&, elementByteSize](
                                          const Span<const uint8_t>& aData) {
    WriteBufferBytes(aBuffer, aBufferOffset, aData, elementByteSize,
                     aDataOffset, aSize, aRv);
  });
}

void Queue::WriteBuffer(const Buffer& aBuffer, uint64_t aBufferOffset,
                        const dom::BufferSourceView& aData,
                        uint64_t aDataOffset,
                        const dom::Optional<uint64_t>& aSize,
                        ErrorResult& aRv) {
  WriteBufferBytes(aBuffer, aBufferOffset, aData.mBytes, aData.mElementSize,
                   aDataOffset, aSize, aRv);
}

void Queue::WriteBufferBytes(const Buffer& aBuffer, uint64_t aBufferOffset,
                             Span<const uint8_t> aData, size_t aElementSize,
                             uint64_t aDataOffset,
                             const dom::Optional<uint64_t>& aSize,
                             ErrorResult& aRv) {
  uint64_t byteLength = aData.Length();

  auto checkedByteOffset = CheckedInt<uint64_t>(aDataOffset) * aElementSize;
  if (!checkedByteOffset.isValid()) {
    aRv.ThrowOperationError("offset x element size overflows");
    return;
  }
  auto offset = checkedByteOffset.value();

  size_t size;
  if (aSize.WasPassed()) {
    const auto checkedByteSize =
        CheckedInt<size_t>(aSize.Value()) * aElementSize;
    if (!checkedByteSize.isValid()) {
      aRv.ThrowOperationError("write size x element size overflows");
      return;
    }
    size = checkedByteSize.value();
  } else {
    const auto checkedByteSize = CheckedInt<size_t>(byteLength) - offset;
    if (!checkedByteSize.isValid()) {
      aRv.ThrowOperationError("data byte length - offset underflows");
      return;
    }
    size = checkedByteSize.value();
  }

  auto checkedByteEnd = CheckedInt<uint64_t>(offset) + size;
  if (!checkedByteEnd.isValid() || checkedByteEnd.value() > byteLength) {
    aRv.ThrowOperationError(nsPrintfCString("Wrong data size %" PRIuPTR, size));
    return;
  }

  if (size % 4 != 0) {
    aRv.ThrowOperationError("Byte size must be a multiple of 4");
    return;
  }

  wgpuQueueWriteBuffer(GetHandle<WGPUQueue>(), aBuffer.GetHandle<WGPUBuffer>(),
                       aBufferOffset, aData.Elements() + offset, size);
  GetChild()->ScheduleDawnFlush();
}

void Queue::WriteTexture(
    const dom::GPUTexelCopyTextureInfo& aDestination,
    const dom::MaybeSharedArrayBufferOrMaybeSharedArrayBufferView& aData,
    const dom::GPUTexelCopyBufferLayout& aDataLayout,
    const dom::GPUExtent3D& aSize, ErrorResult& aRv) {
  const WGPUExtent3D extent = ConvertExtent(aSize);
  const WGPUTexelCopyTextureInfo destination =
      ConvertTexelCopyTexture(aDestination);
  WGPUTexelCopyBufferLayout layout;
  if (const char* error = ConvertTexelCopyBufferLayout(aDataLayout, &layout)) {
    mParent->InjectValidationError(error);
    return;
  }

  dom::ProcessTypedArraysFixed(aData, [&](const Span<const uint8_t>& aData) {
    if (layout.offset > aData.Length()) {
      mParent->InjectValidationError("Data offset is too large");
      return;
    }
    const uint8_t* data = aData.Elements() + layout.offset;
    const size_t available = aData.Length() - static_cast<size_t>(layout.offset);
    WGPUTexelCopyBufferLayout sentLayout = layout;
    sentLayout.offset = 0;
    const size_t upperBound = EstimateWriteTextureBytesUpperBound(
        sentLayout, extent,
        vge::webgpu::ToDawn(aDestination.mTexture->Format()),
        destination.aspect);
    const size_t size = std::min(available, upperBound);
    wgpuQueueWriteTexture(GetHandle<WGPUQueue>(), &destination, data, size,
                          &sentLayout, &extent);
    GetChild()->ScheduleDawnFlush();
  });
}

static WebGLTexelFormat ToWebGLTexelFormat(gfx::SurfaceFormat aFormat) {
  switch (aFormat) {
    case gfx::SurfaceFormat::B8G8R8A8:
    case gfx::SurfaceFormat::B8G8R8X8:
      return WebGLTexelFormat::BGRA8;
    case gfx::SurfaceFormat::R8G8B8A8:
    case gfx::SurfaceFormat::R8G8B8X8:
      return WebGLTexelFormat::RGBA8;
    default:
      return WebGLTexelFormat::FormatNotSupportingAnyConversion;
  }
}

static WebGLTexelFormat ToWebGLTexelFormat(dom::GPUTextureFormat aFormat) {
  // TODO: We need support for Rbg10a2unorm as well.
  switch (aFormat) {
    case dom::GPUTextureFormat::R8unorm:
      return WebGLTexelFormat::R8;
    case dom::GPUTextureFormat::R16float:
      return WebGLTexelFormat::R16F;
    case dom::GPUTextureFormat::R32float:
      return WebGLTexelFormat::R32F;
    case dom::GPUTextureFormat::Rg8unorm:
      return WebGLTexelFormat::RG8;
    case dom::GPUTextureFormat::Rg16float:
      return WebGLTexelFormat::RG16F;
    case dom::GPUTextureFormat::Rg32float:
      return WebGLTexelFormat::RG32F;
    case dom::GPUTextureFormat::Rgba8unorm:
    case dom::GPUTextureFormat::Rgba8unorm_srgb:
      return WebGLTexelFormat::RGBA8;
    case dom::GPUTextureFormat::Bgra8unorm:
    case dom::GPUTextureFormat::Bgra8unorm_srgb:
      return WebGLTexelFormat::BGRA8;
    case dom::GPUTextureFormat::Rgba16float:
      return WebGLTexelFormat::RGBA16F;
    case dom::GPUTextureFormat::Rgba32float:
      return WebGLTexelFormat::RGBA32F;
    default:
      return WebGLTexelFormat::FormatNotSupportingAnyConversion;
  }
}

void Queue::CopyExternalImageToTexture(
    const dom::GPUCopyExternalImageSourceInfo& aSource,
    const dom::GPUCopyExternalImageDestInfo& aDestination,
    const dom::GPUExtent3D& aCopySize, ErrorResult& aRv) {
  if (aSource.mOrigin.IsRangeEnforcedUnsignedLongSequence()) {
    auto seq = aSource.mOrigin.GetAsRangeEnforcedUnsignedLongSequence();
    if (seq.Length() > 2) {
      aRv.ThrowTypeError("`origin` must have a sequence size of 2 or less");
      return;
    }
  }

  const auto dstFormat = ToWebGLTexelFormat(aDestination.mTexture->Format());
  if (dstFormat == WebGLTexelFormat::FormatNotSupportingAnyConversion) {
    aRv.ThrowInvalidStateError("Unsupported destination format");
    return;
  }

  uint32_t surfaceFlags = nsLayoutUtils::SFE_ALLOW_NON_PREMULT;
  if (aSource.mSource.GetType() ==
          decltype(aSource.mSource)::Type::eHTMLImageElement &&
      aDestination.mPremultipliedAlpha) {
    surfaceFlags = 0;
  }
  SurfaceFromElementResult sfeResult;
  switch (aSource.mSource.GetType()) {
    case decltype(aSource.mSource)::Type::eImageBitmap: {
      const auto& bitmap = aSource.mSource.GetAsImageBitmap();
      if (bitmap->IsClosed()) {
        aRv.ThrowInvalidStateError("Detached ImageBitmap");
        return;
      }

      sfeResult = nsLayoutUtils::SurfaceFromImageBitmap(bitmap, surfaceFlags);
      break;
    }
    case decltype(aSource.mSource)::Type::eHTMLImageElement: {
      const auto& image = aSource.mSource.GetAsHTMLImageElement();
      if (image->NaturalWidth() == 0 || image->NaturalHeight() == 0) {
        aRv.ThrowInvalidStateError("Zero-sized HTMLImageElement");
        return;
      }

      sfeResult = nsLayoutUtils::SurfaceFromElement(image, surfaceFlags);
      break;
    }
    case decltype(aSource.mSource)::Type::eHTMLVideoElement: {
      const auto& video = aSource.mSource.GetAsHTMLVideoElement();
      if (video->VideoWidth() == 0 || video->VideoHeight() == 0) {
        aRv.ThrowInvalidStateError("Zero-sized HTMLVideoElement");
        return;
      }

      sfeResult = nsLayoutUtils::SurfaceFromElement(video, surfaceFlags);
      break;
    }
    case decltype(aSource.mSource)::Type::eVideoFrame: {
      const auto& videoFrame = aSource.mSource.GetAsVideoFrame();
      if (videoFrame->CodedWidth() == 0 || videoFrame->CodedHeight() == 0) {
        aRv.ThrowInvalidStateError("Zero-sized VideoFrame");
        return;
      }

      sfeResult = nsLayoutUtils::SurfaceFromVideoFrame(videoFrame, surfaceFlags);
      break;
    }
    case decltype(aSource.mSource)::Type::eHTMLCanvasElement: {
      MOZ_ASSERT(NS_IsMainThread());

      const auto& canvas = aSource.mSource.GetAsHTMLCanvasElement();
      if (canvas->Width() == 0 || canvas->Height() == 0) {
        aRv.ThrowInvalidStateError("Zero-sized HTMLCanvasElement");
        return;
      }

      sfeResult = nsLayoutUtils::SurfaceFromElement(canvas, surfaceFlags);
      break;
    }
    case decltype(aSource.mSource)::Type::eOffscreenCanvas: {
      const auto& canvas = aSource.mSource.GetAsOffscreenCanvas();
      if (canvas->Width() == 0 || canvas->Height() == 0) {
        aRv.ThrowInvalidStateError("Zero-sized OffscreenCanvas");
        return;
      }

      sfeResult =
          nsLayoutUtils::SurfaceFromOffscreenCanvas(canvas, surfaceFlags);
      break;
    }
  }

  if (!sfeResult.mCORSUsed) {
    nsIGlobalObject* global = mParent->GetRelevantGlobal();
    nsIPrincipal* dstPrincipal = global ? global->PrincipalOrNull() : nullptr;
    if (!sfeResult.mPrincipal || !dstPrincipal ||
        !dstPrincipal->Subsumes(sfeResult.mPrincipal)) {
      aRv.ThrowSecurityError("Cross-origin elements require CORS!");
      return;
    }
  }

  if (sfeResult.mIsWriteOnly) {
    aRv.ThrowSecurityError("Write only source data not supported!");
    return;
  }

  RefPtr<gfx::SourceSurface> surface = sfeResult.GetSourceSurface();
  if (!surface) {
    aRv.ThrowInvalidStateError("No surface available from source");
    return;
  }

  RefPtr<gfx::DataSourceSurface> dataSurface = surface->GetDataSurface();
  if (!dataSurface) {
    aRv.Throw(NS_ERROR_OUT_OF_MEMORY);
    return;
  }

  bool srcPremultiplied;
  switch (sfeResult.mAlphaType) {
    case gfxAlphaType::Premult:
      srcPremultiplied = true;
      break;
    case gfxAlphaType::NonPremult:
      srcPremultiplied = false;
      break;
    case gfxAlphaType::Opaque:
      // No (un)premultiplication necessary so match the output.
      srcPremultiplied = aDestination.mPremultipliedAlpha;
      break;
  }

  const auto surfaceFormat = dataSurface->GetFormat();
  const auto srcFormat = ToWebGLTexelFormat(surfaceFormat);
  if (srcFormat == WebGLTexelFormat::FormatNotSupportingAnyConversion) {
    gfxCriticalError() << "Unsupported surface format from source "
                       << surfaceFormat;
    MOZ_CRASH();
  }

  gfx::DataSourceSurface::ScopedMap map(dataSurface,
                                        gfx::DataSourceSurface::READ);
  if (!map.IsMapped()) {
    aRv.ThrowInvalidStateError("Cannot map surface from source");
    return;
  }

  const WGPUExtent3D extent = ConvertExtent(aCopySize);
  if (extent.depthOrArrayLayers > 1) {
    aRv.ThrowOperationError("Depth is greater than 1");
    return;
  }

  uint32_t srcOriginX;
  uint32_t srcOriginY;
  if (aSource.mOrigin.IsRangeEnforcedUnsignedLongSequence()) {
    const auto& seq = aSource.mOrigin.GetAsRangeEnforcedUnsignedLongSequence();
    srcOriginX = seq.Length() > 0 ? seq[0] : 0;
    srcOriginY = seq.Length() > 1 ? seq[1] : 0;
  } else if (aSource.mOrigin.IsGPUOrigin2DDict()) {
    const auto& dict = aSource.mOrigin.GetAsGPUOrigin2DDict();
    srcOriginX = dict.mX;
    srcOriginY = dict.mY;
  } else {
    MOZ_CRASH("Unexpected origin type!");
  }

  const auto checkedMaxWidth = CheckedInt<uint32_t>(srcOriginX) + extent.width;
  const auto checkedMaxHeight =
      CheckedInt<uint32_t>(srcOriginY) + extent.height;
  if (!checkedMaxWidth.isValid() || !checkedMaxHeight.isValid()) {
    aRv.ThrowOperationError("Offset and copy size exceed integer bounds");
    return;
  }

  const gfx::IntSize surfaceSize = dataSurface->GetSize();
  const auto surfaceWidth = AssertedCast<uint32_t>(surfaceSize.width);
  const auto surfaceHeight = AssertedCast<uint32_t>(surfaceSize.height);
  if (surfaceWidth < checkedMaxWidth.value() ||
      surfaceHeight < checkedMaxHeight.value()) {
    aRv.ThrowOperationError("Offset and copy size exceed surface bounds");
    return;
  }

  const auto dstWidth = extent.width;
  const auto dstHeight = extent.height;
  if (dstWidth == 0 || dstHeight == 0) {
    aRv.ThrowOperationError("Destination size is empty");
    return;
  }

  const TexelBlockInfo blockInfo = GetTexelBlockInfoForCopy(
      vge::webgpu::ToDawn(aDestination.mTexture->Format()),
      WGPUTextureAspect_All);
  if (blockInfo.byteSize == 0 || blockInfo.width != 1) {
    mParent->InjectValidationError("Invalid destination format");
    return;
  }

  const auto dstStride =
      CheckedInt<uint32_t>(extent.width) * blockInfo.byteSize;
  if (!dstStride.isValid()) {
    aRv.Throw(NS_ERROR_OUT_OF_MEMORY);
    return;
  }
  const auto dstByteLength =
      CheckedInt<size_t>(dstStride.value()) * extent.height;
  if (!dstByteLength.isValid()) {
    aRv.Throw(NS_ERROR_OUT_OF_MEMORY);
    return;
  }

  const int32_t pixelSize = gfx::BytesPerPixel(surfaceFormat);
  const auto* srcBegin =
      map.GetData() + srcOriginX * pixelSize + srcOriginY * map.GetStride();
  const auto srcStride = AssertedCast<uint32_t>(map.GetStride());
  auto dstStrideVal = dstStride.value();

  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.offset = 0;
  layout.rowsPerImage = dstHeight;
  const WGPUTexelCopyTextureInfo destination =
      ConvertTexelCopyTexture(aDestination);

  const bool exactAlphaFormat =
      surfaceFormat == gfx::SurfaceFormat::B8G8R8A8 ||
      surfaceFormat == gfx::SurfaceFormat::R8G8B8A8;
  if (exactAlphaFormat && srcFormat == dstFormat &&
      srcPremultiplied == aDestination.mPremultipliedAlpha && !aSource.mFlipY) {
    layout.bytesPerRow = srcStride;
    const size_t dataSize =
        static_cast<size_t>(srcStride) * (dstHeight - 1) + dstStrideVal;
    wgpuQueueWriteTexture(GetHandle<WGPUQueue>(), &destination, srcBegin,
                          dataSize, &layout, &extent);
    GetChild()->ScheduleDawnFlush();
    return;
  }

  uint8_t* dstBegin = GetChild()->AcquireUploadScratch(dstByteLength.value());
  if (!dstBegin) {
    aRv.Throw(NS_ERROR_OUT_OF_MEMORY);
    return;
  }

  const bool canSimd =
      (srcFormat == WebGLTexelFormat::BGRA8 ||
       srcFormat == WebGLTexelFormat::RGBA8) &&
      (dstFormat == WebGLTexelFormat::BGRA8 ||
       dstFormat == WebGLTexelFormat::RGBA8) &&
      dstWidth <= static_cast<uint32_t>(INT32_MAX / 4) &&
      dstHeight <= static_cast<uint32_t>(INT32_MAX) &&
      srcStride <= static_cast<uint32_t>(INT32_MAX);
  bool convertedOk = false;
  if (canSimd) {
    const gfx::SurfaceFormat dstSurfaceFormat =
        dstFormat == WebGLTexelFormat::RGBA8 ? gfx::SurfaceFormat::R8G8B8A8
                                             : gfx::SurfaceFormat::B8G8R8A8;
    const gfx::IntSize copyIntSize(static_cast<int32_t>(dstWidth),
                                   static_cast<int32_t>(dstHeight));
    const int32_t srcStrideInt = static_cast<int32_t>(srcStride);
    const int32_t dstStrideInt = static_cast<int32_t>(dstStrideVal);
    if (srcPremultiplied == aDestination.mPremultipliedAlpha) {
      convertedOk =
          aSource.mFlipY
              ? gfx::SwizzleYFlipData(srcBegin, srcStrideInt, surfaceFormat,
                                      dstBegin, dstStrideInt, dstSurfaceFormat,
                                      copyIntSize)
              : gfx::SwizzleData(srcBegin, srcStrideInt, surfaceFormat,
                                 dstBegin, dstStrideInt, dstSurfaceFormat,
                                 copyIntSize);
    } else if (exactAlphaFormat && !srcPremultiplied) {
      convertedOk =
          aSource.mFlipY
              ? gfx::PremultiplyYFlipData(srcBegin, srcStrideInt, surfaceFormat,
                                          dstBegin, dstStrideInt,
                                          dstSurfaceFormat, copyIntSize)
              : gfx::PremultiplyData(srcBegin, srcStrideInt, surfaceFormat,
                                     dstBegin, dstStrideInt, dstSurfaceFormat,
                                     copyIntSize);
    } else if (exactAlphaFormat && srcPremultiplied) {
      if (!aSource.mFlipY) {
        convertedOk = gfx::UnpremultiplyData(srcBegin, srcStrideInt,
                                             surfaceFormat, dstBegin,
                                             dstStrideInt, dstSurfaceFormat,
                                             copyIntSize);
      } else if (auto rowFn =
                     gfx::UnpremultiplyRow(surfaceFormat, dstSurfaceFormat)) {
        for (uint32_t y = 0; y < dstHeight; ++y) {
          const uint8_t* srcRow =
              srcBegin + static_cast<size_t>(dstHeight - 1 - y) * srcStride;
          uint8_t* dstRow = dstBegin + static_cast<size_t>(y) * dstStrideVal;
          rowFn(srcRow, dstRow, copyIntSize.width);
        }
        convertedOk = true;
      }
    }
  }
  if (!convertedOk) {
    const auto srcOriginPos = gl::OriginPos::TopLeft;
    const auto dstOriginPos =
        aSource.mFlipY ? gl::OriginPos::BottomLeft : gl::OriginPos::TopLeft;
    bool wasTrivial;
    if (!ConvertImage(dstWidth, dstHeight, srcBegin, srcStride, srcOriginPos,
                      srcFormat, srcPremultiplied, dstBegin, dstStrideVal,
                      dstOriginPos, dstFormat, aDestination.mPremultipliedAlpha,
                      dom::PredefinedColorSpace::Srgb,
                      dom::PredefinedColorSpace::Srgb, &wasTrivial)) {
      MOZ_ASSERT_UNREACHABLE("ConvertImage failed!");
      aRv.ThrowInvalidStateError(
          nsPrintfCString("Failed to convert source to destination format "
                          "(%i/%i), please file a bug!",
                          (int)srcFormat, (int)dstFormat));
      return;
    }
  }

  layout.bytesPerRow = dstStrideVal;
  wgpuQueueWriteTexture(GetHandle<WGPUQueue>(), &destination, dstBegin,
                        dstByteLength.value(), &layout, &extent);
  GetChild()->ScheduleDawnFlush();
}

}  // namespace mozilla::webgpu
