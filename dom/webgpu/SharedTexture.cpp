/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SharedTexture.h"

#include "mozilla/gfx/CanvasRenderThread.h"
#include "mozilla/layers/TextureHost.h"

#ifdef XP_WIN
#  include "mozilla/webgpu/SharedTextureD3D11.h"
#endif

namespace mozilla::webgpu {

UniquePtr<SharedTexture> SharedTexture::Create(uint32_t aWidth,
                                               uint32_t aHeight,
                                               uint32_t aFormat,
                                               uint32_t aUsage) {
  UniquePtr<SharedTexture> texture;
#ifdef XP_WIN
  texture = SharedTextureD3D11::Create(aWidth, aHeight, aFormat, aUsage);
#endif
  return texture;
}

SharedTexture::SharedTexture(uint32_t aWidth, uint32_t aHeight,
                             uint32_t aFormat, uint32_t aUsage)
    : mWidth(aWidth), mHeight(aHeight), mFormat(aFormat), mUsage(aUsage) {}

SharedTexture::~SharedTexture() {
  MOZ_ASSERT_IF(mTextureHost,
                gfx::CanvasRenderThread::IsInCanvasRenderThread());
}

RefPtr<layers::TextureHost> SharedTexture::GetTextureHost() {
  return mTextureHost;
}

void SharedTexture::SetTextureHost(layers::TextureHost* aTextureHost) {
  MOZ_ASSERT(aTextureHost);
  MOZ_ASSERT(!mTextureHost);
  mTextureHost = aTextureHost;
}

void SharedTexture::ClearTextureHost() { mTextureHost = nullptr; }

}  // namespace mozilla::webgpu
