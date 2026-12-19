#include "OffMainThreadLoadHandler.h"

#include "CookieSitesIndex.h"
#include "TRRLoadInfo.h"
#include "TRRServiceChannel.h"
#include "js/loader/ModuleLoadRequest.h"
#include "js/loader/ScriptLoadRequest.h"
#include "mozilla/Encoding.h"
#include "mozilla/SharedThreadPool.h"
#include "mozilla/StaticMutex.h"
#include "mozilla/StaticPrefs_privacy.h"
#include "mozilla/TaskQueue.h"
#include "mozilla/dom/OffThreadCSPContext.h"
#include "mozilla/dom/ReferrerInfo.h"
#include "mozilla/dom/ReferrerPolicyBinding.h"
#include "mozilla/dom/ScriptLoadHandler.h"
#include "mozilla/dom/WorkerCommon.h"
#include "mozilla/dom/WorkerPrivate.h"
#include "mozilla/dom/nsCSPUtils.h"
#include "mozilla/dom/workerinternals/ScriptLoader.h"
#include "mozilla/dom/workerinternals/ScriptResponseHeaderProcessor.h"
#include "nsContentUtils.h"
#include "nsEffectiveTLDService.h"
#include "nsHttpHandler.h"
#include "nsIAsyncVerifyRedirectCallback.h"
#include "nsICachingChannel.h"
#include "nsIOService.h"
#include "nsIHttpChannel.h"
#include "nsIPrincipal.h"
#include "nsIProxyInfo.h"
#include "nsNetUtil.h"
#include "nsQueryObject.h"
#include "nsThreadUtils.h"
#include "prenv.h"

