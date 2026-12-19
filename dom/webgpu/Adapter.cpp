/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Adapter.h"

#include <algorithm>
#include <bit>
#include <cstring>
#include <memory>
#include <string>
#include <string_view>
#include <unordered_map>
#include <vector>

#include "Device.h"
#include "Instance.h"
#include "SupportedFeatures.h"
#include "SupportedLimits.h"
#include "Utility.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "mozilla/Assertions.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/BindingDeclarations.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "nsDebug.h"
#include "nsIGlobalObject.h"
#include "nsIPrincipal.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(AdapterInfo, mParent)
GPU_IMPL_JS_WRAP(AdapterInfo)

namespace {

const char* AdapterTypeName(WGPUAdapterType aType) {
  switch (aType) {
    case WGPUAdapterType_DiscreteGPU:
      return "DiscreteGpu";
    case WGPUAdapterType_IntegratedGPU:
      return "IntegratedGpu";
    case WGPUAdapterType_CPU:
      return "Cpu";
    default:
      return "Other";
  }
}

const char* BackendName(WGPUBackendType aType) {
  switch (aType) {
    case WGPUBackendType_D3D12:
      return "Dx12";
    case WGPUBackendType_D3D11:
      return "Dx11";
    case WGPUBackendType_Vulkan:
      return "Vulkan";
    case WGPUBackendType_Metal:
      return "Metal";
    case WGPUBackendType_OpenGL:
    case WGPUBackendType_OpenGLES:
      return "Gl";
    default:
      return "Other";
  }
}

std::shared_ptr<AdapterDescription> Describe(WGPUAdapter aAdapter) {
  auto description = std::make_shared<AdapterDescription>();
  WGPUAdapterInfo info = WGPU_ADAPTER_INFO_INIT;
  if (wgpuAdapterGetInfo(aAdapter, &info) != WGPUStatus_Success) {
    return description;
  }
  description->vendor = ToString(info.vendor);
  description->architecture = ToString(info.architecture);
  description->device = ToString(info.device);
  description->description = ToString(info.description);
  description->vendorId = info.vendorID;
  description->deviceId = info.deviceID;
  if (info.subgroupMinSize) {
    description->subgroupMinSize = info.subgroupMinSize;
  }
  if (info.subgroupMaxSize) {
    description->subgroupMaxSize = info.subgroupMaxSize;
  }
  description->isCpu = info.adapterType == WGPUAdapterType_CPU;
  description->adapterType.AssignASCII(AdapterTypeName(info.adapterType));
  description->backend.AssignASCII(BackendName(info.backendType));
  wgpuAdapterInfoFreeMembers(info);
  return description;
}

std::string_view ToJsKey(const Limit limit) {
  switch (limit) {
    case Limit::MaxTextureDimension1D:
      return "maxTextureDimension1D";
    case Limit::MaxTextureDimension2D:
      return "maxTextureDimension2D";
    case Limit::MaxTextureDimension3D:
      return "maxTextureDimension3D";
    case Limit::MaxTextureArrayLayers:
      return "maxTextureArrayLayers";
    case Limit::MaxBindGroups:
      return "maxBindGroups";
    case Limit::MaxBindGroupsPlusVertexBuffers:
      return "maxBindGroupsPlusVertexBuffers";
    case Limit::MaxBindingsPerBindGroup:
      return "maxBindingsPerBindGroup";
    case Limit::MaxDynamicUniformBuffersPerPipelineLayout:
      return "maxDynamicUniformBuffersPerPipelineLayout";
    case Limit::MaxDynamicStorageBuffersPerPipelineLayout:
      return "maxDynamicStorageBuffersPerPipelineLayout";
    case Limit::MaxSampledTexturesPerShaderStage:
      return "maxSampledTexturesPerShaderStage";
    case Limit::MaxSamplersPerShaderStage:
      return "maxSamplersPerShaderStage";
    case Limit::MaxStorageBuffersInVertexStage:
      return "maxStorageBuffersInVertexStage";
    case Limit::MaxStorageBuffersInFragmentStage:
      return "maxStorageBuffersInFragmentStage";
    case Limit::MaxStorageBuffersPerShaderStage:
      return "maxStorageBuffersPerShaderStage";
    case Limit::MaxStorageTexturesInVertexStage:
      return "maxStorageTexturesInVertexStage";
    case Limit::MaxStorageTexturesInFragmentStage:
      return "maxStorageTexturesInFragmentStage";
    case Limit::MaxStorageTexturesPerShaderStage:
      return "maxStorageTexturesPerShaderStage";
    case Limit::MaxUniformBuffersPerShaderStage:
      return "maxUniformBuffersPerShaderStage";
    case Limit::MaxUniformBufferBindingSize:
      return "maxUniformBufferBindingSize";
    case Limit::MaxStorageBufferBindingSize:
      return "maxStorageBufferBindingSize";
    case Limit::MinUniformBufferOffsetAlignment:
      return "minUniformBufferOffsetAlignment";
    case Limit::MinStorageBufferOffsetAlignment:
      return "minStorageBufferOffsetAlignment";
    case Limit::MaxVertexBuffers:
      return "maxVertexBuffers";
    case Limit::MaxBufferSize:
      return "maxBufferSize";
    case Limit::MaxVertexAttributes:
      return "maxVertexAttributes";
    case Limit::MaxVertexBufferArrayStride:
      return "maxVertexBufferArrayStride";
    case Limit::MaxInterStageShaderVariables:
      return "maxInterStageShaderVariables";
    case Limit::MaxColorAttachments:
      return "maxColorAttachments";
    case Limit::MaxColorAttachmentBytesPerSample:
      return "maxColorAttachmentBytesPerSample";
    case Limit::MaxComputeWorkgroupStorageSize:
      return "maxComputeWorkgroupStorageSize";
    case Limit::MaxComputeInvocationsPerWorkgroup:
      return "maxComputeInvocationsPerWorkgroup";
    case Limit::MaxComputeWorkgroupSizeX:
      return "maxComputeWorkgroupSizeX";
    case Limit::MaxComputeWorkgroupSizeY:
      return "maxComputeWorkgroupSizeY";
    case Limit::MaxComputeWorkgroupSizeZ:
      return "maxComputeWorkgroupSizeZ";
    case Limit::MaxComputeWorkgroupsPerDimension:
      return "maxComputeWorkgroupsPerDimension";
  }
  MOZ_CRASH("Bad Limit");
}

}

