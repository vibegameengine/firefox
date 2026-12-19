#ifndef VGE_WEBGPU_VGEDAWNWIRE_H_
#define VGE_WEBGPU_VGEDAWNWIRE_H_

#include <cstddef>
#include <cstdint>
#include <functional>
#include <optional>
#include <span>
#include <string>

#include "dawn/webgpu.h"
#include "mozilla/ipc/BigBuffer.h"
#include "mozilla/ipc/SharedMemoryHandle.h"
#include "mozilla/ipc/SharedMemoryMapping.h"
#include "vge/webgpu/MagmaWebGPUAbi.h"

struct DawnProcTable;

namespace vge::webgpu {

bool IsAvailable();

class DawnClient final {
 public:
  using Sink = std::function<bool(mozilla::ipc::BigBuffer&&)>;
  using ShmemSink = std::function<bool(
      uint64_t, mozilla::ipc::MutableSharedMemoryHandle&&, uint64_t)>;

  DawnClient(Sink aSink, ShmemSink aShmemSink = nullptr);
  ~DawnClient();

  bool HandleReturn(std::span<const uint8_t> aBytes);
  bool Flush();
  void Disconnect();
  MagmaWebGPUReservedInstance ReserveInstance(
      const WGPUInstanceDescriptor* aDesc);
  void ReclaimInstanceReservation(const MagmaWebGPUReservedInstance& aReserved);
  MagmaWebGPUHandle GetDeviceHandle(WGPUDevice aDevice);
  MagmaWebGPUReservedTexture ReserveTexture(
      WGPUDevice aDevice, const WGPUTextureDescriptor* aDesc);

 private:
  static bool OnSink(void* aUser, const uint8_t* aData, size_t aLen);
  static bool OnAllocShmem(void* aUser, size_t aSize, uint64_t* aOutId,
                           uint8_t** aOutData, void** aOutToken);
  static void OnFreeShmem(void* aUser, void* aToken);

  Sink mSink;
  ShmemSink mShmemSink;
  uint64_t mNextShmemId = 0;
  void* mImpl = nullptr;
};

struct AdapterLuid {
  uint32_t mLowPart = 0;
  int32_t mHighPart = 0;
};

class DawnServer final {
 public:
  using Sink = std::function<bool(mozilla::ipc::BigBuffer&&)>;

  DawnServer(Sink aSink, std::optional<AdapterLuid> aAdapterLuid);
  ~DawnServer();

  bool InjectInstance(uint32_t aId, uint32_t aGeneration);
  bool RegisterShmem(uint64_t aId,
                     mozilla::ipc::SharedMemoryMapping&& aMapping,
                     size_t aSize);
  bool HandleCommands(std::span<const uint8_t> aBytes);
  bool Tick();
  bool Flush();

  WGPUDevice GetDevice(uint32_t aId, uint32_t aGeneration);
  bool InjectTexture(WGPUTexture aTexture, uint32_t aId, uint32_t aGeneration,
                     uint32_t aDeviceId, uint32_t aDeviceGeneration);
  WGPUInstance NativeInstance() const;

  void PushDeviceOrigin(std::string aOrigin);

  static const DawnProcTable& Procs();

 private:
  static bool OnSink(void* aUser, const uint8_t* aData, size_t aLen);
  static void OnFreeShmem(void* aUser, void* aToken);

  Sink mSink;
  void* mImpl = nullptr;
};

void InstallClientProcs();

}  // namespace vge::webgpu

#endif
