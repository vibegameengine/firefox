#define VGE_BEDROCK_BUILD
#include "vge_bedrock.h"

#include <windows.h>
#include <bcrypt.h>

#include <cstdio>
#include <cstdlib>
#include <string>
#include <thread>
#include <vector>

namespace {

constexpr ULONG_PTR kCopyDataTag = 0x56474531;
constexpr ULONG_PTR kFindTag = 0x56474632;
constexpr ULONG_PTR kViewTag = 0x56474333;
constexpr ULONG_PTR kHostControlTag = 0x56474834;
constexpr ULONG_PTR kCdpTag = 0x56474335;
constexpr UINT_PTR kWatchTimer = 1;

struct Bounds {
  int x = 0;
  int y = 0;
  int width = 0;
  int height = 0;
};

struct SharedHost {
  std::wstring profileKey;
  PROCESS_INFORMATION process = {};
  HWND controlHwnd = nullptr;
  std::string ipcToken;
  int refCount = 0;
  std::vector<std::string> pendingControls;
};

}  // namespace

struct VgeView {
  PROCESS_INFORMATION process = {};
  SharedHost* sharedHost = nullptr;
  uint64_t viewId = 0;
  HWND parent = nullptr;
  HWND window = nullptr;
  HWND receiver = nullptr;
  VgeViewCallbacks callbacks = {};
  Bounds bounds;
  bool hidden = false;
  bool raise = false;
  bool ready = false;
  bool responding = true;
  bool suspended = false;
  bool exited = false;
  std::string pendingUrl;
  std::vector<std::string> pendingCdp;
  std::string ipcToken;
};

