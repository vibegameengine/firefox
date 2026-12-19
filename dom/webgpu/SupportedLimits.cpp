/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "SupportedLimits.h"

#include "Adapter.h"
#include "dawn/webgpu.h"
#include "mozilla/dom/WebGPUBinding.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(SupportedLimits, mParent)
GPU_IMPL_JS_WRAP(SupportedLimits)

SupportedLimits::SupportedLimits(Adapter* const aParent,
                                 const WGPULimits& aLimits)
    : ChildOf(aParent), mFfi(std::make_unique<WGPULimits>(aLimits)) {}

SupportedLimits::~SupportedLimits() = default;

uint64_t GetLimit(const WGPULimits& limits, const Limit limit) {
  switch (limit) {
    case Limit::MaxTextureDimension1D:
      return limits.maxTextureDimension1D;
    case Limit::MaxTextureDimension2D:
      return limits.maxTextureDimension2D;
    case Limit::MaxTextureDimension3D:
      return limits.maxTextureDimension3D;
    case Limit::MaxTextureArrayLayers:
      return limits.maxTextureArrayLayers;
    case Limit::MaxBindGroups:
      return limits.maxBindGroups;
    case Limit::MaxBindGroupsPlusVertexBuffers:
      return limits.maxBindGroupsPlusVertexBuffers;
    case Limit::MaxBindingsPerBindGroup:
      return limits.maxBindingsPerBindGroup;
    case Limit::MaxDynamicUniformBuffersPerPipelineLayout:
      return limits.maxDynamicUniformBuffersPerPipelineLayout;
    case Limit::MaxDynamicStorageBuffersPerPipelineLayout:
      return limits.maxDynamicStorageBuffersPerPipelineLayout;
    case Limit::MaxSampledTexturesPerShaderStage:
      return limits.maxSampledTexturesPerShaderStage;
    case Limit::MaxSamplersPerShaderStage:
      return limits.maxSamplersPerShaderStage;
    case Limit::MaxStorageBuffersPerShaderStage:
      return limits.maxStorageBuffersPerShaderStage;
    case Limit::MaxStorageBuffersInVertexStage:
      return limits.maxStorageBuffersPerShaderStage;
    case Limit::MaxStorageBuffersInFragmentStage:
      return limits.maxStorageBuffersPerShaderStage;
    case Limit::MaxStorageTexturesPerShaderStage:
      return limits.maxStorageTexturesPerShaderStage;
    case Limit::MaxStorageTexturesInVertexStage:
      return limits.maxStorageTexturesPerShaderStage;
    case Limit::MaxStorageTexturesInFragmentStage:
      return limits.maxStorageTexturesPerShaderStage;
    case Limit::MaxUniformBuffersPerShaderStage:
      return limits.maxUniformBuffersPerShaderStage;
    case Limit::MaxUniformBufferBindingSize:
      return limits.maxUniformBufferBindingSize;
    case Limit::MaxStorageBufferBindingSize:
      return limits.maxStorageBufferBindingSize;
    case Limit::MinUniformBufferOffsetAlignment:
      return limits.minUniformBufferOffsetAlignment;
    case Limit::MinStorageBufferOffsetAlignment:
      return limits.minStorageBufferOffsetAlignment;
    case Limit::MaxVertexBuffers:
      return limits.maxVertexBuffers;
    case Limit::MaxBufferSize:
      return limits.maxBufferSize;
    case Limit::MaxVertexAttributes:
      return limits.maxVertexAttributes;
    case Limit::MaxVertexBufferArrayStride:
      return limits.maxVertexBufferArrayStride;
    case Limit::MaxInterStageShaderVariables:
      return limits.maxInterStageShaderVariables;
    case Limit::MaxColorAttachments:
      return limits.maxColorAttachments;
    case Limit::MaxColorAttachmentBytesPerSample:
      return limits.maxColorAttachmentBytesPerSample;
    case Limit::MaxComputeWorkgroupStorageSize:
      return limits.maxComputeWorkgroupStorageSize;
    case Limit::MaxComputeInvocationsPerWorkgroup:
      return limits.maxComputeInvocationsPerWorkgroup;
    case Limit::MaxComputeWorkgroupSizeX:
      return limits.maxComputeWorkgroupSizeX;
    case Limit::MaxComputeWorkgroupSizeY:
      return limits.maxComputeWorkgroupSizeY;
    case Limit::MaxComputeWorkgroupSizeZ:
      return limits.maxComputeWorkgroupSizeZ;
    case Limit::MaxComputeWorkgroupsPerDimension:
      return limits.maxComputeWorkgroupsPerDimension;
  }
  MOZ_CRASH("Bad Limit");
}

