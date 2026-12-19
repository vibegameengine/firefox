/* This Source Code Form is subject to the terms of the Mozilla Public
 * License, v. 2.0. If a copy of the MPL was not distributed with this
 * file, You can obtain one at http://mozilla.org/MPL/2.0/. */

#include "ExternalTexture.h"

#include <atomic>
#include <cmath>
#include <vector>

#include "Colorspaces.h"
#include "Device.h"
#include "ImageContainer.h"
#include "Utility.h"
#include "dawn/dawn_proc_table.h"
#include "dawn/webgpu.h"
#include "mozilla/Assertions.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/ScopeExit.h"
#include "mozilla/StaticPrefs_gfx.h"
#include "mozilla/dom/HTMLVideoElement.h"
#include "mozilla/dom/VideoFrame.h"
#include "mozilla/dom/WebGPUBinding.h"
#include "mozilla/gfx/2D.h"
#include "mozilla/gfx/Logging.h"
#include "mozilla/gfx/Types.h"
#include "mozilla/layers/CompositeProcessFencesHolderMap.h"
#include "mozilla/layers/ImageDataSerializer.h"
#include "mozilla/layers/LayersSurfaces.h"
#include "mozilla/layers/TextureHost.h"
#include "mozilla/layers/VideoBridgeParent.h"
#include "mozilla/webgpu/WebGPUChild.h"
#include "mozilla/webgpu/WebGPUParent.h"
#include "nsLayoutUtils.h"
#include "vge/webgpu/VgeDawnWire.h"

#ifdef XP_WIN
#  include "mozilla/layers/FenceD3D11.h"
#  include "mozilla/layers/GpuProcessD3D11TextureMap.h"
#  include "mozilla/layers/TextureD3D11.h"
#endif

