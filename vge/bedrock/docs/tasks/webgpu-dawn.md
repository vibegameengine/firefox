# Task: WebGPU on Dawn instead of wgpu

Status: in progress, decided by the user on 2026-11-17 (see `docs/decision-log.md`, WebGPU).

Done when: the RTS scene of `<demo-dir>` (`/match`) passes its loading stages
and draws, then shaders and pipelines are cached on disk under a mechanism the user controls.

## Reference

Chrome's integration, read in `<chromium-dir>`:

- client: `gpu/command_buffer/client/dawn_client_serializer.cc` (a `dawn::wire::CommandSerializer`:
  `GetCmdSpace` hands out room in a transfer buffer, `Flush` sends one `DawnCommands` command),
  `dawn_client_memory_transfer_service.cc` (buffer mapping through shared memory);
- server: `gpu/command_buffer/service/webgpu_decoder_impl.cc` (feeds the bytes to a `WireServer`
  over `dawn_native`), `dawn_service_serializer.cc`, `dawn_service_memory_transfer_service.cc`,
  `dawn_caching_interface.cc` (blob cache for Dawn);
- DOM: `third_party/blink/renderer/modules/webgpu` (`dawn_conversions.cc` maps IDL dictionaries to
  `webgpu.h` structs).

Dawn itself: `<dawn-src>` (commit 48dda1c22), docs `docs/dawn/overview.md`, `docs/building.md`.

## What exists in Gecko (wgpu)

- `dom/webgpu/*.cpp` (40 files): DOM objects that call `ffi::wgpu_client_*` (about 140 calls, 99
  client functions in `gfx/wgpu_bindings/src/client.rs`), which serialize commands.
- `dom/webgpu/ipc/PWebGPU.ipdl`: `Messages(count, ByteBuf, ByteBuf[] data, shmems[])` to the parent,
  `ServerMessage(ByteBuf)` back. Same shape as Chrome's `DawnCommands` and the wire server's replies.
- `dom/webgpu/ipc/WebGPUParent.cpp`: runs the wgpu server on the CanvasRenderer thread (32 server
  functions in `server.rs`), buffer mapping through shmem, swap chain and presentation.
- Presentation (`SharedTextureD3D11.cpp`): a D3D11 texture on the compositor device with an NT
  handle, opened in D3D12 with `OpenSharedHandle`, synchronised with a shared fence, pushed to
  WebRender as `SurfaceDescriptorD3D10` through remote textures. A read-back path exists for when
  shared textures are off.
- `dxcompiler.dll` already ships next to the runtime (wgpu loads it).

## Status

- Done: Dawn built with the Gecko toolchain and linked into xul (commit 26259a73cf); wire transport
  over `PWebGPU` (`DawnInjectInstance`, `DawnCommands`, `DawnReturn`), `vge/bedrock/webgpu/VgeDawnWire`
  with the client (wire client procs) and the server (native instance + wire server on CanvasRenderer,
  ticked with the device poll) (commit 7cef773dd7).
- Done (2026-11-18): all of `dom/webgpu` on Dawn, presentation and external textures as designed below,
  `wgpu_bindings` out of the build. The RTS reaches "Ready" and draws. Windows/D3D12 only: the DMABuf and
  IOSurface shared textures are out of the build until a Vulkan/Metal backend is added.
