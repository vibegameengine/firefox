#include "VgeBedrockRuntime.h"

#include <stdio.h>
#include <stdlib.h>
#include <iterator>
#include <string>
#include <unordered_map>

#include "VgeBedrockStartup.h"

#include "VgeColdMemory.h"
#include "VgePageLink.h"
#include "VgeWrapperStand.h"
#include "nsXREDirProvider.h"
#include "VgeJsInternal.h"
#include "js/Realm.h"
#include "nsCycleCollectionParticipant.h"
#include "nsCycleCollector.h"
#include "nsICycleCollectorListener.h"
#include "mozilla/dom/ScriptSettings.h"
#include "nsIGlobalObject.h"
#include "nsJSEnvironment.h"
#include "nsThreadUtils.h"
#include "prinrval.h"

#include "mozilla/AppShutdown.h"
#include "mozilla/IOInterposer.h"
#include "mozilla/Logging.h"
#include "mozilla/BasePrincipal.h"
#include "mozilla/NullPrincipal.h"
#include "nsISpeculativeConnect.h"
#include "mozilla/Preferences.h"
#include "mozilla/StaticPrefs_dom.h"
#include "ProfilerControl.h"
#include "mozilla/PresShell.h"
#include "mozilla/SpinEventLoopUntil.h"
#include "mozilla/TimeStamp.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/Event.h"
#include "mozilla/dom/BrowserParent.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/WindowGlobalParent.h"
#include "mozilla/dom/LoadURIOptionsBinding.h"
#include "mozilla/dom/JSActorService.h"
#include "mozilla/dom/JSProcessActorBinding.h"
#include "mozilla/dom/JSWindowActorBinding.h"
#include "nsIDOMEventListener.h"
#include "mozilla/mscom/ProcessRuntime.h"
#include "gfxConfig.h"
#include "gfxFeature.h"
#include "gfxTelemetry.h"
#include "gfxPlatform.h"
#include "mozilla/AutoSQLiteLifetime.h"
#include "mozilla/Services.h"
#include "mozilla/gfx/GPUProcessManager.h"
#include "nsIAppWindow.h"
#include "nsIXULBrowserWindow.h"
#include "nsXULPopupManager.h"
#include "nsICategoryManager.h"
#include "nsIObserverService.h"
#include "nsIWebBrowserChrome.h"
#include "mozilla/ErrorResult.h"
#include "mozilla/dom/HTMLBodyElement.h"
#include "mozilla/dom/XULFrameElement.h"
#include "nsFrameLoader.h"
#include "nsFrameLoaderOwner.h"
#include "nsIOpenWindowInfo.h"
#include "nsStreamUtils.h"
#include <algorithm>
#include <atomic>
#include <thread>
#include <windows.h>
#include <psapi.h>
#include <d3d11.h>
#include <dxgi1_3.h>
#include "mozilla/gfx/DeviceManagerDx.h"
#include "mozmemory.h"
#include "mozilla/StackWalk.h"
#include "mozilla/StackWalkThread.h"
#include "nsIThreadInternal.h"
#include "nsGkAtoms.h"
#include "prenv.h"
#include "nsGlobalWindowOuter.h"
#include "nsIBrowserDOMWindow.h"
#include "nsCharSeparatedTokenizer.h"
#include "nsIFocusManager.h"
#include "nsQueryObject.h"
#include "nsIWindowCreator.h"
#include "nsIWindowWatcher.h"
#include "nsEmbedCID.h"
#include "nsAppDirectoryServiceDefs.h"
#include "nsAppShellCID.h"
#include "nsArrayEnumerator.h"
#include "nsCOMArray.h"
#include "nsContentUtils.h"
#include "nsDirectoryServiceDefs.h"
#include "nsIAppShellService.h"
#include "nsIBaseWindow.h"
#include "nsIDirectoryService.h"
#include "nsIDocShell.h"
#include "nsIFile.h"
#include "nsIFrame.h"
#include "nsIMemoryInfoDumper.h"
#include "GeckoProfiler.h"
#include "VgeAllocTrace.h"
#if defined(MOZ_SANDBOX) && defined(XP_WIN)
#  include "sandboxBroker.h"
#endif
#include "VgeGpuTrace.h"
#include "nsIWebNavigation.h"
#include "nsIWindowlessBrowser.h"
#include "nsLayoutUtils.h"
#include "nsNetUtil.h"
#include "nsPresContext.h"
#include "nsSimpleEnumerator.h"
#include "nsXULAppAPI.h"
#include "vge/webgpu/VgeDawn.h"

using namespace mozilla;
using mozilla::dom::Document;
using mozilla::dom::Element;

namespace vge::bedrock {

nsCOMPtr<nsIURI> ChromeShellUri();
RefPtr<dom::CanonicalBrowsingContext> CreateRemoteContentBrowser(
    nsIAppWindow* aWindow, const char* aInitialUrl, Element** aFrame = nullptr,
    nsIOpenWindowInfo* aOpenWindowInfo = nullptr);

namespace {

class RuntimeDirProvider final : public nsIDirectoryServiceProvider2 {
 public:
  NS_DECL_ISUPPORTS_INHERITED
  NS_DECL_NSIDIRECTORYSERVICEPROVIDER
  NS_DECL_NSIDIRECTORYSERVICEPROVIDER2

  void SetBinaryFile(nsIFile* aFile) { mBinaryFile = aFile; }
  void SetGreDir(nsIFile* aDir) { mGreDir = aDir; }
  void SetProfileDir(nsIFile* aDir) { mProfileDir = aDir; }
  void SetCacheDir(nsIFile* aDir) { mCacheDir = aDir; }

  nsIFile* GreDir() const { return mGreDir; }

  void Clear() {
    mBinaryFile = nullptr;
    mGreDir = nullptr;
    mProfileDir = nullptr;
    mCacheDir = nullptr;
  }

 private:
  nsresult DefaultProfileDir(nsIFile** aResult);

  nsCOMPtr<nsIFile> mBinaryFile;
  nsCOMPtr<nsIFile> mGreDir;
  nsCOMPtr<nsIFile> mProfileDir;
  nsCOMPtr<nsIFile> mCacheDir;
};

NS_IMETHODIMP_(MozExternalRefCountType)
RuntimeDirProvider::AddRef() { return 2; }

NS_IMETHODIMP_(MozExternalRefCountType)
RuntimeDirProvider::Release() { return 1; }

NS_IMPL_QUERY_INTERFACE(RuntimeDirProvider, nsIDirectoryServiceProvider,
                        nsIDirectoryServiceProvider2)

NS_IMETHODIMP
RuntimeDirProvider::GetFile(const char* aProp, bool* aPersistent,
                            nsIFile** aResult) {
  *aPersistent = true;
  if (!strcmp(aProp, NS_GRE_DIR) || !strcmp(aProp, NS_GRE_BIN_DIR)) {
    return mGreDir->Clone(aResult);
  }
  if (!strcmp(aProp, XRE_EXECUTABLE_FILE)) {
    return mBinaryFile->Clone(aResult);
  }
  if (!strcmp(aProp, NS_APP_USER_PROFILE_LOCAL_50_DIR) ||
      !strcmp(aProp, NS_APP_PROFILE_LOCAL_DIR_STARTUP)) {
    if (mCacheDir) {
      return mCacheDir->Clone(aResult);
    }
    if (mProfileDir) {
      return mProfileDir->Clone(aResult);
    }
    return DefaultProfileDir(aResult);
  }
  if (!strcmp(aProp, NS_APP_USER_PROFILE_50_DIR) ||
      !strcmp(aProp, NS_APP_PROFILE_DIR_STARTUP)) {
    if (mProfileDir) {
      return mProfileDir->Clone(aResult);
    }
    return DefaultProfileDir(aResult);
  }
  if (!strcmp(aProp, NS_APP_PREF_DEFAULTS_50_DIR)) {
    nsCOMPtr<nsIFile> file;
    if (NS_FAILED(mGreDir->Clone(getter_AddRefs(file))) ||
        NS_FAILED(file->AppendNative("defaults"_ns)) ||
        NS_FAILED(file->AppendNative("pref"_ns))) {
      return NS_ERROR_FAILURE;
    }
    file.forget(aResult);
    return NS_OK;
  }
  return NS_ERROR_FAILURE;
}

nsresult RuntimeDirProvider::DefaultProfileDir(nsIFile** aResult) {
  nsCOMPtr<nsIFile> file;
  if (NS_FAILED(NS_GetSpecialDirectory(NS_OS_TEMP_DIR, getter_AddRefs(file))) ||
      NS_FAILED(file->AppendNative("vge-bedrock-profile"_ns))) {
    return NS_ERROR_FAILURE;
  }
  nsresult rv = file->Create(nsIFile::DIRECTORY_TYPE, 0700);
  if (NS_FAILED(rv) && rv != NS_ERROR_FILE_ALREADY_EXISTS) {
    return rv;
  }
  file.forget(aResult);
  return NS_OK;
}

NS_IMETHODIMP
RuntimeDirProvider::GetFiles(const char* aProp,
                             nsISimpleEnumerator** aResult) {
  if (!strcmp(aProp, "ChromeML")) {
    nsCOMArray<nsIFile> dirs;
    nsCOMPtr<nsIFile> file;
    mGreDir->Clone(getter_AddRefs(file));
    file->AppendNative("chrome"_ns);
    dirs.AppendObject(file);
    return NS_NewArrayEnumerator(aResult, dirs, NS_GET_IID(nsIFile));
  }
  return NS_ERROR_FAILURE;
}

JS::Realm* sPageRealm = nullptr;
uint32_t sPageRealmDestroyed = 0;
JS::DestroyRealmCallback sForwardDestroyRealm = nullptr;

void CountDestroyedRealm(JS::GCContext* aGcx, JS::Realm* aRealm) {
  if (aRealm == sPageRealm) {
    sPageRealmDestroyed++;
  }
  if (sForwardDestroyRealm) {
    sForwardDestroyRealm(aGcx, aRealm);
  }
}

const char* FrameTypeName(LayoutFrameType aType) {
  switch (aType) {
#define FRAME_TYPE(ty_, ...)   \
  case LayoutFrameType::ty_: \
    return #ty_;
#include "mozilla/FrameTypeList.h"
#undef FRAME_TYPE
  }
  return "?";
}

void PrintFrameGeometry(Document* aDocument) {
  PresShell* presShell = aDocument->GetPresShell();
  nsIFrame* rootFrame = presShell ? presShell->GetRootFrame() : nullptr;
  if (!rootFrame) {
    printf("no root frame\n");
    return;
  }
  for (nsINode* node = aDocument->GetRootElement(); node;
       node = node->GetNextNode()) {
    Element* element = Element::FromNode(node);
    if (!element) {
      continue;
    }
    nsIFrame* frame = element->GetPrimaryFrame();
    nsAutoCString name;
    CopyUTF16toUTF8(element->LocalName(), name);
    nsAutoString id;
    element->GetId(id);
    if (!id.IsEmpty()) {
      name.Append('#');
      AppendUTF16toUTF8(id, name);
    }
    if (!frame) {
      printf("%s no frame\n", name.get());
      continue;
    }
    nsRect rect = frame->GetRect();
    rect.MoveTo(frame->GetOffsetTo(rootFrame));
    printf("%s frame=%s x=%g y=%g w=%g h=%g\n", name.get(),
           FrameTypeName(frame->Type()),
           nsPresContext::AppUnitsToFloatCSSPixels(rect.x),
           nsPresContext::AppUnitsToFloatCSSPixels(rect.y),
           nsPresContext::AppUnitsToFloatCSSPixels(rect.width),
           nsPresContext::AppUnitsToFloatCSSPixels(rect.height));
  }
}

void ScheduleProfileSave() {
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
  const char* path = PR_GetEnv("VGE_PROFILE");
  if (!path) {
    return;
  }
  const char* delay = PR_GetEnv("VGE_PROFILE_DELAY");
  NS_DelayedDispatchToCurrentThread(
      NS_NewRunnableFunction("VgeProfileSave",
                             [path] { profiler_save_profile_to_file(path); }),
      (delay ? atoi(delay) : 30) * 1000);
#endif
}

void ScheduleMemoryReport() {
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
  const char* path = PR_GetEnv("VGE_MEMORY_REPORT");
  if (!path) {
    return;
  }
  const char* delay = PR_GetEnv("VGE_MEMORY_REPORT_DELAY");
  NS_DelayedDispatchToCurrentThread(
      NS_NewRunnableFunction(
          "VgeMemoryReport",
          [path = nsString(NS_ConvertUTF8toUTF16(path))] {
            nsCOMPtr<nsIMemoryInfoDumper> dumper =
                do_GetService("@mozilla.org/memory-info-dumper;1");
            dumper->DumpMemoryReportsToNamedFile(path, nullptr, nullptr, false,
                                                 false);
          }),
      (delay ? atoi(delay) : 0) * 1000);
#endif
}

void PrintPressureStep(const char* aName) {
  PROCESS_MEMORY_COUNTERS_EX counters = {};
  GetProcessMemoryInfo(GetCurrentProcess(),
                       reinterpret_cast<PROCESS_MEMORY_COUNTERS*>(&counters),
                       sizeof(counters));
  printf("VGEPRESSURE %s ws_mb %zu commit_mb %zu\n", aName,
         counters.WorkingSetSize / 1048576, counters.PrivateUsage / 1048576);
  fflush(stdout);
}

void TrimDevice(RefPtr<ID3D11Device> aDevice) {
  if (!aDevice) {
    return;
  }
  RefPtr<IDXGIDevice3> dxgi;
  if (SUCCEEDED(aDevice->QueryInterface(__uuidof(IDXGIDevice3),
                                        getter_AddRefs(dxgi)))) {
    dxgi->Trim();
  }
}

void RunPressureStep(size_t aStep) {
  constexpr uint32_t kStepDelayMs = 3000;
  switch (aStep) {
    case 0:
      PrintPressureStep("before");
      break;
    case 1:
      if (nsCOMPtr<nsIObserverService> os = mozilla::services::GetObserverService()) {
        os->NotifyObservers(nullptr, "memory-pressure", u"low-memory");
      }
      break;
    case 2:
      PrintPressureStep("after_notify");
      jemalloc_free_dirty_pages();
      break;
    case 3: {
      PrintPressureStep("after_jemalloc");
      auto* manager = mozilla::gfx::DeviceManagerDx::Get();
      TrimDevice(manager->GetCompositorDevice());
      TrimDevice(manager->GetContentDevice());
      TrimDevice(manager->GetCanvasDevice());
      break;
    }
    case 4:
      PrintPressureStep("after_trim");
      SetProcessWorkingSetSize(GetCurrentProcess(), SIZE_T(-1), SIZE_T(-1));
      PrintPressureStep("after_empty_ws");
      break;
    case 5:
      PrintPressureStep("rebound_3s");
      break;
    case 6:
    case 7:
    case 8:
      PrintPressureStep("rebound_later");
      break;
    default:
      return;
  }
  NS_DelayedDispatchToCurrentThread(
      NS_NewRunnableFunction("VgeMemoryPressureStep",
                             [aStep] { RunPressureStep(aStep + 1); }),
      kStepDelayMs);
}

void ScheduleMemoryPressure() {
  const char* delay = PR_GetEnv("VGE_MEMORY_PRESSURE_DELAY");
  if (!delay) {
    return;
  }
  NS_DelayedDispatchToCurrentThread(
      NS_NewRunnableFunction("VgeMemoryPressure", [] { RunPressureStep(0); }),
      atoi(delay) * 1000);
}

class StallProbe final : public nsIThreadObserver {
 public:
  NS_DECL_THREADSAFE_ISUPPORTS

