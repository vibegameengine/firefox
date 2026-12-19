#include <stdio.h>
#include <stdlib.h>
#include <windows.h>

#include "mozilla/StackWalk.h"
#include "mozilla/StackWalkThread.h"
#if defined(XP_WIN) && defined(MOZ_SANDBOX)
#  include "mozilla/sandboxing/SandboxInitialization.h"
#endif
#include "nsWindowsWMain.cpp"
#include "vge/bedrock/VgeBedrockRuntime.h"

extern "C" {
__declspec(dllexport) extern const uint32_t D3D12SDKVersion = 621;
__declspec(dllexport) extern const char* D3D12SDKPath = ".\\D3D12\\";
}

namespace {

void PrintFrame(uint32_t aFrameNumber, void* aPC, void* aSP, void* aClosure) {
  MozCodeAddressDetails details;
  MozDescribeCodeAddress(aPC, &details);
  char line[1024];
  MozFormatCodeAddressDetails(line, sizeof(line), aFrameNumber, aPC, &details);
  fprintf(stderr, "%s\n", line);
}

bool sEmbedded = false;

LONG WINAPI PrintCrashStack(EXCEPTION_POINTERS* aInfo) {
  void* address = aInfo->ExceptionRecord->ExceptionAddress;
  HMODULE module = nullptr;
  wchar_t name[MAX_PATH] = L"?";
  if (GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS |
                             GET_MODULE_HANDLE_EX_FLAG_UNCHANGED_REFCOUNT,
                         static_cast<LPCWSTR>(address), &module)) {
    GetModuleFileNameW(module, name, MAX_PATH);
  }
  fprintf(stderr, "vge crash: exception 0x%08lx at %p (%ls+0x%llx)\n",
          aInfo->ExceptionRecord->ExceptionCode, address, name,
          static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(address) -
                                          reinterpret_cast<uintptr_t>(module)));
  fflush(stderr);
  CONTEXT context = *aInfo->ContextRecord;
  MozStackWalkThread(PrintFrame, 64, nullptr, GetCurrentThread(), &context);
  fflush(stderr);
  if (sEmbedded) {
    TerminateProcess(GetCurrentProcess(), aInfo->ExceptionRecord->ExceptionCode);
  }
  return EXCEPTION_CONTINUE_SEARCH;
}

}

int main(int argc, char** argv) {
  // Support opt-in --e10s / VGE_E10S=1 for multi-process MegaBrowser mode,
  // while keeping single-process default for Bedrock embedded app/game tests.
  bool e10s = false;
  if (const char* envE10s = getenv("VGE_E10S")) {
    e10s = strcmp(envE10s, "0") != 0 && *envE10s != '\0';
  }
  int outArgc = 1;
  for (int i = 1; i < argc; ++i) {
    if (strcmp(argv[i], "--e10s") == 0) {
      e10s = true;
      _putenv("VGE_E10S=1");
      continue;
    }
    if (strcmp(argv[i], "--single-process") == 0) {
      e10s = false;
      _putenv("VGE_E10S=0");
      continue;
    }
    argv[outArgc++] = argv[i];
  }
  argc = outArgc;
  if (!e10s) {
    _putenv("MOZ_FORCE_DISABLE_E10S=1");
  }
#if defined(XP_WIN) && defined(MOZ_SANDBOX)
  if (e10s) {
    sandbox::BrokerServices* broker =
        mozilla::sandboxing::GetInitializedBrokerServices();
    if (!broker) {
      fprintf(stderr, "vge: failed to initialize Windows sandbox broker\n");
      return 255;
    }
    VgeBedrock_SetSandboxBrokerServices(broker);
  }
#endif
  sEmbedded = getenv("VGE_PARENT_HWND") != nullptr;
  if (sEmbedded) {
    SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX);
  }
  SetUnhandledExceptionFilter(PrintCrashStack);
  return VgeBedrock_RunLayoutTest(argc, argv);
}
