#include "VgeCdpAgent.h"
#include "VgeCdpJson.h"
#include "VgeJsInternal.h"

#include <windows.h>

#include <chrono>
#include <cmath>
#include <cstdio>
#include <cstdlib>
#include <cstring>
#include <memory>
#include <string>
#include <unordered_map>
#include <unordered_set>
#include <utility>
#include <vector>

#include "mozilla/EventStateManager.h"
#include "mozilla/MouseEvents.h"
#include "mozilla/NullPrincipal.h"
#include "mozilla/OriginAttributes.h"
#include "mozilla/PresShell.h"
#include "mozilla/RefPtr.h"
#include "mozilla/ServoCSSRuleList.h"
#include "mozilla/Services.h"
#include "mozilla/SpinEventLoopUntil.h"
#include "mozilla/StyleSheet.h"
#include "mozilla/TextEventDispatcher.h"
#include "mozilla/TextEventDispatcherListener.h"
#include "mozilla/TextEvents.h"
#include "mozilla/dom/BindingUtils.h"
#include "mozilla/dom/BrowserChild.h"
#include "mozilla/dom/BrowserParent.h"
#include "mozilla/dom/BrowsingContext.h"
#include "mozilla/dom/CSSStyleRule.h"
#include "mozilla/dom/CanonicalBrowsingContext.h"
#include "mozilla/dom/Document.h"
#include "mozilla/dom/DocumentInlines.h"
#include "mozilla/dom/Element.h"
#include "mozilla/dom/HTMLIFrameElement.h"
#include "mozilla/dom/KeyboardEvent.h"
#include "mozilla/dom/LoadURIOptionsBinding.h"
#include "mozilla/dom/DOMRect.h"
#include "mozilla/dom/FunctionBinding.h"
#include "mozilla/dom/MouseEventBinding.h"
#include "mozilla/dom/NodeBinding.h"
#include "mozilla/dom/NodeListBinding.h"
#include "xpcpublic.h"
#include "mozilla/dom/ScriptSettings.h"
#include "mozilla/dom/ToJSValue.h"
#include "mozilla/dom/WindowBinding.h"
#include "mozilla/dom/WindowGlobalParent.h"
#include "mozilla/dom/ipc/StructuredCloneData.h"
#include "nsComputedDOMStyle.h"
#include "nsContentUtils.h"
#include "nsDOMWindowUtils.h"
#include "nsGlobalWindowInner.h"
#include "nsIConsoleListener.h"
#include "nsIConsoleMessage.h"
#include "nsIConsoleService.h"
#include "nsICookie.h"
#include "nsICookieManager.h"
#include "nsICookieValidation.h"
#include "nsIScriptError.h"
#include "nsIDOMWindowUtils.h"
#include "nsIDocShell.h"
#include "nsIFrame.h"
#include "nsIHttpChannel.h"
#include "nsIHttpHeaderVisitor.h"
#include "nsIInterfaceRequestorUtils.h"
#include "mozilla/dom/NodeList.h"
#include "mozilla/dom/Range.h"
#include "nsINode.h"
#include "nsIObserver.h"
#include "nsIObserverService.h"
#include "nsIPrincipal.h"
#include "nsISHEntry.h"
#include "nsISHistory.h"
#include "nsIURI.h"
#include "nsIWebNavigation.h"
#include "nsIWebProgressListener.h"
#include "nsIWidget.h"
#include "nsLayoutUtils.h"
#include "nsNetUtil.h"
#include "nsPIDOMWindow.h"
#include "nsPresContext.h"
#include "nsString.h"
#include "nsStyledElement.h"
#include "nsThreadUtils.h"
#include "nsXULAppAPI.h"
#include "v8-inspector.h"

namespace vge::bedrock {

using namespace mozilla;
using namespace mozilla::dom;
using namespace vge::cdp;

namespace {

constexpr ULONG_PTR kCdpTag = 0x56474335;

double MonotonicSeconds() {
  using namespace std::chrono;
  return duration<double>(steady_clock::now().time_since_epoch()).count();
}

double EpochSeconds() {
  using namespace std::chrono;
  return duration<double>(system_clock::now().time_since_epoch()).count();
}

std::string ViewToUtf8(const v8_inspector::StringView& aView) {
  if (aView.length() == 0) {
    return {};
  }
  if (aView.is8Bit()) {
    const uint8_t* p = aView.characters8();
    std::string out;
    out.reserve(aView.length());
    for (size_t i = 0; i < aView.length(); ++i) {
      const uint8_t c = p[i];
      if (c < 0x80) {
        out.push_back(static_cast<char>(c));
      } else {
        out.push_back(static_cast<char>(0xC0 | (c >> 6)));
        out.push_back(static_cast<char>(0x80 | (c & 0x3F)));
      }
    }
    return out;
  }
  nsDependentString u16(reinterpret_cast<const char16_t*>(aView.characters16()),
                        aView.length());
  NS_ConvertUTF16toUTF8 utf8(u16);
  return std::string(utf8.BeginReading(), utf8.Length());
}

v8_inspector::StringView Utf8ToView(const std::string& aStr) {
  return v8_inspector::StringView(
      reinterpret_cast<const uint8_t*>(aStr.data()), aStr.size());
}

std::string FrameIdOf(BrowsingContext* aBC,
                      const std::string& aMainFrameId = "") {
  if (!aBC) {
    return aMainFrameId.empty() ? "frame-0" : aMainFrameId;
  }
  if (!aMainFrameId.empty() && aBC->IsTop()) {
    return aMainFrameId;
  }
  return "frame-" + std::to_string(aBC->Id());
}

std::string FrameIdOfId(uint64_t aId, const std::string& aMainFrameId = "") {
  if (!aMainFrameId.empty()) {
    return aMainFrameId;
  }
  return "frame-" + std::to_string(aId);
}

std::string OriginOfDoc(Document* aDoc) {
  if (!aDoc) {
    return "";
  }
  nsIPrincipal* principal = aDoc->NodePrincipal();
  if (!principal) {
    return "";
  }
  nsAutoCString origin;
  if (NS_SUCCEEDED(principal->GetOriginNoSuffix(origin))) {
    return std::string(origin.BeginReading(), origin.Length());
  }
  return "";
}

std::string UrlOfDoc(Document* aDoc) {
  if (!aDoc) {
    return "about:blank";
  }
  nsIURI* uri = aDoc->GetDocumentURI();
  if (!uri) {
    return "about:blank";
  }
  nsAutoCString spec;
  uri->GetSpec(spec);
  return std::string(spec.BeginReading(), spec.Length());
}

std::string ToUtf8(const nsAString& aStr) {
  NS_ConvertUTF16toUTF8 u8(aStr);
  return std::string(u8.BeginReading(), u8.Length());
}

void SendCdpToHost(HWND aHost, HWND aReceiver, uint64_t aViewId,
                   const std::string& aToken, const std::string& aJson) {
  if (!aHost) {
    return;
  }
  std::string framed;
  if (!aToken.empty()) {
    framed += aToken;
    framed.push_back('\n');
  }
  if (aViewId != 0) {
    framed += std::to_string(aViewId);
    framed.push_back('\n');
  }
  framed += aJson;
  COPYDATASTRUCT data = {};
  data.dwData = kCdpTag;
  data.cbData = static_cast<DWORD>(framed.size());
  data.lpData = const_cast<char*>(framed.data());
  ::SendMessageTimeoutW(aHost, WM_COPYDATA,
                        reinterpret_cast<WPARAM>(aReceiver),
                        reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, 5000,
                        nullptr);
}

struct ParentCdpTarget {
  uint64_t bcId = 0;
  HWND host = nullptr;
  HWND receiver = nullptr;
  uint64_t viewId = 0;
  std::string token;
  std::string mainFrameId;
  bool bindSentToContent = false;
  bool frameTreeDelivered = false;
  int64_t pendingFrameTreeId = 0;
  bool pageEnabled = false;
  bool lifecycleEnabled = false;
  bool networkEnabled = false;
  uint64_t loaderSeq = 1;
  std::string currentLoaderId = "loader-1";
  bool pendingNavigateLoader = false;
  bool hasNavigatedByCdp = false;
  std::unordered_map<std::string, std::string> extraHeaders;
};

std::unordered_map<uint64_t, ParentCdpTarget> sParentTargets;
bool sParentNetworkObserverRegistered = false;
uint64_t sNetworkReqSeq = 1;

class HeaderCollector final : public nsIHttpHeaderVisitor {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD VisitHeader(const nsACString& aHeader,
                         const nsACString& aValue) override {
    if (!first) {
      json.push_back(',');
    }
    first = false;
    json += JsonEscape(std::string(aHeader.BeginReading(), aHeader.Length()));
    json.push_back(':');
    json += JsonEscape(std::string(aValue.BeginReading(), aValue.Length()));
    return NS_OK;
  }
  std::string json;
  bool first = true;

 private:
  ~HeaderCollector() = default;
};

NS_IMPL_ISUPPORTS(HeaderCollector, nsIHttpHeaderVisitor)

class ParentNetworkObserver final : public nsIObserver {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD Observe(nsISupports* aSubject, const char* aTopic,
                     const char16_t* aData) override {
    if (sParentTargets.empty()) {
      return NS_OK;
    }
    nsCOMPtr<nsIHttpChannel> http = do_QueryInterface(aSubject);
    if (!http) {
      return NS_OK;
    }
    nsCOMPtr<nsILoadInfo> loadInfo = http->LoadInfo();
    if (!loadInfo) {
      return NS_OK;
    }
    uint64_t topId = loadInfo->GetBrowsingContextID();
    if (RefPtr<BrowsingContext> bc = BrowsingContext::Get(topId)) {
      topId = bc->Top()->Id();
    }
    auto it = sParentTargets.find(topId);
    if (it == sParentTargets.end() || !it->second.networkEnabled) {
      return NS_OK;
    }
    ParentCdpTarget& tgt = it->second;
    nsCOMPtr<nsIURI> uri;
    http->GetURI(getter_AddRefs(uri));
    nsAutoCString spec;
    if (uri) {
      uri->GetSpec(spec);
    }
    std::string url(spec.BeginReading(), spec.Length());
    uint64_t channelId = 0;
    (void)http->GetChannelId(&channelId);
    if (channelId == 0) {
      channelId = ++sNetworkReqSeq;
    }
    std::string reqId = std::to_string(channelId);
    std::string frameId = FrameIdOfId(tgt.bcId, tgt.mainFrameId);

    if (strcmp(aTopic, "http-on-modify-request") == 0) {
      for (const auto& kv : tgt.extraHeaders) {
        (void)http->SetRequestHeader(
            nsDependentCString(kv.first.data(), kv.first.size()),
            nsDependentCString(kv.second.data(), kv.second.size()), false);
      }
      nsAutoCString method;
      (void)http->GetRequestMethod(method);
      RefPtr<HeaderCollector> headers = new HeaderCollector();
      (void)http->VisitRequestHeaders(headers);
      std::string params = "{\"requestId\":" + JsonEscape(reqId) +
                           ",\"loaderId\":" + JsonEscape(tgt.currentLoaderId) +
                           ",\"documentURL\":" + JsonEscape(url) +
                           ",\"request\":{\"url\":" + JsonEscape(url) +
                           ",\"method\":" +
                           JsonEscape(std::string(method.BeginReading(),
                                                  method.Length())) +
                           ",\"headers\":{" + headers->json +
                           "}},\"timestamp\":" +
                           std::to_string(MonotonicSeconds()) +
                           ",\"wallTime\":" + std::to_string(EpochSeconds()) +
                           ",\"initiator\":{\"type\":\"other\"},\"frameId\":" +
                           JsonEscape(frameId) + ",\"type\":\"Other\"}";
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Network.requestWillBeSent", params));
    } else if (strcmp(aTopic, "http-on-examine-response") == 0 ||
               strcmp(aTopic, "http-on-examine-cached-response") == 0) {
      uint32_t status = 200;
      nsAutoCString statusText;
      nsAutoCString contentType;
      (void)http->GetResponseStatus(&status);
      (void)http->GetResponseStatusText(statusText);
      (void)http->GetContentType(contentType);
      RefPtr<HeaderCollector> headers = new HeaderCollector();
      (void)http->VisitResponseHeaders(headers);
      std::string params =
          "{\"requestId\":" + JsonEscape(reqId) +
          ",\"loaderId\":" + JsonEscape(tgt.currentLoaderId) +
          ",\"timestamp\":" + std::to_string(MonotonicSeconds()) +
          ",\"type\":\"Other\",\"frameId\":" + JsonEscape(frameId) +
          ",\"response\":{\"url\":" + JsonEscape(url) +
          ",\"status\":" + std::to_string(status) + ",\"statusText\":" +
          JsonEscape(std::string(statusText.BeginReading(),
                                 statusText.Length())) +
          ",\"headers\":{" + headers->json + "},\"mimeType\":" +
          JsonEscape(std::string(contentType.BeginReading(),
                                 contentType.Length())) +
          ",\"fromDiskCache\":" +
          (strcmp(aTopic, "http-on-examine-cached-response") == 0 ? "true"
                                                                  : "false") +
          "}}";
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Network.responseReceived", params));
      std::string finParams =
          "{\"requestId\":" + JsonEscape(reqId) +
          ",\"timestamp\":" + std::to_string(MonotonicSeconds()) +
          ",\"encodedDataLength\":0}";
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Network.loadingFinished", finParams));
    }
    return NS_OK;
  }

