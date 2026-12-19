#include "vge/webgpu/MagmaWebGPUAbi.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <chrono>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <deque>
#include <memory>
#include <mutex>
#include <optional>
#include <span>
#include <string>
#include <thread>
#include <unordered_map>
#include <vector>

#include "dawn/dawn_proc.h"
#include "dawn/native/D3DBackend.h"
#include "dawn/native/DawnNative.h"
#include "dawn/platform/DawnPlatform.h"
#include "dawn/wire/Wire.h"
#include "dawn/wire/WireClient.h"
#include "dawn/wire/WireServer.h"
#include "vge/webgpu/VgeDawn.h"
#include "vge/webgpu/VgeShaderCache.h"

namespace {

using namespace vge::webgpu;

constexpr size_t kMaximumAllocationSize = 64 * 1024 * 1024;
constexpr size_t kCommandChunkSize = 1024 * 1024;

struct Luid {
  uint32_t low = 0;
  int32_t high = 0;
};

struct ServerImpl;
thread_local ServerImpl* tCurrentServer = nullptr;
thread_local std::optional<Luid> tAdapterLuid;

class ScopedServer final {
 public:
  ScopedServer(ServerImpl* aServer, const std::optional<Luid>& aLuid)
      : mPrevServer(tCurrentServer), mPrevLuid(tAdapterLuid) {
    tCurrentServer = aServer;
    tAdapterLuid = aLuid;
  }
  ~ScopedServer() {
    tCurrentServer = mPrevServer;
    tAdapterLuid = mPrevLuid;
  }

 private:
  ServerImpl* mPrevServer;
  std::optional<Luid> mPrevLuid;
};

class VecWireBuffer final : public dawn::wire::CommandSerializer {
 public:
  VecWireBuffer(MagmaWebGPUSinkFn aSink, void* aUser)
      : mSink(aSink), mUser(aUser) {}

  ~VecWireBuffer() override { free(mBuf); }

  std::optional<std::span<volatile std::byte>> GetCommandSpace(
      size_t aSize) override {
    if (aSize > kMaximumAllocationSize) {
      return std::nullopt;
    }
    if (mLen + aSize > mCap) {
      if (!Flush()) {
        return std::nullopt;
      }
      const size_t cap = std::max(aSize, kCommandChunkSize);
      if (mCap < cap) {
        free(mBuf);
        mBuf = static_cast<uint8_t*>(malloc(cap));
        if (!mBuf) {
          mCap = 0;
          return std::nullopt;
        }
        mCap = cap;
      }
    }
    const size_t offset = mLen;
    mLen = offset + aSize;
    return std::span<volatile std::byte>(
        reinterpret_cast<volatile std::byte*>(mBuf + offset), aSize);
  }

  bool Flush() override {
    if (mLen == 0) {
      return true;
    }
    const size_t count = mLen;
    mLen = 0;
    const bool ok = mSink ? mSink(mUser, mBuf, count) : false;
    if (count <= kCommandChunkSize && mCap > kCommandChunkSize * 4) {
      free(mBuf);
      mBuf = nullptr;
      mCap = 0;
    }
    return ok;
  }

  size_t GetMaximumAllocationSize() const override {
    return kMaximumAllocationSize;
  }

