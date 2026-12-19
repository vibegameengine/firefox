/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef ExternalTexture_H_
#define ExternalTexture_H_

#include <array>
#include <memory>
#include <unordered_map>

#include "ObjectModel.h"
#include "mozilla/HashTable.h"
#include "mozilla/Span.h"
#include "mozilla/WeakPtr.h"
#include "mozilla/gfx/Matrix.h"
#include "mozilla/gfx/Types.h"
#include "mozilla/webgpu/WebGPUTypes.h"
#include "nsIGlobalObject.h"
#include "nsTArrayForwardDeclare.h"

struct WGPUSharedTextureMemoryImpl;

namespace mozilla {
namespace dom {
struct GPUExternalTextureDescriptor;
class HTMLVideoElement;
class OwningHTMLVideoElementOrVideoFrame;
enum class PredefinedColorSpace : uint8_t;
class VideoFrame;
}  // namespace dom
namespace layers {
class Image;
class SurfaceDescriptor;
}  // namespace layers

namespace webgpu {

class Device;
class ExternalTextureSourceClient;
class WebGPUChild;
class WebGPUParent;

class ExternalTexture final : public nsWrapperCache,
                              public ObjectBase,
                              public ChildOf<Device>,
                              public SupportsWeakPtr {
 public:
  GPU_DECL_CYCLE_COLLECTION(ExternalTexture)
  GPU_DECL_JS_WRAP(ExternalTexture)

  static already_AddRefed<ExternalTexture> Create(
      Device* const aParent, const nsString& aLabel,
      const RefPtr<ExternalTextureSourceClient>& aSource,
      dom::PredefinedColorSpace aColorSpace);

  void Expire();
  bool IsExpired() const { return mIsExpired; }
  void Unexpire();
  bool IsDestroyed() const { return mIsDestroyed; }

  void OnSubmit(uint64_t aSubmissionIndex);
  void OnSubmittedWorkDone(uint64_t aSubmissionIndex);

  RefPtr<ExternalTextureSourceClient> Source() { return mSource; }

 private:
  ExternalTexture(Device* const aParent, WGPUExternalTextureImpl* aHandle,
                  RefPtr<ExternalTextureSourceClient> aSource);
  virtual ~ExternalTexture();

  void MaybeDestroy();

  RefPtr<ExternalTextureSourceClient> mSource;
  bool mIsExpired = false;
  bool mIsDestroyed = false;
  uint64_t mLastSubmittedIndex = 0;
  uint64_t mLastSubmittedWorkDoneIndex = 0;
};

class ExternalTextureCache : public SupportsWeakPtr {
 public:
  RefPtr<ExternalTexture> GetOrCreate(
      Device* aDevice, const dom::GPUExternalTextureDescriptor& aDesc,
      ErrorResult& aRv);

  void RemoveSource(const ExternalTextureSourceClient* aSource);

 private:
  RefPtr<ExternalTextureSourceClient> GetOrCreateSource(
      Device* aDevice, const dom::OwningHTMLVideoElementOrVideoFrame& aSource,
      ErrorResult& aRv);

  HashMap<uint32_t, ExternalTextureSourceClient*> mSources;
};

struct ExternalTextureGeometry {
  gfx::IntSize mCodedSize;
  gfx::IntRect mCropRect;
  gfx::IntSize mIntrinsicSize;
  uint32_t mRotation = 0;
};

class ExternalTextureSourceClient final {
  NS_INLINE_DECL_REFCOUNTING(ExternalTextureSourceClient)

 public:
  static already_AddRefed<ExternalTextureSourceClient> Create(
      Device* aDevice, ExternalTextureCache* aCache,
      const dom::OwningHTMLVideoElementOrVideoFrame& aSource, ErrorResult& aRv);

  const RefPtr<layers::Image> mImage;

  RefPtr<ExternalTexture> GetOrCreateExternalTexture(
      Device* aDevice, const dom::GPUExternalTextureDescriptor& aDesc);

  WGPUExternalTextureImpl* CreateExternalTexture(
      Device* aDevice, const nsString& aLabel,
      dom::PredefinedColorSpace aColorSpace) const;

 private:
  ExternalTextureSourceClient(WebGPUChild* aChild, uint64_t aSourceId,
                              ExternalTextureCache* aCache,
                              const RefPtr<layers::Image>& aImage,
                              const ExternalTextureSourceLayout& aLayout,
                              const ExternalTextureGeometry& aGeometry,
                              WGPUTextureImpl* aTexture,
                              const std::array<WGPUTextureViewImpl*, 2>& aViews);
  ~ExternalTextureSourceClient();

  const RefPtr<WebGPUChild> mChild;
  const uint64_t mSourceId;
  const WeakPtr<ExternalTextureCache> mCache;
  const ExternalTextureSourceLayout mLayout;
  const ExternalTextureGeometry mGeometry;
  WGPUTextureImpl* const mTexture;
  const std::array<WGPUTextureViewImpl*, 2> mViews;

  HashMap<dom::PredefinedColorSpace, WeakPtr<ExternalTexture>>
      mExternalTextures;
};

class ExternalTextureSourceHostMap final {
 public:
  ExternalTextureSourceHostMap();
  ~ExternalTextureSourceHostMap();

  ExternalTextureSourceLayout Prepare(WebGPUParent* aParent, uint64_t aSourceId,
                                      WGPUDeviceImpl* aDevice,
                                      const WireHandle& aDeviceHandle,
                                      const layers::SurfaceDescriptor& aSurface);
  bool Inject(WebGPUParent* aParent, uint64_t aSourceId,
              const WireHandle& aTexture);
  void Destroy(uint64_t aSourceId);
  void Clear();

  struct Host;

 private:
  std::unordered_map<uint64_t, std::unique_ptr<Host>> mHosts;
  struct Converter;
  std::unordered_map<WGPUDeviceImpl*, std::unique_ptr<Converter>> mConverters;
};

}  // namespace webgpu
}  // namespace mozilla

#endif  // ExternalTexture_H_
