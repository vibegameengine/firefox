#ifndef MOZILLA_GFX_MAGMA_AUTO_NR_H_
#define MOZILLA_GFX_MAGMA_AUTO_NR_H_

#ifdef XP_WIN

#include <atomic>
#include <chrono>
#include <cstdint>
#include <cstdlib>
#include <cstring>
#include <map>
#include <memory>
#include <mutex>
#include <string>
#include <utility>

#include "mozilla/gfx/DeviceManagerDx.h"
#include <d3d11_4.h>
#include "../../vge/bedrock/webgpu/MagmaNRAbi.h"
#include "mozilla/gfx/FileHandleWrapper.h"
#include "mozilla/layers/CompositeProcessFencesHolderMap.h"
#include "mozilla/layers/FenceD3D11.h"
#include "mozilla/layers/GpuProcessD3D11TextureMap.h"
#include "mozilla/layers/RemoteTextureMap.h"
#include "mozilla/layers/TextureClientSharedSurface.h"

namespace mozilla::layers {

struct alignas(8) MagmaAutoNrSharedBlock {
  uint32_t magic;
  uint32_t version;
  volatile uint32_t enabled;
  volatile uint32_t style;
  volatile uint32_t temporal;
  volatile uint32_t splitEnabled;
  volatile float intensity;
  volatile float splitPos;
  volatile float localTone;
  volatile float localStructure;
  volatile float skinStructure;
  volatile float colorStrength;
  volatile float paperWhite;
  volatile uint32_t qualityPreset;
  volatile uint32_t resetSeq;
  volatile uint64_t framesProcessed;
  volatile uint64_t lastFrameTickMs;
  volatile uint32_t lastWidth;
  volatile uint32_t lastHeight;
  volatile uint32_t lastBackend;
  volatile float lastGpuMs;
  volatile uint32_t activePid;
  volatile uint32_t statusCode;
};

static constexpr uint32_t kMagmaAutoNrMagic = 0x4E524155u;
static constexpr uint32_t kMagmaAutoNrVersion = 3u;

class MagmaAutoNR {
 public:
  static MagmaAutoNR& Get() {
    static MagmaAutoNR sInst;
    return sInst;
  }

  void RemoveOwner(base::ProcessId aForPid, RemoteTextureOwnerId aOwnerId) {
    std::lock_guard<std::mutex> lock(mMutex);
    auto it = mOwners.find(std::make_pair(aForPid, aOwnerId));
    if (it != mOwners.end()) {
      DestroyOwnerState(*it->second);
      mOwners.erase(it);
    }
  }

  void RemoveOwners(base::ProcessId aForPid,
                    const RemoteTextureOwnerIdSet& aOwnerIds) {
    std::lock_guard<std::mutex> lock(mMutex);
    for (const auto& id : aOwnerIds) {
      auto it = mOwners.find(std::make_pair(aForPid, id));
      if (it != mOwners.end()) {
        DestroyOwnerState(*it->second);
        mOwners.erase(it);
      }
    }
  }