 private:
  MagmaWebGPUSinkFn mSink = nullptr;
  void* mUser = nullptr;
  uint8_t* mBuf = nullptr;
  size_t mCap = 0;
  size_t mLen = 0;
};

struct ShmemWireDesc {
  uint64_t id = 0;
  uint64_t size = 0;
};

class ClientShmemTransferService final
    : public dawn::wire::client::MemoryTransferService {
 public:
  ClientShmemTransferService(MagmaWebGPUAllocShmemFn aAlloc,
                             MagmaWebGPUFreeShmemFn aFree, void* aUser)
      : mAlloc(aAlloc), mFree(aFree), mUser(aUser) {}

  std::unique_ptr<MemoryHandle> CreateMemoryHandle(size_t aSize) override {
    return CreateMemoryHandle(aSize, MemoryHandleUse::MappedBuffer);
  }

  std::unique_ptr<MemoryHandle> CreateMemoryHandle(
      size_t aSize, MemoryHandleUse) override {
    if (aSize == 0) {
      return std::make_unique<Handle>(0, nullptr, 0, nullptr, nullptr, nullptr);
    }
    if (!mAlloc) {
      return nullptr;
    }
    uint64_t id = 0;
    uint8_t* data = nullptr;
    void* token = nullptr;
    if (!mAlloc(mUser, aSize, &id, &data, &token) || !data || id == 0) {
      return nullptr;
    }
    return std::make_unique<Handle>(id, data, aSize, token, mFree, mUser);
  }

 private:
  class Handle final : public MemoryHandle {
   public:
    Handle(uint64_t aId, uint8_t* aData, size_t aSize, void* aToken,
           MagmaWebGPUFreeShmemFn aFree, void* aUser)
        : mId(aId),
          mData(aData),
          mSize(aSize),
          mToken(aToken),
          mFree(aFree),
          mUser(aUser) {}

    ~Handle() override {
      if (mToken && mFree) {
        mFree(mUser, mToken);
      }
    }

    bool IsInitialized() const override { return true; }

    size_t GetSerializeCreateSize() const override {
      return sizeof(ShmemWireDesc);
    }

    void SerializeCreate(
        std::span<volatile std::byte> aSerializeSpace) const override {
      const ShmemWireDesc wire{mId, static_cast<uint64_t>(mSize)};
      const auto* bytes = reinterpret_cast<const std::byte*>(&wire);
      for (size_t i = 0; i < sizeof(ShmemWireDesc); ++i) {
        aSerializeSpace[i] = bytes[i];
      }
    }

    std::span<std::byte> GetData() const override {
      return {reinterpret_cast<std::byte*>(mData), mSize};
    }

    size_t GetSerializeDataUpdateSize(size_t, size_t) const override {
      return 0;
    }

    void SerializeDataUpdate(std::span<volatile std::byte>, size_t,
                             size_t) const override {}

    bool DeserializeDataUpdate(std::span<const std::byte> aData, size_t aOffset,
                               size_t aSize) override {
      return aData.empty() && aOffset <= mSize && aSize <= mSize - aOffset;
    }

   private:
    uint64_t mId = 0;
    uint8_t* mData = nullptr;
    size_t mSize = 0;
    void* mToken = nullptr;
    MagmaWebGPUFreeShmemFn mFree = nullptr;
    void* mUser = nullptr;
  };

  MagmaWebGPUAllocShmemFn mAlloc = nullptr;
  MagmaWebGPUFreeShmemFn mFree = nullptr;
  void* mUser = nullptr;
};

class ServerShmemTransferService final
    : public dawn::wire::server::MemoryTransferService {
 public:
  ServerShmemTransferService(MagmaWebGPUFreeShmemFn aFree, void* aUser)
      : mFree(aFree), mUser(aUser) {}

  ~ServerShmemTransferService() override {
    for (auto& [id, entry] : mPending) {
      if (entry.token && mFree) {
        mFree(mUser, entry.token);
      }
    }
    mPending.clear();
  }

  bool Register(uint64_t aId, uint8_t* aData, size_t aSize, void* aToken) {
    if (aId == 0 || !aData || aSize == 0) {
      return false;
    }
    auto [it, inserted] = mPending.emplace(aId, Entry{aData, aSize, aToken});
    return inserted;
  }

  std::unique_ptr<MemoryHandle> DeserializeMemoryHandle(
      std::span<const std::byte> aCreationData) override {
    if (aCreationData.size() != sizeof(ShmemWireDesc)) {
      return nullptr;
    }
    ShmemWireDesc wire;
    memcpy(&wire, aCreationData.data(), sizeof(ShmemWireDesc));
    if (wire.id == 0 && wire.size == 0) {
      return std::make_unique<Handle>(nullptr, 0, nullptr, nullptr, nullptr);
    }
    auto it = mPending.find(wire.id);
    if (it == mPending.end()) {
      return nullptr;
    }
    Entry entry = it->second;
    mPending.erase(it);
    if (wire.size != entry.size) {
      if (entry.token && mFree) {
        mFree(mUser, entry.token);
      }
      return nullptr;
    }
    return std::make_unique<Handle>(entry.data, entry.size, entry.token, mFree,
                                    mUser);
  }

 private:
  struct Entry {
    uint8_t* data = nullptr;
    size_t size = 0;
    void* token = nullptr;
  };

  class Handle final : public MemoryHandle {
   public:
    Handle(uint8_t* aData, size_t aSize, void* aToken,
           MagmaWebGPUFreeShmemFn aFree, void* aUser)
        : mData(aData),
          mSize(aSize),
          mToken(aToken),
          mFree(aFree),
          mUser(aUser) {}

    ~Handle() override {
      if (mToken && mFree) {
        mFree(mUser, mToken);
      }
    }

    std::span<std::byte> GetSource() const override {
      if (!mData || mSize == 0) {
        return {};
      }
      return {reinterpret_cast<std::byte*>(mData), mSize};
    }

    size_t GetSerializeDataUpdateSize(size_t, size_t) const override {
      return 0;
    }

    void SerializeDataUpdate(std::span<volatile std::byte>, size_t aOffset,
                             size_t aSize,
                             std::span<const std::byte> aData) const override {
      if (aSize == 0 || !mData || aOffset > mSize || aSize > mSize - aOffset ||
          aSize > aData.size()) {
        return;
      }
      memcpy(mData + aOffset, aData.data(), aSize);
    }

    bool DeserializeDataUpdate(std::span<const std::byte> aDeserializeData,
                               size_t aOffset, size_t aSize,
                               std::span<std::byte> aTarget) override {
      if (!aDeserializeData.empty() || aOffset > mSize ||
          aSize > mSize - aOffset || aSize > aTarget.size()) {
        return false;
      }
      if (aSize > 0) {
        memcpy(aTarget.data(), mData + aOffset, aSize);
      }
      return true;
    }

   private:
    uint8_t* mData = nullptr;
    size_t mSize = 0;
    void* mToken = nullptr;
    MagmaWebGPUFreeShmemFn mFree = nullptr;
    void* mUser = nullptr;
  };

  MagmaWebGPUFreeShmemFn mFree = nullptr;
  void* mUser = nullptr;
  std::unordered_map<uint64_t, Entry> mPending;
};

struct ClientImpl {
  std::unique_ptr<VecWireBuffer> buffer;
  std::unique_ptr<ClientShmemTransferService> transfer;
  std::unique_ptr<dawn::wire::WireClient> wire;
};

class VgeDawnPlatform final : public dawn::platform::Platform {
 public:
  double MonotonicallyIncreasingTime() override {
    using namespace std::chrono;
    return duration<double>(steady_clock::now().time_since_epoch()).count();
  }