  NS_IMETHOD OnDispatchedEvent() override { return NS_OK; }
  NS_IMETHOD OnProcessNextEvent(nsIThreadInternal*, bool) override {
    mLastTick = GetTickCount64();
    return NS_OK;
  }
  NS_IMETHOD AfterProcessNextEvent(nsIThreadInternal*, bool) override {
    mLastTick = GetTickCount64();
    return NS_OK;
  }

  void Start() {
    DuplicateHandle(GetCurrentProcess(), GetCurrentThread(),
                    GetCurrentProcess(), &mMainThread, 0, FALSE,
                    DUPLICATE_SAME_ACCESS);
    mLastTick = GetTickCount64();
    std::thread([this] { Watch(); }).detach();
  }

 private:
  ~StallProbe() = default;

  static void PrintFrame(uint32_t aFrameNumber, void* aPC, void* aSP,
                         void* aClosure) {
    MozCodeAddressDetails details;
    MozDescribeCodeAddress(aPC, &details);
    char line[512];
    MozFormatCodeAddressDetails(line, sizeof(line), aFrameNumber, aPC,
                                &details);
    printf("stall %s\n", line);
  }

  void Watch() {
    uint64_t reportedTick = 0;
    uint64_t reportedAt = 0;
    for (;;) {
      Sleep(3);
      uint64_t tick = mLastTick;
      uint64_t now = GetTickCount64();
      uint64_t age = now - tick;
      if (age >= 25 && (reportedTick != tick || now - reportedAt >= 500)) {
        reportedTick = tick;
        reportedAt = now;
        printf("stall begin %llums\n", (unsigned long long)age);
        MozStackWalkThread(PrintFrame, 28, nullptr, mMainThread, nullptr);
      }
    }
  }

  std::atomic<uint64_t> mLastTick{0};
  HANDLE mMainThread = nullptr;
};

NS_IMPL_ISUPPORTS(StallProbe, nsIThreadObserver)

class RemoteWindowCloseListener final : public nsIDOMEventListener {
 public:
  NS_DECL_ISUPPORTS
  explicit RemoteWindowCloseListener(nsIAppWindow* aWindow,
                                     dom::CanonicalBrowsingContext* aBC = nullptr)
      : mWindow(aWindow), mBC(aBC) {}
  NS_IMETHOD HandleEvent(dom::Event* aEvent) override {
    if (!aEvent || !mWindow) {
      return NS_OK;
    }
    nsAutoString type;
    aEvent->GetType(type);
    if (type.EqualsLiteral("DOMWindowClose")) {
      nsCOMPtr<nsIBaseWindow> bw = do_QueryInterface(mWindow);
      mWindow = nullptr;
      mBC = nullptr;
      if (bw) {
        bw->Destroy();
      }
      return NS_OK;
    }
    if (mBC && !mBC->IsDiscarded() &&
        (type.EqualsLiteral("DOMTitleChanged") ||
         type.EqualsLiteral("pagetitlechanged"))) {
      if (dom::WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
        nsAutoString title;
        wgp->GetDocumentTitle(title);
        if (!title.IsEmpty()) {
          if (nsCOMPtr<nsIBaseWindow> bw = do_QueryInterface(mWindow)) {
            bw->SetTitle(title);
          }
        }
      }
    }
    return NS_OK;
  }

 private:
  ~RemoteWindowCloseListener() = default;
  nsCOMPtr<nsIAppWindow> mWindow;
  RefPtr<dom::CanonicalBrowsingContext> mBC;
};

NS_IMPL_ISUPPORTS(RemoteWindowCloseListener, nsIDOMEventListener)

class RemoteWindowOpener final : public nsIBrowserDOMWindow {
 public:
  NS_DECL_ISUPPORTS
  NS_DECL_NSIBROWSERDOMWINDOW

  RemoteWindowOpener(dom::CanonicalBrowsingContext* aBC, HWND aHost,
                     uint64_t aViewId, const std::string& aToken)
      : mBC(aBC), mHost(aHost), mViewId(aViewId), mToken(aToken) {}

  void SetBC(dom::CanonicalBrowsingContext* aBC) { mBC = aBC; }

 private:
  ~RemoteWindowOpener() = default;

  nsresult OpenPopupWindow(nsIURI* aURI, nsIOpenWindowInfo* aOpenWindowInfo,
                           Element** aOutFrame,
                           dom::CanonicalBrowsingContext** aOutBC) {
    nsCOMPtr<nsIAppShellService> appShell =
        do_GetService(NS_APPSHELLSERVICE_CONTRACTID);
    uint32_t chromeFlags = nsIWebBrowserChrome::CHROME_ALL |
                           nsIWebBrowserChrome::CHROME_REMOTE_WINDOW;
    if (aOpenWindowInfo) {
      if (RefPtr<dom::BrowsingContext> p = aOpenWindowInfo->GetParent()) {
        if (p->UseRemoteSubframes()) {
          chromeFlags |= nsIWebBrowserChrome::CHROME_FISSION_WINDOW;
        }
        if (p->UsePrivateBrowsing()) {
          chromeFlags |= nsIWebBrowserChrome::CHROME_PRIVATE_WINDOW;
        }
      }
    }
    nsCOMPtr<nsIAppWindow> popupWin;
    if (!appShell ||
        NS_FAILED(appShell->CreateTopLevelWindow(
            nullptr, ChromeShellUri().get(), chromeFlags, 540, 680,
            getter_AddRefs(popupWin))) ||
        !popupWin) {
      return NS_ERROR_FAILURE;
    }
    nsCOMPtr<nsIBaseWindow> bw = do_QueryInterface(popupWin);
    if (bw) {
      bw->SetVisibility(true);
    }
    nsAutoCString spec;
    if (aURI) {
      aURI->GetSpec(spec);
    }
    RefPtr<Element> popupFrame;
    RefPtr<dom::CanonicalBrowsingContext> popupBC = CreateRemoteContentBrowser(
        popupWin, spec.IsEmpty() ? nullptr : spec.get(),
        getter_AddRefs(popupFrame), aOpenWindowInfo);
    if (!popupBC || !popupFrame) {
      if (bw) {
        bw->Destroy();
      }
      return NS_ERROR_FAILURE;
    }
    nsCOMPtr<nsIDocShell> chromeShell;
    popupWin->GetDocShell(getter_AddRefs(chromeShell));
    Document* chromeDoc = chromeShell ? chromeShell->GetDocument() : nullptr;
    if (chromeDoc && chromeDoc->GetWindow()) {
      nsCOMPtr<nsIBrowserDOMWindow> childOpener =
          new RemoteWindowOpener(popupBC, mHost, mViewId, mToken);
      nsGlobalWindowOuter::Cast(chromeDoc->GetWindow())
          ->SetBrowserDOMWindowOuter(childOpener);
      if (dom::BrowserParent* bp = dom::BrowserParent::GetFrom(popupFrame)) {
        bp->SetBrowserDOMWindow(childOpener);
      }
    }
    RefPtr<RemoteWindowCloseListener> listener =
        new RemoteWindowCloseListener(popupWin, popupBC);
    popupFrame->AddSystemEventListener(u"DOMWindowClose"_ns, listener, false,
                                       false);
    popupFrame->AddSystemEventListener(u"DOMTitleChanged"_ns, listener, false,
                                       false);
    popupFrame->AddSystemEventListener(u"pagetitlechanged"_ns, listener, false,
                                       false);
    if (aOutFrame) {
      popupFrame.forget(aOutFrame);
    }
    if (aOutBC) {
      popupBC.forget(aOutBC);
    }
    return NS_OK;
  }

