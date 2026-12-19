#include <windows.h>

#include <cstdio>
#include <string>

#include "../vge_bedrock.h"

namespace {

HWND gWindow = nullptr;
VgeView* gLeft = nullptr;
VgeView* gRight = nullptr;
std::string gPageA;
std::string gPageB;
int gStep = 0;
int gExit = 1;
constexpr UINT_PTR kResumeTimer = 10;
constexpr UINT_PTR kTimeoutTimer = 11;

void Log(const char* aView, const char* aFormat, const char* aText = "") {
  printf("[%s] ", aView);
  printf(aFormat, aText);
  printf("\n");
  fflush(stdout);
}

void Finish(int aCode) {
  gExit = aCode;
  printf("sample: %s at step %d\n", aCode == 0 ? "passed" : "failed", gStep);
  fflush(stdout);
  PostMessageW(gWindow, WM_CLOSE, 0, 0);
}

void Layout() {
  RECT client = {};
  GetClientRect(gWindow, &client);
  const int half = client.right / 2;
  vge_view_set_bounds(gLeft, 0, 0, half, client.bottom);
  vge_view_set_bounds(gRight, half, 0, client.right - half, client.bottom);
}

void LeftReady(void*) {
  Log("left", "ready");
  if (gStep == 0) {
    gStep = 1;
    vge_view_execute_script(gLeft, "console.log('from host: ' + document.title)");
  }
}

void SuspendRight();
void LeftConsole(void*, int aLevel, const char* aText) {
  char prefix[32];
  snprintf(prefix, sizeof(prefix), "console %d: %%s", aLevel);
  Log("left", prefix, aText);
  const std::string text = aText;
  if (gStep == 1 && text == "from host: embed A") {
    gStep = 2;
    vge_view_load_url(gLeft, gPageB.c_str());
  } else if (gStep == 41 && text == "bridge result 5") {
    gStep = 42;
    vge_view_execute_script(
        gLeft, "vge.call('missing').then(() => console.log('bridge result unexpected'),"
               " (e) => console.log('bridge error ' + e.message));");
  } else if (gStep == 42 && text == "bridge error no such call") {
    gStep = 43;
    vge_view_post_message(gLeft, "{\"n\": 7}");
  } else if (gStep == 43 && text == "host message 7") {
    SuspendRight();
  }
}

void LeftState(void*, const VgeViewState* aState) {
  printf("[left] state url=%s title=%s back=%d forward=%d loading=%d\n", aState->url,
         aState->title, aState->can_go_back, aState->can_go_forward, aState->loading);
  fflush(stdout);
  const std::string title = aState->title;
  if (gStep == 2 && title == "embed B" && !aState->loading) {
    gStep = 3;
    vge_view_go(gLeft, -1);
  } else if (gStep == 3 && title == "embed A" && !aState->loading) {
    gStep = 4;
    vge_view_find(gLeft, "alpha", 0, 0);
  }
}

void LeftFind(void*, int aFound, int aCurrent, int aTotal) {
  printf("[left] find found=%d current=%d total=%d\n", aFound, aCurrent, aTotal);
  fflush(stdout);
  if (gStep == 4) {
    if (!aFound || aTotal != 2) {
      Finish(1);
      return;
    }
    gStep = 41;
    vge_view_find(gLeft, nullptr, 0, 0);
    vge_view_execute_script(
        gLeft,
        "vge.addEventListener('message', (event) => console.log('host message ' + event.data.n));"
        "vge.call('add', {a: 2, b: 3}).then((r) => console.log('bridge result ' + r),"
        " (e) => console.log('bridge error ' + e.message));");
  }
}

void SuspendRight() {
  gStep = 5;
  vge_view_set_hidden(gRight, 1);
  vge_view_suspend(gRight, 1);
  SetTimer(gWindow, kResumeTimer, 1500, nullptr);
}

void LeftHostCall(void*, uint64_t aId, const char* aName, const char* aArgs) {
  printf("[left] host_call id=%llu name=%s args=%s\n", static_cast<unsigned long long>(aId),
         aName, aArgs);
  fflush(stdout);
  if (std::string(aName) == "add" && std::string(aArgs) == "{\"a\":2,\"b\":3}") {
    vge_view_host_reply(gLeft, aId, "5", 0);
  } else {
    vge_view_host_reply(gLeft, aId, "\"no such call\"", 1);
  }
}

void RightConsole(void*, int aLevel, const char* aText) {
  char prefix[32];
  snprintf(prefix, sizeof(prefix), "console %d: %%s", aLevel);
  Log("right", prefix, aText);
}

void RightExited(void*, uint32_t aCode) {
  printf("[right] exited %u\n", aCode);
  fflush(stdout);
}

void RightResponsive(void*, int aResponding) {
  printf("[right] responding=%d\n", aResponding);
  fflush(stdout);
}

LRESULT CALLBACK WindowProc(HWND aWindow, UINT aMessage, WPARAM aWParam, LPARAM aLParam) {
  switch (aMessage) {
    case WM_SIZE:
      if (gLeft) {
        Layout();
      }
      return 0;
    case WM_TIMER:
      if (aWParam == kResumeTimer) {
        KillTimer(aWindow, kResumeTimer);
        vge_view_suspend(gRight, 0);
        vge_view_set_hidden(gRight, 0);
        printf("[right] resumed, responding=%d\n", vge_view_is_responding(gRight));
        fflush(stdout);
        gStep = 6;
        Finish(vge_view_is_responding(gRight) ? 0 : 1);
      } else if (aWParam == kTimeoutTimer) {
        Finish(1);
      }
      return 0;
    case WM_CLOSE:
      vge_bedrock_shutdown();
      gLeft = gRight = nullptr;
      DestroyWindow(aWindow);
      return 0;
    case WM_DESTROY:
      PostQuitMessage(0);
      return 0;
    default:
      return DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
  }
}

std::string FileUrl(const wchar_t* aDirectory, const char* aName) {
  char path[MAX_PATH * 3];
  WideCharToMultiByte(CP_UTF8, 0, aDirectory, -1, path, sizeof(path), nullptr, nullptr);
  std::string url = "file:///";
  for (const char* c = path; *c; ++c) {
    url.push_back(*c == '\\' ? '/' : *c);
  }
  return url + "/" + aName;
}

}  // namespace