  void HistogramCustomCountsHPC(const char* aName, int aSample, int, int,
                                int) override {
    RecordSample(aName, aSample);
  }

  void HistogramCustomCounts(const char* aName, int aSample, int, int,
                             int) override {
    RecordSample(aName, aSample);
  }

  std::unique_ptr<dawn::platform::WorkerTaskPool> CreateWorkerTaskPool()
      override {
    const unsigned hw = std::thread::hardware_concurrency();
    const uint32_t workers = std::max<uint32_t>(hw, 2u);
    return dawn::platform::WorkerTaskPool::CreateDawnDefault(workers);
  }

  void DumpHistogramsIfEnabled() {
    if (!mLogHistograms) {
      return;
    }
    std::lock_guard lock(mHistMutex);
    if (mHist.empty()) {
      return;
    }
    for (const auto& [name, st] : mHist) {
      fprintf(stderr, "VGE_DAWN_HIST %s count=%u sum=%.1fms max=%.1fms\n",
              name.c_str(), st.count, st.sumUs / 1000.0, st.maxUs / 1000.0);
    }
    fflush(stderr);
  }

 private:
  struct Stat {
    uint32_t count = 0;
    uint64_t sumUs = 0;
    int maxUs = 0;
  };

  void RecordSample(const char* aName, int aSample) {
    if (!mLogHistograms || !aName || aSample < 0) {
      return;
    }
    std::lock_guard lock(mHistMutex);
    auto& st = mHist[aName];
    st.count++;
    st.sumUs += static_cast<uint64_t>(aSample);
    if (aSample > st.maxUs) {
      st.maxUs = aSample;
    }
  }

  bool mLogHistograms = std::getenv("VGE_DAWN_HISTOGRAM") != nullptr;
  std::mutex mHistMutex;
  std::unordered_map<std::string, Stat> mHist;
};

VgeDawnPlatform& SharedDawnPlatform() {
  static VgeDawnPlatform sPlatform;
  return sPlatform;
}

struct ServerImpl {
  std::unique_ptr<dawn::native::Instance> native;
  std::unique_ptr<VecWireBuffer> buffer;
  std::unique_ptr<ServerShmemTransferService> transfer;
  std::unique_ptr<dawn::wire::WireServer> wire;
  std::vector<WGPUInstance> instances;
  std::optional<Luid> adapterLuid;
  std::deque<std::string> deviceOrigins;
  std::mutex devicesMutex;
  std::unordered_map<WGPUDevice, int> trackedDevices;
  std::chrono::steady_clock::time_point lastTrim =
      std::chrono::steady_clock::now();
  uint64_t lastAllocBytes = 0;
  bool wsTrimPending = false;

  std::string PopDeviceOrigin() {
    if (deviceOrigins.empty()) {
      return {};
    }
    std::string origin = std::move(deviceOrigins.front());
    deviceOrigins.pop_front();
    return origin;
  }

  void TrackDevice(WGPUDevice aDevice) {
    if (!aDevice) return;
    std::lock_guard lock(devicesMutex);
    trackedDevices[aDevice]++;
  }

