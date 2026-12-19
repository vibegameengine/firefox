#include "vge/webgpu/VgeDawnWire.h"

#include <windows.h>

#include <algorithm>
#include <array>
#include <cstring>

#include "dawn/dawn_proc.h"
#include "dawn/native/D3DBackend.h"
#include "dawn/native/DawnNative.h"
#include "dawn/wire/WireClient.h"
#include "dawn/wire/WireServer.h"
#include "vge/webgpu/VgeShaderCache.h"

namespace vge::webgpu {

namespace {

constexpr size_t kMaximumAllocationSize = 64 * 1024 * 1024;
constexpr size_t kCommandChunkSize = 1024 * 1024;

thread_local DawnServer* tCurrentServer = nullptr;
thread_local std::optional<AdapterLuid> tAdapterLuid;

class ScopedServer final {
 public:
  ScopedServer(DawnServer* aServer, const std::optional<AdapterLuid>& aLuid)
      : mPreviousServer(tCurrentServer), mPreviousLuid(tAdapterLuid) {
    tCurrentServer = aServer;
    tAdapterLuid = aLuid;
  }
  ~ScopedServer() {
    tCurrentServer = mPreviousServer;
    tAdapterLuid = mPreviousLuid;
  }

 private:
  DawnServer* mPreviousServer;
  std::optional<AdapterLuid> mPreviousLuid;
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
    luid.adapterLUID.LowPart = tAdapterLuid->mLowPart;
    luid.adapterLUID.HighPart = tAdapterLuid->mHighPart;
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

WGPUFuture RequestDevice(WGPUAdapter aAdapter,
                         const WGPUDeviceDescriptor* aDescriptor,
                         WGPURequestDeviceCallbackInfo aCallbackInfo) {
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

  const std::string origin =
      tCurrentServer ? tCurrentServer->PopDeviceOrigin() : std::string();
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

  return procs.adapterRequestDevice(aAdapter, &desc, aCallbackInfo);
}

DawnProcTable MakeServerProcs() {
  DawnProcTable procs = dawn::native::GetProcs();
  procs.instanceRequestAdapter = &RequestAdapter;
  procs.adapterHasFeature = &AdapterHasFeature;
  procs.adapterGetFeatures = &AdapterGetFeatures;
  procs.supportedFeaturesFreeMembers = &SupportedFeaturesFreeMembers;
  procs.adapterRequestDevice = &RequestDevice;
  return procs;
}

const DawnProcTable& ServerProcs() {
  static const DawnProcTable sProcs = MakeServerProcs();
  return sProcs;
}

std::unique_ptr<dawn::native::Instance> MakeNativeInstance() {
  const std::array<WGPUInstanceFeatureName, 1> features = {
      WGPUInstanceFeatureName_TimedWaitAny};
  WGPUInstanceDescriptor descriptor = WGPU_INSTANCE_DESCRIPTOR_INIT;
  descriptor.requiredFeatureCount = features.size();
  descriptor.requiredFeatures = features.data();
  return std::make_unique<dawn::native::Instance>(&descriptor);
}

}

WireBuffer::WireBuffer(Sink aSink) : mSink(std::move(aSink)) {}

std::optional<std::span<volatile std::byte>> WireBuffer::GetCommandSpace(
    size_t aSize) {
  if (aSize > kMaximumAllocationSize) {
    return std::nullopt;
  }
  if (mBytes.mLen + aSize > mBytes.mCapacity) {
    if (!Flush() || !Allocate(std::max(aSize, kCommandChunkSize))) {
      return std::nullopt;
    }
  }
  const size_t offset = mBytes.mLen;
  mBytes.mLen = offset + aSize;
  return std::span<volatile std::byte>(
      reinterpret_cast<volatile std::byte*>(mBytes.mData + offset), aSize);
}

bool WireBuffer::Allocate(size_t aCapacity) {
  mBytes = mozilla::ipc::ByteBuf();
  uint8_t* data = static_cast<uint8_t*>(malloc(aCapacity));
  if (!data) {
    return false;
  }
  mBytes = mozilla::ipc::ByteBuf(data, 0, aCapacity);
  return true;
}

bool WireBuffer::Flush() {
  if (mBytes.mLen == 0) {
    return true;
  }
  mozilla::ipc::ByteBuf bytes(std::move(mBytes));
  return mSink(std::move(bytes));
}

size_t WireBuffer::GetMaximumAllocationSize() const {
  return kMaximumAllocationSize;
}

DawnClient::DawnClient(WireBuffer::Sink aSink)
    : mBuffer(std::make_unique<WireBuffer>(std::move(aSink))) {
  dawn::wire::WireClientDescriptor descriptor;
  descriptor.serializer = mBuffer.get();
  mWire = std::make_unique<dawn::wire::WireClient>(descriptor);
}

DawnClient::~DawnClient() { mWire->Disconnect(); }

bool DawnClient::HandleReturn(std::span<const uint8_t> aBytes) {
  return mWire->HandleCommands(std::span<const volatile std::byte>(
      reinterpret_cast<const volatile std::byte*>(aBytes.data()),
      aBytes.size()));
}

bool DawnClient::Flush() { return mBuffer->Flush(); }

DawnServer::DawnServer(WireBuffer::Sink aSink,
                       std::optional<AdapterLuid> aAdapterLuid)
    : mNative(MakeNativeInstance()),
      mBuffer(std::make_unique<WireBuffer>(std::move(aSink))),
      mAdapterLuid(aAdapterLuid) {
  dawn::wire::WireServerDescriptor descriptor;
  descriptor.procs = &ServerProcs();
  descriptor.serializer = mBuffer.get();
  mWire = std::make_unique<dawn::wire::WireServer>(descriptor);
}

DawnServer::~DawnServer() {
  mWire = nullptr;
  for (WGPUInstance instance : mInstances) {
    Procs().instanceRelease(instance);
  }
}

const DawnProcTable& DawnServer::Procs() { return dawn::native::GetProcs(); }

WGPUInstance DawnServer::NativeInstance() const { return mNative->Get(); }

bool DawnServer::InjectInstance(uint32_t aId, uint32_t aGeneration) {
  WGPUInstance instance = mNative->Get();
  Procs().instanceAddRef(instance);
  dawn::wire::Handle handle;
  handle.id = aId;
  handle.generation = aGeneration;
  if (!mWire->InjectInstance(instance, handle)) {
    Procs().instanceRelease(instance);
    return false;
  }
  mInstances.push_back(instance);
  return true;
}

bool DawnServer::HandleCommands(std::span<const uint8_t> aBytes) {
  ScopedServer scope(this, mAdapterLuid);
  bool ok = mWire->HandleCommands(std::span<const volatile std::byte>(
      reinterpret_cast<const volatile std::byte*>(aBytes.data()),
      aBytes.size()));
  mBuffer->Flush();
  return ok;
}

bool DawnServer::Tick() {
  ScopedServer scope(this, mAdapterLuid);
  const bool hasMoreWork = dawn::native::InstanceProcessEvents(mNative->Get());
  mBuffer->Flush();
  ShaderCache::Get().FlushIndexes();
  return hasMoreWork;
}

bool DawnServer::Flush() { return mBuffer->Flush(); }

void DawnServer::PushDeviceOrigin(std::string aOrigin) {
  mDeviceOrigins.push_back(std::move(aOrigin));
}

std::string DawnServer::PopDeviceOrigin() {
  if (mDeviceOrigins.empty()) {
    return std::string();
  }
  std::string origin = std::move(mDeviceOrigins.front());
  mDeviceOrigins.pop_front();
  return origin;
}

WGPUDevice DawnServer::GetDevice(uint32_t aId, uint32_t aGeneration) {
  return mWire->GetDevice(aId, aGeneration);
}

bool DawnServer::InjectTexture(WGPUTexture aTexture, uint32_t aId,
                               uint32_t aGeneration, uint32_t aDeviceId,
                               uint32_t aDeviceGeneration) {
  if (!aTexture) {
    return false;
  }
  dawn::wire::Handle handle;
  handle.id = aId;
  handle.generation = aGeneration;
  dawn::wire::Handle device;
  device.id = aDeviceId;
  device.generation = aDeviceGeneration;
  return mWire->InjectTexture(aTexture, handle, device);
}

void InstallClientProcs() {
  dawnProcSetProcs(&dawn::wire::client::GetProcs());
}

}
