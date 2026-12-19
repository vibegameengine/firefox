/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "Device.h"

#include <memory>
#include <vector>

#include "Adapter.h"
#include "BindGroup.h"
#include "BindGroupLayout.h"
#include "Blas.h"
#include "NeuralRenderer.h"
#include "Buffer.h"
#include "CommandEncoder.h"
#include "CompilationInfo.h"
#include "ComputePipeline.h"
#include "DeviceLostInfo.h"
#include "ExternalTexture.h"
#include "InternalError.h"
#include "OutOfMemoryError.h"
#include "PipelineError.h"
#include "PipelineLayout.h"
#include "PromiseHelpers.h"
#include "QuerySet.h"
#include "Queue.h"
#include "RenderBundleEncoder.h"
#include "RenderPipeline.h"
#include "Sampler.h"
#include "ShaderModule.h"
#include "SupportedFeatures.h"
#include "SupportedLimits.h"
#include "Texture.h"
#include "TextureView.h"
#include "Tlas.h"
#include "Utility.h"
#include "ValidationError.h"
#include "dawn/webgpu.h"
#include "ipc/WebGPUChild.h"
#include "js/Value.h"
#include "mozilla/AppShutdown.h"
#include "mozilla/Attributes.h"
#include "mozilla/ClearOnShutdown.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/Logging.h"
#include "mozilla/RefPtr.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/dom/Console.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/GPUUncapturedErrorEvent.h"
#include "mozilla/dom/Promise.h"
#include "mozilla/dom/VideoFrame.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/gfx/gfxVars.h"
#include "nsGlobalWindowInner.h"
#include "nsImageLoadingContent.h"
#include "nsITimer.h"
#include "nsJSEnvironment.h"
#include "nsTHashMap.h"
#include "vge/webgpu/VgeDawnCallback.h"
#include "vge/webgpu/VgeDawnEnums.h"

namespace mozilla::webgpu {

mozilla::LazyLogModule gWebGPULog("WebGPU");

NS_IMPL_CYCLE_COLLECTION_WEAK_PTR_INHERITED(Device, DOMEventTargetHelper,
                                            mAdapter, mQueue, mFeatures,
                                            mLimits, mAdapterInfo,
                                            mLostPromise);
NS_IMPL_ISUPPORTS_CYCLE_COLLECTION_INHERITED_0(Device, DOMEventTargetHelper)
GPU_IMPL_JS_WRAP(Device)

namespace {

class ProgrammableStage final {
 public:
  explicit ProgrammableStage(const dom::GPUProgrammableStage& aStage) {
    mModule = aStage.mModule->GetHandle<WGPUShaderModule>();
    if (aStage.mEntryPoint.WasPassed()) {
      mEntryPoint = Some(NS_ConvertUTF16toUTF8(aStage.mEntryPoint.Value()));
    }
    if (aStage.mConstants.WasPassed()) {
      const auto& entries = aStage.mConstants.Value().Entries();
      mKeys.reserve(entries.Length());
      mConstants.reserve(entries.Length());
      for (const auto& entry : entries) {
        mKeys.push_back(NS_ConvertUTF16toUTF8(entry.mKey));
        WGPUConstantEntry constant = WGPU_CONSTANT_ENTRY_INIT;
        constant.value = entry.mValue;
        mConstants.push_back(constant);
      }
      for (size_t i = 0; i < mConstants.size(); ++i) {
        mConstants[i].key =
            vge::webgpu::ToStringView(mKeys[i].get(), mKeys[i].Length());
      }
    }
  }

  ProgrammableStage(const ProgrammableStage&) = delete;
  ProgrammableStage& operator=(const ProgrammableStage&) = delete;

  template <typename T>
  void Fill(T& aOut) const {
    aOut.module = mModule;
    if (mEntryPoint) {
      aOut.entryPoint =
          vge::webgpu::ToStringView(mEntryPoint->get(), mEntryPoint->Length());
    }
    aOut.constantCount = mConstants.size();
    aOut.constants = mConstants.data();
  }

 private:
  WGPUShaderModule mModule = nullptr;
  Maybe<nsCString> mEntryPoint;
  std::vector<nsCString> mKeys;
  std::vector<WGPUConstantEntry> mConstants;
};

WGPUPipelineLayout PipelineLayoutOf(
    const dom::OwningGPUPipelineLayoutOrGPUAutoLayoutMode& aLayout) {
  if (aLayout.IsGPUPipelineLayout()) {
    return aLayout.GetAsGPUPipelineLayout()->GetHandle<WGPUPipelineLayout>();
  }
  return nullptr;
}

class ComputePipelineDescriptor final {
 public:
  explicit ComputePipelineDescriptor(
      const dom::GPUComputePipelineDescriptor& aDesc)
      : mLabel(aDesc.mLabel), mStage(aDesc.mCompute) {
    mDesc.label = mLabel.Get();
    mDesc.layout = PipelineLayoutOf(aDesc.mLayout);
    mStage.Fill(mDesc.compute);
  }

  const WGPUComputePipelineDescriptor* Get() const { return &mDesc; }

