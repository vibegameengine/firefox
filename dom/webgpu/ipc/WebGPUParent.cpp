/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "WebGPUParent.h"

#include <d3d11.h>

#include <deque>
#include <memory>
#include <vector>

#include "ExternalTexture.h"
#include "dawn/dawn_proc_table.h"
#include "dawn/webgpu.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/gfx/DeviceManagerDx.h"
#include "mozilla/gfx/Logging.h"
#include "mozilla/layers/ImageDataSerializer.h"
#include "mozilla/layers/RemoteTextureMap.h"
#include "mozilla/layers/TextureHost.h"
#include "mozilla/webgpu/SharedTexture.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnWire.h"

namespace mozilla::webgpu {

namespace {

constexpr uint64_t kMaintainPeriodMs = 100;
constexpr uint64_t kBusyPollPeriodMs = 1;
constexpr uint64_t kWarmPollPeriodMs = 4;
constexpr uint32_t kBusyPollGraceTicks = 16;
constexpr uint32_t kWarmPollGraceTicks = 8;
constexpr uint32_t kCopyRowAlignment = 256;

const DawnProcTable& Procs() { return vge::webgpu::DawnServer::Procs(); }

std::optional<vge::webgpu::AdapterLuid> CompositorDeviceLuid() {
  const RefPtr<ID3D11Device> d3d11Device =
      gfx::DeviceManagerDx::Get()->GetCompositorDevice();
  if (!d3d11Device) {
    return std::nullopt;
  }
  RefPtr<IDXGIDevice> dxgiDevice;
  d3d11Device->QueryInterface((IDXGIDevice**)getter_AddRefs(dxgiDevice));
  if (!dxgiDevice) {
    return std::nullopt;
  }
  RefPtr<IDXGIAdapter> dxgiAdapter;
  dxgiDevice->GetAdapter(getter_AddRefs(dxgiAdapter));
  if (!dxgiAdapter) {
    return std::nullopt;
  }
  DXGI_ADAPTER_DESC desc;
  if (FAILED(dxgiAdapter->GetDesc(&desc))) {
    return std::nullopt;
  }
  return vge::webgpu::AdapterLuid{desc.AdapterLuid.LowPart,
                                  desc.AdapterLuid.HighPart};
}

struct Frame {
  WGPUTexture mTexture = nullptr;
  std::shared_ptr<SharedTexture> mShared;
};

struct PendingSwapChainDrop {
  layers::RemoteTextureTxnType mTxnType;
  layers::RemoteTextureTxnId mTxnId;
};

SwapChainDescriptor CopyDescriptor(const SwapChainDescriptor& aDesc) {
  SwapChainDescriptor copy;
  copy.mDevice = aDesc.mDevice;
  copy.mSize = aDesc.mSize;
  copy.mSurfaceFormat = aDesc.mSurfaceFormat;
  copy.mTextureFormat = aDesc.mTextureFormat;
  copy.mUsage = aDesc.mUsage;
  copy.mViewFormats = aDesc.mViewFormats.Clone();
  copy.mUseSharedTexture = aDesc.mUseSharedTexture;
  return copy;
}

}

class PresentationData final {
  NS_INLINE_DECL_REFCOUNTING(PresentationData)

 public:
  PresentationData(WGPUDevice aDevice, const SwapChainDescriptor& aDesc)
      : mDevice(aDevice),
        mQueue(Procs().deviceGetQueue(aDevice)),
        mDesc(CopyDescriptor(aDesc)),
        mBytesPerRow((static_cast<uint32_t>(aDesc.mSize.width) * 4 +
                      kCopyRowAlignment - 1) &
                     ~(kCopyRowAlignment - 1)),
        mBufferSize(static_cast<uint64_t>(mBytesPerRow) *
                    static_cast<uint32_t>(aDesc.mSize.height)) {
    Procs().deviceAddRef(mDevice);
    mViewFormats.reserve(mDesc.mViewFormats.Length());
    for (const uint32_t format : mDesc.mViewFormats) {
      mViewFormats.push_back(static_cast<WGPUTextureFormat>(format));
    }
  }

  WGPUTextureDescriptor TextureDescriptor() const {
    WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
    desc.usage = mDesc.mUsage;
    desc.dimension = WGPUTextureDimension_2D;
    desc.size = {static_cast<uint32_t>(mDesc.mSize.width),
                 static_cast<uint32_t>(mDesc.mSize.height), 1};
    desc.format = static_cast<WGPUTextureFormat>(mDesc.mTextureFormat);
    desc.mipLevelCount = 1;
    desc.sampleCount = 1;
    desc.viewFormatCount = mViewFormats.size();
    desc.viewFormats = mViewFormats.data();
    return desc;
  }