  RefPtr<dom::CanonicalBrowsingContext> mBC;
  HWND mHost;
  uint64_t mViewId;
  std::string mToken;
};

NS_IMPL_ISUPPORTS(RemoteWindowOpener, nsIBrowserDOMWindow)

NS_IMETHODIMP
RemoteWindowOpener::CreateContentWindow(
    nsIURI* aURI, nsIOpenWindowInfo* aOpenWindowInfo, int16_t aWhere, int32_t,
    nsIPrincipal*, nsIPolicyContainer*,
    mozilla::dom::BrowsingContext** aResult) {
  if (aOpenWindowInfo && !aOpenWindowInfo->GetForceNoOpener()) {
    RefPtr<dom::BrowsingContext> parentBC = aOpenWindowInfo->GetParent();
    if (parentBC) {
      RefPtr<dom::CanonicalBrowsingContext> popupBC;
      if (NS_SUCCEEDED(OpenPopupWindow(aURI, aOpenWindowInfo, nullptr,
                                       getter_AddRefs(popupBC))) &&
          popupBC) {
        RefPtr<mozilla::dom::BrowsingContext> bc = popupBC;
        bc.forget(aResult);
        return NS_OK;
      }
      return NS_ERROR_FAILURE;
    }
  }
  if ((aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWWINDOW) &&
      mHost &&
      vge::bedrock::RemotePageLinkOpenTab(mHost, nullptr, mViewId, mToken, aURI,
                                          "foreground")) {
    return NS_ERROR_ABORT;
  }
  RefPtr<mozilla::dom::BrowsingContext> bc = mBC;
  bc.forget(aResult);
  return NS_OK;
}

NS_IMETHODIMP
RemoteWindowOpener::CreateContentWindowInFrame(
    nsIURI* aURI, nsIOpenURIInFrameParams* aParams, int16_t aWhere, int32_t,
    const nsAString&, Element** aResult) {
  if (aWhere == nsIBrowserDOMWindow::OPEN_PRINT_BROWSER) {
    return NS_ERROR_NOT_IMPLEMENTED;
  }
  nsCOMPtr<nsIOpenWindowInfo> openInfo;
  if (aParams) {
    aParams->GetOpenWindowInfo(getter_AddRefs(openInfo));
  }
  if (openInfo && !openInfo->GetForceNoOpener()) {
    RefPtr<dom::BrowsingContext> parentBC = openInfo->GetParent();
    if (parentBC) {
      return OpenPopupWindow(aURI, openInfo, aResult, nullptr);
    }
  }
  if ((aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB_BACKGROUND ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB_FOREGROUND ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWWINDOW) &&
      mHost &&
      vge::bedrock::RemotePageLinkOpenTab(
          mHost, nullptr, mViewId, mToken, aURI,
          aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB_BACKGROUND
              ? "background"
              : "foreground")) {
    return NS_ERROR_ABORT;
  }
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
RemoteWindowOpener::OpenURI(nsIURI* aURI, nsIOpenWindowInfo*, int16_t aWhere,
                            int32_t, nsIPrincipal*, nsIPolicyContainer*,
                            mozilla::dom::BrowsingContext** aResult) {
  if (aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB ||
      aWhere == nsIBrowserDOMWindow::OPEN_NEWWINDOW) {
    if (mHost && vge::bedrock::RemotePageLinkOpenTab(
                     mHost, nullptr, mViewId, mToken, aURI, "foreground")) {
      return NS_ERROR_ABORT;
    }
  }
  RefPtr<mozilla::dom::BrowsingContext> bc = mBC;
  bc.forget(aResult);
  return NS_OK;
}

NS_IMETHODIMP
RemoteWindowOpener::OpenURIInFrame(nsIURI* aURI, nsIOpenURIInFrameParams*,
                                   int16_t aWhere, int32_t, const nsAString&,
                                   Element**) {
  if ((aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWWINDOW) &&
      mHost &&
      vge::bedrock::RemotePageLinkOpenTab(mHost, nullptr, mViewId, mToken, aURI,
                                          "foreground")) {
    return NS_ERROR_ABORT;
  }
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
RemoteWindowOpener::CanClose(bool* aCanClose) {
  *aCanClose = true;
  return NS_OK;
}

NS_IMETHODIMP
RemoteWindowOpener::GetTabCount(uint32_t* aTabCount) {
  *aTabCount = 1;
  return NS_OK;
}

class SingleWindowOpener final : public nsIBrowserDOMWindow {
 public:
  NS_DECL_ISUPPORTS
  NS_DECL_NSIBROWSERDOMWINDOW

  explicit SingleWindowOpener(nsIDocShell* aContent) : mContent(aContent) {}

 private:
  ~SingleWindowOpener() = default;
  nsCOMPtr<nsIDocShell> mContent;
};

NS_IMPL_ISUPPORTS(SingleWindowOpener, nsIBrowserDOMWindow)

NS_IMETHODIMP
SingleWindowOpener::CreateContentWindow(
    nsIURI* aURI, nsIOpenWindowInfo* aOpenWindowInfo, int16_t aWhere,
    int32_t aFlags, nsIPrincipal* aTriggeringPrincipal,
    nsIPolicyContainer* aPolicyContainer,
    mozilla::dom::BrowsingContext** aResult) {
  if ((aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB_BACKGROUND ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWTAB_FOREGROUND ||
       aWhere == nsIBrowserDOMWindow::OPEN_NEWWINDOW) &&
      vge::bedrock::PageLinkOpenTab(aURI, "foreground")) {
    return NS_ERROR_ABORT;
  }
  if (aWhere != nsIBrowserDOMWindow::OPEN_CURRENTWINDOW) {
    return NS_ERROR_ABORT;
  }
  RefPtr<mozilla::dom::BrowsingContext> context =
      mContent->GetBrowsingContext();
  context.forget(aResult);
  return NS_OK;
}

NS_IMETHODIMP
SingleWindowOpener::CreateContentWindowInFrame(
    nsIURI* aURI, nsIOpenURIInFrameParams* aParams, int16_t aWhere,
    int32_t aFlags, const nsAString& aName, Element** aResult) {
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
SingleWindowOpener::OpenURI(nsIURI* aURI, nsIOpenWindowInfo* aOpenWindowInfo,
                            int16_t aWhere, int32_t aFlags,
                            nsIPrincipal* aTriggeringPrincipal,
                            nsIPolicyContainer* aPolicyContainer,
                            mozilla::dom::BrowsingContext** aResult) {
  return CreateContentWindow(aURI, aOpenWindowInfo, aWhere, aFlags,
                             aTriggeringPrincipal, aPolicyContainer, aResult);
}

NS_IMETHODIMP
SingleWindowOpener::OpenURIInFrame(nsIURI* aURI,
                                   nsIOpenURIInFrameParams* aParams,
                                   int16_t aWhere, int32_t aFlags,
                                   const nsAString& aName, Element** aResult) {
  return NS_ERROR_NOT_IMPLEMENTED;
}

NS_IMETHODIMP
SingleWindowOpener::CanClose(bool* aResult) {
  *aResult = true;
  return NS_OK;
}

NS_IMETHODIMP
SingleWindowOpener::GetTabCount(uint32_t* aResult) {
  *aResult = 1;
  return NS_OK;
}

class BedrockXulBrowserWindow final : public nsIXULBrowserWindow {
 public:
  NS_DECL_ISUPPORTS

  explicit BedrockXulBrowserWindow(Document* aDocument)
      : mDocument(do_GetWeakReference(aDocument)) {}

  NS_IMETHOD SetOverLink(const nsAString& aLink) override { return NS_OK; }

  NS_IMETHOD ShowTooltip(int32_t aX, int32_t aY, const nsAString& aTooltip,
                         const nsAString& aDirection,
                         Element* aBrowser) override {
    nsCOMPtr<Document> doc = do_QueryReferent(mDocument);
    if (!doc || aTooltip.IsEmpty()) {
      return NS_OK;
    }
    RefPtr<Element> tip = doc->GetElementById(u"VgeContentTooltip"_ns);
    if (!tip) {
      RefPtr<Element> popupSet = doc->GetElementById(u"mainPopupSet"_ns);
      if (!popupSet) {
        popupSet = doc->CreateElem(u"popupset"_ns, nullptr, kNameSpaceID_XUL);
        popupSet->SetAttribute(u"id"_ns, u"mainPopupSet"_ns, nullptr,
                               IgnoreErrors());
        if (Element* root = doc->GetRootElement()) {
          root->AppendChildTo(popupSet, true, IgnoreErrors());
        }
      }
      tip = doc->CreateElem(u"tooltip"_ns, nullptr, kNameSpaceID_XUL);
      tip->SetAttribute(u"id"_ns, u"VgeContentTooltip"_ns, nullptr,
                        IgnoreErrors());
      tip->SetAttribute(
          u"style"_ns,
          u"padding:4px 8px;font:12px system-ui,sans-serif;max-width:420px;"
          u"white-space:pre-wrap;background:Canvas;color:CanvasText;"
          u"border:1px solid GrayText;border-radius:4px"_ns,
          nullptr, IgnoreErrors());
      popupSet->AppendChildTo(tip, true, IgnoreErrors());
    }
    tip->SetTextContent(aTooltip, IgnoreErrors());
    if (!aDirection.IsEmpty()) {
      tip->SetAttribute(u"dir"_ns, aDirection, nullptr, IgnoreErrors());
    }
    if (nsXULPopupManager* pm = nsXULPopupManager::GetInstance()) {
      if (pm->IsPopupOpen(tip)) {
        pm->HidePopup(tip, {});
      }
      pm->ShowTooltipAtScreen(tip, nullptr, LayoutDeviceIntPoint(aX, aY));
    }
    return NS_OK;
  }

  NS_IMETHOD HideTooltip() override {
    nsCOMPtr<Document> doc = do_QueryReferent(mDocument);
    if (!doc) {
      return NS_OK;
    }
    if (RefPtr<Element> tip = doc->GetElementById(u"VgeContentTooltip"_ns)) {
      if (nsXULPopupManager* pm = nsXULPopupManager::GetInstance()) {
        pm->HidePopup(tip, {});
      }
    }
    return NS_OK;
  }

 private:
  ~BedrockXulBrowserWindow() = default;
  nsWeakPtr mDocument;
};

NS_IMPL_ISUPPORTS(BedrockXulBrowserWindow, nsIXULBrowserWindow)

void RegisterToolkitActors(dom::JSActorService* aActorSvc) {
  if (!aActorSvc) {
    return;
  }
  {
    dom::ProcessActorOptions opts;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/ContentPrefServiceParent.sys.mjs"_ns);
    opts.mChild.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/ContentPrefServiceChild.sys.mjs"_ns);
    IgnoredErrorResult rv;
    aActorSvc->RegisterProcessActor("ContentPrefs"_ns, opts, rv);
  }
  {
    dom::ProcessActorOptions opts;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/AsyncPrefs.sys.mjs"_ns);
    opts.mChild.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/AsyncPrefs.sys.mjs"_ns);
    IgnoredErrorResult rv;
    aActorSvc->RegisterProcessActor("AsyncPrefs"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mIncludeChrome = true;
    opts.mSafeForUntrustedWebProcess = true;
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/UAWidgetsChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"UAWidgetSetupOrChange"_ns;
    events.Entries().AppendElement()->mKey = u"UAWidgetTeardown"_ns;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("UAWidgets"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mIncludeChrome = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeSelectParent.sys.mjs"_ns);
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/SelectChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"mozshowdropdown"_ns;
    events.Entries().AppendElement()->mKey = u"mozshowdropdown-sourcetouch"_ns;
    auto hide = events.Entries().AppendElement();
    hide->mKey = u"mozhidedropdown"_ns;
    hide->mValue.mMozSystemGroup = true;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("Select"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mIncludeChrome = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeDateTimePickerParent.sys.mjs"_ns);
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/DateTimePickerChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"MozOpenDateTimePicker"_ns;
    events.Entries().AppendElement()->mKey = u"MozCloseDateTimePicker"_ns;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("DateTimePicker"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mIncludeChrome = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeColorPickerParent.sys.mjs"_ns);
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/ColorPickerChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"MozOpenColorPicker"_ns;
    events.Entries().AppendElement()->mKey = u"MozCloseColorPicker"_ns;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("ColorPicker"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeAutoCompleteParent.sys.mjs"_ns);
    opts.mChild.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeAutoCompleteChild.sys.mjs"_ns);
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("AutoComplete"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeFormHistoryParent.sys.mjs"_ns);
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "resource://gre/actors/FormHistoryChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"DOMFormBeforeSubmit"_ns;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("FormHistory"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "resource://gre/modules/VgeFormValidationParent.sys.mjs"_ns);
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "resource://gre/modules/VgeFormValidationChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    events.Entries().AppendElement()->mKey = u"MozInvalidForm"_ns;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("FormValidation"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mSafeForUntrustedWebProcess = true;
    auto& child = opts.mChild.Construct();
    child.mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/KeyPressEventModelCheckerChild.sys.mjs"_ns);
    auto& events = child.mEvents.Construct();
    auto ev = events.Entries().AppendElement();
    ev->mKey = u"CheckKeyPressEventModel"_ns;
    ev->mValue.mCapture = true;
    ev->mValue.mMozSystemGroup = true;
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("KeyPressEventModelChecker"_ns, opts, rv);
  }
  {
    dom::WindowActorOptions opts;
    opts.mAllFrames = true;
    opts.mSafeForUntrustedWebProcess = true;
    opts.mParent.Construct().mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/ControllersParent.sys.mjs"_ns);
    opts.mChild.Construct().mEsModuleURI.Construct(
        "moz-src:///toolkit/actors/ControllersChild.sys.mjs"_ns);
    IgnoredErrorResult rv;
    aActorSvc->RegisterWindowActor("Controllers"_ns, opts, rv);
  }
}

}  // namespace

nsCOMPtr<nsIURI> ChromeShellUri() {
  nsCOMPtr<nsIURI> uri;
  NS_NewURI(getter_AddRefs(uri), "about:blank"_ns);
  return uri;
}

RefPtr<dom::CanonicalBrowsingContext> CreateRemoteContentBrowser(
    nsIAppWindow* aWindow, const char* aInitialUrl, Element** aFrame,
    nsIOpenWindowInfo* aOpenWindowInfo) {
  nsCOMPtr<nsIDocShell> chromeShell;
  aWindow->GetDocShell(getter_AddRefs(chromeShell));
  SpinEventLoopUntil("vge-bedrock-chrome-shell"_ns, [&] {
    Document* document = chromeShell->GetDocument();
    return document && document->GetPresShell() && document->GetBody() &&
           document->GetReadyStateEnum() == Document::READYSTATE_COMPLETE;
  });
  RefPtr<Document> chromeDocument = chromeShell->GetDocument();
  nsCOMPtr<nsIXULBrowserWindow> xulBrowserWin =
      new BedrockXulBrowserWindow(chromeDocument);
  aWindow->SetXULBrowserWindow(xulBrowserWin);
  IgnoredErrorResult attributeError;
  chromeDocument->GetRootElement()->SetAttribute(
      u"style"_ns, u"background-color:Canvas;color-scheme:light dark"_ns,
      nullptr, attributeError);
  RefPtr<Element> frame =
      chromeDocument->CreateElem(u"browser"_ns, nullptr, kNameSpaceID_XUL);
  frame->SetAttribute(u"type"_ns, u"content"_ns, nullptr, attributeError);
  frame->SetAttribute(u"remote"_ns, u"true"_ns, nullptr, attributeError);
  frame->SetAttribute(u"maychangeremoteness"_ns, u"true"_ns, nullptr,
                      attributeError);
  if (!aOpenWindowInfo) {
    if (aInitialUrl && _strnicmp(aInitialUrl, "file:", 5) == 0) {
      frame->SetAttribute(u"remoteType"_ns, u"file"_ns, nullptr,
                          attributeError);
    }
    if (const char* ucid = PR_GetEnv("VGE_USER_CONTEXT_ID")) {
      if (*ucid) {
        frame->SetAttribute(u"usercontextid"_ns, NS_ConvertUTF8toUTF16(ucid),
                            nullptr, attributeError);
      }
    }
  } else {
    frame->SetAttribute(u"nodefaultsrc"_ns, u"true"_ns, nullptr,
                        attributeError);
    if (auto* xulFrame = dom::XULFrameElement::FromNode(frame)) {
      xulFrame->SetOpenWindowInfo(aOpenWindowInfo);
    }
  }
  frame->SetAttribute(
      u"style"_ns,
      u"position:fixed;left:0;top:0;width:100%;height:100%;border:0"_ns,
      nullptr, attributeError);
  RefPtr<Element> body = chromeDocument->GetBody();
  body->AppendChildTo(frame, true, IgnoreErrors());
  chromeDocument->FlushPendingNotifications(FlushType::Layout);
  RefPtr<nsFrameLoaderOwner> owner = do_QueryObject(frame);
  RefPtr<nsFrameLoader> loader = owner ? owner->GetFrameLoader() : nullptr;
  if (!loader) {
    printf("e10s: no frame loader on XUL <browser>\n");
    return nullptr;
  }
  RefPtr<dom::BrowsingContext> bc = loader->GetBrowsingContext();
  RefPtr<dom::CanonicalBrowsingContext> canonical =
      bc ? bc->Canonical() : nullptr;
  if (!canonical) {
    printf("e10s: no CanonicalBrowsingContext on XUL <browser>\n");
    return nullptr;
  }
  if (!canonical->GetSessionHistory()) {
    canonical->InitSessionHistory();
  }
  canonical->SetExplicitActive(dom::ExplicitActiveStatus::Active,
                               IgnoreErrors());
  nsCOMPtr<nsIFocusManager> focusManager =
      do_GetService("@mozilla.org/focus-manager;1");
  focusManager->SetFocus(frame, nsIFocusManager::FLAG_NOSCROLL);
  if (aFrame) {
    frame.forget(aFrame);
  }
  return canonical;
}

already_AddRefed<nsIDocShell> CreateContentDocShell(nsIAppWindow* aWindow,
                                                    Element** aFrame) {
  nsCOMPtr<nsIDocShell> chromeShell;
  aWindow->GetDocShell(getter_AddRefs(chromeShell));
  SpinEventLoopUntil("vge-bedrock-chrome-shell"_ns, [&] {
    Document* document = chromeShell->GetDocument();
    return document && document->GetPresShell() && document->GetBody() &&
           document->GetReadyStateEnum() == Document::READYSTATE_COMPLETE;
  });
  RefPtr<Document> chromeDocument = chromeShell->GetDocument();
  nsCOMPtr<nsIXULBrowserWindow> xulBrowserWin =
      new BedrockXulBrowserWindow(chromeDocument);
  aWindow->SetXULBrowserWindow(xulBrowserWin);
  IgnoredErrorResult attributeError;
  chromeDocument->GetRootElement()->SetAttribute(
      u"style"_ns, u"background-color:Canvas;color-scheme:light dark"_ns,
      nullptr, attributeError);
  RefPtr<Element> frame = chromeDocument->CreateHTMLElement(nsGkAtoms::iframe);
  frame->SetAttribute(u"type"_ns, u"content"_ns, nullptr, attributeError);
  frame->SetAttribute(
      u"style"_ns,
      u"position:fixed;left:0;top:0;width:100%;height:100%;border:0"_ns,
      nullptr, attributeError);
  RefPtr<Element> body = chromeDocument->GetBody();
  body->AppendChildTo(frame, true, IgnoreErrors());
  chromeDocument->FlushPendingNotifications(FlushType::Layout);
  RefPtr<nsFrameLoaderOwner> owner = do_QueryObject(frame);
  RefPtr<nsFrameLoader> loader = owner->GetFrameLoader();
  nsCOMPtr<nsIDocShell> content = loader->GetDocShell(IgnoreErrors());
  content->GetBrowsingContext()->InitSessionHistory();
  content->GetBrowsingContext()->SetExplicitActive(
      dom::ExplicitActiveStatus::Active, IgnoreErrors());
  nsCOMPtr<nsIBrowserDOMWindow> opener = new SingleWindowOpener(content);
  nsGlobalWindowOuter::Cast(chromeDocument->GetWindow())
      ->SetBrowserDOMWindowOuter(opener);
  nsCOMPtr<nsIFocusManager> focusManager =
      do_GetService("@mozilla.org/focus-manager;1");
  focusManager->SetFocus(frame, nsIFocusManager::FLAG_NOSCROLL);
  if (aFrame) {
    frame.forget(aFrame);
  }
  return content.forget();
}

namespace {

HWND HostReceiver(HWND aOwn) {
  if (const char* text = PR_GetEnv("VGE_HOST_HWND")) {
    HWND receiver = reinterpret_cast<HWND>(
        static_cast<uintptr_t>(strtoull(text, nullptr, 16)));
    if (::IsWindow(receiver)) {
      return receiver;
    }
  }
  return ::GetParent(aOwn);
}

bool EmbedIntoParentWindow(nsIWidget* aWidget, HWND aParent) {
  HWND own = aWidget ? static_cast<HWND>(aWidget->GetNativeData(NS_NATIVE_WINDOW))
                     : nullptr;
  if (!aParent || !own || !::IsWindow(aParent)) {
    return false;
  }
  LONG_PTR style = ::GetWindowLongPtrW(own, GWL_STYLE);
  style &= ~(WS_POPUP | WS_CAPTION | WS_THICKFRAME | WS_SYSMENU |
             WS_MINIMIZEBOX | WS_MAXIMIZEBOX);
  style |= WS_CHILD | WS_CLIPSIBLINGS;
  ::SetWindowLongPtrW(own, GWL_STYLE, style);
  LONG_PTR exStyle = ::GetWindowLongPtrW(own, GWL_EXSTYLE);
  exStyle &= ~(WS_EX_APPWINDOW | WS_EX_WINDOWEDGE | WS_EX_DLGMODALFRAME);
  ::SetWindowLongPtrW(own, GWL_EXSTYLE, exStyle);
  ::SetParent(own, aParent);
  RECT client = {};
  ::GetClientRect(aParent, &client);
  ::SetWindowPos(own, nullptr, -client.right - 1, -client.bottom - 1,
                 client.right, client.bottom,
                 SWP_NOZORDER | SWP_FRAMECHANGED | SWP_NOACTIVATE);
  printf("embed: window %p in %p\n", static_cast<void*>(own),
         static_cast<void*>(aParent));
  return true;
}

bool EmbedIntoHostWindow(nsIWidget* aWidget) {
  const char* parentText = PR_GetEnv("VGE_PARENT_HWND");
  if (!parentText) {
    return false;
  }
  HWND parent = reinterpret_cast<HWND>(
      static_cast<uintptr_t>(strtoull(parentText, nullptr, 16)));
  if (!EmbedIntoParentWindow(aWidget, parent)) {
    printf("embed: bad parent window %s\n", parentText);
    return false;
  }
  return true;
}

class EmbeddedWindowReveal final : public nsIObserver {
 public:
  NS_DECL_ISUPPORTS

  static void Start(nsIWidget* aWidget, nsIAppWindow* aWindow,
                    HWND aHost = nullptr, uint64_t aViewId = 0) {
    HWND own = static_cast<HWND>(aWidget->GetNativeData(NS_NATIVE_WINDOW));
    nsCOMPtr<nsIDocShell> shell;
    aWindow->GetDocShell(getter_AddRefs(shell));
    nsCOMPtr<nsPIDOMWindowOuter> chromeWindow = shell ? shell->GetWindow()
                                                      : nullptr;
    nsCOMPtr<nsIObserverService> service = services::GetObserverService();
    if (!own || !chromeWindow || !service) {
      return;
    }
    RefPtr<EmbeddedWindowReveal> reveal =
        new EmbeddedWindowReveal(own, chromeWindow, aHost, aViewId);
    service->AddObserver(reveal, "widget-first-composite", false);
  }

  NS_IMETHOD Observe(nsISupports* aSubject, const char* aTopic,
                     const char16_t* aData) override {
    nsCOMPtr<nsPIDOMWindowOuter> window = do_QueryInterface(aSubject);
    if (window != mChromeWindow) {
      return NS_OK;
    }
    ::SetPropW(mWindow, L"VgeFirstFrame", reinterpret_cast<HANDLE>(1));
    ::PostMessageW(mHost ? mHost : HostReceiver(mWindow),
                   ::RegisterWindowMessageW(L"VgeFirstFrame"),
                   reinterpret_cast<WPARAM>(mWindow),
                   static_cast<LPARAM>(mViewId));
    if (nsCOMPtr<nsIObserverService> service =
            services::GetObserverService()) {
      service->RemoveObserver(this, "widget-first-composite");
    }
    return NS_OK;
  }

 private:
  EmbeddedWindowReveal(HWND aWindow, nsPIDOMWindowOuter* aChromeWindow,
                       HWND aHost, uint64_t aViewId)
      : mWindow(aWindow),
        mChromeWindow(aChromeWindow),
        mHost(aHost),
        mViewId(aViewId) {}
  ~EmbeddedWindowReveal() = default;

  HWND mWindow;
  nsCOMPtr<nsPIDOMWindowOuter> mChromeWindow;
  HWND mHost;
  uint64_t mViewId;
};

NS_IMPL_ISUPPORTS(EmbeddedWindowReveal, nsIObserver)

int RunWindow(const char* aUrl, int aWidth, int aHeight) {
  nsCOMPtr<nsIAppShellService> appShell =
      do_GetService(NS_APPSHELLSERVICE_CONTRACTID);
  nsCOMPtr<nsIAppWindow> window;
  if (NS_FAILED(appShell->CreateTopLevelWindow(
          nullptr, ChromeShellUri().get(), nsIWebBrowserChrome::CHROME_ALL,
          aWidth, aHeight,
          getter_AddRefs(window)))) {
    printf("CreateTopLevelWindow failed\n");
    return 1;
  }
  nsCOMPtr<nsIBaseWindow> baseWindow = do_QueryInterface(window);
  nsCOMPtr<nsIWidget> mainWidget;
  baseWindow->GetMainWidget(getter_AddRefs(mainWidget));
  if (mainWidget) {
    SetColdMemoryWindow(mainWidget->GetNativeData(NS_NATIVE_WINDOW));
  }
  const bool embedded = mainWidget && EmbedIntoHostWindow(mainWidget);
  if (!embedded) {
    SetColdMemoryViewActive(true);
  }
  baseWindow->SetVisibility(true);
  if (embedded) {
    EmbeddedWindowReveal::Start(mainWidget, window);
  } else if (mainWidget) {
    mainWidget->SetFocus(nsIWidget::Raise::Yes, dom::CallerType::System);
  }
  const bool isShell = PR_GetEnv("VGE_SHELL") != nullptr;
  const char* envE10s = PR_GetEnv("VGE_E10S");
  const bool e10sMode =
      !isShell && envE10s && strcmp(envE10s, "0") != 0 && *envE10s != '\0';

  nsCOMPtr<nsIURI> uri;
  if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), aUrl))) {
    printf("bad page url %s\n", aUrl);
    return 1;
  }
  auto isAllowedAbout = [&](nsIURI* aUri) {
    if (!aUri->SchemeIs("about")) {
      return false;
    }
    nsAutoCString spec;
    return NS_SUCCEEDED(aUri->GetSpec(spec)) &&
           spec.EqualsLiteral("about:blank");
  };
  if (!isShell && !uri->SchemeIs("http") && !uri->SchemeIs("https") &&
      !uri->SchemeIs("file") && !isAllowedAbout(uri)) {
    printf("blocked url scheme %s\n", aUrl);
    return 1;
  }
  dom::LoadURIOptions options;
  if (!isShell && (uri->SchemeIs("http") || uri->SchemeIs("https"))) {
    options.mTriggeringPrincipal = NullPrincipal::CreateWithoutOriginAttributes();
  } else {
    options.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
  }

  nsCOMPtr<nsIDocShell> docShell;
  RefPtr<dom::CanonicalBrowsingContext> remoteBC;
  if (e10sMode) {
    RefPtr<Element> browserEl;
    remoteBC = CreateRemoteContentBrowser(window, aUrl, getter_AddRefs(browserEl));
    if (!remoteBC) {
      printf("e10s: CreateRemoteContentBrowser failed\n");
      return 1;
    }
    if (browserEl) {
      RefPtr<RemoteWindowCloseListener> closeListener =
          new RemoteWindowCloseListener(window);
      browserEl->AddSystemEventListener(u"DOMWindowClose"_ns, closeListener,
                                        false, false);
    }
    if (const char* defaultLoadFlags = PR_GetEnv("VGE_DEFAULT_LOAD_FLAGS")) {
      (void)remoteBC->SetDefaultLoadFlags(
          uint32_t(strtoul(defaultLoadFlags, nullptr, 16)));
    }
    IgnoredErrorResult loadErr;
    remoteBC->LoadURI(uri, options, loadErr);
    if (loadErr.Failed()) {
      printf("e10s: CanonicalBrowsingContext::LoadURI failed\n");
      return 1;
    }
    printf("stage: window open (e10s remote content)\n");
  } else {
    docShell = CreateContentDocShell(window);
    if (embedded) {
      nsCOMPtr<nsIDocShell> chromeShell;
      window->GetDocShell(getter_AddRefs(chromeShell));
      HWND own = static_cast<HWND>(mainWidget->GetNativeData(NS_NATIVE_WINDOW));
      if (chromeShell && chromeShell->GetDocument()) {
        vge::bedrock::StartPageLink(HostReceiver(own), own, docShell,
                                    chromeShell->GetDocument(), isShell);
      }
    }
    if (const char* defaultLoadFlags = PR_GetEnv("VGE_DEFAULT_LOAD_FLAGS")) {
      (void)docShell->GetBrowsingContext()->SetDefaultLoadFlags(
          uint32_t(strtoul(defaultLoadFlags, nullptr, 16)));
    }
    nsCOMPtr<nsIWebNavigation> navigation = do_QueryInterface(docShell);
    if (NS_FAILED(navigation->LoadURI(uri, options))) {
      printf("LoadURI failed\n");
      return 1;
    }
    printf("stage: window open\n");
  }
  if (PR_GetEnv("VGE_STALL_PROBE")) {
    RefPtr<StallProbe> probe = new StallProbe();
    nsCOMPtr<nsIThreadInternal> mainThread =
        do_QueryInterface(NS_GetCurrentThread());
    mainThread->AddObserver(probe);
    probe->Start();
    probe.forget().leak();
  }
  bool reported = false;
  SpinEventLoopUntil("vge-bedrock-window"_ns, [&] {
    nsCOMPtr<nsIDocShell> current;
    window->GetDocShell(getter_AddRefs(current));
    if (!current) {
      return true;
    }
    if (remoteBC) {
      if (remoteBC->IsDiscarded()) {
        return true;
      }
      if (!reported) {
        if (dom::WindowGlobalParent* wgp = remoteBC->GetCurrentWindowGlobal()) {
          nsCOMPtr<nsIURI> curUri = wgp->GetDocumentURI();
          if (curUri && !NS_IsAboutBlank(curUri)) {
            reported = true;
            nsAutoString title;
            wgp->GetDocumentTitle(title);
            printf("stage: e10s remote page active, title: %s, osPid: %d\n",
                   NS_ConvertUTF16toUTF8(title).get(),
                   int(wgp->OsPid()));
          }
        }
      }
      return false;
    }
    Document* document = docShell->GetDocument();
    if (!reported && document &&
        document->GetReadyStateEnum() == Document::READYSTATE_COMPLETE &&
        !NS_IsAboutBlank(document->GetDocumentURI())) {
      reported = true;
      nsAutoString title;
      document->GetTitle(title);
      printf("stage: window page loaded, title: %s\n",
             NS_ConvertUTF16toUTF8(title).get());
      PrintFrameGeometry(document);
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
      if (const char* probePath = PR_GetEnv("VGE_FRAME_PROBE")) {
        nsCOMPtr<nsIFile> probeFile;
        nsCOMPtr<nsIInputStream> probeStream;
        nsCString probeSource;
        if (NS_SUCCEEDED(XRE_GetFileFromPath(probePath,
                                             getter_AddRefs(probeFile))) &&
            NS_SUCCEEDED(NS_NewLocalFileInputStream(
                getter_AddRefs(probeStream), probeFile)) &&
            NS_SUCCEEDED(
                NS_ConsumeStream(probeStream, UINT32_MAX, probeSource))) {
          RefPtr<Element> script =
              document->CreateHTMLElement(nsGkAtoms::script);
          script->SetTextContent(NS_ConvertUTF8toUTF16(probeSource),
                                 IgnoreErrors());
          document->GetRootElement()->AppendChildTo(script, true,
                                                    IgnoreErrors());
        }
      }
#endif
      ScheduleMemoryReport();
  ScheduleMemoryPressure();
  StartColdMemoryManager();
      ScheduleAllocTraceReport();
      ScheduleGpuTraceReport();
      ScheduleProfileSave();
      gfx::gfxConfig::ForEachFeature(
          [](const char* aName, const char* aDescription,
             gfx::FeatureState& aFeature) {
            printf("gfx feature %s: %s %s\n", aName,
                   gfx::FeatureStatusToString(aFeature.GetValue()),
                   aFeature.GetFailureMessage() ? aFeature.GetFailureMessage()
                                                : "");
          });
    }
    return false;
  });
  if (nsCOMPtr<nsIBaseWindow> content = do_QueryInterface(docShell)) {
    content->Destroy();
  }
  docShell = nullptr;
  baseWindow->Destroy();
  return 0;
}

int RunLayoutTest(const char* aPagePath, int aWidth, int aHeight) {
  nsCOMPtr<nsIAppShellService> appShell =
      do_GetService(NS_APPSHELLSERVICE_CONTRACTID);
  nsCOMPtr<nsIAppWindow> window;
  if (NS_FAILED(appShell->CreateTopLevelWindow(
          nullptr, ChromeShellUri().get(), nsIWebBrowserChrome::CHROME_ALL,
          aWidth, aHeight,
          getter_AddRefs(window)))) {
    printf("CreateTopLevelWindow failed\n");
    return 1;
  }
  printf("stage: window\n");
  nsCOMPtr<nsIBaseWindow> baseWindow = do_QueryInterface(window);
  baseWindow->SetVisibility(true);
  nsCOMPtr<nsIDocShell> docShell = CreateContentDocShell(window);

  nsCOMPtr<nsIURI> uri;
  if (!strncmp(aPagePath, "http", 4)) {
    if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), aPagePath))) {
      printf("bad page url %s\n", aPagePath);
      return 1;
    }
  } else {
    nsCOMPtr<nsIFile> pageFile;
    if (NS_FAILED(XRE_GetFileFromPath(aPagePath, getter_AddRefs(pageFile)))) {
      printf("bad page path %s\n", aPagePath);
      return 1;
    }
    NS_NewFileURI(getter_AddRefs(uri), pageFile);
  }

  dom::LoadURIOptions options;
  options.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
  nsCOMPtr<nsIWebNavigation> navigation = do_QueryInterface(docShell);
  if (NS_FAILED(navigation->LoadURI(uri, options))) {
    printf("LoadURI failed\n");
    return 1;
  }

  RefPtr<Document> document;
  SpinEventLoopUntil("vge-bedrock-layout-test"_ns, [&] {
    document = docShell->GetDocument();
    if (!document) {
      return false;
    }
    bool equals = false;
    return NS_SUCCEEDED(document->GetDocumentURI()->EqualsExceptRef(uri, &equals)) &&
           equals &&
           document->GetReadyStateEnum() == Document::READYSTATE_COMPLETE;
  });

  nsAutoString pageTitle;
  document->GetTitle(pageTitle);
  printf("stage: page loaded, title: %s\n",
         NS_ConvertUTF16toUTF8(pageTitle).get());
  TimeStamp waitStart = TimeStamp::Now();
  SpinEventLoopUntil("vge-bedrock-page-done"_ns, [&] {
    Element* root = document->GetRootElement();
    return (root && root->HasAttribute(u"data-vge-done"_ns)) ||
           (TimeStamp::Now() - waitStart).ToSeconds() > 5.0;
  });
  Element* root = document->GetRootElement();
  bool pageDone = root && root->HasAttribute(u"data-vge-done"_ns);
  printf("stage: page %s\n", pageDone ? "done" : "timed out");
  nsAutoString pageFailures;
  if (root) {
    root->GetAttribute(u"data-vge-failures"_ns, pageFailures);
  }
  bool pagePassed = pageDone && root->HasAttribute(u"data-vge-failures"_ns) &&
                    pageFailures.IsEmpty();
  printf("page checks: %s\n",
         pagePassed ? "passed" : NS_ConvertUTF16toUTF8(pageFailures).get());
  document->FlushPendingNotifications(FlushType::Layout);
  PrintFrameGeometry(document);
  const bool standPassed =
      !PR_GetEnv("VGE_WRAPPER_STAND") || RunWrapperStand(document);

  nsJSContext::GarbageCollectNow(JS::GCReason::API);
  TimeStamp liveCycleCollectStart = TimeStamp::Now();
  nsJSContext::CycleCollectNow(CCReason::API);
  printf("cycle collection with live page: %.1f ms\n",
         (TimeStamp::Now() - liveCycleCollectStart).ToMilliseconds());
  bool expectsFinalization =
      root && root->HasAttribute(u"data-vge-expect-finalization"_ns);
  TimeStamp cleanupStart = TimeStamp::Now();
  SpinEventLoopUntil("vge-bedrock-finalization-cleanup"_ns, [&] {
    Element* element = document->GetRootElement();
    return !expectsFinalization ||
           (element && element->HasAttribute(u"data-vge-finalized"_ns)) ||
           (TimeStamp::Now() - cleanupStart).ToSeconds() > 5.0;
  });
  nsAutoString finalized;
  root = document->GetRootElement();
  bool finalizationRan = root && root->HasAttribute(u"data-vge-finalized"_ns);
  if (finalizationRan) {
    root->GetAttribute(u"data-vge-finalized"_ns, finalized);
    printf("finalization registry cleanup: ran, held value %s\n",
           NS_ConvertUTF16toUTF8(finalized).get());
  } else {
    printf("finalization registry cleanup: did not run\n");
  }

  JSContext* cx = dom::danger::GetJSContext();
  sPageRealm = JS::GetObjectRealmOrNull(
      document->GetScopeObject()->GetGlobalJSObjectPreserveColor());
  sForwardDestroyRealm = JS_GetRuntime(cx)->destroyRealmCallback;
  JS::SetDestroyRealmCallback(cx, CountDestroyedRealm);

  root = nullptr;
  document = nullptr;
  navigation = nullptr;
  docShell = nullptr;
  baseWindow->Destroy();
  baseWindow = nullptr;
  window = nullptr;
  printf("stage: window closed\n");
  for (int round = 0; round < 10 && !sPageRealmDestroyed; round++) {
    printf("stage: collect round %d\n", round);
    NS_ProcessPendingEvents(nullptr, PR_MillisecondsToInterval(100));
    nsJSContext::GarbageCollectNow(JS::GCReason::API);
    TimeStamp cycleCollectStart = TimeStamp::Now();
    nsJSContext::CycleCollectNow(CCReason::API);
    printf("cycle collection: %.1f ms\n",
           (TimeStamp::Now() - cycleCollectStart).ToMilliseconds());
    nsJSContext::GarbageCollectNow(JS::GCReason::API);
  }
  bool listed = false;
  for (JS::Realm* realm : JS_GetRuntime(cx)->realms) {
    listed = listed || realm == sPageRealm;
  }
  printf("page realm destroy callbacks: %u\n", sPageRealmDestroyed);
  printf("page realm still listed: %s\n", listed ? "yes" : "no");
  bool remotePage = !strncmp(aPagePath, "http", 4);
  bool passed = standPassed && (remotePage || pagePassed) &&
                (!expectsFinalization || finalizationRan) &&
                sPageRealmDestroyed && !listed;
  printf("test result: %s\n", passed ? "PASS" : "FAIL");
  return passed ? 0 : 1;
}

}

}

static void* sSandboxBrokerServices = nullptr;

extern "C" MOZ_EXPORT void VgeBedrock_SetSandboxBrokerServices(
    void* aBrokerServices) {
  sSandboxBrokerServices = aBrokerServices;
}

namespace vge::bedrock {

using namespace mozilla;
using namespace mozilla::dom;

struct E10sHostedTab {
  uint64_t viewId = 0;
  nsCOMPtr<nsIAppWindow> window;
  RefPtr<dom::CanonicalBrowsingContext> bc;
  void* pageLink = nullptr;
};

struct E10sHostState {
  HWND hostHwnd = nullptr;
  HWND controlHwnd = nullptr;
  std::string token;
  bool shutdown = false;
  std::atomic<uint64_t> preconnectEpoch{0};
  std::unordered_map<uint64_t, E10sHostedTab> tabs;
};

E10sHostState* sE10sHost = nullptr;

bool ConstantTimeStrMatch(const nsACString& aLeft, const std::string& aRight) {
  if (aLeft.Length() != aRight.size() || aRight.empty()) {
    return false;
  }
  unsigned char diff = 0;
  const char* l = aLeft.BeginReading();
  for (size_t i = 0; i < aRight.size(); ++i) {
    diff |= static_cast<unsigned char>(l[i] ^ aRight[i]);
  }
  return diff == 0;
}

void CreateHostedE10sTab(uint64_t aViewId, HWND aParent,
                         const nsACString& aUrl) {
  if (!sE10sHost || sE10sHost->shutdown || !aParent || !::IsWindow(aParent)) {
    return;
  }
  nsCOMPtr<nsIAppShellService> appShell =
      do_GetService(NS_APPSHELLSERVICE_CONTRACTID);
  nsCOMPtr<nsIAppWindow> window;
  if (!appShell ||
      NS_FAILED(appShell->CreateTopLevelWindow(
          nullptr, ChromeShellUri().get(),
          nsIWebBrowserChrome::CHROME_ALL |
              nsIWebBrowserChrome::CHROME_REMOTE_WINDOW,
          1280, 800, getter_AddRefs(window)))) {
    return;
  }
  nsCOMPtr<nsIBaseWindow> baseWindow = do_QueryInterface(window);
  nsCOMPtr<nsIWidget> mainWidget;
  baseWindow->GetMainWidget(getter_AddRefs(mainWidget));
  if (!mainWidget || !EmbedIntoParentWindow(mainWidget, aParent)) {
    baseWindow->Destroy();
    return;
  }
  baseWindow->SetVisibility(true);
  EmbeddedWindowReveal::Start(mainWidget, window, sE10sHost->hostHwnd, aViewId);

  nsAutoCString urlCopy(aUrl);
  RefPtr<Element> browserEl;
  RefPtr<dom::CanonicalBrowsingContext> bc =
      CreateRemoteContentBrowser(window, urlCopy.get(), getter_AddRefs(browserEl));
  if (!bc) {
    baseWindow->Destroy();
    return;
  }
  nsCOMPtr<nsIDocShell> chromeShell;
  window->GetDocShell(getter_AddRefs(chromeShell));
  Document* chromeDoc = chromeShell ? chromeShell->GetDocument() : nullptr;
  if (chromeDoc && chromeDoc->GetWindow()) {
    nsCOMPtr<nsIBrowserDOMWindow> opener = new RemoteWindowOpener(
        bc, sE10sHost->hostHwnd, aViewId, sE10sHost->token);
    nsGlobalWindowOuter::Cast(chromeDoc->GetWindow())
        ->SetBrowserDOMWindowOuter(opener);
    if (dom::BrowserParent* bp = dom::BrowserParent::GetFrom(browserEl)) {
      bp->SetBrowserDOMWindow(opener);
    }
  }
  HWND own = static_cast<HWND>(mainWidget->GetNativeData(NS_NATIVE_WINDOW));
  SetColdMemoryWindow(own);
  void* pageLink = vge::bedrock::StartRemotePageLink(
      sE10sHost->hostHwnd, own, aViewId, sE10sHost->token, bc, browserEl,
      chromeDoc);

  nsCOMPtr<nsIURI> uri;
  nsAutoCString spec;
  if (NS_SUCCEEDED(NS_NewURI(getter_AddRefs(uri), urlCopy)) &&
      (uri->SchemeIs("http") || uri->SchemeIs("https") ||
       uri->SchemeIs("file") ||
       (uri->SchemeIs("about") && NS_SUCCEEDED(uri->GetSpec(spec)) &&
        spec.EqualsLiteral("about:blank")))) {
    dom::LoadURIOptions options;
    if (uri->SchemeIs("http") || uri->SchemeIs("https")) {
      options.mTriggeringPrincipal =
          NullPrincipal::CreateWithoutOriginAttributes();
    } else {
      options.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
      if (spec.EqualsLiteral("about:blank")) {
        options.mLoadFlags |= nsIWebNavigation::LOAD_FLAGS_BYPASS_HISTORY;
      }
    }
    bc->LoadURI(uri, options, IgnoreErrors());
  }

  E10sHostedTab tab;
  tab.viewId = aViewId;
  tab.window = window;
  tab.bc = bc;
  tab.pageLink = pageLink;
  sE10sHost->tabs[aViewId] = std::move(tab);
}

void DestroyHostedE10sTab(uint64_t aViewId) {
  if (!sE10sHost) {
    return;
  }
  auto it = sE10sHost->tabs.find(aViewId);
  if (it == sE10sHost->tabs.end()) {
    return;
  }
  vge::bedrock::StopRemotePageLink(it->second.pageLink);
  if (nsCOMPtr<nsIBaseWindow> bw = do_QueryInterface(it->second.window)) {
    bw->Destroy();
  }
  sE10sHost->tabs.erase(it);
}

void PreconnectOrigin(const nsACString& aOrigin) {
  nsCOMPtr<nsIURI> uri;
  if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), aOrigin)) || !uri) {
    return;
  }
  if (!uri->SchemeIs("https")) {
    return;
  }
  nsAutoCString host;
  if (NS_FAILED(uri->GetAsciiHost(host)) || host.IsEmpty()) {
    return;
  }
  int32_t port = -1;
  (void)uri->GetPort(&port);
  nsAutoCString originSpec("https://"_ns);
  originSpec.Append(host);
  if (port > 0 && port != 443) {
    originSpec.Append(':');
    originSpec.AppendInt(port);
  }
  originSpec.Append('/');
  nsCOMPtr<nsIURI> originUri;
  if (NS_FAILED(NS_NewURI(getter_AddRefs(originUri), originSpec)) ||
      !originUri) {
    return;
  }
  nsCOMPtr<nsIIOService> ios = do_GetIOService();
  nsCOMPtr<nsISpeculativeConnect> sc = do_QueryInterface(ios);
  if (!sc) {
    return;
  }
  nsCOMPtr<nsIPrincipal> principal =
      mozilla::BasePrincipal::CreateContentPrincipal(originUri,
                                                     OriginAttributes());
  if (!principal) {
    return;
  }
  (void)sc->SpeculativeConnect(originUri, principal, nullptr, false);
}

