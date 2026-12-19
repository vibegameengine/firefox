/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#ifndef VGE_BEDROCK_WEBGPU_MAGMA_RT_ABI_H_
#define VGE_BEDROCK_WEBGPU_MAGMA_RT_ABI_H_

#include <stddef.h>
#include <stdint.h>

// Versioned C-ABI for the optional drop-in hardware Ray Tracing plugin
// (magma_rt.dll). Loaded lazily by magma_webgpu.dll (Dawn D3D12 backend).
// When magma_rt.dll is absent, WebGPU runs normally without the "ray-query"
// feature. When present on DXR 1.1 + SM 6.5+ hardware, BLAS/TLAS construction
// and TLAS SRV binding delegate through this ABI with zero per-ray overhead.

#ifdef __cplusplus
extern "C" {
#endif

static const uint32_t kMagmaRTAbiVersion = 1;

// Geometry flags
static const uint32_t kMagmaRTGeometryFlagNone = 0u;
static const uint32_t kMagmaRTGeometryFlagOpaque = 1u << 0;
static const uint32_t kMagmaRTGeometryFlagNoDuplicateAnyHit = 1u << 1;

// Build flags
static const uint32_t kMagmaRTBuildFlagNone = 0u;
static const uint32_t kMagmaRTBuildFlagAllowUpdate = 1u << 0;
static const uint32_t kMagmaRTBuildFlagAllowCompaction = 1u << 1;
static const uint32_t kMagmaRTBuildFlagPreferFastTrace = 1u << 2;
static const uint32_t kMagmaRTBuildFlagPreferFastBuild = 1u << 3;
static const uint32_t kMagmaRTBuildFlagLowMemory = 1u << 4;

// Instance flags
static const uint32_t kMagmaRTInstanceFlagNone = 0u;
static const uint32_t kMagmaRTInstanceFlagTriangleCullDisable = 1u << 0;
static const uint32_t kMagmaRTInstanceFlagTriangleFrontCounterclockwise = 1u << 1;
static const uint32_t kMagmaRTInstanceFlagForceOpaque = 1u << 2;
static const uint32_t kMagmaRTInstanceFlagForceNonOpaque = 1u << 3;

// sizeof(D3D12_RAYTRACING_INSTANCE_DESC)
static const uint32_t kMagmaRTTlasInstanceStrideBytes = 64u;

typedef struct MagmaRTPrebuildInfo {
  uint64_t resultDataMaxSizeInBytes;
  uint64_t scratchDataSizeInBytes;
  uint64_t updateScratchDataSizeInBytes;
} MagmaRTPrebuildInfo;

typedef struct MagmaRTBlasTriangleSizeDesc {
  uint32_t maxVertexCount;
  uint32_t maxPrimitiveCount;  // >0 if indexed, 0 if non-indexed
  uint32_t vertexDxgiFormat;   // DXGI_FORMAT
  uint32_t indexDxgiFormat;    // DXGI_FORMAT_UNKNOWN (0), R16_UINT (57), R32_UINT (42)
  uint32_t flags;              // kMagmaRTGeometryFlag*
} MagmaRTBlasTriangleSizeDesc;

typedef struct MagmaRTBlasTriangleBuildDesc {
  uint64_t vertexBufferGpuVa;
  uint64_t vertexStrideInBytes;
  uint32_t vertexCount;
  uint32_t vertexDxgiFormat;
  uint64_t indexBufferGpuVa;     // 0 if non-indexed
  uint32_t indexCount;           // 0 if non-indexed
  uint32_t indexDxgiFormat;      // DXGI_FORMAT_UNKNOWN (0) if non-indexed
  uint64_t transformBufferGpuVa; // 0 if no transform
  uint32_t flags;                // kMagmaRTGeometryFlag*
  uint32_t _pad;
} MagmaRTBlasTriangleBuildDesc;

typedef struct MagmaRTBlasBuildDesc {
  uint64_t destGpuVa;
  void* destResource;  // ID3D12Resource* for UAV barrier
  uint64_t scratchGpuVa;
  const MagmaRTBlasTriangleBuildDesc* geometries;
  uint32_t geometryCount;
  uint32_t buildFlags;  // kMagmaRTBuildFlag*
} MagmaRTBlasBuildDesc;

typedef struct MagmaRTTlasInstanceDesc {
  float transform[12];  // 3x4 row-major affine matrix
  uint32_t customIndex; // 24-bit InstanceID
  uint32_t mask;        // 8-bit InstanceMask
  uint32_t flags;       // kMagmaRTInstanceFlag*
  uint32_t _pad;
  uint64_t blasGpuVa;   // Resolved strictly inside GPU process
} MagmaRTTlasInstanceDesc;

typedef struct MagmaRTTlasBuildDesc {
  uint64_t destGpuVa;
  void* destResource;  // ID3D12Resource* for UAV barrier
  uint64_t scratchGpuVa;
  uint64_t instanceBufferGpuVa;
  void* instanceUploadMappedPtr;  // CPU-mapped upload buffer (64B * instanceCount)
  const MagmaRTTlasInstanceDesc* instances;
  uint32_t instanceCount;
  uint32_t buildFlags;  // kMagmaRTBuildFlag*
} MagmaRTTlasBuildDesc;

typedef struct MagmaRTApi {
  uint32_t abiVersion;
  uint32_t structSize;

  // Returns true iff d3d12Device supports DXR Tier 1.1+ and SM >= 6.5.
  bool (*isDeviceSupported)(void* d3d12Device, uint32_t highestShaderModel);

  // Computes BLAS allocation sizes via ID3D12Device5.
  bool (*getBlasPrebuildInfo)(void* d3d12Device,
                              const MagmaRTBlasTriangleSizeDesc* geometries,
                              uint32_t geometryCount,
                              uint32_t buildFlags,
                              MagmaRTPrebuildInfo* outInfo);

  // Computes TLAS allocation sizes via ID3D12Device5.
  bool (*getTlasPrebuildInfo)(void* d3d12Device,
                              uint32_t maxInstances,
                              uint32_t buildFlags,
                              MagmaRTPrebuildInfo* outInfo);

  // Records BuildRaytracingAccelerationStructure for BLAS + UAV barrier.
  bool (*buildBlas)(void* d3d12CommandList4, const MagmaRTBlasBuildDesc* desc);

  // Writes D3D12_RAYTRACING_INSTANCE_DESC[] and records TLAS build + UAV barrier.
  bool (*buildTlas)(void* d3d12CommandList4, const MagmaRTTlasBuildDesc* desc);

  // Creates a D3D12_SRV_DIMENSION_RAYTRACING_ACCELERATION_STRUCTURE view.
  bool (*writeTlasSrv)(void* d3d12Device,
                       uint64_t tlasGpuVa,
                       uint64_t cpuDescriptorHandlePtr);
} MagmaRTApi;

typedef const MagmaRTApi* (*MagmaRT_GetApiFn)(void);

#ifdef __cplusplus
}  // extern "C"
#endif

#endif  // VGE_BEDROCK_WEBGPU_MAGMA_RT_ABI_H_