  bool TryProcess(RemoteTextureOwnerId aOwnerId, base::ProcessId aForPid,
                  const gfx::IntSize& aSize, gfx::SurfaceFormat aFormat,
                  const SurfaceDescriptor& aDesc, uint32_t aBackendKind,
                  UniquePtr<TextureData>& aOutTextureData,
                  RefPtr<TextureHost>& aOutTextureHost) {
    if (aDesc.type() != SurfaceDescriptor::TSurfaceDescriptorD3D10) {
      return false;
    }
    if (aSize.width < 256 || aSize.height < 180) {
      return false;
    }
    if (!IsSupportedFormat(aFormat)) {
      return false;
    }

    MagmaAutoNrSharedBlock* shm = EnsureSharedMemory();
    if (!shm || shm->magic != kMagmaAutoNrMagic ||
        shm->version != kMagmaAutoNrVersion) {
      return false;
    }

    if (shm->enabled == 0) {
      if (mHasActiveOwners.load(std::memory_order_relaxed)) {
        std::lock_guard<std::mutex> lock(mMutex);
        ClearAllOwnersLocked();
      }
      return false;
    }

    std::lock_guard<std::mutex> lock(mMutex);
    if (shm->enabled == 0) {
      ClearAllOwnersLocked();
      return false;
    }

    const MagmaNRApi* api = EnsureApiLoaded();
    if (!api) {
      shm->statusCode = 3;
      return false;
    }

    const auto& d3d10 = aDesc.get_SurfaceDescriptorD3D10();
    RefPtr<ID3D11Device> device;
    RefPtr<ID3D11Texture2D> srcTex = OpenSourceTexture(d3d10, device);
    if (!srcTex || !device) {
      return false;
    }

    if (!api->isD3D11Supported(device.get())) {
      shm->statusCode = 2;
      return false;
    }

    D3D11_TEXTURE2D_DESC srcDesc = {};
    srcTex->GetDesc(&srcDesc);
    const uint32_t w = static_cast<uint32_t>(aSize.width);
    const uint32_t h = static_cast<uint32_t>(aSize.height);
    const uint32_t dxgiFmt = static_cast<uint32_t>(srcDesc.Format);

    auto key = std::make_pair(aForPid, aOwnerId);
    auto& statePtr = mOwners[key];
    if (!statePtr) {
      statePtr = std::make_unique<OwnerState>();
      mHasActiveOwners.store(true, std::memory_order_relaxed);
    }
    OwnerState& st = *statePtr;

    const uint32_t curPreset = shm->qualityPreset <= 3u ? shm->qualityPreset : 2u;
    const bool sizeChanged = st.session && (st.width != w || st.height != h);
    if (sizeChanged && st.device.get() == device.get() &&
        st.dxgiFmt == dxgiFmt && st.format == aFormat &&
        st.preset == curPreset) {
      const uint64_t nowMs = GetTickCount64();
      if (st.pendingWidth != w || st.pendingHeight != h) {
        st.pendingWidth = w;
        st.pendingHeight = h;
        st.resizeChangeTickMs = nowMs;
        return false;
      }
      if (nowMs - st.resizeChangeTickMs < 250u) {
        return false;
      }
      st.pendingWidth = 0;
      st.pendingHeight = 0;
    } else if (st.pendingWidth != 0 || st.pendingHeight != 0) {
      st.pendingWidth = 0;
      st.pendingHeight = 0;
    }
    if (!st.session || st.device.get() != device.get() || st.width != w ||
        st.height != h || st.dxgiFmt != dxgiFmt || st.format != aFormat ||
        st.preset != curPreset) {
      DestroyOwnerState(st);
      if (!InitOwnerState(api, device.get(), w, h, dxgiFmt, aFormat, curPreset,
                          d3d10, st)) {
        shm->statusCode = 5;
        return false;
      }
    }

    if (st.paceFence && st.paceEvent && st.paceValue > 0 &&
        st.paceFence->GetCompletedValue() < st.paceValue) {
      if (SUCCEEDED(st.paceFence->SetEventOnCompletion(st.paceValue,
                                                       st.paceEvent))) {
        WaitForSingleObject(st.paceEvent, 500);
      }
    }

    auto t0 = std::chrono::steady_clock::now();

    if (d3d10.fencesHolderId().isSome()) {
      if (auto* fhm = CompositeProcessFencesHolderMap::Get()) {
        RefPtr<Fence> writeFence =
            fhm->GetWriteFence(d3d10.fencesHolderId().ref());
        if (writeFence) {
          FenceD3D11::WaitD3D11Fence(writeFence, device.get());
        }
      }
    }

    RefPtr<ID3D11DeviceContext> ctx;
    device->GetImmediateContext(getter_AddRefs(ctx));
    if (!ctx) {
      return false;
    }

    uint32_t slot = st.slot;
    bool slotReusable = false;
    for (uint32_t i = 0; i < kOutRingSize; ++i) {
      const uint32_t cand = (st.slot + i) % kOutRingSize;
      if (st.outHost[cand] && st.outHost[cand]->HasOneRef() &&
          st.outHost[cand]->NumCompositableRefs() == 0) {
        slot = cand;
        slotReusable = true;
        break;
      }
    }
    ID3D11Texture2D* dstTex = st.outTex[slot].get();
    if (!dstTex) {
      return false;
    }

    RefPtr<ID3D11Multithread> mt;
    device->QueryInterface(
        __uuidof(ID3D11Multithread),
        reinterpret_cast<void**>(
            static_cast<ID3D11Multithread**>(getter_AddRefs(mt))));
    if (mt) {
      mt->Enter();
    }

    RefPtr<IDXGIKeyedMutex> srcMutex;
    bool srcLocked = false;
    if (d3d10.hasKeyedMutex()) {
      srcTex->QueryInterface(
          __uuidof(IDXGIKeyedMutex),
          reinterpret_cast<void**>(
              static_cast<IDXGIKeyedMutex**>(getter_AddRefs(srcMutex))));
      if (srcMutex && SUCCEEDED(srcMutex->AcquireSync(0, 100))) {
        srcLocked = true;
      } else if (srcMutex) {
        if (mt) mt->Leave();
        return false;
      }
    }

    RefPtr<IDXGIKeyedMutex> dstMutex;
    bool dstLocked = false;
    dstTex->QueryInterface(
        __uuidof(IDXGIKeyedMutex),
        reinterpret_cast<void**>(
            static_cast<IDXGIKeyedMutex**>(getter_AddRefs(dstMutex))));
    if (dstMutex) {
      if (SUCCEEDED(dstMutex->AcquireSync(0, 100))) {
        dstLocked = true;
      } else {
        if (srcLocked) srcMutex->ReleaseSync(0);
        if (mt) mt->Leave();
        return false;
      }
    }

    const uint32_t curReset = shm->resetSeq;
    const bool doReset = (curReset != st.lastResetSeq);
    st.lastResetSeq = curReset;

    const bool isHdr = (aFormat == gfx::SurfaceFormat::R16G16B16A16F);
    uint32_t flags = kMagmaNRFlagEnabled | kMagmaNRFlagAutoMask;
    if (!isHdr) {
      flags |= kMagmaNRFlagInputSrgb | kMagmaNRFlagOutputSrgb;
    }
    if (shm->temporal != 0) {
      flags |= kMagmaNRFlagTemporal | kMagmaNRFlagAutoOpticalFlow;
    }
    if (shm->splitEnabled != 0) {
      flags |= kMagmaNRFlagSplitView;
    }
    if (doReset) {
      flags |= kMagmaNRFlagReset;
    }
    if (aBackendKind == 1u) {
      flags |= kMagmaNRFlagFlipY;
    }

    MagmaNRD3D11EvalDesc eval = {};
    eval.srcTexture = srcTex.get();
    eval.dstTexture = dstTex;
    eval.intensity = shm->intensity;
    eval.localToneStrength = shm->localTone;
    eval.localStructureStrength = shm->localStructure;
    eval.skinStructureStrength = shm->skinStructure;
    eval.style = static_cast<int32_t>(shm->style);
    eval.paperWhite = shm->paperWhite > 0.05f ? shm->paperWhite : 1.0f;
    eval.colorStrength = shm->colorStrength;
    eval.splitPosition = shm->splitPos;
    eval.flags = flags;

    bool ok = api->processD3D11(ctx.get(), st.session, &eval);

    if (dstLocked) {
      dstMutex->ReleaseSync(0);
    }
    if (srcLocked) {
      srcMutex->ReleaseSync(0);
    }
    if (ok && st.paceFence) {
      RefPtr<ID3D11DeviceContext4> ctx4;
      ctx->QueryInterface(
          __uuidof(ID3D11DeviceContext4),
          reinterpret_cast<void**>(
              static_cast<ID3D11DeviceContext4**>(getter_AddRefs(ctx4))));
      if (ctx4) {
        const uint64_t nextPace = ++st.paceValue;
        ctx4->Signal(st.paceFence.get(), nextPace);
        ctx->Flush();
      }
    }
    if (mt) {
      mt->Leave();
    }
    auto t1 = std::chrono::steady_clock::now();

    if (!ok) {
      shm->statusCode = 5;
      return false;
    }

    aOutTextureData = MakeUnique<SharedSurfaceTextureData>(
        st.outDesc[slot], aFormat, aSize);
    if (slotReusable) {
      aOutTextureHost = st.outHost[slot];
    } else {
      aOutTextureHost = RemoteTextureMap::CreateRemoteTexture(
          aOutTextureData.get(), TextureFlags::DEFAULT);
      if (!aOutTextureHost) {
        return false;
      }
    }
    st.slot = (slot + 1u) % kOutRingSize;

    const float gpuMs =
        std::chrono::duration<float, std::milli>(t1 - t0).count();
    shm->framesProcessed = shm->framesProcessed + 1;
    shm->lastFrameTickMs = GetTickCount64();
    shm->lastWidth = w;
    shm->lastHeight = h;
    shm->lastBackend = aBackendKind;
    shm->lastGpuMs = gpuMs;
    shm->activePid = static_cast<uint32_t>(aForPid);
    shm->statusCode = 1;
    return true;
  }

