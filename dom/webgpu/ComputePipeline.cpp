/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "ComputePipeline.h"

#include "BindGroupLayout.h"
#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(ComputePipeline, mParent)
GPU_IMPL_JS_WRAP(ComputePipeline)

ComputePipeline::ComputePipeline(Device* const aParent,
                                 WGPUComputePipeline aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuComputePipelineRelease),
      ChildOf(aParent) {}

ComputePipeline::~ComputePipeline() = default;

already_AddRefed<BindGroupLayout> ComputePipeline::GetBindGroupLayout(
    uint32_t aIndex) const {
  RefPtr<BindGroupLayout> object = new BindGroupLayout(
      mParent, wgpuComputePipelineGetBindGroupLayout(
                   GetHandle<WGPUComputePipeline>(), aIndex));
  return object.forget();
}

}  // namespace mozilla::webgpu
