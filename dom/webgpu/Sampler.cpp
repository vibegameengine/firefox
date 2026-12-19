/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Sampler.h"

#include "Device.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(Sampler, mParent)
GPU_IMPL_JS_WRAP(Sampler)

Sampler::Sampler(Device* const aParent, WGPUSampler aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuSamplerRelease),
      ChildOf(aParent) {}

Sampler::~Sampler() = default;

}  // namespace mozilla::webgpu