 private:
  ~ParentNetworkObserver() = default;
};

NS_IMPL_ISUPPORTS(ParentNetworkObserver, nsIObserver)

StaticRefPtr<ParentNetworkObserver> sParentNetObserver;

void EnsureParentNetworkObserver() {
  if (sParentNetworkObserverRegistered) {
    return;
  }
  nsCOMPtr<nsIObserverService> obs = services::GetObserverService();
  if (!obs) {
    return;
  }
  sParentNetObserver = new ParentNetworkObserver();
  obs->AddObserver(sParentNetObserver, "http-on-modify-request", false);
  obs->AddObserver(sParentNetObserver, "http-on-examine-response", false);
  obs->AddObserver(sParentNetObserver, "http-on-examine-cached-response", false);
  sParentNetworkObserverRegistered = true;
}

std::string SerializeCookiesJson(const JsonVal* aUrlsVal) {
  nsCOMPtr<nsICookieManager> mgr =
      do_GetService("@mozilla.org/cookiemanager;1");
  if (!mgr) {
    return "{\"cookies\":[]}";
  }
  std::vector<std::string> hosts;
  if (aUrlsVal && aUrlsVal->IsArray()) {
    for (const JsonVal& u : aUrlsVal->arr) {
      if (!u.IsString()) {
        continue;
      }
      nsCOMPtr<nsIURI> uri;
      if (NS_SUCCEEDED(NS_NewURI(getter_AddRefs(uri),
                                 nsDependentCString(u.str.data(), u.str.size()))) &&
          uri) {
        nsAutoCString host;
        if (NS_SUCCEEDED(uri->GetAsciiHost(host)) && !host.IsEmpty()) {
          hosts.emplace_back(host.BeginReading(), host.Length());
        }
      }
    }
  }
  nsTArray<RefPtr<nsICookie>> cookies;
  (void)mgr->GetCookies(cookies);
  std::string out = "{\"cookies\":[";
  bool first = true;
  for (const RefPtr<nsICookie>& c : cookies) {
    nsAutoCString name, value, host, path;
    bool isSecure = false, isHttpOnly = false, isSession = false;
    int64_t expiry = 0;
    int32_t sameSite = 0;
    c->GetName(name);
    c->GetValue(value);
    c->GetHost(host);
    c->GetPath(path);
    c->GetIsSecure(&isSecure);
    c->GetIsHttpOnly(&isHttpOnly);
    c->GetIsSession(&isSession);
    c->GetExpiry(&expiry);
    c->GetSameSite(&sameSite);
    std::string hostStr(host.BeginReading(), host.Length());
    if (!hosts.empty()) {
      bool match = false;
      std::string bareHost =
          (!hostStr.empty() && hostStr[0] == '.') ? hostStr.substr(1) : hostStr;
      for (const std::string& h : hosts) {
        if (h == bareHost ||
            (h.size() > bareHost.size() &&
             h.compare(h.size() - bareHost.size(), bareHost.size(), bareHost) ==
                 0 &&
             h[h.size() - bareHost.size() - 1] == '.')) {
          match = true;
          break;
        }
      }
      if (!match) {
        continue;
      }
    }
    if (!first) {
      out.push_back(',');
    }
    first = false;
    const char* ss = "Lax";
    if (sameSite == nsICookie::SAMESITE_NONE) {
      ss = "None";
    } else if (sameSite == nsICookie::SAMESITE_STRICT) {
      ss = "Strict";
    }
    out += "{\"name\":" +
           JsonEscape(std::string(name.BeginReading(), name.Length())) +
           ",\"value\":" +
           JsonEscape(std::string(value.BeginReading(), value.Length())) +
           ",\"domain\":" + JsonEscape(hostStr) + ",\"path\":" +
           JsonEscape(std::string(path.BeginReading(), path.Length())) +
           ",\"expires\":" +
           std::to_string(isSession ? -1.0 : static_cast<double>(expiry) / 1000.0) +
           ",\"size\":" + std::to_string(name.Length() + value.Length()) +
           ",\"httpOnly\":" + (isHttpOnly ? "true" : "false") +
           ",\"secure\":" + (isSecure ? "true" : "false") +
           ",\"session\":" + (isSession ? "true" : "false") +
           ",\"sameSite\":" + JsonEscape(ss) + "}";
  }
  out += "]}";
  return out;
}

bool AddOneCookie(const JsonVal& aCookie) {
  nsCOMPtr<nsICookieManager> mgr =
      do_GetService("@mozilla.org/cookiemanager;1");
  if (!mgr) {
    return false;
  }
  std::string name = aCookie.GetString("name");
  std::string value = aCookie.GetString("value");
  std::string domain = aCookie.GetString("domain");
  std::string path = aCookie.GetString("path", "/");
  std::string url = aCookie.GetString("url");
  bool secure = aCookie.GetBool("secure", false);
  bool httpOnly = aCookie.GetBool("httpOnly", false);
  double expires = aCookie.GetNumber("expires", -1.0);
  bool session = expires < 0.0;
  std::string sameSiteStr = aCookie.GetString("sameSite");
  int32_t sameSite = nsICookie::SAMESITE_LAX;
  if (sameSiteStr == "None") {
    sameSite = nsICookie::SAMESITE_NONE;
  } else if (sameSiteStr == "Strict") {
    sameSite = nsICookie::SAMESITE_STRICT;
  }
  nsCOMPtr<nsIURI> uri;
  if (!url.empty()) {
    (void)NS_NewURI(getter_AddRefs(uri),
                    nsDependentCString(url.data(), url.size()));
  }
  if (domain.empty() && uri) {
    nsAutoCString host;
    if (NS_SUCCEEDED(uri->GetAsciiHost(host))) {
      domain.assign(host.BeginReading(), host.Length());
    }
  }
  if (!uri && !domain.empty()) {
    std::string bare = domain[0] == '.' ? domain.substr(1) : domain;
    std::string synth = std::string(secure ? "https://" : "http://") + bare + path;
    (void)NS_NewURI(getter_AddRefs(uri),
                    nsDependentCString(synth.data(), synth.size()));
  }
  if (domain.empty() || name.empty()) {
    return false;
  }
  OriginAttributes attrs;
  nsCOMPtr<nsICookieValidation> validation;
  int64_t expiryMs = session ? INT64_MAX : static_cast<int64_t>(expires * 1000.0);
  nsICookie::schemeType scheme =
      secure ? nsICookie::SCHEME_HTTPS : nsICookie::SCHEME_HTTP;
  nsresult rv = mgr->AddNative(
      uri, nsDependentCString(domain.data(), domain.size()),
      nsDependentCString(path.data(), path.size()),
      nsDependentCString(name.data(), name.size()),
      nsDependentCString(value.data(), value.size()), secure, httpOnly, session,
      expiryMs, &attrs, sameSite, scheme, false, false, nullptr,
      getter_AddRefs(validation));
  return NS_SUCCEEDED(rv);
}

struct ContentCdpSession;

class CdpInspectorClient final : public v8_inspector::V8InspectorClient {
 public:
  void runMessageLoopOnPause(int aContextGroupId) override {
    mPaused = true;
    mozilla::SpinEventLoopUntil("vge-cdp-pause"_ns,
                                [&]() { return !mPaused; });
  }
  void quitMessageLoopOnPause() override { mPaused = false; }
  double currentTimeMS() override { return EpochSeconds() * 1000.0; }
  v8::Local<v8::Context> ensureDefaultContextInGroup(
      int aContextGroupId) override;
  std::unique_ptr<v8_inspector::StringBuffer> valueSubtype(
      v8::Local<v8::Value> aValue) override {
    if (aValue.IsEmpty() || !aValue->IsObject()) {
      return nullptr;
    }
    JSContext* cx = vge::jsapi::CurrentContext();
    if (!cx) {
      return nullptr;
    }
    JSObject* obj = vge::jsapi::ExistingObjectFromV8(cx, aValue.As<v8::Object>());
    if (!obj) {
      return nullptr;
    }
    RefPtr<nsINode> node;
    if (NS_SUCCEEDED(UNWRAP_OBJECT(Node, obj, node)) && node) {
      return v8_inspector::StringBuffer::create(Utf8ToView("node"));
    }
    return nullptr;
  }
  std::unique_ptr<v8_inspector::StringBuffer> descriptionForValueSubtype(
      v8::Local<v8::Context>, v8::Local<v8::Value> aValue) override {
    if (aValue.IsEmpty() || !aValue->IsObject()) {
      return nullptr;
    }
    JSContext* cx = vge::jsapi::CurrentContext();
    if (!cx) {
      return nullptr;
    }
    JSObject* obj = vge::jsapi::ExistingObjectFromV8(cx, aValue.As<v8::Object>());
    if (!obj) {
      return nullptr;
    }
    RefPtr<nsINode> node;
    if (NS_SUCCEEDED(UNWRAP_OBJECT(Node, obj, node)) && node) {
      std::string desc = ToUtf8(node->NodeName());
      if (Element* el = Element::FromNode(node)) {
        desc = ToUtf8(el->LocalName());
        nsAutoString idAttr;
        if (el->GetAttr(nsGkAtoms::id, idAttr) && !idAttr.IsEmpty()) {
          desc += "#" + ToUtf8(idAttr);
        }
      }
      return v8_inspector::StringBuffer::create(Utf8ToView(desc));
    }
    return nullptr;
  }

  bool mPaused = false;
};

struct IsolatedWorldEntry {
  uint64_t bcId = 0;
  std::string worldName;
  v8::Global<v8::Context> context;
  int executionContextId = 0;
};

struct NewDocScript {
  std::string identifier;
  std::string source;
  std::string worldName;
};

struct ContentCdpSession final : public v8_inspector::V8Inspector::Channel {
  uint64_t topBcId = 0;
  int groupId = 0;
  std::string mainFrameId;
  RefPtr<BrowserChild> browserChild;
  nsCOMPtr<nsIDocShell> localDocShell;
  HWND localHost = nullptr;
  HWND localReceiver = nullptr;
  std::string localToken;

  std::shared_ptr<v8_inspector::V8InspectorSession> v8Session;
  bool pageEnabled = false;
  bool lifecycleEnabled = false;
  bool domEnabled = false;
  bool cssEnabled = false;
  bool logEnabled = false;
  bool runtimeEnabled = false;

  int nextNodeId = 1;
  std::unordered_map<nsINode*, int> nodeToId;
  std::unordered_map<int, RefPtr<nsINode>> idToNode;

  uint64_t nextScriptId = 1;
  std::vector<NewDocScript> scriptsOnNewDocument;
  std::vector<IsolatedWorldEntry> isolatedWorlds;
  std::unordered_map<uint64_t, v8::Global<v8::Context>> mainContexts;

  int internalCaptureId = 0;
  std::string internalCaptureMsg;
  uint32_t currentModifiers = 0;

  void SendJson(const std::string& aJson) {
    if (browserChild) {
      auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
      empty->CopyExternalData("", 0);
      nsAutoString msg(u"VgeCdpEvent:"_ns);
      msg.Append(NS_ConvertUTF8toUTF16(aJson.data(), aJson.size()));
      (void)browserChild->SendAsyncMessage(msg, WrapNotNull(empty.get()));
    } else if (localHost) {
      SendCdpToHost(localHost, localReceiver, 0, localToken, aJson);
    }
  }

  void sendResponse(
      int aCallId,
      std::unique_ptr<v8_inspector::StringBuffer> aMessage) override {
    std::string utf8 = ViewToUtf8(aMessage->string());
    if (internalCaptureId != 0 && aCallId == internalCaptureId) {
      internalCaptureMsg = std::move(utf8);
      return;
    }
    SendJson(utf8);
  }

  void sendNotification(
      std::unique_ptr<v8_inspector::StringBuffer> aMessage) override {
    SendJson(ViewToUtf8(aMessage->string()));
  }

  void flushProtocolNotifications() override {}

  void ClearNodes() {
    nodeToId.clear();
    idToNode.clear();
    nextNodeId = 1;
  }

  int EnsureNodeId(nsINode* aNode) {
    if (!aNode) {
      return 0;
    }
    auto it = nodeToId.find(aNode);
    if (it != nodeToId.end()) {
      return it->second;
    }
    int id = nextNodeId++;
    nodeToId[aNode] = id;
    idToNode[id] = aNode;
    return id;
  }

  nsINode* NodeForId(int aId) {
    auto it = idToNode.find(aId);
    return it == idToNode.end() ? nullptr : it->second.get();
  }

  BrowsingContext* TopBrowsingContext() const {
    if (browserChild) {
      return browserChild->GetBrowsingContext();
    }
    if (localDocShell) {
      return localDocShell->GetBrowsingContext();
    }
    return nullptr;
  }