void AdapterInfo::GetVendor(nsString& s) const {
  s = mAboutSupportInfo->vendor;
}

void AdapterInfo::GetArchitecture(nsString& s) const {
  s = mAboutSupportInfo->architecture;
}

void AdapterInfo::GetDevice(nsString& s) const {
  s = mAboutSupportInfo->device;
}

void AdapterInfo::GetDescription(nsString& s) const {
  s = mAboutSupportInfo->description;
}

uint32_t AdapterInfo::SubgroupMinSize() const {
  if (GetParentObject()->ShouldResistFingerprinting(
          RFPTarget::WebGPUSubgroupSizes)) {
    return 4;
  }
  return mAboutSupportInfo->subgroupMinSize;
}

uint32_t AdapterInfo::SubgroupMaxSize() const {
  if (GetParentObject()->ShouldResistFingerprinting(
          RFPTarget::WebGPUSubgroupSizes)) {
    return 128;
  }
  return mAboutSupportInfo->subgroupMaxSize;
}

bool AdapterInfo::IsFallbackAdapter() const {
  if (GetParentObject()->ShouldResistFingerprinting(
          RFPTarget::WebGPUIsFallbackAdapter)) {
    return false;
  }
  return mAboutSupportInfo->isCpu;
}

void AdapterInfo::GetWgpuName(nsString& s) const {
  s = mAboutSupportInfo->description;
}

uint32_t AdapterInfo::WgpuVendor() const { return mAboutSupportInfo->vendorId; }

uint32_t AdapterInfo::WgpuDevice() const { return mAboutSupportInfo->deviceId; }

void AdapterInfo::GetWgpuDeviceType(nsString& s) const {
  s = mAboutSupportInfo->adapterType;
}

void AdapterInfo::GetWgpuDriver(nsString& s) const {
  s = mAboutSupportInfo->vendor;
}