LRESULT CALLBACK E10sHostControlProc(HWND aWindow, UINT aMessage,
                                     WPARAM aWParam, LPARAM aLParam) {
  constexpr ULONG_PTR kControlTag = 0x56474834;
  if (aMessage == WM_TIMER && sE10sHost) {
    if (sE10sHost->hostHwnd && !::IsWindow(sE10sHost->hostHwnd)) {
      sE10sHost->shutdown = true;
    }
    return 0;
  }
  if (aMessage == WM_COPYDATA && sE10sHost) {
    if (sE10sHost->hostHwnd &&
        reinterpret_cast<HWND>(aWParam) != sE10sHost->hostHwnd) {
      return FALSE;
    }
    auto* data = reinterpret_cast<const COPYDATASTRUCT*>(aLParam);
    if (!data || data->dwData != kControlTag || !data->lpData ||
        data->cbData == 0) {
      return FALSE;
    }
    nsDependentCSubstring raw(static_cast<const char*>(data->lpData),
                              data->cbData);
    nsDependentCSubstring payload(raw);
    if (!sE10sHost->token.empty()) {
      const int32_t tokEnd = raw.FindChar('\n');
      if (tokEnd < 0 ||
          !ConstantTimeStrMatch(Substring(raw, 0, tokEnd), sE10sHost->token)) {
        return FALSE;
      }
      payload.Rebind(raw, tokEnd + 1);
    }
    const int32_t nl1 = payload.FindChar('\n');
    nsCString verb(nl1 < 0 ? nsDependentCSubstring(payload)
                           : Substring(payload, 0, nl1));
    nsCString rest(nl1 < 0 ? ""_ns : nsCString(Substring(payload, nl1 + 1)));
    if (verb.EqualsLiteral("cancelPreconnect")) {
      sE10sHost->preconnectEpoch.fetch_add(1, std::memory_order_acq_rel);
      return TRUE;
    }
    uint64_t preconnectEpoch = 0;
    if (verb.EqualsLiteral("preconnect")) {
      preconnectEpoch =
          sE10sHost->preconnectEpoch.fetch_add(1, std::memory_order_acq_rel) +
          1;
    }
    NS_DispatchToMainThread(NS_NewRunnableFunction(
        "VgeE10sHostControl",
        [verb, rest, preconnectEpoch]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
          if (!sE10sHost) {
            return;
          }
          if (verb.EqualsLiteral("shutdown")) {
            sE10sHost->shutdown = true;
            return;
          }
          if (verb.EqualsLiteral("preconnect")) {
            if (sE10sHost->preconnectEpoch.load(std::memory_order_acquire) ==
                preconnectEpoch) {
              PreconnectOrigin(rest);
            }
            return;
          }
          if (verb.EqualsLiteral("destroyView")) {
            DestroyHostedE10sTab(strtoull(rest.get(), nullptr, 10));
            return;
          }
          if (verb.EqualsLiteral("createView")) {
            const int32_t s1 = rest.FindChar('\n');
            const int32_t s2 = s1 < 0 ? -1 : rest.FindChar('\n', s1 + 1);
            if (s1 > 0 && s2 > s1) {
              const uint64_t viewId = strtoull(
                  nsCString(Substring(rest, 0, s1)).get(), nullptr, 10);
              HWND parent = reinterpret_cast<HWND>(static_cast<uintptr_t>(
                  strtoull(nsCString(Substring(rest, s1 + 1, s2 - s1 - 1)).get(),
                           nullptr, 16)));
              nsCString url(Substring(rest, s2 + 1));
              CreateHostedE10sTab(viewId, parent, url);
            }
          }
        }));
    return TRUE;
  }
  return ::DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
}