 private:
  static constexpr uint32_t kOutRingSize = 6u;

  struct OwnerState {
    void* session = nullptr;
    RefPtr<ID3D11Device> device;
    RefPtr<ID3D11Fence> paceFence;
    HANDLE paceEvent = nullptr;
    uint64_t paceValue = 0;
    uint32_t width = 0;
    uint32_t height = 0;
    uint32_t pendingWidth = 0;
    uint32_t pendingHeight = 0;
    uint64_t resizeChangeTickMs = 0;
    uint32_t dxgiFmt = 0;
    uint32_t preset = 2;
    gfx::SurfaceFormat format = gfx::SurfaceFormat::UNKNOWN;
    uint32_t slot = 0;
    uint32_t lastResetSeq = 0;
    RefPtr<ID3D11Texture2D> outTex[kOutRingSize];
    SurfaceDescriptor outDesc[kOutRingSize];
    RefPtr<TextureHost> outHost[kOutRingSize];
  };

  static bool IsSupportedFormat(gfx::SurfaceFormat aFormat) {
    switch (aFormat) {
      case gfx::SurfaceFormat::B8G8R8A8:
      case gfx::SurfaceFormat::B8G8R8X8:
      case gfx::SurfaceFormat::R8G8B8A8:
      case gfx::SurfaceFormat::R8G8B8X8:
      case gfx::SurfaceFormat::R16G16B16A16F:
        return true;
      default:
        return false;
    }
  }