void SetLimit(WGPULimits* const limits, const Limit limit,
              const uint64_t val) {
  switch (limit) {
    case Limit::MaxTextureDimension1D:
      limits->maxTextureDimension1D = val;
      return;
    case Limit::MaxTextureDimension2D:
      limits->maxTextureDimension2D = val;
      return;
    case Limit::MaxTextureDimension3D:
      limits->maxTextureDimension3D = val;
      return;
    case Limit::MaxTextureArrayLayers:
      limits->maxTextureArrayLayers = val;
      return;
    case Limit::MaxBindGroups:
      limits->maxBindGroups = val;
      return;
    case Limit::MaxBindGroupsPlusVertexBuffers:
      limits->maxBindGroupsPlusVertexBuffers = val;
      return;
    case Limit::MaxBindingsPerBindGroup:
      limits->maxBindingsPerBindGroup = val;
      return;
    case Limit::MaxDynamicUniformBuffersPerPipelineLayout:
      limits->maxDynamicUniformBuffersPerPipelineLayout = val;
      return;
    case Limit::MaxDynamicStorageBuffersPerPipelineLayout:
      limits->maxDynamicStorageBuffersPerPipelineLayout = val;
      return;
    case Limit::MaxSampledTexturesPerShaderStage:
      limits->maxSampledTexturesPerShaderStage = val;
      return;
    case Limit::MaxSamplersPerShaderStage:
      limits->maxSamplersPerShaderStage = val;
      return;
    case Limit::MaxStorageBuffersPerShaderStage:
      limits->maxStorageBuffersPerShaderStage = val;
      return;
    case Limit::MaxStorageBuffersInVertexStage:
      return;
    case Limit::MaxStorageBuffersInFragmentStage:
      return;
    case Limit::MaxStorageTexturesPerShaderStage:
      limits->maxStorageTexturesPerShaderStage = val;
      return;
    case Limit::MaxStorageTexturesInVertexStage:
      return;
    case Limit::MaxStorageTexturesInFragmentStage:
      return;
    case Limit::MaxUniformBuffersPerShaderStage:
      limits->maxUniformBuffersPerShaderStage = val;
      return;
    case Limit::MaxUniformBufferBindingSize:
      limits->maxUniformBufferBindingSize = val;
      return;
    case Limit::MaxStorageBufferBindingSize:
      limits->maxStorageBufferBindingSize = val;
      return;
    case Limit::MinUniformBufferOffsetAlignment:
      limits->minUniformBufferOffsetAlignment = val;
      return;
    case Limit::MinStorageBufferOffsetAlignment:
      limits->minStorageBufferOffsetAlignment = val;
      return;
    case Limit::MaxVertexBuffers:
      limits->maxVertexBuffers = val;
      return;
    case Limit::MaxBufferSize:
      limits->maxBufferSize = val;
      return;
    case Limit::MaxVertexAttributes:
      limits->maxVertexAttributes = val;
      return;
    case Limit::MaxVertexBufferArrayStride:
      limits->maxVertexBufferArrayStride = val;
      return;
    case Limit::MaxInterStageShaderVariables:
      limits->maxInterStageShaderVariables = val;
      return;
    case Limit::MaxColorAttachments:
      limits->maxColorAttachments = val;
      return;
    case Limit::MaxColorAttachmentBytesPerSample:
      limits->maxColorAttachmentBytesPerSample = val;
      return;
    case Limit::MaxComputeWorkgroupStorageSize:
      limits->maxComputeWorkgroupStorageSize = val;
      return;
    case Limit::MaxComputeInvocationsPerWorkgroup:
      limits->maxComputeInvocationsPerWorkgroup = val;
      return;
    case Limit::MaxComputeWorkgroupSizeX:
      limits->maxComputeWorkgroupSizeX = val;
      return;
    case Limit::MaxComputeWorkgroupSizeY:
      limits->maxComputeWorkgroupSizeY = val;
      return;
    case Limit::MaxComputeWorkgroupSizeZ:
      limits->maxComputeWorkgroupSizeZ = val;
      return;
    case Limit::MaxComputeWorkgroupsPerDimension:
      limits->maxComputeWorkgroupsPerDimension = val;
      return;
  }
  MOZ_CRASH("Bad Limit");
}

WGPULimits DefaultLimits() {
  WGPULimits limits = WGPU_LIMITS_INIT;
  limits.maxTextureDimension1D = 8192;
  limits.maxTextureDimension2D = 8192;
  limits.maxTextureDimension3D = 2048;
  limits.maxTextureArrayLayers = 256;
  limits.maxBindGroups = 4;
  limits.maxBindGroupsPlusVertexBuffers = 24;
  limits.maxBindingsPerBindGroup = 1000;
  limits.maxDynamicUniformBuffersPerPipelineLayout = 8;
  limits.maxDynamicStorageBuffersPerPipelineLayout = 4;
  limits.maxSampledTexturesPerShaderStage = 16;
  limits.maxSamplersPerShaderStage = 16;
  limits.maxStorageBuffersPerShaderStage = 8;
  limits.maxStorageTexturesPerShaderStage = 4;
  limits.maxUniformBuffersPerShaderStage = 12;
  limits.maxUniformBufferBindingSize = 65536;
  limits.maxStorageBufferBindingSize = 128ull * 1024 * 1024;
  limits.minUniformBufferOffsetAlignment = 256;
  limits.minStorageBufferOffsetAlignment = 256;
  limits.maxVertexBuffers = 8;
  limits.maxBufferSize = 256ull * 1024 * 1024;
  limits.maxVertexAttributes = 16;
  limits.maxVertexBufferArrayStride = 2048;
  limits.maxInterStageShaderVariables = 16;
  limits.maxColorAttachments = 8;
  limits.maxColorAttachmentBytesPerSample = 32;
  limits.maxComputeWorkgroupStorageSize = 16384;
  limits.maxComputeInvocationsPerWorkgroup = 256;
  limits.maxComputeWorkgroupSizeX = 256;
  limits.maxComputeWorkgroupSizeY = 256;
  limits.maxComputeWorkgroupSizeZ = 64;
  limits.maxComputeWorkgroupsPerDimension = 65535;
  return limits;
}

}  // namespace mozilla::webgpu