  void UntrackDevice(WGPUDevice aDevice) {
    if (!aDevice) return;
    std::lock_guard lock(devicesMutex);
    auto it = trackedDevices.find(aDevice);
    if (it != trackedDevices.end() && --it->second <= 0) {
      trackedDevices.erase(it);
    }
  }

  void TrimMemory() {
    std::vector<WGPUDevice> snapshot;
    {
      std::lock_guard lock(devicesMutex);
      snapshot.reserve(trackedDevices.size());
      for (const auto& [dev, count] : trackedDevices) {
        if (count > 0 && !dawn::native::IsDeviceLost(dev)) {
          dawn::native::GetProcs().deviceAddRef(dev);
          snapshot.push_back(dev);
        }
      }
    }
    const bool logMem = std::getenv("VGE_DAWN_MEM_LOG") != nullptr;
    uint64_t totalAlloc = 0;
    uint64_t freedBytes = 0;
    for (WGPUDevice dev : snapshot) {
      auto before = dawn::native::GetAllocatorMemoryInfo(dev);
      dawn::native::ReduceMemoryUsage(dev);
      auto after = dawn::native::GetAllocatorMemoryInfo(dev);
      totalAlloc += after.totalAllocatedMemory;
      if (before.totalAllocatedMemory > after.totalAllocatedMemory) {
        freedBytes += before.totalAllocatedMemory - after.totalAllocatedMemory;
      }
      if (logMem) {
        auto est = dawn::native::ComputeEstimatedMemoryUsageInfo(dev);
        fprintf(stderr,
                "VGE_DAWN_MEM alloc=%.1f->%.1fMiB used=%.1f->%.1fMiB "
                "est=%.1fMiB(tex=%.1f,buf=%.1f)\n",
                before.totalAllocatedMemory / 1048576.0,
                after.totalAllocatedMemory / 1048576.0,
                before.totalUsedMemory / 1048576.0,
                after.totalUsedMemory / 1048576.0,
                est.totalUsage / 1048576.0, est.texturesUsage / 1048576.0,
                est.buffersUsage / 1048576.0);
        fflush(stderr);
      }
      dawn::native::GetProcs().deviceRelease(dev);
    }
    constexpr uint64_t kCompactThresholdBytes = 16ULL * 1024 * 1024;
    if (freedBytes >= kCompactThresholdBytes) {
      HeapCompact(GetProcessHeap(), 0);
    }
    constexpr uint64_t kBurstBytes = 256ULL * 1024 * 1024;
    if (totalAlloc > lastAllocBytes + kBurstBytes) {
      wsTrimPending = true;
    } else if (wsTrimPending && totalAlloc >= kBurstBytes) {
      wsTrimPending = false;
      SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                               static_cast<SIZE_T>(-1));
    }
    lastAllocBytes = totalAlloc;
    SharedDawnPlatform().DumpHistogramsIfEnabled();
  }
};

constexpr std::array kInternalFeatures = {
    WGPUFeatureName_DawnInternalUsages,
    WGPUFeatureName_DawnMultiPlanarFormats,
    WGPUFeatureName_MultiPlanarFormatP010,
    WGPUFeatureName_Unorm16TextureFormats,
    WGPUFeatureName_Unorm16FormatsForExternalTexture,
    WGPUFeatureName_SharedTextureMemoryD3D11Texture2D,
    WGPUFeatureName_SharedTextureMemoryDXGISharedHandle,
    WGPUFeatureName_SharedFenceDXGISharedHandle,
};

bool IsFeatureExposed(WGPUFeatureName aFeature) {
  switch (aFeature) {
    case WGPUFeatureName_CoreFeaturesAndLimits:
    case WGPUFeatureName_DepthClipControl:
    case WGPUFeatureName_Depth32FloatStencil8:
    case WGPUFeatureName_TextureCompressionBC:
    case WGPUFeatureName_TextureCompressionBCSliced3D:
    case WGPUFeatureName_TextureCompressionETC2:
    case WGPUFeatureName_TextureCompressionASTC:
    case WGPUFeatureName_TextureCompressionASTCSliced3D:
    case WGPUFeatureName_TimestampQuery:
    case WGPUFeatureName_IndirectFirstInstance:
    case WGPUFeatureName_ShaderF16:
    case WGPUFeatureName_RG11B10UfloatRenderable:
    case WGPUFeatureName_BGRA8UnormStorage:
    case WGPUFeatureName_Float32Filterable:
    case WGPUFeatureName_Float32Blendable:
    case WGPUFeatureName_ClipDistances:
    case WGPUFeatureName_DualSourceBlending:
    case WGPUFeatureName_Subgroups:
    case WGPUFeatureName_TextureFormatsTier1:
    case WGPUFeatureName_TextureFormatsTier2:
    case WGPUFeatureName_PrimitiveIndex:
    case WGPUFeatureName_AtomicVec2uMinMax:
    case WGPUFeatureName_RayQuery:
    case WGPUFeatureName_MagmaNeuralRendering:
      return true;
    default:
      return false;
  }
}