  static DXGI_FORMAT NormalizeOutputFormat(uint32_t aDxgiFmt,
                                           gfx::SurfaceFormat aFormat) {
    switch (static_cast<DXGI_FORMAT>(aDxgiFmt)) {
      case DXGI_FORMAT_B8G8R8A8_UNORM:
      case DXGI_FORMAT_B8G8R8A8_UNORM_SRGB:
      case DXGI_FORMAT_B8G8R8A8_TYPELESS:
        return DXGI_FORMAT_B8G8R8A8_UNORM;
      case DXGI_FORMAT_R8G8B8A8_UNORM:
      case DXGI_FORMAT_R8G8B8A8_UNORM_SRGB:
      case DXGI_FORMAT_R8G8B8A8_TYPELESS:
        return DXGI_FORMAT_R8G8B8A8_UNORM;
      case DXGI_FORMAT_R16G16B16A16_FLOAT:
      case DXGI_FORMAT_R16G16B16A16_TYPELESS:
        return DXGI_FORMAT_R16G16B16A16_FLOAT;
      default:
        break;
    }
    if (aFormat == gfx::SurfaceFormat::R16G16B16A16F) {
      return DXGI_FORMAT_R16G16B16A16_FLOAT;
    }
    if (aFormat == gfx::SurfaceFormat::R8G8B8A8 ||
        aFormat == gfx::SurfaceFormat::R8G8B8X8) {
      return DXGI_FORMAT_R8G8B8A8_UNORM;
    }
    return DXGI_FORMAT_B8G8R8A8_UNORM;
  }

