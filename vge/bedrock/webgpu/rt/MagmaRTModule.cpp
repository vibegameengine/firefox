/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "MagmaRTAbi.h"

#include <d3d12.h>
#include <wrl/client.h>

#include <cstring>
#include <vector>

using Microsoft::WRL::ComPtr;

namespace {

static_assert(sizeof(D3D12_RAYTRACING_INSTANCE_DESC) ==
                  kMagmaRTTlasInstanceStrideBytes,
              "Instance desc stride mismatch");

static constexpr uint32_t kMaxBlasGeometries = 1024;
static constexpr uint32_t kMaxTlasInstances = 16777216;

static inline bool AlignUp256Checked(uint64_t value, uint64_t* out) {
  const uint64_t align = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BYTE_ALIGNMENT;
  if (value > UINT64_MAX - (align - 1u)) {
    return false;
  }
  uint64_t aligned = (value + align - 1u) & ~(align - 1u);
  *out = aligned < align ? align : aligned;
  return true;
}

static D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS ToD3D12BuildFlags(
    uint32_t flags) {
  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAGS out =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_NONE;
  if (flags & kMagmaRTBuildFlagAllowUpdate) {
    out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_UPDATE;
  }
  if (flags & kMagmaRTBuildFlagAllowCompaction) {
    out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_ALLOW_COMPACTION;
  }
  if (flags & kMagmaRTBuildFlagPreferFastTrace) {
    out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_TRACE;
  }
  if (flags & kMagmaRTBuildFlagPreferFastBuild) {
    out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_PREFER_FAST_BUILD;
  }
  if (flags & kMagmaRTBuildFlagLowMemory) {
    out |= D3D12_RAYTRACING_ACCELERATION_STRUCTURE_BUILD_FLAG_MINIMIZE_MEMORY;
  }
  return out;
}

static D3D12_RAYTRACING_GEOMETRY_FLAGS ToD3D12GeomFlags(uint32_t flags) {
  D3D12_RAYTRACING_GEOMETRY_FLAGS out = D3D12_RAYTRACING_GEOMETRY_FLAG_NONE;
  if (flags & kMagmaRTGeometryFlagOpaque) {
    out |= D3D12_RAYTRACING_GEOMETRY_FLAG_OPAQUE;
  }
  if (flags & kMagmaRTGeometryFlagNoDuplicateAnyHit) {
    out |= D3D12_RAYTRACING_GEOMETRY_FLAG_NO_DUPLICATE_ANYHIT_INVOCATION;
  }
  return out;
}

static UINT ToD3D12InstanceFlags(uint32_t flags) {
  UINT out = D3D12_RAYTRACING_INSTANCE_FLAG_NONE;
  if (flags & kMagmaRTInstanceFlagTriangleCullDisable) {
    out |= D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_CULL_DISABLE;
  }
  if (flags & kMagmaRTInstanceFlagTriangleFrontCounterclockwise) {
    out |= D3D12_RAYTRACING_INSTANCE_FLAG_TRIANGLE_FRONT_COUNTERCLOCKWISE;
  }
  if (flags & kMagmaRTInstanceFlagForceOpaque) {
    out |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_OPAQUE;
  }
  if (flags & kMagmaRTInstanceFlagForceNonOpaque) {
    out |= D3D12_RAYTRACING_INSTANCE_FLAG_FORCE_NON_OPAQUE;
  }
  return out;
}

static bool IsDeviceSupportedImpl(void* aD3d12Device,
                                  uint32_t aHighestShaderModel) {
  if (!aD3d12Device || aHighestShaderModel < 65) {
    return false;
  }
  auto* device = static_cast<ID3D12Device*>(aD3d12Device);
  ComPtr<ID3D12Device5> device5;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) || !device5) {
    return false;
  }
  D3D12_FEATURE_DATA_D3D12_OPTIONS5 options5 = {};
  if (FAILED(device5->CheckFeatureSupport(D3D12_FEATURE_D3D12_OPTIONS5,
                                          &options5, sizeof(options5)))) {
    return false;
  }
  return options5.RaytracingTier >= D3D12_RAYTRACING_TIER_1_1;
}

