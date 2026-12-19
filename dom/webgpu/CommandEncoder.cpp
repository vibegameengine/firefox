/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "CommandEncoder.h"

#include <vector>

#include "Blas.h"
#include "NeuralRenderer.h"
#include "Buffer.h"
#include "CommandBuffer.h"
#include "ComputePassEncoder.h"
#include "Device.h"
#include "ExternalTexture.h"
#include "RenderPassEncoder.h"
#include "Texture.h"
#include "TextureView.h"
#include "Tlas.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/webgpu/CanvasContext.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(CommandEncoder, mParent, mExternalTextures)
GPU_IMPL_JS_WRAP(CommandEncoder)

CommandEncoder::CommandEncoder(Device* const aParent,
                               WGPUCommandEncoder aHandle)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuCommandEncoderRelease),
      ChildOf(aParent) {}

CommandEncoder::~CommandEncoder() = default;

void CommandEncoder::TrackPresentationContext(
    WeakPtr<CanvasContext> aTargetContext) {
  if (aTargetContext) {
    mPresentationContexts.AppendElement(aTargetContext);
  }
}

void CommandEncoder::CopyBufferToBuffer(
    const Buffer& aSource, BufferAddress aSourceOffset,
    const Buffer& aDestination, BufferAddress aDestinationOffset,
    const dom::Optional<BufferAddress>& aSize) {
  uint64_t size;
  if (aSize.WasPassed()) {
    size = aSize.Value() == WGPU_WHOLE_SIZE ? WGPU_WHOLE_SIZE - 4
                                             : aSize.Value();
  } else {
    size = WGPU_WHOLE_SIZE;
  }
  wgpuCommandEncoderCopyBufferToBuffer(
      GetHandle<WGPUCommandEncoder>(), aSource.GetHandle<WGPUBuffer>(),
      aSourceOffset, aDestination.GetHandle<WGPUBuffer>(), aDestinationOffset,
      size);
}

void CommandEncoder::CopyBufferToTexture(
    const dom::GPUTexelCopyBufferInfo& aSource,
    const dom::GPUTexelCopyTextureInfo& aDestination,
    const dom::GPUExtent3D& aCopySize) {
  WGPUTexelCopyBufferInfo source;
  if (const char* error = ConvertTexelCopyBuffer(aSource, &source)) {
    mParent->InjectValidationError(error);
    return;
  }
  const WGPUTexelCopyTextureInfo destination =
      ConvertTexelCopyTexture(aDestination);
  const WGPUExtent3D size = ConvertExtent(aCopySize);
  wgpuCommandEncoderCopyBufferToTexture(GetHandle<WGPUCommandEncoder>(),
                                        &source, &destination, &size);
  TrackPresentationContext(aDestination.mTexture->mTargetContext);
}

void CommandEncoder::CopyTextureToBuffer(
    const dom::GPUTexelCopyTextureInfo& aSource,
    const dom::GPUTexelCopyBufferInfo& aDestination,
    const dom::GPUExtent3D& aCopySize) {
  WGPUTexelCopyBufferInfo destination;
  if (const char* error = ConvertTexelCopyBuffer(aDestination, &destination)) {
    mParent->InjectValidationError(error);
    return;
  }
  const WGPUTexelCopyTextureInfo source = ConvertTexelCopyTexture(aSource);
  const WGPUExtent3D size = ConvertExtent(aCopySize);
  wgpuCommandEncoderCopyTextureToBuffer(GetHandle<WGPUCommandEncoder>(),
                                        &source, &destination, &size);
}

void CommandEncoder::CopyTextureToTexture(
    const dom::GPUTexelCopyTextureInfo& aSource,
    const dom::GPUTexelCopyTextureInfo& aDestination,
    const dom::GPUExtent3D& aCopySize) {
  const WGPUTexelCopyTextureInfo source = ConvertTexelCopyTexture(aSource);
  const WGPUTexelCopyTextureInfo destination =
      ConvertTexelCopyTexture(aDestination);
  const WGPUExtent3D size = ConvertExtent(aCopySize);
  wgpuCommandEncoderCopyTextureToTexture(GetHandle<WGPUCommandEncoder>(),
                                         &source, &destination, &size);
  TrackPresentationContext(aDestination.mTexture->mTargetContext);
}

void CommandEncoder::ClearBuffer(const Buffer& aBuffer, const uint64_t aOffset,
                                 const dom::Optional<uint64_t>& aSize) {
  wgpuCommandEncoderClearBuffer(
      GetHandle<WGPUCommandEncoder>(), aBuffer.GetHandle<WGPUBuffer>(), aOffset,
      aSize.WasPassed() ? aSize.Value() : WGPU_WHOLE_SIZE);
}