  MagmaAutoNrSharedBlock* EnsureSharedMemory() {
    MagmaAutoNrSharedBlock* cur = mShm.load(std::memory_order_acquire);
    if (cur) {
      return cur;
    }
    uint64_t now = GetTickCount64();
    uint64_t last = mLastShmTryMs.load(std::memory_order_relaxed);
    if (now - last < 500) {
      return nullptr;
    }
    mLastShmTryMs.store(now, std::memory_order_relaxed);

    std::lock_guard<std::mutex> lock(mShmMutex);
    cur = mShm.load(std::memory_order_relaxed);
    if (cur) {
      return cur;
    }
    wchar_t localBuf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"LOCALAPPDATA", localBuf, MAX_PATH) == 0) {
      return nullptr;
    }
    std::wstring shmPath = std::wstring(localBuf) +
                           L"\\Megabrowser\\extensions\\magma-nr\\auto-nr.shm";
    HANDLE hFile = CreateFileW(
        shmPath.c_str(), GENERIC_READ | GENERIC_WRITE,
        FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
        OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (hFile == INVALID_HANDLE_VALUE) {
      return nullptr;
    }
    HANDLE hMap = CreateFileMappingW(
        hFile, nullptr, PAGE_READWRITE, 0,
        static_cast<DWORD>(sizeof(MagmaAutoNrSharedBlock)), nullptr);
    CloseHandle(hFile);
    if (!hMap) {
      return nullptr;
    }
    void* view = MapViewOfFile(hMap, FILE_MAP_ALL_ACCESS, 0, 0,
                               sizeof(MagmaAutoNrSharedBlock));
    if (!view) {
      CloseHandle(hMap);
      return nullptr;
    }
    mShmHandle = hMap;
    cur = static_cast<MagmaAutoNrSharedBlock*>(view);
    mShm.store(cur, std::memory_order_release);
    return cur;
  }

  const MagmaNRApi* EnsureApiLoaded() {
    if (mApi) {
      return mApi;
    }
    uint64_t now = GetTickCount64();
    if (mLastDllTryMs != 0 && now - mLastDllTryMs < 2000) {
      return nullptr;
    }
    mLastDllTryMs = now;

    auto tryLoad = [&](const std::wstring& path) -> HMODULE {
      if (path.empty()) return nullptr;
      return LoadLibraryW(path.c_str());
    };

    HMODULE mod = nullptr;
    wchar_t envBuf[MAX_PATH] = {};
    if (GetEnvironmentVariableW(L"MAGMA_NR_DLL_PATH", envBuf, MAX_PATH) > 0) {
      mod = tryLoad(envBuf);
    }
    if (!mod && GetEnvironmentVariableW(L"LOCALAPPDATA", envBuf, MAX_PATH) > 0) {
      std::wstring p = std::wstring(envBuf) +
                       L"\\Megabrowser\\extensions\\magma-nr\\magma_nr.dll";
      mod = tryLoad(p);
    }
    if (!mod) {
      wchar_t exeBuf[MAX_PATH] = {};
      DWORD len = GetModuleFileNameW(nullptr, exeBuf, MAX_PATH);
      if (len > 0 && len < MAX_PATH) {
        std::wstring s(exeBuf, len);
        size_t pos = s.find_last_of(L"\\/");
        if (pos != std::wstring::npos) {
          mod = tryLoad(s.substr(0, pos + 1) + L"magma_nr.dll");
        }
      }
    }
    if (!mod) {
      return nullptr;
    }

    auto getApi = reinterpret_cast<MagmaNR_GetApiFn>(
        GetProcAddress(mod, "MagmaNR_GetApi"));
    const MagmaNRApi* api = getApi ? getApi() : nullptr;
    if (!api || api->abiVersion != kMagmaNRAbiVersion ||
        api->structSize < sizeof(MagmaNRApi) || !api->isD3D11Supported ||
        !api->createD3D11Session || !api->processD3D11 ||
        !api->destroyD3D11Session) {
      FreeLibrary(mod);
      return nullptr;
    }
    mDll = mod;
    mApi = api;
    return mApi;
  }