static bool GetBlasPrebuildInfoImpl(
    void* aD3d12Device, const MagmaRTBlasTriangleSizeDesc* aGeometries,
    uint32_t aGeometryCount, uint32_t aBuildFlags,
    MagmaRTPrebuildInfo* aOutInfo) {
  if (!aD3d12Device || !aOutInfo || aGeometryCount > kMaxBlasGeometries) {
    return false;
  }
  if (aGeometryCount > 0 && !aGeometries) {
    return false;
  }
  auto* device = static_cast<ID3D12Device*>(aD3d12Device);
  ComPtr<ID3D12Device5> device5;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) || !device5) {
    return false;
  }

  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms(aGeometryCount);
  for (uint32_t i = 0; i < aGeometryCount; ++i) {
    const auto& src = aGeometries[i];
    if (src.indexDxgiFormat != 0 && src.maxPrimitiveCount > (UINT32_MAX / 3u)) {
      return false;
    }
    auto& dst = geoms[i];
    dst = {};
    dst.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    dst.Flags = ToD3D12GeomFlags(src.flags);
    dst.Triangles.Transform3x4 = 0;
    dst.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(src.vertexDxgiFormat);
    dst.Triangles.VertexCount = src.maxVertexCount;
    dst.Triangles.VertexBuffer.StartAddress = 0;
    dst.Triangles.VertexBuffer.StrideInBytes = 0;
    dst.Triangles.IndexFormat = static_cast<DXGI_FORMAT>(src.indexDxgiFormat);
    dst.Triangles.IndexCount =
        (dst.Triangles.IndexFormat != DXGI_FORMAT_UNKNOWN)
            ? (src.maxPrimitiveCount * 3u)
            : 0u;
    dst.Triangles.IndexBuffer = 0;
  }

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
  inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  inputs.Flags = ToD3D12BuildFlags(aBuildFlags);
  inputs.NumDescs = aGeometryCount;
  inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  inputs.pGeometryDescs = geoms.empty() ? nullptr : geoms.data();

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
  device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

  if (!AlignUp256Checked(info.ResultDataMaxSizeInBytes,
                         &aOutInfo->resultDataMaxSizeInBytes) ||
      !AlignUp256Checked(info.ScratchDataSizeInBytes,
                         &aOutInfo->scratchDataSizeInBytes) ||
      !AlignUp256Checked(info.UpdateScratchDataSizeInBytes,
                         &aOutInfo->updateScratchDataSizeInBytes)) {
    return false;
  }
  return true;
}

static bool GetTlasPrebuildInfoImpl(void* aD3d12Device, uint32_t aMaxInstances,
                                    uint32_t aBuildFlags,
                                    MagmaRTPrebuildInfo* aOutInfo) {
  if (!aD3d12Device || !aOutInfo || aMaxInstances > kMaxTlasInstances) {
    return false;
  }
  auto* device = static_cast<ID3D12Device*>(aD3d12Device);
  ComPtr<ID3D12Device5> device5;
  if (FAILED(device->QueryInterface(IID_PPV_ARGS(&device5))) || !device5) {
    return false;
  }

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_INPUTS inputs = {};
  inputs.Type = D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  inputs.Flags = ToD3D12BuildFlags(aBuildFlags);
  inputs.NumDescs = aMaxInstances;
  inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  inputs.InstanceDescs = 0;

  D3D12_RAYTRACING_ACCELERATION_STRUCTURE_PREBUILD_INFO info = {};
  device5->GetRaytracingAccelerationStructurePrebuildInfo(&inputs, &info);

  if (!AlignUp256Checked(info.ResultDataMaxSizeInBytes,
                         &aOutInfo->resultDataMaxSizeInBytes) ||
      !AlignUp256Checked(info.ScratchDataSizeInBytes,
                         &aOutInfo->scratchDataSizeInBytes) ||
      !AlignUp256Checked(info.UpdateScratchDataSizeInBytes,
                         &aOutInfo->updateScratchDataSizeInBytes)) {
    return false;
  }
  return true;
}

static bool BuildBlasImpl(void* aD3d12CommandList4,
                          const MagmaRTBlasBuildDesc* aDesc) {
  if (!aD3d12CommandList4 || !aDesc || !aDesc->destGpuVa ||
      !aDesc->scratchGpuVa || aDesc->geometryCount > kMaxBlasGeometries) {
    return false;
  }
  if (aDesc->geometryCount > 0 && !aDesc->geometries) {
    return false;
  }

  auto* cmdList4 =
      static_cast<ID3D12GraphicsCommandList4*>(aD3d12CommandList4);

  std::vector<D3D12_RAYTRACING_GEOMETRY_DESC> geoms(aDesc->geometryCount);
  for (uint32_t i = 0; i < aDesc->geometryCount; ++i) {
    const auto& src = aDesc->geometries[i];
    auto& dst = geoms[i];
    dst = {};
    dst.Type = D3D12_RAYTRACING_GEOMETRY_TYPE_TRIANGLES;
    dst.Flags = ToD3D12GeomFlags(src.flags);
    dst.Triangles.Transform3x4 = src.transformBufferGpuVa;
    dst.Triangles.VertexFormat = static_cast<DXGI_FORMAT>(src.vertexDxgiFormat);
    dst.Triangles.VertexCount = src.vertexCount;
    dst.Triangles.VertexBuffer.StartAddress = src.vertexBufferGpuVa;
    dst.Triangles.VertexBuffer.StrideInBytes = src.vertexStrideInBytes;
    dst.Triangles.IndexFormat = static_cast<DXGI_FORMAT>(src.indexDxgiFormat);
    dst.Triangles.IndexCount = src.indexCount;
    dst.Triangles.IndexBuffer = src.indexBufferGpuVa;
  }

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc = {};
  buildDesc.DestAccelerationStructureData = aDesc->destGpuVa;
  buildDesc.ScratchAccelerationStructureData = aDesc->scratchGpuVa;
  buildDesc.SourceAccelerationStructureData = 0;
  buildDesc.Inputs.Type =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_BOTTOM_LEVEL;
  buildDesc.Inputs.Flags = ToD3D12BuildFlags(aDesc->buildFlags);
  buildDesc.Inputs.NumDescs = aDesc->geometryCount;
  buildDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  buildDesc.Inputs.pGeometryDescs = geoms.empty() ? nullptr : geoms.data();

  cmdList4->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);

  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.UAV.pResource = static_cast<ID3D12Resource*>(aDesc->destResource);
  cmdList4->ResourceBarrier(1, &barrier);
  return true;
}