void CommandEncoder::PushDebugGroup(const nsAString& aString) {
  DawnString label(aString);
  wgpuCommandEncoderPushDebugGroup(GetHandle<WGPUCommandEncoder>(),
                                   label.Get());
}

void CommandEncoder::PopDebugGroup() {
  wgpuCommandEncoderPopDebugGroup(GetHandle<WGPUCommandEncoder>());
}

void CommandEncoder::InsertDebugMarker(const nsAString& aString) {
  DawnString label(aString);
  wgpuCommandEncoderInsertDebugMarker(GetHandle<WGPUCommandEncoder>(),
                                      label.Get());
}

already_AddRefed<ComputePassEncoder> CommandEncoder::BeginComputePass(
    const dom::GPUComputePassDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUComputePassDescriptor desc = WGPU_COMPUTE_PASS_DESCRIPTOR_INIT;
  desc.label = label.Get();
  WGPUPassTimestampWrites timestampWrites;
  if (aDesc.mTimestampWrites.WasPassed()) {
    timestampWrites =
        ConvertPassTimestampWrites(aDesc.mTimestampWrites.Value());
    desc.timestampWrites = &timestampWrites;
  }

  RefPtr<ComputePassEncoder> pass = new ComputePassEncoder(
      this,
      wgpuCommandEncoderBeginComputePass(GetHandle<WGPUCommandEncoder>(),
                                         &desc));
  pass->SetLabel(aDesc.mLabel);
  return pass.forget();
}

already_AddRefed<RenderPassEncoder> CommandEncoder::BeginRenderPass(
    const dom::GPURenderPassDescriptor& aDesc) {
  nsTArray<RefPtr<TextureView>> implicitViews;
  auto viewOf = [&](const dom::OwningGPUTextureOrGPUTextureView& aTexOrView)
      -> TextureView* {
    if (aTexOrView.IsGPUTextureView()) {
      return aTexOrView.GetAsGPUTextureView();
    }
    const dom::GPUTextureViewDescriptor defaultDesc{};
    RefPtr<TextureView> view =
        aTexOrView.GetAsGPUTexture()->CreateView(defaultDesc);
    implicitViews.AppendElement(view);
    return view;
  };

  DawnString label(aDesc.mLabel);
  std::vector<WGPURenderPassColorAttachment> colorAttachments;
  colorAttachments.reserve(aDesc.mColorAttachments.Length());
  for (const auto& attachmentOrNull : aDesc.mColorAttachments) {
    WGPURenderPassColorAttachment out = WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    if (!attachmentOrNull.IsNull()) {
      const auto& attachment = attachmentOrNull.Value();
      TextureView* view = viewOf(attachment.mView);
      out.view = view->GetHandle<WGPUTextureView>();
      TrackPresentationContext(view->GetTargetContext());
      if (attachment.mDepthSlice.WasPassed()) {
        out.depthSlice = attachment.mDepthSlice.Value();
      }
      if (attachment.mResolveTarget.WasPassed()) {
        TextureView* resolve = viewOf(attachment.mResolveTarget.Value());
        out.resolveTarget = resolve->GetHandle<WGPUTextureView>();
        TrackPresentationContext(resolve->GetTargetContext());
      }
      out.loadOp = vge::webgpu::ToDawn(attachment.mLoadOp);
      out.storeOp = vge::webgpu::ToDawn(attachment.mStoreOp);
      if (attachment.mClearValue.WasPassed()) {
        out.clearValue = ConvertColor(attachment.mClearValue.Value());
      } else {
        out.clearValue = WGPUColor{0, 0, 0, 0};
      }
    }
    colorAttachments.push_back(out);
  }

  WGPURenderPassDescriptor desc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.colorAttachmentCount = colorAttachments.size();
  desc.colorAttachments = colorAttachments.data();

  WGPURenderPassDepthStencilAttachment depthStencil =
      WGPU_RENDER_PASS_DEPTH_STENCIL_ATTACHMENT_INIT;
  if (aDesc.mDepthStencilAttachment.WasPassed()) {
    const auto& attachment = aDesc.mDepthStencilAttachment.Value();
    depthStencil.view = viewOf(attachment.mView)->GetHandle<WGPUTextureView>();
    if (attachment.mDepthLoadOp.WasPassed()) {
      depthStencil.depthLoadOp =
          vge::webgpu::ToDawn(attachment.mDepthLoadOp.Value());
    }
    if (attachment.mDepthStoreOp.WasPassed()) {
      depthStencil.depthStoreOp =
          vge::webgpu::ToDawn(attachment.mDepthStoreOp.Value());
    }
    if (attachment.mDepthClearValue.WasPassed()) {
      depthStencil.depthClearValue = attachment.mDepthClearValue.Value();
    }
    depthStencil.depthReadOnly = attachment.mDepthReadOnly;
    if (attachment.mStencilLoadOp.WasPassed()) {
      depthStencil.stencilLoadOp =
          vge::webgpu::ToDawn(attachment.mStencilLoadOp.Value());
    }
    if (attachment.mStencilStoreOp.WasPassed()) {
      depthStencil.stencilStoreOp =
          vge::webgpu::ToDawn(attachment.mStencilStoreOp.Value());
    }
    depthStencil.stencilClearValue = attachment.mStencilClearValue;
    depthStencil.stencilReadOnly = attachment.mStencilReadOnly;
    desc.depthStencilAttachment = &depthStencil;
  }

  if (aDesc.mOcclusionQuerySet.WasPassed()) {
    desc.occlusionQuerySet =
        aDesc.mOcclusionQuerySet.Value().GetHandle<WGPUQuerySet>();
  }

  WGPUPassTimestampWrites timestampWrites;
  if (aDesc.mTimestampWrites.WasPassed()) {
    timestampWrites =
        ConvertPassTimestampWrites(aDesc.mTimestampWrites.Value());
    desc.timestampWrites = &timestampWrites;
  }

  RefPtr<RenderPassEncoder> pass = new RenderPassEncoder(
      this, wgpuCommandEncoderBeginRenderPass(GetHandle<WGPUCommandEncoder>(),
                                              &desc));
  pass->SetLabel(aDesc.mLabel);
  return pass.forget();
}

