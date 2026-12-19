#include "vge/webgpu/VgeDawn.h"
#include "vge/webgpu/VgeDawnWire.h"

#include <windows.h>

#include <cstdlib>
#include <cstring>
#include <mutex>
#include <string>

#include "dawn/dawn_proc.h"

namespace vge::webgpu {

namespace {

const MagmaWebGPUApi* LoadWebGPUApi() {
  static const MagmaWebGPUApi* sApi = nullptr;
  static std::once_flag sOnce;
  std::call_once(sOnce, [] {
    HMODULE self = nullptr;
    wchar_t path[MAX_PATH] = {};
    DWORD pathLen = 0;
    if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                               GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                           reinterpret_cast<LPCWSTR>(&LoadWebGPUApi), &self) &&
        (pathLen = GetModuleFileNameW(self, path, MAX_PATH)) > 0 &&
        pathLen < MAX_PATH) {
      std::wstring dir(path, pathLen);
      const size_t slash = dir.find_last_of(L"\\/");
      if (slash != std::wstring::npos) {
        dir.resize(slash + 1);
      }
      const std::wstring dllPath = dir + L"magma_webgpu.dll";
      HMODULE mod = LoadLibraryExW(
          dllPath.c_str(), nullptr,
          LOAD_LIBRARY_SEARCH_DLL_LOAD_DIR | LOAD_LIBRARY_SEARCH_SYSTEM32);
      if (mod) {
        auto getApi = reinterpret_cast<MagmaWebGPUGetApiFn>(
            GetProcAddress(mod, "MagmaWebGPU_GetApi"));
        if (getApi) {
          const MagmaWebGPUApi* api = getApi();
          if (api && api->abiVersion == kMagmaWebGPUAbiVersion) {
            sApi = api;
          } else {
            FreeLibrary(mod);
          }
        } else {
          FreeLibrary(mod);
        }
      }
    }
  });
  return sApi;
}

bool ForwardToBigBuffer(
    const std::function<bool(mozilla::ipc::BigBuffer&&)>& aSink,
    const uint8_t* aData, size_t aLen) {
  if (!aSink || aLen == 0) {
    return aLen == 0;
  }
  mozilla::ipc::BigBuffer buf = mozilla::ipc::BigBuffer::TryAlloc(aLen);
  if (buf.Size() != aLen) {
    return false;
  }
  memcpy(buf.Data(), aData, aLen);
  return aSink(std::move(buf));
}

}  // namespace

bool IsAvailable() { return LoadWebGPUApi() != nullptr; }

bool RunDawnSmoke() {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api ? api->runSmoke() : false;
}

void InstallClientProcs() {
  if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
    dawnProcSetProcs(api->getClientProcs());
  }
}

bool DawnClient::OnSink(void* aUser, const uint8_t* aData, size_t aLen) {
  return ForwardToBigBuffer(static_cast<DawnClient*>(aUser)->mSink, aData,
                            aLen);
}

bool DawnClient::OnAllocShmem(void* aUser, size_t aSize, uint64_t* aOutId,
                              uint8_t** aOutData, void** aOutToken) {
  auto* self = static_cast<DawnClient*>(aUser);
  if (!self || !self->mShmemSink || aSize == 0) {
    return false;
  }
  const size_t capacity = mozilla::ipc::shared_memory::PageAlignedSize(aSize);
  auto handle = mozilla::ipc::shared_memory::Create(capacity);
  if (!handle) {
    return false;
  }
  auto cloned = handle.Clone();
  if (!cloned) {
    return false;
  }
  auto mapping = std::move(handle).Map();
  if (!mapping || mapping.Size() < aSize) {
    return false;
  }
  const uint64_t id = ++self->mNextShmemId;
  if (!self->mShmemSink(id, std::move(cloned), aSize)) {
    return false;
  }
  auto* owned = new mozilla::ipc::SharedMemoryMapping(std::move(mapping));
  *aOutId = id;
  *aOutData = owned->DataAs<uint8_t>();
  *aOutToken = owned;
  return true;
}

void DawnClient::OnFreeShmem(void*, void* aToken) {
  delete static_cast<mozilla::ipc::SharedMemoryMapping*>(aToken);
}

DawnClient::DawnClient(Sink aSink, ShmemSink aShmemSink)
    : mSink(std::move(aSink)), mShmemSink(std::move(aShmemSink)) {
  if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
    mImpl = api->createClient(&DawnClient::OnSink,
                              mShmemSink ? &DawnClient::OnAllocShmem : nullptr,
                              &DawnClient::OnFreeShmem, this);
  }
}

DawnClient::~DawnClient() {
  if (mImpl) {
    if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
      api->destroyClient(mImpl);
    }
    mImpl = nullptr;
  }
}