static bool BuildTlasImpl(void* aD3d12CommandList4,
                          const MagmaRTTlasBuildDesc* aDesc) {
  if (!aD3d12CommandList4 || !aDesc || !aDesc->destGpuVa ||
      !aDesc->scratchGpuVa || aDesc->instanceCount > kMaxTlasInstances) {
    return false;
  }
  if (aDesc->instanceCount > 0 &&
      (!aDesc->instances || !aDesc->instanceUploadMappedPtr ||
       !aDesc->instanceBufferGpuVa)) {
    return false;
  }

  auto* cmdList4 =
      static_cast<ID3D12GraphicsCommandList4*>(aD3d12CommandList4);

  auto* d3dInstances = static_cast<D3D12_RAYTRACING_INSTANCE_DESC*>(
      aDesc->instanceUploadMappedPtr);
  for (uint32_t i = 0; i < aDesc->instanceCount; ++i) {
    const auto& src = aDesc->instances[i];
    auto& dst = d3dInstances[i];
    std::memcpy(dst.Transform, src.transform, sizeof(dst.Transform));
    dst.InstanceID = src.customIndex & 0xFFFFFFu;
    dst.InstanceMask = src.mask & 0xFFu;
    dst.InstanceContributionToHitGroupIndex = 0u;
    dst.Flags = ToD3D12InstanceFlags(src.flags);
    dst.AccelerationStructure = src.blasGpuVa;
  }

  D3D12_BUILD_RAYTRACING_ACCELERATION_STRUCTURE_DESC buildDesc = {};
  buildDesc.DestAccelerationStructureData = aDesc->destGpuVa;
  buildDesc.ScratchAccelerationStructureData = aDesc->scratchGpuVa;
  buildDesc.SourceAccelerationStructureData = 0;
  buildDesc.Inputs.Type =
      D3D12_RAYTRACING_ACCELERATION_STRUCTURE_TYPE_TOP_LEVEL;
  buildDesc.Inputs.Flags = ToD3D12BuildFlags(aDesc->buildFlags);
  buildDesc.Inputs.NumDescs = aDesc->instanceCount;
  buildDesc.Inputs.DescsLayout = D3D12_ELEMENTS_LAYOUT_ARRAY;
  buildDesc.Inputs.InstanceDescs =
      aDesc->instanceCount > 0 ? aDesc->instanceBufferGpuVa : 0;

  cmdList4->BuildRaytracingAccelerationStructure(&buildDesc, 0, nullptr);

  D3D12_RESOURCE_BARRIER barrier = {};
  barrier.Type = D3D12_RESOURCE_BARRIER_TYPE_UAV;
  barrier.Flags = D3D12_RESOURCE_BARRIER_FLAG_NONE;
  barrier.UAV.pResource = static_cast<ID3D12Resource*>(aDesc->destResource);
  cmdList4->ResourceBarrier(1, &barrier);
  return true;
}

static bool WriteTlasSrvImpl(void* aD3d12Device, uint64_t aTlasGpuVa,
                             uint64_t aCpuDescriptorHandlePtr) {
  if (!aD3d12Device || !aTlasGpuVa || !aCpuDescriptorHandlePtr) {
    return false;
  }
  auto* device = static_cast<ID3D12Device*>(aD3d12Device);

  D3D12_SHADER_RESOURCE_VIEW_DESC srvDesc = {};
  srvDesc.Format = DXGI_FORMAT_UNKNOWN;
  srvDesc.ViewDimension =
      D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE;
  srvDesc.Shader4ComponentMapping = D3D12_DEFAULT_SHADER_4_COMPONENT_MAPPING;
  srvDesc.RaytracingAccelerationStructure.Location = aTlasGpuVa;

  D3D12_CPU_DESCRIPTOR_HANDLE handle;
  handle.ptr = static_cast<SIZE_T>(aCpuDescriptorHandlePtr);
  device->CreateShaderResourceView(nullptr, &srvDesc, handle);
  return true;
}

static const MagmaRTApi kApi = {
    kMagmaRTAbiVersion,
    static_cast<uint32_t>(sizeof(MagmaRTApi)),
    &IsDeviceSupportedImpl,
    &GetBlasPrebuildInfoImpl,
    &GetTlasPrebuildInfoImpl,
    &BuildBlasImpl,
    &BuildTlasImpl,
    &WriteTlasSrvImpl,
};

}  // namespace

extern "C" __declspec(dllexport) const MagmaRTApi* MagmaRT_GetApi(void) {
  return &kApi;
}
