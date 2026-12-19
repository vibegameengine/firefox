/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "RenderPassEncoder.h"

#include <vector>

#include "BindGroup.h"
#include "Buffer.h"
#include "CommandEncoder.h"
#include "ExternalTexture.h"
#include "RenderBundle.h"
#include "RenderPipeline.h"
#include "TextureView.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(RenderPassEncoder, mParent)
GPU_IMPL_JS_WRAP(RenderPassEncoder)

RenderPassEncoder::RenderPassEncoder(CommandEncoder* const aParent,
                                     WGPURenderPassEncoder aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuRenderPassEncoderRelease),
      ChildOf(aParent) {}

RenderPassEncoder::~RenderPassEncoder() = default;

void RenderPassEncoder::SetBindGroup(uint32_t aSlot,
                                     BindGroup* const aBindGroup,
                                     const uint32_t* aDynamicOffsets,
                                     size_t aDynamicOffsetsLength) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  WGPUBindGroup bindGroup = nullptr;
  if (aBindGroup) {
    mUsedCanvasContexts.AppendElements(aBindGroup->GetCanvasContexts());
    mExternalTextures.AppendElements(aBindGroup->GetExternalTextures());
    bindGroup = aBindGroup->GetHandle<WGPUBindGroup>();
  }
  wgpuRenderPassEncoderSetBindGroup(pass, aSlot, bindGroup,
                                    aDynamicOffsetsLength, aDynamicOffsets);
}

void RenderPassEncoder::SetBindGroup(
    uint32_t aSlot, BindGroup* const aBindGroup,
    const dom::Sequence<uint32_t>& aDynamicOffsets, ErrorResult& aRv) {
  SetBindGroup(aSlot, aBindGroup, aDynamicOffsets.Elements(),
               aDynamicOffsets.Length());
}

void RenderPassEncoder::SetBindGroup(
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

void RenderPassEncoder::SetPipeline(const RenderPipeline& aPipeline) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetPipeline(pass,
                                   aPipeline.GetHandle<WGPURenderPipeline>());
}

void RenderPassEncoder::SetIndexBuffer(const Buffer& aBuffer,
                                       const dom::GPUIndexFormat& aIndexFormat,
                                       uint64_t aOffset,
                                       const dom::Optional<uint64_t>& aSize) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetIndexBuffer(
      pass, aBuffer.GetHandle<WGPUBuffer>(),
      vge::webgpu::ToDawn(aIndexFormat), aOffset,
      aSize.WasPassed() ? aSize.Value() : WGPU_WHOLE_SIZE);
}

void RenderPassEncoder::SetVertexBuffer(uint32_t aSlot,
                                        const Buffer* const aBuffer,
                                        uint64_t aOffset,
                                        const dom::Optional<uint64_t>& aSize) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetVertexBuffer(
      pass, aSlot,
      aBuffer ? aBuffer->GetHandle<WGPUBuffer>() : nullptr, aOffset,
      aSize.WasPassed() ? aSize.Value() : WGPU_WHOLE_SIZE);
}

void RenderPassEncoder::Draw(uint32_t aVertexCount, uint32_t aInstanceCount,
                             uint32_t aFirstVertex, uint32_t aFirstInstance) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderDraw(pass, aVertexCount,
                            aInstanceCount, aFirstVertex, aFirstInstance);
}

void RenderPassEncoder::DrawIndexed(uint32_t aIndexCount,
                                    uint32_t aInstanceCount,
                                    uint32_t aFirstIndex, int32_t aBaseVertex,
                                    uint32_t aFirstInstance) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderDrawIndexed(pass,
                                   aIndexCount, aInstanceCount, aFirstIndex,
                                   aBaseVertex, aFirstInstance);
}

void RenderPassEncoder::DrawIndirect(const Buffer& aIndirectBuffer,
                                     uint64_t aIndirectOffset) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderDrawIndirect(pass,
                                    aIndirectBuffer.GetHandle<WGPUBuffer>(),
                                    aIndirectOffset);
}

void RenderPassEncoder::DrawIndexedIndirect(const Buffer& aIndirectBuffer,
                                            uint64_t aIndirectOffset) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderDrawIndexedIndirect(
      pass,
      aIndirectBuffer.GetHandle<WGPUBuffer>(), aIndirectOffset);
}

void RenderPassEncoder::SetViewport(float x, float y, float width, float height,
                                    float minDepth, float maxDepth) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetViewport(pass, x, y,
                                   width, height, minDepth, maxDepth);
}

void RenderPassEncoder::SetScissorRect(uint32_t x, uint32_t y, uint32_t width,
                                       uint32_t height) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetScissorRect(pass, x, y,
                                      width, height);
}

void RenderPassEncoder::SetBlendConstant(
    const dom::DoubleSequenceOrGPUColorDict& color) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  const WGPUColor converted = ConvertColor(color);
  wgpuRenderPassEncoderSetBlendConstant(pass, &converted);
}

void RenderPassEncoder::SetStencilReference(uint32_t reference) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderSetStencilReference(pass, reference);
}

void RenderPassEncoder::BeginOcclusionQuery(uint32_t aQueryIndex) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderBeginOcclusionQuery(pass, aQueryIndex);
}

void RenderPassEncoder::EndOcclusionQuery() {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderEndOcclusionQuery(pass);
}

void RenderPassEncoder::ExecuteBundles(
    const dom::Sequence<OwningNonNull<RenderBundle>>& aBundles) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  std::vector<WGPURenderBundle> bundles;
  bundles.reserve(aBundles.Length());
  for (const auto& bundle : aBundles) {
    mUsedCanvasContexts.AppendElements(bundle->GetCanvasContexts());
    mExternalTextures.AppendElements(bundle->GetExternalTextures());
    bundles.push_back(bundle->GetHandle<WGPURenderBundle>());
  }
  wgpuRenderPassEncoderExecuteBundles(pass, bundles.size(), bundles.data());
}

void RenderPassEncoder::PushDebugGroup(const nsAString& aString) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  DawnString label(aString);
  wgpuRenderPassEncoderPushDebugGroup(pass, label.Get());
}

void RenderPassEncoder::PopDebugGroup() {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderPopDebugGroup(pass);
}

void RenderPassEncoder::InsertDebugMarker(const nsAString& aString) {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  DawnString label(aString);
  wgpuRenderPassEncoderInsertDebugMarker(pass, label.Get());
}

void RenderPassEncoder::End() {
  auto* pass = GetHandle<WGPURenderPassEncoder>();
  if (!pass) {
    mParent->InjectEndedPassError("RenderPassEncoder is already ended");
    return;
  }
  wgpuRenderPassEncoderEnd(pass);
  mParent->EndPass(mUsedCanvasContexts, mExternalTextures);
  mUsedCanvasContexts.Clear();
  mExternalTextures.Clear();
  ReleaseHandle();
}

}  // namespace mozilla::webgpu
