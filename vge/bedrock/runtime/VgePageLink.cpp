#include "VgePageLink.h"
#include "VgeBedrockRuntime.h"
#include "VgeCdpAgent.h"
#include "VgeColdMemory.h"
#include "VgeJsInternal.h"

#include <cstdlib>
#include <cstring>
#include <iterator>
#include <string>
#include <unordered_map>
#include <vector>

#include "js/ErrorReport.h"
#include "js/experimental/TypedData.h"

#include "mozilla/EventStateManager.h"
#include "mozilla/NullPrincipal.h"
#include "mozilla/MiscEvents.h"
#include "mozilla/PresShell.h"
#include "mozilla/MouseEvents.h"
#include "mozilla/Preferences.h"
#include "mozilla/RefPtr.h"
#include "mozilla/StaticPtr.h"
#include "mozilla/TextEvents.h"
#include "js/CallArgs.h"
#include "js/CompilationAndEvaluation.h"
#include "js/GCAPI.h"
#include "js/PropertyAndElement.h"
#include "js/SourceText.h"
#include "mozilla/CycleCollectedJSContext.h"
#include "nsIChannel.h"
#include "mozilla/dom/BrowserChild.h"
#include "mozilla/dom/BrowserParent.h"
#include "mozilla/dom/BrowsingContext.h"
#include "mozilla/dom/BrowsingContextWebProgress.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/ipc/StructuredCloneData.h"
#include "mozilla/dom/WindowGlobalParent.h"
#include "mozilla/dom/Console.h"
#include "mozilla/dom/ScriptSettings.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/DocumentInlines.h"
#include "nsIContentInlines.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/Event.h"
#include "mozilla/dom/LoadURIOptionsBinding.h"
#include "mozilla/dom/MediaController.h"
#include "mozilla/dom/EventBinding.h"
#include "mozilla/dom/EventTarget.h"
#include "mozilla/TextControlElement.h"
#include "mozilla/dom/WheelEventBinding.h"
#include "mozilla/dom/MouseEvent.h"
#include "mozilla/dom/Selection.h"
#include "mozilla/dom/WindowBinding.h"
#include "mozilla/dom/XULCommandEvent.h"
#include "mozilla/dom/XULFrameElement.h"
#include "nsArrayUtils.h"
#include "nsCOMPtr.h"
#include "nsIArray.h"
#include "nsIContentPermissionPrompt.h"
#include "nsIPermissionManager.h"
#include "nsCharSeparatedTokenizer.h"
#include "nsFocusManager.h"
#include "nsFrameLoader.h"
#include "nsFrameLoaderOwner.h"
#include "nsQueryObject.h"
#include "nsGlobalWindowInner.h"
#include "nsIConsoleListener.h"
#include "nsICommandManager.h"
#include "nsIDOMWindowUtils.h"
#include "nsIFile.h"
#include "nsJSUtils.h"
#include <knownfolders.h>
#include <shlobj.h>
#include "mozilla/Services.h"
#include "nsIConsoleService.h"
#include "nsIObserver.h"
#include "nsIObserverService.h"
#include "nsIDOMEventListener.h"
#include "nsIScriptError.h"
#include "nsServiceManagerUtils.h"
#include "nsComponentManagerUtils.h"
#include "nsIComponentRegistrar.h"
#include "nsIFactory.h"
#include "nsIExternalHelperAppService.h"
#include "nsIHelperAppLauncherDialog.h"
#include "nsIMIMEInfo.h"
#include "nsICookieService.h"
#include "nsIEffectiveTLDService.h"
#include "nsNetCID.h"
#include "mozilla/net/Cookie.h"
#include "nsIDocShell.h"
#include "nsIDocumentViewer.h"
#include "nsITimer.h"
#include "nsPresContext.h"
#include "nsISHEntry.h"
#include "nsISHistory.h"
#include "nsIFind.h"
#include "nsISelectionController.h"
#include "nsITypeAheadFind.h"
#include "mozilla/dom/Range.h"
#include "nsIURI.h"
#include "nsIWebNavigation.h"
#include "nsIWebProgress.h"
#include "nsIWebProgressListener.h"
#include "nsString.h"
#include "nsThreadUtils.h"
#include "nsWeakReference.h"
#include "prenv.h"

namespace vge::bedrock {

using namespace mozilla;
using namespace mozilla::dom;

bool RemotePageLinkOpenTab(HWND aHost, HWND aReceiver, uint64_t aViewId,
                           const std::string& aToken, nsIURI* aURI,
                           const char* aDisposition);

namespace {

constexpr ULONG_PTR kCopyDataTag = 0x56474531;
constexpr ULONG_PTR kFindTag = 0x56474632;
constexpr ULONG_PTR kViewTag = 0x56474333;
constexpr uint32_t kFindCountLimit = 1000;

enum class PageCommand : WPARAM {
  Back = 1,
  Forward,
  Reload,
  ReloadBypassingCache,
  Stop,
  ZoomIn,
  ZoomOut,
  ZoomReset,
  Copy,
  Cut,
  Paste,
  SelectAll,
  Mute,
  Unmute,
  MediaPlay,
  MediaPause,
  MediaToggle,
};

constexpr float kZoomFactors[] = {0.25f, 1.0f / 3.0f, 0.5f, 2.0f / 3.0f,
                                  0.75f, 0.8f,        0.9f, 1.0f,
                                  1.1f,  1.25f,       1.5f, 1.75f,
                                  2.0f,  2.5f,        3.0f, 4.0f,
                                  5.0f};

constexpr uint32_t kModCtrl = 1;
constexpr uint32_t kModShift = 2;
constexpr uint32_t kModAlt = 4;
constexpr uint32_t kModMeta = 8;
constexpr uint32_t kModAltGr = 16;

struct Binding {
  nsCString mContext;
  nsCString mDevice;
  nsCString mCode;
  uint32_t mMods = 0;
  nsCString mCommand;
  bool mReserved = false;
  bool mRepeat = false;
};

std::vector<Binding> sKeymap;

void LoadKeymap() {
  sKeymap.clear();
  const char* path = PR_GetEnv("VGE_KEYMAP");
  if (!path) {
    return;
  }
  FILE* file = fopen(path, "rb");
  if (!file) {
    return;
  }
  nsAutoCString text;
  char buffer[4096];
  size_t read = 0;
  while ((read = fread(buffer, 1, sizeof(buffer), file)) > 0) {
    text.Append(buffer, read);
  }
  fclose(file);
  for (const nsACString& line : text.Split('\n')) {
    nsTArray<nsCString> fields;
    for (const nsACString& field : line.Split('\t')) {
      fields.AppendElement(field);
    }
    if (fields.Length() < 5) {
      continue;
    }
    Binding binding;
    binding.mContext = fields[0];
    binding.mDevice = fields[1];
    binding.mCode = fields[2];
    nsresult rv = NS_OK;
    binding.mMods = uint32_t(fields[3].ToInteger(&rv));
    binding.mCommand = fields[4];
    binding.mCommand.Trim("\r");
    if (fields.Length() > 5) {
      binding.mReserved = fields[5].FindChar('r') != kNotFound;
      binding.mRepeat = fields[5].FindChar('p') != kNotFound;
    }
    sKeymap.push_back(std::move(binding));
  }
}

const Binding* FindBinding(std::initializer_list<const char*> aContexts,
                           const char* aDevice, const nsACString& aCode,
                           uint32_t aMods) {
  for (const char* context : aContexts) {
    for (const Binding& binding : sKeymap) {
      if (binding.mContext.Equals(context) && binding.mDevice.Equals(aDevice) &&
          binding.mCode.Equals(aCode) && binding.mMods == aMods) {
        return &binding;
      }
    }
  }
  return nullptr;
}

uint32_t ModsOf(const WidgetInputEvent& aEvent) {
  const bool altGraph = aEvent.IsAltGraph();
  return (aEvent.IsControl() && !altGraph ? kModCtrl : 0) |
         (aEvent.IsShift() ? kModShift : 0) |
         (aEvent.IsAlt() && !altGraph ? kModAlt : 0) |
         (aEvent.IsMeta() ? kModMeta : 0) | (altGraph ? kModAltGr : 0);
}

uint32_t ModsOf(XULCommandEvent& aEvent) {
  return (aEvent.CtrlKey() ? kModCtrl : 0) |
         (aEvent.ShiftKey() ? kModShift : 0) |
         (aEvent.AltKey() ? kModAlt : 0) | (aEvent.MetaKey() ? kModMeta : 0);
}

bool FocusIsEditable() {
  Element* focused = nsFocusManager::GetFocusedElementStatic();
  if (!focused) {
    return false;
  }
  if (TextControlElement* text = TextControlElement::FromNode(focused)) {
    return text->IsSingleLineTextControlOrTextArea();
  }
  return focused->IsEditable();
}

HWND sHost = nullptr;
HWND sReceiver = nullptr;
HWND sOwn = nullptr;
std::string sIpcToken;
std::string sHostToken;
bool sAllowScript = false;

bool ConstantTimeTokenMatch(const nsACString& aCandidate,
                            const std::string& aExpected) {
  if (aExpected.empty() || aCandidate.Length() != aExpected.size()) {
    return false;
  }
  unsigned char diff = 0;
  const char* p = aCandidate.BeginReading();
  for (size_t i = 0; i < aExpected.size(); ++i) {
    diff |= static_cast<unsigned char>(p[i] ^ aExpected[i]);
  }
  return diff == 0;
}

bool IsAllowedWebNavigationURI(nsIURI* aURI, bool aAllowFile) {
  if (!aURI) {
    return false;
  }
  if (aURI->SchemeIs("http") || aURI->SchemeIs("https")) {
    return true;
  }
  if (aAllowFile && aURI->SchemeIs("file")) {
    return true;
  }
  if (aURI->SchemeIs("about")) {
    nsAutoCString spec;
    aURI->GetSpec(spec);
    return spec.EqualsLiteral("about:blank");
  }
  return false;
}

const char* ErrorCodeForStatus(nsresult aStatus) {
  if (NS_SUCCEEDED(aStatus) || aStatus == NS_BINDING_ABORTED ||
      aStatus == NS_BINDING_REDIRECTED || aStatus == NS_ERROR_PARSED_DATA_CACHED) {
    return "";
  }
  switch (aStatus) {
    case NS_ERROR_UNKNOWN_HOST:
    case NS_ERROR_UNKNOWN_PROXY_HOST:
      return "dns";
    case NS_ERROR_CONNECTION_REFUSED:
    case NS_ERROR_PROXY_CONNECTION_REFUSED:
      return "connection_refused";
    case NS_ERROR_NET_TIMEOUT:
    case NS_ERROR_NET_TIMEOUT_EXTERNAL:
      return "timeout";
    case NS_ERROR_NET_RESET:
    case NS_ERROR_NET_INTERRUPT:
    case NS_ERROR_NET_PARTIAL_TRANSFER:
      return "connection_reset";
    case NS_ERROR_OFFLINE:
      return "offline";
    case NS_ERROR_REDIRECT_LOOP:
      return "redirect_loop";
    case NS_ERROR_FILE_NOT_FOUND:
    case NS_ERROR_FILE_ACCESS_DENIED:
      return "file_not_found";
    default:
      if (NS_ERROR_GET_MODULE(aStatus) == NS_ERROR_MODULE_SECURITY) {
        return "tls_error";
      }
      return "load_failed";
  }
}

nsCString RequestUrlOf(nsIRequest* aRequest) {
  nsAutoCString spec;
  if (nsCOMPtr<nsIChannel> channel = do_QueryInterface(aRequest)) {
    nsCOMPtr<nsIURI> uri;
    if (NS_SUCCEEDED(channel->GetOriginalURI(getter_AddRefs(uri))) && uri) {
      uri->GetSpec(spec);
    } else if (NS_SUCCEEDED(channel->GetURI(getter_AddRefs(uri))) && uri) {
      uri->GetSpec(spec);
    }
  }
  return spec;
}

bool IsErrorPageUrl(const nsACString& aUrl) {
  return StringBeginsWith(aUrl, "about:neterror"_ns) ||
         StringBeginsWith(aUrl, "about:certerror"_ns);
}

void AppendJsonString(std::string& aOut, const nsACString& aText) {
  aOut.push_back('"');
  for (char c : Span(aText.BeginReading(), aText.Length())) {
    switch (c) {
      case '"':
        aOut += "\\\"";
        break;
      case '\\':
        aOut += "\\\\";
        break;
      case '\n':
        aOut += "\\n";
        break;
      case '\r':
        aOut += "\\r";
        break;
      case '\t':
        aOut += "\\t";
        break;
      default:
        if (static_cast<unsigned char>(c) < 0x20) {
          char escaped[8];
          snprintf(escaped, sizeof(escaped), "\\u%04x", c);
          aOut += escaped;
        } else {
          aOut.push_back(c);
        }
    }
  }
  aOut.push_back('"');
}

void SendToHost(const std::string& aJson) {
  if (!sHost) {
    return;
  }
  const std::string framed =
      sIpcToken.empty() ? aJson : (sIpcToken + "\n" + aJson);
  COPYDATASTRUCT data = {};
  data.dwData = kCopyDataTag;
  data.cbData = DWORD(framed.size());
  data.lpData = const_cast<char*>(framed.data());
  DWORD_PTR result = 0;
  ::SendMessageTimeoutW(sHost, WM_COPYDATA,
                        reinterpret_cast<WPARAM>(sReceiver),
                        reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG,
                        1000, &result);
}

void SendConsole(int aLevel, const nsACString& aText) {
  std::string json = "{\"type\":\"console\",\"level\":";
  json += char('0' + aLevel);
  json += ",\"text\":";
  AppendJsonString(json, aText);
  json += "}";
  SendToHost(json);
}

void ConsoleToHost(int aLevel, const nsAString& aMessage) {
  SendConsole(aLevel, NS_ConvertUTF16toUTF8(aMessage));
}

bool HostCall(JSContext* aCx, unsigned aArgc, JS::Value* aVp) {
  JS::CallArgs args = JS::CallArgsFromVp(aArgc, aVp);
  args.rval().setUndefined();
  if (args.length() < 3 || !args[0].isNumber() || !args[1].isString() ||
      !args[2].isString()) {
    return true;
  }
  nsAutoJSString name;
  nsAutoJSString json;
  if (!name.init(aCx, args[1].toString()) || !json.init(aCx, args[2].toString())) {
    return false;
  }
  std::string message = "{\"type\":\"hostCall\",\"id\":";
  message += std::to_string(uint64_t(args[0].toNumber()));
  message += ",\"name\":";
  AppendJsonString(message, NS_ConvertUTF16toUTF8(name));
  message += ",\"args\":";
  AppendJsonString(message, NS_ConvertUTF16toUTF8(json));
  message += "}";
  SendToHost(message);
  return true;
}

constexpr const char16_t kBridgeSource[] = uR"(
(() => {
  const native = globalThis.__vgeHostCall;
  delete globalThis.__vgeHostCall;
  const pending = new Map();
  let next = 1;
  const target = new EventTarget();
  const vge = Object.freeze({
    call(name, args) {
      return new Promise((resolve, reject) => {
        const id = next++;
        pending.set(id, { resolve, reject });
        native(id, String(name), JSON.stringify(args === undefined ? null : args));
      });
    },
    addEventListener: target.addEventListener.bind(target),
    removeEventListener: target.removeEventListener.bind(target),
  });
  Object.defineProperty(globalThis, "vge", { value: vge });
  Object.defineProperty(globalThis, Symbol.for("vge.bridge"), {
    value: Object.freeze({
      reply(id, ok, text) {
        const entry = pending.get(id);
        if (!entry) return;
        pending.delete(id);
        let value;
        try {
          value = JSON.parse(text);
        } catch (error) {
          entry.reject(error);
          return;
        }
        if (ok) entry.resolve(value);
        else entry.reject(new Error(typeof value === "string" ? value : JSON.stringify(value)));
      },
      message(text) {
        let data;
        try {
          data = JSON.parse(text);
        } catch {
          return;
        }
        target.dispatchEvent(new MessageEvent("message", { data }));
      },
    }),
  });
})();
)";

void AppendScriptString(nsAString& aOut, const nsACString& aText) {
  NS_ConvertUTF8toUTF16 text(aText);
  aOut.Append(u'"');
  for (char16_t c : Span(text.BeginReading(), text.Length())) {
    switch (c) {
      case u'"': aOut.AppendLiteral(u"\\\""); break;
      case u'\\': aOut.AppendLiteral(u"\\\\"); break;
      case u'\n': aOut.AppendLiteral(u"\\n"); break;
      case u'\r': aOut.AppendLiteral(u"\\r"); break;
      case 0x2028: aOut.AppendLiteral(u"\\u2028"); break;
      case 0x2029: aOut.AppendLiteral(u"\\u2029"); break;
      default:
        if (c < 0x20) {
          aOut.AppendPrintf("\\u%04x", unsigned(c));
        } else {
          aOut.Append(c);
        }
    }
  }
  aOut.Append(u'"');
}

class ErrorsToHost final : public nsIConsoleListener {
 public:
  NS_DECL_ISUPPORTS

  NS_IMETHOD Observe(nsIConsoleMessage* aMessage) override {
    nsCOMPtr<nsIScriptError> error = do_QueryInterface(aMessage);
    if (!error) {
      return NS_OK;
    }
    bool chrome = false;
    error->GetIsFromChromeContext(&chrome);
    uint32_t flags = 0;
    error->GetFlags(&flags);
    if (chrome || (flags & nsIScriptError::infoFlag)) {
      return NS_OK;
    }
    nsAutoString message;
    error->GetErrorMessage(message);
    nsAutoCString source;
    error->GetSourceName(source);
    uint32_t line = 0;
    error->GetLineNumber(&line);
    nsAutoCString text = NS_ConvertUTF16toUTF8(message);
    if (!source.IsEmpty()) {
      text.AppendPrintf(" (%s:%u)", source.get(), line);
    }
    SendConsole((flags & nsIScriptError::warningFlag) ? 2 : 3, text);
    return NS_OK;
  }

