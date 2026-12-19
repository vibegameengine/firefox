#ifndef mozilla_dom_workers_OffMainThreadLoadHandler_h__
#define mozilla_dom_workers_OffMainThreadLoadHandler_h__

#include "mozilla/Logging.h"
#include "mozilla/UniquePtr.h"
#include "mozilla/dom/WorkerLoadContext.h"
#include "mozilla/dom/WorkerRef.h"
#include "mozilla/ipc/PBackgroundSharedTypes.h"
#include "nsIChannelEventSink.h"
#include "nsIInterfaceRequestor.h"
#include "nsIRequestObserver.h"
#include "nsIStreamLoader.h"

class nsCSPPolicy;
class nsIURI;

namespace mozilla::dom::workerinternals::loader {

class WorkerScriptLoader;

already_AddRefed<nsISerialEventTarget> NewOffMainThreadLoadQueue();

extern LazyLogModule gWorkerNetworkLog;

void LogWorkerScriptPath(const char* aPath, nsIURI* aURI);

class OffMainThreadCSP final {
 public:
  NS_INLINE_DECL_THREADSAFE_REFCOUNTING(OffMainThreadCSP)

  explicit OffMainThreadCSP(const mozilla::ipc::CSPInfo& aInfo);

  bool AllowsWithoutViolation(nsILoadInfo* aLoadInfo, nsIURI* aURI,
                              bool aWasRedirected) const;

 private:
  ~OffMainThreadCSP();

  nsTArray<UniquePtr<const nsCSPPolicy>> mPolicies;
};

class OffMainThreadRedirectCSP final : public nsIInterfaceRequestor,
                                       public nsIChannelEventSink {
 public:
  NS_DECL_THREADSAFE_ISUPPORTS
  NS_DECL_NSIINTERFACEREQUESTOR
  NS_DECL_NSICHANNELEVENTSINK

  explicit OffMainThreadRedirectCSP(OffMainThreadCSP* aCSP) : mCSP(aCSP) {}

 private:
  ~OffMainThreadRedirectCSP() = default;

  RefPtr<OffMainThreadCSP> mCSP;
};

class OffMainThreadLoadHandler final : public nsIStreamLoaderObserver,
                                       public nsIRequestObserver {
 public:
  NS_DECL_THREADSAFE_ISUPPORTS
  NS_DECL_NSISTREAMLOADEROBSERVER
  NS_DECL_NSIREQUESTOBSERVER

  OffMainThreadLoadHandler(WorkerScriptLoader* aLoader,
                           ThreadSafeRequestHandle* aRequestHandle,
                           nsIRequestObserver* aHeaderProcessor);

 private:
  ~OffMainThreadLoadHandler() = default;

  static bool NeedsMainThread(nsIRequest* aRequest);

  nsresult DataReceived(nsIStreamLoader* aLoader, nsresult aStatus,
                        uint32_t aStringLen, const uint8_t* aString);

  RefPtr<WorkerScriptLoader> mLoader;
  RefPtr<ThreadSafeWorkerRef> mWorkerRef;
  RefPtr<ThreadSafeRequestHandle> mRequestHandle;
  nsCOMPtr<nsIRequestObserver> mHeaderProcessor;
  bool mHandOffToMainThread = false;
};

}  // namespace mozilla::dom::workerinternals::loader

#endif
