# Embedding the Bedrock runtime (CEF-style)

Reference read before design: CEF 128 headers in
`UE_5.8/Engine/Source/ThirdParty/CEF3/cef_binary_128.4.13.../include`
(`cef_render_handler.h`, `cef_browser.h`, `internal/cef_types_win.h`).

## What CEF offers a host

| CEF | Purpose |
|---|---|
| `CefInitialize`, `CefDoMessageLoopWork`, `CefShutdown` | process start, host-driven pump, stop |
| `CefBrowserHost::CreateBrowser` with `CefWindowInfo` | windowed (child of host HWND) or windowless browser |
| `CefRenderHandler::GetViewRect`, `GetScreenInfo` | host tells size and device scale |
| `OnPaint(type, dirtyRects, buffer, w, h)` | BGRA buffer, upper-left origin, when shared textures are off |
| `OnAcceleratedPaint(type, dirtyRects, info)` | D3D11 shared texture handle from a pool, no keyed mutex; host must reopen and copy inside the callback |
| `SendMouseClickEvent`, `SendMouseMoveEvent`, `SendMouseWheelEvent`, `SendKeyEvent`, `SendTouchEvent`, `ImeSetComposition` | input from the host |
| `WasResized`, `WasHidden`, `NotifyScreenInfoChanged`, `SetFocus`, `Invalidate`, `SetWindowlessFrameRate`, `SendExternalBeginFrame` | view state and frame pacing |
| `CefFrame::LoadURL`, `ExecuteJavaScript`, process messages, `CefV8Handler` | navigation and the JS bridge |

CEF runs a browser process, a GPU process and renderer processes. Every frame of a
windowless browser crosses processes, and the accelerated path still forces the host to
copy the texture inside the callback.

## Process model (decided by the user, 2026-11-19)

A host process and one Magma process per tab (per view). The user: the host creates a
subprocess for every tab, they are all independent, and one can be killed, stopped or frozen
without killing the main process.

- **View process.** One Magma process per tab with its own real window, as Magma runs today.
  Input, focus, rendering and popups work natively in it; nothing is forwarded or copied.
- **Host.** Starts view processes and places their windows into its own window: parent,
  position, size, show, hide; suspends, resumes or kills a process. It knows nothing about
  pages. The user (2026-11-19): we have a normal browser process, work with it, no abstraction
  on top that sends or forwards events.
- No CEF stage: the Megabrowser is built directly on Magma processes and this host.

Read 2026-11-19:
- Gecko expects to be embedded this way: `nsWindow::GetParentWindowBase` notes that "a child
  window can be embedded inside a HWND which is not associated with a nsIWidget"
  (`widget/windows/nsWindow.cpp:1590-1592`); `GetBounds` converts to the parent HWND's
  coordinates whatever the parent is (`:2563-2576`), `GetScreenBounds` and
  `WidgetToScreenOffset` ask the system (`:2617-2626`, `:3715-3721`), so popups of an embedded
  view open at the right place.
- `SetParent` does not change `WS_CHILD`/`WS_POPUP`: the host sets `WS_CHILD` and clears
  `WS_POPUP` before re-parenting; host and view must run in the same DPI awareness mode, or a
  cross-process `SetParent` resets the child process's DPI awareness (Microsoft Learn,
  `SetParent` remarks).
- A suspended view process does not stall the host. The `SetParent` and `AttachThreadInput`
  pages say nothing about cross-process parent/child input, so it was settled by a stand,
  `megabrowser/stands/frozen-child` (2026-11-19): a host window, a window of another process
  made its `WS_CHILD` by `SetParent`, the child process suspended with `NtSuspendProcess`.
  While the child is suspended the host still receives real mouse clicks (`SendInput`) in its own
  area and answers `WM_NULL` within 1 s; a click on the frozen child's area goes to the child, not
  the host; after `NtResumeProcess` everything works.
## Bedrock embedding API (built 2026-11-20, windowed views)

`vge/bedrock/host/vge_bedrock.h`, implemented by `host/VgeBedrockHost.cpp` as `vge_bedrock.dll`
(`host/build.cmd`). The host links only this small library; it never loads a browser engine.
Every view is a Magma process (`VgeBedrockTest.exe --window <url>`) whose real window becomes a
child of the host window, as the process model above says. All calls are made on the thread that
called `vge_bedrock_initialize`; events arrive through that thread's ordinary message loop, so
there is no pump call.

