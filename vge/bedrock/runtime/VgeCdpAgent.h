#ifndef VGE_BEDROCK_RUNTIME_VGE_CDP_AGENT_H_
#define VGE_BEDROCK_RUNTIME_VGE_CDP_AGENT_H_

#include <cstdint>
#include <string>

#include "nsError.h"
#include "nsStringFwd.h"

struct JSContext;
namespace JS {
class Realm;
class Value;
}

class nsIDocShell;
struct HWND__;
typedef struct HWND__* HWND;

namespace mozilla::dom {
class BrowserChild;
class BrowsingContext;
class CanonicalBrowsingContext;
class Element;
}

namespace vge::bedrock {

void VgeCdpOnContextCreated(JSContext* aCx, JS::Realm* aRealm);
void VgeCdpOnContextDestroyed(JS::Realm* aRealm);
void VgeCdpOnConsoleApiCall(JSContext* aCx, uint64_t aInnerWindowId,
                            const nsAString& aMethod, const JS::Value* aArgs,
                            size_t aArgCount);

void HandleContentCdpCommand(mozilla::dom::BrowserChild* aChild,
                             const nsAString& aJson);
void VgeCdpOnContentDetach(mozilla::dom::BrowserChild* aChild);
void HandleRemoteCdpEvent(mozilla::dom::BrowsingContext* aBC,
                          const nsAString& aJson);

void HandleParentCdpCommand(mozilla::dom::CanonicalBrowsingContext* aBC,
                            mozilla::dom::Element* aBrowser, HWND aHost,
                            HWND aReceiver, uint64_t aViewId,
                            const std::string& aToken,
                            const nsACString& aJson);

void HandleLocalCdpCommand(nsIDocShell* aDocShell, HWND aHost, HWND aReceiver,
                           const std::string& aToken, const nsACString& aJson);

void VgeCdpOnParentDetach(mozilla::dom::CanonicalBrowsingContext* aBC);
void VgeCdpNotifyWebProgress(mozilla::dom::CanonicalBrowsingContext* aBC,
                             uint32_t aStateFlags, const nsACString& aUrl,
                             nsresult aStatus);

}

#endif
