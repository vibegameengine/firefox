#ifndef VGE_BEDROCK_WEBGPU_MAGMA_NR_ABI_H_
#define VGE_BEDROCK_WEBGPU_MAGMA_NR_ABI_H_

#include <stddef.h>
#include <stdint.h>

#ifdef __cplusplus
extern "C" {
#endif

static const uint32_t kMagmaNRAbiVersion = 1;

static const uint32_t kMagmaNRFlagEnabled = 1u << 0;
static const uint32_t kMagmaNRFlagAutoMask = 1u << 1;
static const uint32_t kMagmaNRFlagTemporal = 1u << 2;
static const uint32_t kMagmaNRFlagReset = 1u << 3;
static const uint32_t kMagmaNRFlagDepthInverted = 1u << 4;
static const uint32_t kMagmaNRFlagOutputSrgb = 1u << 5;
static const uint32_t kMagmaNRFlagInputSrgb = 1u << 6;
static const uint32_t kMagmaNRFlagAutoOpticalFlow = 1u << 7;
static const uint32_t kMagmaNRFlagSplitView = 1u << 8;
static const uint32_t kMagmaNRFlagOutputBgra = 1u << 9;
static const uint32_t kMagmaNRFlagFlipY = 1u << 10;

typedef struct MagmaNRSessionDesc {
  uint32_t width;
  uint32_t height;
  uint32_t colorDxgiFormat;
  uint32_t outputDxgiFormat;
  uint32_t motionDxgiFormat;
  int32_t preset;
  const char* modelPath;
} MagmaNRSessionDesc;

typedef struct MagmaNREvalDesc {
  void* colorResource;
  void* outputResource;
  void* depthResource;
  void* motionResource;
  float intensity;
  float localToneStrength;
  float localStructureStrength;
  float skinStructureStrength;
  int32_t style;
  float paperWhite;
  float colorStrength;
  float motionVectorScaleX;
  float motionVectorScaleY;
  uint32_t flags;
} MagmaNREvalDesc;

typedef struct MagmaNRD3D11EvalDesc {
  void* srcTexture;
  void* dstTexture;
  float intensity;
  float localToneStrength;
  float localStructureStrength;
  float skinStructureStrength;
  int32_t style;
  float paperWhite;
  float colorStrength;
  float splitPosition;
  uint32_t flags;
} MagmaNRD3D11EvalDesc;

typedef struct MagmaNRApi {
  uint32_t abiVersion;
  uint32_t structSize;

  bool (*isDeviceSupported)(void* d3d12Device);

  void* (*createSession)(void* d3d12Device, const MagmaNRSessionDesc* desc);

  bool (*prepareInputCopy)(void* d3d12CommandList,
                           void* session,
                           const MagmaNREvalDesc* desc);

  bool (*dispatchAndSync)(void* d3d12CommandQueue,
                          void* session,
                          const MagmaNREvalDesc* desc);

  bool (*copyOutput)(void* d3d12CommandList,
                     void* session,
                     const MagmaNREvalDesc* desc);

  void (*destroySession)(void* session);

  bool (*isD3D11Supported)(void* d3d11Device);

  void* (*createD3D11Session)(void* d3d11Device,
                              const MagmaNRSessionDesc* desc);

  bool (*processD3D11)(void* d3d11Context,
                       void* session,
                       const MagmaNRD3D11EvalDesc* desc);

  void (*destroyD3D11Session)(void* session);
} MagmaNRApi;

typedef const MagmaNRApi* (*MagmaNR_GetApiFn)(void);

#ifdef __cplusplus
}
#endif

#endif