  nsIDocShell* TopDocShell() const {
    if (localDocShell) {
      return localDocShell;
    }
    if (browserChild) {
      nsCOMPtr<nsIDocShell> ds = do_GetInterface(browserChild->WebNavigation());
      return ds;
    }
    return nullptr;
  }
};

struct InspectorHost {
  std::unique_ptr<CdpInspectorClient> client;
  std::unique_ptr<v8_inspector::V8Inspector> inspector;
  int nextGroupId = 1;
  int nextInternalCallId = -100000;
  std::unordered_map<uint64_t, std::unique_ptr<ContentCdpSession>> sessions;
  std::unordered_map<int, uint64_t> groupToTopBc;
  std::unordered_map<JS::Realm*, std::pair<uint64_t, uint64_t>>
      registeredRealms;
  bool hooksInstalled = false;
  bool docObserverInstalled = false;
  bool consoleListenerInstalled = false;
  uint32_t nextExceptionId = 1;
};

InspectorHost& Host() {
  static InspectorHost sHost;
  return sHost;
}

v8::Local<v8::Context> CdpInspectorClient::ensureDefaultContextInGroup(
    int aContextGroupId) {
  auto& h = Host();
  auto git = h.groupToTopBc.find(aContextGroupId);
  if (git == h.groupToTopBc.end()) {
    return {};
  }
  auto sit = h.sessions.find(git->second);
  if (sit == h.sessions.end()) {
    return {};
  }
  nsCOMPtr<nsIDocShell> ds = sit->second->TopDocShell();
  if (!ds) {
    return {};
  }
  Document* doc = ds->GetDocument();
  nsPIDOMWindowInner* inner = doc ? doc->GetInnerWindow() : nullptr;
  JSObject* global = inner ? nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject() : nullptr;
  JS::Realm* realm = global ? JS::GetObjectRealmOrNull(global) : nullptr;
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  if (!realm || !isolate || realm->context.IsEmpty()) {
    return {};
  }
  return realm->context.Get(isolate);
}

BrowsingContext* FindFrameBC(BrowsingContext* aRoot, const std::string& aFrameId,
                             const std::string& aMainFrameId = "") {
  if (!aRoot) {
    return nullptr;
  }
  if (aFrameId.empty() || FrameIdOf(aRoot, aMainFrameId) == aFrameId ||
      FrameIdOf(aRoot) == aFrameId) {
    return aRoot;
  }
  for (const RefPtr<BrowsingContext>& child : aRoot->Children()) {
    if (BrowsingContext* found = FindFrameBC(child, aFrameId, aMainFrameId)) {
      return found;
    }
  }
  return nullptr;
}

void RegisterWindowRealm(ContentCdpSession* aSession, nsPIDOMWindowInner* aWin,
                         BrowsingContext* aBC) {
  auto& h = Host();
  if (!h.inspector || !aSession || !aWin || !aBC) {
    return;
  }
  JSObject* global = nsGlobalWindowInner::Cast(aWin)->GetGlobalJSObject();
  JS::Realm* realm = global ? JS::GetObjectRealmOrNull(global) : nullptr;
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  if (!realm || !isolate || realm->context.IsEmpty()) {
    return;
  }
  if (h.registeredRealms.count(realm)) {
    return;
  }
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> ctx = realm->context.Get(isolate);
  Document* doc = aWin->GetExtantDoc();
  std::string origin = OriginOfDoc(doc);
  std::string frameId = FrameIdOf(aBC, aSession->mainFrameId);
  uint64_t bcId = aBC->Id();
  auto oldIt = aSession->mainContexts.find(bcId);
  if (oldIt != aSession->mainContexts.end() && !oldIt->second.IsEmpty()) {
    v8::Local<v8::Context> oldCtx = oldIt->second.Get(isolate);
    if (oldCtx != ctx) {
      h.inspector->contextDestroyed(oldCtx);
    }
    oldIt->second.Reset();
  }
  std::string aux = "{\"isDefault\":true,\"type\":\"default\",\"frameId\":" +
                    JsonEscape(frameId) + "}";
  std::string name;
  v8_inspector::V8ContextInfo info(ctx, aSession->groupId, Utf8ToView(name));
  info.origin = Utf8ToView(origin);
  info.auxData = Utf8ToView(aux);
  h.inspector->contextCreated(info);
  aSession->mainContexts[bcId].Reset(isolate, ctx);
  h.registeredRealms[realm] = {aSession->topBcId, bcId};
}

void RegisterSubtreeContexts(ContentCdpSession* aSession,
                             BrowsingContext* aBC) {
  if (!aSession || !aBC) {
    return;
  }
  if (nsIDocShell* ds = aBC->GetDocShell()) {
    if (Document* doc = ds->GetDocument()) {
      if (nsPIDOMWindowInner* inner = doc->GetInnerWindow()) {
        RegisterWindowRealm(aSession, inner, aBC);
      }
    }
  }
  for (const RefPtr<BrowsingContext>& child : aBC->Children()) {
    RegisterSubtreeContexts(aSession, child);
  }
}

v8::Local<v8::Context> GetOrCreateIsolatedWorld(ContentCdpSession* aSession,
                                                BrowsingContext* aBC,
                                                const std::string& aWorldName,
                                                int* aOutContextId) {
  auto& h = Host();
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  if (!h.inspector || !isolate || !aSession || !aBC) {
    return {};
  }
  std::string frameId = FrameIdOf(aBC, aSession->mainFrameId);
  uint64_t bcId = aBC->Id();
  for (auto& entry : aSession->isolatedWorlds) {
    if (entry.bcId == bcId && entry.worldName == aWorldName &&
        !entry.context.IsEmpty()) {
      if (aOutContextId) {
        *aOutContextId = entry.executionContextId;
      }
      return entry.context.Get(isolate);
    }
  }
  nsIDocShell* ds = aBC->GetDocShell();
  Document* doc = ds ? ds->GetDocument() : nullptr;
  nsPIDOMWindowInner* inner = doc ? doc->GetInnerWindow() : nullptr;
  JSObject* global = inner ? nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject() : nullptr;
  JS::Realm* mainRealm = global ? JS::GetObjectRealmOrNull(global) : nullptr;
  if (!mainRealm || mainRealm->context.IsEmpty()) {
    return {};
  }
  v8::Local<v8::Context> mainCtx = mainRealm->context.Get(isolate);
  v8::Local<v8::Context> isoCtx = v8::Context::New(isolate);
  if (isoCtx.IsEmpty()) {
    return {};
  }
  isoCtx->SetAlignedPointerInEmbedderData(vge::jsapi::kRealmEmbedderIndex,
                                          mainRealm,
                                          vge::jsapi::kRealmEmbedderTag);
  isoCtx->SetSecurityToken(mainCtx->GetSecurityToken());
  {
    mozilla::Maybe<AutoEntryScript> aes;
    mozilla::Maybe<AutoJSAPI> jsapi;
    if (inner && nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject()) {
      aes.emplace(nsGlobalWindowInner::Cast(inner), "vge-cdp-isolated-setup");
    } else {
      jsapi.emplace();
      jsapi->Init();
    }
    v8::Context::Scope ctxScope(isoCtx);
    v8::TryCatch tc(isolate);
    v8::Local<v8::String> setupSrc = v8::String::NewFromUtf8Literal(
        isolate,
        "(function(iso, mainWin) {"
        "  const proxy = new Proxy(mainWin, {"
        "    get(target, prop) {"
        "      const val = Reflect.get(target, prop, target);"
        "      if (typeof val === 'function' && !('prototype' in val)) {"
        "        return val.bind(target);"
        "      }"
        "      return val;"
        "    },"
        "    set(target, prop, value, receiver) {"
        "      return Reflect.defineProperty(receiver, prop, {"
        "        value, writable: true, enumerable: true, configurable: true"
        "      });"
        "    },"
        "    has(target, prop) {"
        "      return Reflect.has(target, prop);"
        "    },"
        "    getOwnPropertyDescriptor(target, prop) {"
        "      return Reflect.getOwnPropertyDescriptor(target, prop);"
        "    }"
        "  });"
        "  Object.setPrototypeOf(iso, proxy);"
        "})");
    v8::Local<v8::Script> script;
    v8::Local<v8::Value> fnVal;
    if (v8::Script::Compile(isoCtx, setupSrc).ToLocal(&script) &&
        script->Run(isoCtx).ToLocal(&fnVal) && fnVal->IsFunction()) {
      v8::Local<v8::Value> argv[2] = {isoCtx->Global(), mainCtx->Global()};
      (void)fnVal.As<v8::Function>()->Call(isoCtx, v8::Undefined(isolate), 2,
                                           argv);
    }
  }
  std::string origin = OriginOfDoc(doc);
  std::string aux = "{\"isDefault\":false,\"type\":\"isolated\",\"frameId\":" +
                    JsonEscape(frameId) + "}";
  v8_inspector::V8ContextInfo info(isoCtx, aSession->groupId,
                                   Utf8ToView(aWorldName));
  info.origin = Utf8ToView(origin);
  info.auxData = Utf8ToView(aux);
  h.inspector->contextCreated(info);
  int execId = v8_inspector::V8ContextInfo::executionContextId(isoCtx);
  IsolatedWorldEntry entry;
  entry.bcId = bcId;
  entry.worldName = aWorldName;
  entry.context.Reset(isolate, isoCtx);
  entry.executionContextId = execId;
  aSession->isolatedWorlds.push_back(std::move(entry));
  if (aOutContextId) {
    *aOutContextId = execId;
  }
  return isoCtx;
}

void RunScriptsOnNewDocument(ContentCdpSession* aSession, BrowsingContext* aBC) {
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  if (!aSession || !aBC || !isolate || aSession->scriptsOnNewDocument.empty()) {
    return;
  }
  nsIDocShell* ds = aBC->GetDocShell();
  Document* doc = ds ? ds->GetDocument() : nullptr;
  nsPIDOMWindowInner* inner = doc ? doc->GetInnerWindow() : nullptr;
  JSObject* global = inner ? nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject() : nullptr;
  JS::Realm* mainRealm = global ? JS::GetObjectRealmOrNull(global) : nullptr;
  if (!mainRealm || mainRealm->context.IsEmpty()) {
    return;
  }
  JSContext* cx = vge::jsapi::CurrentContext();
  v8::HandleScope handleScope(isolate);
  v8::Local<v8::Context> mainCtx = mainRealm->context.Get(isolate);
  for (const NewDocScript& sc : aSession->scriptsOnNewDocument) {
    v8::Local<v8::Context> targetCtx = mainCtx;
    if (!sc.worldName.empty()) {
      targetCtx = GetOrCreateIsolatedWorld(aSession, aBC, sc.worldName, nullptr);
      if (targetCtx.IsEmpty()) {
        continue;
      }
    }
    if (sc.source.empty()) {
      continue;
    }
    mozilla::Maybe<AutoEntryScript> aes;
    mozilla::Maybe<AutoJSAPI> jsapi;
    if (inner && nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject()) {
      aes.emplace(nsGlobalWindowInner::Cast(inner), "vge-cdp-new-doc");
    } else {
      jsapi.emplace();
      jsapi->Init();
    }
    v8::Context::Scope ctxScope(targetCtx);
    v8::TryCatch tryCatch(isolate);
    v8::Local<v8::String> src;
    if (v8::String::NewFromUtf8(isolate, sc.source.data(),
                                v8::NewStringType::kNormal,
                                static_cast<int>(sc.source.size()))
            .ToLocal(&src)) {
      v8::Local<v8::Script> compiled;
      if (v8::Script::Compile(targetCtx, src).ToLocal(&compiled)) {
        (void)compiled->Run(targetCtx);
      }
    }
  }
}

void DestroyIsolatedWorldsForFrame(ContentCdpSession* aSession,
                                   uint64_t aBcId) {
  auto& h = Host();
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  if (!aSession || !h.inspector || !isolate) {
    return;
  }
  v8::HandleScope scope(isolate);
  auto& list = aSession->isolatedWorlds;
  for (auto it = list.begin(); it != list.end();) {
    if (aBcId == 0 || it->bcId == aBcId) {
      if (!it->context.IsEmpty()) {
        v8::Local<v8::Context> c = it->context.Get(isolate);
        c->SetAlignedPointerInEmbedderData(vge::jsapi::kRealmEmbedderIndex,
                                           nullptr,
                                           vge::jsapi::kRealmEmbedderTag);
        h.inspector->contextDestroyed(c);
        it->context.Reset();
      }
      it = list.erase(it);
    } else {
      ++it;
    }
  }
}

class ContentDocObserver final : public nsIObserver {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD Observe(nsISupports* aSubject, const char* aTopic,
                     const char16_t* aData) override {
    auto& h = Host();
    if (h.sessions.empty()) {
      return NS_OK;
    }
    if (strcmp(aTopic, "content-document-global-created") == 0) {
      nsCOMPtr<nsPIDOMWindowOuter> outer = do_QueryInterface(aSubject);
      BrowsingContext* bc = outer ? outer->GetBrowsingContext() : nullptr;
      if (!bc) {
        return NS_OK;
      }
      auto it = h.sessions.find(bc->Top()->Id());
      if (it == h.sessions.end()) {
        return NS_OK;
      }
      ContentCdpSession* sess = it->second.get();
      DestroyIsolatedWorldsForFrame(sess, bc->Id());
      if (bc == bc->Top()) {
        sess->ClearNodes();
      }
      if (nsPIDOMWindowInner* inner = outer->GetCurrentInnerWindow()) {
        RegisterWindowRealm(sess, inner, bc);
      }
      RunScriptsOnNewDocument(sess, bc);
    } else if (strcmp(aTopic, "document-element-inserted") == 0) {
      nsCOMPtr<Document> doc = do_QueryInterface(aSubject);
      BrowsingContext* bc = doc ? doc->GetBrowsingContext() : nullptr;
      if (!bc) {
        return NS_OK;
      }
      auto it = h.sessions.find(bc->Top()->Id());
      if (it == h.sessions.end()) {
        return NS_OK;
      }
      ContentCdpSession* sess = it->second.get();
      if (nsPIDOMWindowInner* inner = doc->GetInnerWindow()) {
        RegisterWindowRealm(sess, inner, bc);
      }
    }
    return NS_OK;
  }

 private:
  ~ContentDocObserver() = default;
};

NS_IMPL_ISUPPORTS(ContentDocObserver, nsIObserver)

StaticRefPtr<ContentDocObserver> sContentDocObserver;

class ContentConsoleListener final : public nsIConsoleListener {
 public:
  NS_DECL_ISUPPORTS
  NS_IMETHOD Observe(nsIConsoleMessage* aMessage) override {
    auto& h = Host();
    if (h.sessions.empty() || !aMessage) {
      return NS_OK;
    }
    nsCOMPtr<nsIScriptError> err = do_QueryInterface(aMessage);
    if (!err) {
      return NS_OK;
    }
    uint32_t flags = 0;
    (void)err->GetFlags(&flags);
    if (flags & (nsIScriptError::warningFlag | nsIScriptError::infoFlag)) {
      return NS_OK;
    }
    uint64_t innerId = 0;
    (void)err->GetInnerWindowID(&innerId);
    if (innerId == 0) {
      return NS_OK;
    }
    nsGlobalWindowInner* win = nsGlobalWindowInner::GetInnerWindowWithId(innerId);
    BrowsingContext* bc = win ? win->GetBrowsingContext() : nullptr;
    if (!bc) {
      return NS_OK;
    }
    auto it = h.sessions.find(bc->Top()->Id());
    if (it == h.sessions.end() || !it->second->runtimeEnabled) {
      return NS_OK;
    }
    ContentCdpSession* sess = it->second.get();
    nsAutoString msgStr;
    (void)err->GetErrorMessage(msgStr);
    nsAutoCString srcStr;
    (void)err->GetSourceName(srcStr);
    uint32_t lineNum = 0, colNum = 0;
    (void)err->GetLineNumber(&lineNum);
    (void)err->GetColumnNumber(&colNum);
    std::string msgUtf8 = ToUtf8(msgStr);
    std::string urlUtf8(srcStr.BeginReading(), srcStr.Length());
    uint32_t exId = h.nextExceptionId++;
    int execCtxId = 1;
    v8::Isolate* isolate = vge::jsapi::MainIsolate();
    if (isolate) {
      v8::HandleScope scope(isolate);
      auto cit = sess->mainContexts.find(bc->Id());
      if (cit != sess->mainContexts.end() && !cit->second.IsEmpty()) {
        execCtxId = v8_inspector::V8ContextInfo::executionContextId(
            cit->second.Get(isolate));
      }
    }
    std::string params =
        "{\"timestamp\":" + std::to_string(EpochSeconds() * 1000.0) +
        ",\"exceptionDetails\":{\"exceptionId\":" + std::to_string(exId) +
        ",\"text\":\"Uncaught\",\"lineNumber\":" +
        std::to_string(lineNum > 0 ? lineNum - 1 : 0) +
        ",\"columnNumber\":" + std::to_string(colNum > 0 ? colNum - 1 : 0) +
        ",\"url\":" + JsonEscape(urlUtf8) +
        ",\"executionContextId\":" + std::to_string(execCtxId) +
        ",\"exception\":{\"type\":\"object\",\"subtype\":\"error\","
        "\"className\":\"Error\",\"description\":" +
        JsonEscape(msgUtf8) + "}}}";
    sess->SendJson(MakeEvent("Runtime.exceptionThrown", params));
    return NS_OK;
  }

