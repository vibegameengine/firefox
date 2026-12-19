/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Tlas.h"

#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(Tlas, mParent)
GPU_IMPL_JS_WRAP(Tlas)

Tlas::Tlas(Device* const aParent, WGPUTlas aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuTlasRelease),
      ChildOf(aParent) {}

Tlas::~Tlas() = default;

void Tlas::Destroy() { wgpuTlasDestroy(GetHandle<WGPUTlas>()); }

}  // namespace mozilla::webgpu