namespace mozilla::webgpu {

namespace {

const DawnProcTable& Procs() { return vge::webgpu::DawnServer::Procs(); }

std::atomic<uint64_t> sNextSourceId{1};

color::ColorspaceDesc SourceColorspace(gfx::YUVRangedColorSpace aColorSpace,
                                       bool aRgbConverted) {
  const bool rec709GammaAsSrgb =
      StaticPrefs::gfx_color_management_rec709_gamma_as_srgb();
  const bool rec2020GammaAsRec709 =
      StaticPrefs::gfx_color_management_rec2020_gamma_as_rec709();
  const auto rec709Tf = rec709GammaAsSrgb
                            ? color::TransferFunctionDesc::Srgb()
                            : color::TransferFunctionDesc::Rec709();
  const auto rec2020Tf = rec2020GammaAsRec709 && rec709GammaAsSrgb
                             ? color::TransferFunctionDesc::Srgb()
                             : (rec2020GammaAsRec709
                                    ? color::TransferFunctionDesc::Rec709()
                                    : color::TransferFunctionDesc::Rec2020_12bit());

  color::ColorspaceDesc desc;
  color::YuvLumaCoeffs coeffs = color::YuvLumaCoeffs::Gbr();
  color::YcbcrDesc ycbcr = color::YcbcrDesc::Full8();
  switch (aColorSpace) {
    case gfx::YUVRangedColorSpace::BT601_Narrow:
    case gfx::YUVRangedColorSpace::BT601_Full:
      desc.chrom = color::Chromaticities::Rec601_525_Ntsc();
      desc.tf = rec709Tf;
      coeffs = color::YuvLumaCoeffs::Rec601();
      break;
    case gfx::YUVRangedColorSpace::BT709_Narrow:
    case gfx::YUVRangedColorSpace::BT709_Full:
      desc.chrom = color::Chromaticities::Rec709();
      desc.tf = rec709Tf;
      coeffs = color::YuvLumaCoeffs::Rec709();
      break;
    case gfx::YUVRangedColorSpace::BT2020_Narrow:
    case gfx::YUVRangedColorSpace::BT2020_Full:
      desc.chrom = color::Chromaticities::Rec2020();
      desc.tf = rec2020Tf;
      coeffs = color::YuvLumaCoeffs::Rec2020();
      break;
    case gfx::YUVRangedColorSpace::BT2100_HLG_Narrow:
    case gfx::YUVRangedColorSpace::BT2100_HLG_Full:
      desc.chrom = color::Chromaticities::Rec2020();
      desc.tf = color::TransferFunctionDesc::Rec2100_HLG();
      coeffs = color::YuvLumaCoeffs::Rec2020();
      break;
    case gfx::YUVRangedColorSpace::BT2100_PQ_Narrow:
    case gfx::YUVRangedColorSpace::BT2100_PQ_Full:
      desc.chrom = color::Chromaticities::Rec2020();
      desc.tf = color::TransferFunctionDesc::Rec2100_PQ();
      coeffs = color::YuvLumaCoeffs::Rec2020();
      break;
    case gfx::YUVRangedColorSpace::GbrIdentity:
      desc.chrom = color::Chromaticities::Rec709();
      desc.tf = color::TransferFunctionDesc::Rec709();
      break;
  }
  switch (aColorSpace) {
    case gfx::YUVRangedColorSpace::BT601_Narrow:
    case gfx::YUVRangedColorSpace::BT709_Narrow:
    case gfx::YUVRangedColorSpace::BT2020_Narrow:
    case gfx::YUVRangedColorSpace::BT2100_HLG_Narrow:
    case gfx::YUVRangedColorSpace::BT2100_PQ_Narrow:
      ycbcr = color::YcbcrDesc::Narrow8();
      break;
    default:
      break;
  }
  if (!aRgbConverted) {
    desc.yuv = color::YuvDesc{.yCoeffs = coeffs, .ycbcr = ycbcr};
  }
  return desc;
}

std::array<float, 7> DecodeParameters(
    const std::optional<color::TransferFunctionDesc>& aTf) {
  if (!aTf) {
    return {1, 1, 0, 0, 0, 0, 0};
  }
  switch (aTf->tfType) {
    case color::TransferFunctionDescType::HLG:
      return {-1, aTf->a, aTf->b, aTf->g, 0.5f, 3.0f, 12.0f};
    case color::TransferFunctionDescType::PQ:
      return {-2,       0.1593017578125f, 78.84375f, 0.8359375f,
              18.8515625f, 18.6875f,      0};
    case color::TransferFunctionDescType::PiecewiseGamma:
      break;
  }
  return {aTf->g, 1.0f / aTf->a, (aTf->a - 1.0f) / aTf->a, 1.0f / aTf->k,
          aTf->k * aTf->b, 0, 0};
}

std::array<float, 7> EncodeParameters(
    const std::optional<color::TransferFunctionDesc>& aTf) {
  if (!aTf || aTf->tfType != color::TransferFunctionDescType::PiecewiseGamma) {
    return {1, 1, 0, 0, 0, 0, 0};
  }
  return {1.0f / aTf->g, std::pow(aTf->a, aTf->g), 0, aTf->k, aTf->b,
          -(aTf->a - 1.0f), 0};
}

WGPUExternalTextureRotation ToDawnRotation(uint32_t aDegrees) {
  switch (aDegrees) {
    case 90:
      return WGPUExternalTextureRotation_Rotate90Degrees;
    case 180:
      return WGPUExternalTextureRotation_Rotate180Degrees;
    case 270:
      return WGPUExternalTextureRotation_Rotate270Degrees;
    default:
      return WGPUExternalTextureRotation_Rotate0Degrees;
  }
}

}

NS_IMPL_CYCLE_COLLECTION_WRAPPERCACHE_WEAK_PTR(ExternalTexture, mParent)
GPU_IMPL_JS_WRAP(ExternalTexture)

ExternalTexture::ExternalTexture(Device* const aParent,
                                 WGPUExternalTexture aHandle,
                                 RefPtr<ExternalTextureSourceClient> aSource)
    : ObjectBase(aParent->GetChild(), aHandle, wgpuExternalTextureRelease),
      ChildOf(aParent),
      mSource(std::move(aSource)) {}

ExternalTexture::~ExternalTexture() = default;

already_AddRefed<ExternalTexture> ExternalTexture::Create(
    Device* const aParent, const nsString& aLabel,
    const RefPtr<ExternalTextureSourceClient>& aSource,
    dom::PredefinedColorSpace aColorSpace) {
  WGPUExternalTexture handle = nullptr;
  if (aSource) {
    handle = aSource->CreateExternalTexture(aParent, aLabel, aColorSpace);
  } else {
    DawnString label(aLabel);
    WGPUExternalTextureDescriptor desc = WGPU_EXTERNAL_TEXTURE_DESCRIPTOR_INIT;
    desc.label = label.Get();
    handle = wgpuDeviceCreateExternalTexture(
        aParent->GetHandle<WGPUDevice>(), &desc);
  }
  RefPtr<ExternalTexture> externalTexture =
      new ExternalTexture(aParent, handle, aSource);
  externalTexture->SetLabel(aLabel);
  return externalTexture.forget();
}

void ExternalTexture::Expire() {
  mIsExpired = true;
  MaybeDestroy();
}

void ExternalTexture::Unexpire() {
  MOZ_ASSERT(!mIsDestroyed);
  mIsExpired = false;
}

void ExternalTexture::OnSubmit(uint64_t aSubmissionIndex) {
  mLastSubmittedIndex = aSubmissionIndex;
}

void ExternalTexture::OnSubmittedWorkDone(uint64_t aSubmissionIndex) {
  mLastSubmittedWorkDoneIndex = aSubmissionIndex;
  MaybeDestroy();
}

void ExternalTexture::MaybeDestroy() {
  if (!mIsDestroyed && mIsExpired &&
      mLastSubmittedWorkDoneIndex >= mLastSubmittedIndex) {
    mIsDestroyed = true;
    mSource = nullptr;
    wgpuExternalTextureDestroy(GetHandle<WGPUExternalTexture>());
    GetChild()->ScheduleDawnFlush();
  }
}

RefPtr<ExternalTexture> ExternalTextureCache::GetOrCreate(
    Device* aDevice, const dom::GPUExternalTextureDescriptor& aDesc,
    ErrorResult& aRv) {
  const RefPtr<ExternalTextureSourceClient> source =
      GetOrCreateSource(aDevice, aDesc.mSource, aRv);
  if (aRv.Failed()) {
    return nullptr;
  }
  if (source) {
    return source->GetOrCreateExternalTexture(aDevice, aDesc);
  }
  return ExternalTexture::Create(aDevice, aDesc.mLabel, nullptr,
                                 aDesc.mColorSpace);
}

RefPtr<ExternalTextureSourceClient> ExternalTextureCache::GetOrCreateSource(
    Device* aDevice, const dom::OwningHTMLVideoElementOrVideoFrame& aSource,
    ErrorResult& aRv) {
  RefPtr<layers::Image> image;
  switch (aSource.GetType()) {
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eHTMLVideoElement:
      image = aSource.GetAsHTMLVideoElement()->GetCurrentImage();
      break;
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eVideoFrame:
      image = aSource.GetAsVideoFrame()->GetImage();
      break;
  }

  typename decltype(mSources)::AddPtr p;
  if (image) {
    p = mSources.lookupForAdd(image->GetSerial());
    if (p) {
      const RefPtr<ExternalTextureSourceClient> source = p->value();
      MOZ_ASSERT(source->mImage == image);
      return source;
    }
  }

  const RefPtr<ExternalTextureSourceClient> source =
      ExternalTextureSourceClient::Create(aDevice, this, aSource, aRv);
  if (source) {
    (void)mSources.add(p, source->mImage->GetSerial(), source);
  }
  return source;
}

void ExternalTextureCache::RemoveSource(
    const ExternalTextureSourceClient* aSource) {
  mSources.remove(aSource->mImage->GetSerial());
}

ExternalTextureSourceClient::ExternalTextureSourceClient(
    WebGPUChild* aChild, uint64_t aSourceId, ExternalTextureCache* aCache,
    const RefPtr<layers::Image>& aImage,
    const ExternalTextureSourceLayout& aLayout,
    const ExternalTextureGeometry& aGeometry, WGPUTexture aTexture,
    const std::array<WGPUTextureView, 2>& aViews)
    : mImage(aImage),
      mChild(aChild),
      mSourceId(aSourceId),
      mCache(aCache),
      mLayout(aLayout),
      mGeometry(aGeometry),
      mTexture(aTexture),
      mViews(aViews) {}

ExternalTextureSourceClient::~ExternalTextureSourceClient() {
  if (mCache) {
    mCache->RemoveSource(this);
  }
  for (WGPUTextureView view : mViews) {
    if (view) {
      wgpuTextureViewRelease(view);
    }
  }
  wgpuTextureDestroy(mTexture);
  wgpuTextureRelease(mTexture);
  if (mChild->CanSend()) {
    mChild->DawnFlush();
    mChild->SendDestroyExternalTextureSource(mSourceId);
  }
}

already_AddRefed<ExternalTextureSourceClient>
ExternalTextureSourceClient::Create(
    Device* aDevice, ExternalTextureCache* aCache,
    const dom::OwningHTMLVideoElementOrVideoFrame& aSource, ErrorResult& aRv) {
  const uint32_t flags = nsLayoutUtils::SFE_ALLOW_UNCROPPED_UNSCALED;
  SurfaceFromElementResult sfeResult;
  VideoRotation rotation = VideoRotation::kDegree_0;
  switch (aSource.GetType()) {
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eHTMLVideoElement: {
      const auto& videoElement = aSource.GetAsHTMLVideoElement();
      sfeResult = nsLayoutUtils::SurfaceFromElement(videoElement.get(), flags);
      rotation = videoElement->RotationDegrees();
    } break;
    case dom::OwningHTMLVideoElementOrVideoFrame::Type::eVideoFrame: {
      const auto& videoFrame = aSource.GetAsVideoFrame();
      sfeResult = nsLayoutUtils::SurfaceFromVideoFrame(videoFrame.get(), flags);
    } break;
  }

  if (!sfeResult.mCORSUsed) {
    const nsIGlobalObject* const global = aDevice->GetRelevantGlobal();
    nsIPrincipal* const dstPrincipal =
        global ? global->PrincipalOrNull() : nullptr;
    if (!sfeResult.mPrincipal || !dstPrincipal ||
        !dstPrincipal->Subsumes(sfeResult.mPrincipal)) {
      aRv.ThrowSecurityError("Cross-origin elements require CORS!");
      return nullptr;
    }
  }
  if (sfeResult.mIsWriteOnly) {
    aRv.ThrowSecurityError("Write only source data not supported!");
    return nullptr;
  }

  const RefPtr<WebGPUChild> child = aDevice->GetChild();
  const RefPtr<layers::Image> image = sfeResult.mLayersImage;
  if (!image) {
    aDevice->InjectValidationError("Video source's usability is bad");
    return nullptr;
  }

  layers::SurfaceDescriptor sd;
  const nsresult rv = image->BuildSurfaceDescriptorGPUVideoOrBuffer(
      sd, layers::Image::BuildSdbFlags::Default, Nothing(),
      [&](uint32_t aBufferSize) {
        ipc::Shmem buffer;
        if (!child->AllocShmem(aBufferSize, &buffer)) {
          return layers::MemoryOrShmem();
        }
        return layers::MemoryOrShmem(std::move(buffer));
      },
      [&](layers::MemoryOrShmem&& aBuffer) {
        child->DeallocShmem(aBuffer.get_Shmem());
      });
  if (NS_FAILED(rv)) {
    gfxCriticalErrorOnce() << "BuildSurfaceDescriptorGPUVideoOrBuffer failed";
    return nullptr;
  }

  WGPUDevice device = aDevice->GetHandle<WGPUDevice>();
  const uint64_t sourceId = sNextSourceId++;
  child->DawnFlush();
  ExternalTextureSourceLayout layout;
  if (!child->SendPrepareExternalTextureSource(
          sourceId, child->DeviceHandle(device), sd, &layout) ||
      !layout.mValid) {
    return nullptr;
  }

  WGPUTextureDescriptor textureDesc = WGPU_TEXTURE_DESCRIPTOR_INIT;
  textureDesc.usage = WGPUTextureUsage_TextureBinding;
  textureDesc.dimension = WGPUTextureDimension_2D;
  textureDesc.size = {static_cast<uint32_t>(layout.mTextureSize.width),
                      static_cast<uint32_t>(layout.mTextureSize.height), 1};
  textureDesc.format = static_cast<WGPUTextureFormat>(layout.mTextureFormat);
  textureDesc.mipLevelCount = 1;
  textureDesc.sampleCount = 1;

  WireHandle handle;
  WGPUTexture texture = child->ReserveTexture(device, textureDesc, &handle);
  if (!texture) {
    child->SendDestroyExternalTextureSource(sourceId);
    return nullptr;
  }
  child->DawnFlush();
  child->SendInjectExternalTextureSource(sourceId, handle);

  std::array<WGPUTextureView, 2> views = {nullptr, nullptr};
  for (uint32_t i = 0; i < layout.mPlaneCount && i < 2; ++i) {
    WGPUTextureViewDescriptor viewDesc = WGPU_TEXTURE_VIEW_DESCRIPTOR_INIT;
    viewDesc.format = static_cast<WGPUTextureFormat>(layout.mViewFormats[i]);
    viewDesc.dimension = WGPUTextureViewDimension_2D;
    viewDesc.aspect = static_cast<WGPUTextureAspect>(layout.mViewAspects[i]);
    views[i] = wgpuTextureCreateView(texture, &viewDesc);
  }

  ExternalTextureGeometry geometry;
  geometry.mCodedSize = sfeResult.mSize;
  geometry.mCropRect =
      sfeResult.mCropRect.valueOr(gfx::IntRect({}, sfeResult.mSize));
  geometry.mIntrinsicSize = sfeResult.mIntrinsicSize;
  switch (rotation) {
    case VideoRotation::kDegree_0:
      geometry.mRotation = 0;
      break;
    case VideoRotation::kDegree_90:
      geometry.mRotation = 90;
      break;
    case VideoRotation::kDegree_180:
      geometry.mRotation = 180;
      break;
    case VideoRotation::kDegree_270:
      geometry.mRotation = 270;
      break;
  }

  RefPtr<ExternalTextureSourceClient> source = new ExternalTextureSourceClient(
      child, sourceId, aCache, image, layout, geometry, texture, views);
  return source.forget();
}

WGPUExternalTexture ExternalTextureSourceClient::CreateExternalTexture(
    Device* aDevice, const nsString& aLabel,
    dom::PredefinedColorSpace aColorSpace) const {
  DawnString label(aLabel);
  WGPUExternalTextureDescriptor desc = WGPU_EXTERNAL_TEXTURE_DESCRIPTOR_INIT;
  desc.label = label.Get();
  desc.plane0 = mViews[0];
  desc.plane1 = mLayout.mPlaneCount > 1 ? mViews[1] : nullptr;

  if (mLayout.mTextureSize == mGeometry.mCodedSize) {
    desc.cropOrigin = {static_cast<uint32_t>(mGeometry.mCropRect.x),
                       static_cast<uint32_t>(mGeometry.mCropRect.y)};
    desc.cropSize = {static_cast<uint32_t>(mGeometry.mCropRect.width),
                     static_cast<uint32_t>(mGeometry.mCropRect.height)};
  } else {
    desc.cropOrigin = {0, 0};
    desc.cropSize = {static_cast<uint32_t>(mLayout.mTextureSize.width),
                     static_cast<uint32_t>(mLayout.mTextureSize.height)};
  }

  gfx::IntSize apparent = mGeometry.mIntrinsicSize;
  if (mGeometry.mRotation == 90 || mGeometry.mRotation == 270) {
    std::swap(apparent.width, apparent.height);
  }
  desc.apparentSize = {static_cast<uint32_t>(apparent.width),
                       static_cast<uint32_t>(apparent.height)};
  desc.rotation = ToDawnRotation(mGeometry.mRotation);

  color::ColorspaceDesc dst;
  switch (aColorSpace) {
    case dom::PredefinedColorSpace::Srgb:
      dst = {.chrom = color::Chromaticities::Srgb(),
             .tf = color::TransferFunctionDesc::Srgb()};
      break;
    case dom::PredefinedColorSpace::Display_p3:
      dst = {.chrom = color::Chromaticities::DisplayP3(),
             .tf = color::TransferFunctionDesc::DisplayP3()};
      break;
  }
  const auto transform = color::ColorspaceTransform::Create(
      SourceColorspace(mLayout.mColorSpace, mLayout.mRgbConverted), dst);

  std::array<float, 12> yuv;
  for (int row = 0; row < 3; ++row) {
    for (int col = 0; col < 4; ++col) {
      yuv[row * 4 + col] = transform.srcRgbTfFromSrc.at(col, row);
    }
  }
  if (desc.plane1) {
    desc.yuvToRgbConversionMatrix = yuv.data();
  }

  std::array<float, 9> gamut;
  for (int col = 0; col < 3; ++col) {
    for (int row = 0; row < 3; ++row) {
      gamut[col * 3 + row] = transform.dstRgbLinFromSrcRgbLin.at(col, row);
    }
  }
  desc.gamutConversionMatrix = gamut.data();

  const std::array<float, 7> src = DecodeParameters(transform.srcTf);
  const std::array<float, 7> dstTf = EncodeParameters(transform.dstTf);
  desc.srcTransferFunctionParameters = src.data();
  desc.dstTransferFunctionParameters = dstTf.data();

  return wgpuDeviceCreateExternalTexture(aDevice->GetHandle<WGPUDevice>(),
                                         &desc);
}

RefPtr<ExternalTexture> ExternalTextureSourceClient::GetOrCreateExternalTexture(
    Device* aDevice, const dom::GPUExternalTextureDescriptor& aDesc) {
  auto p = mExternalTextures.lookupForAdd(aDesc.mColorSpace);
  if (p) {
    if (auto* const externalTexture = p->value().get()) {
      if (!externalTexture->IsDestroyed()) {
        externalTexture->Unexpire();
        return externalTexture;
      }
    }
  }

  const RefPtr<ExternalTexture> externalTexture =
      ExternalTexture::Create(aDevice, aDesc.mLabel, this, aDesc.mColorSpace);
  if (externalTexture) {
    if (p) {
      p->value() = externalTexture;
    } else {
      (void)mExternalTextures.add(p, aDesc.mColorSpace, externalTexture);
    }
  }
  return externalTexture;
}

struct ExternalTextureSourceHostMap::Host {
  WGPUDevice mDevice = nullptr;
  WireHandle mDeviceHandle;
  WGPUTexture mTexture = nullptr;
  WGPUSharedTextureMemory mMemory = nullptr;