 private:
  ~ContentConsoleListener() = default;
};

NS_IMPL_ISUPPORTS(ContentConsoleListener, nsIConsoleListener)

RefPtr<ContentConsoleListener> sContentConsoleListener;

void EnsureInspectorReady() {
  auto& h = Host();
  if (!h.hooksInstalled) {
    vge::jsapi::SetCdpRealmHooks(&VgeCdpOnContextCreated,
                                 &VgeCdpOnContextDestroyed);
    h.hooksInstalled = true;
  }
  if (!h.docObserverInstalled) {
    if (nsCOMPtr<nsIObserverService> obs = services::GetObserverService()) {
      sContentDocObserver = new ContentDocObserver();
      obs->AddObserver(sContentDocObserver, "content-document-global-created",
                       false);
      obs->AddObserver(sContentDocObserver, "document-element-inserted", false);
      h.docObserverInstalled = true;
    }
  }
  if (!h.consoleListenerInstalled) {
    if (nsCOMPtr<nsIConsoleService> cs =
            do_GetService("@mozilla.org/consoleservice;1")) {
      sContentConsoleListener = new ContentConsoleListener();
      cs->RegisterListener(sContentConsoleListener);
      h.consoleListenerInstalled = true;
    }
  }
  if (!h.inspector) {
    v8::Isolate* isolate = vge::jsapi::MainIsolate();
    if (isolate) {
      h.client = std::make_unique<CdpInspectorClient>();
      h.inspector = v8_inspector::V8Inspector::create(isolate, h.client.get());
    }
  }
}

ContentCdpSession* GetOrCreateContentSession(BrowserChild* aChild,
                                             nsIDocShell* aLocalDocShell,
                                             HWND aLocalHost,
                                             HWND aLocalReceiver,
                                             const std::string& aLocalToken) {
  EnsureInspectorReady();
  auto& h = Host();
  BrowsingContext* bc = aChild
                            ? aChild->GetBrowsingContext()
                            : (aLocalDocShell ? aLocalDocShell->GetBrowsingContext()
                                              : nullptr);
  if (!bc || !h.inspector) {
    return nullptr;
  }
  uint64_t topId = bc->Top()->Id();
  auto it = h.sessions.find(topId);
  if (it != h.sessions.end()) {
    if (aChild) {
      it->second->browserChild = aChild;
    }
    if (aLocalDocShell) {
      it->second->localDocShell = aLocalDocShell;
      it->second->localHost = aLocalHost;
      it->second->localReceiver = aLocalReceiver;
      it->second->localToken = aLocalToken;
    }
    return it->second.get();
  }
  auto sess = std::make_unique<ContentCdpSession>();
  sess->topBcId = topId;
  sess->groupId = h.nextGroupId++;
  sess->browserChild = aChild;
  sess->localDocShell = aLocalDocShell;
  sess->localHost = aLocalHost;
  sess->localReceiver = aLocalReceiver;
  sess->localToken = aLocalToken;
  sess->v8Session = h.inspector->connectShared(
      sess->groupId, sess.get(), v8_inspector::StringView(),
      v8_inspector::V8Inspector::kFullyTrusted,
      v8_inspector::V8Inspector::kNotWaitingForDebugger);
  ContentCdpSession* ptr = sess.get();
  h.groupToTopBc[sess->groupId] = topId;
  h.sessions[topId] = std::move(sess);
  return ptr;
}

std::string SerializeFrame(BrowsingContext* aBC,
                           const std::string& aMainFrameId) {
  nsIDocShell* ds = aBC ? aBC->GetDocShell() : nullptr;
  Document* doc = ds ? ds->GetDocument() : nullptr;
  std::string id = FrameIdOf(aBC, aMainFrameId);
  std::string url = UrlOfDoc(doc);
  std::string origin = OriginOfDoc(doc);
  std::string name;
  if (aBC) {
    nsAutoString n;
    aBC->GetName(n);
    name = ToUtf8(n);
  }
  std::string out = "{\"id\":" + JsonEscape(id);
  if (aBC && aBC->GetParent()) {
    out += ",\"parentId\":" + JsonEscape(FrameIdOf(aBC->GetParent(), aMainFrameId));
  }
  out += ",\"loaderId\":\"loader-1\",\"name\":" + JsonEscape(name) +
         ",\"url\":" + JsonEscape(url) + ",\"securityOrigin\":" +
         JsonEscape(origin) + ",\"mimeType\":\"text/html\"}";
  return out;
}

std::string SerializeFrameTree(BrowsingContext* aBC,
                               const std::string& aMainFrameId) {
  std::string out = "{\"frame\":" + SerializeFrame(aBC, aMainFrameId);
  if (aBC && !aBC->Children().IsEmpty()) {
    out += ",\"childFrames\":[";
    bool first = true;
    for (const RefPtr<BrowsingContext>& child : aBC->Children()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out += SerializeFrameTree(child, aMainFrameId);
    }
    out += "]";
  }
  out += "}";
  return out;
}

std::string SerializeResourceTree(BrowsingContext* aBC,
                                  const std::string& aMainFrameId) {
  std::string out = "{\"frame\":" + SerializeFrame(aBC, aMainFrameId);
  if (aBC && !aBC->Children().IsEmpty()) {
    out += ",\"childFrames\":[";
    bool first = true;
    for (const RefPtr<BrowsingContext>& child : aBC->Children()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out += SerializeResourceTree(child, aMainFrameId);
    }
    out += "]";
  }
  out += ",\"resources\":[]}";
  return out;
}

std::string SerializeCssDecl(nsICSSDeclaration* aDecl,
                             const std::string& aSheetId) {
  std::string out = "{";
  if (!aSheetId.empty()) {
    out += "\"styleSheetId\":" + JsonEscape(aSheetId) + ",";
  }
  out += "\"cssProperties\":[";
  nsAutoCString fullText;
  if (aDecl) {
    aDecl->GetCssText(fullText);
    uint32_t len = aDecl->Length();
    bool first = true;
    for (uint32_t i = 0; i < len; ++i) {
      nsAutoCString propName, propVal, propPrio;
      aDecl->Item(i, propName);
      if (propName.IsEmpty()) continue;
      aDecl->GetPropertyValue(propName, propVal);
      aDecl->GetPropertyPriority(propName, propPrio);
      bool imp = !propPrio.IsEmpty();
      std::string nameStr(propName.BeginReading(), propName.Length());
      std::string valStr(propVal.BeginReading(), propVal.Length());
      std::string propText =
          nameStr + ": " + valStr + (imp ? " !important;" : ";");
      if (!first) out.push_back(',');
      first = false;
      out += "{\"name\":" + JsonEscape(nameStr) +
             ",\"value\":" + JsonEscape(valStr) +
             ",\"important\":" + (imp ? "true" : "false") +
             ",\"implicit\":false,\"text\":" + JsonEscape(propText) +
             ",\"parsedOk\":true}";
    }
  }
  out += "],\"shorthandEntries\":[],\"cssText\":" +
         JsonEscape(std::string(fullText.BeginReading(), fullText.Length())) +
         "}";
  return out;
}

std::string SerializeDomNode(ContentCdpSession* aSession, nsINode* aNode,
                             int aDepth, bool aPierce) {
  if (!aNode) {
    return "null";
  }
  int nodeId = aSession->EnsureNodeId(aNode);
  uint16_t nodeType = aNode->NodeType();
  nsAutoString nodeNameStr(aNode->NodeName());
  nsAutoString localNameStr, nodeValueStr;
  if (Element* el = Element::FromNode(aNode)) {
    localNameStr.Assign(el->LocalName());
  }
  aNode->GetNodeValue(nodeValueStr);

  std::string out = "{\"nodeId\":" + std::to_string(nodeId) +
                    ",\"backendNodeId\":" + std::to_string(nodeId) +
                    ",\"nodeType\":" + std::to_string(nodeType) +
                    ",\"nodeName\":" + JsonEscape(ToUtf8(nodeNameStr)) +
                    ",\"localName\":" + JsonEscape(ToUtf8(localNameStr)) +
                    ",\"nodeValue\":" + JsonEscape(ToUtf8(nodeValueStr));
  if (Document* doc = Document::FromNode(aNode)) {
    out += ",\"documentURL\":" + JsonEscape(UrlOfDoc(doc)) +
           ",\"baseURL\":" + JsonEscape(UrlOfDoc(doc));
  }
  if (Element* el = Element::FromNode(aNode)) {
    uint32_t attrCount = el->GetAttrCount();
    out += ",\"attributes\":[";
    bool firstAttr = true;
    for (uint32_t i = 0; i < attrCount; ++i) {
      BorrowedAttrInfo info = el->GetAttrInfoAt(i);
      if (!info.mName || !info.mValue) {
        continue;
      }
      nsAutoString attrName, attrVal;
      info.mName->LocalName()->ToString(attrName);
      info.mValue->ToString(attrVal);
      if (!firstAttr) {
        out.push_back(',');
      }
      firstAttr = false;
      out += JsonEscape(ToUtf8(attrName)) + "," + JsonEscape(ToUtf8(attrVal));
    }
    out += "]";
    if (HTMLIFrameElement* iframe = HTMLIFrameElement::FromNode(el)) {
      if (BrowsingContext* childBC = iframe->GetExtantBrowsingContext()) {
        out += ",\"frameId\":" + JsonEscape(FrameIdOf(childBC));
        if (aPierce) {
          if (nsIDocShell* childDS = childBC->GetDocShell()) {
            if (Document* childDoc = childDS->GetDocument()) {
              out += ",\"contentDocument\":" +
                     SerializeDomNode(aSession, childDoc,
                                      aDepth < 0 ? -1 : std::max(0, aDepth - 1),
                                      aPierce);
            }
          }
        }
      }
    }
    if (ShadowRoot* sr = el->GetShadowRoot()) {
      out += ",\"shadowRoots\":[" +
             SerializeDomNode(aSession, sr,
                              aDepth < 0 ? -1 : std::max(0, aDepth - 1),
                              aPierce) +
             "]";
    }
  }
  uint32_t childCount = aNode->GetChildCount();
  out += ",\"childNodeCount\":" + std::to_string(childCount);
  if (aDepth != 0 && childCount > 0) {
    out += ",\"children\":[";
    bool first = true;
    for (nsIContent* child = aNode->GetFirstChild(); child;
         child = child->GetNextSibling()) {
      if (!first) {
        out.push_back(',');
      }
      first = false;
      out += SerializeDomNode(aSession, child, aDepth < 0 ? -1 : aDepth - 1,
                              aPierce);
    }
    out += "]";
  }
  out += "}";
  return out;
}

nsINode* UnwrapNodeFromObjectId(ContentCdpSession* aSession,
                                const std::string& aObjectId) {
  if (!aSession || !aSession->v8Session || aObjectId.empty()) {
    return nullptr;
  }
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  JSContext* cx = vge::jsapi::CurrentContext();
  if (!isolate || !cx) {
    return nullptr;
  }
  v8::HandleScope scope(isolate);
  std::unique_ptr<v8_inspector::StringBuffer> err;
  v8::Local<v8::Value> val;
  v8::Local<v8::Context> ctx;
  if (!aSession->v8Session->unwrapObject(&err, Utf8ToView(aObjectId), &val,
                                         &ctx, nullptr) ||
      val.IsEmpty() || !val->IsObject()) {
    return nullptr;
  }
  v8::Context::Scope ctxScope(ctx);
  JSObject* obj = vge::jsapi::ExistingObjectFromV8(cx, val.As<v8::Object>());
  if (!obj) {
    return nullptr;
  }
  RefPtr<nsINode> node;
  if (NS_SUCCEEDED(UNWRAP_OBJECT(Node, obj, node))) {
    return node.get();
  }
  return nullptr;
}

nsINode* ResolveTargetNode(ContentCdpSession* aSession,
                           const JsonVal* aParams) {
  if (!aParams) {
    return nullptr;
  }
  std::string objectId = aParams->GetString("objectId");
  if (!objectId.empty()) {
    return UnwrapNodeFromObjectId(aSession, objectId);
  }
  int nodeId = static_cast<int>(aParams->GetInt("nodeId", 0));
  if (nodeId == 0) {
    nodeId = static_cast<int>(aParams->GetInt("backendNodeId", 0));
  }
  return aSession->NodeForId(nodeId);
}

std::string ResolveNodeToRemoteObjectJson(ContentCdpSession* aSession,
                                          nsINode* aNode,
                                          const std::string& aObjectGroup,
                                          int aExecutionContextId) {
  auto& h = Host();
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  JSContext* cx = vge::jsapi::CurrentContext();
  if (!aSession || !aSession->v8Session || !aNode || !isolate || !cx) {
    return "{\"type\":\"undefined\"}";
  }
  v8::HandleScope scope(isolate);
  v8::Local<v8::Context> targetCtx;
  if (aExecutionContextId > 0 && h.inspector) {
    (void)h.inspector->contextById(aExecutionContextId).ToLocal(&targetCtx);
  }
  Document* doc = aNode->OwnerDoc();
  nsPIDOMWindowInner* inner = doc ? doc->GetInnerWindow() : nullptr;
  JSObject* global = inner ? nsGlobalWindowInner::Cast(inner)->GetGlobalJSObject() : nullptr;
  JS::Realm* mainRealm = global ? JS::GetObjectRealmOrNull(global) : nullptr;
  if (targetCtx.IsEmpty() && mainRealm && !mainRealm->context.IsEmpty()) {
    targetCtx = mainRealm->context.Get(isolate);
  }
  if (targetCtx.IsEmpty() || !mainRealm) {
    return "{\"type\":\"undefined\"}";
  }
  int execId = v8_inspector::V8ContextInfo::executionContextId(targetCtx);
  v8::Context::Scope ctxScope(targetCtx);
  vge::jsapi::DirectRealmScope realmScope(cx, mainRealm);
  JS::Rooted<JS::Value> jsVal(cx);
  if (!ToJSValue(cx, aNode, &jsVal)) {
    JS_ClearPendingException(cx);
    return "{\"type\":\"undefined\"}";
  }
  v8::Local<v8::Value> v8Val = vge::jsapi::ToV8(cx, jsVal);
  v8::Local<v8::String> tmpKey =
      v8::String::NewFromUtf8Literal(isolate, "__vgeCdpResolveNode");
  (void)targetCtx->Global()->Set(targetCtx, tmpKey, v8Val);

  int synthId = --h.nextInternalCallId;
  aSession->internalCaptureId = synthId;
  aSession->internalCaptureMsg.clear();
  std::string cmd = "{\"id\":" + std::to_string(synthId) +
                    ",\"method\":\"Runtime.evaluate\",\"params\":{\"expression\":"
                    "\"globalThis.__vgeCdpResolveNode\",\"contextId\":" +
                    std::to_string(execId);
  if (!aObjectGroup.empty()) {
    cmd += ",\"objectGroup\":" + JsonEscape(aObjectGroup);
  }
  cmd += "}}";
  aSession->v8Session->dispatchProtocolMessage(Utf8ToView(cmd));
  aSession->internalCaptureId = 0;
  (void)targetCtx->Global()->Delete(targetCtx, tmpKey);

  std::string raw = std::move(aSession->internalCaptureMsg);
  const std::string needle = "\"result\":{";
  size_t p = raw.find(needle);
  if (p == std::string::npos) {
    return "{\"type\":\"undefined\"}";
  }
  size_t innerPos = raw.find("\"result\":{", p + needle.size());
  if (innerPos == std::string::npos) {
    return "{\"type\":\"undefined\"}";
  }
  size_t start = innerPos + 9;
  int depth = 0;
  bool inStr = false;
  for (size_t i = start; i < raw.size(); ++i) {
    char c = raw[i];
    if (inStr) {
      if (c == '\\') {
        ++i;
      } else if (c == '"') {
        inStr = false;
      }
      continue;
    }
    if (c == '"') {
      inStr = true;
    } else if (c == '{') {
      ++depth;
    } else if (c == '}') {
      if (--depth == 0) {
        return raw.substr(start, i - start + 1);
      }
    }
  }
  return "{\"type\":\"undefined\"}";
}

bool GetNodeRectCSS(nsINode* aNode, double& aX, double& aY, double& aW,
                    double& aH) {
  if (!aNode) {
    return false;
  }
  Document* doc = aNode->OwnerDoc();
  if (!doc) {
    return false;
  }
  doc->FlushPendingNotifications(FlushType::Layout);
  if (Element* el = Element::FromNode(aNode)) {
    nsIFrame* frame = el->GetPrimaryFrame();
    if (!frame) {
      return false;
    }
    nsRect rect = nsLayoutUtils::GetAllInFlowRectsUnion(
        frame, nsLayoutUtils::GetContainingBlockForClientRect(frame),
        nsLayoutUtils::GetAllInFlowRectsFlag::AccountForTransforms);
    aX = nsPresContext::AppUnitsToDoubleCSSPixels(rect.x);
    aY = nsPresContext::AppUnitsToDoubleCSSPixels(rect.y);
    aW = nsPresContext::AppUnitsToDoubleCSSPixels(rect.width);
    aH = nsPresContext::AppUnitsToDoubleCSSPixels(rect.height);
    return true;
  }
  if (aNode->IsText()) {
    ErrorResult rv;
    RefPtr<mozilla::dom::Range> range =
        mozilla::dom::Range::Create(aNode, 0, aNode, aNode->Length(), rv);
    if (!rv.Failed() && range) {
      RefPtr<DOMRect> r = range->GetBoundingClientRect();
      if (r) {
        aX = r->X();
        aY = r->Y();
        aW = r->Width();
        aH = r->Height();
        return true;
      }
    }
  }
  return false;
}

std::string MakeQuadArray(double x, double y, double w, double h) {
  char buf[256];
  snprintf(buf, sizeof(buf), "[%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f,%.3f]", x, y,
           x + w, y, x + w, y + h, x, y + h);
  return std::string(buf);
}

int32_t CdpModifiersToGecko(int64_t aCdpMods) {
  int32_t out = 0;
  if (aCdpMods & 1) out |= nsIDOMWindowUtils::MODIFIER_ALT;
  if (aCdpMods & 2) out |= nsIDOMWindowUtils::MODIFIER_CONTROL;
  if (aCdpMods & 4) out |= nsIDOMWindowUtils::MODIFIER_META;
  if (aCdpMods & 8) out |= nsIDOMWindowUtils::MODIFIER_SHIFT;
  return out;
}

Modifiers CdpModifiersToWidget(int64_t aCdpMods) {
  Modifiers out = MODIFIER_NONE;
  if (aCdpMods & 1) out |= MODIFIER_ALT;
  if (aCdpMods & 2) out |= MODIFIER_CONTROL;
  if (aCdpMods & 4) out |= MODIFIER_META;
  if (aCdpMods & 8) out |= MODIFIER_SHIFT;
  return out;
}

int16_t CdpButtonToGecko(const std::string& aBtn) {
  if (aBtn == "middle") return 1;
  if (aBtn == "right") return 2;
  if (aBtn == "back") return 3;
  if (aBtn == "forward") return 4;
  return 0;
}

void HandleInputMouseEvent(ContentCdpSession* aSession,
                           const JsonVal* aParams) {
  if (!aSession || !aParams) {
    return;
  }
  nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
  Document* doc = ds ? ds->GetDocument() : nullptr;
  PresShell* ps = doc ? doc->GetPresShell() : nullptr;
  nsPresContext* pc = ps ? ps->GetPresContext() : nullptr;
  nsIWidget* widget = pc ? pc->GetRootWidget() : nullptr;
  if (!ps || !pc || !widget) {
    return;
  }
  std::string type = aParams->GetString("type");
  float x = static_cast<float>(aParams->GetNumber("x", 0.0));
  float y = static_cast<float>(aParams->GetNumber("y", 0.0));
  int64_t mods = aParams->GetInt("modifiers", 0);
  int32_t geckoMods = CdpModifiersToGecko(mods);

  if (type == "mouseWheel") {
    double dx = aParams->GetNumber("deltaX", 0.0);
    double dy = aParams->GetNumber("deltaY", 0.0);
    nsPIDOMWindowInner* inner = doc->GetInnerWindow();
    if (inner) {
      nsCOMPtr<nsIDOMWindowUtils> utils = do_GetInterface(inner->GetOuterWindow());
      if (utils) {
        (void)utils->SendWheelEvent(
            x, y, dx, dy, 0.0, 0, geckoMods, 0, 0,
            nsIDOMWindowUtils::WHEEL_EVENT_CAUSED_BY_NO_LINE_OR_PAGE_DELTA_DEVICE,
            nullptr);
      }
    }
    return;
  }

  nsAutoString geckoType;
  if (type == "mousePressed") {
    geckoType.AssignLiteral("mousedown");
  } else if (type == "mouseReleased") {
    geckoType.AssignLiteral("mouseup");
  } else if (type == "mouseMoved") {
    geckoType.AssignLiteral("mousemove");
  } else {
    return;
  }

  LayoutDeviceIntPoint refPoint =
      nsContentUtils::ToWidgetPoint(CSSPoint(x, y), nsPoint(0, 0), pc);
  SynthesizeMouseEventData data;
  data.mButton = CdpButtonToGecko(aParams->GetString("button", "left"));
  if (const JsonVal* btns = aParams->Get("buttons"); btns && btns->IsNumber()) {
    data.mButtons.Construct(static_cast<uint16_t>(btns->num));
  }
  if (const JsonVal* cc = aParams->Get("clickCount"); cc && cc->IsNumber()) {
    data.mClickCount.Construct(static_cast<int32_t>(cc->num));
  }
  data.mModifiers = geckoMods;
  data.mInputSource = MouseEvent_Binding::MOZ_SOURCE_MOUSE;

  SynthesizeMouseEventOptions opts;
  opts.mIgnoreRootScrollFrame = true;
  opts.mIsDOMEventSynthesized = true;
  opts.mIsWidgetEventSynthesized = false;
  opts.mToWindow = true;
  opts.mIsAsyncEnabled = false;

  (void)nsContentUtils::SynthesizeMouseEvent(
      ps, widget, geckoType, refPoint, data, opts,
      Optional<OwningNonNull<VoidFunction>>{});
}

class CdpTextEventListener final : public widget::TextEventDispatcherListener {
 public:
  NS_DECL_ISUPPORTS