WGPUFuture RequestAdapter(WGPUInstance aInstance,
                          const WGPURequestAdapterOptions* aOptions,
                          WGPURequestAdapterCallbackInfo aCallbackInfo) {
  WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
  if (aOptions) {
    options.featureLevel = aOptions->featureLevel;
    options.powerPreference = aOptions->powerPreference;
    options.forceFallbackAdapter = aOptions->forceFallbackAdapter;
  }
  options.backendType = WGPUBackendType_D3D12;
  dawn::native::d3d::RequestAdapterOptionsLUID luid;
  if (tAdapterLuid && !options.forceFallbackAdapter) {
    luid.adapterLUID.LowPart = tAdapterLuid->low;
    luid.adapterLUID.HighPart = tAdapterLuid->high;
    options.nextInChain = reinterpret_cast<WGPUChainedStruct*>(&luid);
  }
  return dawn::native::GetProcs().instanceRequestAdapter(aInstance, &options,
                                                         aCallbackInfo);
}

WGPUBool AdapterHasFeature(WGPUAdapter aAdapter, WGPUFeatureName aFeature) {
  return IsFeatureExposed(aFeature) &&
         dawn::native::GetProcs().adapterHasFeature(aAdapter, aFeature);
}

void AdapterGetFeatures(WGPUAdapter aAdapter, WGPUSupportedFeatures* aOut) {
  const DawnProcTable& procs = dawn::native::GetProcs();
  WGPUSupportedFeatures supported = WGPU_SUPPORTED_FEATURES_INIT;
  procs.adapterGetFeatures(aAdapter, &supported);
  std::vector<WGPUFeatureName> exposed;
  for (size_t i = 0; i < supported.featureCount; ++i) {
    if (IsFeatureExposed(supported.features[i])) {
      exposed.push_back(supported.features[i]);
    }
  }
  procs.supportedFeaturesFreeMembers(supported);
  auto* features = new WGPUFeatureName[exposed.size()];
  std::copy(exposed.begin(), exposed.end(), features);
  aOut->featureCount = exposed.size();
  aOut->features = features;
}

void SupportedFeaturesFreeMembers(WGPUSupportedFeatures aFeatures) {
  delete[] aFeatures.features;
}

struct TrackedDeviceRequest {
  ServerImpl* server = nullptr;
  WGPURequestDeviceCallbackInfo original = {};
};

void OnTrackedRequestDevice(WGPURequestDeviceStatus aStatus, WGPUDevice aDevice,
                            WGPUStringView aMessage, void* aUserdata1,
                            void* aUserdata2) {
  std::unique_ptr<TrackedDeviceRequest> req(
      static_cast<TrackedDeviceRequest*>(aUserdata1));
  if (aStatus == WGPURequestDeviceStatus_Success && aDevice && req->server) {
    req->server->TrackDevice(aDevice);
  }
  if (req->original.callback) {
    req->original.callback(aStatus, aDevice, aMessage, req->original.userdata1,
                           req->original.userdata2);
  }
  (void)aUserdata2;
}

void TrackedDeviceAddRef(WGPUDevice aDevice) {
  if (tCurrentServer) {
    tCurrentServer->TrackDevice(aDevice);
  }
  dawn::native::GetProcs().deviceAddRef(aDevice);
}

void TrackedDeviceRelease(WGPUDevice aDevice) {
  if (tCurrentServer) {
    tCurrentServer->UntrackDevice(aDevice);
  }
  dawn::native::GetProcs().deviceRelease(aDevice);
}

void TrackedDeviceDestroy(WGPUDevice aDevice) {
  if (tCurrentServer) {
    tCurrentServer->UntrackDevice(aDevice);
  }
  const bool logMem = std::getenv("VGE_DAWN_MEM_LOG") != nullptr;
  const bool alive = aDevice && !dawn::native::IsDeviceLost(aDevice);
  auto before = (logMem && alive) ? dawn::native::GetAllocatorMemoryInfo(aDevice)
                                  : dawn::native::AllocatorMemoryInfo{};
  dawn::native::GetProcs().deviceDestroy(aDevice);
  if (logMem) {
    fprintf(stderr, "VGE_DAWN_DESTROY dev=%p alive=%d alloc=%.1fMiB used=%.1fMiB\n",
            static_cast<void*>(aDevice), int(alive),
            before.totalAllocatedMemory / 1048576.0,
            before.totalUsedMemory / 1048576.0);
    fflush(stderr);
  }
  HeapCompact(GetProcessHeap(), 0);
  SetProcessWorkingSetSize(GetCurrentProcess(), static_cast<SIZE_T>(-1),
                           static_cast<SIZE_T>(-1));
}