- Done (2026-11-18): the persistent shader and pipeline cache (step 6), per origin, in
  `%LOCALAPPDATA%\Magma\shader-cache\<origin>\` with `index.tsv`; RTS shader stage 16.3 s cold, 2.9 s warm.
  Chrome comparison in the decision log.
- Next, from the Chrome comparison: the 8.6 s gap between "Indexing scene geometry" and "Compiling
  shaders" (Chrome 0.1-0.3 s), and steady-state frames of 25-42 ms every few seconds (Chrome 8.5 ms flat).
- Was (kept for history): the DOM objects, bottom up. `ObjectBase` holds a `WGPU*` handle of the wire client and its
  release proc instead of `RawId` + wgpu drop; then `Instance::RequestAdapter` (wire client
  `wgpuInstanceRequestAdapter`, promise resolved from the callback), `Adapter` (features, limits and
  info read with `wgpuAdapterGetFeatures` / `GetLimits` / `GetInfo` instead of
  `ffi::WGPUAdapterInformation`), `RequestDevice`, `Device` and its factories, encoders, queue,
  buffers (mapping), canvas context and presentation; `WebGPUChild`'s pending-promise queues go away,
  replaced by wire callbacks.

## Design of the DOM migration (decided 2026-11-17)

Read from Blink (`third_party/blink/renderer/modules/webgpu`) and Chrome's GPU side
(`gpu/command_buffer/service/webgpu_decoder_impl.cc`) before writing.

- Every DOM object holds a wire-client handle (`WGPUDevice`, `WGPUBuffer`, ...) and its release proc in
  `ObjectBase`; `GetHandle<T>()` returns it. No more `RawId`, `GetClient()`, `GetId()`.
- The content process calls the plain `wgpu*` functions; `dawnProcSetProcs` points them at the wire client
  (`vge/bedrock/webgpu/VgeDawnWire`).
- Callbacks: `vge/bedrock/webgpu/VgeDawnCallback.h` (`OnceCallback<Info>(lambda)`, `RepeatingCallback`), mode
  `AllowSpontaneous`, so they run inside `RecvDawnReturn` like the old `RecvServerMessage` resolved promises.
  Blink uses `AllowProcessEvents` plus a posted `ProcessEvents`; we keep the Gecko timing instead.
- `GPUDevice` is created before `requestDevice` resolves (as Blink does), so the descriptor's device-lost and
  uncaptured-error callbacks hold a `WeakPtr<Device>`; `Device::Initialize(WGPUDevice)` runs in the
  request-device callback. The device-lost callback owns the uncaptured-error functor, as in Blink.
- Spec default limits for RFP and validation: `DefaultLimits()` in `SupportedLimits.cpp`, the core column of
  `dawn/native/Limits.cpp`.
- WGSL language features: `wgpuInstanceGetWGSLLanguageFeatures` on the wire instance (reserved with an
  `WGPUInstanceDescriptor`, otherwise the wire client gathers none), names as in Blink's
  `dawn_enum_conversions.cc`.
- Server (`DawnServer`): Chrome's pattern of overriding the wire-server proc table. `adapterRequestDevice` adds
  the internal features `SharedTextureMemoryDXGISharedHandle`, `SharedFenceDXGISharedHandle`,
  `SharedTextureMemoryD3D11Texture2D` and `DawnInternalUsages` when the adapter has them; `instanceRequestAdapter`
  prefers the adapter whose LUID matches the compositor device; `adapterHasFeature` / `adapterGetFeatures` hide
  the internal features from content. The overrides find their server through a thread-local set around
  `HandleCommands` and `Tick`.
- Canvas presentation, Chrome's `ReserveTexture` + `AssociateMailbox` pattern: per frame the client reserves a
  texture (`WireClient::ReserveTexture`), flushes the wire, and sends the reserved handle with the swap-chain
  owner id over `PWebGPU`; the parent allocates (or recycles) a `SharedTextureD3D11` on the compositor device,
  imports its NT handle with `wgpuDeviceImportSharedTextureMemory`, creates the Dawn texture, begins access
  (waiting on the compositor's read fences imported as `SharedFence`) and injects it with
  `WireServer::InjectTexture`. On present the parent ends access, exports the end fence
  (`wgpuSharedFenceExportInfo`, DXGI shared handle) into the `FenceD3D11` write fence and pushes the
  `SurfaceDescriptorD3D10` to the `RemoteTextureOwnerClient`, as before. Without shared textures (software
  WebRender) the parent injects an ordinary texture and reads it back into a `BufferTextureData`.
- External textures use the same reserve / import / inject path for their planes.

## Glue to build

1. Dawn static libraries (`native`, `wire`, `platform`, `proc`) built with the Gecko clang (out dir
   `<dawn-src>\out\vge`, D3D12 only), linked into xul like `wee8.lib`, plus Dawn's headers and
   the generated `webgpu.h`.
2. Client side: the DOM objects call the `webgpu.h` API through the Dawn wire client instead of
   `ffi::wgpu_client_*`. A `CommandSerializer` writes into the buffer that `PWebGPU::Messages` sends;
   `ServerMessage` feeds `WireClient::HandleCommands`. A client `MemoryTransferService` over Gecko
   shared memory for `mapAsync` and `writeBuffer`.
3. Server side: `WebGPUParent` owns a `dawn::native::Instance` (D3D12, adapter matched to the
   compositor's LUID, as `GetCompositorDeviceLuid` does today) and a `WireServer`; a server
   serializer sends replies with `ServerMessage`; a server `MemoryTransferService`.
4. Presentation: the existing shared D3D11 texture is imported with Dawn's `SharedTextureMemory`
   (DXGI shared handle) and the device fence with `SharedFence`; the remote texture path to WebRender
   stays as it is.
5. External textures (video): after the scene works.
6. Cache: a `dawn::platform::Platform` whose `CachingInterface` (`FindKey` / `LoadData` / `StoreData`)
   stores compiled shaders and driver PSO blobs on disk.

   User's scope (2026-11-17): nothing beyond what a browser does for shaders, only a cache that is
   persistent, understandable and managed by hand. The first run warms it, later runs reuse it.
   - One folder per site (origin) inside a cache directory that is easy to find.
   - One file per entry, and next to them an index a person can read: which shader or pipeline
     (label, entry point), size, when it was last used.
   - Deleting entries, a site's folder or the whole cache by hand is safe: the runtime rebuilds
     whatever is missing on the next open.
   - Not in scope: ahead-of-time warming from a manifest, a JS API for the cache.

## Later: hardware ray tracing

Asked by the user on 2026-11-17, after Dawn works in Gecko. Neither WebGPU nor Dawn has ray tracing
(nothing in `dawn.json` or Tint); wgpu has `EXPERIMENTAL_RAY_QUERY` (DXR 1.1 inline `RayQuery<>`, SM 6.5).
Reference to read in full first: ThreeRT by Meshy (https://github.com/meshy-dev/ThreeRT, MIT), a native
JS runtime with a Rust + wgpu path tracer on ray-tracing hardware behind a three.js-style API. The kit
engine already builds BLAS/TLAS in compute shaders, so ray query would replace its software traversal.