 private:
  ~ErrorsToHost() = default;
};

NS_IMPL_ISUPPORTS(ErrorsToHost, nsIConsoleListener)

void SendCommand(const nsACString& aCommand) {
  std::string json = "{\"type\":\"command\",\"command\":";
  AppendJsonString(json, aCommand);
  json += "}";
  SendToHost(json);
}

class PageLink final : public nsIDOMEventListener,
                       public nsIWebProgressListener,
                       public nsSupportsWeakReference {
 public:
  NS_DECL_ISUPPORTS
  NS_DECL_NSIWEBPROGRESSLISTENER

  PageLink(nsIDocShell* aContent, EventTarget* aChromeWindow, bool aShell)
      : mContent(aContent),
        mNavigation(do_QueryInterface(aContent)),
        mProgress(do_QueryInterface(aContent)),
        mChromeWindow(aChromeWindow),
        mShell(aShell) {}

  bool IsShell() const { return mShell; }

  void HandleCdp(const nsACString& aJson) {
    if (!mShell && mContent) {
      HandleLocalCdpCommand(mContent, sHost, sReceiver, sIpcToken, aJson);
    }
  }

  void Attach() {
    mChromeWindow->AddSystemEventListener(u"keydown"_ns, this, true);
    mChromeWindow->AddSystemEventListener(u"keydown"_ns, this, false);
    mChromeWindow->AddSystemEventListener(u"AppCommand"_ns, this, false);
    if (mShell) {
      if (!sHostToken.empty()) {
        mChromeWindow->AddSystemEventListener(u"DOMWindowCreated"_ns, this,
                                              false);
      }
      return;
    }
    mChromeWindow->AddSystemEventListener(u"wheel"_ns, this, false);
    mChromeWindow->AddSystemEventListener(u"mousedown"_ns, this, false);
    mChromeWindow->AddEventListener(u"mousedown"_ns, this, true, false);
    mChromeWindow->AddEventListener(u"mouseup"_ns, this, true, false);
    mChromeWindow->AddSystemEventListener(u"mousemove"_ns, this, true);
    mChromeWindow->AddEventListener(u"contextmenu"_ns, this, true, false);
    mChromeWindow->AddSystemEventListener(u"chromelinkclick"_ns, this, false);
    mChromeWindow->AddSystemEventListener(u"DOMTitleChanged"_ns, this, false);
    if (PR_GetEnv("VGE_BRIDGE")) {
      mChromeWindow->AddSystemEventListener(u"DOMWindowCreated"_ns, this, false);
    }
    if (mProgress) {
      mProgress->AddProgressListener(this,
                                     nsIWebProgress::NOTIFY_STATE_WINDOW |
                                         nsIWebProgress::NOTIFY_LOCATION);
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY NS_IMETHOD HandleEvent(Event* aEvent) override {
    if (!aEvent->IsTrusted()) {
      return NS_OK;
    }
    WidgetEvent* event = aEvent->WidgetEventPtr();
    if (WidgetKeyboardEvent* key = event->AsKeyboardEvent()) {
      HandleKey(aEvent, *key);
      return NS_OK;
    }
    if (WidgetWheelEvent* wheel = event->AsWheelEvent()) {
      HandleWheel(aEvent, *wheel);
      return NS_OK;
    }
    if (event->AsMouseEvent() && aEvent->AsMouseEvent()) {
      HandleMouse(aEvent);
      return NS_OK;
    }
    if (WidgetCommandEvent* command = event->AsCommandEvent()) {
      nsAutoCString name;
      command->mCommand->ToUTF8String(name);
      const Binding* binding = FindBinding({"anywhere"}, "app", name, 0);
      if (binding && Run(binding->mCommand, nullptr)) {
        aEvent->PreventDefault();
      }
      return NS_OK;
    }
    nsAutoString type;
    aEvent->GetType(type);
    if (type.EqualsLiteral("chromelinkclick")) {
      HandleLinkClick(aEvent);
    } else if (type.EqualsLiteral("DOMWindowCreated")) {
      if (mShell) {
        if (!sHostToken.empty()) {
          nsAutoCString js("window.__mbHostToken = \"");
          js.Append(sHostToken.c_str(), sHostToken.size());
          js.Append("\";");
          Script(NS_ConvertUTF8toUTF16(js));
        }
      } else {
        InstallBridge(Document::FromEventTargetOrNull(aEvent->GetTarget()));
      }
    } else if (type.EqualsLiteral("DOMTitleChanged")) {
      SendState();
    }
    return NS_OK;
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY bool Run(const nsACString& aCommand,
                                       XULCommandEvent* aLinkClick) {
    if (mShell) {
      SendCommand(aCommand);
      return true;
    }
    if (aCommand.EqualsLiteral("back")) {
      return RunPage(PageCommand::Back);
    }
    if (aCommand.EqualsLiteral("forward")) {
      return RunPage(PageCommand::Forward);
    }
    if (aCommand.EqualsLiteral("reload")) {
      return RunPage(PageCommand::Reload);
    }
    if (aCommand.EqualsLiteral("reloadBypassingCache")) {
      return RunPage(PageCommand::ReloadBypassingCache);
    }
    if (aCommand.EqualsLiteral("stop")) {
      if (mFindOpen) {
        SendCommand("closeFind"_ns);
        return true;
      }
      return RunPage(PageCommand::Stop);
    }
    if (aCommand.EqualsLiteral("zoomIn")) {
      return RunPage(PageCommand::ZoomIn);
    }
    if (aCommand.EqualsLiteral("zoomOut")) {
      return RunPage(PageCommand::ZoomOut);
    }
    if (aCommand.EqualsLiteral("zoomReset")) {
      return RunPage(PageCommand::ZoomReset);
    }
    if (aCommand.EqualsLiteral("openLinkInBackgroundTab")) {
      return OpenLink(aLinkClick, "background");
    }
    if (aCommand.EqualsLiteral("openLinkInForegroundTab")) {
      return OpenLink(aLinkClick, "foreground");
    }
    if (aCommand.EqualsLiteral("openLinkInNewWindow")) {
      return OpenLink(aLinkClick, "window");
    }
    if (aCommand.EqualsLiteral("peekLink")) {
      return OpenLink(aLinkClick, "glance");
    }
    SendCommand(aCommand);
    return true;
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY bool RunPage(PageCommand aCommand) {
    if (!mNavigation) {
      return false;
    }
    switch (aCommand) {
      case PageCommand::Back: {
        bool can = false;
        mNavigation->GetCanGoBack(&can);
        if (can) {
          mNavigation->GoBack(false, true);
        }
        return true;
      }
      case PageCommand::Forward: {
        bool can = false;
        mNavigation->GetCanGoForward(&can);
        if (can) {
          mNavigation->GoForward(false, true);
        }
        return true;
      }
      case PageCommand::Reload:
        mNavigation->Reload(nsIWebNavigation::LOAD_FLAGS_NONE);
        return true;
      case PageCommand::ReloadBypassingCache:
        mNavigation->Reload(nsIWebNavigation::LOAD_FLAGS_BYPASS_CACHE |
                            nsIWebNavigation::LOAD_FLAGS_BYPASS_PROXY);
        return true;
      case PageCommand::Stop: {
        bool loading = false;
        if (mProgress) {
          mProgress->GetIsLoadingDocument(&loading);
        }
        if (!loading) {
          return false;
        }
        mNavigation->Stop(nsIWebNavigation::STOP_ALL);
        return true;
      }
      case PageCommand::ZoomIn:
      case PageCommand::ZoomOut:
      case PageCommand::ZoomReset:
        Zoom(aCommand);
        return true;
      case PageCommand::Mute:
      case PageCommand::Unmute:
        if (BrowsingContext* context =
                mContent ? mContent->GetBrowsingContext() : nullptr) {
          context->Top()->SetMuted(aCommand == PageCommand::Mute,
                                   IgnoreErrors());
        }
        return true;
      default:
        return false;
    }
    return false;
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void Find(const nsAString& aText, bool aBackwards,
                                        bool aMatchCase, bool aClose) {
    if (aClose || aText.IsEmpty()) {
      CloseFind();
      return;
    }
    if (!mFind) {
      mFind = do_CreateInstance("@mozilla.org/typeaheadfind;1");
      if (!mFind || NS_FAILED(mFind->Init(mContent))) {
        mFind = nullptr;
        return;
      }
    }
    const bool fresh = !mFindOpen || !aText.Equals(mFindText) ||
                       aMatchCase != mFindMatchCase;
    mFindOpen = true;
    mFindText = aText;
    mFindMatchCase = aMatchCase;
    mFind->SetCaseSensitive(aMatchCase);
    uint16_t result = nsITypeAheadFind::FIND_NOTFOUND;
    if (fresh) {
      mFind->Find(aText, false, nsITypeAheadFind::FIND_INITIAL, false, &result);
    } else {
      mFind->Find(aText, false,
                  aBackwards ? nsITypeAheadFind::FIND_PREVIOUS
                             : nsITypeAheadFind::FIND_NEXT,
                  false, &result);
    }
    mFind->SetSelectionModeAndRepaint(nsISelectionController::SELECTION_ATTENTION);
    const bool found = result != nsITypeAheadFind::FIND_NOTFOUND;
    uint32_t current = 0;
    uint32_t total = 0;
    HighlightMatches(found, &current, &total);
    char json[96];
    snprintf(json, sizeof(json),
             "{\"type\":\"findResult\",\"found\":%s,\"current\":%u,\"total\":%u}",
             found ? "true" : "false", current, total);
    SendToHost(json);
  }

  void SetActive(bool aActive) {
    if (mActiveState != int(aActive)) {
      if (mActiveState == 1 && !aActive) {
        SetColdMemoryViewActive(false);
      } else if (mActiveState != 1 && aActive) {
        SetColdMemoryViewActive(true);
      }
      mActiveState = int(aActive);
    }
    if (BrowsingContext* context = mContent ? mContent->GetBrowsingContext() : nullptr) {
      context->SetExplicitActive(aActive ? ExplicitActiveStatus::Active
                                         : ExplicitActiveStatus::Inactive,
                                 IgnoreErrors());
    }
    if (!mShell) {
      if (CycleCollectedJSContext* ccx = CycleCollectedJSContext::Get()) {
        if (JSContext* cx = ccx->Context()) {
          JS::SetLowMemoryState(cx, !aActive);
        }
      }
    }
  }

  void SendHistory() {
    BrowsingContext* context = mContent->GetBrowsingContext();
    nsISHistory* history =
        context && context->IsTop() ? context->Canonical()->GetSessionHistory() : nullptr;
    int32_t count = 0;
    int32_t current = -1;
    if (history) {
      history->GetCount(&count);
      history->GetIndex(&current);
    }
    std::string json = "{\"type\":\"history\",\"current\":" + std::to_string(current) +
                       ",\"entries\":[";
    for (int32_t i = 0; i < count; ++i) {
      nsCOMPtr<nsISHEntry> entry;
      history->GetEntryAtIndex(i, getter_AddRefs(entry));
      nsAutoString title;
      nsAutoCString url;
      if (entry) {
        entry->GetTitle(title);
        nsCOMPtr<nsIURI> uri;
        entry->GetURI(getter_AddRefs(uri));
        if (uri) {
          uri->GetSpec(url);
        }
      }
      json += i ? ",{\"title\":" : "{\"title\":";
      AppendJsonString(json, NS_ConvertUTF16toUTF8(title));
      json += ",\"url\":";
      AppendJsonString(json, url);
      json += "}";
    }
    json += "]}";
    SendToHost(json);
  }

  void Load(const nsACString& aUrl) {
    if (!mNavigation) {
      return;
    }
    nsCOMPtr<nsIURI> uri;
    if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), aUrl))) {
      SendConsole(3, "vge_view_load_url: bad url "_ns + aUrl);
      return;
    }
    if (!IsAllowedWebNavigationURI(uri, /*aAllowFile=*/true)) {
      SendConsole(3, "vge_view_load_url: blocked url scheme "_ns + aUrl);
      return;
    }
    LoadURIOptions options;
    if (uri->SchemeIs("http") || uri->SchemeIs("https")) {
      options.mTriggeringPrincipal = NullPrincipal::CreateWithoutOriginAttributes();
    } else {
      options.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
    }
    mPendingUrl = aUrl;
    mLoadError.Truncate();
    mErrorUrl.Truncate();
    mHasContent = false;
    mNavigation->LoadURI(uri, options);
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void Script(const nsAString& aSource) {
    Document* document = mContent->GetDocument();
    nsCOMPtr<nsIGlobalObject> global =
        document ? document->GetScopeObject() : nullptr;
    if (!global) {
      return;
    }
    AutoEntryScript aes(global, "vge_view_execute_script");
    JSContext* cx = aes.cx();
    JS::CompileOptions options(cx);
    options.setFileAndLine("vge-host", 1);
    JS::SourceText<char16_t> source;
    if (!source.init(cx, aSource.BeginReading(), aSource.Length(),
                     JS::SourceOwnership::Borrowed)) {
      return;
    }
    JS::Rooted<JS::Value> result(cx);
    (void)JS::Evaluate(cx, options, source, &result);
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void Reply(const nsACString& aArgument) {
    const int32_t first = aArgument.FindChar('\n');
    const int32_t second = first < 0 ? -1 : aArgument.FindChar('\n', first + 1);
    if (second < 0) {
      return;
    }
    nsAutoString source(u"globalThis[Symbol.for(\"vge.bridge\")]?.reply("_ns);
    AppendUTF8toUTF16(Substring(aArgument, 0, first), source);
    source.Append(Substring(aArgument, first + 1, second - first - 1).EqualsLiteral("1")
                      ? u", true, "_ns
                      : u", false, "_ns);
    AppendScriptString(source, Substring(aArgument, second + 1));
    source.AppendLiteral(u")");
    Script(source);
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void Message(const nsACString& aJson) {
    nsAutoString source(u"globalThis[Symbol.for(\"vge.bridge\")]?.message("_ns);
    AppendScriptString(source, aJson);
    source.AppendLiteral(u")");
    Script(source);
  }

 private:
  ~PageLink() = default;

  static constexpr double kSnap = 10;
  static constexpr double kSpeed = 12;
  static constexpr double kMaxFrameMs = 100;
  static constexpr double kWheelCooldownMs = 500;

  bool Scrolling() const { return mScrollElement || mScrollWindow; }

  static bool Blocks(nsINode* aNode) {
    for (nsINode* node = aNode; node; node = node->GetFlattenedTreeParentNode()) {
      Element* element = Element::FromNode(node);
      if (!element) {
        continue;
      }
      if (element->IsAnyOfXULElements(nsGkAtoms::scrollbar, nsGkAtoms::scrollcorner,
                                      nsGkAtoms::slider, nsGkAtoms::thumb,
                                      nsGkAtoms::scrollbarbutton)) {
        return true;
      }
      if (element->IsAnyOfHTMLElements(nsGkAtoms::input, nsGkAtoms::textarea) ||
          element->IsEditable()) {
        return true;
      }
      nsCOMPtr<nsIURI> href = element->GetHrefURI();
      if (href) {
        return true;
      }
    }
    return false;
  }

  static bool ScrollsOn(StyleOverflow aOverflow) {
    return aOverflow != StyleOverflow::Hidden && aOverflow != StyleOverflow::Clip;
  }

  MOZ_CAN_RUN_SCRIPT static uint8_t ElementDirections(Element* aElement) {
    if (!aElement->IsHTMLElement() ||
        (aElement->IsHTMLElement(nsGkAtoms::select) &&
         !aElement->HasAttr(nsGkAtoms::multiple))) {
      return 0;
    }
    nsIFrame* frame = aElement->GetPrimaryFrame();
    if (!frame) {
      return 0;
    }
    const nsStyleDisplay* display = frame->StyleDisplay();
    const bool vertical = aElement->ScrollTopMax() > 0 && ScrollsOn(display->mOverflowY);
    const bool horizontal = aElement->ScrollLeftMin() != aElement->ScrollLeftMax() &&
                            !aElement->IsHTMLElement(nsGkAtoms::select) &&
                            ScrollsOn(display->mOverflowX);
    return (vertical ? 1 : 0) | (horizontal ? 2 : 0);
  }

  static uint8_t WindowDirections(nsGlobalWindowInner* aWindow) {
    IgnoredErrorResult rv;
    const bool vertical = aWindow->GetScrollMaxY(rv) != aWindow->GetScrollMinY(rv);
    const bool horizontal = aWindow->GetScrollMaxX(rv) != aWindow->GetScrollMinX(rv);
    return (vertical ? 1 : 0) | (horizontal ? 2 : 0);
  }

  MOZ_CAN_RUN_SCRIPT bool FindScrollable(nsINode* aNode) {
    nsINode* start = aNode;
    while (start) {
      Document* document = start->OwnerDoc();
      Element* scrolling = document->GetScrollingElementNoFlush();
      for (nsINode* node = start; node; node = node->GetFlattenedTreeParentNode()) {
        RefPtr<Element> element = Element::FromNode(node);
        if (!element || element == scrolling) {
          continue;
        }
        if (const uint8_t directions = ElementDirections(element)) {
          mScrollElement = element;
          mScrollDirections = directions;
          return true;
        }
      }
      nsGlobalWindowInner* window = nsGlobalWindowInner::Cast(document->GetInnerWindow());
      if (window) {
        if (const uint8_t directions = WindowDirections(window)) {
          mScrollWindow = window;
          mScrollDirections = directions;
          return true;
        }
      }
      BrowsingContext* context = document->GetBrowsingContext();
      start = context ? context->GetEmbedderElement() : nullptr;
    }
    return false;
  }

  void SetScrollCursor(bool aOn) {
    Document* chrome = mChromeWindow ? nsGlobalWindowInner::Cast(
                                           static_cast<nsPIDOMWindowInner*>(
                                               nsGlobalWindowInner::FromEventTarget(mChromeWindow)))
                                           ->GetExtantDoc()
                                     : nullptr;
    nsPresContext* presContext = chrome ? chrome->GetPresContext() : nullptr;
    nsIWidget* widget = presContext ? presContext->GetRootWidget() : nullptr;
    if (!presContext || !widget) {
      return;
    }
    presContext->EventStateManager()->SetCursor(
        aOn ? StyleCursorKind::AllScroll : StyleCursorKind::Auto, nullptr, {}, Nothing(), widget,
        true);
  }

  MOZ_CAN_RUN_SCRIPT void StartAutoscroll(Event* aEvent, MouseEvent* aMouse) {
    nsCOMPtr<nsINode> node = nsINode::FromEventTargetOrNull(aEvent->GetOriginalTarget());
    if (!node || Blocks(node) || !FindScrollable(node)) {
      return;
    }
    mStartX = mCurrentX = aMouse->ScreenX(CallerType::System);
    mStartY = mCurrentY = aMouse->ScreenY(CallerType::System);
    mErrorX = mErrorY = 0;
    mIgnoreMouse = true;
    mScrollStart = mLastFrame = TimeStamp::Now();
    SetScrollCursor(true);
    RefPtr<PageLink> self = this;
    NS_NewTimerWithCallback(
        getter_AddRefs(mScrollTimer),
        [self](nsITimer*) MOZ_CAN_RUN_SCRIPT_BOUNDARY { self->ScrollFrame(); }, 16,
        nsITimer::TYPE_REPEATING_PRECISE_CAN_SKIP, "VgeAutoscroll"_ns);
  }

  void StopAutoscroll() {
    if (mScrollTimer) {
      mScrollTimer->Cancel();
      mScrollTimer = nullptr;
    }
    if (Scrolling()) {
      SetScrollCursor(false);
    }
    mScrollElement = nullptr;
    mScrollWindow = nullptr;
  }

  static double Accelerate(double aCurrent, double aStart) {
    const double value = (aCurrent - aStart) / kSpeed;
    if (value > 1) {
      return value * std::sqrt(value) - 1;
    }
    if (value < -1) {
      return value * std::sqrt(-value) + 1;
    }
    return 0;
  }

  MOZ_CAN_RUN_SCRIPT void ScrollFrame() {
    if (!Scrolling() || (mScrollElement && !mScrollElement->IsInComposedDoc()) ||
        (mScrollWindow && !mScrollWindow->IsCurrentInnerWindow())) {
      StopAutoscroll();
      return;
    }
    const TimeStamp now = TimeStamp::Now();
    const double compensation =
        std::min(kMaxFrameMs, (now - mLastFrame).ToMilliseconds()) / 20.0;
    mLastFrame = now;
    double x = 0;
    double y = 0;
    if (mScrollDirections & 1) {
      const double wanted = mErrorY + Accelerate(mCurrentY, mStartY) * compensation;
      y = std::trunc(wanted);
      mErrorY = wanted - y;
    }
    if (mScrollDirections & 2) {
      const double wanted = mErrorX + Accelerate(mCurrentX, mStartX) * compensation;
      x = std::trunc(wanted);
      mErrorX = wanted - x;
    }
    if (x == 0 && y == 0) {
      return;
    }
    ScrollToOptions options;
    options.mLeft.Construct(x);
    options.mTop.Construct(y);
    options.mBehavior = ScrollBehavior::Instant;
    if (RefPtr<Element> element = mScrollElement) {
      element->ScrollBy(options);
    } else if (RefPtr<nsGlobalWindowInner> window = mScrollWindow) {
      window->ScrollBy(options);
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandleMouse(Event* aEvent) {
    RefPtr<MouseEvent> mouse = aEvent->AsMouseEvent();
    if (!aEvent->IsTrusted()) {
      return;
    }
    nsAutoString type;
    aEvent->GetType(type);
    const bool capturing = aEvent->EventPhase() == Event_Binding::CAPTURING_PHASE;
    if (type.EqualsLiteral("mousemove")) {
      if (Scrolling()) {
        mCurrentX = mouse->ScreenX(CallerType::System);
        mCurrentY = mouse->ScreenY(CallerType::System);
        if (std::abs(mCurrentX - mStartX) > kSnap || std::abs(mCurrentY - mStartY) > kSnap) {
          mIgnoreMouse = false;
        }
      }
      return;
    }
    if (type.EqualsLiteral("contextmenu")) {
      if (Scrolling() || mSuppressContextMenu) {
        mSuppressContextMenu = false;
        aEvent->PreventDefault();
        aEvent->StopPropagation();
      }
      return;
    }
    if (Scrolling()) {
      if (!capturing) {
        return;
      }
      mouse->PreventClickEvent();
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      if (!mIgnoreMouse) {
        if (type.EqualsLiteral("mousedown")) {
          mSuppressMouseUp = true;
          if (mouse->Button() == 2) {
            mSuppressContextMenu = true;
          }
        }
        StopAutoscroll();
      }
      mIgnoreMouse = false;
      return;
    }
    if (capturing && type.EqualsLiteral("mouseup") && mSuppressMouseUp) {
      mSuppressMouseUp = false;
      mouse->PreventClickEvent();
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      return;
    }
    if (capturing && type.EqualsLiteral("mousedown")) {
      mSuppressMouseUp = false;
      mSuppressContextMenu = false;
      return;
    }
    if (type.EqualsLiteral("mousedown") && !capturing && mouse->Button() == 1 &&
        !aEvent->DefaultPrevented()) {
      StartAutoscroll(aEvent, mouse);
      if (Scrolling()) {
        mouse->PreventClickEvent();
      }
    }
  }

  RefPtr<Element> mScrollElement;
  RefPtr<nsGlobalWindowInner> mScrollWindow;
  nsCOMPtr<nsITimer> mScrollTimer;
  uint8_t mScrollDirections = 0;
  double mStartX = 0;
  double mStartY = 0;
  double mCurrentX = 0;
  double mCurrentY = 0;
  double mErrorX = 0;
  double mErrorY = 0;
  bool mIgnoreMouse = false;
  bool mSuppressMouseUp = false;
  bool mSuppressContextMenu = false;
  int mActiveState = -1;
  TimeStamp mScrollStart;
  TimeStamp mLastFrame;

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void InstallBridge(Document* aDocument) {
    if (!aDocument || aDocument->GetDocShell() != mContent) {
      return;
    }
    nsCOMPtr<nsIGlobalObject> global = aDocument->GetScopeObject();
    if (!global) {
      return;
    }
    AutoEntryScript aes(global, "vge bridge");
    JSContext* cx = aes.cx();
    JS::Rooted<JSObject*> globalObject(cx, JS::CurrentGlobalOrNull(cx));
    if (!globalObject ||
        !JS_DefineFunction(cx, globalObject, "__vgeHostCall", HostCall, 3, 0)) {
      return;
    }
    JS::CompileOptions options(cx);
    options.setFileAndLine("vge-bridge", 1);
    JS::SourceText<char16_t> source;
    if (!source.init(cx, kBridgeSource, std::char_traits<char16_t>::length(kBridgeSource),
                     JS::SourceOwnership::Borrowed)) {
      return;
    }
    JS::Rooted<JS::Value> result(cx);
    (void)JS::Evaluate(cx, options, source, &result);
  }

  void SubtreeDocuments(nsTArray<RefPtr<Document>>& aOut) {
    nsTArray<RefPtr<nsIDocShell>> shells;
    mContent->GetAllDocShellsInSubtree(nsIDocShellTreeItem::typeAll,
                                       nsIDocShell::ENUMERATE_FORWARDS, shells);
    for (nsIDocShell* shell : shells) {
      if (Document* document = shell->GetDocument()) {
        aOut.AppendElement(document);
      }
    }
  }

  static void ClearMatches(Document* aDocument) {
    PresShell* presShell = aDocument->GetPresShell();
    if (!presShell) {
      return;
    }
    if (RefPtr<Selection> selection =
            presShell->GetCurrentSelection(SelectionType::eFind)) {
      selection->RemoveAllRanges(IgnoreErrors());
    }
  }

  MOZ_CAN_RUN_SCRIPT void HighlightMatches(bool aFound, uint32_t* aCurrent,
                                           uint32_t* aTotal) {
    nsTArray<RefPtr<Document>> documents;
    SubtreeDocuments(documents);
    for (Document* document : documents) {
      ClearMatches(document);
    }
    if (!aFound) {
      return;
    }
    RefPtr<dom::Range> foundRange;
    mFind->GetFoundRange(getter_AddRefs(foundRange));
    nsCOMPtr<nsIFind> finder = do_CreateInstance("@mozilla.org/embedcomp/rangefind;1");
    if (!finder) {
      return;
    }
    finder->SetCaseSensitive(mFindMatchCase);
    for (Document* document : documents) {
      RefPtr<PresShell> presShell = document->GetPresShell();
      nsINode* root = document->GetBody();
      if (!root) {
        root = document->GetDocumentElement();
      }
      if (!presShell || !root || *aTotal >= kFindCountLimit) {
        continue;
      }
      RefPtr<Selection> selection =
          presShell->GetCurrentSelection(SelectionType::eFind);
      RefPtr<dom::Range> searchRange = dom::Range::Create(root);
      searchRange->SelectNodeContents(*root, IgnoreErrors());
      RefPtr<dom::Range> start = searchRange->CloneRange();
      start->Collapse(true);
      RefPtr<dom::Range> end = searchRange->CloneRange();
      end->Collapse(false);
      RefPtr<dom::Range> match;
      while (*aTotal < kFindCountLimit &&
             NS_SUCCEEDED(finder->Find(mFindText, searchRange, start, end,
                                       getter_AddRefs(match))) &&
             match) {
        ++*aTotal;
        if (foundRange && match->GetStartContainer() == foundRange->GetStartContainer() &&
            match->StartOffset() == foundRange->StartOffset()) {
          *aCurrent = *aTotal;
        }
        if (selection) {
          selection->AddRangeAndSelectFramesAndNotifyListeners(*match, IgnoreErrors());
        }
        start = match->CloneRange();
        start->Collapse(false);
      }
      presShell->RepaintSelection(nsISelectionController::SELECTION_FIND);
    }
  }

  MOZ_CAN_RUN_SCRIPT void CloseFind() {
    if (!mFindOpen) {
      return;
    }
    mFindOpen = false;
    nsTArray<RefPtr<Document>> documents;
    SubtreeDocuments(documents);
    for (Document* document : documents) {
      ClearMatches(document);
      if (RefPtr<PresShell> presShell = document->GetPresShell()) {
        presShell->RepaintSelection(nsISelectionController::SELECTION_FIND);
      }
    }
    if (mFind) {
      mFind->CollapseSelection();
      mFind->SetSelectionModeAndRepaint(nsISelectionController::SELECTION_ON);
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandleKey(Event* aEvent,
                                             const WidgetKeyboardEvent& aKey) {
    if (Scrolling()) {
      if (aKey.mKeyCode == NS_VK_ESCAPE) {
        StopAutoscroll();
      }
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      return;
    }
    nsAutoCString code;
    code.AppendInt(aKey.mKeyCode);
    const uint32_t mods = ModsOf(aKey);
    const Binding* binding =
        FocusIsEditable()
            ? FindBinding({"editable", "anywhere"}, "key", code, mods)
            : FindBinding({"page", "anywhere"}, "key", code, mods);
    if (!binding || (aKey.mIsRepeat && !binding->mRepeat)) {
      return;
    }
    const bool capturing = aEvent->EventPhase() == Event_Binding::CAPTURING_PHASE;
    if (capturing != binding->mReserved) {
      return;
    }
    if (!capturing && aEvent->DefaultPrevented()) {
      return;
    }
    if (Run(binding->mCommand, nullptr)) {
      aEvent->PreventDefault();
      if (capturing) {
        aEvent->StopPropagation();
      }
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandleWheel(Event* aEvent,
                                               const WidgetWheelEvent& aWheel) {
    if (Scrolling()) {
      aEvent->PreventDefault();
      if ((TimeStamp::Now() - mScrollStart).ToMilliseconds() >= kWheelCooldownMs) {
        StopAutoscroll();
      }
      return;
    }
    if (aEvent->DefaultPrevented() || aWheel.mDeltaY == 0.0 ||
        aWheel.mDeltaMode == WheelEvent_Binding::DOM_DELTA_PIXEL) {
      return;
    }
    const nsLiteralCString direction =
        aWheel.mDeltaY < 0 ? "up"_ns : "down"_ns;
    const Binding* binding =
        FindBinding({"page", "anywhere"}, "wheel", direction, ModsOf(aWheel));
    if (binding && Run(binding->mCommand, nullptr)) {
      aEvent->PreventDefault();
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandleLinkClick(Event* aEvent) {
    XULCommandEvent* click = aEvent->AsXULCommandEvent();
    if (!click || (click->Button() != 0 && click->Button() != 1)) {
      return;
    }
    nsAutoCString button;
    button.AppendInt(click->Button());
    const Binding* binding =
        FindBinding({"link"}, "click", button, ModsOf(*click));
    if (binding && Run(binding->mCommand, click)) {
      aEvent->PreventDefault();
    }
  }

  bool OpenLink(XULCommandEvent* aClick, const char* aDisposition) {
    if (!aClick) {
      return false;
    }
    const char* disposition = aDisposition;
    RefPtr<Event> source = aClick->GetSourceEvent();
    if (!strcmp(disposition, "background") && source && !source->IsTrusted()) {
      disposition = "foreground";
    }
    Element* link = Element::FromEventTargetOrNull(aClick->GetTarget());
    nsCOMPtr<nsIURI> uri = link ? link->GetHrefURI() : nullptr;
    return uri && PageLinkOpenTab(uri, disposition);
  }

  void Zoom(PageCommand aCommand) {
    BrowsingContext* context = mContent->GetBrowsingContext();
    if (!context) {
      return;
    }
    const float current = context->FullZoom();
    float next = 1.0f;
    if (aCommand == PageCommand::ZoomIn) {
      next = kZoomFactors[std::size(kZoomFactors) - 1];
      for (float factor : kZoomFactors) {
        if (factor > current + 0.001f) {
          next = factor;
          break;
        }
      }
    } else if (aCommand == PageCommand::ZoomOut) {
      next = kZoomFactors[0];
      for (float factor : kZoomFactors) {
        if (factor < current - 0.001f) {
          next = factor;
        }
      }
    }
    (void)context->SetFullZoom(next);
    SendState();
  }

  void SendState() {
    if (!mNavigation) {
      return;
    }
    nsAutoCString url;
    nsCOMPtr<nsIURI> uri;
    mNavigation->GetCurrentURI(getter_AddRefs(uri));
    if (uri) {
      uri->GetSpec(url);
    }
    nsAutoString title;
    if (Document* document = mContent->GetDocument()) {
      document->GetTitle(title);
    }
    bool back = false;
    bool forward = false;
    bool loading = false;
    mNavigation->GetCanGoBack(&back);
    mNavigation->GetCanGoForward(&forward);
    if (mProgress) {
      mProgress->GetIsLoadingDocument(&loading);
    }
    float zoom = 1.0f;
    if (BrowsingContext* context = mContent->GetBrowsingContext()) {
      zoom = context->FullZoom();
    }
    if (IsErrorPageUrl(url) && !mErrorUrl.IsEmpty()) {
      url = mErrorUrl;
    }
    std::string json = "{\"type\":\"state\",\"url\":";
    AppendJsonString(json, url);
    json += ",\"title\":";
    AppendJsonString(json, NS_ConvertUTF16toUTF8(title));
    json += back ? ",\"canGoBack\":true" : ",\"canGoBack\":false";
    json += forward ? ",\"canGoForward\":true" : ",\"canGoForward\":false";
    json += loading ? ",\"loading\":true" : ",\"loading\":false";
    json += ",\"error\":";
    AppendJsonString(json, mLoadError);
    json += mHasContent ? ",\"hasContent\":true" : ",\"hasContent\":false";
    json += ",\"audible\":false,\"mediaPlaying\":false";
    char zoomText[32];
    snprintf(zoomText, sizeof(zoomText), ",\"zoom\":%.4f}", zoom);
    json += zoomText;
    SendToHost(json);
  }

  nsCOMPtr<nsIDocShell> mContent;
  nsCOMPtr<nsIWebNavigation> mNavigation;
  nsCOMPtr<nsIWebProgress> mProgress;
  RefPtr<EventTarget> mChromeWindow;
  const bool mShell;
  nsCOMPtr<nsITypeAheadFind> mFind;
  nsString mFindText;
  bool mFindOpen = false;
  bool mFindMatchCase = false;
  nsCString mPendingUrl;
  nsCString mLoadError;
  nsCString mErrorUrl;
  bool mHasContent = false;
};

NS_IMPL_ISUPPORTS(PageLink, nsIDOMEventListener, nsIWebProgressListener,
                  nsISupportsWeakReference)

NS_IMETHODIMP
PageLink::OnStateChange(nsIWebProgress* aWebProgress, nsIRequest* aRequest,
                        uint32_t aStateFlags, nsresult aStatus) {
  if (aWebProgress != mProgress) {
    return NS_OK;
  }
  bool isTopLevel = false;
  if (!aWebProgress || NS_FAILED(aWebProgress->GetIsTopLevel(&isTopLevel)) ||
      !isTopLevel) {
    return NS_OK;
  }
  const bool isTop =
      (aStateFlags & (nsIWebProgressListener::STATE_IS_NETWORK |
                      nsIWebProgressListener::STATE_IS_WINDOW)) != 0;
  if (!isTop) {
    return NS_OK;
  }
  if (aStateFlags & nsIWebProgressListener::STATE_START) {
    if (aStateFlags & nsIWebProgressListener::STATE_IS_DOCUMENT) {
      mHasContent = false;
    }
    nsCString reqUrl = RequestUrlOf(aRequest);
    if (!reqUrl.IsEmpty() && !IsErrorPageUrl(reqUrl) &&
        !reqUrl.EqualsLiteral("about:blank")) {
      mPendingUrl = reqUrl;
      mLoadError.Truncate();
      mErrorUrl.Truncate();
    }
    SendState();
  } else if (aStateFlags & nsIWebProgressListener::STATE_STOP) {
    if (aStatus == NS_BINDING_ABORTED) {
      // User stopped load or superseded by a new navigation — not an error.
    } else if (NS_FAILED(aStatus)) {
      const char* code = ErrorCodeForStatus(aStatus);
      if (*code) {
        mLoadError.Assign(code);
        nsCString reqUrl = RequestUrlOf(aRequest);
        mErrorUrl = (!reqUrl.IsEmpty() && !IsErrorPageUrl(reqUrl)) ? reqUrl
                                                                   : mPendingUrl;
        mHasContent = false;
      }
    } else {
      nsAutoCString curUrl;
      nsCOMPtr<nsIURI> uri;
      if (mNavigation && NS_SUCCEEDED(mNavigation->GetCurrentURI(getter_AddRefs(uri))) && uri) {
        uri->GetSpec(curUrl);
      }
      if (IsErrorPageUrl(curUrl)) {
        if (mLoadError.IsEmpty()) {
          mLoadError.AssignLiteral("load_failed");
        }
        if (mErrorUrl.IsEmpty()) {
          mErrorUrl = mPendingUrl;
        }
        mHasContent = false;
      } else if (!curUrl.IsEmpty() && !curUrl.EqualsLiteral("about:blank")) {
        mLoadError.Truncate();
        mErrorUrl.Truncate();
        mHasContent = true;
      }
    }
    SendState();
  }
  return NS_OK;
}

NS_IMETHODIMP
PageLink::OnProgressChange(nsIWebProgress*, nsIRequest*, int32_t, int32_t,
                           int32_t, int32_t) {
  return NS_OK;
}

NS_IMETHODIMP
PageLink::OnLocationChange(nsIWebProgress* aWebProgress, nsIRequest* aRequest,
                           nsIURI* aLocation, uint32_t aFlags) {
  if (aWebProgress == mProgress) {
    SendState();
  }
  return NS_OK;
}

NS_IMETHODIMP
PageLink::OnStatusChange(nsIWebProgress*, nsIRequest*, nsresult,
                         const char16_t*) {
  return NS_OK;
}

NS_IMETHODIMP
PageLink::OnSecurityChange(nsIWebProgress*, nsIRequest*, uint32_t) {
  return NS_OK;
}

NS_IMETHODIMP
PageLink::OnContentBlockingEvent(nsIWebProgress*, nsIRequest*, uint32_t) {
  return NS_OK;
}

StaticRefPtr<PageLink> sPageLink;

LRESULT CALLBACK ReceiverProc(HWND aWindow, UINT aMessage, WPARAM aWParam,
                              LPARAM aLParam) {
  static const UINT command = ::RegisterWindowMessageW(L"VgePageCommand");
  static const UINT keymap = ::RegisterWindowMessageW(L"VgeKeymapChanged");
  static const UINT place = ::RegisterWindowMessageW(L"VgePlace");
  static const UINT focus = ::RegisterWindowMessageW(L"VgeFocus");
  if (aMessage == focus) {
    if (sOwn) {
      ::SetFocus(sOwn);
    }
    return 0;
  }
  if (aMessage == place) {
    if (sOwn) {
      const int x = int(int16_t(aWParam & 0xFFFF));
      const int y = int(int16_t((aWParam >> 16) & 0xFFFF));
      const uint64_t packed = uint64_t(aLParam);
      const int width = int(packed & 0xFFFF);
      const int height = int((packed >> 16) & 0xFFFF);
      const uint32_t flags = uint32_t(packed >> 32);
      UINT swp = SWP_NOACTIVATE;
      if (!(flags & 4)) {
        swp |= SWP_NOZORDER;
      }
      if (flags & 1) {
        swp |= SWP_SHOWWINDOW;
      } else if (flags & 2) {
        swp |= SWP_HIDEWINDOW;
      }
      ::SetWindowPos(sOwn, HWND_TOP, x, y, width, height, swp);
      if ((flags & 3) != 0) {
        RefPtr<PageLink> link = sPageLink.get();
        if (link) {
          const bool shown = (flags & 1) != 0;
          NS_DispatchToMainThread(NS_NewRunnableFunction(
              "VgePageActive", [link, shown]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
                link->SetActive(shown);
              }));
        }
      }
    }
    return 0;
  }
  if (aMessage == command) {
    if (!sIpcToken.empty()) {
      return 0;
    }
    RefPtr<PageLink> link = sPageLink.get();
    if (link) {
      NS_DispatchToMainThread(NS_NewRunnableFunction(
          "VgePageCommand", [link, aWParam]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
            link->RunPage(static_cast<PageCommand>(aWParam));
          }));
    }
    return 0;
  }
  if (aMessage == keymap) {
    LoadKeymap();
    return 0;
  }
  if (aMessage == WM_COPYDATA) {
    if (sHost && reinterpret_cast<HWND>(aWParam) != sHost) {
      return FALSE;
    }
    auto* data = reinterpret_cast<const COPYDATASTRUCT*>(aLParam);
    RefPtr<PageLink> link = sPageLink.get();
    if (!link || !data || !data->lpData || data->cbData == 0) {
      return FALSE;
    }
    nsDependentCSubstring raw(static_cast<const char*>(data->lpData),
                              data->cbData);
    nsDependentCSubstring payload(raw);
    if (!sIpcToken.empty()) {
      const int32_t tokEnd = raw.FindChar('\n');
      if (tokEnd < 0 ||
          !ConstantTimeTokenMatch(Substring(raw, 0, tokEnd), sIpcToken)) {
        return FALSE;
      }
      payload.Rebind(raw, tokEnd + 1);
    }
    if (data->dwData == kViewTag && payload.Length() > 0) {
      const int32_t split = payload.FindChar('\n');
      nsCString verb(split < 0 ? nsDependentCSubstring(payload) : Substring(payload, 0, split));
      nsCString argument;
      if (split >= 0) {
        argument = Substring(payload, split + 1);
      }
      NS_DispatchToMainThread(NS_NewRunnableFunction(
          "VgeViewCommand", [link, verb, argument]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
            if (verb.EqualsLiteral("load")) {
              link->Load(argument);
            } else if (verb.EqualsLiteral("cmd")) {
              link->RunPage(static_cast<PageCommand>(atoi(argument.get())));
            } else if (verb.EqualsLiteral("script")) {
              if (!link->IsShell() && sAllowScript) {
                link->Script(NS_ConvertUTF8toUTF16(argument));
              }
            } else if (verb.EqualsLiteral("history")) {
              link->SendHistory();
            } else if (verb.EqualsLiteral("reply")) {
              if (!link->IsShell() && sAllowScript) {
                link->Reply(argument);
              }
            } else if (verb.EqualsLiteral("message")) {
              if (!link->IsShell() && sAllowScript) {
                link->Message(argument);
              }
            } else if (verb.EqualsLiteral("active")) {
              link->SetActive(!argument.EqualsLiteral("0"));
            } else if (verb.EqualsLiteral("go")) {
              nsAutoCString source("history.go(");
              source.AppendInt(atoi(argument.get()));
              source.Append(")");
              link->Script(NS_ConvertUTF8toUTF16(source));
            } else if (verb.EqualsLiteral("cdp")) {
              link->HandleCdp(argument);
            }
          }));
      return TRUE;
    }
    if (data->dwData != kFindTag || payload.Length() < 3) {
      return FALSE;
    }
    const char* bytes = payload.BeginReading();
    const bool backwards = bytes[0] == '1';
    const bool matchCase = bytes[1] == '1';
    const bool close = bytes[2] == '1';
    nsString text = NS_ConvertUTF8toUTF16(
        Span<const char>(bytes + 3, payload.Length() - 3));
    NS_DispatchToMainThread(NS_NewRunnableFunction(
        "VgePageFind", [link, text, backwards, matchCase,
                        close]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
          link->Find(text, backwards, matchCase, close);
        }));
    return TRUE;
  }
  return ::DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
}

HWND CreateReceiver() {
  WNDCLASSW windowClass = {};
  windowClass.lpfnWndProc = ReceiverProc;
  windowClass.hInstance = ::GetModuleHandleW(nullptr);
  windowClass.lpszClassName = L"VgePageReceiver";
  ::RegisterClassW(&windowClass);
  return ::CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0,
                           HWND_MESSAGE, nullptr, windowClass.hInstance,
                           nullptr);
}

}  // namespace

void StartPageLink(HWND aHost, HWND aOwn, nsIDocShell* aContent,
                   Document* aChromeDocument, bool aShell) {
  nsPIDOMWindowInner* inner = aChromeDocument->GetInnerWindow();
  if (!aHost || !aContent || !inner) {
    return;
  }
  sHost = aHost;
  sOwn = aOwn;
  if (const char* token = PR_GetEnv("VGE_IPC_TOKEN")) {
    sIpcToken = token;
    _putenv("VGE_IPC_TOKEN=");
    ::SetEnvironmentVariableW(L"VGE_IPC_TOKEN", nullptr);
  }
  if (aShell) {
    if (const char* hostTok = PR_GetEnv("VGE_HOST_TOKEN")) {
      std::string tok(hostTok);
      bool allHex = !tok.empty() && tok.size() <= 128;
      for (unsigned char c : tok) {
        if (!((c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') ||
              (c >= 'A' && c <= 'F'))) {
          allHex = false;
          break;
        }
      }
      if (allHex) {
        sHostToken = std::move(tok);
      }
      _putenv("VGE_HOST_TOKEN=");
      ::SetEnvironmentVariableW(L"VGE_HOST_TOKEN", nullptr);
    }
  }
  sAllowScript = !aShell && PR_GetEnv("VGE_BRIDGE") != nullptr;
  LoadKeymap();
  Preferences::SetInt("mousewheel.with_control.action", 1);
  RefPtr<PageLink> link =
      new PageLink(aContent, nsGlobalWindowInner::Cast(inner), aShell);
  sPageLink = link;
  link->Attach();
  if (!aShell) {
    dom::gConsoleSink = ConsoleToHost;
    if (nsCOMPtr<nsIConsoleService> console =
            do_GetService(NS_CONSOLESERVICE_CONTRACTID)) {
      console->RegisterListener(new ErrorsToHost());
    }
  }
  sReceiver = CreateReceiver();
  SendToHost("{\"type\":\"hello\"}");
}

bool PageLinkOpenTab(nsIURI* aURI, const char* aDisposition) {
  if (!sHost || !aURI || !IsAllowedWebNavigationURI(aURI, /*aAllowFile=*/false)) {
    return false;
  }
  nsAutoCString url;
  aURI->GetSpec(url);
  std::string json = "{\"type\":\"openTab\",\"url\":";
  AppendJsonString(json, url);
  json += ",\"disposition\":";
  AppendJsonString(json, nsDependentCString(aDisposition));
  json += "}";
  SendToHost(json);
  return true;
}

namespace {

void SendToHostWithToken(HWND aHost, HWND aSender, const std::string& aToken,
                         const std::string& aJson) {
  if (!aHost || !::IsWindow(aHost)) {
    return;
  }
  const std::string framed = aToken.empty() ? aJson : (aToken + "\n" + aJson);
  COPYDATASTRUCT data = {kCopyDataTag, DWORD(framed.size()),
                         const_cast<char*>(framed.data())};
  DWORD_PTR result = 0;
  ::SendMessageTimeoutW(aHost, WM_COPYDATA, reinterpret_cast<WPARAM>(aSender),
                        reinterpret_cast<LPARAM>(&data), SMTO_ABORTIFHUNG, 200,
                        &result);
}

class RemotePageLink;
static std::vector<RemotePageLink*> sRemoteLinks;

struct PendingPermission {
  nsCOMPtr<nsIContentPermissionRequest> request;
  nsCOMPtr<nsIPrincipal> principal;
  nsTArray<nsCString> types;
  bool persistable = true;
  RemotePageLink* owner = nullptr;
};

static std::unordered_map<uint64_t, PendingPermission> sPendingPermissions;
static uint64_t sNextPermissionId = 1;

MOZ_CAN_RUN_SCRIPT_BOUNDARY static void CancelPendingPermissionsFor(
    RemotePageLink* aOwner) {
  std::vector<nsCOMPtr<nsIContentPermissionRequest>> toCancel;
  for (auto it = sPendingPermissions.begin();
       it != sPendingPermissions.end();) {
    if (it->second.owner == aOwner) {
      toCancel.push_back(it->second.request);
      it = sPendingPermissions.erase(it);
    } else {
      ++it;
    }
  }
  for (auto& req : toCancel) {
    if (req) {
      req->Cancel();
    }
  }
}

class RemotePageLink final : public nsIDOMEventListener,
                             public nsIWebProgressListener,
                             public nsSupportsWeakReference {
 public:
  NS_DECL_ISUPPORTS
  NS_DECL_NSIWEBPROGRESSLISTENER

  RemotePageLink(HWND aHost, HWND aOwn, uint64_t aViewId,
                 const std::string& aToken, CanonicalBrowsingContext* aBC,
                 Element* aBrowser, EventTarget* aChromeWindow)
      : mHost(aHost),
        mOwn(aOwn),
        mViewId(aViewId),
        mToken(aToken),
        mBC(aBC),
        mBrowser(aBrowser),
        mChromeWindow(aChromeWindow) {}

  void BindContextListeners() {
    if (mProgress) {
      mProgress->RemoveProgressListener(this);
      mProgress = nullptr;
    }
    if (mMediaController) {
      mMediaController->RemoveEventListener(u"audiblechange"_ns, this, false);
      mMediaController->RemoveEventListener(u"playbackstatechange"_ns, this,
                                            false);
      mMediaController->RemoveEventListener(u"activated"_ns, this, false);
      mMediaController->RemoveEventListener(u"deactivated"_ns, this, false);
      mMediaController = nullptr;
    }
    if (!mBC || mBC->IsDiscarded()) {
      return;
    }
    if (BrowsingContextWebProgress* wp = mBC->GetWebProgress()) {
      mProgress = wp;
      wp->AddProgressListener(this, nsIWebProgress::NOTIFY_ALL);
    }
    if (CanonicalBrowsingContext* top = mBC->Top()) {
      mMediaController = top->GetMediaController();
      if (mMediaController) {
        mMediaController->AddEventListener(u"audiblechange"_ns, this, false);
        mMediaController->AddEventListener(u"playbackstatechange"_ns, this,
                                           false);
        mMediaController->AddEventListener(u"activated"_ns, this, false);
        mMediaController->AddEventListener(u"deactivated"_ns, this, false);
      }
    }
  }

  void RefreshContext() {
    if (!mBrowser) {
      return;
    }
    RefPtr<nsFrameLoaderOwner> owner = do_QueryObject(mBrowser);
    RefPtr<nsFrameLoader> loader = owner ? owner->GetFrameLoader() : nullptr;
    RefPtr<BrowsingContext> bc = loader ? loader->GetBrowsingContext() : nullptr;
    RefPtr<CanonicalBrowsingContext> current = bc ? bc->Canonical() : nullptr;
    if (current && current != mBC) {
      VgeCdpOnParentDetach(mBC);
      mBC = current;
      if (!mBC->GetSessionHistory()) {
        mBC->InitSessionHistory();
      }
      mBC->SetExplicitActive(mActiveState == 0
                                 ? ExplicitActiveStatus::Inactive
                                 : ExplicitActiveStatus::Active,
                             IgnoreErrors());
      if (Document* chromeDoc = mBrowser->OwnerDoc()) {
        if (nsPIDOMWindowOuter* piWin = chromeDoc->GetWindow()) {
          if (nsCOMPtr<nsIBrowserDOMWindow> opener =
                  nsGlobalWindowOuter::Cast(piWin)->GetBrowserDOMWindow()) {
            if (BrowserParent* bp = BrowserParent::GetFrom(mBrowser)) {
              bp->SetBrowserDOMWindow(opener);
            }
          }
        }
      }
      BindContextListeners();
    } else if (mBC && !mBC->IsDiscarded()) {
      CanonicalBrowsingContext* top = mBC->Top();
      RefPtr<mozilla::dom::MediaController> mc =
          top ? top->GetMediaController() : nullptr;
      if (mc != mMediaController) {
        BindContextListeners();
      }
    }
  }

  void Attach() {
    BindContextListeners();
    if (mBrowser) {
      mBrowser->AddSystemEventListener(u"DOMTitleChanged"_ns, this, false,
                                       false);
      mBrowser->AddSystemEventListener(u"pagetitlechanged"_ns, this, false,
                                       false);
      mBrowser->AddSystemEventListener(u"oop-browser-crashed"_ns, this, false,
                                       false);
      mBrowser->AddSystemEventListener(u"XULFrameLoaderCreated"_ns, this, false,
                                       false);
    }
    if (mChromeWindow) {
      mChromeWindow->AddSystemEventListener(u"keydown"_ns, this, true, false);
    }
    sRemoteLinks.push_back(this);
    mReceiver = CreateInstanceReceiver();
    char ownHex[32];
    snprintf(ownHex, sizeof(ownHex), "%llx",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(mOwn)));
    std::string hello = "{\"type\":\"hello\",\"viewId\":" +
                        std::to_string(mViewId) + ",\"window\":\"";
    hello += ownHex;
    hello += "\"}";
    SendJson(hello);
    SendState();
  }

  void Detach() {
    CancelPendingPermissionsFor(this);
    for (size_t i = 0; i < sRemoteLinks.size(); ++i) {
      if (sRemoteLinks[i] == this) {
        sRemoteLinks.erase(sRemoteLinks.begin() + i);
        break;
      }
    }
    if (mProgress) {
      mProgress->RemoveProgressListener(this);
      mProgress = nullptr;
    }
    if (mMediaController) {
      mMediaController->RemoveEventListener(u"audiblechange"_ns, this, false);
      mMediaController->RemoveEventListener(u"playbackstatechange"_ns, this, false);
      mMediaController->RemoveEventListener(u"activated"_ns, this, false);
      mMediaController->RemoveEventListener(u"deactivated"_ns, this, false);
      mMediaController = nullptr;
    }
    if (mBrowser) {
      mBrowser->RemoveSystemEventListener(u"DOMTitleChanged"_ns, this, false);
      mBrowser->RemoveSystemEventListener(u"pagetitlechanged"_ns, this, false);
      mBrowser->RemoveSystemEventListener(u"oop-browser-crashed"_ns, this,
                                          false);
      mBrowser->RemoveSystemEventListener(u"XULFrameLoaderCreated"_ns, this,
                                          false);
      mBrowser = nullptr;
    }
    if (mChromeWindow) {
      mChromeWindow->RemoveSystemEventListener(u"keydown"_ns, this, true);
      mChromeWindow = nullptr;
    }
    if (mActiveState == 1) {
      SetColdMemoryViewActive(false);
      mActiveState = 0;
    }
    if (mReceiver) {
      ::SetWindowLongPtrW(mReceiver, GWLP_USERDATA, 0);
      ::DestroyWindow(mReceiver);
      mReceiver = nullptr;
    }
    VgeCdpOnParentDetach(mBC);
    mBC = nullptr;
  }

  void HandleCdp(const nsACString& aJson) {
    RefreshContext();
    HandleParentCdpCommand(mBC, mBrowser, mHost, mReceiver, mViewId, mToken,
                           aJson);
  }

  HWND Receiver() const { return mReceiver; }

  void SetActive(bool aActive) {
    if (mActiveState != int(aActive)) {
      if (mActiveState == 1 && !aActive) {
        SetColdMemoryViewActive(false);
      } else if (mActiveState != 1 && aActive) {
        SetColdMemoryViewActive(true);
      }
      mActiveState = int(aActive);
    }
    if (mBC && !mBC->IsDiscarded()) {
      mBC->SetExplicitActive(aActive ? ExplicitActiveStatus::Active
                                     : ExplicitActiveStatus::Inactive,
                             IgnoreErrors());
    }
  }

  void Find(const nsACString& aPayload) {
    if (!mBC || mBC->IsDiscarded()) {
      return;
    }
    BrowserParent* bp = nullptr;
    if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
      bp = wgp->GetBrowserParent();
    }
    if (!bp && mBrowser) {
      bp = BrowserParent::GetFrom(mBrowser);
    }
    if (!bp) {
      return;
    }
    auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
    empty->CopyExternalData("", 0);
    nsAutoString msg(u"VgeFind:"_ns);
    msg.Append(NS_ConvertUTF8toUTF16(aPayload));
    (void)bp->SendAsyncMessage(msg, WrapNotNull(empty.get()));
  }

  void SendFindResult(bool aFound, uint32_t aCurrent, uint32_t aTotal) {
    char json[128];
    snprintf(json, sizeof(json),
             "{\"type\":\"findResult\",\"viewId\":%llu,\"found\":%s,"
             "\"current\":%u,\"total\":%u}",
             static_cast<unsigned long long>(mViewId),
             aFound ? "true" : "false", aCurrent, aTotal);
    SendJson(json);
  }

  void OpenTab(nsIURI* aURI, const char* aDisposition) {
    RemotePageLinkOpenTab(mHost, mReceiver, mViewId, mToken, aURI, aDisposition);
  }

  void SendContextMenu(const nsACString& aPayload) {
    if (aPayload.IsEmpty() || aPayload.First() != '{') {
      return;
    }
    std::string json = "{\"type\":\"contextMenu\",\"viewId\":" +
                       std::to_string(mViewId) + ",";
    json.append(aPayload.BeginReading() + 1, aPayload.Length() - 1);
    SendJson(json);
  }

  void SendDomFullscreen(bool aEnter) {
    mDomFullscreen = aEnter;
    std::string json = "{\"type\":\"command\",\"viewId\":" +
                       std::to_string(mViewId) + ",\"command\":\"" +
                       (aEnter ? "domFullscreenEnter" : "domFullscreenExit") +
                       "\"}";
    SendJson(json);
  }

  dom::Element* BrowserElement() const { return mBrowser; }

  void SendPermissionPrompt(uint64_t aReqId, const nsACString& aType,
                            const nsACString& aOrigin) {
    std::string cmd = "permissionPrompt:";
    cmd += std::to_string(aReqId);
    cmd += "|";
    cmd.append(aType.BeginReading(), aType.Length());
    cmd += "|";
    cmd.append(aOrigin.BeginReading(), aOrigin.Length());
    std::string json = "{\"type\":\"command\",\"viewId\":" +
                       std::to_string(mViewId) + ",\"command\":";
    AppendJsonString(json, nsDependentCString(cmd.data(), cmd.size()));
    json += "}";
    SendJson(json);
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandlePermissionReply(
      const nsACString& aArg) {
    const int32_t sep1 = aArg.FindChar(':');
    if (sep1 <= 0) {
      return;
    }
    nsCString idStr(Substring(aArg, 0, sep1));
    const uint64_t reqId = std::strtoull(idStr.get(), nullptr, 10);
    auto it = sPendingPermissions.find(reqId);
    if (it == sPendingPermissions.end()) {
      return;
    }
    PendingPermission pending = std::move(it->second);
    sPendingPermissions.erase(it);
    nsDependentCSubstring rest(Substring(aArg, sep1 + 1));
    const int32_t sep2 = rest.FindChar(':');
    const bool allow =
        (sep2 < 0 ? rest : Substring(rest, 0, sep2)).EqualsLiteral("1");
    const bool remember =
        sep2 < 0 ? pending.persistable
                 : Substring(rest, sep2 + 1).EqualsLiteral("1");
    if (pending.persistable && remember && pending.principal) {
      if (nsCOMPtr<nsIPermissionManager> pm =
              do_GetService(NS_PERMISSIONMANAGER_CONTRACTID)) {
        const uint32_t action = allow ? nsIPermissionManager::ALLOW_ACTION
                                      : nsIPermissionManager::DENY_ACTION;
        const uint32_t expire =
            pending.principal->GetPrivateBrowsingId() > 0
                ? nsIPermissionManager::EXPIRE_SESSION
                : nsIPermissionManager::EXPIRE_NEVER;
        for (const nsCString& permType : pending.types) {
          pm->AddFromPrincipal(pending.principal, permType, action, expire, 0);
        }
      }
    }
    if (pending.request) {
      if (allow) {
        pending.request->Allow(JS::UndefinedHandleValue);
      } else {
        pending.request->Cancel();
      }
    }
  }

  void SendPermitUnloadReply(const nsACString& aReqId, bool aAllow) {
    std::string cmd = "permitUnload:";
    cmd.append(aReqId.BeginReading(), aReqId.Length());
    cmd += aAllow ? ":1" : ":0";
    std::string json = "{\"type\":\"command\",\"viewId\":" +
                       std::to_string(mViewId) + ",\"command\":";
    AppendJsonString(json, nsDependentCString(cmd.c_str(), cmd.size()));
    json += "}";
    SendJson(json);
  }

  void PermitUnload(const nsACString& aReqId) {
    if (IsRemoteDead()) {
      SendPermitUnloadReply(aReqId, true);
      return;
    }
    WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal();
    if (!wgp) {
      SendPermitUnloadReply(aReqId, true);
      return;
    }
    RefPtr<RemotePageLink> self(this);
    nsCString reqId(aReqId);
    wgp->CheckIfUnloadingIsCanceledForTraversable(
        nullptr,
        nsIDocumentViewer::PermitUnloadAction::eDontPromptAndDontUnload,
        [self, reqId](nsIDocumentViewer::PermitUnloadResult aResult) {
          self->SendPermitUnloadReply(
              reqId, aResult == nsIDocumentViewer::eContinue);
        });
  }

  void SendEditCommand(const char16_t* aCmd) {
    if (!mBC || mBC->IsDiscarded()) {
      return;
    }
    BrowserParent* bp = nullptr;
    if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
      bp = wgp->GetBrowserParent();
    }
    if (!bp && mBrowser) {
      bp = BrowserParent::GetFrom(mBrowser);
    }
    if (!bp) {
      return;
    }
    auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
    empty->CopyExternalData("", 0);
    nsAutoString msg(u"VgeEdit:"_ns);
    msg.Append(aCmd);
    (void)bp->SendAsyncMessage(msg, WrapNotNull(empty.get()));
  }

  void SendDownload(const nsACString& aUrl, const nsACString& aFilename,
                    const nsACString& aMime, const nsACString& aCookies,
                    const nsACString& aReferer) {
    std::string json = "{\"type\":\"download\",\"viewId\":" +
                       std::to_string(mViewId) + ",\"url\":";
    AppendJsonString(json, aUrl);
    json += ",\"filename\":";
    AppendJsonString(json, aFilename);
    json += ",\"mime\":";
    AppendJsonString(json, aMime);
    json += ",\"cookies\":";
    AppendJsonString(json, aCookies);
    json += ",\"referer\":";
    AppendJsonString(json, aReferer);
    json += "}";
    SendJson(json);
  }

  void NoteFirstPaint(const nsACString& aUrl) {
    if (aUrl.IsEmpty() || aUrl.EqualsLiteral("about:blank") ||
        IsErrorPageUrl(aUrl)) {
      return;
    }
    if (!mHasContent) {
      mHasContent = true;
      mLoadError.Truncate();
      mErrorUrl.Truncate();
      SendState();
    }
  }

  CanonicalBrowsingContext* BrowsingContextPtr() const { return mBC; }

  bool IsRemoteDead() const {
    return !mBC || mBC->IsDiscarded() || (mBrowser && !BrowserParent::GetFrom(mBrowser));
  }

  void NotifyCrashed() {
    if (mNotifiedCrash) {
      return;
    }
    mNotifiedCrash = true;
    char json[96];
    snprintf(json, sizeof(json),
             "{\"type\":\"crashed\",\"viewId\":%llu,\"code\":1}",
             static_cast<unsigned long long>(mViewId));
    SendJson(json);
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void Load(const nsACString& aUrl) {
    RefreshContext();
    if (IsRemoteDead()) {
      NotifyCrashed();
      return;
    }
    nsCOMPtr<nsIURI> uri;
    if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), aUrl))) {
      return;
    }
    if (!IsAllowedWebNavigationURI(uri, /*aAllowFile=*/true)) {
      return;
    }
    LoadURIOptions options;
    if (uri->SchemeIs("http") || uri->SchemeIs("https")) {
      options.mTriggeringPrincipal =
          NullPrincipal::CreateWithoutOriginAttributes();
    } else {
      options.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
    }
    if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
      nsAutoCString curSpec;
      if (nsCOMPtr<nsIURI> curUri = wgp->GetDocumentURI()) {
        curUri->GetSpec(curSpec);
      }
      if (curSpec.EqualsLiteral("about:blank")) {
        int32_t shCount = 0;
        if (nsISHistory* sh = mBC->GetSessionHistory()) {
          sh->GetCount(&shCount);
        }
        if (shCount <= 1) {
          options.mLoadFlags |= nsIWebNavigation::LOAD_FLAGS_REPLACE_HISTORY;
        }
      }
    }
    mPendingUrl = aUrl;
    mLoadError.Truncate();
    mErrorUrl.Truncate();
    mHasContent = false;
    mBC->LoadURI(uri, options, IgnoreErrors());
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void RunPage(PageCommand aCommand) {
    RefreshContext();
    if (IsRemoteDead()) {
      NotifyCrashed();
      return;
    }
    switch (aCommand) {
      case PageCommand::Back:
        mBC->GoBack(Optional<int32_t>(), false, true);
        return;
      case PageCommand::Forward:
        mBC->GoForward(Optional<int32_t>(), false, true);
        return;
      case PageCommand::Reload:
        if (!mLoadError.IsEmpty() && !mErrorUrl.IsEmpty()) {
          nsCString retryUrl = mErrorUrl;
          Load(retryUrl);
          return;
        }
        if (nsAutoCString curUrl;
            mBC->GetCurrentWindowGlobal() &&
            mBC->GetCurrentWindowGlobal()->GetDocumentURI() &&
            NS_SUCCEEDED(
                mBC->GetCurrentWindowGlobal()->GetDocumentURI()->GetSpec(
                    curUrl)) &&
            (curUrl.IsEmpty() || curUrl.EqualsLiteral("about:blank")) &&
            !mPendingUrl.IsEmpty()) {
          nsCString retryUrl = mPendingUrl;
          Load(retryUrl);
          return;
        }
        mBC->Reload(nsIWebNavigation::LOAD_FLAGS_NONE);
        return;
      case PageCommand::ReloadBypassingCache:
        if (!mLoadError.IsEmpty() && !mErrorUrl.IsEmpty()) {
          nsCString retryUrl = mErrorUrl;
          Load(retryUrl);
          return;
        }
        if (nsAutoCString curUrl;
            mBC->GetCurrentWindowGlobal() &&
            mBC->GetCurrentWindowGlobal()->GetDocumentURI() &&
            NS_SUCCEEDED(
                mBC->GetCurrentWindowGlobal()->GetDocumentURI()->GetSpec(
                    curUrl)) &&
            (curUrl.IsEmpty() || curUrl.EqualsLiteral("about:blank")) &&
            !mPendingUrl.IsEmpty()) {
          nsCString retryUrl = mPendingUrl;
          Load(retryUrl);
          return;
        }
        mBC->Reload(nsIWebNavigation::LOAD_FLAGS_BYPASS_CACHE |
                    nsIWebNavigation::LOAD_FLAGS_BYPASS_PROXY);
        return;
      case PageCommand::Stop:
        mBC->Stop(nsIWebNavigation::STOP_ALL);
        return;
      case PageCommand::ZoomIn:
      case PageCommand::ZoomOut:
      case PageCommand::ZoomReset:
        Zoom(aCommand);
        return;
      case PageCommand::Copy:
        SendEditCommand(u"cmd_copy");
        return;
      case PageCommand::Cut:
        SendEditCommand(u"cmd_cut");
        return;
      case PageCommand::Paste:
        SendEditCommand(u"cmd_paste");
        return;
      case PageCommand::SelectAll:
        SendEditCommand(u"cmd_selectAll");
        return;
      case PageCommand::Mute:
      case PageCommand::Unmute:
        if (mBC && !mBC->IsDiscarded()) {
          mBC->Top()->SetMuted(aCommand == PageCommand::Mute, IgnoreErrors());
        }
        return;
      case PageCommand::MediaPlay:
      case PageCommand::MediaPause:
      case PageCommand::MediaToggle:
        if (mMediaController) {
          if (aCommand == PageCommand::MediaPlay) {
            mMediaController->Play();
          } else if (aCommand == PageCommand::MediaPause) {
            mMediaController->Pause();
          } else if (mMediaController->IsPlaying()) {
            mMediaController->Pause();
          } else {
            mMediaController->Play();
          }
        }
        return;
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void GoDelta(int aDelta) {
    if (!mBC || mBC->IsDiscarded() || aDelta == 0) {
      return;
    }
    nsISHistory* sh = mBC->GetSessionHistory();
    if (!sh) {
      return;
    }
    int32_t count = 0;
    int32_t cur = 0;
    sh->GetCount(&count);
    sh->GetIndex(&cur);
    const int32_t target = cur + aDelta;
    if (target >= 0 && target < count) {
      mBC->GoToIndex(target, Optional<int32_t>(), true);
    }
  }

  void SendHistory() {
    nsISHistory* history =
        (mBC && !mBC->IsDiscarded()) ? mBC->GetSessionHistory() : nullptr;
    int32_t count = 0;
    int32_t current = -1;
    if (history) {
      history->GetCount(&count);
      history->GetIndex(&current);
    }
    std::string json = "{\"type\":\"history\",\"viewId\":" +
                       std::to_string(mViewId) +
                       ",\"current\":" + std::to_string(current) +
                       ",\"entries\":[";
    for (int32_t i = 0; i < count; ++i) {
      nsCOMPtr<nsISHEntry> entry;
      history->GetEntryAtIndex(i, getter_AddRefs(entry));
      nsAutoString title;
      nsAutoCString url;
      if (entry) {
        entry->GetTitle(title);
        nsCOMPtr<nsIURI> uri;
        entry->GetURI(getter_AddRefs(uri));
        if (uri) {
          uri->GetSpec(url);
        }
      }
      json += i ? ",{\"title\":" : "{\"title\":";
      AppendJsonString(json, NS_ConvertUTF16toUTF8(title));
      json += ",\"url\":";
      AppendJsonString(json, url);
      json += "}";
    }
    json += "]}";
    SendJson(json);
  }

  void SendState() {
    if (!mBC || mBC->IsDiscarded()) {
      return;
    }
    nsAutoCString url;
    nsAutoString title;
    if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
      if (nsCOMPtr<nsIURI> uri = wgp->GetDocumentURI()) {
        uri->GetSpec(url);
      }
      wgp->GetDocumentTitle(title);
    }
    bool back = false;
    bool forward = false;
    if (nsISHistory* sh = mBC->GetSessionHistory()) {
      int32_t count = 0;
      int32_t index = 0;
      sh->GetCount(&count);
      sh->GetIndex(&index);
      back = index > 0;
      forward = index >= 0 && index + 1 < count;
    }
    bool loading = false;
    if (mProgress) {
      mProgress->GetIsLoadingDocument(&loading);
    }
    if (IsErrorPageUrl(url) && !mErrorUrl.IsEmpty()) {
      url = mErrorUrl;
    }
    const float zoom = mBC->FullZoom();
    std::string json = "{\"type\":\"state\",\"viewId\":" +
                       std::to_string(mViewId) + ",\"url\":";
    AppendJsonString(json, url);
    json += ",\"title\":";
    AppendJsonString(json, NS_ConvertUTF16toUTF8(title));
    json += back ? ",\"canGoBack\":true" : ",\"canGoBack\":false";
    json += forward ? ",\"canGoForward\":true" : ",\"canGoForward\":false";
    json += loading ? ",\"loading\":true" : ",\"loading\":false";
    json += ",\"error\":";
    AppendJsonString(json, mLoadError);
    const bool audible = mMediaController && mMediaController->IsAudible();
    const bool mediaPlaying = mMediaController && mMediaController->IsPlaying();
    json += mHasContent ? ",\"hasContent\":true" : ",\"hasContent\":false";
    json += audible ? ",\"audible\":true" : ",\"audible\":false";
    json += mediaPlaying ? ",\"mediaPlaying\":true" : ",\"mediaPlaying\":false";
    char zoomText[32];
    snprintf(zoomText, sizeof(zoomText), ",\"zoom\":%.4f}", zoom);
    json += zoomText;
    SendJson(json);
  }

  NS_IMETHOD HandleEvent(Event* aEvent) override {
    if (!aEvent) {
      return NS_OK;
    }
    nsAutoString type;
    aEvent->GetType(type);
    if (type.EqualsLiteral("oop-browser-crashed")) {
      NotifyCrashed();
      return NS_OK;
    }
    if (type.EqualsLiteral("XULFrameLoaderCreated")) {
      RefreshContext();
      SendState();
      return NS_OK;
    }
    if (type.EqualsLiteral("DOMTitleChanged") ||
        type.EqualsLiteral("pagetitlechanged") ||
        type.EqualsLiteral("audiblechange") ||
        type.EqualsLiteral("playbackstatechange") ||
        type.EqualsLiteral("activated") ||
        type.EqualsLiteral("deactivated")) {
      SendState();
      return NS_OK;
    }
    if (type.EqualsLiteral("keydown")) {
      WidgetKeyboardEvent* key = aEvent->WidgetEventPtr()->AsKeyboardEvent();
      if (!key) {
        return NS_OK;
      }
      if (sKeymap.empty()) {
        LoadKeymap();
      }
      nsAutoCString code;
      code.AppendInt(key->mKeyCode);
      const uint32_t mods = ModsOf(*key);
      if (const Binding* binding =
              FindBinding({"page", "anywhere"}, "key", code, mods)) {
        if (!key->mIsRepeat || binding->mRepeat) {
          if (binding->mCommand.EqualsLiteral("stop")) {
            bool loading = false;
            if (mProgress) {
              mProgress->GetIsLoadingDocument(&loading);
            }
            if (!loading) {
              return NS_OK;
            }
          }
          std::string json = "{\"type\":\"command\",\"viewId\":" +
                             std::to_string(mViewId) + ",\"command\":";
          AppendJsonString(json, binding->mCommand);
          json += "}";
          SendJson(json);
          aEvent->PreventDefault();
          aEvent->StopPropagation();
        }
      }
    }
    return NS_OK;
  }

 private:
  ~RemotePageLink() = default;

  void SendJson(const std::string& aJson) {
    SendToHostWithToken(mHost, mReceiver, mToken, aJson);
  }

  void Zoom(PageCommand aCommand) {
    const float current = mBC->FullZoom();
    float next = 1.0f;
    if (aCommand == PageCommand::ZoomIn) {
      next = kZoomFactors[std::size(kZoomFactors) - 1];
      for (float factor : kZoomFactors) {
        if (factor > current + 0.001f) {
          next = factor;
          break;
        }
      }
    } else if (aCommand == PageCommand::ZoomOut) {
      next = kZoomFactors[0];
      for (float factor : kZoomFactors) {
        if (factor < current - 0.001f) {
          next = factor;
        }
      }
    }
    (void)mBC->SetFullZoom(next);
    SendState();
  }

  static LRESULT CALLBACK InstanceProc(HWND aWindow, UINT aMessage,
                                       WPARAM aWParam, LPARAM aLParam) {
    auto* self = reinterpret_cast<RemotePageLink*>(
        ::GetWindowLongPtrW(aWindow, GWLP_USERDATA));
    if (!self) {
      return ::DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
    }
    static const UINT keymap = ::RegisterWindowMessageW(L"VgeKeymapChanged");
    static const UINT place = ::RegisterWindowMessageW(L"VgePlace");
    static const UINT focus = ::RegisterWindowMessageW(L"VgeFocus");
    if (aMessage == focus) {
      if (self->mOwn) {
        ::SetFocus(self->mOwn);
      }
      RefPtr<RemotePageLink> link(self);
      NS_DispatchToMainThread(NS_NewRunnableFunction(
          "VgeRemoteFocus", [link]() {
            if (link->mBrowser) {
              if (nsCOMPtr<nsIFocusManager> fm =
                      do_GetService("@mozilla.org/focus-manager;1")) {
                fm->SetFocus(link->mBrowser, nsIFocusManager::FLAG_NOSCROLL);
              }
            }
          }));
      return 0;
    }
    if (aMessage == place) {
      if (self->mOwn) {
        const int x = int(int16_t(aWParam & 0xFFFF));
        const int y = int(int16_t((aWParam >> 16) & 0xFFFF));
        const uint64_t packed = uint64_t(aLParam);
        const int width = int(packed & 0xFFFF);
        const int height = int((packed >> 16) & 0xFFFF);
        const uint32_t flags = uint32_t(packed >> 32);
        UINT swp = SWP_NOACTIVATE;
        if (!(flags & 4)) {
          swp |= SWP_NOZORDER;
        }
        if (flags & 1) {
          swp |= SWP_SHOWWINDOW;
        } else if (flags & 2) {
          swp |= SWP_HIDEWINDOW;
        }
        ::SetWindowPos(self->mOwn, HWND_TOP, x, y, width, height, swp);
        if ((flags & 3) != 0) {
          RefPtr<RemotePageLink> link(self);
          const bool shown = (flags & 1) != 0;
          NS_DispatchToMainThread(NS_NewRunnableFunction(
              "VgeRemoteActive", [link, shown]() { link->SetActive(shown); }));
        }
      }
      return 0;
    }
    if (aMessage == keymap) {
      LoadKeymap();
      return 0;
    }
    if (aMessage == WM_COPYDATA) {
      if (self->mHost && reinterpret_cast<HWND>(aWParam) != self->mHost) {
        return FALSE;
      }
      auto* data = reinterpret_cast<const COPYDATASTRUCT*>(aLParam);
      if (!data || !data->lpData || data->cbData == 0) {
        return FALSE;
      }
      nsDependentCSubstring raw(static_cast<const char*>(data->lpData),
                                data->cbData);
      nsDependentCSubstring payload(raw);
      if (!self->mToken.empty()) {
        const int32_t tokEnd = raw.FindChar('\n');
        if (tokEnd < 0 ||
            !ConstantTimeTokenMatch(Substring(raw, 0, tokEnd), self->mToken)) {
          return FALSE;
        }
        payload.Rebind(raw, tokEnd + 1);
      }
      if (data->dwData == kFindTag && payload.Length() >= 3) {
        nsCString findPayload(payload);
        RefPtr<RemotePageLink> link(self);
        NS_DispatchToMainThread(NS_NewRunnableFunction(
            "VgeRemoteFind", [link, findPayload]() { link->Find(findPayload); }));
        return TRUE;
      }
      if (data->dwData == kViewTag && payload.Length() > 0) {
        const int32_t split = payload.FindChar('\n');
        nsCString verb(split < 0 ? nsDependentCSubstring(payload)
                                 : Substring(payload, 0, split));
        nsCString argument;
        if (split >= 0) {
          argument = Substring(payload, split + 1);
        }
        RefPtr<RemotePageLink> link(self);
        NS_DispatchToMainThread(NS_NewRunnableFunction(
            "VgeRemoteViewCommand",
            [link, verb, argument]() MOZ_CAN_RUN_SCRIPT_BOUNDARY {
              if (verb.EqualsLiteral("load")) {
                link->Load(argument);
              } else if (verb.EqualsLiteral("cmd")) {
                link->RunPage(static_cast<PageCommand>(atoi(argument.get())));
              } else if (verb.EqualsLiteral("history")) {
                link->SendHistory();
              } else if (verb.EqualsLiteral("go")) {
                link->GoDelta(atoi(argument.get()));
              } else if (verb.EqualsLiteral("active")) {
                link->SetActive(!argument.EqualsLiteral("0"));
              } else if (verb.EqualsLiteral("permitUnload")) {
                link->PermitUnload(argument);
              } else if (verb.EqualsLiteral("permissionReply")) {
                link->HandlePermissionReply(argument);
              } else if (verb.EqualsLiteral("cdp")) {
                link->HandleCdp(argument);
              }
            }));
        return TRUE;
      }
      return FALSE;
    }
    return ::DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
  }

  HWND CreateInstanceReceiver() {
    static bool sRegistered = false;
    if (!sRegistered) {
      WNDCLASSW wc = {};
      wc.lpfnWndProc = InstanceProc;
      wc.hInstance = ::GetModuleHandleW(nullptr);
      wc.lpszClassName = L"VgeRemotePageReceiver";
      ::RegisterClassW(&wc);
      sRegistered = true;
    }
    HWND w = ::CreateWindowExW(0, L"VgeRemotePageReceiver", L"", 0, 0, 0, 0, 0,
                               HWND_MESSAGE, nullptr,
                               ::GetModuleHandleW(nullptr), nullptr);
    if (w) {
      ::SetWindowLongPtrW(w, GWLP_USERDATA, reinterpret_cast<LONG_PTR>(this));
    }
    return w;
  }

  HWND mHost = nullptr;
  HWND mOwn = nullptr;
  HWND mReceiver = nullptr;
  uint64_t mViewId = 0;
  std::string mToken;
  RefPtr<CanonicalBrowsingContext> mBC;
  RefPtr<mozilla::dom::MediaController> mMediaController;
  RefPtr<Element> mBrowser;
  RefPtr<EventTarget> mChromeWindow;
  nsCOMPtr<nsIWebProgress> mProgress;
  nsCString mPendingUrl;
  nsCString mLoadError;
  nsCString mErrorUrl;
  bool mHasContent = false;
  bool mNotifiedCrash = false;
  bool mDomFullscreen = false;
  int mActiveState = -1;
};

NS_IMPL_ISUPPORTS(RemotePageLink, nsIDOMEventListener, nsIWebProgressListener,
                  nsISupportsWeakReference)

NS_IMETHODIMP
RemotePageLink::OnStateChange(nsIWebProgress* aWebProgress,
                              nsIRequest* aRequest, uint32_t aStateFlags,
                              nsresult aStatus) {
  RefreshContext();
  bool isTopLevel = false;
  if (!aWebProgress || NS_FAILED(aWebProgress->GetIsTopLevel(&isTopLevel)) ||
      !isTopLevel) {
    return NS_OK;
  }
  const bool isTop =
      (aStateFlags & (nsIWebProgressListener::STATE_IS_NETWORK |
                      nsIWebProgressListener::STATE_IS_WINDOW)) != 0;
  if (!isTop) {
    return NS_OK;
  }
  if (aStateFlags & nsIWebProgressListener::STATE_START) {
    if (aStateFlags & nsIWebProgressListener::STATE_IS_DOCUMENT) {
      mHasContent = false;
      if (mDomFullscreen) {
        SendDomFullscreen(false);
      }
    }
    nsCString reqUrl = RequestUrlOf(aRequest);
    if (!reqUrl.IsEmpty() && !IsErrorPageUrl(reqUrl) &&
        !reqUrl.EqualsLiteral("about:blank")) {
      mPendingUrl = reqUrl;
      mLoadError.Truncate();
      mErrorUrl.Truncate();
    }
    SendState();
    VgeCdpNotifyWebProgress(mBC, aStateFlags, mPendingUrl, aStatus);
  } else if (aStateFlags & nsIWebProgressListener::STATE_STOP) {
    if (aStatus == NS_BINDING_ABORTED) {
      // Cancelled by user (Stop) or superseded — not an error.
    } else if (NS_FAILED(aStatus)) {
      const char* code = ErrorCodeForStatus(aStatus);
      if (*code) {
        mLoadError.Assign(code);
        nsCString reqUrl = RequestUrlOf(aRequest);
        mErrorUrl = (!reqUrl.IsEmpty() && !IsErrorPageUrl(reqUrl)) ? reqUrl
                                                                   : mPendingUrl;
        mHasContent = false;
      }
    } else {
      nsAutoCString curUrl;
      if (mBC && !mBC->IsDiscarded()) {
        if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
          if (nsCOMPtr<nsIURI> uri = wgp->GetDocumentURI()) {
            uri->GetSpec(curUrl);
          }
        }
      }
      if (IsErrorPageUrl(curUrl)) {
        if (mLoadError.IsEmpty()) {
          mLoadError.AssignLiteral("load_failed");
        }
        if (mErrorUrl.IsEmpty()) {
          mErrorUrl = mPendingUrl;
        }
        mHasContent = false;
      } else if (!curUrl.IsEmpty() && !curUrl.EqualsLiteral("about:blank")) {
        mLoadError.Truncate();
        mErrorUrl.Truncate();
        mHasContent = true;
      }
    }
    SendState();
    nsAutoCString cdpUrl;
    if (mBC && !mBC->IsDiscarded()) {
      if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
        if (nsCOMPtr<nsIURI> uri = wgp->GetDocumentURI()) {
          uri->GetSpec(cdpUrl);
        }
      }
    }
    if (cdpUrl.IsEmpty()) {
      cdpUrl = mPendingUrl;
    }
    VgeCdpNotifyWebProgress(mBC, aStateFlags, cdpUrl, aStatus);
  }
  return NS_OK;
}

NS_IMETHODIMP
RemotePageLink::OnProgressChange(nsIWebProgress*, nsIRequest*, int32_t, int32_t,
                                 int32_t, int32_t) {
  return NS_OK;
}

NS_IMETHODIMP
RemotePageLink::OnLocationChange(nsIWebProgress* aWebProgress, nsIRequest*,
                                 nsIURI* aLocation, uint32_t aFlags) {
  RefreshContext();
  bool isTopLevel = false;
  if (aWebProgress && SUCCEEDED(aWebProgress->GetIsTopLevel(&isTopLevel)) &&
      !isTopLevel) {
    return NS_OK;
  }
  nsAutoCString docUrl;
  if (mBC && !mBC->IsDiscarded()) {
    if (WindowGlobalParent* wgp = mBC->GetCurrentWindowGlobal()) {
      if (nsCOMPtr<nsIURI> uri = wgp->GetDocumentURI()) {
        uri->GetSpec(docUrl);
      }
    }
  }
  const bool isError =
      (aFlags & nsIWebProgressListener::LOCATION_CHANGE_ERROR_PAGE) != 0 ||
      IsErrorPageUrl(docUrl);
  if (isError) {
    if (mLoadError.IsEmpty()) {
      mLoadError.AssignLiteral("load_failed");
    }
    if (aLocation) {
      nsAutoCString locSpec;
      aLocation->GetSpec(locSpec);
      if (!locSpec.IsEmpty() && !IsErrorPageUrl(locSpec)) {
        mErrorUrl = locSpec;
      }
    }
    mHasContent = false;
  } else if (aLocation) {
    nsAutoCString spec;
    aLocation->GetSpec(spec);
    if (!spec.IsEmpty() && !spec.EqualsLiteral("about:blank") &&
        !IsErrorPageUrl(spec)) {
      mLoadError.Truncate();
      mErrorUrl.Truncate();
    }
  }
  SendState();
  return NS_OK;
}

NS_IMETHODIMP
RemotePageLink::OnStatusChange(nsIWebProgress*, nsIRequest*, nsresult,
                               const char16_t*) {
  return NS_OK;
}

NS_IMETHODIMP
RemotePageLink::OnSecurityChange(nsIWebProgress*, nsIRequest*, uint32_t) {
  return NS_OK;
}

NS_IMETHODIMP
RemotePageLink::OnContentBlockingEvent(nsIWebProgress*, nsIRequest*, uint32_t) {
  return NS_OK;
}

}  // namespace

void* StartRemotePageLink(HWND aHost, HWND aOwn, uint64_t aViewId,
                          const std::string& aToken,
                          CanonicalBrowsingContext* aBC, Element* aBrowser,
                          Document* aChromeDocument) {
  nsPIDOMWindowInner* inner =
      aChromeDocument ? aChromeDocument->GetInnerWindow() : nullptr;
  if (!aHost || !aBC || !inner) {
    return nullptr;
  }
  LoadKeymap();
  Preferences::SetInt("mousewheel.with_control.action", 1);
  RefPtr<RemotePageLink> link = new RemotePageLink(
      aHost, aOwn, aViewId, aToken, aBC, aBrowser,
      nsGlobalWindowInner::Cast(inner));
  link->Attach();
  return link.forget().take();
}

void StopRemotePageLink(void* aHandle) {
  if (!aHandle) {
    return;
  }
  RefPtr<RemotePageLink> link =
      dont_AddRef(static_cast<RemotePageLink*>(aHandle));
  link->Detach();
}

bool RemotePageLinkOpenTab(HWND aHost, HWND aReceiver, uint64_t aViewId,
                           const std::string& aToken, nsIURI* aURI,
                           const char* aDisposition) {
  if (!aHost || !aURI ||
      !IsAllowedWebNavigationURI(aURI, /*aAllowFile=*/false)) {
    return false;
  }
  nsAutoCString url;
  aURI->GetSpec(url);
  std::string json = "{\"type\":\"openTab\",\"viewId\":" +
                     std::to_string(aViewId) + ",\"url\":";
  AppendJsonString(json, url);
  json += ",\"disposition\":";
  AppendJsonString(json, nsDependentCString(aDisposition));
  json += "}";
  SendToHostWithToken(aHost, aReceiver, aToken, json);
  return true;
}

class ContentAutoscroll final : public nsIDOMEventListener {
 public:
  NS_DECL_CYCLE_COLLECTING_ISUPPORTS
  NS_DECL_CYCLE_COLLECTION_CLASS(ContentAutoscroll)

  explicit ContentAutoscroll(EventTarget* aTarget) : mTarget(aTarget) {}

  void Attach() {
    if (!mTarget) {
      return;
    }
    mTarget->AddEventListener(u"mousedown"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"mousedown"_ns, this, false, false);
    mTarget->AddEventListener(u"mouseup"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"mousemove"_ns, this, true, false);
    mTarget->AddEventListener(u"contextmenu"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"contextmenu"_ns, this, false, false);
    mTarget->AddSystemEventListener(u"auxclick"_ns, this, false, false);
    mTarget->AddSystemEventListener(u"click"_ns, this, false, false);
    mTarget->AddEventListener(u"keydown"_ns, this, true, false);
    mTarget->AddEventListener(u"wheel"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"blur"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"visibilitychange"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"pagehide"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"MozDOMFullscreen:Request"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"MozDOMFullscreen:Exit"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"MozDOMFullscreen:Entered"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"MozDOMFullscreen:Exited"_ns, this, true, false);
    mTarget->AddSystemEventListener(u"DOMWindowClose"_ns, this, true, false);
  }

  void Detach() {
    StopAutoscroll();
    mSuppressMouseUp = false;
    mSuppressContextMenu = false;
    if (!mTarget) {
      return;
    }
    mTarget->RemoveEventListener(u"mousedown"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"mousedown"_ns, this, false);
    mTarget->RemoveEventListener(u"mouseup"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"mousemove"_ns, this, true);
    mTarget->RemoveEventListener(u"contextmenu"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"contextmenu"_ns, this, false);
    mTarget->RemoveSystemEventListener(u"auxclick"_ns, this, false);
    mTarget->RemoveSystemEventListener(u"click"_ns, this, false);
    mTarget->RemoveEventListener(u"keydown"_ns, this, true);
    mTarget->RemoveEventListener(u"wheel"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"blur"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"visibilitychange"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"pagehide"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"MozDOMFullscreen:Request"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"MozDOMFullscreen:Exit"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"MozDOMFullscreen:Entered"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"MozDOMFullscreen:Exited"_ns, this, true);
    mTarget->RemoveSystemEventListener(u"DOMWindowClose"_ns, this, true);
    mTarget = nullptr;
  }

  NS_IMETHOD HandleEvent(Event* aEvent) override {
    if (!aEvent || !aEvent->IsTrusted()) {
      return NS_OK;
    }
    nsAutoString type;
    aEvent->GetType(type);
    if (type.EqualsLiteral("MozDOMFullscreen:Request") ||
        type.EqualsLiteral("MozDOMFullscreen:Exit") ||
        type.EqualsLiteral("MozDOMFullscreen:Entered") ||
        type.EqualsLiteral("MozDOMFullscreen:Exited")) {
      HandleDomFullscreenEvent(aEvent, type);
      return NS_OK;
    }
    if (type.EqualsLiteral("DOMWindowClose")) {
      nsCOMPtr<nsPIDOMWindowOuter> win = do_QueryInterface(aEvent->GetTarget());
      if (!win) {
        if (nsCOMPtr<nsPIDOMWindowInner> inner =
                do_QueryInterface(aEvent->GetTarget())) {
          win = inner->GetOuterWindow();
        }
      }
      if (!win) {
        if (Document* doc = Document::FromEventTargetOrNull(aEvent->GetTarget())) {
          win = doc->GetWindow();
        }
      }
      if (win) {
        if (BrowsingContext* ctx = win->GetBrowsingContext();
            ctx && ctx->IsTopContent()) {
          if (BrowserChild* bc = BrowserChild::GetFrom(win->GetDocShell())) {
            auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
            empty->CopyExternalData("", 0);
            (void)bc->SendAsyncMessage(u"VgeWindowClose"_ns,
                                       WrapNotNull(empty.get()));
          }
        }
      }
      return NS_OK;
    }
    if (type.EqualsLiteral("blur") || type.EqualsLiteral("pagehide")) {
      mSuppressMouseUp = false;
      mSuppressContextMenu = false;
      if (Scrolling()) {
        StopAutoscroll();
      }
      return NS_OK;
    }
    if (type.EqualsLiteral("visibilitychange")) {
      if (Scrolling()) {
        Document* doc = mMarkerDoc;
        if (!doc || doc->Hidden()) {
          StopAutoscroll();
        }
      }
      return NS_OK;
    }
    if (type.EqualsLiteral("keydown")) {
      if (!Scrolling()) {
        return NS_OK;
      }
      WidgetKeyboardEvent* key = aEvent->WidgetEventPtr()->AsKeyboardEvent();
      if (key && key->mKeyCode == NS_VK_ESCAPE) {
        StopAutoscroll();
      }
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      return NS_OK;
    }
    if (type.EqualsLiteral("wheel")) {
      if (!Scrolling()) {
        return NS_OK;
      }
      aEvent->PreventDefault();
      if ((TimeStamp::Now() - mScrollStart).ToMilliseconds() >= kWheelCooldownMs) {
        StopAutoscroll();
      }
      return NS_OK;
    }
    RefPtr<MouseEvent> mouse = aEvent->AsMouseEvent();
    if (!mouse) {
      return NS_OK;
    }
    const bool capturing = aEvent->EventPhase() == Event_Binding::CAPTURING_PHASE;
    if (type.EqualsLiteral("mousemove")) {
      if (Scrolling()) {
        mCurrentX = mouse->ScreenX(CallerType::System);
        mCurrentY = mouse->ScreenY(CallerType::System);
        if (std::abs(mCurrentX - mStartX) > kSnap ||
            std::abs(mCurrentY - mStartY) > kSnap) {
          mIgnoreMouse = false;
        }
      }
      return NS_OK;
    }
    if (type.EqualsLiteral("contextmenu")) {
      if (capturing) {
        if (Scrolling() || mSuppressContextMenu) {
          mSuppressContextMenu = false;
          aEvent->PreventDefault();
          aEvent->StopPropagation();
        }
        return NS_OK;
      }
      if (!aEvent->DefaultPrevented() && !Scrolling() && !mSuppressContextMenu) {
        SendContextMenuForEvent(aEvent);
      }
      return NS_OK;
    }
    if (!capturing && !aEvent->DefaultPrevented() &&
        (type.EqualsLiteral("auxclick") || type.EqualsLiteral("click"))) {
      const bool isAux = type.EqualsLiteral("auxclick");
      const bool ctrlOrMeta = mouse->CtrlKey() || mouse->MetaKey();
      const char* disposition = nullptr;
      if (isAux && mouse->Button() == 1) {
        disposition = mouse->ShiftKey() ? "foreground" : "background";
      } else if (!isAux && mouse->Button() == 0 && ctrlOrMeta) {
        disposition = mouse->ShiftKey() ? "foreground" : "background";
      } else if (!isAux && mouse->Button() == 0 && mouse->AltKey() &&
                 !mouse->ShiftKey()) {
        disposition = "glance";
      } else if (!isAux && mouse->Button() == 0 && mouse->ShiftKey()) {
        disposition = "window";
      }
      if (disposition && DispatchOpenLink(aEvent, disposition)) {
        aEvent->PreventDefault();
      }
      return NS_OK;
    }
    if (Scrolling()) {
      if (!capturing) {
        return NS_OK;
      }
      mouse->PreventClickEvent();
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      if (!mIgnoreMouse) {
        if (type.EqualsLiteral("mousedown")) {
          mSuppressMouseUp = true;
          if (mouse->Button() == 2) {
            mSuppressContextMenu = true;
          }
        }
        StopAutoscroll();
      }
      mIgnoreMouse = false;
      return NS_OK;
    }
    if (capturing && type.EqualsLiteral("mouseup") && mSuppressMouseUp) {
      mSuppressMouseUp = false;
      mouse->PreventClickEvent();
      aEvent->PreventDefault();
      aEvent->StopPropagation();
      return NS_OK;
    }
    if (capturing && type.EqualsLiteral("mousedown")) {
      mSuppressMouseUp = false;
      mSuppressContextMenu = false;
      return NS_OK;
    }
    if (type.EqualsLiteral("mousedown") && !capturing && mouse->Button() == 1 &&
        !aEvent->DefaultPrevented()) {
      StartAutoscroll(aEvent, mouse);
      if (Scrolling()) {
        mouse->PreventClickEvent();
        aEvent->PreventDefault();
      }
    }
    return NS_OK;
  }

 private:
  ~ContentAutoscroll() { StopAutoscroll(); }

  static constexpr double kSnap = 10;
  static constexpr double kSpeed = 12;
  static constexpr double kMaxFrameMs = 100;
  static constexpr double kWheelCooldownMs = 300;

  bool Scrolling() const { return mScrollElement || mScrollWindow; }

  static Element* FindLinkElement(EventTarget* aTarget) {
    nsINode* node = nsINode::FromEventTargetOrNull(aTarget);
    for (; node; node = node->GetFlattenedTreeParentNode()) {
      Element* el = Element::FromNode(node);
      if (el) {
        nsCOMPtr<nsIURI> href = el->GetHrefURI();
        if (href) {
          return el;
        }
      }
    }
    return nullptr;
  }

  static bool DispatchOpenLink(Event* aEvent, const char* aDisposition) {
    Element* link = FindLinkElement(aEvent->GetOriginalTarget());
    if (!link) {
      link = FindLinkElement(aEvent->GetTarget());
    }
    nsCOMPtr<nsIURI> uri = link ? link->GetHrefURI() : nullptr;
    if (!uri) {
      return false;
    }
    nsAutoCString spec;
    if (NS_FAILED(uri->GetSpec(spec)) || spec.IsEmpty()) {
      return false;
    }
    Document* doc = link->OwnerDoc();
    BrowserChild* bc = doc ? BrowserChild::GetFrom(doc->GetDocShell()) : nullptr;
    if (!bc) {
      return false;
    }
    auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
    empty->CopyExternalData("", 0);
    nsAutoString msg(u"VgeOpenLink:"_ns);
    msg.Append(NS_ConvertUTF8toUTF16(aDisposition));
    msg.Append(u':');
    msg.Append(NS_ConvertUTF8toUTF16(spec));
    (void)bc->SendAsyncMessage(msg, WrapNotNull(empty.get()));
    return true;
  }

  static void HandleDomFullscreenEvent(Event* aEvent, const nsAString& aType) {
    nsINode* node = nsINode::FromEventTargetOrNull(aEvent->GetTarget());
    Document* doc = node ? node->OwnerDoc() : nullptr;
    nsPIDOMWindowInner* inner = doc ? doc->GetInnerWindow() : nullptr;
    if (!inner) {
      return;
    }
    IgnoredErrorResult rv;
    nsCOMPtr<nsIDOMWindowUtils> utils =
        nsGlobalWindowInner::Cast(inner)->GetWindowUtils(rv);
    auto sendState = [&](bool aEnter) {
      if (BrowserChild* bc = BrowserChild::GetFrom(inner->GetDocShell())) {
        auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
        empty->CopyExternalData("", 0);
        (void)bc->SendAsyncMessage(
            aEnter ? u"VgeDomFullscreen:1"_ns : u"VgeDomFullscreen:0"_ns,
            WrapNotNull(empty.get()));
      }
    };
    if (aType.EqualsLiteral("MozDOMFullscreen:Request")) {
      bool handled = false;
      if (utils && NS_SUCCEEDED(utils->HandleFullscreenRequests(&handled)) &&
          (handled || doc->GetFullscreenElement())) {
        sendState(true);
      } else {
        sendState(false);
      }
      return;
    }
    if (aType.EqualsLiteral("MozDOMFullscreen:Exit")) {
      if (utils) {
        (void)utils->ExitFullscreen(false);
      }
      sendState(false);
      return;
    }
    if (!doc->GetFullscreenElement()) {
      sendState(false);
    }
  }

  static void SendContextMenuForEvent(Event* aEvent) {
    nsINode* targetNode = nsINode::FromEventTargetOrNull(aEvent->GetOriginalTarget());
    if (!targetNode) {
      targetNode = nsINode::FromEventTargetOrNull(aEvent->GetTarget());
    }
    Document* doc = targetNode ? targetNode->OwnerDoc() : nullptr;
    BrowserChild* bc = doc ? BrowserChild::GetFrom(doc->GetDocShell()) : nullptr;
    if (!bc) {
      return;
    }
    nsAutoCString linkUrl;
    if (Element* link = FindLinkElement(aEvent->GetOriginalTarget())) {
      if (nsCOMPtr<nsIURI> uri = link->GetHrefURI()) {
        uri->GetSpec(linkUrl);
      }
    }
    nsAutoCString imageUrl;
    bool editable = false;
    for (nsINode* n = targetNode; n; n = n->GetFlattenedTreeParentNode()) {
      Element* el = Element::FromNode(n);
      if (!el) {
        continue;
      }
      if (imageUrl.IsEmpty() && el->IsHTMLElement(nsGkAtoms::img)) {
        nsAutoString src;
        if (el->GetAttr(nsGkAtoms::src, src) && !src.IsEmpty()) {
          nsCOMPtr<nsIURI> imgUri;
          if (NS_SUCCEEDED(NS_NewURI(getter_AddRefs(imgUri), src, nullptr,
                                     el->GetBaseURI())) &&
              imgUri) {
            imgUri->GetSpec(imageUrl);
          }
        }
      }
      if (!editable &&
          (el->IsAnyOfHTMLElements(nsGkAtoms::input, nsGkAtoms::textarea) ||
           el->IsEditable())) {
        editable = true;
      }
    }
    nsAutoCString selection;
    if (nsPIDOMWindowInner* inner = doc->GetInnerWindow()) {
      if (RefPtr<Selection> sel = nsGlobalWindowInner::Cast(inner)->GetSelection(IgnoreErrors())) {
        nsAutoString text;
        sel->Stringify(text);
        text.Trim(" \t\r\n");
        if (text.Length() > 200) {
          text.Truncate(200);
        }
        selection = NS_ConvertUTF16toUTF8(text);
      }
    }
    std::string payload = "{\"linkUrl\":";
    AppendJsonString(payload, linkUrl);
    payload += ",\"imageUrl\":";
    AppendJsonString(payload, imageUrl);
    payload += ",\"selection\":";
    AppendJsonString(payload, selection);
    payload += editable ? ",\"editable\":true}" : ",\"editable\":false}";
    auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
    empty->CopyExternalData("", 0);
    nsAutoString msg(u"VgeContextMenu:"_ns);
    msg.Append(NS_ConvertUTF8toUTF16(payload));
    (void)bc->SendAsyncMessage(msg, WrapNotNull(empty.get()));
    aEvent->PreventDefault();
  }

  static bool Blocks(nsINode* aNode) {
    for (nsINode* node = aNode; node; node = node->GetFlattenedTreeParentNode()) {
      Element* element = Element::FromNode(node);
      if (!element) {
        continue;
      }
      if (element->IsAnyOfXULElements(nsGkAtoms::scrollbar, nsGkAtoms::scrollcorner,
                                      nsGkAtoms::slider, nsGkAtoms::thumb,
                                      nsGkAtoms::scrollbarbutton)) {
        return true;
      }
      if (element->IsAnyOfHTMLElements(nsGkAtoms::input, nsGkAtoms::textarea) ||
          element->IsEditable()) {
        return true;
      }
      nsCOMPtr<nsIURI> href = element->GetHrefURI();
      if (href) {
        return true;
      }
    }
    return false;
  }

  static bool ScrollsOn(StyleOverflow aOverflow) {
    return aOverflow != StyleOverflow::Hidden && aOverflow != StyleOverflow::Clip;
  }

  MOZ_CAN_RUN_SCRIPT static uint8_t ElementDirections(Element* aElement) {
    if (!aElement->IsHTMLElement() ||
        (aElement->IsHTMLElement(nsGkAtoms::select) &&
         !aElement->HasAttr(nsGkAtoms::multiple))) {
      return 0;
    }
    nsIFrame* frame = aElement->GetPrimaryFrame();
    if (!frame) {
      return 0;
    }
    const nsStyleDisplay* display = frame->StyleDisplay();
    const bool vertical = aElement->ScrollTopMax() > 0 && ScrollsOn(display->mOverflowY);
    const bool horizontal = aElement->ScrollLeftMin() != aElement->ScrollLeftMax() &&
                            !aElement->IsHTMLElement(nsGkAtoms::select) &&
                            ScrollsOn(display->mOverflowX);
    return (vertical ? 1 : 0) | (horizontal ? 2 : 0);
  }

  static uint8_t WindowDirections(nsGlobalWindowInner* aWindow) {
    IgnoredErrorResult rv;
    const bool vertical = aWindow->GetScrollMaxY(rv) != aWindow->GetScrollMinY(rv);
    const bool horizontal = aWindow->GetScrollMaxX(rv) != aWindow->GetScrollMinX(rv);
    return (vertical ? 1 : 0) | (horizontal ? 2 : 0);
  }

  MOZ_CAN_RUN_SCRIPT bool FindScrollable(nsINode* aNode) {
    nsINode* start = aNode;
    while (start) {
      Document* document = start->OwnerDoc();
      Element* scrolling = document->GetScrollingElementNoFlush();
      for (nsINode* node = start; node; node = node->GetFlattenedTreeParentNode()) {
        RefPtr<Element> element = Element::FromNode(node);
        if (!element || element == scrolling) {
          continue;
        }
        if (const uint8_t directions = ElementDirections(element)) {
          mScrollElement = element;
          mScrollDirections = directions;
          return true;
        }
      }
      nsGlobalWindowInner* window = nsGlobalWindowInner::Cast(document->GetInnerWindow());
      if (window) {
        if (const uint8_t directions = WindowDirections(window)) {
          mScrollWindow = window;
          mScrollDirections = directions;
          return true;
        }
      }
      BrowsingContext* context = document->GetBrowsingContext();
      start = context ? context->GetEmbedderElement() : nullptr;
    }
    return false;
  }

  void ShowMarker(Document* aDoc, double aClientX, double aClientY) {
    RemoveMarker();
    if (!aDoc || !aDoc->GetRootElement()) {
      return;
    }
    IgnoredErrorResult rv;
    RefPtr<Element> el = aDoc->CreateHTMLElement(nsGkAtoms::div);
    if (!el) {
      return;
    }
    nsAutoString style;
    style.AppendPrintf(
        "position:fixed;left:%dpx;top:%dpx;width:28px;height:28px;"
        "margin-left:-14px;margin-top:-14px;border-radius:50%%;"
        "background:rgba(24,26,34,0.88);border:1.5px solid rgba(255,255,255,0.85);"
        "box-shadow:0 2px 8px rgba(0,0,0,0.45);color:#fff;font:15px/25px system-ui,sans-serif;"
        "text-align:center;pointer-events:none;z-index:2147483647;user-select:none;",
        static_cast<int>(aClientX), static_cast<int>(aClientY));
    el->SetAttr(nsGkAtoms::style, style, rv);
    const char16_t* glyph = mScrollDirections == 3 ? u"\u2725"
                          : mScrollDirections == 2 ? u"\u2194"
                                                   : u"\u2195";
    el->SetTextContent(nsDependentString(glyph), rv);
    nsIContent* host = aDoc->GetBody() ? static_cast<nsIContent*>(aDoc->GetBody())
                                       : static_cast<nsIContent*>(aDoc->GetRootElement());
    host->AppendChildTo(el, true, rv);
    mMarker = el;
    mMarkerDoc = aDoc;
  }

  void RemoveMarker() {
    if (mMarker) {
      mMarker->Remove();
      mMarker = nullptr;
    }
    mMarkerDoc = nullptr;
  }

  void SetScrollCursor(Document* aDoc, bool aOn) {
    nsPresContext* pc = aDoc ? aDoc->GetPresContext() : nullptr;
    nsIWidget* widget = pc ? pc->GetRootWidget() : nullptr;
    if (!pc || !widget) {
      return;
    }
    StyleCursorKind kind = StyleCursorKind::Auto;
    if (aOn) {
      kind = mScrollDirections == 3 ? StyleCursorKind::AllScroll
           : mScrollDirections == 2 ? StyleCursorKind::EwResize
                                    : StyleCursorKind::NsResize;
    }
    pc->EventStateManager()->SetCursor(kind, nullptr, {}, Nothing(), widget, true);
  }

  MOZ_CAN_RUN_SCRIPT void StartAutoscroll(Event* aEvent, MouseEvent* aMouse) {
    nsCOMPtr<nsINode> node = nsINode::FromEventTargetOrNull(aEvent->GetOriginalTarget());
    if (!node || Blocks(node) || !FindScrollable(node)) {
      return;
    }
    mStartX = mCurrentX = aMouse->ScreenX(CallerType::System);
    mStartY = mCurrentY = aMouse->ScreenY(CallerType::System);
    mErrorX = mErrorY = 0;
    mIgnoreMouse = true;
    mScrollStart = mLastFrame = TimeStamp::Now();
    Document* doc = node->OwnerDoc();
    ShowMarker(doc, aMouse->ClientX(), aMouse->ClientY());
    SetScrollCursor(doc, true);
    RefPtr<ContentAutoscroll> self = this;
    NS_NewTimerWithCallback(
        getter_AddRefs(mScrollTimer),
        [self](nsITimer*) MOZ_CAN_RUN_SCRIPT_BOUNDARY { self->ScrollFrame(); }, 16,
        nsITimer::TYPE_REPEATING_PRECISE_CAN_SKIP, "VgeContentAutoscroll"_ns);
  }

  void StopAutoscroll() {
    if (mScrollTimer) {
      mScrollTimer->Cancel();
      mScrollTimer = nullptr;
    }
    if (Scrolling() || mMarker) {
      SetScrollCursor(mMarkerDoc, false);
    }
    RemoveMarker();
    mScrollElement = nullptr;
    mScrollWindow = nullptr;
  }

  static double Accelerate(double aCurrent, double aStart) {
    const double value = (aCurrent - aStart) / kSpeed;
    if (value > 1) {
      return value * std::sqrt(value) - 1;
    }
    if (value < -1) {
      return value * std::sqrt(-value) + 1;
    }
    return 0;
  }

  MOZ_CAN_RUN_SCRIPT void ScrollFrame() {
    if (!Scrolling() || (mScrollElement && !mScrollElement->IsInComposedDoc()) ||
        (mScrollWindow && !mScrollWindow->IsCurrentInnerWindow())) {
      StopAutoscroll();
      return;
    }
    const TimeStamp now = TimeStamp::Now();
    const double compensation =
        std::min(kMaxFrameMs, (now - mLastFrame).ToMilliseconds()) / 20.0;
    mLastFrame = now;
    double x = 0;
    double y = 0;
    if (mScrollDirections & 1) {
      const double wanted = mErrorY + Accelerate(mCurrentY, mStartY) * compensation;
      y = std::trunc(wanted);
      mErrorY = wanted - y;
    }
    if (mScrollDirections & 2) {
      const double wanted = mErrorX + Accelerate(mCurrentX, mStartX) * compensation;
      x = std::trunc(wanted);
      mErrorX = wanted - x;
    }
    if (x == 0 && y == 0) {
      return;
    }
    ScrollToOptions options;
    options.mLeft.Construct(x);
    options.mTop.Construct(y);
    options.mBehavior = ScrollBehavior::Instant;
    if (RefPtr<Element> element = mScrollElement) {
      element->ScrollBy(options);
    } else if (RefPtr<nsGlobalWindowInner> window = mScrollWindow) {
      window->ScrollBy(options);
    }
  }

  nsCOMPtr<EventTarget> mTarget;
  RefPtr<Element> mScrollElement;
  RefPtr<nsGlobalWindowInner> mScrollWindow;
  RefPtr<Element> mMarker;
  RefPtr<Document> mMarkerDoc;
  nsCOMPtr<nsITimer> mScrollTimer;
  double mStartX = 0;
  double mStartY = 0;
  double mCurrentX = 0;
  double mCurrentY = 0;
  double mErrorX = 0;
  double mErrorY = 0;
  uint8_t mScrollDirections = 0;
  bool mIgnoreMouse = false;
  bool mSuppressMouseUp = false;
  bool mSuppressContextMenu = false;
  TimeStamp mScrollStart;
  TimeStamp mLastFrame;
};

NS_IMPL_CYCLE_COLLECTION(ContentAutoscroll, mTarget, mScrollElement,
                         mScrollWindow, mMarker, mMarkerDoc)
NS_IMPL_CYCLE_COLLECTING_ADDREF(ContentAutoscroll)
NS_IMPL_CYCLE_COLLECTING_RELEASE(ContentAutoscroll)
NS_INTERFACE_MAP_BEGIN_CYCLE_COLLECTION(ContentAutoscroll)
  NS_INTERFACE_MAP_ENTRY(nsIDOMEventListener)
  NS_INTERFACE_MAP_ENTRY(nsISupports)
NS_INTERFACE_MAP_END

void AttachContentAutoscroll(EventTarget* aTarget) {
  if (!aTarget) {
    return;
  }
  RefPtr<ContentAutoscroll> scroll = new ContentAutoscroll(aTarget);
  scroll->Attach();
}

void HandleRemoteOpenLink(CanonicalBrowsingContext* aBC,
                          const nsAString& aPayload) {
  if (!aBC) {
    return;
  }
  NS_ConvertUTF16toUTF8 utf8(aPayload);
  int32_t sep = utf8.FindChar(':');
  if (sep <= 0) {
    return;
  }
  nsAutoCString disposition(Substring(utf8, 0, sep));
  nsAutoCString url(Substring(utf8, sep + 1));
  if (!disposition.EqualsLiteral("background") &&
      !disposition.EqualsLiteral("foreground") &&
      !disposition.EqualsLiteral("window") &&
      !disposition.EqualsLiteral("glance")) {
    return;
  }
  nsCOMPtr<nsIURI> uri;
  if (NS_FAILED(NS_NewURI(getter_AddRefs(uri), url)) || !uri) {
    return;
  }
  CanonicalBrowsingContext* top = aBC->Top();
  for (RemotePageLink* link : sRemoteLinks) {
    CanonicalBrowsingContext* bc = link->BrowsingContextPtr();
    if (bc && (bc == aBC || bc == top)) {
      link->OpenTab(uri, disposition.get());
      return;
    }
  }
}

void NotifyContentFirstPaint(Document* aDoc) {
  if (!aDoc) {
    return;
  }
  BrowsingContext* bc = aDoc->GetBrowsingContext();
  if (!bc || !bc->IsTopContent()) {
    return;
  }
  nsCOMPtr<nsIURI> uri = aDoc->GetDocumentURI();
  nsAutoCString spec;
  if (!uri || NS_FAILED(uri->GetSpec(spec)) || spec.IsEmpty() ||
      spec.EqualsLiteral("about:blank") || IsErrorPageUrl(spec)) {
    return;
  }
  if (BrowserChild* child = BrowserChild::GetFrom(aDoc->GetDocShell())) {
    auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
    empty->CopyExternalData("", 0);
    nsAutoString msg(u"VgeFirstPaint:"_ns);
    msg.Append(NS_ConvertUTF8toUTF16(spec));
    (void)child->SendAsyncMessage(msg, WrapNotNull(empty.get()));
  }
}

void HandleRemoteFirstPaint(CanonicalBrowsingContext* aBC,
                            const nsAString& aUrl) {
  if (!aBC) {
    return;
  }
  NS_ConvertUTF16toUTF8 url(aUrl);
  CanonicalBrowsingContext* top = aBC->Top();
  for (RemotePageLink* link : sRemoteLinks) {
    CanonicalBrowsingContext* bc = link->BrowsingContextPtr();
    if (bc && (bc == aBC || bc == top)) {
      link->NoteFirstPaint(url);
      return;
    }
  }
}

void HandleRemoteContextMenu(CanonicalBrowsingContext* aBC,
                             const nsAString& aPayload) {
  if (!aBC) {
    return;
  }
  NS_ConvertUTF16toUTF8 payload(aPayload);
  CanonicalBrowsingContext* top = aBC->Top();
  for (RemotePageLink* link : sRemoteLinks) {
    CanonicalBrowsingContext* bc = link->BrowsingContextPtr();
    if (bc && (bc == aBC || bc == top)) {
      link->SendContextMenu(payload);
      return;
    }
  }
}

void HandleRemoteDomFullscreen(CanonicalBrowsingContext* aBC,
                               const nsAString& aState) {
  if (!aBC) {
    return;
  }
  const bool enter = aState.EqualsLiteral("1");
  CanonicalBrowsingContext* top = aBC->Top();
  for (RemotePageLink* link : sRemoteLinks) {
    CanonicalBrowsingContext* bc = link->BrowsingContextPtr();
    if (bc && (bc == aBC || bc == top)) {
      link->SendDomFullscreen(enter);
      return;
    }
  }
}

void HandleContentEditCommand(nsIDocShell* aDocShell,
                              const nsAString& aCommand) {
  if (!aDocShell || aCommand.IsEmpty()) {
    return;
  }
  nsCOMPtr<nsICommandManager> cm = do_GetInterface(aDocShell);
  nsCOMPtr<mozIDOMWindowProxy> win = do_GetInterface(aDocShell);
  if (cm && win) {
    NS_ConvertUTF16toUTF8 cmd(aCommand);
    (void)cm->DoCommand(cmd.get(), nullptr, win);
  }
}

void HandleRemoteFindResult(CanonicalBrowsingContext* aBC,
                            const nsAString& aReply) {
  if (!aBC) {
    return;
  }
  NS_ConvertUTF16toUTF8 utf8(aReply);
  int found = 0;
  unsigned current = 0;
  unsigned total = 0;
  if (sscanf(utf8.get(), "%d,%u,%u", &found, &current, &total) != 3) {
    return;
  }
  CanonicalBrowsingContext* top = aBC->Top();
  for (RemotePageLink* link : sRemoteLinks) {
    CanonicalBrowsingContext* bc = link->BrowsingContextPtr();
    if (bc && (bc == aBC || bc == top)) {
      link->SendFindResult(found != 0, current, total);
      return;
    }
  }
}

namespace {

struct ContentFindState {
  nsWeakPtr mDocShell;
  nsCOMPtr<nsITypeAheadFind> mFind;
  nsString mText;
  bool mOpen = false;
  bool mMatchCase = false;
};

static std::vector<ContentFindState> sContentFinds;

ContentFindState* FindStateFor(nsIDocShell* aDocShell, bool aCreate) {
  for (size_t i = sContentFinds.size(); i > 0; --i) {
    nsCOMPtr<nsIDocShell> ds = do_QueryReferent(sContentFinds[i - 1].mDocShell);
    if (!ds) {
      sContentFinds.erase(sContentFinds.begin() + (i - 1));
    } else if (ds.get() == aDocShell) {
      return &sContentFinds[i - 1];
    }
  }
  if (!aCreate) {
    return nullptr;
  }
  ContentFindState st;
  st.mDocShell = do_GetWeakReference(aDocShell);
  sContentFinds.push_back(std::move(st));
  return &sContentFinds.back();
}

void ClearDocFindMatches(Document* aDoc) {
  if (!aDoc) {
    return;
  }
  if (PresShell* ps = aDoc->GetPresShell()) {
    if (RefPtr<Selection> sel = ps->GetCurrentSelection(SelectionType::eFind)) {
      sel->RemoveAllRanges(IgnoreErrors());
    }
    ps->RepaintSelection(nsISelectionController::SELECTION_FIND);
  }
}

}  // namespace

MOZ_CAN_RUN_SCRIPT_BOUNDARY void HandleContentFind(nsIDocShell* aDocShell,
                                                   const nsAString& aPayload,
                                                   nsAString& aOutReply) {
  if (!aDocShell || aPayload.Length() < 3) {
    return;
  }
  const bool backwards = aPayload[0] == u'1';
  const bool matchCase = aPayload[1] == u'1';
  const bool close = aPayload[2] == u'1';
  nsString text(Substring(aPayload, 3));

  ContentFindState* st = FindStateFor(aDocShell, !close && !text.IsEmpty());
  if (!st) {
    return;
  }
  RefPtr<Document> doc = aDocShell->GetDocument();
  if (close || text.IsEmpty()) {
    st->mOpen = false;
    ClearDocFindMatches(doc);
    if (st->mFind) {
      st->mFind->CollapseSelection();
      st->mFind->SetSelectionModeAndRepaint(nsISelectionController::SELECTION_ON);
    }
    return;
  }
  if (!st->mFind) {
    st->mFind = do_CreateInstance("@mozilla.org/typeaheadfind;1");
    if (!st->mFind || NS_FAILED(st->mFind->Init(aDocShell))) {
      st->mFind = nullptr;
      return;
    }
  }
  const bool fresh =
      !st->mOpen || !text.Equals(st->mText) || matchCase != st->mMatchCase;
  st->mOpen = true;
  st->mText = text;
  st->mMatchCase = matchCase;
  st->mFind->SetCaseSensitive(matchCase);
  uint16_t result = nsITypeAheadFind::FIND_NOTFOUND;
  if (fresh) {
    st->mFind->Find(text, false, nsITypeAheadFind::FIND_INITIAL, false, &result);
  } else {
    st->mFind->Find(text, false,
                    backwards ? nsITypeAheadFind::FIND_PREVIOUS
                              : nsITypeAheadFind::FIND_NEXT,
                    false, &result);
  }
  st->mFind->SetSelectionModeAndRepaint(nsISelectionController::SELECTION_ATTENTION);
  const bool found = result != nsITypeAheadFind::FIND_NOTFOUND;
  uint32_t current = 0;
  uint32_t total = 0;
  ClearDocFindMatches(doc);
  if (found && doc) {
    RefPtr<dom::Range> foundRange;
    st->mFind->GetFoundRange(getter_AddRefs(foundRange));
    nsCOMPtr<nsIFind> finder = do_CreateInstance("@mozilla.org/embedcomp/rangefind;1");
    RefPtr<PresShell> ps = doc->GetPresShell();
    nsINode* root = doc->GetBody();
    if (!root) {
      root = doc->GetDocumentElement();
    }
    if (finder && ps && root) {
      finder->SetCaseSensitive(matchCase);
      RefPtr<Selection> sel = ps->GetCurrentSelection(SelectionType::eFind);
      RefPtr<dom::Range> searchRange = dom::Range::Create(root);
      searchRange->SelectNodeContents(*root, IgnoreErrors());
      RefPtr<dom::Range> start = searchRange->CloneRange();
      start->Collapse(true);
      RefPtr<dom::Range> end = searchRange->CloneRange();
      end->Collapse(false);
      RefPtr<dom::Range> match;
      while (total < kFindCountLimit &&
             NS_SUCCEEDED(finder->Find(text, searchRange, start, end,
                                       getter_AddRefs(match))) &&
             match) {
        ++total;
        if (foundRange &&
            match->GetStartContainer() == foundRange->GetStartContainer() &&
            match->StartOffset() == foundRange->StartOffset()) {
          current = total;
        }
        if (sel) {
          sel->AddRangeAndSelectFramesAndNotifyListeners(*match, IgnoreErrors());
        }
        start = match->CloneRange();
        start->Collapse(false);
      }
      ps->RepaintSelection(nsISelectionController::SELECTION_FIND);
    }
  }
  char buf[64];
  snprintf(buf, sizeof(buf), "%d,%u,%u", found ? 1 : 0, current, total);
  aOutReply.AssignASCII(buf);
}

namespace {

class NativeAppBridge;
NativeAppBridge* sActiveNativeBridge = nullptr;

class NativeAppBridge final : public nsIDOMEventListener,
                              public nsIConsoleListener,
                              public nsIObserver {
 public:
  NS_DECL_ISUPPORTS

  NativeAppBridge(nsIDocShell* aContent, Document* aChromeDoc, HWND aOwnWindow,
                  const VgeNativeBridge* aBridge)
      : mContent(aContent),
        mChromeWindow(aChromeDoc && aChromeDoc->GetInnerWindow()
                          ? nsGlobalWindowInner::Cast(aChromeDoc->GetInnerWindow())
                          : nullptr),
        mOwnWindow(aOwnWindow),
        mBridge(*aBridge) {}

  static void ConsoleSinkCallback(int aLevel, const nsAString& aMessage) {
    if (sActiveNativeBridge && sActiveNativeBridge->mBridge.on_console &&
        !aMessage.IsEmpty()) {
      NS_ConvertUTF16toUTF8 utf8(aMessage);
      sActiveNativeBridge->mBridge.on_console(
          sActiveNativeBridge->mBridge.user, aLevel, utf8.get());
    }
  }

  void Attach() {
    sActiveNativeBridge = this;
    if (mChromeWindow) {
      mChromeWindow->AddSystemEventListener(u"DOMWindowCreated"_ns, this, false,
                                            false);
      mChromeWindow->AddSystemEventListener(u"DOMTitleChanged"_ns, this, false,
                                            false);
      mChromeWindow->AddSystemEventListener(u"pagetitlechanged"_ns, this, false,
                                            false);
      mAutoscroll = new ContentAutoscroll(mChromeWindow);
      mAutoscroll->Attach();
    }
    if (mBridge.on_console) {
      dom::gConsoleSink = ConsoleSinkCallback;
      if (nsCOMPtr<nsIConsoleService> cs =
              do_GetService(NS_CONSOLESERVICE_CONTRACTID)) {
        cs->RegisterListener(this);
        mConsoleService = cs;
      }
    }
  }

  int Detach() {
    if (sActiveNativeBridge == this) {
      if (dom::gConsoleSink == ConsoleSinkCallback) {
        dom::gConsoleSink = nullptr;
      }
      sActiveNativeBridge = nullptr;
    }
    if (mAutoscroll) {
      mAutoscroll->Detach();
      mAutoscroll = nullptr;
    }
    if (mChromeWindow) {
      mChromeWindow->RemoveSystemEventListener(u"DOMWindowCreated"_ns, this,
                                               false);
      mChromeWindow->RemoveSystemEventListener(u"DOMTitleChanged"_ns, this,
                                               false);
      mChromeWindow->RemoveSystemEventListener(u"pagetitlechanged"_ns, this,
                                               false);
      mChromeWindow = nullptr;
    }
    if (mConsoleService) {
      mConsoleService->UnregisterListener(this);
      mConsoleService = nullptr;
    }
    if (mObserverService) {
      mObserverService->RemoveObserver(this, "console-api-log-event");
      mObserverService = nullptr;
    }
    mContent = nullptr;
    return mExitCode;
  }

  static void V8BedrockNativeCall(
      const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
    v8::Isolate* isolate = aInfo.GetIsolate();
    NativeAppBridge* self = sActiveNativeBridge;
    if (!self || !self->mBridge.call) {
      isolate->ThrowException(v8::Exception::Error(
          v8::String::NewFromUtf8Literal(isolate,
                                         "Bedrock native bridge unavailable")));
      return;
    }
    if (aInfo.Length() < 3 || !aInfo[0]->IsString() || !aInfo[1]->IsString() ||
        !aInfo[2]->IsString()) {
      isolate->ThrowException(v8::Exception::TypeError(
          v8::String::NewFromUtf8Literal(
              isolate, "__bedrockNative requires (ns, fn, argsJson)")));
      return;
    }
    v8::String::Utf8Value nsUtf8(isolate, aInfo[0]);
    v8::String::Utf8Value fnUtf8(isolate, aInfo[1]);
    v8::String::Utf8Value jsonUtf8(isolate, aInfo[2]);

    const uint8_t* binIn = nullptr;
    size_t binInLen = 0;
    if (aInfo.Length() >= 4 && aInfo[3]->IsArrayBufferView()) {
      v8::Local<v8::ArrayBufferView> view = aInfo[3].As<v8::ArrayBufferView>();
      binInLen = view->ByteLength();
      if (binInLen > 0) {
        void* base = view->Buffer()->Data();
        if (base) {
          binIn = static_cast<const uint8_t*>(base) + view->ByteOffset();
        }
      }
    }

    char* outJson = nullptr;
    uint8_t* outBin = nullptr;
    size_t outBinLen = 0;
    char* outErr = nullptr;
    int ok = self->mBridge.call(self->mBridge.user, *nsUtf8 ? *nsUtf8 : "",
                                *fnUtf8 ? *fnUtf8 : "",
                                *jsonUtf8 ? *jsonUtf8 : "[]", binIn, binInLen,
                                &outJson, &outBin, &outBinLen, &outErr);
    auto freeBuf = [&](void* p) {
      if (p && self->mBridge.free_buf) {
        self->mBridge.free_buf(self->mBridge.user, p);
      }
    };
    if (!ok) {
      std::string errMsg = outErr ? outErr : "native call failed";
      freeBuf(outErr);
      freeBuf(outJson);
      freeBuf(outBin);
      v8::Local<v8::String> msg;
      if (v8::String::NewFromUtf8(isolate, errMsg.c_str(),
                                  v8::NewStringType::kNormal,
                                  static_cast<int>(errMsg.size()))
              .ToLocal(&msg)) {
        isolate->ThrowException(v8::Exception::Error(msg));
      }
      return;
    }
    if (outBin != nullptr) {
      v8::Local<v8::ArrayBuffer> ab = v8::ArrayBuffer::New(isolate, outBinLen);
      if (outBinLen > 0 && ab->Data()) {
        memcpy(ab->Data(), outBin, outBinLen);
      }
      v8::Local<v8::Uint8Array> u8 = v8::Uint8Array::New(ab, 0, outBinLen);
      freeBuf(outBin);
      freeBuf(outJson);
      freeBuf(outErr);
      aInfo.GetReturnValue().Set(u8);
      return;
    }
    if (outJson != nullptr) {
      v8::Local<v8::String> s;
      if (v8::String::NewFromUtf8(isolate, outJson, v8::NewStringType::kNormal,
                                  static_cast<int>(strlen(outJson)))
              .ToLocal(&s)) {
        aInfo.GetReturnValue().Set(s);
      }
      freeBuf(outJson);
      freeBuf(outErr);
      return;
    }
    freeBuf(outErr);
    aInfo.GetReturnValue().SetUndefined();
  }

  static void V8BedrockExitCall(
      const v8::FunctionCallbackInfo<v8::Value>& aInfo) {
    aInfo.GetReturnValue().SetUndefined();
    if (NativeAppBridge* self = sActiveNativeBridge) {
      if (aInfo.Length() >= 1 && aInfo[0]->IsNumber()) {
        v8::Local<v8::Context> ctx = aInfo.GetIsolate()->GetCurrentContext();
        self->mExitCode = static_cast<int>(aInfo[0]->NumberValue(ctx).FromMaybe(0));
      }
      if (self->mOwnWindow) {
        ::PostMessageW(self->mOwnWindow, WM_CLOSE, 0, 0);
      }
    }
  }

  MOZ_CAN_RUN_SCRIPT_BOUNDARY void InstallOnDocument(Document* aDocument) {
    if (!aDocument || aDocument->GetDocShell() != mContent) {
      return;
    }
    nsCOMPtr<nsIGlobalObject> global = aDocument->GetScopeObject();
    if (!global) {
      return;
    }
    AutoEntryScript aes(global, "bedrock native bridge");
    JSContext* cx = aes.cx();
    {
      vge::jsapi::AutoV8 v8(cx);
      v8::Isolate* isolate = v8.isolate();
      v8::Local<v8::Context> ctx = v8.context();
      v8::Local<v8::Object> v8Global = ctx->Global();
      v8::Local<v8::Function> nativeFn;
      v8::Local<v8::Function> exitFn;
      if (!v8::Function::New(ctx, V8BedrockNativeCall).ToLocal(&nativeFn) ||
          !v8::Function::New(ctx, V8BedrockExitCall).ToLocal(&exitFn)) {
        return;
      }
      (void)v8Global->Set(
          ctx, v8::String::NewFromUtf8Literal(isolate, "__bedrockNative"),
          nativeFn);
      (void)v8Global->Set(
          ctx, v8::String::NewFromUtf8Literal(isolate, "__bedrockExit"), exitFn);
    }
    if (mBridge.bootstrap_js && *mBridge.bootstrap_js) {
      NS_ConvertUTF8toUTF16 boot16(mBridge.bootstrap_js);
      JS::CompileOptions options(cx);
      options.setFileAndLine("bedrock-bootstrap.js", 1);
      JS::SourceText<char16_t> source;
      if (source.init(cx, boot16.get(), boot16.Length(),
                      JS::SourceOwnership::Borrowed)) {
        JS::Rooted<JS::Value> result(cx);
        (void)JS::Evaluate(cx, options, source, &result);
      }
    }
  }

  NS_IMETHOD HandleEvent(Event* aEvent) override {
    if (!aEvent) {
      return NS_OK;
    }
    nsAutoString type;
    aEvent->GetType(type);
    if (type.EqualsLiteral("DOMWindowCreated")) {
      InstallOnDocument(Document::FromEventTargetOrNull(aEvent->GetTarget()));
    } else if (type.EqualsLiteral("DOMTitleChanged") ||
               type.EqualsLiteral("pagetitlechanged")) {
      if (Document* doc = mContent ? mContent->GetDocument() : nullptr) {
        nsAutoString title;
        doc->GetTitle(title);
        if (!title.IsEmpty()) {
          if (mBridge.on_title_changed) {
            NS_ConvertUTF16toUTF8 utf8(title);
            mBridge.on_title_changed(mBridge.user, utf8.get());
          } else if (mOwnWindow) {
            ::SetWindowTextW(mOwnWindow, title.get());
          }
        }
      }
    }
    return NS_OK;
  }

  NS_IMETHOD Observe(nsIConsoleMessage* aMessage) override {
    if (!aMessage || !mBridge.on_console) {
      return NS_OK;
    }
    nsAutoString msg;
    if (NS_SUCCEEDED(aMessage->GetMessageMoz(msg)) && !msg.IsEmpty()) {
      nsCOMPtr<nsIScriptError> err = do_QueryInterface(aMessage);
      int level = 0;
      if (err) {
        uint32_t flags = 0;
        err->GetFlags(&flags);
        level = (flags & nsIScriptError::warningFlag) ? 2 : 3;
      }
      NS_ConvertUTF16toUTF8 utf8(msg);
      mBridge.on_console(mBridge.user, level, utf8.get());
    }
    return NS_OK;
  }

  NS_IMETHOD Observe(nsISupports* aSubject, const char* aTopic,
                     const char16_t* aData) override {
    if (!mBridge.on_console || !aTopic ||
        strcmp(aTopic, "console-api-log-event") != 0) {
      return NS_OK;
    }
    return NS_OK;
  }

 private:
  ~NativeAppBridge() { Detach(); }

  nsCOMPtr<nsIDocShell> mContent;
  nsCOMPtr<EventTarget> mChromeWindow;
  RefPtr<ContentAutoscroll> mAutoscroll;
  nsCOMPtr<nsIConsoleService> mConsoleService;
  nsCOMPtr<nsIObserverService> mObserverService;
  HWND mOwnWindow = nullptr;
  VgeNativeBridge mBridge{};
  int mExitCode = 0;
};

NS_IMPL_ISUPPORTS(NativeAppBridge, nsIDOMEventListener, nsIConsoleListener,
                  nsIObserver)

void CollectCookiesForDownload(nsIURI* aURI, const OriginAttributes& aOA,
                               nsACString& aOutCookies) {
  aOutCookies.Truncate();
  if (!aURI) {
    return;
  }
  nsAutoCString host, path;
  if (NS_FAILED(aURI->GetAsciiHost(host)) || host.IsEmpty()) {
    return;
  }
  aURI->GetFilePath(path);
  if (path.IsEmpty()) {
    path.AssignLiteral("/");
  }
  bool isHttps = aURI->SchemeIs("https");

  nsAutoCString baseDomain = host;
  if (nsCOMPtr<nsIEffectiveTLDService> etld =
          do_GetService(NS_EFFECTIVETLDSERVICE_CONTRACTID)) {
    nsAutoCString bd;
    if (NS_SUCCEEDED(etld->GetBaseDomain(aURI, 0, bd)) && !bd.IsEmpty()) {
      baseDomain = bd;
    }
  }

  nsCOMPtr<nsICookieService> cs = do_GetService(NS_COOKIESERVICE_CONTRACTID);
  if (!cs) {
    return;
  }
  nsTArray<RefPtr<net::Cookie>> cookies;
  cs->GetCookiesFromHost(baseDomain, aOA, cookies);
  for (const RefPtr<net::Cookie>& c : cookies) {
    if (!c) {
      continue;
    }
    if (c->IsSecure() && !isHttps) {
      continue;
    }
    nsAutoCString cHost(c->RawHost());
    bool hostMatch = false;
    if (c->IsDomain()) {
      hostMatch = host.Equals(cHost, nsCaseInsensitiveCStringComparator) ||
                  (host.Length() > cHost.Length() &&
                   StringEndsWith(host, cHost, nsCaseInsensitiveCStringComparator) &&
                   host.CharAt(host.Length() - cHost.Length() - 1) == '.');
    } else {
      hostMatch = host.Equals(cHost, nsCaseInsensitiveCStringComparator);
    }
    if (!hostMatch) {
      continue;
    }
    const nsCString& cPath = c->Path();
    bool pathMatch =
        cPath.IsEmpty() || path.Equals(cPath) ||
        (StringBeginsWith(path, cPath) &&
         (cPath.Last() == '/' ||
          (path.Length() > cPath.Length() &&
           path.CharAt(cPath.Length()) == '/')));
    if (!pathMatch) {
      continue;
    }
    if (!aOutCookies.IsEmpty()) {
      aOutCookies.AppendLiteral("; ");
    }
    aOutCookies.Append(c->Name());
    aOutCookies.Append('=');
    aOutCookies.Append(c->Value());
  }
}

class VgeHelperAppLauncherDialog final : public nsIHelperAppLauncherDialog {
 public:
  NS_DECL_ISUPPORTS

  NS_IMETHOD Show(nsIHelperAppLauncher* aLauncher,
                  nsIInterfaceRequestor* aWindowContext,
                  nsIHelperAppLauncherDialog::reason aReason) override {
    if (ShouldSaveViaGecko(aLauncher)) {
      return aLauncher->PromptForSaveDestination();
    }
    return Intercept(aLauncher, EmptyString());
  }

  NS_IMETHOD PromptForSaveToFileAsync(nsIHelperAppLauncher* aLauncher,
                                      nsIInterfaceRequestor* aWindowContext,
                                      const char16_t* aDefaultFileName,
                                      const char16_t* aSuggestedFileExtension,
                                      bool aForcePrompt) override {
    nsAutoString defName;
    if (aDefaultFileName) {
      defName.Assign(aDefaultFileName);
    }
    if (ShouldSaveViaGecko(aLauncher)) {
      return SaveLocalDownload(aLauncher, defName);
    }
    return Intercept(aLauncher, defName);
  }

 private:
  ~VgeHelperAppLauncherDialog() = default;

  static bool ShouldSaveViaGecko(nsIHelperAppLauncher* aLauncher) {
    if (!aLauncher) {
      return false;
    }
    nsCOMPtr<nsIURI> uri;
    aLauncher->GetSource(getter_AddRefs(uri));
    if (!uri) {
      return false;
    }
    if (uri->SchemeIs("blob") || uri->SchemeIs("data")) {
      return true;
    }
    nsAutoCString method;
    if (NS_SUCCEEDED(aLauncher->GetRequestMethod(method)) &&
        !method.IsEmpty() && !method.EqualsLiteral("GET")) {
      return true;
    }
    return false;
  }

  static RemotePageLink* FindTargetLink(nsIHelperAppLauncher* aLauncher) {
    uint64_t bcId = 0;
    aLauncher->GetBrowsingContextId(&bcId);
    RefPtr<CanonicalBrowsingContext> bc = CanonicalBrowsingContext::Get(bcId);
    if (bc) {
      CanonicalBrowsingContext* top = bc->Top();
      for (RemotePageLink* link : sRemoteLinks) {
        CanonicalBrowsingContext* lbc = link->BrowsingContextPtr();
        if (lbc && (lbc == bc || lbc == top)) {
          return link;
        }
      }
    }
    return sRemoteLinks.empty() ? nullptr : sRemoteLinks[0];
  }

  static nsresult SaveLocalDownload(nsIHelperAppLauncher* aLauncher,
                                    const nsAString& aDefaultName) {
    nsAutoString name;
    aLauncher->GetSuggestedFileName(name);
    if (name.IsEmpty()) {
      name.Assign(aDefaultName);
    }
    nsAutoString clean;
    for (uint32_t i = 0; i < name.Length(); ++i) {
      char16_t ch = name[i];
      if (ch < 32 || ch == '/' || ch == '\\' || ch == ':' || ch == '*' ||
          ch == '?' || ch == '"' || ch == '<' || ch == '>' || ch == '|') {
        clean.Append(u'_');
      } else {
        clean.Append(ch);
      }
    }
    clean.Trim(" .");
    if (clean.IsEmpty()) {
      clean.AssignLiteral("download");
    }
    PWSTR dlFolder = nullptr;
    if (FAILED(::SHGetKnownFolderPath(FOLDERID_Downloads, 0, nullptr, &dlFolder)) ||
        !dlFolder) {
      aLauncher->Cancel(NS_BINDING_ABORTED);
      return NS_OK;
    }
    nsAutoString fullPath(dlFolder);
    ::CoTaskMemFree(dlFolder);
    nsCOMPtr<nsIFile> destFile;
    if (NS_FAILED(NS_NewLocalFile(fullPath, getter_AddRefs(destFile))) || !destFile) {
      aLauncher->Cancel(NS_BINDING_ABORTED);
      return NS_OK;
    }
    if (NS_FAILED(destFile->Append(clean))) {
      aLauncher->Cancel(NS_BINDING_ABORTED);
      return NS_OK;
    }
    bool exists = false;
    if (NS_SUCCEEDED(destFile->Exists(&exists)) && exists) {
      (void)destFile->CreateUnique(nsIFile::NORMAL_FILE_TYPE, 0644);
    }
    nsAutoString finalPath;
    (void)destFile->GetPath(finalPath);
    nsAutoString finalLeaf;
    (void)destFile->GetLeafName(finalLeaf);
    nsAutoCString mime;
    nsCOMPtr<nsIMIMEInfo> mimeInfo;
    if (NS_SUCCEEDED(aLauncher->GetMIMEInfo(getter_AddRefs(mimeInfo))) &&
        mimeInfo) {
      mimeInfo->GetMIMEType(mime);
    }
    nsAutoCString sourceUrl;
    nsCOMPtr<nsIURI> uri;
    if (NS_SUCCEEDED(aLauncher->GetSource(getter_AddRefs(uri))) && uri) {
      uri->GetSpec(sourceUrl);
    }
    nsresult rv = aLauncher->SaveDestinationAvailable(destFile, false);
    if (NS_SUCCEEDED(rv) && !finalPath.IsEmpty()) {
      if (RemotePageLink* target = FindTargetLink(aLauncher)) {
        nsAutoCString localUrl("local:");
        localUrl.Append(NS_ConvertUTF16toUTF8(finalPath));
        NS_ConvertUTF16toUTF8 leafUtf8(finalLeaf);
        target->SendDownload(localUrl, leafUtf8, mime, ""_ns, sourceUrl);
      }
    }
    return rv;
  }

  nsresult Intercept(nsIHelperAppLauncher* aLauncher,
                     const nsAString& aDefaultName) {
    if (!aLauncher) {
      return NS_OK;
    }
    nsCOMPtr<nsIURI> uri;
    aLauncher->GetSource(getter_AddRefs(uri));
    if (!uri || (!uri->SchemeIs("http") && !uri->SchemeIs("https"))) {
      aLauncher->Cancel(NS_BINDING_ABORTED);
      return NS_OK;
    }
    nsAutoCString url;
    uri->GetSpec(url);

    nsAutoString suggested;
    aLauncher->GetSuggestedFileName(suggested);
    if (suggested.IsEmpty()) {
      suggested.Assign(aDefaultName);
    }
    NS_ConvertUTF16toUTF8 filename(suggested);

    nsAutoCString mime;
    nsCOMPtr<nsIMIMEInfo> mimeInfo;
    if (NS_SUCCEEDED(aLauncher->GetMIMEInfo(getter_AddRefs(mimeInfo))) &&
        mimeInfo) {
      mimeInfo->GetMIMEType(mime);
    }

    uint64_t bcId = 0;
    aLauncher->GetBrowsingContextId(&bcId);
    RefPtr<CanonicalBrowsingContext> bc = CanonicalBrowsingContext::Get(bcId);

    nsAutoCString referer;
    (void)aLauncher->GetReferrerSpec(referer);
    nsAutoCString cookies;
    OriginAttributes oa;
    if (bc) {
      oa = bc->OriginAttributesRef();
    }
    CollectCookiesForDownload(uri, oa, cookies);

    // Cancel Gecko's single-stream download and hand off to MegaBrowser's
    // multi-segment resumable download engine.
    aLauncher->Cancel(NS_BINDING_ABORTED);

    RemotePageLink* target = nullptr;
    if (bc) {
      CanonicalBrowsingContext* top = bc->Top();
      for (RemotePageLink* link : sRemoteLinks) {
        CanonicalBrowsingContext* lbc = link->BrowsingContextPtr();
        if (lbc && (lbc == bc || lbc == top)) {
          target = link;
          break;
        }
      }
    }
    if (!target && !sRemoteLinks.empty()) {
      target = sRemoteLinks[0];
    }
    if (target) {
      target->SendDownload(url, filename, mime, cookies, referer);
    }
    return NS_OK;
  }
};

NS_IMPL_ISUPPORTS(VgeHelperAppLauncherDialog, nsIHelperAppLauncherDialog)

class VgeHelperAppLauncherDialogFactory final : public nsIFactory {
 public:
  NS_DECL_ISUPPORTS

  NS_IMETHOD CreateInstance(const nsIID& aIID, void** aResult) override {
    RefPtr<VgeHelperAppLauncherDialog> dlg = new VgeHelperAppLauncherDialog();
    return dlg->QueryInterface(aIID, aResult);
  }

 private:
  ~VgeHelperAppLauncherDialogFactory() = default;
};

NS_IMPL_ISUPPORTS(VgeHelperAppLauncherDialogFactory, nsIFactory)

static constexpr nsCID kVgeHelperAppLauncherDlgCID = {
    0x7c8a5e91, 0x3b4d, 0x4f12, {0x9a, 0x2c, 0x41, 0x7e, 0x8b, 0x10, 0x3d, 0x55}};

class VgeContentPermissionPrompt final : public nsIContentPermissionPrompt {
 public:
  NS_DECL_ISUPPORTS

  MOZ_CAN_RUN_SCRIPT_BOUNDARY NS_IMETHOD
  Prompt(nsIContentPermissionRequest* aRequest) override {
    if (!aRequest) {
      return NS_OK;
    }
    bool unsafeThirdParty = false;
    if (NS_SUCCEEDED(
            aRequest->GetIsRequestDelegatedToUnsafeThirdParty(&unsafeThirdParty)) &&
        unsafeThirdParty) {
      aRequest->Cancel();
      return NS_OK;
    }
    nsCOMPtr<nsIArray> types;
    uint32_t typeCount = 0;
    if (NS_FAILED(aRequest->GetTypes(getter_AddRefs(types))) || !types ||
        NS_FAILED(types->GetLength(&typeCount)) || typeCount == 0) {
      aRequest->Cancel();
      return NS_OK;
    }
    nsTArray<nsCString> permTypes;
    nsAutoCString joinedType;
    for (uint32_t i = 0; i < typeCount; ++i) {
      nsCOMPtr<nsIContentPermissionType> cpt = do_QueryElementAt(types, i);
      nsAutoCString t;
      if (cpt && NS_SUCCEEDED(cpt->GetType(t)) && !t.IsEmpty()) {
        permTypes.AppendElement(t);
        if (!joinedType.IsEmpty()) {
          joinedType.Append('+');
        }
        joinedType.Append(t);
      }
    }
    if (permTypes.IsEmpty()) {
      aRequest->Cancel();
      return NS_OK;
    }
    nsCOMPtr<nsIPrincipal> principal;
    if (NS_FAILED(aRequest->GetDelegatePrincipal(permTypes[0],
                                                 getter_AddRefs(principal))) ||
        !principal) {
      aRequest->GetPrincipal(getter_AddRefs(principal));
    }
    if (!principal) {
      aRequest->Cancel();
      return NS_OK;
    }
    bool ignoreAllow = false;
    aRequest->GetIgnoreAllowSitePermission(&ignoreAllow);
    const bool persistable = !joinedType.EqualsLiteral("clipboard-read") &&
                             !joinedType.EqualsLiteral("screen");
    if (persistable) {
      if (nsCOMPtr<nsIPermissionManager> pm =
              do_GetService(NS_PERMISSIONMANAGER_CONTRACTID)) {
        bool allAllowed = true;
        for (const nsCString& pt : permTypes) {
          uint32_t perm = nsIPermissionManager::UNKNOWN_ACTION;
          if (NS_FAILED(
                  pm->TestExactPermissionFromPrincipal(principal, pt, &perm))) {
            allAllowed = false;
            continue;
          }
          if (perm == nsIPermissionManager::DENY_ACTION) {
            aRequest->Cancel();
            return NS_OK;
          }
          if (perm != nsIPermissionManager::ALLOW_ACTION) {
            allAllowed = false;
          }
        }
        if (!ignoreAllow && allAllowed) {
          aRequest->Allow(JS::UndefinedHandleValue);
          return NS_OK;
        }
      }
    }
    nsCOMPtr<dom::Element> el;
    aRequest->GetElement(getter_AddRefs(el));
    RemotePageLink* target = nullptr;
    for (RemotePageLink* link : sRemoteLinks) {
      if (el && link->BrowserElement() == el) {
        target = link;
        break;
      }
    }
    if (!target && el) {
      if (auto* frame = dom::XULFrameElement::FromNode(el)) {
        if (RefPtr<dom::BrowsingContext> frameBC = frame->GetBrowsingContext()) {
          RefPtr<dom::BrowsingContext> topBC = frameBC->Top();
          for (RemotePageLink* link : sRemoteLinks) {
            if (link->BrowsingContextPtr() == topBC) {
              target = link;
              break;
            }
          }
        }
      }
    }
    if (!target) {
      aRequest->Cancel();
      return NS_OK;
    }
    nsAutoCString origin;
    if (NS_FAILED(principal->GetOriginNoSuffix(origin)) || origin.IsEmpty()) {
      principal->GetAsciiSpec(origin);
    }
    const uint64_t reqId = sNextPermissionId++;
    sPendingPermissions.emplace(
        reqId, PendingPermission{aRequest, principal, std::move(permTypes),
                                 persistable, target});
    aRequest->NotifyShown();
    target->SendPermissionPrompt(reqId, joinedType, origin);
    return NS_OK;
  }

 private:
  ~VgeContentPermissionPrompt() = default;
};

NS_IMPL_ISUPPORTS(VgeContentPermissionPrompt, nsIContentPermissionPrompt)

class VgeContentPermissionPromptFactory final : public nsIFactory {
 public:
  NS_DECL_ISUPPORTS

  NS_IMETHOD CreateInstance(const nsIID& aIID, void** aResult) override {
    RefPtr<VgeContentPermissionPrompt> prompt = new VgeContentPermissionPrompt();
    return prompt->QueryInterface(aIID, aResult);
  }

 private:
  ~VgeContentPermissionPromptFactory() = default;
};

NS_IMPL_ISUPPORTS(VgeContentPermissionPromptFactory, nsIFactory)

static constexpr nsCID kVgeContentPermissionPromptCID = {
    0xd8903bf6, 0x68d5, 0x4e97, {0xbc, 0xd1, 0xe4, 0xd3, 0x01, 0x2f, 0x72, 0x1b}};

}  // namespace

void InstallDownloadInterceptor() {
  nsCOMPtr<nsIComponentRegistrar> registrar;
  if (NS_FAILED(NS_GetComponentRegistrar(getter_AddRefs(registrar))) ||
      !registrar) {
    return;
  }
  RefPtr<VgeHelperAppLauncherDialogFactory> factory =
      new VgeHelperAppLauncherDialogFactory();
  registrar->RegisterFactory(kVgeHelperAppLauncherDlgCID,
                             "VgeHelperAppLauncherDialog",
                             NS_HELPERAPPLAUNCHERDLG_CONTRACTID, factory);
  RefPtr<VgeContentPermissionPromptFactory> permFactory =
      new VgeContentPermissionPromptFactory();
  registrar->RegisterFactory(kVgeContentPermissionPromptCID,
                             "VgeContentPermissionPrompt",
                             NS_CONTENT_PERMISSION_PROMPT_CONTRACTID,
                             permFactory);
  Preferences::SetBool("browser.download.useDownloadDir", false);
}

void* StartInProcessNativeBridge(nsIDocShell* aContent, Document* aChromeDoc,
                                 HWND aOwnWindow,
                                 const VgeNativeBridge* aBridge) {
  if (!aContent || !aChromeDoc || !aBridge) {
    return nullptr;
  }
  RefPtr<NativeAppBridge> bridge =
      new NativeAppBridge(aContent, aChromeDoc, aOwnWindow, aBridge);
  bridge->Attach();
  return bridge.forget().take();
}

int StopInProcessNativeBridge(void* aHandle) {
  if (!aHandle) {
    return 0;
  }
  RefPtr<NativeAppBridge> bridge =
      dont_AddRef(static_cast<NativeAppBridge*>(aHandle));
  return bridge->Detach();
}

}  // namespace vge::bedrock
