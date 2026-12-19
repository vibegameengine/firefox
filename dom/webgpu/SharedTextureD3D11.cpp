/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SharedTextureD3D11.h"

#include <d3d11.h>

#include <vector>

#include "dawn/dawn_proc_table.h"
#include "dawn/webgpu.h"
#include "mozilla/gfx/DeviceManagerDx.h"
#include "mozilla/gfx/Logging.h"
#include "mozilla/ipc/Shmem.h"
#include "mozilla/layers/CompositeProcessFencesHolderMap.h"
#include "mozilla/layers/FenceD3D11.h"
#include "vge/webgpu/VgeDawnWire.h"

namespace mozilla::webgpu {

namespace {

const DawnProcTable& SharedTexProcs() { return vge::webgpu::DawnServer::Procs(); }

RefPtr<gfx::FileHandleWrapper> DuplicateFileHandle(HANDLE aHandle) {
  HANDLE duplicated = nullptr;
  if (!::DuplicateHandle(::GetCurrentProcess(), aHandle,
                         ::GetCurrentProcess(), &duplicated, 0, FALSE,
                         DUPLICATE_SAME_ACCESS)) {
    return nullptr;
  }
  return new gfx::FileHandleWrapper(UniqueFileHandle(duplicated));
}

}

UniquePtr<SharedTextureD3D11> SharedTextureD3D11::Create(uint32_t aWidth,
                                                         uint32_t aHeight,
                                                         uint32_t aFormat,
                                                         uint32_t aUsage) {
  auto* fencesHolderMap = layers::CompositeProcessFencesHolderMap::Get();
  if (!fencesHolderMap) {
    gfxCriticalNoteOnce << "Failed to get FencesHolderMap";
    return nullptr;
  }

  const RefPtr<ID3D11Device> d3d11Device =
      gfx::DeviceManagerDx::Get()->GetCompositorDevice();
  if (!d3d11Device) {
    gfxCriticalNoteOnce << "CompositorDevice does not exist";
    return nullptr;
  }

  if (aFormat != WGPUTextureFormat_BGRA8Unorm || aWidth == 0 ||
      aHeight == 0) {
    return nullptr;
  }

  CD3D11_TEXTURE2D_DESC desc(
      DXGI_FORMAT_B8G8R8A8_UNORM, aWidth, aHeight, 1, 1,
      D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET);
  if (aUsage & WGPUTextureUsage_StorageBinding) {
    desc.BindFlags |= D3D11_BIND_UNORDERED_ACCESS;
  }
  desc.MiscFlags =
      D3D11_RESOURCE_MISC_SHARED_NTHANDLE | D3D11_RESOURCE_MISC_SHARED;

  RefPtr<ID3D11Texture2D> texture;
  HRESULT hr =
      d3d11Device->CreateTexture2D(&desc, nullptr, getter_AddRefs(texture));
  if (FAILED(hr)) {
    gfxCriticalNoteOnce << "CreateTexture2D failed:  " << gfx::hexa(hr);
    return nullptr;
  }

  RefPtr<IDXGIResource1> resource;
  texture->QueryInterface((IDXGIResource1**)getter_AddRefs(resource));
  if (!resource) {
    gfxCriticalNoteOnce << "Failed to get IDXGIResource";
    return nullptr;
  }

  HANDLE sharedHandle;
  hr = resource->CreateSharedHandle(
      nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE, nullptr,
      &sharedHandle);
  if (FAILED(hr) || !sharedHandle) {
    gfxCriticalNoteOnce << "GetSharedHandle failed: " << gfx::hexa(hr);
    return nullptr;
  }

  RefPtr<gfx::FileHandleWrapper> handle =
      new gfx::FileHandleWrapper(UniqueFileHandle(sharedHandle));

  auto fencesHolderId = layers::CompositeProcessFencesHolderId::GetNext();
  fencesHolderMap->Register(fencesHolderId);

  return MakeUnique<SharedTextureD3D11>(aWidth, aHeight, aFormat, aUsage,
                                        texture, std::move(handle),
                                        fencesHolderId);
}

SharedTextureD3D11::SharedTextureD3D11(
    uint32_t aWidth, uint32_t aHeight, uint32_t aFormat, uint32_t aUsage,
    const RefPtr<ID3D11Texture2D> aTexture,
    RefPtr<gfx::FileHandleWrapper>&& aSharedHandle,
    const layers::CompositeProcessFencesHolderId aFencesHolderId)
    : SharedTexture(aWidth, aHeight, aFormat, aUsage),
      mTexture(aTexture),
      mSharedHandle(std::move(aSharedHandle)),
      mFencesHolderId(aFencesHolderId) {
  MOZ_ASSERT(mTexture);
}

SharedTextureD3D11::~SharedTextureD3D11() {
  if (mAccessTexture) {
    EndAccess();
  }
  ReleaseMemory();
  auto* fencesHolderMap = layers::CompositeProcessFencesHolderMap::Get();
  if (fencesHolderMap) {
    fencesHolderMap->Unregister(mFencesHolderId);
  }
}

void SharedTextureD3D11::ReleaseMemory() {
  if (mImportedFence) {
    SharedTexProcs().sharedFenceRelease(mImportedFence);
    mImportedFence = nullptr;
  }
  mImportedFenceHandle = nullptr;
  mExportedFenceHandle = nullptr;
  mWriteFence = nullptr;
  if (mMemory) {
    SharedTexProcs().sharedTextureMemoryRelease(mMemory);
    mMemory = nullptr;
  }
  if (mDevice) {
    SharedTexProcs().deviceRelease(mDevice);
    mDevice = nullptr;
  }
}

WGPUTexture SharedTextureD3D11::BeginAccess(WGPUDevice aDevice,
                                            const WGPUTextureDescriptor& aDesc) {
  MOZ_ASSERT(!mAccessTexture);
  const DawnProcTable& procs = SharedTexProcs();

  if (mDevice != aDevice) {
    ReleaseMemory();
    WGPUSharedTextureMemoryDXGISharedHandleDescriptor dxgi =
        WGPU_SHARED_TEXTURE_MEMORY_DXGI_SHARED_HANDLE_DESCRIPTOR_INIT;
    dxgi.handle = mSharedHandle->GetHandle();
    dxgi.useKeyedMutex = false;
    WGPUSharedTextureMemoryDescriptor desc =
        WGPU_SHARED_TEXTURE_MEMORY_DESCRIPTOR_INIT;
    desc.nextInChain = &dxgi.chain;
    mMemory = procs.deviceImportSharedTextureMemory(aDevice, &desc);
    if (!mMemory) {
      return nullptr;
    }
    procs.deviceAddRef(aDevice);
    mDevice = aDevice;
  }

  WGPUTexture texture = procs.sharedTextureMemoryCreateTexture(mMemory, &aDesc);
  if (!texture) {
    return nullptr;
  }

  std::vector<WGPUSharedFence> fences;
  std::vector<uint64_t> values;
  if (auto* fencesHolderMap = layers::CompositeProcessFencesHolderMap::Get()) {
    for (const auto& fence :
         fencesHolderMap->TakeAllFencesAndForget(mFencesHolderId)) {
      auto* fenceD3D11 = fence ? fence->AsFenceD3D11() : nullptr;
      if (!fenceD3D11 || !fenceD3D11->mHandle) {
        continue;
      }
      WGPUSharedFence imported = nullptr;
      HANDLE rawHandle = fenceD3D11->mHandle->GetHandle();
      if (mImportedFence && mImportedFenceHandle &&
          mImportedFenceHandle->GetHandle() == rawHandle) {
        imported = mImportedFence;
        procs.sharedFenceAddRef(imported);
      } else {
        WGPUSharedFenceDXGISharedHandleDescriptor dxgi =
            WGPU_SHARED_FENCE_DXGI_SHARED_HANDLE_DESCRIPTOR_INIT;
        dxgi.handle = rawHandle;
        WGPUSharedFenceDescriptor desc = WGPU_SHARED_FENCE_DESCRIPTOR_INIT;
        desc.nextInChain = &dxgi.chain;
        imported = procs.deviceImportSharedFence(aDevice, &desc);
        if (imported) {
          if (mImportedFence) {
            procs.sharedFenceRelease(mImportedFence);
          }
          mImportedFence = imported;
          procs.sharedFenceAddRef(mImportedFence);
          mImportedFenceHandle = fenceD3D11->mHandle;
        }
      }
      if (imported) {
        fences.push_back(imported);
        values.push_back(fenceD3D11->GetFenceValue());
      }
    }
  }

  WGPUSharedTextureMemoryBeginAccessDescriptor begin =
      WGPU_SHARED_TEXTURE_MEMORY_BEGIN_ACCESS_DESCRIPTOR_INIT;
  begin.initialized = false;
  begin.fenceCount = fences.size();
  begin.fences = fences.data();
  begin.signaledValueCount = values.size();
  begin.signaledValues = values.data();
  const WGPUStatus status =
      procs.sharedTextureMemoryBeginAccess(mMemory, texture, &begin);
  for (WGPUSharedFence fence : fences) {
    procs.sharedFenceRelease(fence);
  }
  if (status != WGPUStatus_Success) {
    procs.textureRelease(texture);
    return nullptr;
  }

  mAccessTexture = texture;
  mWritten = false;
  procs.textureAddRef(texture);
  return texture;
}

bool SharedTextureD3D11::EndAccess() {
  if (!mAccessTexture) {
    return false;
  }
  const DawnProcTable& procs = SharedTexProcs();

  WGPUSharedTextureMemoryEndAccessState state =
      WGPU_SHARED_TEXTURE_MEMORY_END_ACCESS_STATE_INIT;
  const WGPUStatus status =
      procs.sharedTextureMemoryEndAccess(mMemory, mAccessTexture, &state);

  bool ok = status == WGPUStatus_Success;
  if (ok && state.fenceCount > 0) {
    WGPUSharedFenceDXGISharedHandleExportInfo dxgi =
        WGPU_SHARED_FENCE_DXGI_SHARED_HANDLE_EXPORT_INFO_INIT;
    WGPUSharedFenceExportInfo info = WGPU_SHARED_FENCE_EXPORT_INFO_INIT;
    info.nextInChain = &dxgi.chain;
    procs.sharedFenceExportInfo(state.fences[0], &info);
    if (mWriteFence && dxgi.handle && dxgi.handle == mExportedFenceHandle) {
      mWriteFence = mWriteFence->CloneFromHandle();
    } else {
      mWriteFence = nullptr;
      mExportedFenceHandle = nullptr;
      RefPtr<gfx::FileHandleWrapper> handle =
          DuplicateFileHandle(static_cast<HANDLE>(dxgi.handle));
      if (handle) {
        mWriteFence = layers::FenceD3D11::CreateFromHandle(handle, nullptr);
        if (mWriteFence) {
          mExportedFenceHandle = dxgi.handle;
        }
      }
    }
    if (mWriteFence) {
      mWriteFence->Update(state.signaledValues[0]);
    } else {
      ok = false;
    }
  }
  procs.sharedTextureMemoryEndAccessStateFreeMembers(state);
  procs.textureRelease(mAccessTexture);
  mAccessTexture = nullptr;
  mWritten = ok;
  return ok;
}

Maybe<layers::SurfaceDescriptor> SharedTextureD3D11::ToSurfaceDescriptor() {
  if (!mWritten) {
    return Nothing();
  }
  auto* fencesHolderMap = layers::CompositeProcessFencesHolderMap::Get();
  MOZ_ASSERT(fencesHolderMap);
  if (mWriteFence) {
    fencesHolderMap->SetWriteFence(mFencesHolderId, mWriteFence);
  }

  const auto format = gfx::SurfaceFormat::B8G8R8A8;
  return Some(layers::SurfaceDescriptorD3D10(
      mSharedHandle,
      /* gpuProcessTextureId */ Nothing(),
      /* arrayIndex */ 0, format, gfx::IntSize(mWidth, mHeight),
      gfx::ColorSpace2::SRGB, gfx::ColorRange::FULL,
      gfx::TransferFunction::SRGB,
      /* hdrMetadata */ Nothing(),
      /* hasKeyedMutex */ false, Some(mFencesHolderId)));
}

void SharedTextureD3D11::GetSnapshot(const ipc::Shmem& aDestShmem,
                                     size_t aDestStride) {
  RefPtr<ID3D11Device> device;
  mTexture->GetDevice(getter_AddRefs(device));
  if (!device) {
    gfxCriticalNoteOnce << "Failed to get ID3D11Device";
    return;
  }

  if (mWriteFence) {
    mWriteFence->Wait(device);
  }

  RefPtr<ID3D11DeviceContext> deviceContext;
  device->GetImmediateContext(getter_AddRefs(deviceContext));
  if (!deviceContext) {
    gfxCriticalNoteOnce << "Failed to get ID3D11DeviceContext";
    return;
  }

  D3D11_TEXTURE2D_DESC textureDesc = {0};
  mTexture->GetDesc(&textureDesc);
  textureDesc.CPUAccessFlags = D3D11_CPU_ACCESS_READ;
  textureDesc.Usage = D3D11_USAGE_STAGING;
  textureDesc.BindFlags = 0;
  textureDesc.MiscFlags = 0;
  textureDesc.MipLevels = 1;

  RefPtr<ID3D11Texture2D> cpuTexture;
  HRESULT hr = device->CreateTexture2D(&textureDesc, nullptr,
                                       getter_AddRefs(cpuTexture));
  if (FAILED(hr)) {
    gfxCriticalNote << "Failed to create ID3D11Texture2D: " << gfx::hexa(hr);
    return;
  }

  deviceContext->CopyResource(cpuTexture, mTexture);

  D3D11_MAPPED_SUBRESOURCE map;
  hr = deviceContext->Map(cpuTexture, 0, D3D11_MAP_READ, 0, &map);
  if (FAILED(hr)) {
    gfxCriticalNote << "Failed to map ID3D11Texture2D: " << gfx::hexa(hr);
    return;
  }

  uint8_t* src = static_cast<uint8_t*>(map.pData);
  uint8_t* dst = aDestShmem.get<uint8_t>();
  const size_t srcStride = static_cast<size_t>(map.RowPitch);
  const size_t bytesPerRow = static_cast<size_t>(mWidth) * 4;
  MOZ_RELEASE_ASSERT(srcStride >= bytesPerRow);
  MOZ_RELEASE_ASSERT(aDestStride >= bytesPerRow);

  for (uint32_t y = 0; y < mHeight; y++) {
    memcpy(dst, src, bytesPerRow);
    if (bytesPerRow < aDestStride) {
      memset(dst + bytesPerRow, 0, aDestStride - bytesPerRow);
    }
    src += srcStride;
    dst += aDestStride;
  }
  deviceContext->Unmap(cpuTexture, 0);
}

}  // namespace mozilla::webgpu