int wmain(int argc, wchar_t** argv) {
  SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);
  const wchar_t* runtime =
      argc > 1 ? argv[1] : L"C:\\Projects\\gecko-obj-bedrock\\dist\\bin\\VgeBedrockTest.exe";
  wchar_t directory[MAX_PATH];
  GetModuleFileNameW(nullptr, directory, MAX_PATH);
  *wcsrchr(directory, L'\\') = 0;
  gPageA = FileUrl(directory, "embed-a.html");
  gPageB = FileUrl(directory, "embed-b.html");

  WNDCLASSW windowClass = {};
  windowClass.lpfnWndProc = WindowProc;
  windowClass.hInstance = GetModuleHandleW(nullptr);
  windowClass.lpszClassName = L"VgeBedrockSample";
  windowClass.hCursor = LoadCursor(nullptr, IDC_ARROW);
  RegisterClassW(&windowClass);
  gWindow = CreateWindowExW(0, windowClass.lpszClassName, L"Bedrock sample host",
                            WS_OVERLAPPEDWINDOW | WS_CLIPCHILDREN, CW_USEDEFAULT, CW_USEDEFAULT,
                            1200, 700, nullptr, nullptr, windowClass.hInstance, nullptr);
  ShowWindow(gWindow, SW_SHOW);

  VgeBedrockSettings settings = {runtime, nullptr};
  if (!vge_bedrock_initialize(&settings)) {
    printf("sample: initialize failed\n");
    return 2;
  }
  VgeViewCallbacks left = {};
  left.ready = LeftReady;
  left.console = LeftConsole;
  left.state = LeftState;
  left.find_result = LeftFind;
  left.host_call = LeftHostCall;
  VgeViewCallbacks right = {};
  right.console = RightConsole;
  right.exited = RightExited;
  right.responsive = RightResponsive;
  VgeViewSettings leftSettings = {gWindow, gPageA.c_str(), nullptr, 0, 0, 600, 660};
  VgeViewSettings rightSettings = {gWindow, gPageB.c_str(), nullptr, 600, 0, 600, 660};
  gLeft = vge_view_create(&leftSettings, &left);
  gRight = vge_view_create(&rightSettings, &right);
  if (!gLeft || !gRight) {
    printf("sample: view create failed\n");
    return 3;
  }
  Layout();
  SetTimer(gWindow, kTimeoutTimer, 30000, nullptr);

  MSG message;
  while (GetMessageW(&message, nullptr, 0, 0) > 0) {
    TranslateMessage(&message);
    DispatchMessageW(&message);
  }
  vge_bedrock_shutdown();
  return gExit;
}
