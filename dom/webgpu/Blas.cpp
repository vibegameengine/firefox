/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Blas.h"

#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(Blas, mParent)
GPU_IMPL_JS_WRAP(Blas)

Blas::Blas(Device* const aParent, WGPUBlas aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuBlasRelease),
      ChildOf(aParent) {}

Blas::~Blas() = default;

void Blas::Destroy() { wgpuBlasDestroy(GetHandle<WGPUBlas>()); }

}  // namespace mozilla::webgpu
