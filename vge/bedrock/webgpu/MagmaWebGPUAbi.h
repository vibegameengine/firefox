#ifndef VGE_WEBGPU_MAGMAWEBGPUABI_H_
#define VGE_WEBGPU_MAGMAWEBGPUABI_H_

#include <cstddef>
#include <cstdint>

#include "dawn/webgpu.h"

struct DawnProcTable;

extern "C" {

constexpr uint32_t kMagmaWebGPUAbiVersion = 2;

struct MagmaWebGPUHandle {
  uint32_t id = 0;
  uint32_t generation = 0;
};

struct MagmaWebGPUReservedInstance {
  WGPUInstance instance = nullptr;
  MagmaWebGPUHandle handle;
};

struct MagmaWebGPUReservedTexture {
  WGPUTexture texture = nullptr;
  MagmaWebGPUHandle handle;
};

using MagmaWebGPUSinkFn = bool (*)(void* aUser, const uint8_t* aData,
                                   size_t aLen);
using MagmaWebGPUAllocShmemFn = bool (*)(void* aUser, size_t aSize,
                                         uint64_t* aOutId, uint8_t** aOutData,
                                         void** aOutToken);
using MagmaWebGPUFreeShmemFn = void (*)(void* aUser, void* aToken);

struct MagmaWebGPUApi {
  uint32_t abiVersion;

  const DawnProcTable* (*getClientProcs)();
  const DawnProcTable* (*getServerProcs)();

  void* (*createClient)(MagmaWebGPUSinkFn aSink,
                        MagmaWebGPUAllocShmemFn aAllocShmem,
                        MagmaWebGPUFreeShmemFn aFreeShmem, void* aUser);
  void (*destroyClient)(void* aClient);
  bool (*clientHandleReturn)(void* aClient, const uint8_t* aData, size_t aLen);
  bool (*clientFlush)(void* aClient);
  void (*clientDisconnect)(void* aClient);
  MagmaWebGPUReservedInstance (*clientReserveInstance)(
      void* aClient, const WGPUInstanceDescriptor* aDesc);
  void (*clientReclaimInstance)(void* aClient, WGPUInstance aInstance,
                                MagmaWebGPUHandle aHandle);
  MagmaWebGPUHandle (*clientGetDeviceHandle)(void* aClient, WGPUDevice aDevice);
  MagmaWebGPUReservedTexture (*clientReserveTexture)(
      void* aClient, WGPUDevice aDevice, const WGPUTextureDescriptor* aDesc);

  void* (*createServer)(MagmaWebGPUSinkFn aSink,
                        MagmaWebGPUFreeShmemFn aFreeShmem, void* aUser,
                        bool aHasLuid, uint32_t aLuidLow, int32_t aLuidHigh);
  void (*destroyServer)(void* aServer);
  bool (*serverInjectInstance)(void* aServer, uint32_t aId,
                               uint32_t aGeneration);
  bool (*serverRegisterShmem)(void* aServer, uint64_t aId, uint8_t* aData,
                              size_t aSize, void* aToken);
  bool (*serverHandleCommands)(void* aServer, const uint8_t* aData,
                               size_t aLen);
  bool (*serverTick)(void* aServer);
  bool (*serverFlush)(void* aServer);
  WGPUDevice (*serverGetDevice)(void* aServer, uint32_t aId,
                                uint32_t aGeneration);
  bool (*serverInjectTexture)(void* aServer, WGPUTexture aTexture, uint32_t aId,
                              uint32_t aGeneration, uint32_t aDeviceId,
                              uint32_t aDeviceGeneration);
  WGPUInstance (*serverNativeInstance)(void* aServer);
  void (*serverPushDeviceOrigin)(void* aServer, const char* aData, size_t aLen);

  bool (*runSmoke)();
};

using MagmaWebGPUGetApiFn = const MagmaWebGPUApi* (*)();

}  // extern "C"

#endif