int RunE10sHostServer() {
  E10sHostState state;
  if (const char* hostText = PR_GetEnv("VGE_HOST_HWND")) {
    state.hostHwnd = reinterpret_cast<HWND>(
        static_cast<uintptr_t>(strtoull(hostText, nullptr, 16)));
  }
  if (const char* token = PR_GetEnv("VGE_IPC_TOKEN")) {
    state.token = token;
    _putenv("VGE_IPC_TOKEN=");
    ::SetEnvironmentVariableW(L"VGE_IPC_TOKEN", nullptr);
  }
  if (!state.hostHwnd || !::IsWindow(state.hostHwnd)) {
    printf("e10s-host: invalid VGE_HOST_HWND\n");
    return 1;
  }
  WNDCLASSW wc = {};
  wc.lpfnWndProc = E10sHostControlProc;
  wc.hInstance = ::GetModuleHandleW(nullptr);
  wc.lpszClassName = L"VgeE10sHostControl";
  ::RegisterClassW(&wc);
  state.controlHwnd = ::CreateWindowExW(
      0, wc.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE, nullptr,
      wc.hInstance, nullptr);
  if (!state.controlHwnd) {
    return 1;
  }
  sE10sHost = &state;
  ::SetTimer(state.controlHwnd, 1, 500, nullptr);
  StartColdMemoryManager();

  const std::string readyJson = "{\"type\":\"hostReady\"}";
  const std::string framed =
      state.token.empty() ? readyJson : (state.token + "\n" + readyJson);
  COPYDATASTRUCT data = {0x56474531, DWORD(framed.size()),
                         const_cast<char*>(framed.data())};
  DWORD_PTR res = 0;
  ::SendMessageTimeoutW(state.hostHwnd, WM_COPYDATA,
                        reinterpret_cast<WPARAM>(state.controlHwnd),
                        reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 500,
                        &res);
  printf("stage: e10s-host ready\n");

  SpinEventLoopUntil("vge-e10s-host"_ns, [&] { return state.shutdown; });

  std::vector<uint64_t> ids;
  for (auto& kv : state.tabs) {
    ids.push_back(kv.first);
  }
  for (uint64_t id : ids) {
    DestroyHostedE10sTab(id);
  }
  ::KillTimer(state.controlHwnd, 1);
  ::DestroyWindow(state.controlHwnd);
  sE10sHost = nullptr;
  return 0;
}