void CommandEncoder::ResolveQuerySet(QuerySet& aQuerySet, uint32_t aFirstQuery,
                                     uint32_t aQueryCount,
                                     webgpu::Buffer& aDestination,
                                     uint64_t aDestinationOffset) {
  wgpuCommandEncoderResolveQuerySet(
      GetHandle<WGPUCommandEncoder>(), aQuerySet.GetHandle<WGPUQuerySet>(),
      aFirstQuery, aQueryCount, aDestination.GetHandle<WGPUBuffer>(),
      aDestinationOffset);
}

void CommandEncoder::BuildAccelerationStructures(
    const dom::Sequence<dom::GPUBlasBuildEntry>& aBlasBuilds,
    const dom::Sequence<dom::GPUTlasBuildEntry>& aTlasBuilds) {
  for (const auto& entry : aBlasBuilds) {
    std::vector<WGPUBlasTriangleGeometryBuildDescriptor> geoms;
    geoms.reserve(entry.mGeometries.Length());
    for (const auto& g : entry.mGeometries) {
      WGPUBlasTriangleGeometryBuildDescriptor out =
          WGPU_BLAS_TRIANGLE_GEOMETRY_BUILD_DESCRIPTOR_INIT;
      out.vertexBuffer = g.mVertexBuffer->GetHandle<WGPUBuffer>();
      out.vertexOffset = g.mVertexOffset;
      out.vertexStride = g.mVertexStride;
      out.vertexCount = g.mVertexCount;
      out.vertexFormat = vge::webgpu::ToDawn(g.mVertexFormat);
      if (g.mIndexBuffer.WasPassed()) {
        out.indexBuffer = g.mIndexBuffer.Value().GetHandle<WGPUBuffer>();
      }
      out.indexOffset = g.mIndexOffset;
      out.indexCount = g.mIndexCount;
      if (g.mIndexFormat.WasPassed()) {
        out.indexFormat = vge::webgpu::ToDawn(g.mIndexFormat.Value());
      }
      if (g.mTransformBuffer.WasPassed()) {
        out.transformBuffer =
            g.mTransformBuffer.Value().GetHandle<WGPUBuffer>();
      }
      out.transformOffset = g.mTransformOffset;
      out.flags = g.mFlags;
      geoms.push_back(out);
    }
    WGPUBlasBuildDescriptor desc = WGPU_BLAS_BUILD_DESCRIPTOR_INIT;
    desc.geometryCount = geoms.size();
    desc.geometries = geoms.data();
    desc.flags = entry.mFlags;
    wgpuCommandEncoderBuildBlas(GetHandle<WGPUCommandEncoder>(),
                                entry.mBlas->GetHandle<WGPUBlas>(), &desc);
  }

  for (const auto& entry : aTlasBuilds) {
    std::vector<WGPUTlasInstanceDescriptor> instances;
    instances.reserve(entry.mInstances.Length());
    for (const auto& inst : entry.mInstances) {
      WGPUTlasInstanceDescriptor out = WGPU_TLAS_INSTANCE_DESCRIPTOR_INIT;
      out.blas = inst.mBlas->GetHandle<WGPUBlas>();
      if (inst.mTransform.WasPassed() && inst.mTransform.Value().Length() == 12) {
        const auto& t = inst.mTransform.Value();
        out.m00 = t[0];
        out.m01 = t[1];
        out.m02 = t[2];
        out.m03 = t[3];
        out.m10 = t[4];
        out.m11 = t[5];
        out.m12 = t[6];
        out.m13 = t[7];
        out.m20 = t[8];
        out.m21 = t[9];
        out.m22 = t[10];
        out.m23 = t[11];
      }
      out.customIndex = inst.mCustomIndex;
      out.mask = inst.mMask;
      out.flags = inst.mFlags;
      instances.push_back(out);
    }
    WGPUTlasBuildDescriptor desc = WGPU_TLAS_BUILD_DESCRIPTOR_INIT;
    desc.instanceCount = instances.size();
    desc.instances = instances.data();
    desc.flags = entry.mFlags;
    wgpuCommandEncoderBuildTlas(GetHandle<WGPUCommandEncoder>(),
                                entry.mTlas->GetHandle<WGPUTlas>(), &desc);
  }
}

