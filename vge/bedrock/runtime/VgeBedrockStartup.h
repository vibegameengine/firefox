#ifndef vge_bedrock_VgeBedrockStartup_h
#define vge_bedrock_VgeBedrockStartup_h

#include "nsCOMPtr.h"

class nsIAppWindow;
class nsIDocShell;
class nsIURI;

namespace mozilla::dom {
class Element;
}

namespace vge::bedrock {

struct StartupOptions {
  const wchar_t* mProfileDir = nullptr;
  const wchar_t* mCacheDir = nullptr;
};

bool StartRuntime(int aArgc, char** aArgv, void* aStackTop,
                  const StartupOptions& aOptions);
void StopRuntime();

nsCOMPtr<nsIURI> ChromeShellUri();
already_AddRefed<nsIDocShell> CreateContentDocShell(
    nsIAppWindow* aWindow, mozilla::dom::Element** aFrame = nullptr);

}  // namespace vge::bedrock

#endif