void AdapterInfo::GetWgpuDriverInfo(nsString& s) const {
  s = mAboutSupportInfo->architecture;
}

void AdapterInfo::GetWgpuBackend(nsString& s) const {
  s = mAboutSupportInfo->backend;
}

GPU_IMPL_CYCLE_COLLECTION(Adapter, mParent, mFeatures, mLimits, mInfo)
GPU_IMPL_JS_WRAP(Adapter)

Adapter::Adapter(Instance* const aParent, WebGPUChild* const aChild,
                 WGPUAdapter aAdapter)
    : ObjectBase(aChild, aAdapter, wgpuAdapterRelease),
      ChildOf(aParent),
      mFeatures(new SupportedFeatures(this)),
      mInfoInner(Describe(aAdapter)) {
  WGPULimits limits = WGPU_LIMITS_INIT;
  wgpuAdapterGetLimits(aAdapter, &limits);
  mLimits = new SupportedLimits(this, limits);
  mInfo = new AdapterInfo(this, mInfoInner);

  for (const auto feature :
       dom::MakeWebIDLEnumeratedRange<dom::GPUFeatureName>()) {
    if (feature != dom::GPUFeatureName::Core_features_and_limits &&
        !wgpuAdapterHasFeature(aAdapter, vge::webgpu::ToDawn(feature))) {
      continue;
    }
    IgnoredErrorResult rv;
    mFeatures->Add(feature, rv);
    if (rv.Failed() && !rv.ErrorCodeIs(NS_ERROR_UNEXPECTED)) {
      MOZ_CRASH_UNSAFE_PRINTF("`Adapter::Adapter`: failed to add feature: %d",
                              rv.ErrorCodeAsInt());
    }
  }

  if (GetParentObject()->ShouldResistFingerprinting(RFPTarget::WebGPULimits)) {
    const WGPULimits defaults = DefaultLimits();
    for (const auto limit : MakeInclusiveEnumeratedRange(Limit::_LAST)) {
      const uint64_t value = GetLimit(defaults, limit);
      SetLimit(mLimits->mFfi.get(), limit, value);
    }
  }
}

Adapter::~Adapter() = default;

const RefPtr<SupportedFeatures>& Adapter::Features() const { return mFeatures; }
const RefPtr<SupportedLimits>& Adapter::Limits() const { return mLimits; }
const RefPtr<AdapterInfo>& Adapter::Info() const { return mInfo; }

bool Adapter::SupportSharedTextureInSwapChain() const { return true; }

uint64_t Adapter::MissingFeatures() const {
  uint64_t missing = 0;
  for (const auto feature :
       dom::MakeWebIDLEnumeratedRange<dom::GPUFeatureName>()) {
    if (!mFeatures->Features().count(feature)) {
      missing |= uint64_t(1) << static_cast<uint32_t>(feature);
    }
  }
  return missing;
}