| Call | What happens |
|---|---|
| `vge_bedrock_initialize({runtime_path, keymap_path})` | message-only receiver window, process watch timer |
| `vge_view_create({parent_hwnd, url, profile_dir, x, y, w, h}, callbacks)` | starts the view process with `VGE_PARENT_HWND`, `VGE_HOST_HWND` (the receiver), `VGE_PROFILE_DIR`, `VGE_KEYMAP` |
| `vge_view_destroy` | terminates the process |
| `vge_view_load_url`, `vge_view_go(delta)`, `vge_view_command("back"/"reload"/"zoomIn"/...)` | `WM_COPYDATA` "load"/"go" or the `VgePageCommand` message to the view's receiver |
| `vge_view_execute_script` | evaluated in the page global through `AutoEntryScript` and `JS::Evaluate` (not a `<script>` element, so page CSP does not block it, as CEF's `ExecuteJavaScript`) |
| `vge_view_find(text, backwards, match_case)` | find in page, `NULL` closes |
| `vge_view_set_bounds`, `vge_view_set_hidden`, `vge_view_set_focus` | the view window, moved with `SWP_ASYNCWINDOWPOS` |
| `vge_view_suspend` | `NtSuspendProcess`/`NtResumeProcess`; while suspended the library does not touch the view window and applies bounds and visibility after resume |
| `vge_view_is_responding`, `vge_view_native_window` | |

Callbacks: `ready` (first non-blank frame, the window is shown), `state` (url, title, back,
forward, loading, zoom), `console` (level and text of `console.*` calls in the page, and
uncaught errors and warnings with source and line), `open_url` (a link or `window.open` asking
for a new tab or window), `command` (a keymap command for the host), `find_result`, `responsive`,
`exited` (process ended, exit code).

Rules for the host: hide a view before suspending it, and destroy views (or call
`vge_bedrock_shutdown`) before destroying their parent window: a window cannot be moved or
destroyed while its thread is suspended.

`host/sample` is the proof: two views in one window; it runs `execute_script`, receives console
messages of three levels and an uncaught error with its location, navigates with `load_url` and
`go(-1)`, finds two matches, hides and suspends one view and resumes it, then exits with 0.

JS bridge: in a view started by the library (`VGE_BRIDGE=1`) the top document gets
`window.vge` before its scripts run: `vge.call(name, args)` returns a promise, the host receives
`host_call(call_id, name, json_args)` and answers with `vge_view_host_reply(view, call_id, json,
is_error)` (an error rejects with `Error(message)`); `vge_view_post_message(view, json)` reaches
`vge.addEventListener("message", event => event.data)`. Tabs of the Megabrowser do not get it.

Not built yet: the windowless view
(frames as a shared texture), which belongs to the separate task of replacing CEF inside Unreal
(`docs/tasks/unreal-cef-replacement.md`); its stage 1 design is kept below.

## Where Bedrock goes further than CEF

- A view is one process that does everything for its page (no separate browser, GPU and
  renderer processes behind it), and the host does not load a browser engine at all; a frame
  crosses to the host only as a shared texture and a fence value, never through IPC.
- Accelerated windowless frames are handed over with an explicit D3D11 fence and value, so
  the host can sample the texture directly on its own device without copying and without a
  keyed mutex. The texture stays valid until the next `accelerated_paint`.
- Host-driven frames: with `vge_view_set_frame_rate(view, 0)` the page renders only when the
  host calls `vge_view_begin_frame`, so a game engine can tie page frames to its own frame.
- Memory budget: the runtime returns cold private pages to the OS and follows the OS low
  memory signal; `memory_budget_mb` caps it further.

## Read before stage 1 (2026-11-19)

Gecko has no child windows any more. `widget::WindowType` is `TopLevel`, `Dialog`, `Popup`,
`Invisible` (`widget/InitData.h:16-21`), and `nsWindow::Create` takes the parent HWND only from an
`nsIWidget` (`widget/windows/nsWindow.cpp:1003-1004`); a parent passed to `CreateWindowExW` makes
a top-level window owned by it, not a `WS_CHILD`. `nsWindow::WindowStyle` has no child style
(`:1421-1450`). So CEF's `SetAsChild` (a `WS_CHILD` window inside the host HWND,
`internal/cef_win.h`) has no Gecko counterpart to wrap. Ways to give a host a windowed view:
- a Gecko top-level window turned into a child of the host by `SetParent` and `WS_CHILD`; every
  place where `nsWindow` treats its bounds as screen coordinates, activation and focus of a
  top-level window, and the DirectComposition target must then be read and adapted;