void CommandEncoder::EvaluateNeuralRenderer(
    NeuralRenderer& aNeuralRenderer,
    const dom::GPUNeuralRendererEvaluateDescriptor& aDesc) {
  WGPUNeuralRendererEvaluateDescriptor desc =
      WGPU_NEURAL_RENDERER_EVALUATE_DESCRIPTOR_INIT;
  desc.color = aDesc.mColor->GetHandle<WGPUTexture>();
  desc.output = aDesc.mOutput->GetHandle<WGPUTexture>();
  if (aDesc.mDepth.WasPassed()) {
    desc.depth = aDesc.mDepth.Value().GetHandle<WGPUTexture>();
  }
  if (aDesc.mMotionVectors.WasPassed()) {
    desc.motionVectors = aDesc.mMotionVectors.Value().GetHandle<WGPUTexture>();
  }
  desc.intensity = aDesc.mIntensity;
  desc.localToneStrength = aDesc.mLocalToneStrength;
  desc.localStructureStrength = aDesc.mLocalStructureStrength;
  desc.skinStructureStrength = aDesc.mSkinStructureStrength;
  desc.style = aDesc.mStyle;
  desc.paperWhite = aDesc.mPaperWhite;
  desc.colorStrength = aDesc.mColorStrength;
  desc.motionVectorScaleX = aDesc.mMotionVectorScaleX;
  desc.motionVectorScaleY = aDesc.mMotionVectorScaleY;
  uint32_t flags = 0;
  if (aDesc.mEnabled) flags |= 1u << 0;
  if (aDesc.mAutoMask) flags |= 1u << 1;
  if (aDesc.mTemporal) flags |= 1u << 2;
  if (aDesc.mReset) flags |= 1u << 3;
  if (aDesc.mDepthInverted) flags |= 1u << 4;
  if (aDesc.mOutputSrgb) flags |= 1u << 5;
  desc.flags = flags;
  wgpuCommandEncoderEvaluateNeuralRenderer(
      GetHandle<WGPUCommandEncoder>(),
      aNeuralRenderer.GetHandle<WGPUNeuralRenderer>(), &desc);
}

void CommandEncoder::EndPass(CanvasContextArray& aCanvasContexts,
                             Span<RefPtr<ExternalTexture>> aExternalTextures) {
  for (const auto& context : aCanvasContexts) {
    TrackPresentationContext(context);
  }
  mExternalTextures.AppendElements(aExternalTextures);
}

void CommandEncoder::InjectEndedPassError(const char* aMessage) {
  if (mParent) {
    mParent->InjectValidationError(aMessage);
  }
}

already_AddRefed<CommandBuffer> CommandEncoder::Finish(
    const dom::GPUCommandBufferDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUCommandBufferDescriptor desc = WGPU_COMMAND_BUFFER_DESCRIPTOR_INIT;
  desc.label = label.Get();

  RefPtr<CommandBuffer> commandBuffer = new CommandBuffer(
      mParent,
      wgpuCommandEncoderFinish(GetHandle<WGPUCommandEncoder>(), &desc),
      std::move(mPresentationContexts), std::move(mExternalTextures));
  commandBuffer->SetLabel(aDesc.mLabel);
  return commandBuffer.forget();
}

}  // namespace mozilla::webgpu
