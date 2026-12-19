/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef SharedTexture_H_
#define SharedTexture_H_

#include "mozilla/gfx/Point.h"
#include "mozilla/layers/LayersSurfaces.h"
#include "mozilla/webgpu/WebGPUTypes.h"
#include "nsTArray.h"

struct WGPUDeviceImpl;
struct WGPUTextureImpl;
struct WGPUTextureDescriptor;

namespace mozilla {

namespace ipc {
class Shmem;
}

namespace layers {
class TextureHost;
}  // namespace layers

namespace webgpu {

class SharedTextureD3D11;

class SharedTexture {
 public:
  static UniquePtr<SharedTexture> Create(uint32_t aWidth, uint32_t aHeight,
                                         uint32_t aFormat, uint32_t aUsage);

  SharedTexture(uint32_t aWidth, uint32_t aHeight, uint32_t aFormat,
                uint32_t aUsage);
  virtual ~SharedTexture();

  virtual Maybe<layers::SurfaceDescriptor> ToSurfaceDescriptor() = 0;

  virtual void GetSnapshot(const ipc::Shmem& aDestShmem, size_t aDestStride) {}

  virtual SharedTextureD3D11* AsSharedTextureD3D11() { return nullptr; }

  virtual WGPUTextureImpl* BeginAccess(WGPUDeviceImpl* aDevice,
                                       const ::WGPUTextureDescriptor& aDesc) = 0;
  virtual bool EndAccess() = 0;

  gfx::IntSize GetSize() { return gfx::IntSize(mWidth, mHeight); }

  void SetOwnerId(const layers::RemoteTextureOwnerId aOwnerId) {
    mOwnerId = aOwnerId;
  }
  layers::RemoteTextureOwnerId GetOwnerId() const {
    MOZ_ASSERT(mOwnerId.IsValid());
    return mOwnerId;
  }

  RefPtr<layers::TextureHost> GetTextureHost();
  void SetTextureHost(layers::TextureHost* aTextureHost);
  void ClearTextureHost();

  virtual void CleanForRecycling() {}

  const uint32_t mWidth;
  const uint32_t mHeight;
  const uint32_t mFormat;
  const uint32_t mUsage;

 protected:
  layers::RemoteTextureOwnerId mOwnerId;
  RefPtr<layers::TextureHost> mTextureHost;
};

}  // namespace webgpu
}  // namespace mozilla

#endif  // SharedTexture_H_