  ~Host() {
    const DawnProcTable& procs = Procs();
    if (mMemory && mTexture) {
      WGPUSharedTextureMemoryEndAccessState state =
          WGPU_SHARED_TEXTURE_MEMORY_END_ACCESS_STATE_INIT;
      procs.sharedTextureMemoryEndAccess(mMemory, mTexture, &state);
      procs.sharedTextureMemoryEndAccessStateFreeMembers(state);
    }
    if (mTexture) {
      procs.textureRelease(mTexture);
    }
    if (mMemory) {
      procs.sharedTextureMemoryRelease(mMemory);
    }
    if (mDevice) {
      procs.deviceRelease(mDevice);
    }
  }
};

struct ExternalTextureSourceHostMap::Converter {
  WGPUDevice mDevice = nullptr;
  WGPURenderPipeline mPipeline = nullptr;
  WGPUSampler mSampler = nullptr;

  ~Converter() {
    const DawnProcTable& procs = Procs();
    if (mPipeline) {
      procs.renderPipelineRelease(mPipeline);
    }
    if (mSampler) {
      procs.samplerRelease(mSampler);
    }
  }
};

namespace {

constexpr const char* kYCbCrShader = R"(
@group(0) @binding(0) var yPlane : texture_2d<f32>;
@group(0) @binding(1) var cbPlane : texture_2d<f32>;
@group(0) @binding(2) var crPlane : texture_2d<f32>;
@group(0) @binding(3) var planeSampler : sampler;
@group(0) @binding(4) var<uniform> rgbFromYcbcr : mat4x4f;

struct VertexOut {
  @builtin(position) position : vec4f,
  @location(0) uv : vec2f,
};

@vertex
fn vs(@builtin(vertex_index) index : u32) -> VertexOut {
  let uv = vec2f(f32((index << 1u) & 2u), f32(index & 2u));
  var out : VertexOut;
  out.position = vec4f(uv * vec2f(2.0, -2.0) + vec2f(-1.0, 1.0), 0.0, 1.0);
  out.uv = uv;
  return out;
}

@fragment
fn fs(in : VertexOut) -> @location(0) vec4f {
  let ycbcr = vec4f(textureSampleLevel(yPlane, planeSampler, in.uv, 0.0).r,
                    textureSampleLevel(cbPlane, planeSampler, in.uv, 0.0).r,
                    textureSampleLevel(crPlane, planeSampler, in.uv, 0.0).r,
                    1.0);
  return vec4f((rgbFromYcbcr * ycbcr).rgb, 1.0);
}
)";

WGPUStringView View(const char* aText) {
  WGPUStringView view = WGPU_STRING_VIEW_INIT;
  view.data = aText;
  view.length = strlen(aText);
  return view;
}

bool BeginAccessWithFence(WGPUDevice aDevice, WGPUSharedTextureMemory aMemory,
                          WGPUTexture aTexture,
                          const Maybe<layers::CompositeProcessFencesHolderId>&
                              aFenceId) {
  const DawnProcTable& procs = Procs();
  std::vector<WGPUSharedFence> fences;
  std::vector<uint64_t> values;
#ifdef XP_WIN
  if (aFenceId) {
    if (auto* fencesMap = layers::CompositeProcessFencesHolderMap::Get()) {
      auto fence = fencesMap->GetWriteFence(*aFenceId);
      auto* fenceD3D11 = fence ? fence->AsFenceD3D11() : nullptr;
      if (fenceD3D11 && fenceD3D11->mHandle) {
        WGPUSharedFenceDXGISharedHandleDescriptor dxgi =
            WGPU_SHARED_FENCE_DXGI_SHARED_HANDLE_DESCRIPTOR_INIT;
        dxgi.handle = fenceD3D11->mHandle->GetHandle();
        WGPUSharedFenceDescriptor desc = WGPU_SHARED_FENCE_DESCRIPTOR_INIT;
        desc.nextInChain = &dxgi.chain;
        if (WGPUSharedFence imported =
                procs.deviceImportSharedFence(aDevice, &desc)) {
          fences.push_back(imported);
          values.push_back(fenceD3D11->GetFenceValue());
        }
      }
    }
  }
#endif
  WGPUSharedTextureMemoryBeginAccessDescriptor begin =
      WGPU_SHARED_TEXTURE_MEMORY_BEGIN_ACCESS_DESCRIPTOR_INIT;
  begin.concurrentRead = false;
  begin.initialized = true;
  begin.fenceCount = fences.size();
  begin.fences = fences.data();
  begin.signaledValueCount = values.size();
  begin.signaledValues = values.data();
  const WGPUStatus status =
      procs.sharedTextureMemoryBeginAccess(aMemory, aTexture, &begin);
  for (WGPUSharedFence fence : fences) {
    procs.sharedFenceRelease(fence);
  }
  return status == WGPUStatus_Success;
}

WGPUSharedTextureMemory ImportHandle(WGPUDevice aDevice, void* aHandle) {
  WGPUSharedTextureMemoryDXGISharedHandleDescriptor dxgi =
      WGPU_SHARED_TEXTURE_MEMORY_DXGI_SHARED_HANDLE_DESCRIPTOR_INIT;
  dxgi.handle = aHandle;
  dxgi.useKeyedMutex = false;
  WGPUSharedTextureMemoryDescriptor desc =
      WGPU_SHARED_TEXTURE_MEMORY_DESCRIPTOR_INIT;
  desc.nextInChain = &dxgi.chain;
  return Procs().deviceImportSharedTextureMemory(aDevice, &desc);
}

WGPUTextureDescriptor PlaneDescriptor(WGPUTextureFormat aFormat,
                                      gfx::IntSize aSize,
                                      WGPUTextureUsage aUsage) {
  WGPUTextureDescriptor desc = WGPU_TEXTURE_DESCRIPTOR_INIT;
  desc.usage = aUsage;
  desc.dimension = WGPUTextureDimension_2D;
  desc.size = {static_cast<uint32_t>(aSize.width),
               static_cast<uint32_t>(aSize.height), 1};
  desc.format = aFormat;
  desc.mipLevelCount = 1;
  desc.sampleCount = 1;
  return desc;
}

WGPUTexture UploadRgba(WGPUDevice aDevice, WGPUTextureFormat aFormat,
                       gfx::IntSize aSize, const uint8_t* aData,
                       uint32_t aStride) {
  const DawnProcTable& procs = Procs();
  const WGPUTextureDescriptor desc =
      PlaneDescriptor(aFormat, aSize,
                      WGPUTextureUsage_TextureBinding | WGPUTextureUsage_CopyDst);
  WGPUTexture texture = procs.deviceCreateTexture(aDevice, &desc);
  if (!texture) {
    return nullptr;
  }
  WGPUTexelCopyTextureInfo destination = WGPU_TEXEL_COPY_TEXTURE_INFO_INIT;
  destination.texture = texture;
  WGPUTexelCopyBufferLayout layout = WGPU_TEXEL_COPY_BUFFER_LAYOUT_INIT;
  layout.bytesPerRow = aStride;
  layout.rowsPerImage = static_cast<uint32_t>(aSize.height);
  const size_t size = static_cast<size_t>(aStride) * aSize.height;
  WGPUQueue queue = procs.deviceGetQueue(aDevice);
  procs.queueWriteTexture(queue, &destination, aData, size, &layout,
                          &desc.size);
  procs.queueRelease(queue);
  return texture;
}

}