 private:
  DawnString mLabel;
  ProgrammableStage mStage;
  WGPUComputePipelineDescriptor mDesc =
      WGPU_COMPUTE_PIPELINE_DESCRIPTOR_INIT;
};

class RenderPipelineDescriptor final {
 public:
  explicit RenderPipelineDescriptor(
      const dom::GPURenderPipelineDescriptor& aDesc)
      : mLabel(aDesc.mLabel), mVertexStage(aDesc.mVertex) {
    mDesc.label = mLabel.Get();
    mDesc.layout = PipelineLayoutOf(aDesc.mLayout);

    mVertexStage.Fill(mDesc.vertex);
    const auto& buffers = aDesc.mVertex.mBuffers;
    mAttributes.resize(buffers.Length());
    mBuffers.resize(buffers.Length());
    for (size_t i = 0; i < buffers.Length(); ++i) {
      WGPUVertexBufferLayout layout = WGPU_VERTEX_BUFFER_LAYOUT_INIT;
      if (!buffers[i].IsNull()) {
        const auto& buffer = buffers[i].Value();
        layout.stepMode = vge::webgpu::ToDawn(buffer.mStepMode);
        layout.arrayStride = buffer.mArrayStride;
        for (const auto& attribute : buffer.mAttributes) {
          WGPUVertexAttribute out = WGPU_VERTEX_ATTRIBUTE_INIT;
          out.format = vge::webgpu::ToDawn(attribute.mFormat);
          out.offset = attribute.mOffset;
          out.shaderLocation = attribute.mShaderLocation;
          mAttributes[i].push_back(out);
        }
        layout.attributeCount = mAttributes[i].size();
        layout.attributes = mAttributes[i].data();
      }
      mBuffers[i] = layout;
    }
    mDesc.vertex.bufferCount = mBuffers.size();
    mDesc.vertex.buffers = mBuffers.data();

    const auto& primitive = aDesc.mPrimitive;
    mDesc.primitive.topology = vge::webgpu::ToDawn(primitive.mTopology);
    if (primitive.mStripIndexFormat.WasPassed()) {
      mDesc.primitive.stripIndexFormat =
          vge::webgpu::ToDawn(primitive.mStripIndexFormat.Value());
    }
    mDesc.primitive.frontFace = vge::webgpu::ToDawn(primitive.mFrontFace);
    mDesc.primitive.cullMode = vge::webgpu::ToDawn(primitive.mCullMode);
    mDesc.primitive.unclippedDepth = primitive.mUnclippedDepth;

    if (aDesc.mDepthStencil.WasPassed()) {
      mDepthStencil = ConvertDepthStencilState(aDesc.mDepthStencil.Value());
      mDesc.depthStencil = &mDepthStencil;
    }

    mDesc.multisample = ConvertMultisampleState(aDesc.mMultisample);

    if (aDesc.mFragment.WasPassed()) {
      const auto& fragment = aDesc.mFragment.Value();
      mFragmentStage.emplace(fragment);
      mFragmentStage->Fill(mFragment);
      const auto& targets = fragment.mTargets;
      mBlends.resize(targets.Length());
      mTargets.resize(targets.Length());
      for (size_t i = 0; i < targets.Length(); ++i) {
        WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
        if (!targets[i].IsNull()) {
          const auto& state = targets[i].Value();
          target.format = vge::webgpu::ToDawn(state.mFormat);
          target.writeMask = state.mWriteMask;
          if (state.mBlend.WasPassed()) {
            mBlends[i].color = ConvertBlendComponent(state.mBlend.Value().mColor);
            mBlends[i].alpha = ConvertBlendComponent(state.mBlend.Value().mAlpha);
            target.blend = &mBlends[i];
          }
        }
        mTargets[i] = target;
      }
      mFragment.targetCount = mTargets.size();
      mFragment.targets = mTargets.data();
      mDesc.fragment = &mFragment;
    }
  }

  const WGPURenderPipelineDescriptor* Get() const { return &mDesc; }