int RunNativeApp(const char* aUrl, int aWidth, int aHeight,
                 const VgeNativeBridge* aBridge) {
  nsCOMPtr<nsIAppShellService> appShell =
      do_GetService(NS_APPSHELLSERVICE_CONTRACTID);
  nsCOMPtr<nsIAppWindow> window;
  if (NS_FAILED(appShell->CreateTopLevelWindow(
          nullptr, ChromeShellUri().get(), nsIWebBrowserChrome::CHROME_ALL,
          aWidth > 0 ? aWidth : 1280, aHeight > 0 ? aHeight : 800,
          getter_AddRefs(window)))) {
    return 1;
  }
  nsCOMPtr<nsIBaseWindow> baseWindow = do_QueryInterface(window);
  nsCOMPtr<nsIWidget> mainWidget;
  baseWindow->GetMainWidget(getter_AddRefs(mainWidget));
  HWND own = mainWidget ? static_cast<HWND>(
                              mainWidget->GetNativeData(NS_NATIVE_WINDOW))
                        : nullptr;
  if (own) {
    SetColdMemoryWindow(own);
    SetColdMemoryViewActive(true);
  }
  if (aBridge && aBridge->on_window_created && own) {
    aBridge->on_window_created(aBridge->user, own);
  }
  baseWindow->SetVisibility(true);
  if (mainWidget) {
    mainWidget->SetFocus(nsIWidget::Raise::Yes, dom::CallerType::System);
  }
  nsCOMPtr<nsIDocShell> docShell = CreateContentDocShell(window);
  void* bridgeHandle = nullptr;
  if (aBridge) {
    nsCOMPtr<nsIDocShell> chromeShell;
    window->GetDocShell(getter_AddRefs(chromeShell));
    if (chromeShell && chromeShell->GetDocument()) {
      bridgeHandle = StartInProcessNativeBridge(
          docShell, chromeShell->GetDocument(), own, aBridge);
    }
  }
  nsCOMPtr<nsIURI> uri;
  if (NS_SUCCEEDED(NS_NewURI(getter_AddRefs(uri), aUrl))) {
    dom::LoadURIOptions loadOpts;
    loadOpts.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
    nsCOMPtr<nsIWebNavigation> navigation = do_QueryInterface(docShell);
    if (navigation) {
      (void)navigation->LoadURI(uri, loadOpts);
    }
  }
  StartColdMemoryManager();
  SpinEventLoopUntil("vge-bedrock-app"_ns, [&] {
    nsCOMPtr<nsIDocShell> current;
    window->GetDocShell(getter_AddRefs(current));
    return !current;
  });
  return bridgeHandle ? StopInProcessNativeBridge(bridgeHandle) : 0;
}

}  // namespace vge::bedrock

