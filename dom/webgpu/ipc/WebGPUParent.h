/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WEBGPU_PARENT_H_
#define WEBGPU_PARENT_H_

#include <memory>
#include <unordered_map>

#include "base/timer.h"
#include "mozilla/WeakPtr.h"
#include "mozilla/dom/ipc/IdType.h"
#include "mozilla/webgpu/ExternalTexture.h"
#include "mozilla/webgpu/PWebGPUParent.h"
#include "mozilla/webgpu/WebGPUTypes.h"

namespace vge::webgpu {
class DawnServer;
}

namespace mozilla {

namespace layers {
class RemoteTextureOwnerClient;
}  // namespace layers

namespace webgpu {

class SharedTexture;
class PresentationData;

class WebGPUParent final : public PWebGPUParent, public SupportsWeakPtr {
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(WebGPUParent, override)

 public:
  explicit WebGPUParent(const dom::ContentParentId& aContentId);

  ipc::IPCResult RecvDawnInjectInstance(const WireHandle& aInstance);
  ipc::IPCResult RecvDawnCommands(ipc::BigBuffer&& aCommands);
  ipc::IPCResult RecvDawnRegisterShmem(
      uint64_t aId, ipc::MutableSharedMemoryHandle&& aHandle, uint64_t aSize);
  ipc::IPCResult RecvDawnDeviceOrigin(const nsCString& aOrigin);
  ipc::IPCResult RecvSwapChainCreate(
      const layers::RemoteTextureOwnerId& aOwnerId,
      const SwapChainDescriptor& aDesc);
  ipc::IPCResult RecvSwapChainTexture(
      const layers::RemoteTextureOwnerId& aOwnerId,
      const WireHandle& aTexture);
  ipc::IPCResult RecvSwapChainPresent(
      const layers::RemoteTextureOwnerId& aOwnerId,
      const WireHandle& aTexture,
      const layers::RemoteTextureId& aRemoteTextureId);
  ipc::IPCResult RecvSwapChainDrop(
      const layers::RemoteTextureOwnerId& aOwnerId, const uint32_t& aTxnType,
      const uint64_t& aTxnId);
  ipc::IPCResult RecvPrepareExternalTextureSource(
      const uint64_t& aSourceId, const WireHandle& aDevice,
      const layers::SurfaceDescriptor& aSurface,
      ExternalTextureSourceLayout* aLayout);
  ipc::IPCResult RecvInjectExternalTextureSource(const uint64_t& aSourceId,
                                                 const WireHandle& aTexture);
  ipc::IPCResult RecvDestroyExternalTextureSource(const uint64_t& aSourceId);

  ipc::IPCResult GetFrontBufferSnapshot(
      IProtocol* aProtocol, const layers::RemoteTextureOwnerId& aOwnerId,
      Maybe<Shmem>& aShmem, gfx::IntSize& aSize, uint32_t& aByteStride);

  void ActorDestroy(ActorDestroyReason aWhy) override;

  vge::webgpu::DawnServer* Dawn();
  void SchedulePoll();
  void FinishReadback(PresentationData* aData);

  const dom::ContentParentId mContentId;

 private:
  virtual ~WebGPUParent();
  void MaintainDevices();
  void Poll();
  void DropSwapChain(const layers::RemoteTextureOwnerId& aOwnerId,
                     layers::RemoteTextureTxnType aTxnType,
                     layers::RemoteTextureTxnId aTxnId);
  void PostSharedTexture(PresentationData* aData,
                         std::shared_ptr<SharedTexture>&& aSharedTexture,
                         const layers::RemoteTextureId aRemoteTextureId,
                         const layers::RemoteTextureOwnerId aOwnerId);
  void ReadbackPresent(PresentationData* aData, WGPUTextureImpl* aTexture,
                       const layers::RemoteTextureId aRemoteTextureId,
                       const layers::RemoteTextureOwnerId aOwnerId);

  std::unique_ptr<vge::webgpu::DawnServer> mDawn;
  base::RepeatingTimer<WebGPUParent> mTimer;
  base::OneShotTimer<WebGPUParent> mPollTimer;
  uint32_t mIdlePolls = 0;

  std::unordered_map<layers::RemoteTextureOwnerId, RefPtr<PresentationData>,
                     layers::RemoteTextureOwnerId::HashFn>
      mPresentationDataMap;

  RefPtr<layers::RemoteTextureOwnerClient> mRemoteTextureOwner;

  ExternalTextureSourceHostMap mExternalTextureSources;

  friend class ExternalTextureSourceHostMap;
};

}  // namespace webgpu
}  // namespace mozilla

#endif  // WEBGPU_PARENT_H_
