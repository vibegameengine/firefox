/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Instance.h"

#include <optional>
#include <string_view>

#include "Adapter.h"
#include "ipc/WebGPUChild.h"
#include "ipc/WebGPUTypes.h"
#include "js/Value.h"
#include "mozilla/Assertions.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/StaticPrefs_dom.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/WorkerPrivate.h"
#include "mozilla/gfx/CanvasManagerChild.h"
#include "mozilla/gfx/Logging.h"
#include "mozilla/gfx/gfxVars.h"
#include "dawn/webgpu.h"
#include "nsDebug.h"
#include "nsIGlobalObject.h"
#include "nsString.h"
#include "nsStringFwd.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnEnums.h"
#include "vge/webgpu/VgeDawnWire.h"

namespace mozilla::webgpu {

GPU_IMPL_CYCLE_COLLECTION(WGSLLanguageFeatures, mParent)

GPU_IMPL_CYCLE_COLLECTION(Instance, mGlobal, mWgslLanguageFeatures)

/* static */ bool Instance::PrefEnabled() {
  if (!StaticPrefs::dom_webgpu_enabled() || !vge::webgpu::IsAvailable()) {
    return false;
  }

  if (NS_IsMainThread()) {
    return true;
  }

  dom::WorkerPrivate* wp = dom::GetCurrentThreadWorkerPrivate();
  if (wp && wp->IsServiceWorker()) {
    return StaticPrefs::dom_webgpu_service_workers_enabled();
  }

  return true;
}

/* static */ bool Instance::ExternalTexturePrefEnabled(JSContext* aCx,
                                                       JSObject* aObj) {
  return StaticPrefs::dom_webgpu_external_texture_enabled_AtStartup();
}

/*static*/
already_AddRefed<Instance> Instance::Create(nsIGlobalObject* aGlobal) {
  RefPtr<Instance> result = new Instance(aGlobal);
  return result.forget();
}

namespace {

const char* WgslLanguageFeatureName(WGPUWGSLLanguageFeatureName aFeature) {
  switch (aFeature) {
    case WGPUWGSLLanguageFeatureName_ReadonlyAndReadwriteStorageTextures:
      return "readonly_and_readwrite_storage_textures";
    case WGPUWGSLLanguageFeatureName_Packed4x8IntegerDotProduct:
      return "packed_4x8_integer_dot_product";
    case WGPUWGSLLanguageFeatureName_UnrestrictedPointerParameters:
      return "unrestricted_pointer_parameters";
    case WGPUWGSLLanguageFeatureName_PointerCompositeAccess:
      return "pointer_composite_access";
    case WGPUWGSLLanguageFeatureName_UniformBufferStandardLayout:
      return "uniform_buffer_standard_layout";
    case WGPUWGSLLanguageFeatureName_SubgroupId:
      return "subgroup_id";
    case WGPUWGSLLanguageFeatureName_SubgroupUniformity:
      return "subgroup_uniformity";
    case WGPUWGSLLanguageFeatureName_TextureAndSamplerLet:
      return "texture_and_sampler_let";
    case WGPUWGSLLanguageFeatureName_TextureFormatsTier1:
      return "texture_formats_tier1";
    case WGPUWGSLLanguageFeatureName_SwizzleAssignment:
      return "swizzle_assignment";
    case WGPUWGSLLanguageFeatureName_LinearIndexing:
      return "linear_indexing";
    case WGPUWGSLLanguageFeatureName_ImmediateAddressSpace:
      return "immediate_address_space";
    case WGPUWGSLLanguageFeatureName_BufferView:
      return "buffer_view";
    case WGPUWGSLLanguageFeatureName_FragmentDepth:
      return "fragment_depth";
    default:
      return nullptr;
  }
}

RefPtr<WebGPUChild> GetWebGPUChild() {
  auto* const canvasManager = gfx::CanvasManagerChild::Get();
  if (!canvasManager) {
    return nullptr;
  }
  return canvasManager->GetWebGPUChild();
}

}

Instance::Instance(nsIGlobalObject* aGlobal)
    : mGlobal(aGlobal), mWgslLanguageFeatures(new WGSLLanguageFeatures(this)) {
  RefPtr<WebGPUChild> child = GetWebGPUChild();
  WGPUInstance instance = child ? child->DawnInstance() : nullptr;
  if (!instance) {
    return;
  }
  WGPUSupportedWGSLLanguageFeatures features =
      WGPU_SUPPORTED_WGSL_LANGUAGE_FEATURES_INIT;
  wgpuInstanceGetWGSLLanguageFeatures(instance, &features);
  IgnoredErrorResult rv;
  for (size_t i = 0; i < features.featureCount; ++i) {
    const char* name = WgslLanguageFeatureName(features.features[i]);
    if (!name) {
      continue;
    }
    mWgslLanguageFeatures->Add(NS_ConvertASCIItoUTF16(name), rv);
    if (rv.Failed() && !rv.ErrorCodeIs(NS_ERROR_UNEXPECTED)) {
      MOZ_CRASH_UNSAFE_PRINTF(
          "`Instance::Instance`: failed to append WGSL language feature: %d",
          rv.ErrorCodeAsInt());
    }
  }
  wgpuSupportedWGSLLanguageFeaturesFreeMembers(features);
}

JSObject* Instance::WrapObject(JSContext* cx,
                               JS::Handle<JSObject*> givenProto) {
  return dom::GPU_Binding::Wrap(cx, this, givenProto);
}

already_AddRefed<dom::Promise> Instance::RequestAdapter(
    const dom::GPURequestAdapterOptions& aOptions, ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(mGlobal, aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  if (NS_IsMainThread()) {
    JSObject* obj = mGlobal->GetGlobalJSObject();
    if (obj) {
      dom::SetUseCounter(obj, eUseCounter_custom_WebgpuRequestAdapter);
    }
  } else {
    dom::SetUseCounter(UseCounterWorker::Custom_WebgpuRequestAdapter);
  }

  // -
  // Check if we should allow the request.

  std::optional<std::string_view> rejectionMessage = {};
  const auto rejectIf = [&rejectionMessage, &promise, this](
                            bool condition, const char* message) {
    if (condition && !rejectionMessage.has_value()) {
      rejectionMessage = message;
      promise->MaybeResolve(JS::NullValue());
      dom::AutoJSAPI api;
      if (api.Init(mGlobal)) {
        JS::WarnUTF8(api.cx(), "%s", rejectionMessage.value().data());
      }
    }
  };

  rejectIf(!gfx::gfxVars::AllowWebGPU(), "WebGPU is disabled by blocklist.");
  rejectIf(!StaticPrefs::dom_webgpu_enabled(),
           "WebGPU is disabled because the `dom.webgpu.enabled` pref. is set "
           "to `false`.");
#ifndef HAVE_64BIT_BUILD
  rejectIf(true, "WebGPU is only available on 64-bit architectures.");
#endif

#ifdef WIN32
#  ifndef MOZ_DXCOMPILER
  rejectIf(true,
           "WebGPU is disabled because dxcompiler is unavailable with this "
           "build configuration");
#  endif
#endif

  // Check if WebGPU is blocked for this global's domain.
  {
    const auto prefLock = mozilla::StaticPrefs::dom_webgpu_blocked_domains();
    rejectIf(nsContentUtils::IsURIInList(mGlobal->GetBaseURI(), *prefLock),
             "WebGPU is blocked for this domain by the "
             "`dom.webgpu.blocked-domains` pref.");
  }

  if (rejectionMessage) {
    return promise.forget();
  }

  // -
  // Make the request.

  RefPtr<WebGPUChild> child = GetWebGPUChild();
  rejectIf(!child, "Failed to create WebGPUChild");
  if (rejectionMessage) {
    return promise.forget();
  }

  WGPUInstance instance = child->DawnInstance();
  rejectIf(!instance, "Failed to create the Dawn wire instance");
  if (rejectionMessage) {
    return promise.forget();
  }

  if (aOptions.mFeatureLevel.EqualsASCII("core")) {
    // Good! That's all we support.
  } else if (aOptions.mFeatureLevel.EqualsASCII("compatibility")) {
    dom::AutoJSAPI api;
    if (api.Init(mGlobal)) {
      JS::WarnUTF8(api.cx(),
                   "User requested a WebGPU adapter with `featureLevel: "
                   "\"compatibility\"`, which is not yet supported; returning "
                   "a \"core\"-defaulting adapter for now. Subscribe to "
                   "<https://bugzilla.mozilla.org/show_bug.cgi?id=1905951>"
                   " for updates on its development in Firefox.");
    }
  } else {
    NS_ConvertUTF16toUTF8 featureLevel(aOptions.mFeatureLevel);
    dom::AutoJSAPI api;
    if (api.Init(mGlobal)) {
      JS::WarnUTF8(api.cx(),
                   "expected one of `\"core\"` or `\"compatibility\"` for "
                   "`GPUAdapter.featureLevel`, got %s",
                   featureLevel.get());
    }
    promise->MaybeResolve(JS::NullValue());
    return promise.forget();
  }

  if (aOptions.mXrCompatible) {
    dom::AutoJSAPI api;
    if (api.Init(mGlobal)) {
      JS::WarnUTF8(
          api.cx(),
          "User requested a WebGPU adapter with `xrCompatible: true`, "
          "but WebXR sessions are not yet supported in WebGPU. Returning "
          "a regular adapter for now. Subscribe to "
          "<https://bugzilla.mozilla.org/show_bug.cgi?id=1963829>"
          " for updates on its development in Firefox.");
    }
  }

  WGPURequestAdapterOptions options = WGPU_REQUEST_ADAPTER_OPTIONS_INIT;
  options.featureLevel = WGPUFeatureLevel_Core;
  options.forceFallbackAdapter = aOptions.mForceFallbackAdapter;
  if (aOptions.mPowerPreference.WasPassed()) {
    options.powerPreference =
        vge::webgpu::ToDawn(aOptions.mPowerPreference.Value());
  }

  auto callback = vge::webgpu::OnceCallback<WGPURequestAdapterCallbackInfo>(
      [promise, self = RefPtr<Instance>(this), child](
          WGPURequestAdapterStatus aStatus, WGPUAdapter aAdapter,
          WGPUStringView aMessage) {
        if (aStatus != WGPURequestAdapterStatus_Success || !aAdapter) {
          if (aAdapter) {
            wgpuAdapterRelease(aAdapter);
          }
          promise->MaybeResolve(JS::NullValue());
          return;
        }
        RefPtr<Adapter> adapter = new Adapter(self, child, aAdapter);
        promise->MaybeResolve(adapter);
      });

  wgpuInstanceRequestAdapter(instance, &options, callback);
  child->ScheduleDawnFlush();

  return promise.forget();
}

}  // namespace mozilla::webgpu
