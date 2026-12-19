#ifndef VGE_BEDROCK_H
#define VGE_BEDROCK_H

#include <stdint.h>
#include <wchar.h>

#ifdef __cplusplus
extern "C" {
#endif

#if defined(VGE_BEDROCK_BUILD)
#  define VGE_BEDROCK_API __declspec(dllexport)
#else
#  define VGE_BEDROCK_API __declspec(dllimport)
#endif

typedef struct VgeBedrockSettings {
  const wchar_t* runtime_path;
  const wchar_t* keymap_path;
} VgeBedrockSettings;

VGE_BEDROCK_API int vge_bedrock_initialize(const VgeBedrockSettings* settings);
VGE_BEDROCK_API void vge_bedrock_shutdown(void);
VGE_BEDROCK_API void vge_bedrock_keymap_changed(void);

typedef struct VgeView VgeView;

enum {
  VGE_CONSOLE_LOG = 0,
  VGE_CONSOLE_INFO = 1,
  VGE_CONSOLE_WARNING = 2,
  VGE_CONSOLE_ERROR = 3
};

enum {
  VGE_OPEN_FOREGROUND = 0,
  VGE_OPEN_BACKGROUND = 1,
  VGE_OPEN_WINDOW = 2,
  VGE_OPEN_GLANCE = 3
};

typedef struct VgeViewState {
  const char* url;
  const char* title;
  int can_go_back;
  int can_go_forward;
  int loading;
  double zoom;
  const char* error;
  int has_content;
  int audible;
  int media_playing;
} VgeViewState;

typedef struct VgeHistoryEntry {
  const char* title;
  const char* url;
} VgeHistoryEntry;

typedef struct VgeDownloadRequest {
  const char* url;
  const char* filename;
  const char* mime;
  const char* cookies;
  const char* referer;
} VgeDownloadRequest;

typedef struct VgeViewCallbacks {
  void* user;
  void (*ready)(void* user);
  void (*state)(void* user, const VgeViewState* state);
  void (*console)(void* user, int level, const char* utf8);
  void (*open_url)(void* user, const char* utf8_url, int disposition);
  void (*command)(void* user, const char* name);
  void (*find_result)(void* user, int found, int current, int total);
  void (*responsive)(void* user, int responding);
  void (*exited)(void* user, uint32_t exit_code);
  void (*host_call)(void* user, uint64_t call_id, const char* name,
                    const char* json_args);
  void (*history)(void* user, const VgeHistoryEntry* entries, int count, int current);
  void (*download)(void* user, const VgeDownloadRequest* request);
  void (*context_menu)(void* user, const char* json);
  void (*cdp_message)(void* user, const char* utf8_json);
} VgeViewCallbacks;

enum {
  VGE_VIEW_SHELL = 1,
  VGE_VIEW_NO_BRIDGE = 2
};

typedef struct VgeViewSettings {
  void* parent_hwnd;
  const char* url;
  const wchar_t* profile_dir;
  int x;
  int y;
  int width;
  int height;
  uint32_t flags;
} VgeViewSettings;

VGE_BEDROCK_API VgeView* vge_view_create(const VgeViewSettings* settings,
                                         const VgeViewCallbacks* callbacks);
VGE_BEDROCK_API void vge_view_destroy(VgeView* view);

VGE_BEDROCK_API void vge_view_load_url(VgeView* view, const char* utf8_url);
VGE_BEDROCK_API void vge_view_go(VgeView* view, int delta);
VGE_BEDROCK_API void vge_view_command(VgeView* view, const char* name);
VGE_BEDROCK_API void vge_view_request_history(VgeView* view);
VGE_BEDROCK_API void vge_view_find(VgeView* view, const char* utf8_text,
                                   int backwards, int match_case);
VGE_BEDROCK_API void vge_view_execute_script(VgeView* view,
                                             const char* utf8_source);

VGE_BEDROCK_API void vge_view_host_reply(VgeView* view, uint64_t call_id,
                                         const char* json_result, int is_error);
VGE_BEDROCK_API void vge_view_post_message(VgeView* view, const char* json);
VGE_BEDROCK_API void vge_view_cdp_send(VgeView* view, const char* utf8_json);

VGE_BEDROCK_API void vge_view_set_bounds(VgeView* view, int x, int y, int width,
                                         int height);
VGE_BEDROCK_API void vge_view_set_hidden(VgeView* view, int hidden);
VGE_BEDROCK_API void vge_view_set_focus(VgeView* view);
VGE_BEDROCK_API void vge_view_raise(VgeView* view);
VGE_BEDROCK_API void vge_view_suspend(VgeView* view, int suspended);
VGE_BEDROCK_API int vge_view_is_responding(VgeView* view);
VGE_BEDROCK_API void* vge_view_native_window(VgeView* view);
VGE_BEDROCK_API int vge_profile_preconnect(const wchar_t* profile_dir,
                                           const char* utf8_origin);
VGE_BEDROCK_API void vge_profile_cancel_preconnect(const wchar_t* profile_dir,
                                                   const char* utf8_origin);

#ifdef __cplusplus
}
#endif

#endif