ExternalTextureSourceHostMap::ExternalTextureSourceHostMap() = default;
ExternalTextureSourceHostMap::~ExternalTextureSourceHostMap() = default;

ExternalTextureSourceLayout ExternalTextureSourceHostMap::Prepare(
    WebGPUParent* aParent, uint64_t aSourceId, WGPUDevice aDevice,
    const WireHandle& aDeviceHandle, const layers::SurfaceDescriptor& aSurface) {
  ExternalTextureSourceLayout layout;
  auto host = std::make_unique<Host>();
  host->mDevice = aDevice;
  Procs().deviceAddRef(aDevice);
  host->mDeviceHandle = aDeviceHandle;

  auto fromBuffer = [&](const layers::BufferDescriptor& aBufferDesc,
                        uint8_t* aBuffer) {
    switch (aBufferDesc.type()) {
      case layers::BufferDescriptor::TRGBDescriptor: {
        const layers::RGBDescriptor& rgb = aBufferDesc.get_RGBDescriptor();
        WGPUTextureFormat format;
        switch (rgb.format()) {
          case gfx::SurfaceFormat::B8G8R8A8:
          case gfx::SurfaceFormat::B8G8R8X8:
            format = WGPUTextureFormat_BGRA8Unorm;
            break;
          case gfx::SurfaceFormat::R8G8B8A8:
          case gfx::SurfaceFormat::R8G8B8X8:
            format = WGPUTextureFormat_RGBA8Unorm;
            break;
          default:
            return;
        }
        const Maybe<int32_t> stride =
            layers::ImageDataSerializer::GetRGBStride(rgb);
        if (stride.isNothing()) {
          return;
        }
        host->mTexture = UploadRgba(aDevice, format, rgb.size(), aBuffer,
                                    static_cast<uint32_t>(stride.value()));
        layout.mTextureFormat = format;
        layout.mTextureSize = rgb.size();
        layout.mPlaneCount = 1;
        layout.mViewFormats = {static_cast<uint32_t>(format), 0};
        layout.mViewAspects = {WGPUTextureAspect_All, 0};
        layout.mColorSpace = gfx::YUVRangedColorSpace::GbrIdentity;
        layout.mValid = !!host->mTexture;
      } break;
      case layers::BufferDescriptor::TYCbCrDescriptor: {
        const layers::YCbCrDescriptor& ycbcr =
            aBufferDesc.get_YCbCrDescriptor();
        RefPtr<gfx::DataSourceSurface> surface =
            layers::ImageDataSerializer::DataSourceSurfaceFromYCbCrDescriptor(
                aBuffer, ycbcr);
        if (!surface) {
          return;
        }
        gfx::DataSourceSurface::ScopedMap map(surface,
                                              gfx::DataSourceSurface::READ);
        if (!map.IsMapped()) {
          return;
        }
        host->mTexture =
            UploadRgba(aDevice, WGPUTextureFormat_BGRA8Unorm,
                       surface->GetSize(), map.GetData(),
                       static_cast<uint32_t>(map.GetStride()));
        layout.mTextureFormat = WGPUTextureFormat_BGRA8Unorm;
        layout.mTextureSize = surface->GetSize();
        layout.mPlaneCount = 1;
        layout.mViewFormats = {WGPUTextureFormat_BGRA8Unorm, 0};
        layout.mViewAspects = {WGPUTextureAspect_All, 0};
        layout.mColorSpace = gfx::ToYUVRangedColorSpace(
            ycbcr.yUVColorSpace(), ycbcr.colorRange(),
            ycbcr.transferFunction());
        layout.mRgbConverted = true;
        layout.mValid = !!host->mTexture;
      } break;
      case layers::BufferDescriptor::T__None:
        break;
    }
  };

#ifdef XP_WIN
  auto fromDXGI = [&](const layers::DXGITextureHostD3D11* aHost) {
    RefPtr<gfx::FileHandleWrapper> handle;
    if (aHost->mDescriptor.gpuProcessTextureId()) {
      if (auto* textureMap = layers::GpuProcessD3D11TextureMap::Get()) {
        handle = textureMap->GetSharedHandle(
            aHost->mDescriptor.gpuProcessTextureId().ref());
      }
    } else if (aHost->mDescriptor.handle()) {
      handle = aHost->mDescriptor.handle();
    }
    if (!handle) {
      return;
    }

    WGPUTextureFormat textureFormat;
    switch (aHost->mFormat) {
      case gfx::SurfaceFormat::R8G8B8A8:
      case gfx::SurfaceFormat::R8G8B8X8:
        textureFormat = WGPUTextureFormat_RGBA8Unorm;
        layout.mPlaneCount = 1;
        layout.mViewFormats = {static_cast<uint32_t>(textureFormat), 0};
        layout.mViewAspects = {WGPUTextureAspect_All, 0};
        break;
      case gfx::SurfaceFormat::B8G8R8A8:
      case gfx::SurfaceFormat::B8G8R8X8:
        textureFormat = WGPUTextureFormat_BGRA8Unorm;
        layout.mPlaneCount = 1;
        layout.mViewFormats = {static_cast<uint32_t>(textureFormat), 0};
        layout.mViewAspects = {WGPUTextureAspect_All, 0};
        break;
      case gfx::SurfaceFormat::NV12:
        textureFormat = WGPUTextureFormat_R8BG8Biplanar420Unorm;
        layout.mPlaneCount = 2;
        layout.mViewFormats = {WGPUTextureFormat_R8Unorm,
                               WGPUTextureFormat_RG8Unorm};
        layout.mViewAspects = {WGPUTextureAspect_Plane0Only,
                               WGPUTextureAspect_Plane1Only};
        break;
      case gfx::SurfaceFormat::P010:
        textureFormat = WGPUTextureFormat_R10X6BG10X6Biplanar420Unorm;
        layout.mPlaneCount = 2;
        layout.mViewFormats = {WGPUTextureFormat_R16Unorm,
                               WGPUTextureFormat_RG16Unorm};
        layout.mViewAspects = {WGPUTextureAspect_Plane0Only,
                               WGPUTextureAspect_Plane1Only};
        break;
      default:
        return;
    }

    host->mMemory = ImportHandle(aDevice, handle->GetHandle());
    if (!host->mMemory) {
      return;
    }
    const WGPUTextureDescriptor desc = PlaneDescriptor(
        textureFormat, aHost->mSize, WGPUTextureUsage_TextureBinding);
    host->mTexture =
        Procs().sharedTextureMemoryCreateTexture(host->mMemory, &desc);
    if (!host->mTexture ||
        !BeginAccessWithFence(aDevice, host->mMemory, host->mTexture,
                              aHost->mDescriptor.fencesHolderId())) {
      if (host->mTexture) {
        Procs().textureRelease(host->mTexture);
        host->mTexture = nullptr;
      }
      return;
    }
    layout.mTextureFormat = textureFormat;
    layout.mTextureSize = aHost->mSize;
    layout.mColorSpace = gfx::ToYUVRangedColorSpace(
        gfx::ToYUVColorSpace(aHost->mDescriptor.colorSpace()),
        aHost->mDescriptor.colorRange(),
        aHost->mDescriptor.transferFunction());
    layout.mValid = true;
  };

  auto fromDXGIYCbCr = [&](const layers::DXGIYCbCrTextureHostD3D11* aHost) {
    if (aHost->mDescriptor.colorDepth() != gfx::ColorDepth::COLOR_8) {
      return;
    }
    const DawnProcTable& procs = Procs();
    auto& converter = mConverters[aDevice];
    if (!converter) {
      converter = std::make_unique<Converter>();
      converter->mDevice = aDevice;
      WGPUShaderSourceWGSL wgsl = WGPU_SHADER_SOURCE_WGSL_INIT;
      wgsl.code = View(kYCbCrShader);
      WGPUShaderModuleDescriptor moduleDesc =
          WGPU_SHADER_MODULE_DESCRIPTOR_INIT;
      moduleDesc.nextInChain = &wgsl.chain;
      WGPUShaderModule module =
          procs.deviceCreateShaderModule(aDevice, &moduleDesc);
      WGPUColorTargetState target = WGPU_COLOR_TARGET_STATE_INIT;
      target.format = WGPUTextureFormat_BGRA8Unorm;
      WGPUFragmentState fragment = WGPU_FRAGMENT_STATE_INIT;
      fragment.module = module;
      fragment.entryPoint = View("fs");
      fragment.targetCount = 1;
      fragment.targets = &target;
      WGPURenderPipelineDescriptor pipelineDesc =
          WGPU_RENDER_PIPELINE_DESCRIPTOR_INIT;
      pipelineDesc.vertex.module = module;
      pipelineDesc.vertex.entryPoint = View("vs");
      pipelineDesc.fragment = &fragment;
      converter->mPipeline =
          procs.deviceCreateRenderPipeline(aDevice, &pipelineDesc);
      procs.shaderModuleRelease(module);
      WGPUSamplerDescriptor samplerDesc = WGPU_SAMPLER_DESCRIPTOR_INIT;
      samplerDesc.magFilter = WGPUFilterMode_Linear;
      samplerDesc.minFilter = WGPUFilterMode_Linear;
      converter->mSampler = procs.deviceCreateSampler(aDevice, &samplerDesc);
    }

    std::array<WGPUSharedTextureMemory, 3> memories = {nullptr, nullptr,
                                                       nullptr};
    std::array<WGPUTexture, 3> planes = {nullptr, nullptr, nullptr};
    std::array<WGPUTextureView, 3> views = {nullptr, nullptr, nullptr};
    const auto release = MakeScopeExit([&] {
      for (size_t i = 0; i < 3; ++i) {
        if (views[i]) {
          procs.textureViewRelease(views[i]);
        }
        if (memories[i] && planes[i]) {
          WGPUSharedTextureMemoryEndAccessState state =
              WGPU_SHARED_TEXTURE_MEMORY_END_ACCESS_STATE_INIT;
          procs.sharedTextureMemoryEndAccess(memories[i], planes[i], &state);
          procs.sharedTextureMemoryEndAccessStateFreeMembers(state);
        }
        if (planes[i]) {
          procs.textureRelease(planes[i]);
        }
        if (memories[i]) {
          procs.sharedTextureMemoryRelease(memories[i]);
        }
      }
    });

    for (size_t i = 0; i < 3; ++i) {
      const gfx::IntSize size = i == 0 ? aHost->mDescriptor.sizeY()
                                       : aHost->mDescriptor.sizeCbCr();
      memories[i] = ImportHandle(aDevice, aHost->mHandles[i]->GetHandle());
      if (!memories[i]) {
        return;
      }
      const WGPUTextureDescriptor desc = PlaneDescriptor(
          WGPUTextureFormat_R8Unorm, size, WGPUTextureUsage_TextureBinding);
      planes[i] = procs.sharedTextureMemoryCreateTexture(memories[i], &desc);
      if (!planes[i] ||
          !BeginAccessWithFence(aDevice, memories[i], planes[i],
                                Some(aHost->mDescriptor.fencesHolderId()))) {
        if (planes[i]) {
          procs.textureRelease(planes[i]);
          planes[i] = nullptr;
        }
        return;
      }
      views[i] = procs.textureCreateView(planes[i], nullptr);
    }

    const gfx::IntSize size = aHost->mDescriptor.sizeY();
    const WGPUTextureDescriptor targetDesc = PlaneDescriptor(
        WGPUTextureFormat_BGRA8Unorm, size,
        WGPUTextureUsage_TextureBinding | WGPUTextureUsage_RenderAttachment);
    host->mTexture = procs.deviceCreateTexture(aDevice, &targetDesc);
    if (!host->mTexture) {
      return;
    }

    const gfx::YUVRangedColorSpace colorSpace = gfx::ToYUVRangedColorSpace(
        aHost->mDescriptor.yUVColorSpace(), aHost->mDescriptor.colorRange(),
        aHost->mDescriptor.transferFunction());
    const color::ColorspaceDesc src = SourceColorspace(colorSpace, false);
    color::ColorspaceDesc rgb = src;
    rgb.yuv = std::nullopt;
    const auto transform = color::ColorspaceTransform::Create(src, rgb);
    std::array<float, 16> matrix;
    for (int col = 0; col < 4; ++col) {
      for (int row = 0; row < 4; ++row) {
        matrix[col * 4 + row] = transform.srcRgbTfFromSrc.at(col, row);
      }
    }

    WGPUBufferDescriptor bufferDesc = WGPU_BUFFER_DESCRIPTOR_INIT;
    bufferDesc.usage = WGPUBufferUsage_Uniform | WGPUBufferUsage_CopyDst;
    bufferDesc.size = sizeof(matrix);
    WGPUBuffer uniform = procs.deviceCreateBuffer(aDevice, &bufferDesc);
    WGPUQueue queue = procs.deviceGetQueue(aDevice);
    procs.queueWriteBuffer(queue, uniform, 0, matrix.data(), sizeof(matrix));

    std::array<WGPUBindGroupEntry, 5> entries;
    for (uint32_t i = 0; i < 5; ++i) {
      entries[i] = WGPU_BIND_GROUP_ENTRY_INIT;
      entries[i].binding = i;
    }
    entries[0].textureView = views[0];
    entries[1].textureView = views[1];
    entries[2].textureView = views[2];
    entries[3].sampler = converter->mSampler;
    entries[4].buffer = uniform;
    entries[4].size = sizeof(matrix);
    WGPUBindGroupLayout bindGroupLayout =
        procs.renderPipelineGetBindGroupLayout(converter->mPipeline, 0);
    WGPUBindGroupDescriptor bindGroupDesc = WGPU_BIND_GROUP_DESCRIPTOR_INIT;
    bindGroupDesc.layout = bindGroupLayout;
    bindGroupDesc.entryCount = entries.size();
    bindGroupDesc.entries = entries.data();
    WGPUBindGroup bindGroup =
        procs.deviceCreateBindGroup(aDevice, &bindGroupDesc);

    WGPUTextureView targetView = procs.textureCreateView(host->mTexture,
                                                         nullptr);
    WGPURenderPassColorAttachment attachment =
        WGPU_RENDER_PASS_COLOR_ATTACHMENT_INIT;
    attachment.view = targetView;
    attachment.loadOp = WGPULoadOp_Clear;
    attachment.storeOp = WGPUStoreOp_Store;
    attachment.clearValue = {0, 0, 0, 1};
    WGPURenderPassDescriptor passDesc = WGPU_RENDER_PASS_DESCRIPTOR_INIT;
    passDesc.colorAttachmentCount = 1;
    passDesc.colorAttachments = &attachment;

    WGPUCommandEncoder encoder =
        procs.deviceCreateCommandEncoder(aDevice, nullptr);
    WGPURenderPassEncoder pass =
        procs.commandEncoderBeginRenderPass(encoder, &passDesc);
    procs.renderPassEncoderSetPipeline(pass, converter->mPipeline);
    procs.renderPassEncoderSetBindGroup(pass, 0, bindGroup, 0, nullptr);
    procs.renderPassEncoderDraw(pass, 3, 1, 0, 0);
    procs.renderPassEncoderEnd(pass);
    WGPUCommandBuffer commands = procs.commandEncoderFinish(encoder, nullptr);
    procs.queueSubmit(queue, 1, &commands);

    procs.commandBufferRelease(commands);
    procs.renderPassEncoderRelease(pass);
    procs.commandEncoderRelease(encoder);
    procs.textureViewRelease(targetView);
    procs.bindGroupRelease(bindGroup);
    procs.bindGroupLayoutRelease(bindGroupLayout);
    procs.bufferRelease(uniform);
    procs.queueRelease(queue);

    layout.mTextureFormat = WGPUTextureFormat_BGRA8Unorm;
    layout.mTextureSize = size;
    layout.mPlaneCount = 1;
    layout.mViewFormats = {WGPUTextureFormat_BGRA8Unorm, 0};
    layout.mViewAspects = {WGPUTextureAspect_All, 0};
    layout.mColorSpace = colorSpace;
    layout.mRgbConverted = true;
    layout.mValid = true;
  };
#endif

  switch (aSurface.type()) {
    case layers::SurfaceDescriptor::TSurfaceDescriptorBuffer: {
      const layers::SurfaceDescriptorBuffer& bufferDesc =
          aSurface.get_SurfaceDescriptorBuffer();
      if (bufferDesc.data().type() == layers::MemoryOrShmem::TShmem) {
        ipc::Shmem shmem = bufferDesc.data().get_Shmem();
        fromBuffer(bufferDesc.desc(), shmem.get<uint8_t>());
        aParent->DeallocShmem(shmem);
      }
    } break;
    case layers::SurfaceDescriptor::TSurfaceDescriptorGPUVideo: {
      const layers::SurfaceDescriptorRemoteDecoder& remoteDecoderDesc =
          aSurface.get_SurfaceDescriptorGPUVideo()
              .get_SurfaceDescriptorRemoteDecoder();
      const auto videoBridge =
          layers::VideoBridgeParent::GetSingleton(remoteDecoderDesc.source());
      if (!videoBridge) {
        break;
      }
      const RefPtr<layers::TextureHost> textureHost = videoBridge->LookupTexture(
          aParent->mContentId, remoteDecoderDesc.handle());
      if (!textureHost) {
        break;
      }
      if (auto* bufferHost = textureHost->AsBufferTextureHost()) {
        fromBuffer(bufferHost->GetBufferDescriptor(), bufferHost->GetBuffer());
      }
#ifdef XP_WIN
      else if (const auto* dxgiHost = textureHost->AsDXGITextureHostD3D11()) {
        fromDXGI(dxgiHost);
      } else if (const auto* dxgiYCbCrHost =
                     textureHost->AsDXGIYCbCrTextureHostD3D11()) {
        fromDXGIYCbCr(dxgiYCbCrHost);
      }
#endif
    } break;
    default:
      break;
  }

  if (layout.mValid) {
    mHosts[aSourceId] = std::move(host);
  }
  return layout;
}

bool ExternalTextureSourceHostMap::Inject(WebGPUParent* aParent,
                                          uint64_t aSourceId,
                                          const WireHandle& aTexture) {
  const auto it = mHosts.find(aSourceId);
  if (it == mHosts.end()) {
    return false;
  }
  Host& host = *it->second;
  return aParent->Dawn()->InjectTexture(host.mTexture, aTexture.mId,
                                        aTexture.mGeneration,
                                        host.mDeviceHandle.mId,
                                        host.mDeviceHandle.mGeneration);
}

void ExternalTextureSourceHostMap::Destroy(uint64_t aSourceId) {
  mHosts.erase(aSourceId);
}

void ExternalTextureSourceHostMap::Clear() {
  mHosts.clear();
  mConverters.clear();
}

}  // namespace mozilla::webgpu