- an owned popup kept over the host's client area (the overlay approach of the gdcef fork,
  commit `bbb92d8`, "windowed overlay mode with SetWindowPos");
- the windowless path (stage 4) shown by the runtime in a plain child window of its own.

## Stage 1 design: rendering a view without a window (read 2026-11-19)

What Gecko already has, read in code:
- `RenderCompositorANGLE` takes the D3D11 device from ANGLE (`GetDeviceOfEGLDisplay`,
  `gfx/webrender_bindings/RenderCompositorANGLE.cpp:79-101`) and draws into a D3D11 texture
  wrapped as an EGL pbuffer (`eglCreatePbufferFromClientBuffer` with `EGL_D3D_TEXTURE_ANGLE`,
  `:647-655`); the texture is the swap chain's back buffer, and the frame ends with
  `Present` (`:443-545`). After each frame it signals a `FenceD3D11` (`:448-450`), a fence that
  can be shared between processes (`CloneFromHandle`, `:547-553`).
- `RenderCompositor::Create` picks the compositor from the compositor widget: a headless
  widget gets software WebRender (`RenderCompositor.cpp:200-206`), a Windows widget gets ANGLE
  (`:237-241`).
- `HeadlessWidget` is a complete `nsIWidget` without a native window: size, focus, synthesized
  mouse, wheel and touch events (`widget/headless/HeadlessWidget.cpp`, 571 lines); its
  compositor widget is `HeadlessCompositorWidget` (`GetCompositorWidgetInitData`, `:131-134`).
- `nsIWidget::CreateCompositorSession` forces software WebRender for a headless widget
  (`widget/nsIWidget.cpp:1478-1486`).

Design:
- The view process creates a `HeadlessWidget` in texture mode. Its compositor widget init data
  carries the mode; `CreateCompositorSession` does not force software WebRender for it, and
  `RenderCompositor::Create` gives it a new `RenderCompositorTexture`.
- `RenderCompositorTexture` is `RenderCompositorANGLE`'s drawing path without the swap chain and
  DirectComposition: a `B8G8R8A8` texture created with `D3D11_RESOURCE_MISC_SHARED_NTHANDLE` on
  ANGLE's device, wrapped as the pbuffer; at the end of a frame it signals the shared fence and
  posts "frame ready" (fence value, dirty rects) to the channel. On resize it makes a new
  texture and sends its handle, duplicated into the host process.
- The page lives in a docshell whose top widget is that headless widget; no `nsIAppWindow`, no
  chrome document. Template: `nsAppShellService::CreateWindowlessBrowser`
  (`xpfe/appshell/nsAppShellService.cpp:383-445`) builds exactly this in the parent process:
  a stub `nsIWebBrowserChrome`, a widget without a window (there a `PuppetWidget`, which does
  not render), `BrowsingContext::CreateIndependent`, `nsOpenWindowInfo`, and
  `nsWebBrowser::Create(chrome, widget, browsingContext, nullptr, openWindowInfo)`. The content
  process does the same in `BrowserChild::Init` (`dom/ipc/BrowserChild.cpp:464-475`). Ours
  passes the texture-mode headless widget and our own `nsIWebBrowserChrome`, and leaves the
  docshell visible.
- Input from the host arrives on the channel and is dispatched through the widget, as
  `HeadlessWidget` already does for synthesized events.

## Build stages (each part of the final system)

1. View process rendering without a window: our own widget and compositor widget, and a
   WebRender compositor that draws through ANGLE into a shared D3D11 texture and signals a
   shared fence after each frame.
2. Host library and channel: spawn a view process, load a URL, title, load state and console
   events, frames handed to the host; kill, suspend and resume a view.
3. Input and IME from the host into the view process.
4. JS bridge (`window.vge`) over the channel.
5. Sample host showing views in its own window, and the Megabrowser shell as the first real
   host.