namespace mozilla::dom::workerinternals::loader {

namespace {

bool SendsSecFetchHeaders(nsIURI* aURI) {
  if (aURI->SchemeIs("https")) {
    return true;
  }
  nsAutoCString host;
  if (NS_FAILED(aURI->GetAsciiHost(host))) {
    return false;
  }
  return host.EqualsLiteral("localhost") || host.EqualsLiteral("127.0.0.1") ||
         host.EqualsLiteral("[::1]") ||
         StringEndsWith(host, ".localhost"_ns);
}

nsIPrincipal* WorkerPrincipal(WorkerPrivate* aWorkerPrivate) {
  nsIPrincipal* principal = aWorkerPrivate->GetPrincipal();
  if (!principal && aWorkerPrivate->GetParent()) {
    principal = aWorkerPrivate->GetParent()->GetPrincipal();
  }
  return principal;
}

}  // namespace

LazyLogModule gWorkerNetworkLog("WorkerNetwork");

void LogWorkerScriptPath(const char* aPath, nsIURI* aURI) {
  if (MOZ_LOG_TEST(gWorkerNetworkLog, LogLevel::Debug)) {
    MOZ_LOG(gWorkerNetworkLog, LogLevel::Debug,
            ("%s %s", aPath, aURI ? aURI->GetSpecOrDefault().get() : ""));
  }
}

already_AddRefed<nsISerialEventTarget> NewOffMainThreadLoadQueue() {
  RefPtr<SharedThreadPool> pool = SharedThreadPool::Get(
      "WorkerScriptNetwork",
      std::max<uint32_t>(2, uint32_t(GetNumberOfProcessors())));
  RefPtr<TaskQueue> queue =
      TaskQueue::Create(pool.forget(), "WorkerScriptNetwork");
  nsCOMPtr<nsISerialEventTarget> target = queue.get();
  return target.forget();
}

OffMainThreadCSP::OffMainThreadCSP(const mozilla::ipc::CSPInfo& aInfo)
    : mPolicies(OffThreadCSPContext::ParsePolicies(aInfo)) {}

OffMainThreadCSP::~OffMainThreadCSP() = default;

bool OffMainThreadCSP::AllowsWithoutViolation(nsILoadInfo* aLoadInfo,
                                              nsIURI* aURI,
                                              bool aWasRedirected) const {
  return OffThreadCSPContext::PermitsLoadWithoutViolation(
      mPolicies, aLoadInfo, aURI, aWasRedirected);
}

NS_IMPL_ISUPPORTS(OffMainThreadRedirectCSP, nsIInterfaceRequestor,
                  nsIChannelEventSink)

NS_IMETHODIMP
OffMainThreadRedirectCSP::GetInterface(const nsIID& aIID, void** aResult) {
  if (aIID.Equals(NS_GET_IID(nsIChannelEventSink))) {
    nsCOMPtr<nsIChannelEventSink> sink = this;
    sink.forget(aResult);
    return NS_OK;
  }
  return NS_ERROR_NO_INTERFACE;
}

NS_IMETHODIMP
OffMainThreadRedirectCSP::AsyncOnChannelRedirect(
    nsIChannel* aOldChannel, nsIChannel* aNewChannel, uint32_t aFlags,
    nsIAsyncVerifyRedirectCallback* aCallback) {
  nsCOMPtr<nsIURI> newURI;
  nsresult rv = aNewChannel->GetURI(getter_AddRefs(newURI));
  nsCOMPtr<nsILoadInfo> loadInfo = aOldChannel->LoadInfo();
  bool allowed =
      NS_SUCCEEDED(rv) && mCSP->AllowsWithoutViolation(loadInfo, newURI, true);
  aCallback->OnRedirectVerifyCallback(allowed ? NS_OK : NS_ERROR_DOM_BAD_URI);
  return NS_OK;
}

NS_IMPL_ISUPPORTS(OffMainThreadLoadHandler, nsIStreamLoaderObserver,
                  nsIRequestObserver)

OffMainThreadLoadHandler::OffMainThreadLoadHandler(
    WorkerScriptLoader* aLoader, ThreadSafeRequestHandle* aRequestHandle,
    nsIRequestObserver* aHeaderProcessor)
    : mLoader(aLoader),
      mWorkerRef(aLoader->mWorkerRef),
      mRequestHandle(aRequestHandle),
      mHeaderProcessor(aHeaderProcessor) {}

bool OffMainThreadLoadHandler::NeedsMainThread(nsIRequest* aRequest) {
  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(aRequest);
  uint32_t status = 0;
  if (!httpChannel || NS_FAILED(httpChannel->GetResponseStatus(&status))) {
    return false;
  }
  if ((status >= 300 && status < 400) || status == 401 || status == 407) {
    return true;
  }
  nsAutoCString setCookie;
  return NS_SUCCEEDED(
      httpChannel->GetResponseHeader("Set-Cookie"_ns, setCookie));
}

NS_IMETHODIMP
OffMainThreadLoadHandler::OnStartRequest(nsIRequest* aRequest) {
  if (!mRequestHandle->ExecutionScheduled()) {
    nsCOMPtr<nsIChannel> channel = do_QueryInterface(aRequest);
    mRequestHandle->GetContext()->mChannel = channel;
  }
  if (NeedsMainThread(aRequest)) {
    mHandOffToMainThread = true;
    aRequest->Cancel(NS_BINDING_ABORTED);
    return NS_OK;
  }
  return mHeaderProcessor->OnStartRequest(aRequest);
}

NS_IMETHODIMP
OffMainThreadLoadHandler::OnStopRequest(nsIRequest* aRequest,
                                        nsresult aStatusCode) {
  return mHeaderProcessor->OnStopRequest(aRequest, aStatusCode);
}

NS_IMETHODIMP
OffMainThreadLoadHandler::OnStreamComplete(nsIStreamLoader* aLoader,
                                           nsISupports* aContext,
                                           nsresult aStatus,
                                           uint32_t aStringLen,
                                           const uint8_t* aString) {
  if (mRequestHandle->ExecutionScheduled()) {
    return NS_OK;
  }
  if (mHandOffToMainThread && !mRequestHandle->IsCancelled()) {
    mRequestHandle->GetContext()->mChannel = nullptr;
    if (RefPtr<ScriptLoaderRunnable> runnable =
            mRequestHandle->GetRunnable()) {
      runnable->FallBackToMainThread();
      return NS_OK;
    }
  }
  nsresult rv = DataReceived(aLoader, aStatus, aStringLen, aString);
  return mRequestHandle->OnStreamComplete(rv);
}

nsresult OffMainThreadLoadHandler::DataReceived(nsIStreamLoader* aLoader,
                                                nsresult aStatus,
                                                uint32_t aStringLen,
                                                const uint8_t* aString) {
  if (aStringLen > GetWorkerScriptMaxSizeInBytes()) {
    return NS_ERROR_DOM_ABORT_ERR;
  }

  WorkerLoadContext* loadContext = mRequestHandle->GetContext();
  if (!loadContext->mChannel) {
    return NS_BINDING_ABORTED;
  }
  loadContext->mChannel = nullptr;
  nsCOMPtr<nsIRequest> request;
  aLoader->GetRequest(getter_AddRefs(request));
  nsCOMPtr<nsIChannel> channel = do_QueryInterface(request);
  if (!channel) {
    return NS_SUCCEEDED(aStatus) ? NS_ERROR_UNEXPECTED : aStatus;
  }

  if (NS_FAILED(aStatus)) {
    return aStatus;
  }
  if (mRequestHandle->IsCancelled()) {
    return mRequestHandle->GetCancelResult();
  }

  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(channel);
  bool requestSucceeded = false;
  if (!httpChannel ||
      NS_FAILED(httpChannel->GetRequestSucceeded(&requestSucceeded)) ||
      !requestSucceeded) {
    return NS_ERROR_NOT_AVAILABLE;
  }

  loadContext->mMutedErrorFlag.emplace(false);

  nsAutoCString sourceMapURL;
  if (nsContentUtils::GetSourceMapURL(httpChannel, sourceMapURL)) {
    loadContext->mRequest->SetSourceMapURL(NS_ConvertUTF8toUTF16(sourceMapURL));
  }

  loadContext->mRequest->SetTextSource(loadContext);
  ScriptDecoder decoder(UTF_8_ENCODING, ScriptDecoder::BOMHandling::Remove);
  nsresult rv = decoder.DecodeRawData(loadContext->mRequest, aString,
                                      aStringLen, true);
  NS_ENSURE_SUCCESS(rv, rv);

  nsCOMPtr<nsIURI> originalURI;
  rv = channel->GetOriginalURI(getter_AddRefs(originalURI));
  NS_ENSURE_SUCCESS(rv, rv);
  loadContext->mRequest->SetBaseURLFromChannelAndOriginalURI(channel,
                                                            originalURI);

  nsCOMPtr<nsIURI> finalURI;
  rv = NS_GetFinalChannelURI(channel, getter_AddRefs(finalURI));
  NS_ENSURE_SUCCESS(rv, rv);
  nsCString filename;
  if (NS_SUCCEEDED(finalURI->GetSpec(filename)) && !filename.IsEmpty()) {
    loadContext->mRequest->mURL = filename;
  }
  return NS_OK;
}

bool WorkerScriptLoader::CanLoadOffMainThread(
    ThreadSafeRequestHandle* aRequestHandle) {
  mWorkerRef->Private()->AssertIsOnWorkerThread();
  static const bool sDisabled = !!PR_GetEnv("VGE_WORKER_NETWORK_OFF");
  WorkerPrivate* worker = mWorkerRef->Private();
  if (sDisabled || IsDebuggerScript() || worker->IsServiceWorker() ||
      mController.isSome() || !net::gHttpHandler) {
    return false;
  }
  WorkerLoadContext* loadContext = aRequestHandle->GetContext();
  if (loadContext->IsTopLevel()) {
    return false;
  }
  ScriptLoadRequest* request = aRequestHandle->GetRequest();
  if (request->IsModuleRequest() &&
      request->AsModuleRequest()->mModuleType != JS::ModuleType::JavaScript) {
    return false;
  }
  nsIURI* uri = request->URI();
  if (!uri || !(uri->SchemeIs("http") || uri->SchemeIs("https"))) {
    return false;
  }
  if (!net::gIOService || net::gIOService->IsOffline()) {
    return false;
  }
  nsIPrincipal* principal = WorkerPrincipal(worker);
  if (!principal || !principal->IsSameOrigin(uri)) {
    return false;
  }
  if (!mOffMainThreadCSPRead) {
    mOffMainThreadCSPRead = true;
    OffThreadCSPContext* csp = worker->GetCSPContext();
    if (csp && !csp->CSPInfo().policyInfos().IsEmpty()) {
      mOffMainThreadCSP = MakeRefPtr<OffMainThreadCSP>(csp->CSPInfo());
    }
  }
  if (mOffMainThreadCSP) {
    nsCOMPtr<nsILoadInfo> loadInfo =
        new net::TRRLoadInfo(uri, GetContentPolicyType(request));
    if (!mOffMainThreadCSP->AllowsWithoutViolation(loadInfo, uri, false)) {
      return false;
    }
  }
  nsCOMPtr<nsIEffectiveTLDService> etld =
      nsEffectiveTLDService::GetXPCOMSingleton();
  nsAutoCString baseDomain;
  if (!etld || NS_FAILED(etld->GetBaseDomain(uri, 0, baseDomain))) {
    nsAutoCString host;
    if (NS_FAILED(uri->GetAsciiHost(host))) {
      return false;
    }
    baseDomain = host;
  }
  if (net::CookieSitesIndex::Contains(baseDomain)) {
    return false;
  }
  nsCOMPtr<nsIProxyInfo> proxy;
  if (!net::gHttpHandler->LookupOriginProxy(uri, getter_AddRefs(proxy))) {
    return false;
  }
  nsIPrincipal* partitioned = worker->GetPartitionedPrincipal();
  if (!partitioned && worker->GetParent()) {
    partitioned = worker->GetParent()->GetPartitionedPrincipal();
  }
  bool regularForProxy =
      proxy &&
      !StaticPrefs::privacy_partition_network_state_connection_with_proxy();
  loadContext->mOffMainThreadOriginAttributes =
      (regularForProxy || !partitioned ? principal : partitioned)
          ->OriginAttributesRef();
  loadContext->mOffMainThreadCacheOriginAttributes =
      (partitioned ? partitioned : principal)->OriginAttributesRef();
  loadContext->mOffMainThreadProxy = proxy;
  nsLoadFlags loadFlags =
      worker->GetLoadFlags() | worker->LoadGroupFlagsOffMainThread();
  if (loadFlags & (nsICachingChannel::LOAD_ONLY_FROM_CACHE |
                   nsIRequest::LOAD_FROM_CACHE |
                   nsICachingChannel::LOAD_NO_NETWORK_IO |
                   nsIRequest::INHIBIT_CACHING)) {
    return false;
  }
  loadContext->mOffMainThreadLoadFlags = loadFlags;
  MOZ_LOG(gWorkerNetworkLog, LogLevel::Debug,
          ("load-flags %x %s", loadFlags, uri->GetSpecOrDefault().get()));
  return true;
}

nsresult WorkerScriptLoader::LoadScriptOffMainThread(
    ThreadSafeRequestHandle* aRequestHandle) {
  WorkerLoadContext* loadContext = aRequestHandle->GetContext();
  ScriptLoadRequest* request = aRequestHandle->GetRequest();
  WorkerPrivate* worker = mWorkerRef->Private();
  nsIPrincipal* principal = WorkerPrincipal(worker);

  nsCOMPtr<nsIProxyInfo> proxy = loadContext->mOffMainThreadProxy.forget();
  nsCOMPtr<nsILoadInfo> loadInfo =
      new net::TRRLoadInfo(request->URI(), GetContentPolicyType(request));
  (void)loadInfo->SetOriginAttributes(
      loadContext->mOffMainThreadOriginAttributes);
  nsCOMPtr<nsIChannel> channel;
  nsresult rv = net::gHttpHandler->CreateOffMainThreadChannel(
      request->URI(), proxy, loadInfo, getter_AddRefs(channel));
  NS_ENSURE_SUCCESS(rv, rv);
  nsLoadFlags channelFlags = 0;
  (void)channel->GetLoadFlags(&channelFlags);
  (void)channel->SetLoadFlags(channelFlags |
                              loadContext->mOffMainThreadLoadFlags);
  static const bool sCacheDisabled = !!PR_GetEnv("VGE_WORKER_HTTP_CACHE_OFF");
  RefPtr<net::TRRServiceChannel> offMainChannel = do_QueryObject(channel);
  if (offMainChannel && !sCacheDisabled) {
    offMainChannel->UseHttpCache(
        loadContext->mOffMainThreadCacheOriginAttributes);
  }

  nsCOMPtr<nsIHttpChannel> httpChannel = do_QueryInterface(channel);
  NS_ENSURE_TRUE(httpChannel, NS_ERROR_UNEXPECTED);
  (void)httpChannel->SetRequestHeader("Accept"_ns, "*/*"_ns, false);

  RefPtr<ReferrerInfo> referrerInfo;
  if (request->IsModuleRequest()) {
    referrerInfo = new ReferrerInfo(
        request->mReferrer, request->ReferrerPolicy() == ReferrerPolicy::_empty
                                ? worker->GetReferrerPolicy()
                                : request->ReferrerPolicy());
  } else {
    nsCOMPtr<nsIURI> principalURI;
    if (principal && !principal->IsSystemPrincipal()) {
      (void)principal->GetURI(getter_AddRefs(principalURI));
    }
    referrerInfo = new ReferrerInfo(
        principalURI, worker->GetParent()
                          ? worker->GetParent()->GetReferrerPolicy()
                          : ReferrerPolicy::_empty);
  }
  nsAutoCString referer;
  if (NS_SUCCEEDED(referrerInfo->ComputeSameOriginReferrerOffMainThread(
          request->URI(), worker->ReferrerTrackerIsolated(),
          loadContext->mOffMainThreadOriginAttributes.IsPrivateBrowsing(),
          referer)) &&
      !referer.IsEmpty()) {
    (void)httpChannel->SetRequestHeader("Referer"_ns, referer, false);
  }

  if (SendsSecFetchHeaders(request->URI())) {
    (void)httpChannel->SetRequestHeader("Sec-Fetch-Dest"_ns, "script"_ns,
                                        false);
    (void)httpChannel->SetRequestHeader(
        "Sec-Fetch-Mode"_ns,
        request->IsModuleRequest() ? "cors"_ns : "no-cors"_ns, false);
    (void)httpChannel->SetRequestHeader("Sec-Fetch-Site"_ns, "same-origin"_ns,
                                        false);
  }

  JS::ModuleType moduleType = request->IsModuleRequest()
                                  ? request->AsModuleRequest()->mModuleType
                                  : JS::ModuleType::JavaScript;
  RefPtr<ScriptResponseHeaderProcessor> headerProcessor =
      MakeRefPtr<ScriptResponseHeaderProcessor>(mWorkerRef, false, true,
                                                moduleType, false);
  RefPtr<OffMainThreadLoadHandler> listener =
      new OffMainThreadLoadHandler(this, aRequestHandle, headerProcessor);

  nsCOMPtr<nsIStreamLoader> loader;
  rv = NS_NewStreamLoader(getter_AddRefs(loader), listener, listener);
  NS_ENSURE_SUCCESS(rv, rv);
  if (mOffMainThreadCSP) {
    nsCOMPtr<nsIInterfaceRequestor> redirectCSP =
        new OffMainThreadRedirectCSP(mOffMainThreadCSP);
    (void)channel->SetNotificationCallbacks(redirectCSP);
  }

  loadContext->mChannel = channel;
  static const bool sFailOpen = !!PR_GetEnv("VGE_WORKER_NETWORK_FAIL_OPEN");
  rv = sFailOpen ? NS_ERROR_FAILURE : channel->AsyncOpen(loader);
  if (NS_FAILED(rv)) {
    loadContext->mChannel = nullptr;
    return rv;
  }
  LogWorkerScriptPath("network-thread", request->URI());
  return NS_OK;
}

}  // namespace mozilla::dom::workerinternals::loader