  NS_IMETHOD NotifyIME(widget::TextEventDispatcher*,
                       const widget::IMENotification&) override {
    return NS_ERROR_NOT_IMPLEMENTED;
  }

  NS_IMETHOD_(widget::IMENotificationRequests)
  GetIMENotificationRequests() override {
    return widget::IMENotificationRequests();
  }

  NS_IMETHOD_(void) OnRemovedFrom(widget::TextEventDispatcher*) override {}

  NS_IMETHOD_(void)
  WillDispatchKeyboardEvent(widget::TextEventDispatcher*, WidgetKeyboardEvent&,
                            uint32_t, void*) override {}

 private:
  ~CdpTextEventListener() = default;
};

NS_IMPL_ISUPPORTS(CdpTextEventListener, widget::TextEventDispatcherListener,
                  nsISupportsWeakReference)

StaticRefPtr<CdpTextEventListener> sCdpTextEventListener;

struct CdpTextTransaction {
  RefPtr<widget::TextEventDispatcher> disp;
  bool active = false;

  explicit CdpTextTransaction(nsIWidget* aWidget) {
    if (!aWidget) {
      return;
    }
    if (!sCdpTextEventListener) {
      sCdpTextEventListener = new CdpTextEventListener();
    }
    disp = aWidget->GetTextEventDispatcher();
    if (disp && !disp->IsComposing() && !disp->IsDispatchingEvent()) {
      if (NS_SUCCEEDED(
              disp->BeginTestInputTransaction(sCdpTextEventListener, false))) {
        active = true;
      }
    }
  }