namespace {

std::string GenerateIpcToken() {
  unsigned char raw[16] = {};
  if (BCryptGenRandom(nullptr, raw, sizeof(raw), BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0) {
    return {};
  }
  static const char* kHex = "0123456789abcdef";
  std::string out;
  out.reserve(32);
  for (unsigned char b : raw) {
    out.push_back(kHex[b >> 4]);
    out.push_back(kHex[b & 15]);
  }
  return out;
}

bool ConstantTimeEq(const std::string& a, const std::string& b) {
  if (a.size() != b.size() || a.empty()) {
    return false;
  }
  unsigned char diff = 0;
  for (size_t i = 0; i < a.size(); ++i) {
    diff |= static_cast<unsigned char>(a[i] ^ b[i]);
  }
  return diff == 0;
}

std::wstring gRuntime;
std::wstring gKeymap;
HWND gReceiver = nullptr;
std::vector<VgeView*> gViews;
std::vector<SharedHost*> gSharedHosts;
uint64_t gNextViewId = 1;

std::wstring Widen(const std::string& aText) {
  if (aText.empty()) {
    return {};
  }
  const int size =
      MultiByteToWideChar(CP_UTF8, 0, aText.data(), int(aText.size()), nullptr, 0);
  std::wstring out(size, L'\0');
  MultiByteToWideChar(CP_UTF8, 0, aText.data(), int(aText.size()), out.data(), size);
  return out;
}

std::wstring QuoteArgument(const std::wstring& aText) {
  std::wstring out = L"\"";
  size_t slashes = 0;
  for (wchar_t c : aText) {
    if (c == L'\\') {
      ++slashes;
      continue;
    }
    out.append(c == L'"' ? slashes * 2 + 1 : slashes, L'\\');
    slashes = 0;
    out.push_back(c);
  }
  out.append(slashes * 2, L'\\');
  return out + L"\"";
}

std::string AsciiUrl(const std::string& aUrl) {
  static const char* digits = "0123456789ABCDEF";
  std::string out;
  for (unsigned char c : aUrl) {
    if (c <= 0x20 || c >= 0x7F) {
      out.push_back('%');
      out.push_back(digits[c >> 4]);
      out.push_back(digits[c & 15]);
    } else {
      out.push_back(char(c));
    }
  }
  return out;
}

class Json {
 public:
  explicit Json(const std::string& aText) : mText(aText) {}

  bool Find(const char* aName, size_t* aValue) const {
    const std::string key = std::string("\"") + aName + "\":";
    size_t at = 0;
    while ((at = mText.find(key, at)) != std::string::npos) {
      if (at == 0 || mText[at - 1] == '{' || mText[at - 1] == ',') {
        *aValue = at + key.size();
        return true;
      }
      at += key.size();
    }
    return false;
  }

  std::string String(const char* aName) const {
    size_t at = 0;
    if (!Find(aName, &at) || at >= mText.size() || mText[at] != '"') {
      return {};
    }
    std::string out;
    for (size_t i = at + 1; i < mText.size(); ++i) {
      char c = mText[i];
      if (c == '"') {
        break;
      }
      if (c != '\\' || i + 1 >= mText.size()) {
        out.push_back(c);
        continue;
      }
      char e = mText[++i];
      switch (e) {
        case 'n': out.push_back('\n'); break;
        case 'r': out.push_back('\r'); break;
        case 't': out.push_back('\t'); break;
        case 'b': out.push_back('\b'); break;
        case 'f': out.push_back('\f'); break;
        case 'u': {
          if (i + 4 >= mText.size()) {
            break;
          }
          unsigned code = unsigned(strtoul(mText.substr(i + 1, 4).c_str(), nullptr, 16));
          i += 4;
          if (code < 0x80) {
            out.push_back(char(code));
          } else if (code < 0x800) {
            out.push_back(char(0xC0 | (code >> 6)));
            out.push_back(char(0x80 | (code & 0x3F)));
          } else {
            out.push_back(char(0xE0 | (code >> 12)));
            out.push_back(char(0x80 | ((code >> 6) & 0x3F)));
            out.push_back(char(0x80 | (code & 0x3F)));
          }
          break;
        }
        default: out.push_back(e); break;
      }
    }
    return out;
  }

  std::vector<std::string> Objects(const char* aName) const {
    std::vector<std::string> out;
    size_t at = 0;
    if (!Find(aName, &at) || at >= mText.size() || mText[at] != '[') {
      return out;
    }
    int depth = 0;
    bool inString = false;
    size_t start = 0;
    for (size_t i = at + 1; i < mText.size(); ++i) {
      const char c = mText[i];
      if (inString) {
        if (c == '\\') {
          ++i;
        } else if (c == '"') {
          inString = false;
        }
        continue;
      }
      if (c == '"') {
        inString = true;
      } else if (c == '{') {
        if (depth++ == 0) {
          start = i;
        }
      } else if (c == '}') {
        if (--depth == 0) {
          out.push_back(mText.substr(start, i - start + 1));
        }
      } else if (c == ']' && depth == 0) {
        break;
      }
    }
    return out;
  }

  double Number(const char* aName) const {
    size_t at = 0;
    return Find(aName, &at) ? strtod(mText.c_str() + at, nullptr) : 0;
  }

  bool Bool(const char* aName) const {
    size_t at = 0;
    return Find(aName, &at) && mText.compare(at, 4, "true") == 0;
  }

 private:
  const std::string& mText;
};

VgeView* ViewOfProcess(DWORD aPid) {
  for (VgeView* view : gViews) {
    if (!view->sharedHost && view->process.dwProcessId == aPid) {
      return view;
    }
  }
  return nullptr;
}

VgeView* ViewById(uint64_t aViewId) {
  if (!aViewId) {
    return nullptr;
  }
  for (VgeView* view : gViews) {
    if (view->viewId == aViewId) {
      return view;
    }
  }
  return nullptr;
}

SharedHost* SharedHostOfProcess(DWORD aPid) {
  for (SharedHost* host : gSharedHosts) {
    if (host->process.dwProcessId == aPid) {
      return host;
    }
  }
  return nullptr;
}

void SendHostControl(SharedHost* aHost, const std::string& aPayload) {
  if (!aHost) {
    return;
  }
  if (!aHost->controlHwnd) {
    aHost->pendingControls.push_back(aPayload);
    return;
  }
  const std::string framed =
      aHost->ipcToken.empty() ? aPayload : (aHost->ipcToken + "\n" + aPayload);
  COPYDATASTRUCT data = {kHostControlTag, DWORD(framed.size()),
                         const_cast<char*>(framed.data())};
  DWORD_PTR result = 0;
  SendMessageTimeoutW(aHost->controlHwnd, WM_COPYDATA,
                      reinterpret_cast<WPARAM>(gReceiver),
                      reinterpret_cast<LPARAM>(&data), SMTO_NORMAL, 5000,
                      &result);
}

void ReapProcessAsync(PROCESS_INFORMATION aProc, bool aGraceful) {
  if (!aProc.hProcess) {
    return;
  }
  std::thread([aProc, aGraceful]() {
    if (aGraceful) {
      if (WaitForSingleObject(aProc.hProcess, 1500) != WAIT_OBJECT_0) {
        TerminateProcess(aProc.hProcess, 0);
        WaitForSingleObject(aProc.hProcess, 1500);
      }
    } else {
      TerminateProcess(aProc.hProcess, 0);
      WaitForSingleObject(aProc.hProcess, 3000);
    }
    if (aProc.hThread) {
      CloseHandle(aProc.hThread);
    }
    CloseHandle(aProc.hProcess);
  }).detach();
}

void DestroySharedHost(SharedHost* aHost) {
  if (!aHost) {
    return;
  }
  for (size_t i = 0; i < gSharedHosts.size(); ++i) {
    if (gSharedHosts[i] == aHost) {
      gSharedHosts.erase(gSharedHosts.begin() + i);
      break;
    }
  }
  if (aHost->controlHwnd) {
    SendHostControl(aHost, "shutdown");
  }
  if (aHost->process.hProcess) {
    PROCESS_INFORMATION proc = aHost->process;
    aHost->process = {};
    ReapProcessAsync(proc, true);
  }
  delete aHost;
}

struct ChildSearch {
  DWORD pid;
  HWND parent;
  HWND found;
};

BOOL CALLBACK FindChild(HWND aChild, LPARAM aParam) {
  auto* search = reinterpret_cast<ChildSearch*>(aParam);
  DWORD pid = 0;
  GetWindowThreadProcessId(aChild, &pid);
  if (pid == search->pid && GetParent(aChild) == search->parent) {
    search->found = aChild;
    return FALSE;
  }
  return TRUE;
}

void Place(VgeView* aView) {
  if (!aView->window || !aView->ready || !aView->receiver || aView->suspended) {
    return;
  }
  const bool shown = !aView->hidden;
  uint32_t flags = 0;
  if (bool(IsWindowVisible(aView->window)) != shown) {
    flags |= shown ? 1 : 2;
  }
  if (aView->raise && GetWindow(aView->parent, GW_CHILD) != aView->window) {
    flags |= 4;
  }
  aView->raise = false;
  RECT now = {};
  GetWindowRect(aView->window, &now);
  MapWindowPoints(HWND_DESKTOP, aView->parent, reinterpret_cast<POINT*>(&now), 2);
  if (!flags && now.left == aView->bounds.x && now.top == aView->bounds.y &&
      now.right - now.left == aView->bounds.width &&
      now.bottom - now.top == aView->bounds.height) {
    return;
  }
  static const UINT place = RegisterWindowMessageW(L"VgePlace");
  const WPARAM position = WPARAM(uint16_t(int16_t(aView->bounds.x))) |
                          (WPARAM(uint16_t(int16_t(aView->bounds.y))) << 16);
  const LPARAM size = LPARAM(uint64_t(uint16_t(aView->bounds.width)) |
                             (uint64_t(uint16_t(aView->bounds.height)) << 16) |
                             (uint64_t(flags) << 32));
  PostMessageW(aView->receiver, place, position, size);
}

void FindWindowOf(VgeView* aView) {
  if (aView->window || !aView->process.hProcess) {
    return;
  }
  ChildSearch search = {aView->process.dwProcessId, aView->parent, nullptr};
  EnumChildWindows(aView->parent, FindChild, reinterpret_cast<LPARAM>(&search));
  aView->window = search.found;
}

void SendView(VgeView* aView, ULONG_PTR aTag, const std::string& aPayload) {
  if (!aView->receiver) {
    if (aTag == kViewTag && aPayload.rfind("load\n", 0) == 0) {
      aView->pendingUrl = aPayload.substr(5);
    } else if (aTag == kViewTag && aPayload.rfind("cdp\n", 0) == 0) {
      if (aView->pendingCdp.size() < 256) {
        aView->pendingCdp.push_back(aPayload.substr(4));
      }
    }
    return;
  }
  const std::string framed =
      aView->ipcToken.empty() ? aPayload : (aView->ipcToken + "\n" + aPayload);
  COPYDATASTRUCT data = {aTag, DWORD(framed.size()), const_cast<char*>(framed.data())};
  DWORD_PTR result = 0;
  const bool isCdp = aTag == kViewTag && aPayload.rfind("cdp\n", 0) == 0;
  SendMessageTimeoutW(aView->receiver, WM_COPYDATA, reinterpret_cast<WPARAM>(gReceiver),
                      reinterpret_cast<LPARAM>(&data),
                      isCdp ? SMTO_NORMAL : SMTO_ABORTIFHUNG,
                      isCdp ? 5000 : 200, &result);
}

void Received(HWND aSender, const std::string& aRaw) {
  DWORD pid = 0;
  GetWindowThreadProcessId(aSender, &pid);
  if (SharedHost* host = SharedHostOfProcess(pid)) {
    if (host->ipcToken.empty()) {
      return;
    }
    const size_t nl = aRaw.find('\n');
    if (nl == std::string::npos ||
        !ConstantTimeEq(aRaw.substr(0, nl), host->ipcToken)) {
      return;
    }
    const std::string aJson = aRaw.substr(nl + 1);
    Json json(aJson);
    const std::string type = json.String("type");
    if (type == "hostReady") {
      if (host->controlHwnd && host->controlHwnd != aSender) {
        return;
      }
      host->controlHwnd = aSender;
      auto queued = std::move(host->pendingControls);
      host->pendingControls.clear();
      for (const std::string& cmd : queued) {
        SendHostControl(host, cmd);
      }
      return;
    }
    VgeView* view = ViewById(uint64_t(json.Number("viewId")));
    if (!view || view->sharedHost != host) {
      return;
    }
    const VgeViewCallbacks& callbacks = view->callbacks;
    if (type == "hello") {
      if (view->receiver) {
        return;
      }
      view->receiver = aSender;
      const std::string winHex = json.String("window");
      if (!winHex.empty()) {
        view->window = reinterpret_cast<HWND>(
            static_cast<uintptr_t>(strtoull(winHex.c_str(), nullptr, 16)));
      }
      if (!view->pendingUrl.empty()) {
        const std::string url = view->pendingUrl;
        view->pendingUrl.clear();
        SendView(view, kViewTag, "load\n" + url);
      }
      if (!view->pendingCdp.empty()) {
        auto queued = std::move(view->pendingCdp);
        view->pendingCdp.clear();
        for (const std::string& msg : queued) {
          SendView(view, kViewTag, "cdp\n" + msg);
        }
      }
      if (view->hidden || view->suspended) {
        SendView(view, kViewTag, "active\n0");
      }
      return;
    }
    if (type == "state" && callbacks.state) {
      const std::string url = json.String("url");
      const std::string title = json.String("title");
      const std::string error = json.String("error");
      VgeViewState state = {url.c_str(),            title.c_str(),
                            json.Bool("canGoBack"), json.Bool("canGoForward"),
                            json.Bool("loading"),   json.Number("zoom"),
                            error.c_str(),          json.Bool("hasContent"),
                            json.Bool("audible"),   json.Bool("mediaPlaying")};
      callbacks.state(callbacks.user, &state);
    } else if (type == "console" && callbacks.console) {
      callbacks.console(callbacks.user, int(json.Number("level")),
                        json.String("text").c_str());
    } else if (type == "openTab" && callbacks.open_url) {
      const std::string disposition = json.String("disposition");
      callbacks.open_url(callbacks.user, json.String("url").c_str(),
                         disposition == "background" ? VGE_OPEN_BACKGROUND
                         : disposition == "window"   ? VGE_OPEN_WINDOW
                         : disposition == "glance"   ? VGE_OPEN_GLANCE
                                                     : VGE_OPEN_FOREGROUND);
    } else if (type == "command" && callbacks.command) {
      callbacks.command(callbacks.user, json.String("command").c_str());
    } else if (type == "history" && callbacks.history) {
      std::vector<std::string> titles;
      std::vector<std::string> urls;
      for (const std::string& text : json.Objects("entries")) {
        Json entry(text);
        titles.push_back(entry.String("title"));
        urls.push_back(entry.String("url"));
      }
      std::vector<VgeHistoryEntry> entries;
      for (size_t i = 0; i < titles.size(); ++i) {
        entries.push_back({titles[i].c_str(), urls[i].c_str()});
      }
      callbacks.history(callbacks.user, entries.data(), int(entries.size()),
                        int(json.Number("current")));
    } else if (type == "findResult" && callbacks.find_result) {
      callbacks.find_result(callbacks.user, json.Bool("found"),
                            int(json.Number("current")),
                            int(json.Number("total")));
    } else if (type == "download" && callbacks.download) {
      const std::string url = json.String("url");
      const std::string filename = json.String("filename");
      const std::string mime = json.String("mime");
      const std::string cookies = json.String("cookies");
      const std::string referer = json.String("referer");
      VgeDownloadRequest req = {url.c_str(), filename.c_str(), mime.c_str(),
                                cookies.c_str(), referer.c_str()};
      callbacks.download(callbacks.user, &req);
    } else if (type == "contextMenu" && callbacks.context_menu) {
      callbacks.context_menu(callbacks.user, aJson.c_str());
    } else if (type == "crashed") {
      if (!view->exited) {
        view->exited = true;
        if (callbacks.exited) {
          callbacks.exited(callbacks.user, uint32_t(json.Number("code")));
        }
      }
    }
    return;
  }
  VgeView* view = ViewOfProcess(pid);
  if (!view || view->ipcToken.empty()) {
    return;
  }
  const size_t nl = aRaw.find('\n');
  if (nl == std::string::npos || !ConstantTimeEq(aRaw.substr(0, nl), view->ipcToken)) {
    return;
  }
  const std::string aJson = aRaw.substr(nl + 1);
  const VgeViewCallbacks& callbacks = view->callbacks;
  Json json(aJson);
  const std::string type = json.String("type");
  if (type == "hello") {
    if (view->receiver) {
      return;
    }
    view->receiver = aSender;
    if (!view->pendingUrl.empty()) {
      const std::string url = view->pendingUrl;
      view->pendingUrl.clear();
      SendView(view, kViewTag, "load\n" + url);
    }
    if (!view->pendingCdp.empty()) {
      auto queued = std::move(view->pendingCdp);
      view->pendingCdp.clear();
      for (const std::string& msg : queued) {
        SendView(view, kViewTag, "cdp\n" + msg);
      }
    }
    return;
  }
  if (type == "state" && callbacks.state) {
    const std::string url = json.String("url");
    const std::string title = json.String("title");
    const std::string error = json.String("error");
    VgeViewState state = {url.c_str(),            title.c_str(),
                          json.Bool("canGoBack"), json.Bool("canGoForward"),
                          json.Bool("loading"),   json.Number("zoom"),
                          error.c_str(),          json.Bool("hasContent"),
                          json.Bool("audible"),   json.Bool("mediaPlaying")};
    callbacks.state(callbacks.user, &state);
  } else if (type == "console" && callbacks.console) {
    callbacks.console(callbacks.user, int(json.Number("level")), json.String("text").c_str());
  } else if (type == "openTab" && callbacks.open_url) {
    const std::string disposition = json.String("disposition");
    callbacks.open_url(callbacks.user, json.String("url").c_str(),
                       disposition == "background" ? VGE_OPEN_BACKGROUND
                       : disposition == "window"   ? VGE_OPEN_WINDOW
                       : disposition == "glance"   ? VGE_OPEN_GLANCE
                                                   : VGE_OPEN_FOREGROUND);
  } else if (type == "command" && callbacks.command) {
    callbacks.command(callbacks.user, json.String("command").c_str());
  } else if (type == "history" && callbacks.history) {
    std::vector<std::string> titles;
    std::vector<std::string> urls;
    for (const std::string& text : json.Objects("entries")) {
      Json entry(text);
      titles.push_back(entry.String("title"));
      urls.push_back(entry.String("url"));
    }
    std::vector<VgeHistoryEntry> entries;
    for (size_t i = 0; i < titles.size(); ++i) {
      entries.push_back({titles[i].c_str(), urls[i].c_str()});
    }
    callbacks.history(callbacks.user, entries.data(), int(entries.size()),
                      int(json.Number("current")));
  } else if (type == "hostCall" && callbacks.host_call) {
    callbacks.host_call(callbacks.user, uint64_t(json.Number("id")), json.String("name").c_str(),
                        json.String("args").c_str());
  } else if (type == "findResult" && callbacks.find_result) {
    callbacks.find_result(callbacks.user, json.Bool("found"), int(json.Number("current")),
                          int(json.Number("total")));
  } else if (type == "download" && callbacks.download) {
    const std::string url = json.String("url");
    const std::string filename = json.String("filename");
    const std::string mime = json.String("mime");
    const std::string cookies = json.String("cookies");
    const std::string referer = json.String("referer");
    VgeDownloadRequest req = {url.c_str(), filename.c_str(), mime.c_str(),
                              cookies.c_str(), referer.c_str()};
    callbacks.download(callbacks.user, &req);
  }
}

void ReceivedCdp(HWND aSender, const std::string& aRaw) {
  DWORD pid = 0;
  GetWindowThreadProcessId(aSender, &pid);
  const size_t nl1 = aRaw.find('\n');
  if (nl1 == std::string::npos) {
    return;
  }
  const size_t nl2 = aRaw.find('\n', nl1 + 1);
  if (nl2 == std::string::npos) {
    return;
  }
  const std::string tok = aRaw.substr(0, nl1);
  const uint64_t viewId = strtoull(aRaw.substr(nl1 + 1, nl2 - nl1 - 1).c_str(), nullptr, 10);
  const std::string body = aRaw.substr(nl2 + 1);
  if (SharedHost* host = SharedHostOfProcess(pid)) {
    if (host->ipcToken.empty() || !ConstantTimeEq(tok, host->ipcToken)) {
      return;
    }
    VgeView* view = ViewById(viewId);
    if (!view || view->sharedHost != host || !view->callbacks.cdp_message) {
      return;
    }
    view->callbacks.cdp_message(view->callbacks.user, body.c_str());
    return;
  }
  VgeView* view = ViewOfProcess(pid);
  if (!view || view->ipcToken.empty() || !ConstantTimeEq(tok, view->ipcToken)) {
    return;
  }
  if (view->callbacks.cdp_message) {
    view->callbacks.cdp_message(view->callbacks.user, body.c_str());
  }
}

void Watch() {
  for (size_t i = 0; i < gViews.size(); ++i) {
    VgeView* view = gViews[i];
    if (view->exited) {
      continue;
    }
    HANDLE proc =
        view->sharedHost ? view->sharedHost->process.hProcess : view->process.hProcess;
    if (proc && WaitForSingleObject(proc, 0) == WAIT_OBJECT_0) {
      DWORD code = 0;
      GetExitCodeProcess(proc, &code);
      view->exited = true;
      view->window = nullptr;
      view->receiver = nullptr;
      if (view->callbacks.exited) {
        view->callbacks.exited(view->callbacks.user, code);
      }
      continue;
    }
    if (!view->sharedHost) {
      FindWindowOf(view);
    }
    if (!view->window || view->suspended) {
      continue;
    }
    const bool responding = !IsHungAppWindow(view->window);
    if (responding != view->responding) {
      view->responding = responding;
      if (view->callbacks.responsive) {
        view->callbacks.responsive(view->callbacks.user, responding);
      }
    }
  }
}

LRESULT CALLBACK ReceiverProc(HWND aWindow, UINT aMessage, WPARAM aWParam, LPARAM aLParam) {
  static const UINT firstFrame = RegisterWindowMessageW(L"VgeFirstFrame");
  if (aMessage == firstFrame) {
    HWND window = reinterpret_cast<HWND>(aWParam);
    DWORD winPid = 0;
    GetWindowThreadProcessId(window, &winPid);
    if (winPid == 0) {
      return 0;
    }
    VgeView* view = ViewById(uint64_t(aLParam));
    if (!view) {
      view = ViewOfProcess(winPid);
    }
    if (view) {
      const DWORD expectedPid = view->sharedHost ? view->sharedHost->process.dwProcessId
                                                 : view->process.dwProcessId;
      if (expectedPid == 0 || winPid != expectedPid) {
        return 0;
      }
      view->window = window;
      view->ready = true;
      Place(view);
      if (view->callbacks.ready) {
        view->callbacks.ready(view->callbacks.user);
      }
    }
    return 0;
  }
  switch (aMessage) {
    case WM_COPYDATA: {
      auto* data = reinterpret_cast<const COPYDATASTRUCT*>(aLParam);
      if (data && data->dwData == kCopyDataTag && data->lpData && data->cbData > 1) {
        Received(reinterpret_cast<HWND>(aWParam),
                 std::string(static_cast<const char*>(data->lpData), data->cbData));
      } else if (data && data->dwData == kCdpTag && data->lpData && data->cbData > 2) {
        ReceivedCdp(reinterpret_cast<HWND>(aWParam),
                    std::string(static_cast<const char*>(data->lpData), data->cbData));
      }
      return TRUE;
    }
    case WM_TIMER:
      Watch();
      return 0;
    default:
      return DefWindowProcW(aWindow, aMessage, aWParam, aLParam);
  }
}

void ThrottleProcess(HANDLE aProcess, bool aThrottle) {
  if (!aProcess) {
    return;
  }
  SetPriorityClass(aProcess, aThrottle ? IDLE_PRIORITY_CLASS : NORMAL_PRIORITY_CLASS);
  PROCESS_POWER_THROTTLING_STATE state = {};
  state.Version = PROCESS_POWER_THROTTLING_CURRENT_VERSION;
  state.ControlMask = PROCESS_POWER_THROTTLING_EXECUTION_SPEED;
  state.StateMask = aThrottle ? PROCESS_POWER_THROTTLING_EXECUTION_SPEED : 0;
  SetProcessInformation(aProcess, ProcessPowerThrottling, &state, sizeof(state));
  if (aThrottle) {
    SetProcessWorkingSetSizeEx(aProcess, static_cast<SIZE_T>(-1),
                               static_cast<SIZE_T>(-1), 0);
  }
}

void SetVariable(const wchar_t* aName, const std::wstring& aValue) {
  SetEnvironmentVariableW(aName, aValue.empty() ? nullptr : aValue.c_str());
}

std::wstring Hex(const void* aPointer) {
  wchar_t text[32];
  swprintf(text, 32, L"%llx",
           static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(aPointer)));
  return text;
}

SharedHost* FindLiveSharedHost(const wchar_t* aProfileDir) {
  if (!aProfileDir || !*aProfileDir) {
    return nullptr;
  }
  std::wstring key = aProfileDir;
  for (SharedHost* host : gSharedHosts) {
    if (host->profileKey == key && host->controlHwnd && host->process.hProcess &&
        WaitForSingleObject(host->process.hProcess, 0) != WAIT_OBJECT_0) {
      return host;
    }
  }
  return nullptr;
}

SharedHost* GetOrCreateSharedHost(const wchar_t* aProfileDir) {
  std::wstring key = aProfileDir ? aProfileDir : L"";
  for (SharedHost* host : gSharedHosts) {
    if (host->profileKey == key && host->process.hProcess &&
        WaitForSingleObject(host->process.hProcess, 0) != WAIT_OBJECT_0) {
      return host;
    }
  }
  auto* host = new SharedHost();
  host->profileKey = key;
  host->ipcToken = GenerateIpcToken();
  SetVariable(L"VGE_E10S", L"1");
  SetVariable(L"VGE_HOST_HWND", Hex(gReceiver));
  SetVariable(L"VGE_IPC_TOKEN", Widen(host->ipcToken));
  SetVariable(L"VGE_PROFILE_DIR", key);
  SetVariable(L"VGE_KEYMAP", gKeymap);
  std::wstring command = QuoteArgument(gRuntime) + L" --e10s-host";
  const std::wstring directory = gRuntime.substr(0, gRuntime.find_last_of(L"\\/"));
  SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
  wchar_t e10sLog[MAX_PATH] = {};
  const bool hasE10sLog = GetEnvironmentVariableW(L"VGE_E10S_LOG", e10sLog, MAX_PATH) > 0;
  HANDLE nul = CreateFileW(hasE10sLog ? e10sLog : L"NUL",
                           hasE10sLog ? FILE_APPEND_DATA : GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                           hasE10sLog ? OPEN_ALWAYS : OPEN_EXISTING, 0, nullptr);
  SIZE_T attributeSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
  std::vector<char> attributeBuffer(attributeSize);
  auto* attributes =
      reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
  InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize);
  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                            &nul, sizeof(nul), nullptr, nullptr);
  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = nul;
  startup.StartupInfo.hStdOutput = nul;
  startup.StartupInfo.hStdError = nul;
  startup.lpAttributeList = attributes;
  const BOOL started = CreateProcessW(
      nullptr, command.data(), nullptr, nullptr, TRUE,
      DETACHED_PROCESS | EXTENDED_STARTUPINFO_PRESENT, nullptr, directory.c_str(),
      &startup.StartupInfo, &host->process);
  DeleteProcThreadAttributeList(attributes);
  CloseHandle(nul);
  SetVariable(L"VGE_E10S", L"");
  SetVariable(L"VGE_HOST_HWND", L"");
  SetVariable(L"VGE_IPC_TOKEN", L"");
  SetVariable(L"VGE_PROFILE_DIR", L"");
  SetVariable(L"VGE_KEYMAP", L"");
  if (!started) {
    delete host;
    return nullptr;
  }
  gSharedHosts.push_back(host);
  return host;
}

}  // namespace

