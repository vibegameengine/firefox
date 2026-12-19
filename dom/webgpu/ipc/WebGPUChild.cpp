/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "WebGPUChild.h"

#include <cstdlib>
#include <utility>

#include "dawn/webgpu.h"
#include "js/Warnings.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsContentUtils.h"
#include "nsIGlobalObject.h"
#include "nsThreadUtils.h"
#include "vge/webgpu/VgeDawnWire.h"

namespace mozilla::webgpu {

void WebGPUChild::JsWarning(nsIGlobalObject* aGlobal,
                            const nsACString& aMessage) {
  const auto& flatString = PromiseFlatCString(aMessage);
  if (aGlobal) {
    dom::AutoJSAPI api;
    if (api.Init(aGlobal)) {
      JS::WarnUTF8(api.cx(), "Uncaptured WebGPU error: %s", flatString.get());
    }
  } else {
    printf_stderr("Uncaptured WebGPU error without device target: %s\n",
                  flatString.get());
  }
}

WebGPUChild::WebGPUChild() = default;

WebGPUChild::~WebGPUChild() { ReleaseUploadScratch(); }

vge::webgpu::DawnClient* WebGPUChild::Dawn() {
  if (!mDawn) {
    vge::webgpu::InstallClientProcs();
    mDawn = std::make_unique<vge::webgpu::DawnClient>(
        [weak = RefPtr<WebGPUChild>(this)](ipc::BigBuffer&& aBytes) {
          if (!weak->CanSend()) {
            return false;
          }
          return weak->SendDawnCommands(std::move(aBytes));
        },
        [weak = RefPtr<WebGPUChild>(this)](
            uint64_t aId, ipc::MutableSharedMemoryHandle&& aHandle,
            uint64_t aSize) {
          if (!weak->CanSend()) {
            return false;
          }
          return weak->SendDawnRegisterShmem(aId, std::move(aHandle), aSize);
        });
  }
  return mDawn.get();
}

WGPUInstance WebGPUChild::DawnInstance() {
  if (!mDawnInstance) {
    WGPUInstanceDescriptor descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
    MagmaWebGPUReservedInstance reserved = Dawn()->ReserveInstance(&descriptor);
    if (!reserved.instance) {
      return nullptr;
    }
    if (!SendDawnInjectInstance(
            WireHandle{reserved.handle.id, reserved.handle.generation})) {
      Dawn()->ReclaimInstanceReservation(reserved);
      return nullptr;
    }
    mDawnInstance = reserved.instance;
  }
  return mDawnInstance;
}

void WebGPUChild::DawnFlush() {
  mDawnFlushScheduled = false;
  if (mDawn) {
    mDawn->Flush();
  }
  ReleaseUploadScratch();
}

namespace {
struct ThreadUploadScratch {
  uint8_t* ptr = nullptr;
  size_t cap = 0;
  ~ThreadUploadScratch() {
    free(ptr);
    ptr = nullptr;
    cap = 0;
  }
};
thread_local ThreadUploadScratch tUploadScratch;
}

uint8_t* WebGPUChild::AcquireUploadScratch(size_t aBytes) {
  if (aBytes == 0) {
    return nullptr;
  }
  if (tUploadScratch.cap < aBytes) {
    uint8_t* next = static_cast<uint8_t*>(malloc(aBytes));
    if (!next) {
      return nullptr;
    }
    free(tUploadScratch.ptr);
    tUploadScratch.ptr = next;
    tUploadScratch.cap = aBytes;
  }
  return tUploadScratch.ptr;
}

void WebGPUChild::ReleaseUploadScratch() {
  if (tUploadScratch.ptr) {
    free(tUploadScratch.ptr);
    tUploadScratch.ptr = nullptr;
    tUploadScratch.cap = 0;
  }
}

void WebGPUChild::ScheduleDawnFlush() {
  if (mDawnFlushScheduled) {
    return;
  }
  mDawnFlushScheduled = true;
  nsContentUtils::RunInStableState(NewRunnableMethod(
      "webgpu::WebGPUChild::DawnFlush", this, &WebGPUChild::DawnFlush));
}

WireHandle WebGPUChild::DeviceHandle(WGPUDevice aDevice) {
  const MagmaWebGPUHandle handle = Dawn()->GetDeviceHandle(aDevice);
  return WireHandle{handle.id, handle.generation};
}

WGPUTexture WebGPUChild::ReserveTexture(WGPUDevice aDevice,
                                        const WGPUTextureDescriptor& aDesc,
                                        WireHandle* aHandle) {
  const MagmaWebGPUReservedTexture reserved =
      Dawn()->ReserveTexture(aDevice, &aDesc);
  *aHandle = WireHandle{reserved.handle.id, reserved.handle.generation};
  return reserved.texture;
}

ipc::IPCResult WebGPUChild::RecvDawnReturn(ipc::BigBuffer&& aCommands) {
  if (mDawn &&
      !mDawn->HandleReturn(
          std::span<const uint8_t>(aCommands.Data(), aCommands.Size()))) {
    return IPC_FAIL(this, "Dawn wire return rejected");
  }
  return IPC_OK();
}

void WebGPUChild::ActorDestroy(ActorDestroyReason) {
  ReleaseUploadScratch();
  if (mDawn) {
    mDawn->Disconnect();
  }
}

}  // namespace mozilla::webgpu
