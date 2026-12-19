/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Buffer.h"

#include <algorithm>
#include <cstring>

#include "Device.h"
#include "PromiseHelpers.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "js/ArrayBuffer.h"
#include "js/RootingAPI.h"
#include "mozilla/HoldDropJSObjects.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/ScriptSettings.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "nsContentUtils.h"
#include "nsWrapperCache.h"
#include "vge/webgpu/VgeDawnCallback.h"

namespace mozilla::webgpu {

namespace {

constexpr uint64_t kGuaranteedBufferOOMSize = WGPU_WHOLE_MAP_SIZE - 1u;

}

GPU_IMPL_JS_WRAP(Buffer)

NS_IMPL_CYCLE_COLLECTION_CLASS(Buffer)
NS_IMPL_CYCLE_COLLECTION_UNLINK_BEGIN(Buffer)
  tmp->Cleanup();
  NS_IMPL_CYCLE_COLLECTION_UNLINK(mParent)
  NS_IMPL_CYCLE_COLLECTION_UNLINK_PRESERVED_WRAPPER
NS_IMPL_CYCLE_COLLECTION_UNLINK_END
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_BEGIN(Buffer)
  NS_IMPL_CYCLE_COLLECTION_TRAVERSE(mParent)
NS_IMPL_CYCLE_COLLECTION_TRAVERSE_END
NS_IMPL_CYCLE_COLLECTION_TRACE_BEGIN(Buffer)
  NS_IMPL_CYCLE_COLLECTION_TRACE_PRESERVED_WRAPPER
  for (uint32_t i = 0; i < tmp->mViews.Length(); ++i) {
    NS_IMPL_CYCLE_COLLECTION_TRACE_JS_MEMBER_CALLBACK(mViews[i].mArrayBuffer)
  }
NS_IMPL_CYCLE_COLLECTION_TRACE_END

Buffer::Buffer(Device* const aParent, WGPUBuffer aHandle, uint64_t aSize,
               uint32_t aUsage)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuBufferRelease),
      ChildOf(aParent),
      mSize(aSize),
      mUsage(aUsage) {
  mozilla::HoldJSObjects(this);
}

Buffer::~Buffer() {
  Cleanup();
  mozilla::DropJSObjects(this);
}

already_AddRefed<Buffer> Buffer::Create(Device* aDevice,
                                        const dom::GPUBufferDescriptor& aDesc,
                                        ErrorResult& aRv) {
  if (aDesc.mMappedAtCreation && aDesc.mSize % 4 != 0) {
    aRv.ThrowRangeError(nsPrintfCString(
        "createBuffer failed, size (%" PRIu64
        ") is not a multiple of 4 when mappedAtCreation == true",
        aDesc.mSize));
    return nullptr;
  }

  DawnString label(aDesc.mLabel);
  WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.usage = aDesc.mUsage;
  desc.size = aDesc.mSize;
  desc.mappedAtCreation = aDesc.mMappedAtCreation;

  const bool isMappable =
      (aDesc.mUsage & (dom::GPUBufferUsage_Binding::MAP_READ |
                       dom::GPUBufferUsage_Binding::MAP_WRITE)) ||
      aDesc.mMappedAtCreation;
  if (isMappable) {
    desc.size = std::min(desc.size, kGuaranteedBufferOOMSize);
  }

  WGPUBuffer handle =
      wgpuDeviceCreateBuffer(aDevice->GetHandle<WGPUDevice>(), &desc);
  if (!handle) {
    aRv.ThrowRangeError(nsPrintfCString(
        "createBuffer failed, size (%" PRIu64
        ") is too large for the implementation when mappedAtCreation == true",
        aDesc.mSize));
    return nullptr;
  }

  RefPtr<Buffer> buffer =
      new Buffer(aDevice, handle, aDesc.mSize, aDesc.mUsage);
  buffer->SetLabel(aDesc.mLabel);
  aDevice->TrackBuffer(buffer.get());
  return buffer.forget();
}

void Buffer::Cleanup() {
  if (!mValid) {
    return;
  }
  mValid = false;

  if (!mViews.IsEmpty()) {
    dom::AutoJSAPI jsapi;
    if (jsapi.Init(mParent->GetRelevantGlobal())) {
      IgnoredErrorResult rv;
      DetachArrayBuffers(jsapi.cx(), rv);
    }
    mViews.Clear();
  }

  mParent->UntrackBuffer(this);
}