  WGPUBuffer TakeReadbackBuffer() {
    if (!mReadbackBuffers.empty()) {
      WGPUBuffer buffer = mReadbackBuffers.back();
      mReadbackBuffers.pop_back();
      return buffer;
    }
    WGPUBufferDescriptor desc = WGPU_BUFFER_DESCRIPTOR_INIT;
    desc.usage = WGPUBufferUsage_MapRead | WGPUBufferUsage_CopyDst;
    desc.size = mBufferSize;
    return Procs().deviceCreateBuffer(mDevice, &desc);
  }

  void ReturnReadbackBuffer(WGPUBuffer aBuffer) {
    mReadbackBuffers.push_back(aBuffer);
  }

  bool CopyToBuffer(WGPUTexture aTexture, WGPUBuffer aBuffer) {
    const DawnProcTable& procs = Procs();
    WGPUCommandEncoder encoder =
        procs.deviceCreateCommandEncoder(mDevice, nullptr);
    if (!encoder) {
      return false;
    }
    WGPUTexelCopyTextureInfo source = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
    source.texture = aTexture;
    WGPUTexelCopyBufferInfo destination = WGPU_TEXEL_COPY_BUFFER_INFO_INIT;
    destination.buffer = aBuffer;
    destination.layout.bytesPerRow = mBytesPerRow;
    destination.layout.rowsPerImage =
        static_cast<uint32_t>(mDesc.mSize.height);
    const WGPUExtent3D size = {static_cast<uint32_t>(mDesc.mSize.width),
                               static_cast<uint32_t>(mDesc.mSize.height), 1};
    procs.commandEncoderCopyTextureToBuffer(encoder, &source, &destination,
                                            &size);
    WGPUCommandBuffer commands = procs.commandEncoderFinish(encoder, nullptr);
    procs.commandEncoderRelease(encoder);
    if (!commands) {
      return false;
    }
    procs.queueSubmit(mQueue, 1, &commands);
    procs.commandBufferRelease(commands);
    return true;
  }

  void CopyRows(const uint8_t* aSrc, uint8_t* aDst, size_t aDstStride) const {
    const size_t bytesPerRow = static_cast<size_t>(mDesc.mSize.width) * 4;
    MOZ_RELEASE_ASSERT(aDstStride >= bytesPerRow);
    for (int32_t row = 0; row < mDesc.mSize.height; ++row) {
      memcpy(aDst, aSrc, bytesPerRow);
      if (bytesPerRow < aDstStride) {
        memset(aDst + bytesPerRow, 0, aDstStride - bytesPerRow);
      }
      aSrc += mBytesPerRow;
      aDst += aDstStride;
    }
  }

  const WGPUDevice mDevice;
  const WGPUQueue mQueue;
  const SwapChainDescriptor mDesc;
  const uint32_t mBytesPerRow;
  const uint64_t mBufferSize;

  std::unordered_map<uint32_t, Frame> mFrames;
  std::deque<std::shared_ptr<SharedTexture>> mRecycledSharedTextures;
  uint32_t mPendingReadbacks = 0;
  Maybe<PendingSwapChainDrop> mPendingDrop;

 private:
  ~PresentationData() {
    const DawnProcTable& procs = Procs();
    for (auto& entry : mFrames) {
      if (entry.second.mShared) {
        entry.second.mShared->EndAccess();
      }
      procs.textureRelease(entry.second.mTexture);
    }
    for (WGPUBuffer buffer : mReadbackBuffers) {
      procs.bufferRelease(buffer);
    }
    procs.queueRelease(mQueue);
    procs.deviceRelease(mDevice);
  }