  ~CdpTextTransaction() {
    if (active && disp && sCdpTextEventListener) {
      disp->EndInputTransaction(sCdpTextEventListener);
    }
  }
};

void InitCdpKeyEditCommands(widget::TextEventDispatcher* aDisp,
                            WidgetKeyboardEvent& aKeyEvent) {
  if (!XRE_IsContentProcess()) {
    return;
  }
  if (aKeyEvent.IsInputtingText()) {
    aKeyEvent.PreventNativeKeyBindings();
    return;
  }
  Maybe<WritingMode> wm =
      aDisp ? aDisp->MaybeQueryWritingModeAtSelection() : Nothing();
  (void)aKeyEvent.InitEditCommandsFor(NativeKeyBindingsType::SingleLineEditor,
                                      wm);
  (void)aKeyEvent.InitEditCommandsFor(NativeKeyBindingsType::MultiLineEditor,
                                      wm);
  (void)aKeyEvent.InitEditCommandsFor(NativeKeyBindingsType::RichTextEditor,
                                      wm);
}

void HandleInputKeyEvent(ContentCdpSession* aSession, const JsonVal* aParams) {
  if (!aSession || !aParams) {
    return;
  }
  nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
  Document* doc = ds ? ds->GetDocument() : nullptr;
  PresShell* ps = doc ? doc->GetPresShell() : nullptr;
  nsPresContext* pc = ps ? ps->GetPresContext() : nullptr;
  nsIWidget* widget = pc ? pc->GetRootWidget() : nullptr;
  if (!widget) {
    return;
  }
  CdpTextTransaction tx(widget);
  if (!tx.active) {
    return;
  }

  std::string type = aParams->GetString("type");
  std::string text = aParams->GetString("text");
  std::string key = aParams->GetString("key");
  std::string code = aParams->GetString("code");
  uint32_t keyCode = static_cast<uint32_t>(
      aParams->GetInt("windowsVirtualKeyCode", 0));
  uint32_t location = static_cast<uint32_t>(aParams->GetInt("location", 0));
  int64_t mods = aParams->GetInt("modifiers", 0);

  if (type == "char") {
    if (!text.empty()) {
      WidgetKeyboardEvent kp(true, eKeyPress, widget);
      kp.mKeyNameIndex = KEY_NAME_INDEX_USE_STRING;
      kp.mKeyValue = NS_ConvertUTF8toUTF16(text.data(), text.size());
      kp.mModifiers = CdpModifiersToWidget(mods);
      kp.mIsSynthesizedByTIP = true;
      kp.mFlags.mIsSynthesizedForTests = true;
      kp.PreventNativeKeyBindings();
      nsEventStatus status = nsEventStatus_eIgnore;
      (void)tx.disp->MaybeDispatchKeypressEvents(kp, status);
    }
    return;
  }

  bool isDown = (type == "keyDown" || type == "rawKeyDown");
  bool isUp = (type == "keyUp");
  if (!isDown && !isUp) {
    return;
  }

  WidgetKeyboardEvent keyEvent(true, isDown ? eKeyDown : eKeyUp, widget);
  nsString keyU16 = NS_ConvertUTF8toUTF16(key.data(), key.size());
  nsString codeU16 = NS_ConvertUTF8toUTF16(code.data(), code.size());
  if (keyU16.IsEmpty() && !text.empty()) {
    keyU16 = NS_ConvertUTF8toUTF16(text.data(), text.size());
  }
  keyEvent.mKeyNameIndex = WidgetKeyboardEvent::GetKeyNameIndex(keyU16);
  if (keyEvent.mKeyNameIndex == KEY_NAME_INDEX_USE_STRING) {
    keyEvent.mKeyValue = keyU16;
  }
  keyEvent.mCodeNameIndex = WidgetKeyboardEvent::GetCodeNameIndex(codeU16);
  if (keyEvent.mCodeNameIndex == CODE_NAME_INDEX_UNKNOWN && !codeU16.IsEmpty()) {
    keyEvent.mCodeValue = codeU16;
  }
  keyEvent.mKeyCode = keyCode;
  keyEvent.mLocation = location;
  if (!keyEvent.mLocation) {
    keyEvent.mLocation =
        WidgetKeyboardEvent::ComputeLocationFromCodeValue(keyEvent.mCodeNameIndex);
  }
  if (!keyEvent.mKeyCode &&
      keyEvent.mKeyNameIndex > KEY_NAME_INDEX_Unidentified &&
      keyEvent.mKeyNameIndex < KEY_NAME_INDEX_USE_STRING) {
    keyEvent.mKeyCode =
        WidgetKeyboardEvent::ComputeKeyCodeFromKeyNameIndex(keyEvent.mKeyNameIndex);
  }
  keyEvent.mModifiers = CdpModifiersToWidget(mods);
  keyEvent.mIsSynthesizedByTIP = true;
  keyEvent.mFlags.mIsSynthesizedForTests = true;

  nsEventStatus status = nsEventStatus_eIgnore;
  if (isDown) {
    InitCdpKeyEditCommands(tx.disp, keyEvent);
    (void)tx.disp->DispatchKeyboardEvent(eKeyDown, keyEvent, status);
    if (type == "keyDown" && status != nsEventStatus_eConsumeNoDefault) {
      if (!text.empty() && keyEvent.mKeyNameIndex != KEY_NAME_INDEX_USE_STRING) {
        WidgetKeyboardEvent kp(true, eKeyPress, widget);
        kp.mKeyNameIndex = KEY_NAME_INDEX_USE_STRING;
        kp.mKeyValue = NS_ConvertUTF8toUTF16(text.data(), text.size());
        kp.mModifiers = keyEvent.mModifiers;
        kp.mIsSynthesizedByTIP = true;
        kp.mFlags.mIsSynthesizedForTests = true;
        kp.PreventNativeKeyBindings();
        (void)tx.disp->MaybeDispatchKeypressEvents(kp, status);
      } else {
        (void)tx.disp->MaybeDispatchKeypressEvents(keyEvent, status);
      }
    }
  } else {
    keyEvent.PreventNativeKeyBindings();
    (void)tx.disp->DispatchKeyboardEvent(eKeyUp, keyEvent, status);
  }
}

void HandleInputInsertText(ContentCdpSession* aSession,
                           const JsonVal* aParams) {
  if (!aSession || !aParams) {
    return;
  }
  std::string text = aParams->GetString("text");
  if (text.empty()) {
    return;
  }
  nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
  Document* doc = ds ? ds->GetDocument() : nullptr;
  PresShell* ps = doc ? doc->GetPresShell() : nullptr;
  nsPresContext* pc = ps ? ps->GetPresContext() : nullptr;
  nsIWidget* widget = pc ? pc->GetRootWidget() : nullptr;
  if (!widget) {
    return;
  }
  CdpTextTransaction tx(widget);
  if (!tx.active) {
    return;
  }
  nsString u16 = NS_ConvertUTF8toUTF16(text.data(), text.size());
  auto res = tx.disp->DispatchInsertTextCommandEvent(u16);
  if (res.isErr() || !res.unwrap()) {
    WidgetKeyboardEvent kp(true, eKeyPress, widget);
    kp.mKeyNameIndex = KEY_NAME_INDEX_USE_STRING;
    kp.mKeyValue = u16;
    kp.mIsSynthesizedByTIP = true;
    kp.mFlags.mIsSynthesizedForTests = true;
    kp.PreventNativeKeyBindings();
    nsEventStatus status = nsEventStatus_eIgnore;
    (void)tx.disp->MaybeDispatchKeypressEvents(kp, status);
  }
}

void DispatchContentCommand(ContentCdpSession* aSession,
                            const std::string& aRawJson) {
  if (!aSession) {
    return;
  }
  JsonVal root;
  JsonParser parser(aRawJson);
  if (!parser.Parse(root) || !root.IsObject()) {
    return;
  }
  int64_t id = root.GetInt("id", 0);
  std::string method = root.GetString("method");
  const JsonVal* params = root.Get("params");

  if (method == "MB.bindTarget") {
    if (params) {
      std::string tid = params->GetString("targetId");
      if (!tid.empty()) {
        aSession->mainFrameId = tid;
      }
    }
    return;
  }

  if (aSession->v8Session &&
      v8_inspector::V8InspectorSession::canDispatchMethod(Utf8ToView(method))) {
    if (method == "Runtime.enable") {
      aSession->runtimeEnabled = true;
      RegisterSubtreeContexts(aSession, aSession->TopBrowsingContext());
    }
    v8::Isolate* isolate = vge::jsapi::MainIsolate();
    nsGlobalWindowInner* mainWin = nullptr;
    if (nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell()) {
      if (Document* doc = ds->GetDocument()) {
        if (nsPIDOMWindowInner* inner = doc->GetInnerWindow()) {
          nsGlobalWindowInner* gw = nsGlobalWindowInner::Cast(inner);
          if (gw && gw->GetGlobalJSObject()) {
            mainWin = gw;
          }
        }
      }
    }
    mozilla::Maybe<AutoEntryScript> aes;
    mozilla::Maybe<AutoJSAPI> jsapi;
    if (mainWin) {
      aes.emplace(mainWin, "vge-cdp-dispatch");
    } else {
      jsapi.emplace();
      jsapi->Init();
    }
    if (isolate) {
      v8::HandleScope scope(isolate);
      aSession->v8Session->dispatchProtocolMessage(Utf8ToView(aRawJson));
    } else {
      aSession->v8Session->dispatchProtocolMessage(Utf8ToView(aRawJson));
    }
    return;
  }

  if (method == "Page.enable") {
    aSession->pageEnabled = true;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Page.disable") {
    aSession->pageEnabled = false;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Page.setLifecycleEventsEnabled") {
    aSession->lifecycleEnabled = params ? params->GetBool("enabled", false) : false;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Page.getFrameTree") {
    BrowsingContext* top = aSession->TopBrowsingContext();
    aSession->SendJson(MakeResponse(
        id, "{\"frameTree\":" + SerializeFrameTree(top, aSession->mainFrameId) +
                "}"));
    return;
  }
  if (method == "Page.getResourceTree") {
    BrowsingContext* top = aSession->TopBrowsingContext();
    aSession->SendJson(MakeResponse(
        id, "{\"frameTree\":" +
                SerializeResourceTree(top, aSession->mainFrameId) + "}"));
    return;
  }
  if (method == "Page.createIsolatedWorld") {
    std::string frameId = params ? params->GetString("frameId") : "";
    std::string worldName = params ? params->GetString("worldName") : "";
    BrowsingContext* targetBC =
        FindFrameBC(aSession->TopBrowsingContext(), frameId, aSession->mainFrameId);
    if (!targetBC) {
      targetBC = aSession->TopBrowsingContext();
    }
    v8::Isolate* isolate = vge::jsapi::MainIsolate();
    int execId = 0;
    if (isolate) {
      v8::HandleScope scope(isolate);
      (void)GetOrCreateIsolatedWorld(aSession, targetBC, worldName, &execId);
    }
    if (execId == 0) {
      aSession->SendJson(MakeError(id, -32000, "Could not create isolated world"));
    } else {
      aSession->SendJson(MakeResponse(
          id, "{\"executionContextId\":" + std::to_string(execId) + "}"));
    }
    return;
  }
  if (method == "Page.addScriptToEvaluateOnNewDocument") {
    std::string src = params ? params->GetString("source") : "";
    std::string world = params ? params->GetString("worldName") : "";
    std::string ident = std::to_string(aSession->nextScriptId++);
    aSession->scriptsOnNewDocument.push_back({ident, src, world});
    aSession->SendJson(
        MakeResponse(id, "{\"identifier\":" + JsonEscape(ident) + "}"));
    return;
  }
  if (method == "Page.removeScriptToEvaluateOnNewDocument") {
    std::string ident = params ? params->GetString("identifier") : "";
    auto& vec = aSession->scriptsOnNewDocument;
    for (auto it = vec.begin(); it != vec.end(); ++it) {
      if (it->identifier == ident) {
        vec.erase(it);
        break;
      }
    }
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Page.getLayoutMetrics") {
    nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
    Document* doc = ds ? ds->GetDocument() : nullptr;
    double vw = 1280, vh = 720, sx = 0, sy = 0, cw = 1280, ch = 720;
    if (doc) {
      doc->FlushPendingNotifications(FlushType::Layout);
      if (nsPIDOMWindowInner* inner = doc->GetInnerWindow()) {
        double w = 0, h = 0;
        if (NS_SUCCEEDED(inner->GetInnerWidth(CallerType::System, &w))) vw = w;
        if (NS_SUCCEEDED(inner->GetInnerHeight(CallerType::System, &h))) vh = h;
        ErrorResult srv;
        nsGlobalWindowInner* gw = nsGlobalWindowInner::Cast(inner);
        sx = gw->GetScrollX(srv);
        srv.SuppressException();
        sy = gw->GetScrollY(srv);
        srv.SuppressException();
      }
      if (Element* root = doc->GetRootElement()) {
        cw = std::max(vw, static_cast<double>(root->ScrollWidth()));
        ch = std::max(vh, static_cast<double>(root->ScrollHeight()));
      }
    }
    char buf[1024];
    snprintf(
        buf, sizeof(buf),
        "{\"layoutViewport\":{\"pageX\":%.2f,\"pageY\":%.2f,\"clientWidth\":%.2f,"
        "\"clientHeight\":%.2f},\"visualViewport\":{\"offsetX\":0,\"offsetY\":0,"
        "\"pageX\":%.2f,\"pageY\":%.2f,\"clientWidth\":%.2f,\"clientHeight\":%.2f,"
        "\"scale\":1,\"zoom\":1},\"contentSize\":{\"x\":0,\"y\":0,\"width\":%.2f,"
        "\"height\":%.2f},\"cssLayoutViewport\":{\"pageX\":%.2f,\"pageY\":%.2f,"
        "\"clientWidth\":%.2f,\"clientHeight\":%.2f},\"cssVisualViewport\":"
        "{\"offsetX\":0,\"offsetY\":0,\"pageX\":%.2f,\"pageY\":%.2f,"
        "\"clientWidth\":%.2f,\"clientHeight\":%.2f,\"scale\":1,\"zoom\":1},"
        "\"cssContentSize\":{\"x\":0,\"y\":0,\"width\":%.2f,\"height\":%.2f}}",
        sx, sy, vw, vh, sx, sy, vw, vh, cw, ch, sx, sy, vw, vh, sx, sy, vw, vh,
        cw, ch);
    aSession->SendJson(MakeResponse(id, buf));
    return;
  }

  if (method == "DOM.enable") {
    aSession->domEnabled = true;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.disable") {
    aSession->domEnabled = false;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.getDocument") {
    nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
    Document* doc = ds ? ds->GetDocument() : nullptr;
    int depth = params ? static_cast<int>(params->GetInt("depth", 1)) : 1;
    bool pierce = params ? params->GetBool("pierce", false) : false;
    if (!doc) {
      aSession->SendJson(MakeError(id, -32000, "No document"));
      return;
    }
    aSession->SendJson(MakeResponse(
        id, "{\"root\":" + SerializeDomNode(aSession, doc, depth, pierce) + "}"));
    return;
  }
  if (method == "DOM.describeNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (!node) {
      aSession->SendJson(MakeError(id, -32000, "Could not find node"));
      return;
    }
    int depth = params ? static_cast<int>(params->GetInt("depth", 0)) : 0;
    bool pierce = params ? params->GetBool("pierce", false) : false;
    aSession->SendJson(MakeResponse(
        id, "{\"node\":" + SerializeDomNode(aSession, node, depth, pierce) + "}"));
    return;
  }
  if (method == "DOM.requestNode") {
    std::string objId = params ? params->GetString("objectId") : "";
    nsINode* node = UnwrapNodeFromObjectId(aSession, objId);
    if (!node) {
      aSession->SendJson(MakeError(id, -32000, "Could not resolve objectId"));
      return;
    }
    int nodeId = aSession->EnsureNodeId(node);
    aSession->SendJson(
        MakeResponse(id, "{\"nodeId\":" + std::to_string(nodeId) + "}"));
    return;
  }
  if (method == "DOM.resolveNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (!node) {
      aSession->SendJson(MakeError(id, -32000, "Could not find node"));
      return;
    }
    std::string group = params ? params->GetString("objectGroup") : "";
    int execCtxId =
        params ? static_cast<int>(params->GetInt("executionContextId", 0)) : 0;
    std::string remoteObj =
        ResolveNodeToRemoteObjectJson(aSession, node, group, execCtxId);
    aSession->SendJson(MakeResponse(id, "{\"object\":" + remoteObj + "}"));
    return;
  }
  if (method == "DOM.getContentQuads") {
    nsINode* node = ResolveTargetNode(aSession, params);
    double x = 0, y = 0, w = 0, h = 0;
    if (!GetNodeRectCSS(node, x, y, w, h)) {
      aSession->SendJson(MakeError(id, -32000, "Node does not have a layout object"));
      return;
    }
    aSession->SendJson(
        MakeResponse(id, "{\"quads\":[" + MakeQuadArray(x, y, w, h) + "]}"));
    return;
  }
  if (method == "DOM.getBoxModel") {
    nsINode* node = ResolveTargetNode(aSession, params);
    double x = 0, y = 0, w = 0, h = 0;
    if (!GetNodeRectCSS(node, x, y, w, h)) {
      aSession->SendJson(MakeError(id, -32000, "Could not compute box model"));
      return;
    }
    std::string q = MakeQuadArray(x, y, w, h);
    std::string res = "{\"model\":{\"content\":" + q + ",\"padding\":" + q +
                      ",\"border\":" + q + ",\"margin\":" + q + ",\"width\":" +
                      std::to_string(static_cast<int>(w)) + ",\"height\":" +
                      std::to_string(static_cast<int>(h)) + "}}";
    aSession->SendJson(MakeResponse(id, res));
    return;
  }
  if (method == "DOM.scrollIntoViewIfNeeded") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (Element* el = Element::FromNodeOrNull(node)) {
      BooleanOrScrollIntoViewOptions sivo;
      sivo.SetAsBoolean() = true;
      el->ScrollIntoView(sivo);
      aSession->SendJson(MakeResponse(id, "{}"));
      return;
    }
    aSession->SendJson(MakeError(id, -32000, "Node is not an Element"));
    return;
  }
  if (method == "DOM.focus") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (Element* el = Element::FromNodeOrNull(node)) {
      ErrorResult rv;
      el->Focus(FocusOptions{}, CallerType::System, rv);
      aSession->SendJson(MakeResponse(id, "{}"));
      return;
    }
    aSession->SendJson(MakeError(id, -32000, "Node is not focusable"));
    return;
  }
  if (method == "DOM.querySelector") {
    nsINode* node = ResolveTargetNode(aSession, params);
    std::string sel = params ? params->GetString("selector") : "";
    if (!node || sel.empty()) {
      aSession->SendJson(MakeResponse(id, "{\"nodeId\":0}"));
      return;
    }
    ErrorResult rv;
    Element* found =
        node->QuerySelector(nsDependentCString(sel.data(), sel.size()), rv);
    int outId = (!rv.Failed() && found) ? aSession->EnsureNodeId(found) : 0;
    aSession->SendJson(
        MakeResponse(id, "{\"nodeId\":" + std::to_string(outId) + "}"));
    return;
  }
  if (method == "DOM.querySelectorAll") {
    nsINode* node = ResolveTargetNode(aSession, params);
    std::string sel = params ? params->GetString("selector") : "";
    if (!node || sel.empty()) {
      aSession->SendJson(MakeResponse(id, "{\"nodeIds\":[]}"));
      return;
    }
    ErrorResult rv;
    RefPtr<mozilla::dom::NodeList> list = node->QuerySelectorAll(
        nsDependentCString(sel.data(), sel.size()), rv);
    std::string out = "{\"nodeIds\":[";
    if (!rv.Failed() && list) {
      uint32_t len = list->Length();
      for (uint32_t i = 0; i < len; ++i) {
        if (i > 0) out.push_back(',');
        out += std::to_string(aSession->EnsureNodeId(list->Item(i)));
      }
    }
    out += "]}";
    aSession->SendJson(MakeResponse(id, out));
    return;
  }
  if (method == "DOM.getOuterHTML") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (Element* el = Element::FromNodeOrNull(node)) {
      OwningTrustedHTMLOrNullIsEmptyString html;
      el->GetOuterHTML(html);
      const nsAString& outStr =
          html.IsNullIsEmptyString() ? html.GetAsNullIsEmptyString() : EmptyString();
      aSession->SendJson(MakeResponse(
          id, "{\"outerHTML\":" + JsonEscape(ToUtf8(outStr)) + "}"));
      return;
    }
    aSession->SendJson(MakeError(id, -32000, "Could not get outerHTML"));
    return;
  }
  if (method == "DOM.getFrameOwner") {
    std::string frameId = params ? params->GetString("frameId") : "";
    BrowsingContext* bc =
        FindFrameBC(aSession->TopBrowsingContext(), frameId, aSession->mainFrameId);
    Element* embedder = bc ? bc->GetEmbedderElement() : nullptr;
    if (!embedder) {
      aSession->SendJson(MakeError(id, -32000, "Frame owner not found"));
      return;
    }
    int nid = aSession->EnsureNodeId(embedder);
    aSession->SendJson(MakeResponse(
        id, "{\"backendNodeId\":" + std::to_string(nid) + ",\"nodeId\":" +
                std::to_string(nid) + "}"));
    return;
  }
  if (method == "DOM.requestChildNodes") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (!node) {
      aSession->SendJson(MakeError(id, -32000, "Could not find node"));
      return;
    }
    int parentId = aSession->EnsureNodeId(node);
    int depth = params ? static_cast<int>(params->GetInt("depth", 1)) : 1;
    if (depth == 0) depth = 1;
    if (depth < 0) depth = 16;
    bool pierce = params ? params->GetBool("pierce", false) : false;
    std::string nodes = "[";
    bool first = true;
    for (nsIContent* child = node->GetFirstChild(); child;
         child = child->GetNextSibling()) {
      if (!first) nodes.push_back(',');
      first = false;
      nodes += SerializeDomNode(aSession, child, depth - 1, pierce);
    }
    nodes += "]";
    aSession->SendJson(
        MakeEvent("DOM.setChildNodes",
                  "{\"parentId\":" + std::to_string(parentId) +
                      ",\"nodes\":" + nodes + "}"));
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.getNodeForLocation") {
    nsCOMPtr<nsIDocShell> ds = aSession->TopDocShell();
    Document* doc = ds ? ds->GetDocument() : nullptr;
    const JsonVal* xv = params ? params->Get("x") : nullptr;
    const JsonVal* yv = params ? params->Get("y") : nullptr;
    double x = (xv && xv->IsNumber()) ? xv->num : 0.0;
    double y = (yv && yv->IsNumber()) ? yv->num : 0.0;
    Element* hit = doc ? doc->ElementFromPoint(static_cast<float>(x),
                                               static_cast<float>(y))
                       : nullptr;
    if (!hit) {
      aSession->SendJson(MakeError(id, -32000, "No node found at given location"));
      return;
    }
    int nid = aSession->EnsureNodeId(hit);
    aSession->SendJson(MakeResponse(
        id, "{\"backendNodeId\":" + std::to_string(nid) + ",\"frameId\":" +
                JsonEscape(aSession->mainFrameId) + ",\"nodeId\":" +
                std::to_string(nid) + "}"));
    return;
  }
  if (method == "DOM.pushNodesByBackendIdsToFrontend") {
    std::string out = "{\"nodeIds\":[";
    const JsonVal* arr = params ? params->Get("backendNodeIds") : nullptr;
    if (arr && arr->IsArray()) {
      bool first = true;
      for (const auto& item : arr->arr) {
        if (!first) out.push_back(',');
        first = false;
        out += std::to_string(static_cast<int>(item.num));
      }
    }
    out += "]}";
    aSession->SendJson(MakeResponse(id, out));
    return;
  }
  if (method == "DOM.setAttributeValue") {
    nsINode* node = ResolveTargetNode(aSession, params);
    Element* el = Element::FromNodeOrNull(node);
    if (!el) {
      aSession->SendJson(MakeError(id, -32000, "Node is not an Element"));
      return;
    }
    std::string name = params ? params->GetString("name") : "";
    std::string val = params ? params->GetString("value") : "";
    ErrorResult rv;
    el->SetAttribute(NS_ConvertUTF8toUTF16(name.data(), name.size()),
                     NS_ConvertUTF8toUTF16(val.data(), val.size()), rv);
    if (rv.Failed()) {
      rv.SuppressException();
      aSession->SendJson(MakeError(id, -32000, "Could not set attribute"));
      return;
    }
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.removeAttribute") {
    nsINode* node = ResolveTargetNode(aSession, params);
    Element* el = Element::FromNodeOrNull(node);
    if (!el) {
      aSession->SendJson(MakeError(id, -32000, "Node is not an Element"));
      return;
    }
    std::string name = params ? params->GetString("name") : "";
    ErrorResult rv;
    el->RemoveAttribute(NS_ConvertUTF8toUTF16(name.data(), name.size()), rv);
    rv.SuppressException();
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.removeNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (node && node->GetParentNode()) {
      ErrorResult rv;
      node->GetParentNode()->RemoveChild(*node, rv);
      rv.SuppressException();
    }
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.setNodeValue") {
    nsINode* node = ResolveTargetNode(aSession, params);
    if (node) {
      std::string val = params ? params->GetString("value") : "";
      node->SetNodeValue(NS_ConvertUTF8toUTF16(val.data(), val.size()),
                         IgnoreErrors());
    }
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "DOM.collectClassNamesFromSubtree") {
    aSession->SendJson(MakeResponse(id, "{\"classNames\":[]}"));
    return;
  }

  if (method == "CSS.enable") {
    aSession->cssEnabled = true;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "CSS.disable") {
    aSession->cssEnabled = false;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "CSS.getInlineStylesForNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    nsStyledElement* styled = nsStyledElement::FromNodeOrNull(node);
    nsICSSDeclaration* decl = styled ? styled->Style() : nullptr;
    aSession->SendJson(MakeResponse(
        id, "{\"inlineStyle\":" + SerializeCssDecl(decl, "") + "}"));
    return;
  }
  if (method == "CSS.getMatchedStylesForNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    Element* el = Element::FromNodeOrNull(node);
    if (!el) {
      aSession->SendJson(MakeError(id, -32000, "Node is not an Element"));
      return;
    }
    nsStyledElement* styled = nsStyledElement::FromNodeOrNull(node);
    nsICSSDeclaration* inlineDecl = styled ? styled->Style() : nullptr;
    std::string out =
        "{\"inlineStyle\":" + SerializeCssDecl(inlineDecl, "") +
        ",\"matchedCSSRules\":[";
    Document* doc = el->OwnerDoc();
    bool firstRule = true;
    if (doc) {
      size_t sheetCount = doc->SheetCount();
      for (size_t si = 0; si < sheetCount; ++si) {
        StyleSheet* sheet = doc->SheetAt(si);
        if (!sheet) continue;
        ServoCSSRuleList* rules = sheet->GetCssRulesInternal();
        if (!rules) continue;
        std::string sheetId = "sheet-" + std::to_string(si);
        uint32_t rlen = rules->Length();
        for (uint32_t ri = 0; ri < rlen; ++ri) {
          bool found = false;
          css::Rule* rule = rules->IndexedGetter(ri, found);
          if (!found || !rule || uint16_t(rule->Type()) != 1) continue;
          auto* styleRule = static_cast<CSSStyleRule*>(rule);
          nsAutoCString sel;
          styleRule->GetSelectorText(sel);
          if (sel.IsEmpty()) continue;
          ErrorResult mrv;
          bool matched = el->Matches(sel, mrv);
          if (mrv.Failed()) {
            mrv.SuppressException();
            continue;
          }
          if (!matched) continue;
          std::string selStr(sel.BeginReading(), sel.Length());
          if (!firstRule) out.push_back(',');
          firstRule = false;
          out += "{\"rule\":{\"styleSheetId\":" + JsonEscape(sheetId) +
                 ",\"selectorList\":{\"selectors\":[{\"text\":" +
                 JsonEscape(selStr) + "}],\"text\":" + JsonEscape(selStr) +
                 "},\"origin\":\"regular\",\"style\":" +
                 SerializeCssDecl(styleRule->Style(), sheetId) +
                 "},\"matchingSelectors\":[0]}";
        }
      }
    }
    out += "],\"pseudoElements\":[],\"inherited\":[],"
           "\"inheritedPseudoElements\":[],\"cssKeyframesRules\":[]}";
    aSession->SendJson(MakeResponse(id, out));
    return;
  }
  if (method == "CSS.takeComputedStyleUpdates") {
    aSession->SendJson(MakeResponse(id, "{\"nodeIds\":[]}"));
    return;
  }
  if (method == "CSS.getMediaQueries") {
    aSession->SendJson(MakeResponse(id, "{\"medias\":[]}"));
    return;
  }
  if (method == "CSS.getPlatformFontsForNode") {
    aSession->SendJson(MakeResponse(id, "{\"fonts\":[]}"));
    return;
  }
  if (method == "CSS.getBackgroundColors") {
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "CSS.getComputedStyleForNode") {
    nsINode* node = ResolveTargetNode(aSession, params);
    Element* el = Element::FromNodeOrNull(node);
    if (!el) {
      aSession->SendJson(MakeError(id, -32000, "Node is not an Element"));
      return;
    }
    ErrorResult crv;
    RefPtr<nsComputedDOMStyle> style = NS_NewComputedDOMStyle(
        el, u""_ns, el->OwnerDoc(), nsComputedDOMStyle::StyleType::All, crv);
    crv.SuppressException();
    std::string out = "{\"computedStyle\":[";
    if (style) {
      uint32_t len = style->Length();
      bool first = true;
      for (uint32_t i = 0; i < len; ++i) {
        nsAutoCString propName, propVal;
        style->Item(i, propName);
        if (propName.IsEmpty()) continue;
        (void)style->GetPropertyValue(propName, propVal);
        if (!first) out.push_back(',');
        first = false;
        out += "{\"name\":" +
               JsonEscape(std::string(propName.BeginReading(), propName.Length())) +
               ",\"value\":" +
               JsonEscape(std::string(propVal.BeginReading(), propVal.Length())) +
               "}";
      }
    }
    out += "]}";
    aSession->SendJson(MakeResponse(id, out));
    return;
  }

  if (method == "Input.dispatchMouseEvent") {
    HandleInputMouseEvent(aSession, params);
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Input.dispatchKeyEvent") {
    HandleInputKeyEvent(aSession, params);
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Input.insertText") {
    HandleInputInsertText(aSession, params);
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }

  if (method == "Log.enable") {
    aSession->logEnabled = true;
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Log.disable" || method == "Log.clear" ||
      method == "Log.startViolationsReport" ||
      method == "Log.stopViolationsReport" ||
      method == "Security.enable" || method == "Security.disable" ||
      method == "Security.setIgnoreCertificateErrors" ||
      method == "Overlay.enable" || method == "Overlay.disable" ||
      method == "Overlay.setShowViewportSizeOnResize" ||
      method == "Overlay.setShowGridOverlays" ||
      method == "Overlay.setShowFlexOverlays" ||
      method == "Overlay.setShowScrollSnapOverlays" ||
      method == "Overlay.setShowContainerQueryOverlays" ||
      method == "Overlay.setShowIsolatedElements" ||
      method == "Overlay.setShowHinge" ||
      method == "Overlay.setShowWindowControlsOverlay" ||
      method == "Overlay.setShowAdHighlights" ||
      method == "Overlay.setShowPaintRects" ||
      method == "Overlay.setShowLayoutShiftRegions" ||
      method == "Overlay.setShowFPSCounter" ||
      method == "Overlay.setShowScrollBottleneckRects" ||
      method == "Overlay.setShowHitTestBorders" ||
      method == "Overlay.setShowWebVitals" ||
      method == "Overlay.setPausedInDebuggerMessage" ||
      method == "Overlay.hideHighlight" ||
      method == "Overlay.highlightNode" ||
      method == "Overlay.highlightQuad" ||
      method == "Overlay.highlightRect" ||
      method == "Overlay.setInspectMode" ||
      method == "Emulation.setFocusEmulationEnabled" ||
      method == "Emulation.setEmulatedMedia" ||
      method == "Emulation.setEmulatedVisionDeficiency" ||
      method == "Emulation.setTimezoneOverride" ||
      method == "Emulation.setLocaleOverride" ||
      method == "Emulation.setUserAgentOverride" ||
      method == "Emulation.setTouchEmulationEnabled" ||
      method == "Emulation.setScriptExecutionDisabled" ||
      method == "Emulation.setDefaultBackgroundColorOverride" ||
      method == "Emulation.setAutoDarkModeOverride" ||
      method == "Emulation.setDeviceMetricsOverride" ||
      method == "Emulation.clearDeviceMetricsOverride" ||
      method == "Page.setBypassCSP" ||
      method == "Page.setInterceptFileChooserDialog" ||
      method == "Page.setFontSizes" ||
      method == "Page.handleJavaScriptDialog" ||
      method == "Page.bringToFront" ||
      method == "Page.startScreencast" ||
      method == "Page.stopScreencast" ||
      method == "Page.setAdBlockingEnabled" ||
      method == "Page.getManifestIcons" ||
      method == "Page.getAppId" ||
      method == "Autofill.enable" || method == "Autofill.disable" ||
      method == "Inspector.enable" || method == "Inspector.disable" ||
      method == "ServiceWorker.enable" || method == "ServiceWorker.disable" ||
      method == "DOMDebugger.setBreakOnCSPViolation" ||
      method == "DOM.markUndoableState" || method == "DOM.undo" ||
      method == "DOM.redo" || method == "DOM.hideHighlight" ||
      method == "DOM.highlightNode" ||
      method == "CSS.trackComputedStyleUpdates" ||
      method == "Network.setAttachDebugStack" ||
      method == "Network.clearAcceptedEncodingsOverride" ||
      method == "Target.setRemoteLocations" ||
      method == "Fetch.enable" || method == "Fetch.disable" ||
      method == "Audits.enable" || method == "Performance.enable" ||
      method == "Accessibility.enable") {
    aSession->SendJson(MakeResponse(id, "{}"));
    return;
  }
  if (method == "Page.getInstallabilityErrors") {
    aSession->SendJson(MakeResponse(id, "{\"installabilityErrors\":[]}"));
    return;
  }
  if (method == "Page.getAppManifest") {
    aSession->SendJson(MakeResponse(id, "{\"url\":\"\",\"errors\":[]}"));
    return;
  }
  if (method == "Performance.getMetrics") {
    aSession->SendJson(MakeResponse(id, "{\"metrics\":[]}"));
    return;
  }

  aSession->SendJson(
      MakeError(id, -32601, "Method not implemented: " + method));
}