WGPUFuture RequestDevice(WGPUAdapter aAdapter,
                         const WGPUDeviceDescriptor* aDescriptor,
                         WGPURequestDeviceCallbackInfo aCallbackInfo) {
  const std::string origin =
      tCurrentServer ? tCurrentServer->PopDeviceOrigin() : std::string();
  const DawnProcTable& procs = dawn::native::GetProcs();
  WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
  if (aDescriptor) {
    desc = *aDescriptor;
  }
  if (desc.nextInChain) {
    aCallbackInfo.callback(WGPURequestDeviceStatus_Error, nullptr,
                           WGPUStringView{"Disallowed chained struct requested.",
                                          WGPU_STRLEN},
                           aCallbackInfo.userdata1, aCallbackInfo.userdata2);
    return WGPUFuture{};
  }
  std::vector<WGPUFeatureName> features;
  for (size_t i = 0; i < desc.requiredFeatureCount; ++i) {
    if (!IsFeatureExposed(desc.requiredFeatures[i])) {
      aCallbackInfo.callback(
          WGPURequestDeviceStatus_Error, nullptr,
          WGPUStringView{"Disallowed feature requested.", WGPU_STRLEN},
          aCallbackInfo.userdata1, aCallbackInfo.userdata2);
      return WGPUFuture{};
    }
    features.push_back(desc.requiredFeatures[i]);
  }
  for (const WGPUFeatureName feature : kInternalFeatures) {
    if (procs.adapterHasFeature(aAdapter, feature)) {
      features.push_back(feature);
    }
  }
  desc.requiredFeatureCount = features.size();
  desc.requiredFeatures = features.data();

  std::array<const char*, 1> enabledToggles = {"disallow_spirv"};
  WGPUDawnTogglesDescriptor toggles = WGPU_DAWN_TOGGLES_DESCRIPTOR_INIT;
  toggles.enabledToggleCount = enabledToggles.size();
  toggles.enabledToggles = enabledToggles.data();
  desc.nextInChain = &toggles.chain;

  WGPUDawnCacheDeviceDescriptor cache = WGPU_DAWN_CACHE_DEVICE_DESCRIPTOR_INIT;
  if (ShaderCacheOrigin* cacheOrigin =
          ShaderCache::Get().ForOrigin(origin)) {
    cache.isolationKey = WGPUStringView{origin.data(), origin.size()};
    cache.dawnLoadCacheDataCallbackInfo.callback =
        [](size_t aKeySize, const uint8_t* aKey, size_t aValueSize,
           uint8_t* aValue, void* aUserdata, void*) -> size_t {
      return static_cast<ShaderCacheOrigin*>(aUserdata)->Load(
          aKey, aKeySize, aValue, aValueSize);
    };
    cache.dawnLoadCacheDataCallbackInfo.userdata1 = cacheOrigin;
    cache.dawnStoreCacheDataCallbackInfo.callback =
        [](size_t aKeySize, const uint8_t* aKey, size_t aValueSize,
           const uint8_t* aValue, void* aUserdata, void*) {
          static_cast<ShaderCacheOrigin*>(aUserdata)->Store(
              aKey, aKeySize, aValue, aValueSize);
        };
    cache.dawnStoreCacheDataCallbackInfo.userdata1 = cacheOrigin;
    toggles.chain.next = &cache.chain;
  }

  auto* tracked = new TrackedDeviceRequest{tCurrentServer, aCallbackInfo};
  WGPURequestDeviceCallbackInfo wrapped = aCallbackInfo;
  wrapped.callback = &OnTrackedRequestDevice;
  wrapped.userdata1 = tracked;
  wrapped.userdata2 = nullptr;
  return procs.adapterRequestDevice(aAdapter, &desc, wrapped);
}

DawnProcTable MakeServerProcs() {
  DawnProcTable procs = dawn::native::GetProcs();
  procs.instanceRequestAdapter = &RequestAdapter;
  procs.adapterHasFeature = &AdapterHasFeature;
  procs.adapterGetFeatures = &AdapterGetFeatures;
  procs.supportedFeaturesFreeMembers = &SupportedFeaturesFreeMembers;
  procs.adapterRequestDevice = &RequestDevice;
  procs.deviceAddRef = &TrackedDeviceAddRef;
  procs.deviceRelease = &TrackedDeviceRelease;
  procs.deviceDestroy = &TrackedDeviceDestroy;
  return procs;
}

const DawnProcTable& ServerProcs() {
  static const DawnProcTable sProcs = MakeServerProcs();
  return sProcs;
}