already_AddRefed<dom::Promise> Buffer::MapAsync(
    uint32_t aMode, uint64_t aOffset, const dom::Optional<uint64_t>& aSize,
    ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  uint64_t sizeDefaulted = 0;
  if (aSize.WasPassed()) {
    sizeDefaulted = aSize.Value();
  } else if (aOffset <= mSize) {
    sizeDefaulted = mSize - aOffset;
  }
  const size_t mapOffset =
      static_cast<size_t>(std::min(aOffset, kGuaranteedBufferOOMSize));
  const size_t mapSize =
      static_cast<size_t>(std::min(sizeDefaulted, kGuaranteedBufferOOMSize));

  wgpuBufferMapAsync(
      GetHandle<WGPUBuffer>(), aMode, mapOffset, mapSize,
      vge::webgpu::OnceCallback<WGPUBufferMapCallbackInfo>(
          [promise](WGPUMapAsyncStatus aStatus, WGPUStringView aMessage) {
            switch (aStatus) {
              case WGPUMapAsyncStatus_Success:
                promise::MaybeResolveWithUndefined(RefPtr(promise));
                return;
              case WGPUMapAsyncStatus_Error:
                promise::MaybeRejectWithOperationError(RefPtr(promise),
                                                       ToCString(aMessage));
                return;
              default:
                promise::MaybeRejectWithAbortError(RefPtr(promise),
                                                   ToCString(aMessage));
                return;
            }
          }));
  GetChild()->DawnFlush();

  return promise.forget();
}

void Buffer::GetMappedRange(JSContext* aCx, uint64_t aOffset,
                            const dom::Optional<uint64_t>& aSize,
                            JS::Rooted<JSObject*>* aObject, ErrorResult& aRv) {
  uint64_t sizeDefaulted = 0;
  if (aSize.WasPassed()) {
    sizeDefaulted = aSize.Value();
  } else if (aOffset <= mSize) {
    sizeDefaulted = mSize - aOffset;
  }
  const size_t rangeOffset =
      static_cast<size_t>(std::min(aOffset, kGuaranteedBufferOOMSize));
  const size_t rangeSize =
      static_cast<size_t>(std::min(sizeDefaulted, kGuaranteedBufferOOMSize));

  if (rangeSize > SIZE_MAX - rangeOffset) {
    aRv.ThrowOperationError("getMappedRange failed, offset + size overflows");
    return;
  }
  const size_t rangeEnd = rangeOffset + rangeSize;

  for (const auto& view : mViews) {
    if (rangeEnd > view.mOffset && rangeOffset < view.mRangeEnd) {
      aRv.ThrowOperationError(
          "getMappedRange range overlaps with a previously returned range");
      return;
    }
  }

  const void* data = wgpuBufferGetConstMappedRange(GetHandle<WGPUBuffer>(),
                                                   rangeOffset, rangeSize);
  if (!data) {
    GetChild()->ScheduleDawnFlush();
    aRv.ThrowOperationError("getMappedRange failed");
    return;
  }

  JS::Rooted<JSObject*> view(aCx, JS::NewArrayBuffer(aCx, rangeSize));
  if (!view) {
    aRv.NoteJSContextException(aCx);
    return;
  }
  if (rangeSize > 0) {
    size_t len = 0;
    bool isShared = false;
    uint8_t* dst = nullptr;
    JS::GetArrayBufferLengthAndData(view, &len, &isShared, &dst);
    if (dst && len >= rangeSize) {
      std::memcpy(dst, data, rangeSize);
    }
  }

  aObject->set(view);
  mViews.AppendElement(MappedView(rangeOffset, rangeEnd, *aObject));
}

void Buffer::DetachArrayBuffers(JSContext* aCx, ErrorResult& aRv) {
  bool detached = true;
  for (const auto& view : mViews) {
    JS::Rooted<JSObject*> rooted(aCx, view.mArrayBuffer);
    if (!JS::DetachArrayBuffer(aCx, rooted)) {
      detached = false;
    }
  }
  mViews.Clear();

  if (NS_WARN_IF(!detached)) {
    aRv.NoteJSContextException(aCx);
  }
}

void Buffer::Unmap(JSContext* aCx, ErrorResult& aRv) {
  WGPUBuffer handle = GetHandle<WGPUBuffer>();
  for (const auto& view : mViews) {
    const size_t rangeSize = view.mRangeEnd - view.mOffset;
    if (rangeSize == 0) {
      continue;
    }
    if (void* dst = wgpuBufferGetMappedRange(handle, view.mOffset, rangeSize)) {
      size_t len = 0;
      bool isShared = false;
      uint8_t* src = nullptr;
      JS::GetArrayBufferLengthAndData(view.mArrayBuffer, &len, &isShared, &src);
      if (src && len >= rangeSize) {
        std::memcpy(dst, src, rangeSize);
      }
    }
  }
  DetachArrayBuffers(aCx, aRv);
  wgpuBufferUnmap(handle);
  GetChild()->ScheduleDawnFlush();
}

void Buffer::Destroy(JSContext* aCx, ErrorResult& aRv) {
  DetachArrayBuffers(aCx, aRv);
  wgpuBufferDestroy(GetHandle<WGPUBuffer>());
  GetChild()->ScheduleDawnFlush();
  mParent->UntrackBuffer(this);
}

dom::GPUBufferMapState Buffer::MapState() const {
  switch (wgpuBufferGetMapState(GetHandle<WGPUBuffer>())) {
    case WGPUBufferMapState_Mapped:
      return dom::GPUBufferMapState::Mapped;
    case WGPUBufferMapState_Pending:
      return dom::GPUBufferMapState::Pending;
    default:
      return dom::GPUBufferMapState::Unmapped;
  }
}

}  // namespace mozilla::webgpu