bool ForwardToContent(CanonicalBrowsingContext* aBC, Element* aBrowser,
                      const nsACString& aJson) {
  if (!aBC || aBC->IsDiscarded()) {
    return false;
  }
  BrowserParent* bp = nullptr;
  if (WindowGlobalParent* wgp = aBC->GetCurrentWindowGlobal()) {
    bp = wgp->GetBrowserParent();
  }
  if (!bp && aBrowser) {
    bp = BrowserParent::GetFrom(aBrowser);
  }
  if (!bp) {
    return false;
  }
  auto empty = MakeRefPtr<mozilla::dom::ipc::StructuredCloneData>();
  empty->CopyExternalData("", 0);
  nsAutoString msg(u"VgeCdpCmd:"_ns);
  msg.Append(NS_ConvertUTF8toUTF16(aJson));
  return bp->SendAsyncMessage(msg, WrapNotNull(empty.get()));
}

}

void VgeCdpOnContextCreated(JSContext* aCx, JS::Realm* aRealm) {
  (void)aCx;
  (void)aRealm;
}

void VgeCdpOnContextDestroyed(JS::Realm* aRealm) {
  auto& h = Host();
  if (!aRealm) {
    return;
  }
  auto rit = h.registeredRealms.find(aRealm);
  if (rit == h.registeredRealms.end()) {
    return;
  }
  const uint64_t topBcId = rit->second.first;
  const uint64_t bcId = rit->second.second;
  h.registeredRealms.erase(rit);
  auto sit = h.sessions.find(topBcId);
  if (sit == h.sessions.end()) {
    return;
  }
  ContentCdpSession* sess = sit->second.get();
  auto cit = sess->mainContexts.find(bcId);
  if (cit != sess->mainContexts.end()) {
    v8::Isolate* isolate = vge::jsapi::MainIsolate();
    if (isolate && !cit->second.IsEmpty() && !aRealm->context.IsEmpty()) {
      v8::HandleScope scope(isolate);
      v8::Local<v8::Context> stored = cit->second.Get(isolate);
      v8::Local<v8::Context> dying = aRealm->context.Get(isolate);
      if (stored == dying) {
        if (h.inspector) {
          h.inspector->contextDestroyed(stored);
        }
        cit->second.Reset();
        sess->mainContexts.erase(cit);
      }
    } else if (cit->second.IsEmpty()) {
      sess->mainContexts.erase(cit);
    }
  }
}

void VgeCdpOnConsoleApiCall(JSContext* aCx, uint64_t aInnerWindowId,
                            const nsAString& aMethod, const JS::Value* aArgs,
                            size_t aArgCount) {
  auto& h = Host();
  if (h.sessions.empty() || aInnerWindowId == 0) {
    return;
  }
  nsGlobalWindowInner* win =
      nsGlobalWindowInner::GetInnerWindowWithId(aInnerWindowId);
  BrowsingContext* bc = win ? win->GetBrowsingContext() : nullptr;
  if (!bc) {
    return;
  }
  auto it = h.sessions.find(bc->Top()->Id());
  if (it == h.sessions.end() || !it->second->runtimeEnabled) {
    return;
  }
  ContentCdpSession* sess = it->second.get();
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  int execCtxId = 1;
  std::string argsJson = "[";
  if (isolate && aCx) {
    v8::HandleScope scope(isolate);
    auto cit = sess->mainContexts.find(bc->Id());
    v8::Local<v8::Context> ctx;
    if (cit != sess->mainContexts.end() && !cit->second.IsEmpty()) {
      ctx = cit->second.Get(isolate);
      execCtxId = v8_inspector::V8ContextInfo::executionContextId(ctx);
    } else {
      ctx = isolate->GetCurrentContext();
    }
    if (!ctx.IsEmpty()) {
      v8::Context::Scope ctxScope(ctx);
      for (size_t i = 0; i < aArgCount; ++i) {
        if (i > 0) {
          argsJson.push_back(',');
        }
        v8::Local<v8::Value> v = vge::jsapi::ToV8(aCx, aArgs[i]);
        if (v.IsEmpty() || v->IsUndefined()) {
          argsJson += "{\"type\":\"undefined\"}";
        } else if (v->IsNull()) {
          argsJson += "{\"type\":\"object\",\"subtype\":\"null\",\"value\":null}";
        } else if (v->IsBoolean()) {
          argsJson += std::string("{\"type\":\"boolean\",\"value\":") +
                      (v->BooleanValue(isolate) ? "true}" : "false}");
        } else if (v->IsNumber()) {
          double d = v->NumberValue(ctx).FromMaybe(0.0);
          if (std::isfinite(d)) {
            char nb[64];
            snprintf(nb, sizeof(nb), "%.17g", d);
            argsJson += std::string("{\"type\":\"number\",\"value\":") + nb +
                        ",\"description\":" + JsonEscape(nb) + "}";
          } else {
            argsJson += "{\"type\":\"number\",\"unserializableValue\":\"NaN\"}";
          }
        } else if (v->IsString()) {
          v8::String::Utf8Value u8(isolate, v);
          std::string s(*u8 ? *u8 : "", u8.length());
          argsJson += "{\"type\":\"string\",\"value\":" + JsonEscape(s) + "}";
        } else {
          v8::TryCatch tc(isolate);
          v8::Local<v8::String> str;
          std::string desc = "[object Object]";
          if (v->ToString(ctx).ToLocal(&str)) {
            v8::String::Utf8Value u8(isolate, str);
            desc.assign(*u8 ? *u8 : "", u8.length());
          }
          argsJson += "{\"type\":\"object\",\"description\":" + JsonEscape(desc) +
                      "}";
        }
      }
    }
  }
  argsJson.push_back(']');
  std::string typeStr = ToUtf8(aMethod);
  if (typeStr == "warn") {
    typeStr = "warning";
  }
  std::string params =
      "{\"type\":" + JsonEscape(typeStr) + ",\"args\":" + argsJson +
      ",\"executionContextId\":" + std::to_string(execCtxId) +
      ",\"timestamp\":" + std::to_string(EpochSeconds() * 1000.0) + "}";
  sess->SendJson(MakeEvent("Runtime.consoleAPICalled", params));
}

void HandleContentCdpCommand(BrowserChild* aChild, const nsAString& aJson) {
  if (!aChild) {
    return;
  }
  ContentCdpSession* sess =
      GetOrCreateContentSession(aChild, nullptr, nullptr, nullptr, "");
  if (!sess) {
    return;
  }
  DispatchContentCommand(sess, ToUtf8(aJson));
}