extern "C" {

int vge_bedrock_initialize(const VgeBedrockSettings* aSettings) {
  if (gReceiver || !aSettings || !aSettings->runtime_path) {
    return 0;
  }
  gRuntime = aSettings->runtime_path;
  gKeymap = aSettings->keymap_path ? aSettings->keymap_path : L"";
  WNDCLASSW windowClass = {};
  windowClass.lpfnWndProc = ReceiverProc;
  windowClass.hInstance = GetModuleHandleW(nullptr);
  windowClass.lpszClassName = L"VgeBedrockReceiver";
  RegisterClassW(&windowClass);
  gReceiver = CreateWindowExW(0, windowClass.lpszClassName, L"", 0, 0, 0, 0, 0, HWND_MESSAGE,
                              nullptr, windowClass.hInstance, nullptr);
  if (!gReceiver) {
    return 0;
  }
  SetTimer(gReceiver, kWatchTimer, 200, nullptr);
  return 1;
}

void vge_bedrock_shutdown(void) {
  while (!gViews.empty()) {
    vge_view_destroy(gViews.back());
  }
  while (!gSharedHosts.empty()) {
    DestroySharedHost(gSharedHosts.back());
  }
  if (gReceiver) {
    DestroyWindow(gReceiver);
    gReceiver = nullptr;
  }
}

VgeView* vge_view_create(const VgeViewSettings* aSettings,
                         const VgeViewCallbacks* aCallbacks) {
  if (!gReceiver || !aSettings || !aSettings->parent_hwnd || !aSettings->url) {
    return nullptr;
  }
  auto* view = new VgeView();
  view->parent = static_cast<HWND>(aSettings->parent_hwnd);
  if (aCallbacks) {
    view->callbacks = *aCallbacks;
  }
  view->bounds = {aSettings->x, aSettings->y, aSettings->width, aSettings->height};

  const bool isShell = (aSettings->flags & VGE_VIEW_SHELL) != 0;
#if !defined(RELEASE_OR_BETA) || defined(VGE_ENABLE_DEBUG_HOOKS)
  const char* spEnv = getenv("VGE_SINGLE_PROCESS");
  const bool useSharedE10s = !isShell && !(spEnv && strcmp(spEnv, "1") == 0);
#else
  const bool useSharedE10s = !isShell;
#endif
  if (useSharedE10s) {
    SharedHost* host = GetOrCreateSharedHost(aSettings->profile_dir);
    if (!host) {
      delete view;
      return nullptr;
    }
    view->sharedHost = host;
    view->viewId = gNextViewId++;
    view->ipcToken = host->ipcToken;
    host->refCount++;
    gViews.push_back(view);
    char parentHex[32];
    snprintf(parentHex, sizeof(parentHex), "%llx",
             static_cast<unsigned long long>(reinterpret_cast<uintptr_t>(view->parent)));
    const std::string cmd = "createView\n" + std::to_string(view->viewId) + "\n" +
                            parentHex + "\n" + AsciiUrl(aSettings->url);
    SendHostControl(host, cmd);
    return view;
  }

  view->ipcToken = GenerateIpcToken();
  SetVariable(L"VGE_PARENT_HWND", Hex(view->parent));
  SetVariable(L"VGE_HOST_HWND", Hex(gReceiver));
  SetVariable(L"VGE_IPC_TOKEN", Widen(view->ipcToken));
  SetVariable(L"VGE_PROFILE_DIR", aSettings->profile_dir ? aSettings->profile_dir : L"");
  SetVariable(L"VGE_KEYMAP", gKeymap);
  SetVariable(L"VGE_BRIDGE", (aSettings->flags & VGE_VIEW_NO_BRIDGE) ? L"" : L"1");
  SetVariable(L"VGE_SHELL", (aSettings->flags & VGE_VIEW_SHELL) ? L"1" : L"");
  std::wstring command = QuoteArgument(gRuntime) + L" --window " +
                         QuoteArgument(Widen(AsciiUrl(aSettings->url)));
  const std::wstring directory = gRuntime.substr(0, gRuntime.find_last_of(L"\\/"));
  SECURITY_ATTRIBUTES inherit = {sizeof(inherit), nullptr, TRUE};
  wchar_t logPath[MAX_PATH] = {};
  const bool hasLog =
      GetEnvironmentVariableW(L"VGE_SHELL_LOG", logPath, MAX_PATH) > 0 &&
      (aSettings->flags & VGE_VIEW_SHELL) != 0;
  HANDLE nul = CreateFileW(hasLog ? logPath : L"NUL",
                           hasLog ? FILE_APPEND_DATA : GENERIC_WRITE,
                           FILE_SHARE_READ | FILE_SHARE_WRITE, &inherit,
                           hasLog ? OPEN_ALWAYS : OPEN_EXISTING, 0, nullptr);
  SIZE_T attributeSize = 0;
  InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
  std::vector<char> attributeBuffer(attributeSize);
  auto* attributes = reinterpret_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(attributeBuffer.data());
  InitializeProcThreadAttributeList(attributes, 1, 0, &attributeSize);
  UpdateProcThreadAttribute(attributes, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, &nul, sizeof(nul),
                            nullptr, nullptr);
  STARTUPINFOEXW startup = {};
  startup.StartupInfo.cb = sizeof(startup);
  startup.StartupInfo.dwFlags = STARTF_USESTDHANDLES;
  startup.StartupInfo.hStdInput = nul;
  startup.StartupInfo.hStdOutput = nul;
  startup.StartupInfo.hStdError = nul;
  startup.lpAttributeList = attributes;
  const BOOL started = CreateProcessW(
      nullptr, command.data(), nullptr, nullptr, TRUE,
      DETACHED_PROCESS | EXTENDED_STARTUPINFO_PRESENT, nullptr, directory.c_str(),
      &startup.StartupInfo, &view->process);
  DeleteProcThreadAttributeList(attributes);
  CloseHandle(nul);
  SetVariable(L"VGE_PARENT_HWND", L"");
  SetVariable(L"VGE_HOST_HWND", L"");
  SetVariable(L"VGE_IPC_TOKEN", L"");
  SetVariable(L"VGE_PROFILE_DIR", L"");
  SetVariable(L"VGE_KEYMAP", L"");
  SetVariable(L"VGE_BRIDGE", L"");
  SetVariable(L"VGE_SHELL", L"");
  if (!started) {
    delete view;
    return nullptr;
  }
  gViews.push_back(view);
  return view;
}

void vge_view_destroy(VgeView* aView) {
  if (!aView) {
    return;
  }
  for (size_t i = 0; i < gViews.size(); ++i) {
    if (gViews[i] == aView) {
      gViews.erase(gViews.begin() + i);
      break;
    }
  }
  if (aView->sharedHost) {
    SharedHost* host = aView->sharedHost;
    SendHostControl(host, "destroyView\n" + std::to_string(aView->viewId));
    if (--host->refCount <= 0) {
      DestroySharedHost(host);
    }
    delete aView;
    return;
  }
  if (aView->process.hProcess) {
    PROCESS_INFORMATION proc = aView->process;
    aView->process = {};
    ReapProcessAsync(proc, false);
  }
  delete aView;
}

void vge_view_load_url(VgeView* aView, const char* aUrl) {
  if (aView && aUrl) {
    SendView(aView, kViewTag, std::string("load\n") + AsciiUrl(aUrl));
  }
}

void vge_view_request_history(VgeView* aView) {
  if (aView) {
    SendView(aView, kViewTag, "history\n");
  }
}

void vge_view_go(VgeView* aView, int aDelta) {
  if (aView) {
    SendView(aView, kViewTag, "go\n" + std::to_string(aDelta));
  }
}

void vge_view_command(VgeView* aView, const char* aName) {
  static const char* const kCommands[] = {"back",      "forward", "reload",
                                          "reloadBypassingCache", "stop",
                                          "zoomIn",    "zoomOut", "zoomReset",
                                          "copy",      "cut",     "paste",
                                          "selectAll", "mute",    "unmute",
                                          "mediaPlay", "mediaPause", "mediaToggle"};
  if (!aView || !aName || !aView->receiver) {
    return;
  }
  if (strncmp(aName, "permitUnload:", 13) == 0) {
    SendView(aView, kViewTag, std::string("permitUnload\n") + (aName + 13));
    return;
  }
  if (strncmp(aName, "permissionReply:", 16) == 0) {
    SendView(aView, kViewTag, std::string("permissionReply\n") + (aName + 16));
    return;
  }
  for (size_t i = 0; i < sizeof(kCommands) / sizeof(kCommands[0]); ++i) {
    if (!strcmp(kCommands[i], aName)) {
      SendView(aView, kViewTag, std::string("cmd\n") + std::to_string(i + 1));
      return;
    }
  }
}

void vge_view_find(VgeView* aView, const char* aText, int aBackwards, int aMatchCase) {
  if (!aView) {
    return;
  }
  const bool close = !aText || !*aText;
  std::string payload;
  payload += aBackwards ? '1' : '0';
  payload += aMatchCase ? '1' : '0';
  payload += close ? '1' : '0';
  if (!close) {
    payload += aText;
  }
  SendView(aView, kFindTag, payload);
}

void vge_view_execute_script(VgeView* aView, const char* aSource) {
  if (aView && aSource) {
    SendView(aView, kViewTag, std::string("script\n") + aSource);
  }
}

void vge_view_host_reply(VgeView* aView, uint64_t aCallId, const char* aJson, int aIsError) {
  if (aView) {
    SendView(aView, kViewTag,
             "reply\n" + std::to_string(aCallId) + (aIsError ? "\n0\n" : "\n1\n") +
                 (aJson && *aJson ? aJson : "null"));
  }
}

void vge_view_post_message(VgeView* aView, const char* aJson) {
  if (aView && aJson) {
    SendView(aView, kViewTag, std::string("message\n") + aJson);
  }
}

void vge_view_cdp_send(VgeView* aView, const char* aJson) {
  if (aView && aJson) {
    SendView(aView, kViewTag, std::string("cdp\n") + aJson);
  }
}

void vge_view_set_bounds(VgeView* aView, int aX, int aY, int aWidth, int aHeight) {
  if (!aView) {
    return;
  }
  aView->bounds = {aX, aY, aWidth, aHeight};
  Place(aView);
}

void vge_view_set_hidden(VgeView* aView, int aHidden) {
  if (!aView) {
    return;
  }
  aView->hidden = aHidden != 0;
  Place(aView);
  SendView(aView, kViewTag, aView->hidden ? "active\n0" : "active\n1");
}

void vge_view_set_focus(VgeView* aView) {
  if (aView && aView->receiver) {
    PostMessageW(aView->receiver, RegisterWindowMessageW(L"VgeFocus"), 0, 0);
  }
}

void vge_view_raise(VgeView* aView) {
  if (aView) {
    aView->raise = true;
    Place(aView);
  }
}

void vge_bedrock_keymap_changed(void) {
  const UINT message = RegisterWindowMessageW(L"VgeKeymapChanged");
  for (VgeView* view : gViews) {
    if (view->receiver) {
      PostMessageW(view->receiver, message, 0, 0);
    }
  }
}

void vge_view_suspend(VgeView* aView, int aSuspended) {
  if (!aView || aView->suspended == (aSuspended != 0)) {
    return;
  }
  if (aView->sharedHost) {
    aView->suspended = aSuspended != 0;
    SendView(aView, kViewTag, aView->suspended ? "active\n0" : "active\n1");
    if (!aView->suspended) {
      Place(aView);
    }
    return;
  }
  if (!aView->process.hProcess) {
    return;
  }
  if (aSuspended) {
    aView->suspended = true;
    SendView(aView, kViewTag, "active\n0");
    ThrottleProcess(aView->process.hProcess, true);
    return;
  }
  ThrottleProcess(aView->process.hProcess, false);
  SendView(aView, kViewTag, "active\n1");
  aView->suspended = false;
  Place(aView);
}

int vge_view_is_responding(VgeView* aView) {
  return aView && !aView->exited && aView->responding ? 1 : 0;
}

void* vge_view_native_window(VgeView* aView) {
  return aView ? aView->window : nullptr;
}

int vge_profile_preconnect(const wchar_t* aProfileDir, const char* aOrigin) {
  if (!aProfileDir || !*aProfileDir || !aOrigin || !*aOrigin) {
    return 0;
  }
  SharedHost* host = FindLiveSharedHost(aProfileDir);
  if (!host) {
    return 0;
  }
  SendHostControl(host, std::string("preconnect\n") + AsciiUrl(aOrigin));
  return 1;
}

void vge_profile_cancel_preconnect(const wchar_t* aProfileDir,
                                   const char* aOrigin) {
  if (!aProfileDir || !*aProfileDir) {
    return;
  }
  SharedHost* host = FindLiveSharedHost(aProfileDir);
  if (!host) {
    return;
  }
  SendHostControl(host, std::string("cancelPreconnect\n") +
                            (aOrigin ? AsciiUrl(aOrigin) : std::string()));
}

}
