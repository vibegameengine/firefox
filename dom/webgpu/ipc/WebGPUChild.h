/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef WEBGPU_CHILD_H_
#define WEBGPU_CHILD_H_

#include <memory>

#include "mozilla/webgpu/PWebGPUChild.h"
#include "mozilla/webgpu/WebGPUTypes.h"

class nsIGlobalObject;

namespace vge::webgpu {
class DawnClient;
}

struct WGPUInstanceImpl;
struct WGPUDeviceImpl;
struct WGPUTextureImpl;
struct WGPUTextureDescriptor;

namespace mozilla {
namespace layers {
class CompositorBridgeChild;
}  // namespace layers
namespace webgpu {

class WebGPUChild final : public PWebGPUChild {
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(WebGPUChild, override)

 public:
  friend class layers::CompositorBridgeChild;

  WebGPUChild();

  static void JsWarning(nsIGlobalObject* aGlobal, const nsACString& aMessage);

  ipc::IPCResult RecvDawnReturn(ipc::BigBuffer&& aCommands);
  void ActorDestroy(ActorDestroyReason) override;

  vge::webgpu::DawnClient* Dawn();
  WGPUInstanceImpl* DawnInstance();
  void DawnFlush();
  void ScheduleDawnFlush();

  WireHandle DeviceHandle(WGPUDeviceImpl* aDevice);
  WGPUTextureImpl* ReserveTexture(WGPUDeviceImpl* aDevice,
                                  const ::WGPUTextureDescriptor& aDesc,
                                  WireHandle* aHandle);
  uint8_t* AcquireUploadScratch(size_t aBytes);
  void ReleaseUploadScratch();

 private:
  virtual ~WebGPUChild();

  std::unique_ptr<vge::webgpu::DawnClient> mDawn;
  WGPUInstanceImpl* mDawnInstance = nullptr;
  bool mDawnFlushScheduled = false;
};

}  // namespace webgpu
}  // namespace mozilla

#endif  // WEBGPU_CHILD_H_