already_AddRefed<dom::Promise> Adapter::RequestDevice(
    const dom::GPUDeviceDescriptor& aDesc, ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }
  RefPtr<dom::Promise> lostPromise =
      dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  std::vector<WGPUFeatureName> requiredFeatures;
  for (const auto requested : aDesc.mRequiredFeatures) {
    if (!mFeatures->Features().count(requested)) {
      const auto fstr = dom::GetEnumString(requested);
      const auto astr = LabelOrId();
      nsPrintfCString msg(
          "`GPUAdapter.requestDevice`: '%s' was requested in "
          "`requiredFeatures`, but it is not supported by adapter %s.",
          fstr.get(), astr.get());
      promise->MaybeRejectWithTypeError(msg);
      return promise.forget();
    }
    const WGPUFeatureName feature = vge::webgpu::ToDawn(requested);
    if (std::find(requiredFeatures.begin(), requiredFeatures.end(), feature) ==
        requiredFeatures.end()) {
      requiredFeatures.push_back(feature);
    }
  }

  WGPULimits requiredLimits = WGPU_LIMITS_INIT;
  if (aDesc.mRequiredLimits.WasPassed()) {
    static const auto LIMIT_BY_JS_KEY = []() {
      std::unordered_map<std::string_view, Limit> ret;
      for (const auto limit : MakeInclusiveEnumeratedRange(Limit::_LAST)) {
        ret[ToJsKey(limit)] = limit;
      }
      return ret;
    }();

    for (const auto& entry : aDesc.mRequiredLimits.Value().Entries()) {
      const NS_ConvertUTF16toUTF8 key(entry.mKey);
      const auto itr = LIMIT_BY_JS_KEY.find(key.get());
      if (itr == LIMIT_BY_JS_KEY.end()) {
        nsPrintfCString msg("requestDevice: Limit '%s' not recognized.",
                            key.get());
        promise->MaybeRejectWithOperationError(msg);
        return promise.forget();
      }

      const Limit limit = itr->second;
      const uint64_t requested = entry.mValue;
      const uint64_t supported = GetLimit(*mLimits->mFfi, limit);
      if (StringBeginsWith(key, "max"_ns)) {
        if (requested > supported) {
          nsPrintfCString msg(
              "requestDevice: Request for limit '%s' must be <= supported "
              "%s, was %s.",
              key.get(), std::to_string(supported).c_str(),
              std::to_string(requested).c_str());
          promise->MaybeRejectWithOperationError(msg);
          return promise.forget();
        }
      } else {
        MOZ_ASSERT(StringBeginsWith(key, "min"_ns));
        if (requested < supported) {
          nsPrintfCString msg(
              "requestDevice: Request for limit '%s' must be >= supported "
              "%s, was %s.",
              key.get(), std::to_string(supported).c_str(),
              std::to_string(requested).c_str());
          promise->MaybeRejectWithOperationError(msg);
          return promise.forget();
        }
        if (StringEndsWith(key, "Alignment"_ns) &&
            !std::has_single_bit(requested)) {
          nsPrintfCString msg(
              "requestDevice: Request for limit '%s' must be a power of two, "
              "was %s.",
              key.get(), std::to_string(requested).c_str());
          promise->MaybeRejectWithOperationError(msg);
          return promise.forget();
        }
      }
      SetLimit(&requiredLimits, limit, requested);
    }
  }

  RefPtr<WebGPUChild> child = GetChild();
  RefPtr<Device> device = new Device(this, aDesc.mLabel, lostPromise);

  const NS_ConvertUTF16toUTF8 label(aDesc.mLabel);
  const NS_ConvertUTF16toUTF8 queueLabel(aDesc.mDefaultQueue.mLabel);

  WGPUDeviceDescriptor desc = WGPU_DEVICE_DESCRIPTOR_INIT;
  desc.label = vge::webgpu::ToStringView(label.get(), label.Length());
  desc.requiredFeatureCount = requiredFeatures.size();
  desc.requiredFeatures = requiredFeatures.data();
  desc.requiredLimits = &requiredLimits;
  desc.defaultQueue.label =
      vge::webgpu::ToStringView(queueLabel.get(), queueLabel.Length());
  device->SetDescriptorCallbacks(desc);

  auto callback = vge::webgpu::OnceCallback<WGPURequestDeviceCallbackInfo>(
      [promise, device, queueLabel = nsString(aDesc.mDefaultQueue.mLabel)](
          WGPURequestDeviceStatus aStatus, WGPUDevice aHandle,
          WGPUStringView aMessage) {
        if (aStatus == WGPURequestDeviceStatus_Success && aHandle) {
          device->Initialize(aHandle, queueLabel);
          promise->MaybeResolve(device);
          return;
        }
        const nsCString message = ToCString(aMessage);
        if (aHandle) {
          device->Initialize(aHandle, queueLabel);
          device->ResolveLost(dom::GPUDeviceLostReason::Unknown,
                              NS_ConvertUTF8toUTF16(message));
          promise->MaybeResolve(device);
          return;
        }
        promise->MaybeRejectWithOperationError(message);
      });

  nsAutoCString origin;
  if (nsIPrincipal* principal = GetParentObject()->PrincipalOrNull()) {
    (void)principal->GetOrigin(origin);
  }
  child->DawnFlush();
  child->SendDawnDeviceOrigin(origin);
  wgpuAdapterRequestDevice(GetHandle<WGPUAdapter>(), &desc, callback);
  child->ScheduleDawnFlush();

  return promise.forget();
}

}  // namespace mozilla::webgpu
