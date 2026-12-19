/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Texture.h"

#include "Device.h"
#include "TextureView.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/webgpu/CanvasContext.h"
#include "mozilla/webgpu/WebGPUTypes.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(Texture, mParent)
GPU_IMPL_JS_WRAP(Texture)

Texture::Texture(Device* const aParent, WGPUTexture aHandle,
                 const dom::GPUTextureDescriptor& aDesc)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuTextureRelease),
      ChildOf(aParent),
      mFormat(aDesc.mFormat),
      mWidth(ConvertExtent(aDesc.mSize).width),
      mHeight(ConvertExtent(aDesc.mSize).height),
      mDepthOrArrayLayers(ConvertExtent(aDesc.mSize).depthOrArrayLayers),
      mMipLevelCount(aDesc.mMipLevelCount),
      mSampleCount(aDesc.mSampleCount),
      mDimension(aDesc.mDimension),
      mUsage(aDesc.mUsage) {}

Texture::~Texture() = default;

already_AddRefed<TextureView> Texture::CreateView(
    const dom::GPUTextureViewDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUTextureViewDescriptor desc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
  desc.label = label.Get();
  if (aDesc.mFormat.WasPassed()) {
    desc.format = vge::webgpu::ToDawn(aDesc.mFormat.Value());
  }
  if (aDesc.mDimension.WasPassed()) {
    desc.dimension = vge::webgpu::ToDawn(aDesc.mDimension.Value());
  }
  desc.baseMipLevel = aDesc.mBaseMipLevel;
  if (aDesc.mMipLevelCount.WasPassed()) {
    desc.mipLevelCount = aDesc.mMipLevelCount.Value();
  }
  desc.baseArrayLayer = aDesc.mBaseArrayLayer;
  if (aDesc.mArrayLayerCount.WasPassed()) {
    desc.arrayLayerCount = aDesc.mArrayLayerCount.Value();
  }
  desc.aspect = vge::webgpu::ToDawn(aDesc.mAspect);
  desc.usage = aDesc.mUsage;

  RefPtr<TextureView> view = new TextureView(
      this, wgpuTextureCreateView(GetHandle<WGPUTexture>(), &desc));
  view->SetLabel(aDesc.mLabel);
  return view.forget();
}

void Texture::Destroy() {
  wgpuTextureDestroy(GetHandle<WGPUTexture>());
  GetChild()->ScheduleDawnFlush();
}

}  // namespace mozilla::webgpu