bool DawnClient::HandleReturn(std::span<const uint8_t> aBytes) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl &&
         api->clientHandleReturn(mImpl, aBytes.data(), aBytes.size());
}

bool DawnClient::Flush() {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl && api->clientFlush(mImpl);
}

void DawnClient::Disconnect() {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  if (api && mImpl) {
    api->clientDisconnect(mImpl);
  }
}

MagmaWebGPUReservedInstance DawnClient::ReserveInstance(
    const WGPUInstanceDescriptor* aDesc) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return (api && mImpl) ? api->clientReserveInstance(mImpl, aDesc)
                        : MagmaWebGPUReservedInstance{};
}

void DawnClient::ReclaimInstanceReservation(
    const MagmaWebGPUReservedInstance& aReserved) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  if (api && mImpl) {
    api->clientReclaimInstance(mImpl, aReserved.instance, aReserved.handle);
  }
}

MagmaWebGPUHandle DawnClient::GetDeviceHandle(WGPUDevice aDevice) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return (api && mImpl) ? api->clientGetDeviceHandle(mImpl, aDevice)
                        : MagmaWebGPUHandle{};
}

MagmaWebGPUReservedTexture DawnClient::ReserveTexture(
    WGPUDevice aDevice, const WGPUTextureDescriptor* aDesc) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return (api && mImpl) ? api->clientReserveTexture(mImpl, aDevice, aDesc)
                        : MagmaWebGPUReservedTexture{};
}

bool DawnServer::OnSink(void* aUser, const uint8_t* aData, size_t aLen) {
  return ForwardToBigBuffer(static_cast<DawnServer*>(aUser)->mSink, aData,
                            aLen);
}

void DawnServer::OnFreeShmem(void*, void* aToken) {
  delete static_cast<mozilla::ipc::SharedMemoryMapping*>(aToken);
}

DawnServer::DawnServer(Sink aSink, std::optional<AdapterLuid> aAdapterLuid)
    : mSink(std::move(aSink)) {
  if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
    mImpl = api->createServer(
        &DawnServer::OnSink, &DawnServer::OnFreeShmem, this,
        aAdapterLuid.has_value(),
        aAdapterLuid ? aAdapterLuid->mLowPart : 0,
        aAdapterLuid ? aAdapterLuid->mHighPart : 0);
  }
}

DawnServer::~DawnServer() {
  if (mImpl) {
    if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
      api->destroyServer(mImpl);
    }
    mImpl = nullptr;
  }
}

const DawnProcTable& DawnServer::Procs() {
  if (const MagmaWebGPUApi* api = LoadWebGPUApi()) {
    return *api->getServerProcs();
  }
  static const DawnProcTable kEmpty = {};
  return kEmpty;
}

WGPUInstance DawnServer::NativeInstance() const {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return (api && mImpl) ? api->serverNativeInstance(mImpl) : nullptr;
}

bool DawnServer::InjectInstance(uint32_t aId, uint32_t aGeneration) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl && api->serverInjectInstance(mImpl, aId, aGeneration);
}

bool DawnServer::RegisterShmem(uint64_t aId,
                               mozilla::ipc::SharedMemoryMapping&& aMapping,
                               size_t aSize) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  if (!api || !mImpl || !aMapping || aMapping.Size() < aSize) {
    return false;
  }
  auto* owned = new mozilla::ipc::SharedMemoryMapping(std::move(aMapping));
  if (!api->serverRegisterShmem(mImpl, aId, owned->DataAs<uint8_t>(), aSize,
                                owned)) {
    delete owned;
    return false;
  }
  return true;
}

bool DawnServer::HandleCommands(std::span<const uint8_t> aBytes) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl &&
         api->serverHandleCommands(mImpl, aBytes.data(), aBytes.size());
}

bool DawnServer::Tick() {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl && api->serverTick(mImpl);
}

bool DawnServer::Flush() {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl && api->serverFlush(mImpl);
}

void DawnServer::PushDeviceOrigin(std::string aOrigin) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  if (api && mImpl) {
    api->serverPushDeviceOrigin(mImpl, aOrigin.data(), aOrigin.size());
  }
}

WGPUDevice DawnServer::GetDevice(uint32_t aId, uint32_t aGeneration) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return (api && mImpl) ? api->serverGetDevice(mImpl, aId, aGeneration)
                        : nullptr;
}

bool DawnServer::InjectTexture(WGPUTexture aTexture, uint32_t aId,
                               uint32_t aGeneration, uint32_t aDeviceId,
                               uint32_t aDeviceGeneration) {
  const MagmaWebGPUApi* api = LoadWebGPUApi();
  return api && mImpl &&
         api->serverInjectTexture(mImpl, aTexture, aId, aGeneration, aDeviceId,
                                  aDeviceGeneration);
}

}  // namespace vge::webgpu