  std::vector<WGPUTextureFormat> mViewFormats;
  std::vector<WGPUBuffer> mReadbackBuffers;
};

WebGPUParent::WebGPUParent(const dom::ContentParentId& aContentId)
    : mContentId(aContentId) {
  mTimer.Start(base::TimeDelta::FromMilliseconds(kMaintainPeriodMs), this,
               &WebGPUParent::MaintainDevices);
}

WebGPUParent::~WebGPUParent() = default;

vge::webgpu::DawnServer* WebGPUParent::Dawn() {
  if (!mDawn) {
    mDawn = std::make_unique<vge::webgpu::DawnServer>(
        [weak = WeakPtr<WebGPUParent>(this)](ipc::BigBuffer&& aBytes) {
          if (!weak || !weak->CanSend()) {
            return false;
          }
          return weak->SendDawnReturn(std::move(aBytes));
        },
        CompositorDeviceLuid());
  }
  return mDawn.get();
}

void WebGPUParent::MaintainDevices() {
  if (mDawn && mDawn->Tick()) {
    mIdlePolls = 0;
    SchedulePoll();
  }
}

void WebGPUParent::SchedulePoll() {
  if (mPollTimer.IsRunning()) {
    return;
  }
  const uint64_t delayMs =
      mIdlePolls < kBusyPollGraceTicks ? kBusyPollPeriodMs : kWarmPollPeriodMs;
  mPollTimer.Start(base::TimeDelta::FromMilliseconds(delayMs), this,
                   &WebGPUParent::Poll);
}

void WebGPUParent::Poll() {
  if (!mDawn) {
    return;
  }
  if (mDawn->Tick()) {
    mIdlePolls = 0;
    SchedulePoll();
    return;
  }
  if (++mIdlePolls < kWarmPollGraceTicks) {
    SchedulePoll();
  }
}

ipc::IPCResult WebGPUParent::RecvDawnInjectInstance(
    const WireHandle& aInstance) {
  if (!Dawn()->InjectInstance(aInstance.mId, aInstance.mGeneration)) {
    return IPC_FAIL(this, "Dawn instance injection failed");
  }
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvDawnCommands(ipc::BigBuffer&& aCommands) {
  if (!Dawn()->HandleCommands(
          std::span<const uint8_t>(aCommands.Data(), aCommands.Size()))) {
    return IPC_FAIL(this, "Dawn wire commands rejected");
  }
  if (Dawn()->Tick()) {
    mIdlePolls = 0;
    SchedulePoll();
  }
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvDawnRegisterShmem(
    uint64_t aId, ipc::MutableSharedMemoryHandle&& aHandle, uint64_t aSize) {
  constexpr uint64_t kMaxShmemBytes = 1024ULL * 1024 * 1024;
  if (aId == 0 || aSize == 0 || aSize > kMaxShmemBytes || !aHandle) {
    return IPC_FAIL(this, "Invalid Dawn shmem registration");
  }
  const size_t expected =
      ipc::shared_memory::PageAlignedSize(static_cast<size_t>(aSize));
  auto mapping = std::move(aHandle).Map();
  if (!mapping || mapping.Size() != expected) {
    return IPC_FAIL(this, "Failed to map Dawn shmem");
  }
  if (!Dawn()->RegisterShmem(aId, std::move(mapping),
                             static_cast<size_t>(aSize))) {
    return IPC_FAIL(this, "Failed to register Dawn shmem");
  }
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvDawnDeviceOrigin(const nsCString& aOrigin) {
  Dawn()->PushDeviceOrigin(std::string(aOrigin.get(), aOrigin.Length()));
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvSwapChainCreate(
    const layers::RemoteTextureOwnerId& aOwnerId,
    const SwapChainDescriptor& aDesc) {
  WGPUDevice device =
      Dawn()->GetDevice(aDesc.mDevice.mId, aDesc.mDevice.mGeneration);
  if (!device) {
    return IPC_FAIL(this, "Swap chain for an unknown device");
  }

  if (!mRemoteTextureOwner) {
    mRemoteTextureOwner =
        MakeRefPtr<layers::RemoteTextureOwnerClient>(OtherPid());
  }
  mRemoteTextureOwner->RegisterTextureOwner(aOwnerId);

  auto data = MakeRefPtr<PresentationData>(device, aDesc);
  if (!mPresentationDataMap.emplace(aOwnerId, data).second) {
    return IPC_FAIL(this, "Swap chain is already registered");
  }
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvSwapChainTexture(
    const layers::RemoteTextureOwnerId& aOwnerId, const WireHandle& aTexture) {
  const auto lookup = mPresentationDataMap.find(aOwnerId);
  if (lookup == mPresentationDataMap.end()) {
    return IPC_FAIL(this, "Texture for an unknown swap chain");
  }
  RefPtr<PresentationData> data = lookup->second;
  const WGPUTextureDescriptor desc = data->TextureDescriptor();

  Frame frame;
  if (data->mDesc.mUseSharedTexture) {
    std::shared_ptr<SharedTexture> shared;
    if (!data->mRecycledSharedTextures.empty()) {
      shared = std::move(data->mRecycledSharedTextures.front());
      data->mRecycledSharedTextures.pop_front();
    } else {
      UniquePtr<SharedTexture> created =
          SharedTexture::Create(desc.size.width, desc.size.height,
                                desc.format, static_cast<uint32_t>(desc.usage));
      if (created) {
        shared = std::shared_ptr<SharedTexture>(created.release());
      }
    }
    if (shared) {
      shared->SetOwnerId(aOwnerId);
      frame.mTexture = shared->BeginAccess(data->mDevice, desc);
      if (frame.mTexture) {
        frame.mShared = std::move(shared);
      }
    }
  }
  if (!frame.mTexture) {
    frame.mTexture = Procs().deviceCreateTexture(data->mDevice, &desc);
  }

  if (!Dawn()->InjectTexture(frame.mTexture, aTexture.mId,
                             aTexture.mGeneration, data->mDesc.mDevice.mId,
                             data->mDesc.mDevice.mGeneration)) {
    if (frame.mShared) {
      frame.mShared->EndAccess();
    }
    Procs().textureRelease(frame.mTexture);
    return IPC_FAIL(this, "Swap chain texture injection failed");
  }
  data->mFrames[aTexture.mId] = std::move(frame);
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvSwapChainPresent(
    const layers::RemoteTextureOwnerId& aOwnerId, const WireHandle& aTexture,
    const layers::RemoteTextureId& aRemoteTextureId) {
  const auto lookup = mPresentationDataMap.find(aOwnerId);
  if (lookup == mPresentationDataMap.end() || !mRemoteTextureOwner ||
      !mRemoteTextureOwner->IsRegistered(aOwnerId)) {
    return IPC_OK();
  }
  RefPtr<PresentationData> data = lookup->second;
  const auto frameIt = data->mFrames.find(aTexture.mId);
  if (frameIt == data->mFrames.end()) {
    mRemoteTextureOwner->PushDummyTexture(aRemoteTextureId, aOwnerId);
    return IPC_OK();
  }
  Frame frame = std::move(frameIt->second);
  data->mFrames.erase(frameIt);

  if (frame.mShared) {
    const bool ended = frame.mShared->EndAccess();
    Procs().textureRelease(frame.mTexture);
    if (!ended) {
      mRemoteTextureOwner->PushDummyTexture(aRemoteTextureId, aOwnerId);
      return IPC_OK();
    }
    PostSharedTexture(data, std::move(frame.mShared), aRemoteTextureId,
                      aOwnerId);
    return IPC_OK();
  }

  ReadbackPresent(data, frame.mTexture, aRemoteTextureId, aOwnerId);
  Procs().textureRelease(frame.mTexture);
  return IPC_OK();
}

void WebGPUParent::PostSharedTexture(
    PresentationData* aData, std::shared_ptr<SharedTexture>&& aSharedTexture,
    const layers::RemoteTextureId aRemoteTextureId,
    const layers::RemoteTextureOwnerId aOwnerId) {
  const auto surfaceFormat = gfx::SurfaceFormat::B8G8R8A8;
  const auto size = aSharedTexture->GetSize();

  Maybe<layers::SurfaceDescriptor> desc = aSharedTexture->ToSurfaceDescriptor();
  if (!desc) {
    mRemoteTextureOwner->PushDummyTexture(aRemoteTextureId, aOwnerId);
    return;
  }

  mRemoteTextureOwner->PushTexture(aRemoteTextureId, aOwnerId, aSharedTexture,
                                   size, surfaceFormat, *desc);

  auto recycled = mRemoteTextureOwner->GetRecycledSharedTexture(
      size, surfaceFormat, desc->type(), aOwnerId);
  if (recycled) {
    recycled->CleanForRecycling();
    aData->mRecycledSharedTextures.push_back(recycled);
  }
}

void WebGPUParent::ReadbackPresent(
    PresentationData* aData, WGPUTexture aTexture,
    const layers::RemoteTextureId aRemoteTextureId,
    const layers::RemoteTextureOwnerId aOwnerId) {
  WGPUBuffer buffer = aData->TakeReadbackBuffer();
  if (!buffer || !aData->CopyToBuffer(aTexture, buffer)) {
    if (buffer) {
      aData->ReturnReadbackBuffer(buffer);
    }
    mRemoteTextureOwner->PushDummyTexture(aRemoteTextureId, aOwnerId);
    return;
  }

  aData->mPendingReadbacks++;
  RefPtr<PresentationData> data = aData;
  RefPtr<layers::RemoteTextureOwnerClient> owner = mRemoteTextureOwner;
  Procs().bufferMapAsync(
      buffer, WGPUMapMode_Read, 0, static_cast<size_t>(data->mBufferSize),
      vge::webgpu::OnceCallback<WGPUBufferMapCallbackInfo>(
          [weak = WeakPtr<WebGPUParent>(this), data, owner, buffer,
           aRemoteTextureId, aOwnerId](WGPUMapAsyncStatus aStatus,
                                       WGPUStringView) {
            const auto finish = MakeScopeExit([&] {
              Procs().bufferUnmap(buffer);
              data->ReturnReadbackBuffer(buffer);
              if (weak) {
                weak->FinishReadback(data);
              }
            });
            if (aStatus != WGPUMapAsyncStatus_Success ||
                !owner->IsRegistered(aOwnerId)) {
              return;
            }
            const auto* src = static_cast<const uint8_t*>(
                Procs().bufferGetConstMappedRange(
                    buffer, 0, static_cast<size_t>(data->mBufferSize)));
            if (!src) {
              return;
            }
            auto textureData = owner->CreateOrRecycleBufferTextureData(
                data->mDesc.mSize, data->mDesc.mSurfaceFormat, aOwnerId);
            if (!textureData) {
              return;
            }
            layers::MappedTextureData mapped;
            if (!textureData->BorrowMappedData(mapped)) {
              return;
            }
            data->CopyRows(src, mapped.data,
                           static_cast<size_t>(mapped.stride));
            owner->PushTexture(aRemoteTextureId, aOwnerId,
                               std::move(textureData));
          },
          WGPUCallbackMode_AllowProcessEvents));
  SchedulePoll();
}

void WebGPUParent::FinishReadback(PresentationData* aData) {
  MOZ_ASSERT(aData->mPendingReadbacks > 0);
  aData->mPendingReadbacks--;
  if (aData->mPendingReadbacks == 0 && aData->mPendingDrop) {
    const PendingSwapChainDrop drop = *aData->mPendingDrop;
    aData->mPendingDrop = Nothing();
    for (const auto& entry : mPresentationDataMap) {
      if (entry.second == aData) {
        const layers::RemoteTextureOwnerId ownerId = entry.first;
        DropSwapChain(ownerId, drop.mTxnType, drop.mTxnId);
        break;
      }
    }
  }
}

ipc::IPCResult WebGPUParent::RecvSwapChainDrop(
    const layers::RemoteTextureOwnerId& aOwnerId, const uint32_t& aTxnType,
    const uint64_t& aTxnId) {
  const auto lookup = mPresentationDataMap.find(aOwnerId);
  if (lookup == mPresentationDataMap.end()) {
    return IPC_OK();
  }
  if (lookup->second->mPendingReadbacks > 0) {
    lookup->second->mPendingDrop = Some(PendingSwapChainDrop{aTxnType, aTxnId});
    return IPC_OK();
  }
  DropSwapChain(aOwnerId, aTxnType, aTxnId);
  return IPC_OK();
}

void WebGPUParent::DropSwapChain(const layers::RemoteTextureOwnerId& aOwnerId,
                                 layers::RemoteTextureTxnType aTxnType,
                                 layers::RemoteTextureTxnId aTxnId) {
  if (mRemoteTextureOwner) {
    if (aTxnType && aTxnId) {
      mRemoteTextureOwner->WaitForTxn(aOwnerId, aTxnType, aTxnId);
    }
    mRemoteTextureOwner->UnregisterTextureOwner(aOwnerId);
  }
  mPresentationDataMap.erase(aOwnerId);
}

ipc::IPCResult WebGPUParent::GetFrontBufferSnapshot(
    IProtocol* aProtocol, const layers::RemoteTextureOwnerId& aOwnerId,
    Maybe<Shmem>& aShmem, gfx::IntSize& aSize, uint32_t& aByteStride) {
  const auto lookup = mPresentationDataMap.find(aOwnerId);
  if (lookup == mPresentationDataMap.end()) {
    return IPC_OK();
  }
  RefPtr<PresentationData> data = lookup->second;

  const layers::RGBDescriptor rgb(data->mDesc.mSize, data->mDesc.mSurfaceFormat,
                                  gfx::ColorSpace2::SRGB,
                                  gfx::TransferFunction::SRGB);
  const Maybe<int32_t> maybeStride =
      layers::ImageDataSerializer::GetRGBStride(rgb);
  if (maybeStride.isNothing()) {
    return IPC_OK();
  }
  const int32_t stride = maybeStride.value();
  const gfx::IntSize size = data->mDesc.mSize;
  if (size.width > INT16_MAX || size.height > INT16_MAX ||
      stride > INT16_MAX) {
    return IPC_OK();
  }
  const auto len = CheckedInt<size_t>(size.height) * stride;
  if (!len.isValid()) {
    return IPC_OK();
  }

  Shmem shmem;
  if (!AllocShmem(len.value(), &shmem)) {
    return IPC_OK();
  }

  auto setOut = [&]() {
    aShmem.emplace(std::move(shmem));
    aSize = size;
    aByteStride = static_cast<uint32_t>(stride);
  };

  if (data->mFrames.empty()) {
    if (mRemoteTextureOwner && mRemoteTextureOwner->IsRegistered(aOwnerId)) {
      mRemoteTextureOwner->GetLatestBufferSnapshot(aOwnerId, shmem, size,
                                                   stride);
    } else {
      memset(shmem.get<uint8_t>(), 0, shmem.Size<uint8_t>());
    }
    setOut();
    return IPC_OK();
  }

  WGPUTexture texture = data->mFrames.begin()->second.mTexture;
  WGPUBuffer buffer = data->TakeReadbackBuffer();
  if (!buffer || !data->CopyToBuffer(texture, buffer)) {
    if (buffer) {
      data->ReturnReadbackBuffer(buffer);
    }
    return IPC_OK();
  }

  bool mapped = false;
  const DawnProcTable& procs = Procs();
  WGPUFuture future = procs.bufferMapAsync(
      buffer, WGPUMapMode_Read, 0, static_cast<size_t>(data->mBufferSize),
      vge::webgpu::OnceCallback<WGPUBufferMapCallbackInfo>(
          [&mapped](WGPUMapAsyncStatus aStatus, WGPUStringView) {
            mapped = aStatus == WGPUMapAsyncStatus_Success;
          },
          WGPUCallbackMode_WaitAnyOnly));
  WGPUFutureWaitInfo wait = WGPU_FUTURE_WAIT_INFO_INIT;
  wait.future = future;
  procs.instanceWaitAny(Dawn()->NativeInstance(), 1, &wait, UINT64_MAX);

  if (mapped) {
    const auto* src = static_cast<const uint8_t*>(procs.bufferGetConstMappedRange(
        buffer, 0, static_cast<size_t>(data->mBufferSize)));
    if (src) {
      data->CopyRows(src, shmem.get<uint8_t>(), static_cast<size_t>(stride));
    }
    procs.bufferUnmap(buffer);
  }
  data->ReturnReadbackBuffer(buffer);
  setOut();
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvPrepareExternalTextureSource(
    const uint64_t& aSourceId, const WireHandle& aDevice,
    const layers::SurfaceDescriptor& aSurface,
    ExternalTextureSourceLayout* aLayout) {
  WGPUDevice device = Dawn()->GetDevice(aDevice.mId, aDevice.mGeneration);
  if (!device) {
    *aLayout = ExternalTextureSourceLayout();
    return IPC_OK();
  }
  *aLayout = mExternalTextureSources.Prepare(this, aSourceId, device, aDevice,
                                             aSurface);
  SchedulePoll();
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvInjectExternalTextureSource(
    const uint64_t& aSourceId, const WireHandle& aTexture) {
  if (!mExternalTextureSources.Inject(this, aSourceId, aTexture)) {
    return IPC_FAIL(this, "External texture injection failed");
  }
  return IPC_OK();
}

ipc::IPCResult WebGPUParent::RecvDestroyExternalTextureSource(
    const uint64_t& aSourceId) {
  mExternalTextureSources.Destroy(aSourceId);
  return IPC_OK();
}

void WebGPUParent::ActorDestroy(ActorDestroyReason aWhy) {
  mTimer.Stop();
  mPollTimer.Stop();
  mPresentationDataMap.clear();
  mExternalTextureSources.Clear();
  if (mRemoteTextureOwner) {
    mRemoteTextureOwner->UnregisterAllTextureOwners();
    mRemoteTextureOwner = nullptr;
  }
  mDawn = nullptr;
}

}  // namespace mozilla::webgpu