int VgeBedrock_RunLayoutTest(int aArgc, char** aArgv) {
  if (aArgc < 2) {
    printf("usage: VgeBedrockTest <page.html>\n");
    return 2;
  }

  setvbuf(stdout, nullptr, _IONBF, 0);
  printf("stage: start\n");
  char stackTop;
  vge::bedrock::StartupOptions options;
  std::wstring profileDir;
  if (const wchar_t* fromEnv = _wgetenv(L"VGE_PROFILE_DIR")) {
    profileDir = fromEnv;
    options.mProfileDir = profileDir.c_str();
    if (!_wgetenv(L"VGE_SHADER_CACHE_DIR")) {
      const bool isPrivate =
          profileDir.find(L"mb-priv-") != std::wstring::npos ||
          PR_GetEnv("VGE_PRIVATE") != nullptr;
      if (isPrivate) {
        _wputenv_s(L"VGE_SHADER_CACHE_DIR", L"none");
      } else {
        std::wstring siteShaders = profileDir + L"\\shader-cache\\sites";
        _wputenv_s(L"VGE_SHADER_CACHE_DIR", siteShaders.c_str());
      }
    }
  }
  if (!vge::bedrock::StartRuntime(aArgc, aArgv, &stackTop, options)) {
    return 1;
  }
  if (PR_GetEnv("VGE_DAWN_SMOKE")) {
    printf("VGEDAWN smoke %s\n",
           vge::webgpu::RunDawnSmoke() ? "passed" : "failed");
  }
  int result = aArgc >= 2 && !strcmp(aArgv[1], "--e10s-host")
                   ? vge::bedrock::RunE10sHostServer()
               : aArgc > 2 && !strcmp(aArgv[1], "--window")
                   ? vge::bedrock::RunWindow(aArgv[2], 1280, 800)
                   : vge::bedrock::RunLayoutTest(aArgv[1], 1280, 720);
  vge::bedrock::StopRuntime();
  return result;
}

