/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "ComputePassEncoder.h"

#include "BindGroup.h"
#include "Buffer.h"
#include "CommandEncoder.h"
#include "ComputePipeline.h"
#include "ExternalTexture.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(ComputePassEncoder, mParent)
GPU_IMPL_JS_WRAP(ComputePassEncoder)

ComputePassEncoder::ComputePassEncoder(CommandEncoder* const aParent,
                                       WGPUComputePassEncoder aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuComputePassEncoderRelease),
      ChildOf(aParent) {}

ComputePassEncoder::~ComputePassEncoder() = default;

void ComputePassEncoder::SetBindGroup(uint32_t aSlot,
                                      BindGroup* const aBindGroup,
                                      const uint32_t* aDynamicOffsets,
                                      size_t aDynamicOffsetsLength) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  WGPUBindGroup bindGroup = nullptr;
  if (aBindGroup) {
    mUsedCanvasContexts.AppendElements(aBindGroup->GetCanvasContexts());
    mExternalTextures.AppendElements(aBindGroup->GetExternalTextures());
    bindGroup = aBindGroup->GetHandle<WGPUBindGroup>();
  }
  wgpuComputePassEncoderSetBindGroup(pass, aSlot, bindGroup,
                                     aDynamicOffsetsLength, aDynamicOffsets);
}

void ComputePassEncoder::SetBindGroup(
    uint32_t aSlot, BindGroup* const aBindGroup,
    const dom::Sequence<uint32_t>& aDynamicOffsets, ErrorResult& aRv) {
  SetBindGroup(aSlot, aBindGroup, aDynamicOffsets.Elements(),
               aDynamicOffsets.Length());
}

void ComputePassEncoder::SetBindGroup(
    uint32_t aSlot, BindGroup* const aBindGroup,
    const dom::Uint32Array& aDynamicOffsetsData,
    uint64_t aDynamicOffsetsDataStart, uint64_t aDynamicOffsetsDataLength,
    ErrorResult& aRv) {
  auto dynamicOffsets =
      GetDynamicOffsetsFromArray(aDynamicOffsetsData, aDynamicOffsetsDataStart,
                                 aDynamicOffsetsDataLength, aRv);
  if (dynamicOffsets.isSome()) {
    SetBindGroup(aSlot, aBindGroup, dynamicOffsets->Elements(),
                 dynamicOffsets->Length());
  }
}

void ComputePassEncoder::SetPipeline(const ComputePipeline& aPipeline) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  wgpuComputePassEncoderSetPipeline(
      pass, aPipeline.GetHandle<WGPUComputePipeline>());
}

void ComputePassEncoder::DispatchWorkgroups(uint32_t workgroupCountX,
                                            uint32_t workgroupCountY,
                                            uint32_t workgroupCountZ) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  wgpuComputePassEncoderDispatchWorkgroups(pass, workgroupCountX,
                                           workgroupCountY, workgroupCountZ);
}

void ComputePassEncoder::DispatchWorkgroupsIndirect(
    const Buffer& aIndirectBuffer, uint64_t aIndirectOffset) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  wgpuComputePassEncoderDispatchWorkgroupsIndirect(
      pass, aIndirectBuffer.GetHandle<WGPUBuffer>(), aIndirectOffset);
}

void ComputePassEncoder::PushDebugGroup(const nsAString& aString) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  DawnString label(aString);
  wgpuComputePassEncoderPushDebugGroup(pass, label.Get());
}

void ComputePassEncoder::PopDebugGroup() {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  wgpuComputePassEncoderPopDebugGroup(pass);
}

void ComputePassEncoder::InsertDebugMarker(const nsAString& aString) {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  DawnString label(aString);
  wgpuComputePassEncoderInsertDebugMarker(pass, label.Get());
}

void ComputePassEncoder::End() {
  auto* pass = GetHandle<WGPUComputePassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("ComputePassEncoder is already ended");
    return;
  }
  wgpuComputePassEncoderEnd(pass);
  mParent->EndPass(mUsedCanvasContexts, mExternalTextures);
  mUsedCanvasContexts.Clear();
  mExternalTextures.Clear();
  ReleaseHandle();
}

}  // namespace mozilla::webgpu