 private:
  DawnString mLabel;
  ProgrammableStage mVertexStage;
  std::vector<std::vector<WGPUVertexAttribute>> mAttributes;
  std::vector<WGPUVertexBufferLayout> mBuffers;
  WGPUDepthStencilState mDepthStencil = WGPU_DEPTH_STENCIL_STATE_INIT;
  Maybe<ProgrammableStage> mFragmentStage;
  std::vector<WGPUBlendState> mBlends;
  std::vector<WGPUColorTargetState> mTargets;
  WGPUFragmentState mFragment = WGPU_FRAGMENT_STATE_INIT;
  WGPURenderPipelineDescriptor mDesc = WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
};

RefPtr<PipelineError> MakePipelineError(WGPUCreatePipelineAsyncStatus aStatus,
                                        WGPUStringView aMessage) {
  const dom::GPUPipelineErrorReason reason =
      aStatus == WGPUCreatePipelineAsyncStatus_ValidationError
          ? dom::GPUPipelineErrorReason::Validation
          : dom::GPUPipelineErrorReason::Internal;
  return new PipelineError(ToCString(aMessage), reason);
}

StaticRefPtr<nsITimer> sUnloadReclaimTimer;
bool sUnloadReclaimShutdownHooked = false;
bool sUnloadReclaimPending = false;
StaticAutoPtr<nsTHashMap<nsPtrHashKey<const Device>, uint64_t>>
    sDeviceWebGPUWindows;

void TrackDeviceWebGPUWindow(const Device* aDevice, uint64_t aWindowId) {
  if (!NS_IsMainThread() || aWindowId == 0) {
    return;
  }
  if (!sDeviceWebGPUWindows) {
    sDeviceWebGPUWindows =
        new nsTHashMap<nsPtrHashKey<const Device>, uint64_t>();
    ClearOnShutdown(&sDeviceWebGPUWindows);
  }
  sDeviceWebGPUWindows->InsertOrUpdate(aDevice, aWindowId);
  nsImageLoadingContent::RegisterWebGPUWindow(aWindowId);
}

void UntrackDeviceWebGPUWindow(const Device* aDevice) {
  if (!NS_IsMainThread() || !sDeviceWebGPUWindows) {
    return;
  }
  if (auto entry = sDeviceWebGPUWindows->Lookup(aDevice)) {
    const uint64_t windowId = entry.Data();
    entry.Remove();
    nsImageLoadingContent::UnregisterWebGPUWindow(windowId);
  }
}

void ScheduleUnloadReclaim() {
  if (!NS_IsMainThread() ||
      AppShutdown::IsInOrBeyond(ShutdownPhase::AppShutdown)) {
    return;
  }
  if (!sUnloadReclaimShutdownHooked) {
    sUnloadReclaimShutdownHooked = true;
    RunOnShutdown([] {
      sUnloadReclaimPending = false;
      if (sUnloadReclaimTimer) {
        sUnloadReclaimTimer->Cancel();
        sUnloadReclaimTimer = nullptr;
      }
    });
  }
  if (sUnloadReclaimTimer) {
    sUnloadReclaimTimer->Cancel();
    sUnloadReclaimTimer = nullptr;
  }
  nsCOMPtr<nsITimer> timer;
  if (NS_SUCCEEDED(NS_NewTimerWithFuncCallback(
          getter_AddRefs(timer),
          [](nsITimer*, void*) {
            sUnloadReclaimTimer = nullptr;
            sUnloadReclaimPending = false;
            nsJSContext::LowMemoryGC();
          },
          nullptr, 2500, nsITimer::TYPE_ONE_SHOT_LOW_PRIORITY,
          "webgpu::Device::UnloadReclaim"_ns))) {
    sUnloadReclaimTimer = timer;
  }
}

}

Device::Device(Adapter* const aParent, const nsAString& aLabel,
               RefPtr<dom::Promise> aLostPromise)
    : DOMEventTargetHelper(aParent->GetParentObject()),
      ObjectBase(aParent->GetChild()),
      mAdapter(aParent),
      mAdapterInfo(aParent->Info()),
      mSupportSharedTextureInSwapChain(
          aParent->SupportSharedTextureInSwapChain()),
      mLostPromise(std::move(aLostPromise)) {
  SetLabel(aLabel);
  KeepAliveIfHasListenersFor(nsGkAtoms::onuncapturederror);
  if (nsPIDOMWindowInner* window = GetOwnerWindow()) {
    if (dom::Document* doc = window->GetExtantDoc()) {
      doc->DisallowBFCaching();
      TrackDeviceWebGPUWindow(this, doc->InnerWindowID());
    }
  }
}

Device::~Device() {
  Destroy();
}

void Device::DisconnectFromOwner() {
  if (getenv("VGE_DAWN_MEM_LOG")) {
    fprintf(stderr, "VGE_DEVICE_DISCONNECT this=%p destroyed=%d handle=%p\n",
            static_cast<void*>(this), int(mDestroyed), GetHandle<void*>());
    fflush(stderr);
  }
  Destroy();
  if (WebGPUChild* child = GetChild()) {
    child->DawnFlush();
  }
  DOMEventTargetHelper::DisconnectFromOwner();
  ScheduleUnloadReclaim();
}

void Device::SetDescriptorCallbacks(WGPUDeviceDescriptor& aDesc) {
  auto onError = [weak = WeakPtr<Device>(this)](WGPUDevice const*,
                                                 WGPUErrorType aType,
                                                 WGPUStringView aMessage) {
    if (RefPtr<Device> device = weak.get()) {
      device->OnUncapturedError(aType, ToCString(aMessage));
    }
  };
  using ErrorFunction = decltype(onError);
  auto* errorFunction = new ErrorFunction(std::move(onError));
  aDesc.uncapturedErrorCallbackInfo =
      vge::webgpu::RepeatingCallback<WGPUUncapturedErrorCallbackInfo>(
          errorFunction);
  aDesc.deviceLostCallbackInfo =
      vge::webgpu::OnceCallback<WGPUDeviceLostCallbackInfo>(
          [weak = WeakPtr<Device>(this),
           owned = std::unique_ptr<ErrorFunction>(errorFunction)](
              WGPUDevice const*, WGPUDeviceLostReason aReason,
              WGPUStringView aMessage) {
            if (RefPtr<Device> device = weak.get()) {
              device->OnLost(aReason, ToCString(aMessage));
            }
          });
}

void Device::Initialize(WGPUDevice aHandle, const nsAString& aQueueLabel) {
  SetHandle(aHandle, wgpuDeviceRelease);

  mFeatures = new SupportedFeatures(mAdapter);
  for (const auto feature :
       dom::MakeWebIDLEnumeratedRange<dom::GPUFeatureName>()) {
    if (feature != dom::GPUFeatureName::Core_features_and_limits &&
        !wgpuDeviceHasFeature(aHandle, vge::webgpu::ToDawn(feature))) {
      continue;
    }
    IgnoredErrorResult rv;
    mFeatures->Add(feature, rv);
  }

  WGPULimits limits = WGPU_LIMITS_INIT;
  wgpuDeviceGetLimits(aHandle, &limits);
  mLimits = new SupportedLimits(mAdapter, limits);

  mQueue = new class Queue(this, wgpuDeviceGetQueue(aHandle));
  mQueue->SetLabel(aQueueLabel);
}

void Device::OnUncapturedError(uint32_t aType, const nsACString& aMessage) {
  if (mLost) {
    return;
  }

  dom::GPUUncapturedErrorEventInit init;
  switch (static_cast<WGPUErrorType>(aType)) {
    case WGPUErrorType_Validation:
      init.mError = new ValidationError(GetParentObject(), aMessage);
      break;
    case WGPUErrorType_OutOfMemory:
      init.mError = new OutOfMemoryError(GetParentObject(), aMessage);
      break;
    case WGPUErrorType_Internal:
      init.mError = new InternalError(GetParentObject(), aMessage);
      break;
    default:
      return;
  }

  if (CheckNewWarning(aMessage)) {
    WebGPUChild::JsWarning(GetRelevantGlobal(), aMessage);
  }

  RefPtr<dom::GPUUncapturedErrorEvent> event =
      dom::GPUUncapturedErrorEvent::Constructor(this, u"uncapturederror"_ns,
                                                init);
  DispatchEvent(*event);
}

void Device::OnLost(uint32_t aReason, const nsACString& aMessage) {
  const dom::GPUDeviceLostReason reason =
      static_cast<WGPUDeviceLostReason>(aReason) ==
              WGPUDeviceLostReason_Destroyed
          ? dom::GPUDeviceLostReason::Destroyed
          : dom::GPUDeviceLostReason::Unknown;
  ResolveLost(reason, NS_ConvertUTF8toUTF16(aMessage));
}

void Device::InjectValidationError(const char* aMessage) {
  wgpuDeviceInjectError(GetHandle<WGPUDevice>(), WGPUErrorType_Validation,
                        vge::webgpu::ToStringView(aMessage, strlen(aMessage)));
}

void Device::TrackBuffer(Buffer* aBuffer) { mTrackedBuffers.Insert(aBuffer); }

void Device::UntrackBuffer(Buffer* aBuffer) { mTrackedBuffers.Remove(aBuffer); }

dom::Promise* Device::GetLost(ErrorResult& aRv) {
  aRv = NS_OK;
  return mLostPromise;
}

void Device::ResolveLost(dom::GPUDeviceLostReason aReason,
                         const nsAString& aMessage) {
  if (mLost) {
    return;
  }
  mLost = true;

  RefPtr<DeviceLostInfo> info =
      MakeRefPtr<DeviceLostInfo>(GetParentObject(), aReason, aMessage);
  promise::MaybeResolve(RefPtr(mLostPromise), std::move(info));
}

already_AddRefed<Buffer> Device::CreateBuffer(
    const dom::GPUBufferDescriptor& aDesc, ErrorResult& aRv) {
  return Buffer::Create(this, aDesc, aRv);
}

/* static */ dom::GPUTextureDescriptor Device::SwapChainTextureDescriptor(
    const dom::GPUCanvasConfiguration& aConfig,
    const gfx::IntSize& aCanvasSize) {
  dom::GPUTextureDescriptor desc;
  desc.mDimension = dom::GPUTextureDimension::_2d;
  auto& sizeDict = desc.mSize.SetAsGPUExtent3DDict();
  sizeDict.mWidth = aCanvasSize.width;
  sizeDict.mHeight = aCanvasSize.height;
  sizeDict.mDepthOrArrayLayers = 1;
  desc.mFormat = aConfig.mFormat;
  desc.mMipLevelCount = 1;
  desc.mSampleCount = 1;
  desc.mUsage = aConfig.mUsage | dom::GPUTextureUsage_Binding::COPY_SRC;
  desc.mViewFormats = aConfig.mViewFormats;
  return desc;
}

already_AddRefed<Texture> Device::CreateTexture(
    const dom::GPUTextureDescriptor& aDesc) {
  ConvertTextureDescriptor desc(aDesc);
  RefPtr<Texture> texture = new Texture(
      this, wgpuDeviceCreateTexture(GetHandle<WGPUDevice>(), desc.Get()),
      aDesc);
  texture->SetLabel(aDesc.mLabel);
  return texture.forget();
}

already_AddRefed<ExternalTexture> Device::ImportExternalTexture(
    const dom::GPUExternalTextureDescriptor& aDesc, ErrorResult& aRv) {
  if (!gfx::gfxVars::AllowWebGPUExternalTexture()) {
    aRv.ThrowNotSupportedError("WebGPU external textures are disabled");
    return nullptr;
  }

  RefPtr<ExternalTexture> externalTexture =
      mExternalTextureCache.GetOrCreate(this, aDesc, aRv);
  if (!externalTexture) {
    return nullptr;
  }

  switch (aDesc.mSource.GetType()) {
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eHTMLVideoElement: {
      if (mExternalTexturesToExpire.IsEmpty()) {
        nsContentUtils::RunInStableState(
            NewRunnableMethod("webgpu::Device::ExpireExternalTextures", this,
                              &Device::ExpireExternalTextures));
      }
      mExternalTexturesToExpire.AppendElement(externalTexture);
    } break;
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eVideoFrame: {
      const auto& videoFrame = aDesc.mSource.GetAsVideoFrame();
      videoFrame->TrackWebGPUExternalTexture(externalTexture.get());
    } break;
  }

  return externalTexture.forget();
}

void Device::ExpireExternalTextures() {
  for (const auto& weakExternalTexture : mExternalTexturesToExpire) {
    if (auto* externalTexture = weakExternalTexture.get()) {
      externalTexture->Expire();
    }
  }
  mExternalTexturesToExpire.Clear();
}

already_AddRefed<Sampler> Device::CreateSampler(
    const dom::GPUSamplerDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUSamplerDescriptor desc = WGPU_SAMPLER_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.addressModeU = vge::webgpu::ToDawn(aDesc.mAddressModeU);
  desc.addressModeV = vge::webgpu::ToDawn(aDesc.mAddressModeV);
  desc.addressModeW = vge::webgpu::ToDawn(aDesc.mAddressModeW);
  desc.magFilter = vge::webgpu::ToDawn(aDesc.mMagFilter);
  desc.minFilter = vge::webgpu::ToDawn(aDesc.mMinFilter);
  desc.mipmapFilter = vge::webgpu::ToDawn(aDesc.mMipmapFilter);
  desc.lodMinClamp = aDesc.mLodMinClamp;
  desc.lodMaxClamp = aDesc.mLodMaxClamp;
  if (aDesc.mCompare.WasPassed()) {
    desc.compare = vge::webgpu::ToDawn(aDesc.mCompare.Value());
  }
  desc.maxAnisotropy = aDesc.mMaxAnisotropy;

  RefPtr<Sampler> sampler = new Sampler(
      this, wgpuDeviceCreateSampler(GetHandle<WGPUDevice>(), &desc));
  sampler->SetLabel(aDesc.mLabel);
  return sampler.forget();
}

already_AddRefed<CommandEncoder> Device::CreateCommandEncoder(
    const dom::GPUCommandEncoderDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUCommandEncoderDescriptor desc = WGPU_COMMAND_ENCODER_DESCRIPTOR_INIT;
  desc.label = label.Get();

  RefPtr<CommandEncoder> encoder = new CommandEncoder(
      this, wgpuDeviceCreateCommandEncoder(GetHandle<WGPUDevice>(), &desc));
  encoder->SetLabel(aDesc.mLabel);
  return encoder.forget();
}

already_AddRefed<RenderBundleEncoder> Device::CreateRenderBundleEncoder(
    const dom::GPURenderBundleEncoderDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  std::vector<WGPUTextureFormat> colorFormats;
  for (const auto& format : aDesc.mColorFormats) {
    colorFormats.push_back(format.IsNull()
                               ? WGPUTextureFormat_Undefined
                               : vge::webgpu::ToDawn(format.Value()));
  }

  WGPURenderBundleEncoderDescriptor desc =
      WGPU_RENDER_BUNDLE_ENCODER_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.colorFormatCount = colorFormats.size();
  desc.colorFormats = colorFormats.data();
  if (aDesc.mDepthStencilFormat.WasPassed()) {
    desc.depthStencilFormat =
        vge::webgpu::ToDawn(aDesc.mDepthStencilFormat.Value());
  }
  desc.sampleCount = aDesc.mSampleCount;
  desc.depthReadOnly = aDesc.mDepthReadOnly;
  desc.stencilReadOnly = aDesc.mStencilReadOnly;

  RefPtr<RenderBundleEncoder> encoder = new RenderBundleEncoder(
      this,
      wgpuDeviceCreateRenderBundleEncoder(GetHandle<WGPUDevice>(), &desc));
  encoder->SetLabel(aDesc.mLabel);
  return encoder.forget();
}

already_AddRefed<QuerySet> Device::CreateQuerySet(
    const dom::GPUQuerySetDescriptor& aDesc, ErrorResult& aRv) {
  if (aDesc.mType == dom::GPUQueryType::Timestamp &&
      !mFeatures->Features().count(dom::GPUFeatureName::Timestamp_query)) {
    aRv.ThrowTypeError(
        "requested query set of type `timestamp`, but the "
        "`timestamp-query` feature is not enabled on the device");
    return nullptr;
  }

  DawnString label(aDesc.mLabel);
  WGPUQuerySetDescriptor desc = WGPU_QUERY_SET_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.type = vge::webgpu::ToDawn(aDesc.mType);
  desc.count = aDesc.mCount;

  RefPtr<QuerySet> querySet = new QuerySet(
      this, aDesc, wgpuDeviceCreateQuerySet(GetHandle<WGPUDevice>(), &desc));
  querySet->SetLabel(aDesc.mLabel);
  return querySet.forget();
}

already_AddRefed<Blas> Device::CreateBlas(const dom::GPUBlasDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  std::vector<WGPUBlasTriangleGeometrySizeDescriptor> geoms;
  geoms.reserve(aDesc.mGeometries.Length());
  for (const auto& g : aDesc.mGeometries) {
    WGPUBlasTriangleGeometrySizeDescriptor out =
        WGPU_BLAS_TRIANGLE_GEOMETRY_SIZE_DESCRIPTOR_INIT;
    out.vertexFormat = vge::webgpu::ToDawn(g.mVertexFormat);
    out.maxVertexCount = g.mMaxVertexCount;
    out.maxPrimitiveCount = g.mMaxPrimitiveCount;
    if (g.mIndexFormat.WasPassed()) {
      out.indexFormat = vge::webgpu::ToDawn(g.mIndexFormat.Value());
    }
    out.flags = g.mFlags;
    geoms.push_back(out);
  }
  WGPUBlasDescriptor desc = WGPU_BLAS_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.flags = aDesc.mFlags;
  desc.geometryCount = geoms.size();
  desc.geometries = geoms.data();

  RefPtr<Blas> blas =
      new Blas(this, wgpuDeviceCreateBlas(GetHandle<WGPUDevice>(), &desc));
  blas->SetLabel(aDesc.mLabel);
  return blas.forget();
}

already_AddRefed<Tlas> Device::CreateTlas(const dom::GPUTlasDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUTlasDescriptor desc = WGPU_TLAS_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.flags = aDesc.mFlags;
  desc.maxInstances = aDesc.mMaxInstances;

  RefPtr<Tlas> tlas =
      new Tlas(this, wgpuDeviceCreateTlas(GetHandle<WGPUDevice>(), &desc));
  tlas->SetLabel(aDesc.mLabel);
  return tlas.forget();
}

already_AddRefed<NeuralRenderer> Device::CreateNeuralRenderer(
    const dom::GPUNeuralRendererDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  WGPUNeuralRendererDescriptor desc = WGPU_NEURAL_RENDERER_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.width = aDesc.mWidth;
  desc.height = aDesc.mHeight;
  desc.colorFormat = vge::webgpu::ToDawn(aDesc.mColorFormat);
  desc.outputFormat = vge::webgpu::ToDawn(aDesc.mOutputFormat);
  if (aDesc.mMotionFormat.WasPassed()) {
    desc.motionFormat = vge::webgpu::ToDawn(aDesc.mMotionFormat.Value());
  }
  desc.preset = aDesc.mPreset;
  desc.modelPath = WGPU_STRING_VIEW_INIT;

  RefPtr<NeuralRenderer> nr = new NeuralRenderer(
      this, wgpuDeviceCreateNeuralRenderer(GetHandle<WGPUDevice>(), &desc));
  nr->SetLabel(aDesc.mLabel);
  return nr.forget();
}

already_AddRefed<BindGroupLayout> Device::CreateBindGroupLayout(
    const dom::GPUBindGroupLayoutDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  std::vector<WGPUBindGroupLayoutEntry> entries;
  std::vector<std::unique_ptr<WGPUExternalTextureBindingLayout>>
      externalTextureLayouts;
  std::vector<std::unique_ptr<WGPUAccelerationStructureBindingLayout>>
      accelerationStructureLayouts;
  entries.reserve(aDesc.mEntries.Length());
  for (const auto& entry : aDesc.mEntries) {
    WGPUBindGroupLayoutEntry out = WGPU_BIND_GROUP_LAYOUT_ENTRY_INIT;
    out.binding = entry.mBinding;
    out.visibility = entry.mVisibility;
    if (entry.mBuffer.WasPassed()) {
      const auto& buffer = entry.mBuffer.Value();
      out.buffer.type = vge::webgpu::ToDawn(buffer.mType);
      out.buffer.hasDynamicOffset = buffer.mHasDynamicOffset;
      out.buffer.minBindingSize = buffer.mMinBindingSize;
    }
    if (entry.mSampler.WasPassed()) {
      out.sampler.type = vge::webgpu::ToDawn(entry.mSampler.Value().mType);
    }
    if (entry.mTexture.WasPassed()) {
      const auto& texture = entry.mTexture.Value();
      out.texture.sampleType = vge::webgpu::ToDawn(texture.mSampleType);
      out.texture.viewDimension = vge::webgpu::ToDawn(texture.mViewDimension);
      out.texture.multisampled = texture.mMultisampled;
    }
    if (entry.mStorageTexture.WasPassed()) {
      const auto& texture = entry.mStorageTexture.Value();
      out.storageTexture.access = vge::webgpu::ToDawn(texture.mAccess);
      out.storageTexture.format = vge::webgpu::ToDawn(texture.mFormat);
      out.storageTexture.viewDimension =
          vge::webgpu::ToDawn(texture.mViewDimension);
    }
    if (entry.mExternalTexture.WasPassed()) {
      auto layout = std::make_unique<WGPUExternalTextureBindingLayout>();
      *layout = WGPU_EXTERNAL_TEXTURE_BINDING_LAYOUT_INIT;
      out.nextInChain = &layout->chain;
      externalTextureLayouts.push_back(std::move(layout));
    }
    if (entry.mAccelerationStructure.WasPassed()) {
      auto layout =
          std::make_unique<WGPUAccelerationStructureBindingLayout>();
      *layout = WGPU_ACCELERATION_STRUCTURE_BINDING_LAYOUT_INIT;
      out.nextInChain = &layout->chain;
      accelerationStructureLayouts.push_back(std::move(layout));
    }
    entries.push_back(out);
  }

  WGPUBindGroupLayoutDescriptor desc = WGPU_BIND_GROUP_LAYOUT_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.entryCount = entries.size();
  desc.entries = entries.data();

  RefPtr<BindGroupLayout> object = new BindGroupLayout(
      this, wgpuDeviceCreateBindGroupLayout(GetHandle<WGPUDevice>(), &desc));
  object->SetLabel(aDesc.mLabel);
  return object.forget();
}

already_AddRefed<PipelineLayout> Device::CreatePipelineLayout(
    const dom::GPUPipelineLayoutDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  std::vector<WGPUBindGroupLayout> layouts;
  layouts.reserve(aDesc.mBindGroupLayouts.Length());
  for (const auto& layout : aDesc.mBindGroupLayouts) {
    layouts.push_back(layout ? layout->GetHandle<WGPUBindGroupLayout>()
                             : nullptr);
  }

  WGPUPipelineLayoutDescriptor desc = WGPU_PIPELINE_LAYOUT_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.bindGroupLayoutCount = layouts.size();
  desc.bindGroupLayouts = layouts.data();

  RefPtr<PipelineLayout> object = new PipelineLayout(
      this, wgpuDeviceCreatePipelineLayout(GetHandle<WGPUDevice>(), &desc));
  object->SetLabel(aDesc.mLabel);
  return object.forget();
}

already_AddRefed<BindGroup> Device::CreateBindGroup(
    const dom::GPUBindGroupDescriptor& aDesc) {
  DawnString label(aDesc.mLabel);
  std::vector<WGPUBindGroupEntry> entries;
  std::vector<std::unique_ptr<WGPUExternalTextureBindingEntry>>
      externalTextureEntries;
  std::vector<std::unique_ptr<WGPUAccelerationStructureBindingEntry>>
      accelerationStructureEntries;
  nsTArray<RefPtr<TextureView>> implicitViews;
  CanvasContextArray canvasContexts;
  nsTArray<RefPtr<ExternalTexture>> externalTextures;
  entries.reserve(aDesc.mEntries.Length());

  for (const auto& entry : aDesc.mEntries) {
    WGPUBindGroupEntry out = WGPU_BIND_GROUP_ENTRY_INIT;
    out.binding = entry.mBinding;
    auto setView = [&](TextureView& aView) {
      out.textureView = aView.GetHandle<WGPUTextureView>();
      auto context = aView.GetTargetContext();
      if (context) {
        canvasContexts.AppendElement(context);
      }
    };
    const auto& resource = entry.mResource;
    if (resource.IsGPUBuffer()) {
      out.buffer = resource.GetAsGPUBuffer()->GetHandle<WGPUBuffer>();
      out.offset = 0;
      out.size = WGPU_WHOLE_SIZE;
    } else if (resource.IsGPUBufferBinding()) {
      const auto& binding = resource.GetAsGPUBufferBinding();
      out.buffer = binding.mBuffer->GetHandle<WGPUBuffer>();
      out.offset = binding.mOffset;
      out.size =
          binding.mSize.WasPassed() ? binding.mSize.Value() : WGPU_WHOLE_SIZE;
    } else if (resource.IsGPUTexture()) {
      const dom::GPUTextureViewDescriptor defaultDesc{};
      RefPtr<TextureView> view =
          resource.GetAsGPUTexture()->CreateView(defaultDesc);
      setView(*view);
      implicitViews.AppendElement(std::move(view));
    } else if (resource.IsGPUTextureView()) {
      setView(*resource.GetAsGPUTextureView());
    } else if (resource.IsGPUSampler()) {
      out.sampler = resource.GetAsGPUSampler()->GetHandle<WGPUSampler>();
    } else if (resource.IsGPUExternalTexture()) {
      const RefPtr<ExternalTexture> externalTexture =
          resource.GetAsGPUExternalTexture();
      auto chained = std::make_unique<WGPUExternalTextureBindingEntry>();
      *chained = WGPU_EXTERNAL_TEXTURE_BINDING_ENTRY_INIT;
      chained->externalTexture =
          externalTexture->GetHandle<WGPUExternalTexture>();
      out.nextInChain = &chained->chain;
      externalTextureEntries.push_back(std::move(chained));
      externalTextures.AppendElement(externalTexture);
    } else if (resource.IsGPUTlas()) {
      auto chained = std::make_unique<WGPUAccelerationStructureBindingEntry>();
      *chained = WGPU_ACCELERATION_STRUCTURE_BINDING_ENTRY_INIT;
      chained->tlas = resource.GetAsGPUTlas()->GetHandle<WGPUTlas>();
      out.nextInChain = &chained->chain;
      accelerationStructureEntries.push_back(std::move(chained));
    }
    entries.push_back(out);
  }

  WGPUBindGroupDescriptor desc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.layout = aDesc.mLayout->GetHandle<WGPUBindGroupLayout>();
  desc.entryCount = entries.size();
  desc.entries = entries.data();

  RefPtr<BindGroup> object = new BindGroup(
      this, wgpuDeviceCreateBindGroup(GetHandle<WGPUDevice>(), &desc),
      std::move(canvasContexts), std::move(externalTextures));
  object->SetLabel(aDesc.mLabel);
  return object.forget();
}

void reportCompilationMessagesToConsole(
    const RefPtr<ShaderModule>& aShaderModule,
    const nsTArray<WebGPUCompilationMessage>& aMessages) {
  auto* global = aShaderModule->GetParentObject();

  dom::AutoJSAPI api;
  if (!api.Init(global)) {
    return;
  }

  const auto& cx = api.cx();
  dom::GlobalObject globalObj(cx, global->GetGlobalJSObject());

  dom::Sequence<JS::Value> args;
  dom::SequenceRooter<JS::Value> msgArgsRooter(cx, &args);
  auto SetSingleStrAsArgs =
      [&](const nsString& message, dom::Sequence<JS::Value>* args)
          MOZ_CAN_RUN_SCRIPT {
            args->Clear();
            JS::Rooted<JSString*> jsStr(
                cx, JS_NewUCStringCopyN(cx, message.Data(), message.Length()));
            if (!jsStr) {
              return;
            }
            JS::Rooted<JS::Value> val(cx, JS::StringValue(jsStr));
            if (!args->AppendElement(val, fallible)) {
              return;
            }
          };

  nsString label;
  aShaderModule->GetLabel(label);
  auto appendNiceLabelIfPresent = [&label](nsString* buf) MOZ_CAN_RUN_SCRIPT {
    if (!label.IsEmpty()) {
      buf->AppendLiteral(u" \"");
      buf->Append(label);
      buf->AppendLiteral(u"\"");
    }
  };

  auto highestSeveritySeen = WebGPUCompilationMessageType::Info;
  uint64_t errorCount = 0;
  uint64_t warningCount = 0;
  uint64_t infoCount = 0;
  for (const auto& message : aMessages) {
    bool higherThanSeen =
        static_cast<std::underlying_type_t<WebGPUCompilationMessageType>>(
            message.messageType) <
        static_cast<std::underlying_type_t<WebGPUCompilationMessageType>>(
            highestSeveritySeen);
    if (higherThanSeen) {
      highestSeveritySeen = message.messageType;
    }
    switch (message.messageType) {
      case WebGPUCompilationMessageType::Error:
        errorCount += 1;
        break;
      case WebGPUCompilationMessageType::Warning:
        warningCount += 1;
        break;
      case WebGPUCompilationMessageType::Info:
        infoCount += 1;
        break;
    }
  }
  switch (highestSeveritySeen) {
    case WebGPUCompilationMessageType::Info:
      break;
    case WebGPUCompilationMessageType::Warning: {
      nsString msg(
          u"Encountered one or more warnings while creating shader module");
      appendNiceLabelIfPresent(&msg);
      SetSingleStrAsArgs(msg, &args);
      dom::Console::Warn(globalObj, args);
      break;
    }
    case WebGPUCompilationMessageType::Error: {
      nsString msg(
          u"Encountered one or more errors while creating shader module");
      appendNiceLabelIfPresent(&msg);
      SetSingleStrAsArgs(msg, &args);
      dom::Console::Error(globalObj, args);
      break;
    }
  }

  nsString header;
  header.AppendLiteral(u"WebGPU compilation info for shader module");
  appendNiceLabelIfPresent(&header);
  header.AppendLiteral(u" (");
  header.AppendInt(errorCount);
  header.AppendLiteral(u" error(s), ");
  header.AppendInt(warningCount);
  header.AppendLiteral(u" warning(s), ");
  header.AppendInt(infoCount);
  header.AppendLiteral(u" info)");
  SetSingleStrAsArgs(header, &args);
  dom::Console::GroupCollapsed(globalObj, args);

  for (const auto& message : aMessages) {
    SetSingleStrAsArgs(message.message, &args);
    switch (message.messageType) {
      case WebGPUCompilationMessageType::Error:
        dom::Console::Error(globalObj, args);
        break;
      case WebGPUCompilationMessageType::Warning:
        dom::Console::Warn(globalObj, args);
        break;
      case WebGPUCompilationMessageType::Info:
        dom::Console::Info(globalObj, args);
        break;
    }
  }
  dom::Console::GroupEnd(globalObj);
}

already_AddRefed<ShaderModule> Device::CreateShaderModule(
    const dom::GPUShaderModuleDescriptor& aDesc, ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  DawnString label(aDesc.mLabel);
  nsAutoCString patchedCode;
  const char* codePtr = aDesc.mCode.get();
  size_t codeLen = aDesc.mCode.Length();
  if (aDesc.mCode.Find("derivative_uniformity") == kNotFound) {
    patchedCode.AssignLiteral("diagnostic(off, derivative_uniformity);\n");
    patchedCode.Append(aDesc.mCode);
    codePtr = patchedCode.get();
    codeLen = patchedCode.Length();
  }
  WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
  wgsl.code = vge::webgpu::ToStringView(codePtr, codeLen);
  WGPUShaderModuleDescriptor desc = WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
  desc.nextInChain = &wgsl.chain;
  desc.label = label.Get();

  WGPUShaderModule handle =
      wgpuDeviceCreateShaderModule(GetHandle<WGPUDevice>(), &desc);
  RefPtr<ShaderModule> shaderModule = new ShaderModule(this, handle, promise);
  shaderModule->SetLabel(aDesc.mLabel);

  RefPtr<Device> self = this;
  wgpuShaderModuleGetCompilationInfo(
      handle,
      vge::webgpu::OnceCallback<WGPUCompilationInfoCallbackInfo>(
          [promise, self, shaderModule](WGPUCompilationInfoRequestStatus,
                                        WGPUCompilationInfo const* aInfo) {
            nsTArray<WebGPUCompilationMessage> messages;
            const size_t count = aInfo ? aInfo->messageCount : 0;
            for (size_t i = 0; i < count; ++i) {
              const WGPUCompilationMessage& message = aInfo->messages[i];
              const WGPUDawnCompilationMessageUtf16* utf16 = nullptr;
              for (const WGPUChainedStruct* chain = message.nextInChain;
                   chain; chain = chain->next) {
                if (chain->sType == WGPUSType_DawnCompilationMessageUtf16) {
                  utf16 = reinterpret_cast<
                      const WGPUDawnCompilationMessageUtf16*>(chain);
                }
              }
              WebGPUCompilationMessage msg;
              msg.message = ToString(message.message);
              msg.lineNum = message.lineNum;
              msg.linePos = utf16 ? utf16->linePos : message.linePos;
              msg.offset = utf16 ? utf16->offset : message.offset;
              msg.length = utf16 ? utf16->length : message.length;
              switch (message.type) {
                case WGPUCompilationMessageType_Warning:
                  msg.messageType = WebGPUCompilationMessageType::Warning;
                  break;
                case WGPUCompilationMessageType_Info:
                  msg.messageType = WebGPUCompilationMessageType::Info;
                  break;
                default:
                  msg.messageType = WebGPUCompilationMessageType::Error;
                  break;
              }
              messages.AppendElement(std::move(msg));
            }
            if (!messages.IsEmpty()) {
              reportCompilationMessagesToConsole(shaderModule,
                                                 std::cref(messages));
            }
            RefPtr<CompilationInfo> info = new CompilationInfo(self);
            info->SetMessages(messages);
            promise::MaybeResolve(RefPtr(promise), std::move(info));
          }));
  GetChild()->ScheduleDawnFlush();

  return shaderModule.forget();
}

already_AddRefed<ComputePipeline> Device::CreateComputePipeline(
    const dom::GPUComputePipelineDescriptor& aDesc) {
  ComputePipelineDescriptor desc(aDesc);
  RefPtr<ComputePipeline> object = new ComputePipeline(
      this,
      wgpuDeviceCreateComputePipeline(GetHandle<WGPUDevice>(), desc.Get()));
  object->SetLabel(aDesc.mLabel);
  return object.forget();
}

already_AddRefed<RenderPipeline> Device::CreateRenderPipeline(
    const dom::GPURenderPipelineDescriptor& aDesc) {
  RenderPipelineDescriptor desc(aDesc);
  RefPtr<RenderPipeline> object = new RenderPipeline(
      this,
      wgpuDeviceCreateRenderPipeline(GetHandle<WGPUDevice>(), desc.Get()));
  object->SetLabel(aDesc.mLabel);
  return object.forget();
}

already_AddRefed<dom::Promise> Device::CreateComputePipelineAsync(
    const dom::GPUComputePipelineDescriptor& aDesc, ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  ComputePipelineDescriptor desc(aDesc);
  RefPtr<Device> self = this;
  wgpuDeviceCreateComputePipelineAsync(
      GetHandle<WGPUDevice>(), desc.Get(),
      vge::webgpu::OnceCallback<WGPUCreateComputePipelineAsyncCallbackInfo>(
          [promise, self, label = nsString(aDesc.mLabel)](
              WGPUCreatePipelineAsyncStatus aStatus,
              WGPUComputePipeline aPipeline, WGPUStringView aMessage) {
            if (aStatus == WGPUCreatePipelineAsyncStatus_Success ||
                aStatus == WGPUCreatePipelineAsyncStatus_CallbackCancelled) {
              RefPtr<ComputePipeline> object =
                  new ComputePipeline(self, aPipeline);
              object->SetLabel(label);
              promise::MaybeResolve(RefPtr(promise), std::move(object));
              return;
            }
            if (aPipeline) {
              wgpuComputePipelineRelease(aPipeline);
            }
            promise::MaybeRejectWithPipelineError(
                RefPtr(promise), MakePipelineError(aStatus, aMessage));
          }));
  GetChild()->ScheduleDawnFlush();
  return promise.forget();
}

already_AddRefed<dom::Promise> Device::CreateRenderPipelineAsync(
    const dom::GPURenderPipelineDescriptor& aDesc, ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  RenderPipelineDescriptor desc(aDesc);
  RefPtr<Device> self = this;
  wgpuDeviceCreateRenderPipelineAsync(
      GetHandle<WGPUDevice>(), desc.Get(),
      vge::webgpu::OnceCallback<WGPUCreateRenderPipelineAsyncCallbackInfo>(
          [promise, self, label = nsString(aDesc.mLabel)](
              WGPUCreatePipelineAsyncStatus aStatus,
              WGPURenderPipeline aPipeline, WGPUStringView aMessage) {
            if (aStatus == WGPUCreatePipelineAsyncStatus_Success ||
                aStatus == WGPUCreatePipelineAsyncStatus_CallbackCancelled) {
              RefPtr<RenderPipeline> object =
                  new RenderPipeline(self, aPipeline);
              object->SetLabel(label);
              promise::MaybeResolve(RefPtr(promise), std::move(object));
              return;
            }
            if (aPipeline) {
              wgpuRenderPipelineRelease(aPipeline);
            }
            promise::MaybeRejectWithPipelineError(
                RefPtr(promise), MakePipelineError(aStatus, aMessage));
          }));
  GetChild()->ScheduleDawnFlush();
  return promise.forget();
}

bool Device::CheckNewWarning(const nsACString& aMessage) {
  return mKnownWarnings.EnsureInserted(aMessage);
}

void Device::Destroy() {
  UntrackDeviceWebGPUWindow(this);
  if (mDestroyed) {
    return;
  }
  mDestroyed = true;
  if (GetRelevantGlobal()) {
    dom::AutoJSAPI jsapi;
    if (jsapi.Init(GetRelevantGlobal())) {
      IgnoredErrorResult rv;
      for (const auto& buffer : mTrackedBuffers) {
        buffer->Unmap(jsapi.cx(), rv);
      }
    }
  }
  mTrackedBuffers.Clear();

  if (WGPUDevice handle = GetHandle<WGPUDevice>()) {
    wgpuDeviceDestroy(handle);
    if (WebGPUChild* child = GetChild(); child && child->CanSend()) {
      child->DawnFlush();
    }
  }
}

void Device::PushErrorScope(const dom::GPUErrorFilter& aFilter) {
  wgpuDevicePushErrorScope(GetHandle<WGPUDevice>(),
                           vge::webgpu::ToDawn(aFilter));
}

already_AddRefed<dom::Promise> Device::PopErrorScope(ErrorResult& aRv) {
  RefPtr<dom::Promise> promise = dom::Promise::Create(GetParentObject(), aRv);
  if (NS_WARN_IF(aRv.Failed())) {
    return nullptr;
  }

  RefPtr<Device> self = this;
  wgpuDevicePopErrorScope(
      GetHandle<WGPUDevice>(),
      vge::webgpu::OnceCallback<WGPUPopErrorScopeCallbackInfo>(
          [promise, self](WGPUPopErrorScopeStatus aStatus, WGPUErrorType aType,
                          WGPUStringView aMessage) {
            if (aStatus == WGPUPopErrorScopeStatus_CallbackCancelled) {
              promise::MaybeResolveWithNull(RefPtr(promise));
              return;
            }
            nsCString message = ToCString(aMessage);
            if (aStatus == WGPUPopErrorScopeStatus_Error) {
              promise::MaybeRejectWithOperationError(RefPtr(promise),
                                                     std::move(message));
              return;
            }
            RefPtr<Error> error;
            switch (aType) {
              case WGPUErrorType_Validation:
                error = new ValidationError(self->GetParentObject(), message);
                break;
              case WGPUErrorType_OutOfMemory:
                error = new OutOfMemoryError(self->GetParentObject(), message);
                break;
              case WGPUErrorType_Internal:
              case WGPUErrorType_Unknown:
                error = new InternalError(self->GetParentObject(), message);
                break;
              default:
                promise::MaybeResolveWithNull(RefPtr(promise));
                return;
            }
            promise::MaybeResolve(RefPtr(promise), std::move(error));
          }));
  GetChild()->ScheduleDawnFlush();

  return promise.forget();
}

}  // namespace mozilla::webgpu