  static RefPtr<ID3D11Texture2D> OpenSourceTexture(
      const SurfaceDescriptorD3D10& aD3d10, RefPtr<ID3D11Device>& aOutDevice) {
    if (aD3d10.gpuProcessTextureId().isSome()) {
      if (auto* map = GpuProcessD3D11TextureMap::Get()) {
        RefPtr<ID3D11Texture2D> tex =
            map->GetTexture(aD3d10.gpuProcessTextureId().ref());
        if (tex) {
          tex->GetDevice(getter_AddRefs(aOutDevice));
          return tex;
        }
      }
    }
    if (aD3d10.handle()) {
      auto* dm = gfx::DeviceManagerDx::Get();
      if (!dm) return nullptr;
      aOutDevice = dm->GetCompositorDevice();
      if (!aOutDevice) return nullptr;
      RefPtr<ID3D11Device1> dev1;
      aOutDevice->QueryInterface(
          __uuidof(ID3D11Device1),
          reinterpret_cast<void**>(
              static_cast<ID3D11Device1**>(getter_AddRefs(dev1))));
      if (!dev1) return nullptr;
      RefPtr<ID3D11Texture2D> tex;
      HRESULT hr = dev1->OpenSharedResource1(
          aD3d10.handle()->GetHandle(), __uuidof(ID3D11Texture2D),
          reinterpret_cast<void**>(
              static_cast<ID3D11Texture2D**>(getter_AddRefs(tex))));
      if (SUCCEEDED(hr) && tex) {
        return tex;
      }
    }
    return nullptr;
  }

  bool InitOwnerState(const MagmaNRApi* aApi, ID3D11Device* aDevice,
                      uint32_t aWidth, uint32_t aHeight, uint32_t aDxgiFmt,
                      gfx::SurfaceFormat aFormat, uint32_t aPreset,
                      const SurfaceDescriptorD3D10& aSrcDesc,
                      OwnerState& aState) {
    DXGI_FORMAT outFmt = NormalizeOutputFormat(aDxgiFmt, aFormat);
    MagmaNRSessionDesc sdesc = {};
    sdesc.width = aWidth;
    sdesc.height = aHeight;
    sdesc.colorDxgiFormat = static_cast<uint32_t>(outFmt);
    sdesc.outputDxgiFormat = static_cast<uint32_t>(outFmt);
    sdesc.preset = static_cast<int32_t>(aPreset);

    void* sess = aApi->createD3D11Session(aDevice, &sdesc);
    if (!sess) {
      return false;
    }

    D3D11_TEXTURE2D_DESC td = {};
    td.Width = aWidth;
    td.Height = aHeight;
    td.MipLevels = 1;
    td.ArraySize = 1;
    td.Format = outFmt;
    td.SampleDesc.Count = 1;
    td.Usage = D3D11_USAGE_DEFAULT;
    td.BindFlags = D3D11_BIND_SHADER_RESOURCE | D3D11_BIND_RENDER_TARGET;
    td.MiscFlags = D3D11_RESOURCE_MISC_SHARED_NTHANDLE |
                   D3D11_RESOURCE_MISC_SHARED_KEYEDMUTEX;

    for (uint32_t i = 0; i < kOutRingSize; ++i) {
      HRESULT hr =
          aDevice->CreateTexture2D(&td, nullptr, getter_AddRefs(aState.outTex[i]));
      if (FAILED(hr) || !aState.outTex[i]) {
        aApi->destroyD3D11Session(sess);
        DestroyOwnerState(aState);
        return false;
      }
      RefPtr<IDXGIResource1> res1;
      aState.outTex[i]->QueryInterface(
          __uuidof(IDXGIResource1),
          reinterpret_cast<void**>(
              static_cast<IDXGIResource1**>(getter_AddRefs(res1))));
      HANDLE ntHandle = nullptr;
      if (!res1 ||
          FAILED(res1->CreateSharedHandle(
              nullptr, DXGI_SHARED_RESOURCE_READ | DXGI_SHARED_RESOURCE_WRITE,
              nullptr, &ntHandle)) ||
          !ntHandle) {
        aApi->destroyD3D11Session(sess);
        DestroyOwnerState(aState);
        return false;
      }
      RefPtr<gfx::FileHandleWrapper> handleWrap =
          MakeRefPtr<gfx::FileHandleWrapper>(UniqueFileHandle(ntHandle));
      SurfaceDescriptorD3D10 outD3d(
          handleWrap, Nothing(), 0, aFormat,
          gfx::IntSize(static_cast<int32_t>(aWidth),
                       static_cast<int32_t>(aHeight)),
          aSrcDesc.colorSpace(), aSrcDesc.colorRange(),
          aSrcDesc.transferFunction(), aSrcDesc.hdrMetadata(), true, Nothing());
      aState.outDesc[i] = outD3d;

      UniquePtr<TextureData> tmpData = MakeUnique<SharedSurfaceTextureData>(
          aState.outDesc[i], aFormat,
          gfx::IntSize(static_cast<int32_t>(aWidth),
                       static_cast<int32_t>(aHeight)));
      aState.outHost[i] = RemoteTextureMap::CreateRemoteTexture(
          tmpData.get(), TextureFlags::DEFAULT);
      if (!aState.outHost[i]) {
        aApi->destroyD3D11Session(sess);
        DestroyOwnerState(aState);
        return false;
      }
    }

    RefPtr<ID3D11Device5> dev5;
    aDevice->QueryInterface(
        __uuidof(ID3D11Device5),
        reinterpret_cast<void**>(
            static_cast<ID3D11Device5**>(getter_AddRefs(dev5))));
    if (dev5) {
      RefPtr<ID3D11Fence> pf;
      if (SUCCEEDED(dev5->CreateFence(0, D3D11_FENCE_FLAG_NONE,
                                      __uuidof(ID3D11Fence),
                                      reinterpret_cast<void**>(
                                          static_cast<ID3D11Fence**>(
                                              getter_AddRefs(pf))))) &&
          pf) {
        aState.paceFence = pf;
        aState.paceEvent = CreateEventW(nullptr, FALSE, FALSE, nullptr);
        aState.paceValue = 0;
      }
    }

    aState.session = sess;
    aState.device = aDevice;
    aState.width = aWidth;
    aState.height = aHeight;
    aState.dxgiFmt = aDxgiFmt;
    aState.preset = aPreset;
    aState.format = aFormat;
    aState.slot = 0;
    return true;
  }