void VgeCdpOnContentDetach(BrowserChild* aChild) {
  if (!aChild) {
    return;
  }
  auto& h = Host();
  if (h.sessions.empty()) {
    return;
  }
  std::vector<uint64_t> toRemove;
  for (const auto& [topId, sess] : h.sessions) {
    if (sess && sess->browserChild.get() == aChild) {
      toRemove.push_back(topId);
    }
  }
  if (toRemove.empty()) {
    if (BrowsingContext* bc = aChild->GetBrowsingContext()) {
      uint64_t topId = bc->Top()->Id();
      if (h.sessions.count(topId)) {
        toRemove.push_back(topId);
      }
    }
  }
  v8::Isolate* isolate = vge::jsapi::MainIsolate();
  for (uint64_t topId : toRemove) {
    auto it = h.sessions.find(topId);
    if (it == h.sessions.end()) {
      continue;
    }
    ContentCdpSession* sess = it->second.get();
    DestroyIsolatedWorldsForFrame(sess, 0);
    if (isolate && h.inspector) {
      v8::HandleScope scope(isolate);
      for (auto& [bcId, ctxGlobal] : sess->mainContexts) {
        if (!ctxGlobal.IsEmpty()) {
          h.inspector->contextDestroyed(ctxGlobal.Get(isolate));
          ctxGlobal.Reset();
        }
      }
    }
    sess->mainContexts.clear();
    sess->ClearNodes();
    sess->v8Session.reset();
    sess->browserChild = nullptr;
    h.groupToTopBc.erase(sess->groupId);
    for (auto rit = h.registeredRealms.begin(); rit != h.registeredRealms.end();) {
      if (rit->second.first == topId) {
        rit = h.registeredRealms.erase(rit);
      } else {
        ++rit;
      }
    }
    h.sessions.erase(it);
  }
}

void HandleRemoteCdpEvent(BrowsingContext* aBC, const nsAString& aJson) {
  if (!aBC) {
    return;
  }
  uint64_t topId = aBC->Top()->Id();
  auto it = sParentTargets.find(topId);
  if (it == sParentTargets.end()) {
    return;
  }
  ParentCdpTarget& tgt = it->second;
  std::string payload = ToUtf8(aJson);
  if (!tgt.frameTreeDelivered && tgt.pendingFrameTreeId != 0) {
    std::string needle = "\"id\":" + std::to_string(tgt.pendingFrameTreeId);
    if (payload.find(needle) != std::string::npos) {
      tgt.frameTreeDelivered = true;
    }
  }
  SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token, payload);
}

void HandleParentCdpCommand(CanonicalBrowsingContext* aBC, Element* aBrowser,
                            HWND aHost, HWND aReceiver, uint64_t aViewId,
                            const std::string& aToken,
                            const nsACString& aJson) {
  if (!aBC || aBC->IsDiscarded()) {
    return;
  }
  uint64_t topId = aBC->Top()->Id();
  ParentCdpTarget& tgt = sParentTargets[topId];
  tgt.bcId = topId;
  tgt.host = aHost;
  tgt.receiver = aReceiver;
  tgt.viewId = aViewId;
  tgt.token = aToken;

  std::string raw(aJson.BeginReading(), aJson.Length());
  JsonVal root;
  JsonParser parser(raw);
  if (!parser.Parse(root) || !root.IsObject()) {
    return;
  }
  int64_t id = root.GetInt("id", 0);
  std::string method = root.GetString("method");
  const JsonVal* params = root.Get("params");

  if (method == "MB.bindTarget") {
    if (params) {
      std::string tid = params->GetString("targetId");
      if (!tid.empty()) {
        tgt.mainFrameId = tid;
        tgt.bindSentToContent = ForwardToContent(aBC, aBrowser, aJson);
      }
    }
    return;
  }

  if (method == "Page.enable") {
    tgt.pageEnabled = true;
  } else if (method == "Page.disable") {
    tgt.pageEnabled = false;
  } else if (method == "Page.getFrameTree") {
    if (!tgt.frameTreeDelivered) {
      tgt.pendingFrameTreeId = id;
    }
  } else if (method == "Page.setLifecycleEventsEnabled") {
    tgt.lifecycleEnabled = params ? params->GetBool("enabled", false) : false;
  } else if (method == "Page.navigate") {
    std::string url = params ? params->GetString("url") : "";
    nsCOMPtr<nsIURI> uri;
    if (url.empty() ||
        NS_FAILED(NS_NewURI(getter_AddRefs(uri),
                            nsDependentCString(url.data(), url.size()))) ||
        !uri) {
      SendCdpToHost(aHost, aReceiver, aViewId, aToken,
                    MakeResponse(id, "{\"frameId\":" +
                                         JsonEscape(FrameIdOfId(topId, tgt.mainFrameId)) +
                                         ",\"errorText\":\"net::ERR_INVALID_URL\"}"));
      return;
    }
    LoadURIOptions opts;
    if (uri->SchemeIs("http") || uri->SchemeIs("https")) {
      opts.mTriggeringPrincipal =
          NullPrincipal::CreateWithoutOriginAttributes();
    } else {
      opts.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
    }
    tgt.currentLoaderId = "loader-" + std::to_string(++tgt.loaderSeq);
    tgt.pendingNavigateLoader = true;
    tgt.hasNavigatedByCdp = true;
    aBC->LoadURI(uri, opts, IgnoreErrors());
    SendCdpToHost(aHost, aReceiver, aViewId, aToken,
                  MakeResponse(id, "{\"frameId\":" +
                                       JsonEscape(FrameIdOfId(topId, tgt.mainFrameId)) +
                                       ",\"loaderId\":" +
                                       JsonEscape(tgt.currentLoaderId) + "}"));
    return;
  } else if (method == "Page.reload") {
    bool ignoreCache = params ? params->GetBool("ignoreCache", false) : false;
    aBC->Reload(ignoreCache ? nsIWebNavigation::LOAD_FLAGS_BYPASS_CACHE
                            : nsIWebNavigation::LOAD_FLAGS_NONE);
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Page.stopLoading") {
    aBC->Stop(nsIWebNavigation::STOP_ALL);
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Page.getNavigationHistory") {
    int32_t curIdx = 0;
    int32_t count = 0;
    std::string entries = "[";
    if (nsISHistory* sh = aBC->GetSessionHistory()) {
      sh->GetIndex(&curIdx);
      sh->GetCount(&count);
      for (int32_t i = 0; i < count; ++i) {
        nsCOMPtr<nsISHEntry> entry;
        sh->GetEntryAtIndex(i, getter_AddRefs(entry));
        nsAutoCString spec;
        nsAutoString title;
        if (entry) {
          if (nsCOMPtr<nsIURI> u = entry->GetURI()) {
            u->GetSpec(spec);
          }
          entry->GetTitle(title);
        }
        if (i > 0) entries.push_back(',');
        std::string urlStr(spec.BeginReading(), spec.Length());
        entries += "{\"id\":" + std::to_string(i) + ",\"url\":" +
                   JsonEscape(urlStr) + ",\"userTypedURL\":" +
                   JsonEscape(urlStr) + ",\"title\":" +
                   JsonEscape(ToUtf8(title)) + ",\"transitionType\":\"typed\"}";
      }
    }
    entries += "]";
    SendCdpToHost(aHost, aReceiver, aViewId, aToken,
                  MakeResponse(id, "{\"currentIndex\":" +
                                       std::to_string(curIdx) + ",\"entries\":" +
                                       entries + "}"));
    return;
  } else if (method == "Page.navigateToHistoryEntry") {
    int32_t entryId =
        params ? static_cast<int32_t>(params->GetInt("entryId", 0)) : 0;
    aBC->GoToIndex(entryId, Optional<int32_t>(), false);
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Network.enable") {
    tgt.networkEnabled = true;
    EnsureParentNetworkObserver();
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Network.disable") {
    tgt.networkEnabled = false;
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Network.setExtraHTTPHeaders") {
    tgt.extraHeaders.clear();
    if (params) {
      if (const JsonVal* h = params->Get("headers"); h && h->IsObject()) {
        for (const auto& kv : h->obj) {
          if (kv.second.IsString()) {
            tgt.extraHeaders[kv.first] = kv.second.str;
          }
        }
      }
    }
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Network.setCacheDisabled" ||
             method == "Network.setUserAgentOverride" ||
             method == "Network.setBypassServiceWorker") {
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Storage.getCookies" || method == "Network.getCookies" ||
             method == "Network.getAllCookies") {
    const JsonVal* urls = params ? params->Get("urls") : nullptr;
    SendCdpToHost(aHost, aReceiver, aViewId, aToken,
                  MakeResponse(id, SerializeCookiesJson(urls)));
    return;
  } else if (method == "Storage.setCookies" || method == "Network.setCookies") {
    if (params) {
      if (const JsonVal* arr = params->Get("cookies"); arr && arr->IsArray()) {
        for (const JsonVal& c : arr->arr) {
          if (c.IsObject()) {
            (void)AddOneCookie(c);
          }
        }
      }
    }
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  } else if (method == "Network.setCookie") {
    bool ok = params && params->IsObject() && AddOneCookie(*params);
    SendCdpToHost(
        aHost, aReceiver, aViewId, aToken,
        MakeResponse(id, ok ? "{\"success\":true}" : "{\"success\":false}"));
    return;
  } else if (method == "Storage.clearCookies" ||
             method == "Network.clearBrowserCookies") {
    if (nsCOMPtr<nsICookieManager> mgr =
            do_GetService("@mozilla.org/cookiemanager;1")) {
      (void)mgr->RemoveAll();
    }
    SendCdpToHost(aHost, aReceiver, aViewId, aToken, MakeResponse(id, "{}"));
    return;
  }

  if (!tgt.bindSentToContent && !tgt.mainFrameId.empty()) {
    std::string bindJson =
        "{\"id\":0,\"method\":\"MB.bindTarget\",\"params\":{\"targetId\":" +
        JsonEscape(tgt.mainFrameId) + "}}";
    if (ForwardToContent(aBC, aBrowser,
                         nsDependentCString(bindJson.data(), bindJson.size()))) {
      tgt.bindSentToContent = true;
    }
  }
  if (!ForwardToContent(aBC, aBrowser, aJson)) {
    SendCdpToHost(aHost, aReceiver, aViewId, aToken,
                  MakeError(id, -32000, "Content target not ready"));
  }
}

void HandleLocalCdpCommand(nsIDocShell* aDocShell, HWND aHost, HWND aReceiver,
                           const std::string& aToken,
                           const nsACString& aJson) {
  if (!aDocShell) {
    return;
  }
  std::string raw(aJson.BeginReading(), aJson.Length());
  JsonVal root;
  JsonParser parser(raw);
  if (parser.Parse(root) && root.IsObject()) {
    int64_t id = root.GetInt("id", 0);
    std::string method = root.GetString("method");
    const JsonVal* params = root.Get("params");
    if (method == "Page.navigate") {
      std::string url = params ? params->GetString("url") : "";
      nsCOMPtr<nsIWebNavigation> nav = do_QueryInterface(aDocShell);
      nsCOMPtr<nsIURI> uri;
      if (nav && !url.empty() &&
          NS_SUCCEEDED(NS_NewURI(getter_AddRefs(uri),
                                 nsDependentCString(url.data(), url.size())))) {
        LoadURIOptions opts;
        opts.mTriggeringPrincipal = nsContentUtils::GetSystemPrincipal();
        nav->LoadURI(uri, opts);
        SendCdpToHost(
            aHost, aReceiver, 0, aToken,
            MakeResponse(id, "{\"frameId\":" +
                                 JsonEscape(FrameIdOf(aDocShell->GetBrowsingContext())) +
                                 ",\"loaderId\":\"loader-1\"}"));
        return;
      }
    } else if (method == "Page.reload") {
      if (nsCOMPtr<nsIWebNavigation> nav = do_QueryInterface(aDocShell)) {
        nav->Reload(nsIWebNavigation::LOAD_FLAGS_NONE);
      }
      SendCdpToHost(aHost, aReceiver, 0, aToken, MakeResponse(id, "{}"));
      return;
    } else if (method == "Storage.getCookies" || method == "Network.getCookies" ||
               method == "Network.getAllCookies") {
      SendCdpToHost(
          aHost, aReceiver, 0, aToken,
          MakeResponse(id, SerializeCookiesJson(params ? params->Get("urls")
                                                       : nullptr)));
      return;
    } else if (method == "Network.enable" || method == "Network.disable") {
      SendCdpToHost(aHost, aReceiver, 0, aToken, MakeResponse(id, "{}"));
      return;
    }
  }
  ContentCdpSession* sess = GetOrCreateContentSession(
      nullptr, aDocShell, aHost, aReceiver, aToken);
  if (sess) {
    DispatchContentCommand(sess, raw);
  }
}

void VgeCdpOnParentDetach(CanonicalBrowsingContext* aBC) {
  if (!aBC) {
    return;
  }
  sParentTargets.erase(aBC->Top()->Id());
}

void VgeCdpNotifyWebProgress(CanonicalBrowsingContext* aBC,
                             uint32_t aStateFlags, const nsACString& aUrl,
                             nsresult aStatus) {
  if (!aBC) {
    return;
  }
  uint64_t topId = aBC->Top()->Id();
  auto it = sParentTargets.find(topId);
  if (it == sParentTargets.end()) {
    return;
  }
  ParentCdpTarget& tgt = it->second;
  if ((!tgt.pageEnabled && !tgt.lifecycleEnabled) || !tgt.frameTreeDelivered) {
    return;
  }
  std::string frameId = FrameIdOfId(topId, tgt.mainFrameId);
  std::string url(aUrl.BeginReading(), aUrl.Length());
  double ts = MonotonicSeconds();

  auto emitLifecycle = [&](const char* aName) {
    if (!tgt.lifecycleEnabled) {
      return;
    }
    std::string p = "{\"frameId\":" + JsonEscape(frameId) + ",\"loaderId\":" +
                    JsonEscape(tgt.currentLoaderId) + ",\"name\":" +
                    JsonEscape(aName) + ",\"timestamp\":" + std::to_string(ts) +
                    "}";
    SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                  MakeEvent("Page.lifecycleEvent", p));
  };

  if (aStateFlags & nsIWebProgressListener::STATE_START) {
    if (url == "about:blank" && !tgt.hasNavigatedByCdp) {
      return;
    }
    if (tgt.pendingNavigateLoader) {
      tgt.pendingNavigateLoader = false;
    } else {
      tgt.currentLoaderId = "loader-" + std::to_string(++tgt.loaderSeq);
    }
    if (tgt.pageEnabled) {
      SendCdpToHost(
          tgt.host, tgt.receiver, tgt.viewId, tgt.token,
          MakeEvent("Page.frameStartedLoading",
                    "{\"frameId\":" + JsonEscape(frameId) + "}"));
    }
    emitLifecycle("init");
  } else if (aStateFlags & nsIWebProgressListener::STATE_STOP) {
    if (aStatus == NS_BINDING_ABORTED || tgt.pendingNavigateLoader) {
      return;
    }
    if (url == "about:blank" && !tgt.hasNavigatedByCdp) {
      return;
    }
    if (tgt.pageEnabled) {
      std::string frameObj = "{\"id\":" + JsonEscape(frameId) +
                             ",\"loaderId\":" + JsonEscape(tgt.currentLoaderId) +
                             ",\"name\":\"\",\"url\":" + JsonEscape(url) +
                             ",\"securityOrigin\":\"\",\"mimeType\":\"text/html\"}";
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Page.frameNavigated",
                              "{\"frame\":" + frameObj + "}"));
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Page.domContentEventFired",
                              "{\"timestamp\":" + std::to_string(ts) + "}"));
      SendCdpToHost(tgt.host, tgt.receiver, tgt.viewId, tgt.token,
                    MakeEvent("Page.loadEventFired",
                              "{\"timestamp\":" + std::to_string(ts) + "}"));
      SendCdpToHost(
          tgt.host, tgt.receiver, tgt.viewId, tgt.token,
          MakeEvent("Page.frameStoppedLoading",
                    "{\"frameId\":" + JsonEscape(frameId) + "}"));
    }
    emitLifecycle("commit");
    emitLifecycle("DOMContentLoaded");
    emitLifecycle("load");
    emitLifecycle("networkAlmostIdle");
    emitLifecycle("networkIdle");
  }
}

}