std::unique_ptr<dawn::native::Instance> MakeNativeInstance() {
  const std::array<WGPUInstanceFeatureName, 1> features = {
      WGPUInstanceFeatureName_TimedWaitAny};
  dawn::native::DawnInstanceDescriptor dawnDesc;
  dawnDesc.platform = &SharedDawnPlatform();
  WGPUInstanceDescriptor descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
  descriptor.nextInChain = reinterpret_cast<WGPUChainedStruct*>(&dawnDesc);
  descriptor.requiredFeatureCount = features.size();
  descriptor.requiredFeatures = features.data();
  return std::make_unique<dawn::native::Instance>(&descriptor);
}

const DawnProcTable* ApiGetClientProcs() {
  return &dawn::wire::client::GetProcs();
}

const DawnProcTable* ApiGetServerProcs() {
  return &dawn::native::GetProcs();
}

void* ApiCreateClient(MagmaWebGPUSinkFn aSink,
                      MagmaWebGPUAllocShmemFn aAllocShmem,
                      MagmaWebGPUFreeShmemFn aFreeShmem, void* aUser) {
  auto* impl = new ClientImpl();
  impl->buffer = std::make_unique<VecWireBuffer>(aSink, aUser);
  dawn::wire::WireClientDescriptor desc;
  desc.serializer = impl->buffer.get();
  if (aAllocShmem && aFreeShmem) {
    impl->transfer = std::make_unique<ClientShmemTransferService>(
        aAllocShmem, aFreeShmem, aUser);
    desc.memoryTransferService = impl->transfer.get();
  }
  impl->wire = std::make_unique<dawn::wire::WireClient>(desc);
  return impl;
}

void ApiDestroyClient(void* aClient) {
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (!impl) return;
  if (impl->wire) impl->wire->Disconnect();
  delete impl;
}

bool ApiClientHandleReturn(void* aClient, const uint8_t* aData, size_t aLen) {
  auto* impl = static_cast<ClientImpl*>(aClient);
  return impl && impl->wire->HandleCommands(std::span<const volatile std::byte>(
                     reinterpret_cast<const volatile std::byte*>(aData), aLen));
}

bool ApiClientFlush(void* aClient) {
  auto* impl = static_cast<ClientImpl*>(aClient);
  return impl && impl->buffer->Flush();
}

void ApiClientDisconnect(void* aClient) {
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (impl && impl->wire) impl->wire->Disconnect();
}

MagmaWebGPUReservedInstance ApiClientReserveInstance(
    void* aClient, const WGPUInstanceDescriptor* aDesc) {
  MagmaWebGPUReservedInstance out;
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (!impl) return out;
  auto res = impl->wire->ReserveInstance(aDesc);
  out.instance = res.instance;
  out.handle = {res.handle.id, res.handle.generation};
  return out;
}

void ApiClientReclaimInstance(void* aClient, WGPUInstance aInstance,
                              MagmaWebGPUHandle aHandle) {
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (!impl) return;
  dawn::wire::ReservedInstance res;
  res.instance = aInstance;
  res.handle.id = aHandle.id;
  res.handle.generation = aHandle.generation;
  impl->wire->ReclaimInstanceReservation(res);
}

MagmaWebGPUHandle ApiClientGetDeviceHandle(void* aClient, WGPUDevice aDevice) {
  MagmaWebGPUHandle out;
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (!impl) return out;
  auto h = impl->wire->GetWireHandle(aDevice);
  out.id = h.id;
  out.generation = h.generation;
  return out;
}

MagmaWebGPUReservedTexture ApiClientReserveTexture(
    void* aClient, WGPUDevice aDevice, const WGPUTextureDescriptor* aDesc) {
  MagmaWebGPUReservedTexture out;
  auto* impl = static_cast<ClientImpl*>(aClient);
  if (!impl) return out;
  auto res = impl->wire->ReserveTexture(aDevice, aDesc);
  out.texture = res.texture;
  out.handle = {res.handle.id, res.handle.generation};
  return out;
}

void* ApiCreateServer(MagmaWebGPUSinkFn aSink,
                      MagmaWebGPUFreeShmemFn aFreeShmem, void* aUser,
                      bool aHasLuid, uint32_t aLuidLow, int32_t aLuidHigh) {
  auto* impl = new ServerImpl();
  impl->native = MakeNativeInstance();
  impl->buffer = std::make_unique<VecWireBuffer>(aSink, aUser);
  if (aHasLuid) {
    impl->adapterLuid = Luid{aLuidLow, aLuidHigh};
  }
  dawn::wire::WireServerDescriptor desc;
  desc.procs = &ServerProcs();
  desc.serializer = impl->buffer.get();
  if (aFreeShmem) {
    impl->transfer =
        std::make_unique<ServerShmemTransferService>(aFreeShmem, aUser);
    desc.memoryTransferService = impl->transfer.get();
  }
  impl->wire = std::make_unique<dawn::wire::WireServer>(desc);
  return impl;
}