  void DestroyOwnerState(OwnerState& aState) {
    if (aState.paceFence && aState.paceEvent && aState.paceValue > 0 &&
        aState.paceFence->GetCompletedValue() < aState.paceValue) {
      if (SUCCEEDED(aState.paceFence->SetEventOnCompletion(aState.paceValue,
                                                           aState.paceEvent))) {
        WaitForSingleObject(aState.paceEvent, 500);
      }
    }
    if (aState.paceEvent) {
      CloseHandle(aState.paceEvent);
      aState.paceEvent = nullptr;
    }
    aState.paceFence = nullptr;
    aState.paceValue = 0;
    if (aState.session && mApi) {
      mApi->destroyD3D11Session(aState.session);
    }
    aState.session = nullptr;
    aState.device = nullptr;
    for (uint32_t i = 0; i < kOutRingSize; ++i) {
      aState.outHost[i] = nullptr;
      aState.outTex[i] = nullptr;
      aState.outDesc[i] = SurfaceDescriptor();
    }
    aState.width = 0;
    aState.height = 0;
    aState.dxgiFmt = 0;
    aState.format = gfx::SurfaceFormat::UNKNOWN;
  }

  void ClearAllOwnersLocked() {
    for (auto& kv : mOwners) {
      DestroyOwnerState(*kv.second);
    }
    mOwners.clear();
    mHasActiveOwners.store(false, std::memory_order_relaxed);
  }

  std::mutex mShmMutex;
  HANDLE mShmHandle = nullptr;
  std::atomic<MagmaAutoNrSharedBlock*> mShm{nullptr};
  std::atomic<uint64_t> mLastShmTryMs{0};

  std::mutex mMutex;
  HMODULE mDll = nullptr;
  const MagmaNRApi* mApi = nullptr;
  uint64_t mLastDllTryMs = 0;
  std::atomic<bool> mHasActiveOwners{false};
  std::map<std::pair<base::ProcessId, RemoteTextureOwnerId>,
           std::unique_ptr<OwnerState>>
      mOwners;
};

}

#endif
#endif
