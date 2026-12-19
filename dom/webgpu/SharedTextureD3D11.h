/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef GPU_SharedTextureD3D11_H_
#define GPU_SharedTextureD3D11_H_

#include "mozilla/gfx/FileHandleWrapper.h"
#include "mozilla/webgpu/SharedTexture.h"

struct ID3D11Texture2D;
struct WGPUSharedFenceImpl;
struct WGPUSharedTextureMemoryImpl;

namespace mozilla {

namespace layers {
class FenceD3D11;
}  // namespace layers

namespace webgpu {

class SharedTextureD3D11 final : public SharedTexture {
 public:
  static UniquePtr<SharedTextureD3D11> Create(uint32_t aWidth,
                                              uint32_t aHeight,
                                              uint32_t aFormat,
                                              uint32_t aUsage);

  SharedTextureD3D11(uint32_t aWidth, uint32_t aHeight, uint32_t aFormat,
                     uint32_t aUsage, const RefPtr<ID3D11Texture2D> aTexture,
                     RefPtr<gfx::FileHandleWrapper>&& aSharedHandle,
                     const layers::CompositeProcessFencesHolderId
                         aFencesHolderId);
  virtual ~SharedTextureD3D11();

  WGPUTextureImpl* BeginAccess(WGPUDeviceImpl* aDevice,
                               const ::WGPUTextureDescriptor& aDesc) override;
  bool EndAccess() override;

  Maybe<layers::SurfaceDescriptor> ToSurfaceDescriptor() override;

  void GetSnapshot(const ipc::Shmem& aDestShmem, size_t aDestStride) override;

  SharedTextureD3D11* AsSharedTextureD3D11() override { return this; }

 private:
  void ReleaseMemory();

  const RefPtr<ID3D11Texture2D> mTexture;
  const RefPtr<gfx::FileHandleWrapper> mSharedHandle;
  const layers::CompositeProcessFencesHolderId mFencesHolderId;

  WGPUDeviceImpl* mDevice = nullptr;
  WGPUSharedTextureMemoryImpl* mMemory = nullptr;
  WGPUTextureImpl* mAccessTexture = nullptr;
  RefPtr<layers::FenceD3D11> mWriteFence;
  void* mExportedFenceHandle = nullptr;
  RefPtr<gfx::FileHandleWrapper> mImportedFenceHandle;
  WGPUSharedFenceImpl* mImportedFence = nullptr;
  bool mWritten = false;
};

}  // namespace webgpu
}  // namespace mozilla

#endif  // GPU_SharedTextureD3D11_H_