int VgeBedrock_RunApp(int aArgc, char** aArgv, const char* aUrl, int aWidth,
                      int aHeight, const VgeNativeBridge* aBridge) {
  if (!aUrl || !*aUrl) {
    return 2;
  }
  _putenv("MOZ_FORCE_DISABLE_E10S=1");
  _putenv("VGE_E10S=0");
  setvbuf(stdout, nullptr, _IONBF, 0);
  char stackTop;
  vge::bedrock::StartupOptions options;
  std::wstring profileDir;
  if (const wchar_t* fromEnv = _wgetenv(L"VGE_PROFILE_DIR")) {
    profileDir = fromEnv;
    options.mProfileDir = profileDir.c_str();
  }
  if (!vge::bedrock::StartRuntime(aArgc, aArgv, &stackTop, options)) {
    return 1;
  }
  Preferences::SetBool("network.process.enabled", false);
  if (aBridge && aBridge->allow_file_origin) {
    Preferences::SetBool("security.fileuri.strict_origin_policy", false);
  }
  int result = vge::bedrock::RunNativeApp(aUrl, aWidth, aHeight, aBridge);
  vge::bedrock::StopRuntime();
  return result;
}

namespace vge::bedrock {

namespace {

RuntimeDirProvider sDirProvider;
UniquePtr<mscom::ProcessRuntime> sProcessRuntime;
UniquePtr<AutoSQLiteLifetime> sSQLiteLifetime;
bool sRuntimeStarted = false;

already_AddRefed<nsIFile> RuntimeModuleDir() {
  HMODULE module = nullptr;
  if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                              GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                          reinterpret_cast<LPCWSTR>(&RuntimeModuleDir),
                          &module)) {
    return nullptr;
  }
  wchar_t path[MAX_PATH * 4];
  DWORD length = GetModuleFileNameW(module, path, std::size(path));
  if (!length || length >= std::size(path)) {
    return nullptr;
  }
  nsCOMPtr<nsIFile> file;
  nsCOMPtr<nsIFile> dir;
  if (NS_FAILED(NS_NewLocalFile(nsDependentString(path, length),
                                getter_AddRefs(file))) ||
      NS_FAILED(file->GetParent(getter_AddRefs(dir)))) {
    return nullptr;
  }
  return dir.forget();
}

already_AddRefed<nsIFile> CreatedDir(const wchar_t* aPath) {
  if (!aPath || !*aPath) {
    return nullptr;
  }
  nsCOMPtr<nsIFile> dir;
  if (NS_FAILED(NS_NewLocalFile(nsDependentString(aPath), getter_AddRefs(dir)))) {
    return nullptr;
  }
  nsresult rv = dir->Create(nsIFile::DIRECTORY_TYPE, 0700);
  if (NS_FAILED(rv) && rv != NS_ERROR_FILE_ALREADY_EXISTS) {
    return nullptr;
  }
  return dir.forget();
}

}  // namespace

bool StartRuntime(int aArgc, char** aArgv, void* aStackTop,
                  const StartupOptions& aOptions) {
  if (sRuntimeStarted) {
    return false;
  }
  InstallAllocTrace();
  InstallGpuTrace();
  NS_LogInit();
  LogModule::Init(aArgc, aArgv);
#if defined(EARLY_BETA_OR_EARLIER)
  IOInterposer::Init();
#endif
  XRE_InitCommandLine(aArgc, aArgv);
  profiler_init(aStackTop);
  sProcessRuntime = MakeUnique<mscom::ProcessRuntime>();
  sSQLiteLifetime = MakeUnique<AutoSQLiteLifetime>();

  nsCOMPtr<nsIFile> binaryFile;
  nsCOMPtr<nsIFile> greDir = RuntimeModuleDir();
  if (NS_FAILED(XRE_GetBinaryPath(getter_AddRefs(binaryFile))) || !greDir) {
    printf("no binary path\n");
    return false;
  }
  sDirProvider.SetBinaryFile(binaryFile);
  sDirProvider.SetGreDir(greDir);
  if (aOptions.mProfileDir) {
    nsCOMPtr<nsIFile> profileDir = CreatedDir(aOptions.mProfileDir);
    if (!profileDir) {
      printf("bad profile dir\n");
      return false;
    }
    sDirProvider.SetProfileDir(profileDir);
  }
  if (aOptions.mCacheDir) {
    nsCOMPtr<nsIFile> cacheDir = CreatedDir(aOptions.mCacheDir);
    if (!cacheDir) {
      printf("bad cache dir\n");
      return false;
    }
    sDirProvider.SetCacheDir(cacheDir);
  }
  if (NS_FAILED(NS_InitXPCOM(nullptr, sDirProvider.GreDir(), &sDirProvider))) {
    printf("NS_InitXPCOM failed\n");
    return false;
  }
  sRuntimeStarted = true;
  if (nsXREDirProvider* xreDirs = nsXREDirProvider::GetSingleton().take()) {
    xreDirs->Initialize(sDirProvider.GreDir(), sDirProvider.GreDir());
    nsCOMPtr<nsIFile> resolvedProf;
    nsCOMPtr<nsIFile> resolvedLocal;
    bool dummy = false;
    if (NS_SUCCEEDED(sDirProvider.GetFile(NS_APP_USER_PROFILE_50_DIR, &dummy,
                                          getter_AddRefs(resolvedProf))) &&
        NS_SUCCEEDED(sDirProvider.GetFile(NS_APP_USER_PROFILE_LOCAL_50_DIR,
                                          &dummy,
                                          getter_AddRefs(resolvedLocal))) &&
        resolvedProf && resolvedLocal) {
      xreDirs->SetProfile(resolvedProf, resolvedLocal);
    }
  }
#if defined(MOZ_SANDBOX) && defined(XP_WIN)
  if (sSandboxBrokerServices) {
    nsAutoString binDirPath;
    if (NS_SUCCEEDED(sDirProvider.GreDir()->GetPath(binDirPath))) {
      mozilla::SandboxBroker::Initialize(
          static_cast<sandbox::BrokerServices*>(sSandboxBrokerServices),
          binDirPath);
      printf("stage: sandbox broker ready\n");
    }
  }
#endif
  printf("stage: xpcom ready\n");
  {
    const char* envE10s = PR_GetEnv("VGE_E10S");
    const bool e10sMode =
        envE10s && strcmp(envE10s, "0") != 0 && *envE10s != '\0';
    Preferences::SetBool("devtools.console.stdout.content", true);
    nsCOMPtr<nsIWindowCreator> windowCreator =
        do_GetService("@mozilla.org/toolkit/app-startup;1");
    nsCOMPtr<nsIWindowWatcher> windowWatcher =
        do_GetService(NS_WINDOWWATCHER_CONTRACTID);
    windowWatcher->SetWindowCreator(windowCreator);
    vge::bedrock::InstallDownloadInterceptor();
    if (nsCOMPtr<nsICategoryManager> catMgr =
            do_GetService(NS_CATEGORYMANAGER_CONTRACTID)) {
      nsAutoCString prevEntry;
      catMgr->AddCategoryEntry("l10n-registry"_ns, "toolkit"_ns,
                               "resource://gre/localization/{locale}/"_ns,
                               false, true, prevEntry);
    }
    nsCOMPtr<nsIObserverService> observers = services::GetObserverService();
    observers->NotifyObservers(nullptr, "profile-do-change", u"startup");
    observers->NotifyObservers(nullptr, "profile-after-change", u"startup");
    if (RefPtr<dom::JSActorService> actorSvc =
            dom::JSActorService::GetSingleton()) {
      RegisterToolkitActors(actorSvc);
    }
#if defined(MOZ_SANDBOX) && defined(XP_WIN)
    if (sSandboxBrokerServices) {
      mozilla::SandboxBroker::GeckoDependentInitialize();
    }
#endif
    if (e10sMode) {
      Preferences::SetInt("security.sandbox.content.level", 9);
      Preferences::SetBool("browser.tabs.remote.autostart", true);
      Preferences::SetBool("layers.gpu-process.enabled", true);
      Preferences::SetBool("layers.gpu-process.force-enabled", true);
      Preferences::SetBool("gfx.canvas.remote", true);
      Preferences::SetUint("webgl.out-of-process.shmem-size", 1024 * 1024);
      printf("stage: e10s gpu-process mode\n");
    } else {
      Preferences::SetBool("webgl.allow-in-parent", true);
      Preferences::SetBool("dom.webgpu.allow-in-parent", true);
      Preferences::SetBool("gfx.canvas.accelerated.allow-in-parent", true);
      Preferences::SetBool("gfx.webrender.dcomp-allow-in-parent", true);
      Preferences::SetUint("webgl.out-of-process.shmem-size", 1024 * 1024);
    }
    Preferences::SetBool("gfx.webrender.dcomp-video-overlay-win", false);
    Preferences::SetBool("gfx.webrender.dcomp-video-hw-overlay-win", false);
    Preferences::SetBool("gfx.webrender.dcomp-video-sw-overlay-win", false);
    Preferences::SetInt("dom.memory.memory_pressure_on_background", 2);
    Preferences::SetInt("browser.cache.disk.max_entry_size", 262144);
    Preferences::SetInt("dom.script_loader.bytecode_cache.strategy", 1);
    Preferences::SetInt("widget.windows.utility_process_file_picker", -1);
    Preferences::SetInt("browser.link.open_newwindow",
                        nsIBrowserDOMWindow::OPEN_NEWTAB);
    Preferences::SetInt("mousewheel.with_alt.action", 1);
    Preferences::SetInt("browser.link.open_newwindow.restriction", 0);
    Preferences::SetBool("dom.disable_open_during_load", true);
    Preferences::SetInt("dom.max_script_run_time", e10sMode ? 20 : 0);
    Preferences::SetCString(
        "general.useragent.override",
        "Mozilla/5.0 (Windows NT 10.0; Win64; x64; rv:138.0) Gecko/20100101 Firefox/138.0");
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
    if (const char* prefs = PR_GetEnv("VGE_PREFS")) {
      for (const nsACString& entry : nsCCharSeparatedTokenizer(
                                         nsDependentCString(prefs), ';')
                                         .ToRange()) {
        int32_t eq = entry.FindChar('=');
        if (eq <= 0) {
          continue;
        }
        nsAutoCString name(Substring(entry, 0, eq));
        nsAutoCString value(Substring(entry, eq + 1));
        nsresult rv = NS_OK;
        int32_t number = value.ToInteger(&rv);
        if (value.EqualsLiteral("true") || value.EqualsLiteral("false")) {
          Preferences::SetBool(name.get(), value.EqualsLiteral("true"));
        } else if (NS_SUCCEEDED(rv)) {
          Preferences::SetInt(name.get(), number);
        } else {
          Preferences::SetCString(name.get(), value);
        }
        printf("pref %s=%s\n", name.get(), value.get());
      }
    }
#endif
    vge::jsapi::gDocumentNamesBlockBuiltins = [] {
#ifdef NIGHTLY_BUILD
      return StaticPrefs::dom_document_name_getter_prevent_shadowing_enabled();
#else
      return false;
#endif
    };
    gfxPlatform::GetPlatform();
    if (!e10sMode) {
      gfx::DeviceManagerDx::Get()->CreateDirectCompositionDevice();
    }
    if (NS_SUCCEEDED(gfx::GPUProcessManager::Get()->EnsureGPUReady())) {
      gfx::GPUProcessManager::Get()->EnsureProtocolsReady();
    }
  }
  return true;
}

void StopRuntime() {
  if (sRuntimeStarted) {
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdownConfirmed);
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdownNetTeardown);
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdownTeardown);
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdown, u"shutdown");
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdownQM,
                                      u"shutdown");
    AppShutdown::AdvanceShutdownPhase(ShutdownPhase::AppShutdownTelemetry);
    NS_ShutdownXPCOM(nullptr);
    sRuntimeStarted = false;
  }
  sDirProvider.Clear();
  profiler_shutdown();
  XRE_DeinitCommandLine();
  sSQLiteLifetime = nullptr;
  sProcessRuntime = nullptr;
#if defined(EARLY_BETA_OR_EARLIER)
  IOInterposer::Clear();
#endif
}

}  // namespace vge::bedrock