void ApiDestroyServer(void* aServer) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (!impl) return;
  {
    ScopedServer scope(impl, impl->adapterLuid);
    impl->wire = nullptr;
  }
  vge::webgpu::ShaderCache::Get().FlushIndexes();
  for (WGPUInstance instance : impl->instances) {
    dawn::native::GetProcs().instanceRelease(instance);
  }
  delete impl;
}

bool ApiServerInjectInstance(void* aServer, uint32_t aId,
                             uint32_t aGeneration) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (!impl) return false;
  WGPUInstance instance = impl->native->Get();
  dawn::native::GetProcs().instanceAddRef(instance);
  dawn::wire::Handle handle{aId, aGeneration};
  if (!impl->wire->InjectInstance(instance, handle)) {
    dawn::native::GetProcs().instanceRelease(instance);
    return false;
  }
  impl->instances.push_back(instance);
  return true;
}

bool ApiServerRegisterShmem(void* aServer, uint64_t aId, uint8_t* aData,
                            size_t aSize, void* aToken) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  return impl && impl->transfer &&
         impl->transfer->Register(aId, aData, aSize, aToken);
}

bool ApiServerHandleCommands(void* aServer, const uint8_t* aData, size_t aLen) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (!impl) return false;
  ScopedServer scope(impl, impl->adapterLuid);
  bool ok = impl->wire->HandleCommands(std::span<const volatile std::byte>(
      reinterpret_cast<const volatile std::byte*>(aData), aLen));
  impl->buffer->Flush();
  return ok;
}

bool ApiServerTick(void* aServer) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (!impl) return false;
  ScopedServer scope(impl, impl->adapterLuid);
  const bool hasMoreWork =
      dawn::native::InstanceProcessEvents(impl->native->Get());
  impl->buffer->Flush();
  ShaderCache::Get().FlushIndexes();
  const auto now = std::chrono::steady_clock::now();
  if (now - impl->lastTrim >= std::chrono::seconds(4)) {
    impl->lastTrim = now;
    impl->TrimMemory();
  }
  return hasMoreWork;
}

bool ApiServerFlush(void* aServer) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  return impl && impl->buffer->Flush();
}

WGPUDevice ApiServerGetDevice(void* aServer, uint32_t aId,
                              uint32_t aGeneration) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  return impl ? impl->wire->GetDevice(aId, aGeneration) : nullptr;
}

bool ApiServerInjectTexture(void* aServer, WGPUTexture aTexture, uint32_t aId,
                            uint32_t aGeneration, uint32_t aDeviceId,
                            uint32_t aDeviceGeneration) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (!impl || !aTexture) return false;
  dawn::wire::Handle handle{aId, aGeneration};
  dawn::wire::Handle device{aDeviceId, aDeviceGeneration};
  return impl->wire->InjectTexture(aTexture, handle, device);
}

WGPUInstance ApiServerNativeInstance(void* aServer) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  return impl ? impl->native->Get() : nullptr;
}

void ApiServerPushDeviceOrigin(void* aServer, const char* aData, size_t aLen) {
  auto* impl = static_cast<ServerImpl*>(aServer);
  if (impl && impl->deviceOrigins.size() < 64 && aLen <= 2048) {
    impl->deviceOrigins.emplace_back(aData, aLen);
  }
}

bool ApiRunSmoke() { return vge::webgpu::RunDawnSmoke(); }

const MagmaWebGPUApi kApi = {
    kMagmaWebGPUAbiVersion,
    &ApiGetClientProcs,
    &ApiGetServerProcs,
    &ApiCreateClient,
    &ApiDestroyClient,
    &ApiClientHandleReturn,
    &ApiClientFlush,
    &ApiClientDisconnect,
    &ApiClientReserveInstance,
    &ApiClientReclaimInstance,
    &ApiClientGetDeviceHandle,
    &ApiClientReserveTexture,
    &ApiCreateServer,
    &ApiDestroyServer,
    &ApiServerInjectInstance,
    &ApiServerRegisterShmem,
    &ApiServerHandleCommands,
    &ApiServerTick,
    &ApiServerFlush,
    &ApiServerGetDevice,
    &ApiServerInjectTexture,
    &ApiServerNativeInstance,
    &ApiServerPushDeviceOrigin,
    &ApiRunSmoke,
};

}  // namespace

extern "C" __declspec(dllexport) const MagmaWebGPUApi* MagmaWebGPU_GetApi() {
  return &kApi;
}
