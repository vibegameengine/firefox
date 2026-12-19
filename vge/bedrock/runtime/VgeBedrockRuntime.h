#ifndef vge_bedrock_VgeBedrockRuntime_h
#define vge_bedrock_VgeBedrockRuntime_h

#include <stddef.h>
#include <stdint.h>

#include "mozilla/Types.h"

struct VgeNativeBridge {
  int (*call)(void* user, const char* ns, const char* fn, const char* args_json,
              const uint8_t* bin_in, size_t bin_in_len, char** out_json,
              uint8_t** out_bin, size_t* out_bin_len, char** out_err);
  void (*free_buf)(void* user, void* ptr);
  const char* bootstrap_js;
  void (*on_window_created)(void* user, void* hwnd);
  void (*on_title_changed)(void* user, const char* utf8_title);
  void (*on_console)(void* user, int level, const char* utf8);
  void* user;
  int allow_file_origin;
};

extern "C" MOZ_EXPORT void VgeBedrock_SetSandboxBrokerServices(
    void* aBrokerServices);
extern "C" MOZ_EXPORT int VgeBedrock_RunLayoutTest(int aArgc, char** aArgv);
extern "C" MOZ_EXPORT int VgeBedrock_RunApp(int aArgc, char** aArgv,
                                            const char* aUrl, int aWidth,
                                            int aHeight,
                                            const VgeNativeBridge* aBridge);

#endif
