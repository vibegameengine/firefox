/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "RenderPipeline.h"

#include "BindGroupLayout.h"
#include "Device.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(RenderPipeline, mParent)
GPU_IMPL_JS_WRAP(RenderPipeline)

RenderPipeline::RenderPipeline(Device* const aParent,
                               WGPURenderPipeline aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuRenderPipelineRelease),
      ChildOf(aParent) {}

RenderPipeline::~RenderPipeline() = default;

already_AddRefed<BindGroupLayout> RenderPipeline::GetBindGroupLayout(
    uint32_t aIndex) const {
  RefPtr<BindGroupLayout> object = new BindGroupLayout(
      mParent, wgpuRenderPipelineGetBindGroupLayout(
                   GetHandle<WGPURenderPipeline>(), aIndex));
  return object.forget();
}

}  // namespace mozilla::webgpu
