/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "RenderBundleEncoder.h"

#include "BindGroup.h"
#include "Buffer.h"
#include "Device.h"
#include "RenderBundle.h"
#include "RenderPipeline.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(RenderBundleEncoder, mParent)
GPU_IMPL_JS_WRAP(RenderBundleEncoder)

RenderBundleEncoder::RenderBundleEncoder(Device* const aParent,
                                         WGPURenderBundleEncoder aHandle)
    : ObjectBase(aParent->GetChild(), aHandle,
                 wgpuRenderBundleEncoderRelease),
      ChildOf(aParent) {}

RenderBundleEncoder::~RenderBundleEncoder() = default;

void RenderBundleEncoder::SetBindGroup(uint32_t aSlot,
                                       BindGroup* const aBindGroup,
                                       const uint32_t* aDynamicOffsets,
                                       size_t aDynamicOffsetsLength) {
  WGPUBindGroup bindGroup = nullptr;
  if (aBindGroup) {
    mUsedCanvasContexts.AppendElements(aBindGroup->GetCanvasContexts());
    mExternalTextures.AppendElements(aBindGroup->GetExternalTextures());
    bindGroup = aBindGroup->GetHandle<WGPUBindGroup>();
  }
  wgpuRenderBundleEncoderSetBindGroup(GetHandle<WGPURenderBundleEncoder>(),
                                      aSlot, bindGroup, aDynamicOffsetsLength,
                                      aDynamicOffsets);
}

void RenderBundleEncoder::SetBindGroup(
    uint32_t aSlot, BindGroup* const aBindGroup,
    const dom::Sequence<uint32_t>& aDynamicOffsets, ErrorResult& aRv) {
  SetBindGroup(aSlot, aBindGroup, aDynamicOffsets.Elements(),
               aDynamicOffsets.Length());
}

void RenderBundleEncoder::SetBindGroup(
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

void RenderBundleEncoder::SetPipeline(const RenderPipeline& aPipeline) {
  wgpuRenderBundleEncoderSetPipeline(GetHandle<WGPURenderBundleEncoder>(),
                                     aPipeline.GetHandle<WGPURenderPipeline>());
}

void RenderBundleEncoder::SetIndexBuffer(
    const Buffer& aBuffer, const dom::GPUIndexFormat& aIndexFormat,
    uint64_t aOffset, const dom::Optional<uint64_t>& aSize) {
  wgpuRenderBundleEncoderSetIndexBuffer(
      GetHandle<WGPURenderBundleEncoder>(), aBuffer.GetHandle<WGPUBuffer>(),
      vge::webgpu::ToDawn(aIndexFormat), aOffset,
      aSize.WasPassed() ? aSize.Value() : WGPU_WHOLE_SIZE);
}

void RenderBundleEncoder::SetVertexBuffer(
    uint32_t aSlot, const Buffer* const aBuffer, uint64_t aOffset,
    const dom::Optional<uint64_t>& aSize) {
  wgpuRenderBundleEncoderSetVertexBuffer(
      GetHandle<WGPURenderBundleEncoder>(), aSlot,
      aBuffer ? aBuffer->GetHandle<WGPUBuffer>() : nullptr, aOffset,
      aSize.WasPassed() ? aSize.Value() : WGPU_WHOLE_SIZE);
}

void RenderBundleEncoder::Draw(uint32_t aVertexCount, uint32_t aInstanceCount,
                               uint32_t aFirstVertex, uint32_t aFirstInstance) {
  wgpuRenderBundleEncoderDraw(GetHandle<WGPURenderBundleEncoder>(),
                              aVertexCount, aInstanceCount, aFirstVertex,
                              aFirstInstance);
}

void RenderBundleEncoder::DrawIndexed(uint32_t aIndexCount,
                                      uint32_t aInstanceCount,
                                      uint32_t aFirstIndex, int32_t aBaseVertex,
                                      uint32_t aFirstInstance) {
  wgpuRenderBundleEncoderDrawIndexed(GetHandle<WGPURenderBundleEncoder>(),
                                     aIndexCount, aInstanceCount, aFirstIndex,
                                     aBaseVertex, aFirstInstance);
}

void RenderBundleEncoder::DrawIndirect(const Buffer& aIndirectBuffer,
                                       uint64_t aIndirectOffset) {
  wgpuRenderBundleEncoderDrawIndirect(GetHandle<WGPURenderBundleEncoder>(),
                                      aIndirectBuffer.GetHandle<WGPUBuffer>(),
                                      aIndirectOffset);
}

void RenderBundleEncoder::DrawIndexedIndirect(const Buffer& aIndirectBuffer,
                                              uint64_t aIndirectOffset) {
  wgpuRenderBundleEncoderDrawIndexedIndirect(
      GetHandle<WGPURenderBundleEncoder>(),
      aIndirectBuffer.GetHandle<WGPUBuffer>(), aIndirectOffset);
}

void RenderBundleEncoder::PushDebugGroup(const nsAString& aString) {
  DawnString label(aString);
  wgpuRenderBundleEncoderPushDebugGroup(GetHandle<WGPURenderBundleEncoder>(),
                                        label.Get());
}

void RenderBundleEncoder::PopDebugGroup() {
  wgpuRenderBundleEncoderPopDebugGroup(GetHandle<WGPURenderBundleEncoder>());
}

void RenderBundleEncoder::InsertDebugMarker(const nsAString& aString) {
  DawnString label(aString);
  wgpuRenderBundleEncoderInsertDebugMarker(
      GetHandle<WGPURenderBundleEncoder>(), label.Get());
}

already_AddRefed<RenderBundle> RenderBundleEncoder::Finish(
    const dom::GPURenderBundleDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPURenderBundleDescriptor desc = WGPU_RENDER_BUNDLE_DESCRIPTOR_INIT;
  desc.label = label.Get();

  auto canvasContexts = mUsedCanvasContexts.Clone();
  auto externalTextures = mExternalTextures.Clone();
  RefPtr<RenderBundle> bundle = new RenderBundle(
      mParent,
      wgpuRenderBundleEncoderFinish(GetHandle<WGPURenderBundleEncoder>(),
                                    &desc),
      std::move(canvasContexts), std::move(externalTextures));
  bundle->SetLabel(aDesc.mLabel);
  return bundle.forget();
}

}  // namespace mozilla::webgpu
