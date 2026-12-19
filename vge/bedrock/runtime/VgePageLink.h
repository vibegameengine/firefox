#ifndef vge_bedrock_VgePageLink_h
#define vge_bedrock_VgePageLink_h

#include <stdint.h>
#include <windows.h>
#include <string>

class nsIDocShell;
class nsIURI;
struct VgeNativeBridge;

namespace mozilla::dom {
class CanonicalBrowsingContext;
class Document;
class Element;
}

namespace vge::bedrock {

void StartPageLink(HWND aHost, HWND aOwn, nsIDocShell* aContent,
                   mozilla::dom::Document* aChromeDocument, bool aShell);

void* StartInProcessNativeBridge(nsIDocShell* aContent,
                                 mozilla::dom::Document* aChromeDocument,
                                 HWND aOwnWindow,
                                 const VgeNativeBridge* aBridge);
int StopInProcessNativeBridge(void* aHandle);

bool PageLinkOpenTab(nsIURI* aURI, const char* aDisposition);

void* StartRemotePageLink(HWND aHost, HWND aOwn, uint64_t aViewId,
                          const std::string& aToken,
                          mozilla::dom::CanonicalBrowsingContext* aBC,
                          mozilla::dom::Element* aBrowser,
                          mozilla::dom::Document* aChromeDocument);

void StopRemotePageLink(void* aHandle);

bool RemotePageLinkOpenTab(HWND aHost, HWND aReceiver, uint64_t aViewId,
                           const std::string& aToken, nsIURI* aURI,
                           const char* aDisposition);

void InstallDownloadInterceptor();

}  // namespace vge::bedrock

#endif
