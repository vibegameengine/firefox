# Worker scripts loaded without the page main thread

## Problem (measured 2026-11-18)

RTS `/match`, Gecko profiler: the 22 module workers of the BVH pool wait 1.3-2.5 s each in
`LoadAllScripts`, the scene worker 2.4 s; scene BVH `expand` 1951 ms against Chrome's 701 ms.
With an idle main thread (`test/worker-tree-probe.js`) 22 module workers on the real
`treeJob.worker.ts` answer after 442 ms, Chrome after 91 ms.

Cause: every worker script and every module of its graph is loaded through the page main
thread. `WorkerScriptLoader::DispatchLoadScripts` (`dom/workers/ScriptLoader.cpp:763`) posts
`ScriptLoaderRunnable` with `NS_DispatchToMainThread`; `WorkerScriptLoader::LoadScript`
(`:905`) builds the channel (`ChannelFromScriptURL`, `:107`, `NS_NewChannel` with the
worker principal, security flags, content policy type, referrer, cookie jar) and opens it;
`NetworkLoadHandler` receives the response on the main thread. Necko is main-thread bound:
`nsHttpChannel::AsyncOpen` and its callbacks, `nsIOService::NewChannel*`, `nsHttpHandler`
(`MOZ_ASSERT(NS_IsMainThread())` throughout `netwerk/base/nsIOService.cpp`,
`netwerk/protocol/http/nsHttpChannel.cpp`, `HttpBaseChannel.cpp`). Firefox avoids part of
this because its parent process main thread is not the page thread; Magma is one process,
so the two are the same thread.

## How Chrome does it

The main worker script is fetched in the browser process through the network service and
handed to the renderer ready (`content/browser/worker_host/worker_script_fetcher.h`,
`dedicated_worker_host.cc`); imports and modules are fetched by the worker thread through
its own URLLoaderFactory. The renderer main thread is never involved.

## What runs on Necko's socket thread already

`nsHttpTransaction` (request, response head, body pipe to a consumer event target given to
`Init`, `nsHttpTransaction.cpp:188`) and `nsHttpConnectionMgr` (connections, TLS, HTTP/2,
HTTP/3; `AddTransaction` posts to the socket thread, `nsHttpConnectionMgr.cpp:362`) do not
need the main thread. `nsHttpChannel` on top of them does: cache, cookies, redirects,
content decoding, CORS, security checks.

## Design (decided 2026-11-18)

A network thread in the process (Chrome's network service running in-process) serves worker
script requests end to end: the worker's loader posts the request there instead of to the
main thread and gets the bytes back on its own thread.

Building blocks that Gecko already runs off the main thread:
- `TRRServiceChannel` (`netwerk/protocol/http/TRRServiceChannel.cpp`) is an `HttpBaseChannel`
  bound to the thread that creates it (`mCurrentEventTarget`): transactions, redirects
  (`SyncProcessRedirection`), alt-svc. TRR creates it off the main thread with a thread-safe
  `TRRLoadInfo` (`netwerk/base/TRRLoadInfo.h`, `netwerk/dns/DNSUtils.cpp:69`). Its TRR specifics
  are mostly behind `LoadIsTRRServiceChannel()`; the rest (forced `no-cache` headers, urgent
  priority) gets the same guard, so the class becomes the general off-main HTTP channel.
- Its two main-thread hops: proxy resolution (`ResolveProxy`) is replaced by proxy info the
  caller supplies from a per-origin cache filled once on the main thread; content decoding
  (`DoApplyContentConversions`) is replaced by an `nsHTTPCompressConv` built on the current
  thread (its only main-thread need is an eTLD lookup for telemetry).
- `OffThreadCSPContext` (`dom/security`) holds the worker's CSP policies parsed on the worker
  thread; `nsCSPPolicy::permits` checks `script-src` for imports there.

Pieces of our own:
- `VgeNetwork` thread and request path in `dom/workers/loader`: eligibility, request headers
  (Accept, Referer by policy, Origin, Sec-Fetch-*), mixed-content and CORS checks, MIME check,
  and the hand-off of bytes to the worker thread in place of `NetworkLoadHandler`.
- Cookies: the cookie store is main-thread only (`CookiePersistentStorage`). A thread-safe index
  of sites that have cookies, kept current from the main thread's `cookie-changed`
  notifications, lets the network thread serve requests for sites without cookies; a site with
  cookies goes the existing main-thread path.
- HTTP cache: requests revalidate through `cache2` from the network thread (stage 2 of this
  task, before it is called done).

Order of stages (each is part of the final system): module imports and `importScripts` of a
worker over http(s); then the HTTP cache; then the worker's top-level script (principal and
policy container from the response, done today on the main thread in
`NetworkLoadHandler::DataReceivedFromNetwork`); then `fetch()` from workers. Anything the
network thread does not serve (other schemes, service-worker-controlled clients, sites with
cookies until the cookie path exists) keeps the main-thread path.

## Stage 1 state and critic round 1 (2026-11-18)

Built and measured: scene BVH `expand` in the RTS 2002 ms with the path off, 962 ms on
(Chrome 701). Testing it under PHC found three defects of our JSAPI layer that the faster
worker start exposed; they are fixed in the same change:
- script privates (`ScriptFetchInfo`) were never reference-counted, so a dynamic `import()`
  read a freed object; they now follow SpiderMonkey's `ScriptSourceObject::setPrivate`;
- the deferred-delete graveyard was global and drained by any thread, so a worker's module
  data could be deleted on the main thread; entries now carry their owner;
- gray-anchor buffers were shared by all isolates, and one isolate's GC cleared buffers another
  isolate's marking was filling; they are now per runtime.

Critic round 1 findings, to close before stage 1 is done:
1. Redirects. A 3xx reaches the MIME check and is cancelled before the fallback runs, and
   `SyncProcessRedirection` parses `Location` without a base URL. The channel follows a
   same-origin redirect itself; a cross-origin redirect, 401 and 407 go to the main thread
   before any response check.
2. A response with `Set-Cookie` goes to the main thread, which stores the cookie.
3. Origin attributes of the worker principal reach the load info and the connection key.
4. TRR-only behaviour left in the shared channel (`SetIsTRRTransaction`, HTTP/3-first lookup,
   negative-cache refresh) gets the `LoadIsTRRServiceChannel()` guard.
5. `AddStandardRequestHeaders` off the main thread reads a snapshot of user agent and accept
   headers published by the main thread, never the lazily rebuilt members.
6. Each worker loader gets its own task queue, so decoding runs in parallel across workers.
7. The per-origin proxy cache is cleared when proxy settings change and is not filled under
   PAC.
8. Graveyard owners are runtime ids, not isolate addresses; gray-anchor buffers of a dead
   runtime are reused, not leaked.
9. `ScriptData` gets a lifetime tied to the V8 script, so script privates are released.
10. HTTP cache (stage 2).

Closed in rounds 1-3 (items 1-8 above, plus):
- a 3xx carrying `Set-Cookie` is not followed in the channel; it goes to the main thread;
- a same-origin redirect keeps `Referer` and `Sec-Fetch-*`;
- the load uses the origin attributes of the worker's partitioned principal, the regular
  principal's only behind a proxy when `privacy.partition.network_state.connection_with_proxy`
  is off, as `StoragePrincipalHelper::GetOriginAttributesForHttpConnection` does;
- remaining class finalizers run before the isolate is disposed, so what they defer is
  executed;
- gray-anchor buffers of a worker thread are freed when the thread exits;
- the proxy cache drops results resolved under an older proxy configuration;
- the cookie index knows the latest expiry per site and answers "unknown" until the cookie
  database is loaded.

## CSP on the network thread (2026-11-18)

A worker with CSP policies keeps the network-thread path. Each loader parses the worker's
policies once (`OffThreadCSPContext::ParsePolicies`, the same source and parser the worker's
own CSP context uses) into a thread-safe snapshot, `OffMainThreadCSP`. The check is
`OffThreadCSPContext::PermitsLoadWithoutViolation`: the directive from
`CSP_ContentTypeToDirective` and `nsCSPPolicy::permits` over every policy, as
`nsCSPContext::permitsInternal` does. The network thread only ever allows: any violation,
report-only included, sends the load to the main path, which blocks and reports exactly as
before, so no reporting is duplicated. Worker loads carry no nonce, no integrity metadata and
are not parser-inserted on the main path either; `TRRLoadInfo` answers those three fields with
the same values.

Redirects: the off-main channel asks an `nsIChannelEventSink` from its notification callbacks
before following, as `CSPService::AsyncOnChannelRedirect` does on the main path. The sink is a
small object holding only the policy snapshot and is set only when the worker has policies,
because an HTTP/2 or HTTP/3 connection keeps the callbacks of the transaction that opened it
(`nsHttpConnection::Activate`) until the connection closes. While the channel follows
same-origin redirects only, the redirect check cannot fail (paths are not compared after a
redirect, and scheme, host and port equal the checked original); it is the check that applies
once cross-origin redirects stay on the network thread.

`MOZ_LOG=WorkerNetwork:4` logs which path served each load (`network-thread`,
`main-thread`, `main-thread-fallback`). `test/run-net-worker.py` runs both pages of
`test/net-worker-server.py` and fails when any load took another path than expected; with
`VGE_WORKER_NETWORK_OFF=1` it fails.

## `ScriptData` lifetime: what holds it today (read 2026-11-18)

- Script cells (`NewScriptCell`, `jsapi/scripts/VgeJsScripts.cpp:125`) are allocated from the cell
  pool but get no `CellKind` and no `managed` flag, so `ReleaseUnmarkedManagedCells`
  (`jsapi/VgeJsRuntime.cpp`) never frees them; `KindOfCell` answers `Script` for them by default.
- `ScriptData::unbound` is a strong `v8::Global<v8::UnboundScript>`, so the V8 script never dies.
- Two per-thread registries point at the data without owning it: `gScriptsByV8Id` (stack frames,
  errors, saved frames) and `gReferrers` (the referrer id in the script's host-defined options,
  read by dynamic `import()` in `VgeJsModules.cpp:624`).

Design (SpiderMonkey's model: a script lives while the GC can reach its `JSScript` or any function
of it):
1. Script cells become managed cells of their own kind, marked through `TraceKind::Script` edges
   like strings, and swept in `ReleaseUnmarkedManagedCells`.
2. When a script cell is swept, `unbound` is released; the V8 script then lives only as long as
   V8 reaches it (any function of it, a module, the compilation cache).
3. `OriginFor` already creates one host-defined options array per compile, and the V8 script holds
   it strongly; a weak handle on that array is the signal that the V8 script is gone. Its callback
   only counts down and buries the deletion; the graveyard deletes the `ScriptData` (releasing the
   private through `ReleaseScriptPrivate`) and clears both registry entries if, at that moment,
   it still has no cell, no live V8 script and no holder.
4. Module data, stencil `mainData` and JSM functions follow the same two-sided rule; each creation
   site (`VgeJsScripts.cpp:183, 381, 804`, `VgeJsStencil.cpp:268`, modules) is checked against it.

Done (2026-11-18). As built:
- script cells are managed cells (`CellKind::Script`, list `managedScripts`); stack and persistent
  roots of kind `Script` are traced (both were missing), and a module traces its script cell;
- `ScriptData` lives while it has a cell, a live V8 script (the options link above; for data made by
  `ScriptForFunction` from a function of eval code, a weak handle on that function) or a holder (the
  module object, a stencil's `mainData` until it is handed over or the stencil is released);
- the deletion is buried and rechecks the rule, so data a new cell reached in the meantime lives on;
- every burial on the owner thread posts a graveyard drain task (before, the graveyard drained only
  on the next compile call);
- JSM function entries go with their data; at runtime destruction everything left is taken out of
  the registries first, then privates are released, then the data is deleted.

V8 keeps a compiled script in its compilation cache until its bytecode is flushed by age
(`bytecode_old_time`, 180 s, counted by unforced full GCs only), so a script's data is freed some
minutes after its last use, as the V8 script itself is. `test/run-script-lifetime.py` inserts and
removes 10000 inline scripts and starts and terminates 8 workers, under `--stress-flush-code`, and
fails unless the data of the main thread falls from the peak to at most 200; it passes with 26 left.
A 270 s run with ordinary GCs only showed the same release once the bytecode had aged. The stand
also creates and removes 50 iframes with module scripts; their 100 module scripts stay in V8's
compilation cache even under `--stress-flush-code` (with `--no-compilation-cache` they go, and 26
are left as without frames), so the runner turns the cache off and allows at most 50 left.

Known limits left by critic round 2:
- data made by `ScriptForFunction` for eval code lives while the function it was made from lives;
  V8 offers no handle on the script of eval code (its host-defined options are the caller's), so
  another function of the same eval code may later get fresh data and a new `JSScript`;
- executing a script with an environment chain registers one more V8 id per execution until the
  data dies;
- a burial made on a thread other than the owner waits for the owner's next drain;
- persistent roots are traced by two copies of the same switch (`VgeJsRuntime.cpp`,
  `gc/VgeJsTracing.cpp`).

## Stage 2: HTTP cache on the network thread (design, 2026-11-18)

Today every off-main load goes to the network, so a worker's imports are downloaded again on
every page load, and nothing it fetches is stored. The main path and the network thread must
share one cache: the same entries, keys and freshness rules, so a script cached by one path is
served by the other.

What can run off the main thread (read in code):
- `CacheStorage::AsyncOpenURI` (`netwerk/cache2/CacheStorage.cpp:26`) has no main-thread
  assertion; entry callbacks come back on the opening thread.
- the freshness and validation rules are free functions: `nsHttp::ValidationRequired`,
  `nsHttp::GetHttpResponseHeadFromCacheEntry`, `nsHttp::DetermineFramingAndImmutability`
  (`nsHttp.h:260-277`), `nsHttpResponseHead::ComputeFreshnessLifetime`, `ComputeCurrentAge`,
  `MustValidate`, `UpdateHeaders` (304 merge).

What the main path does that the network thread repeats, by the same code where it is free and
by a faithful copy where it is a member of `nsHttpChannel`:
1. storage: `DiskCacheStorage` with `LoadContextInfo(anonymous, oa)` where `oa` are the origin
   attributes of the partitioned principal (`GetLoadContextInfo(nsIChannel*)`,
   `netwerk/base/LoadContextInfo.cpp:110`, through `GetOriginAttributesForNetworkState`); these
   differ from the connection's attributes behind a proxy, so the channel takes them separately.
   Open on the main path: `AsyncOpenURI(uri, "", OPEN_NORMALLY | CHECK_MULTITHREADED, callback)`
   for a GET; the network thread opens with `OPEN_PRIORITY | OPEN_NORMALLY` and gets its callbacks
   on the opening thread
   (`nsHttpChannel::OpenCacheEntryInternal`, `:5033-5135`); an entry whose key is not the URI
   (a No-Vary-Search sibling, `NoteCacheEntryKeyMatch`, `:5149`) is not used.
2. check (`OnCacheEntryCheck`, `:5283`): no-store request, method, cached head, non-redirect 3xx
   refused, `Vary` (`ResponseWouldVary`), validation by `nsHttp::ValidationRequired`. A partial
   entry (Content-Length differs from the stored size) is refetched whole; byte-range resumption
   stays a main-path feature.
3. fresh entry: the cached head becomes the response head and the entry's input stream is pumped
   to the listener on the network thread.
4. stale entry: `If-None-Match` / `If-Modified-Since` from the cached head; a 304 merges headers
   into the cached head (`ProcessNotModified`, `:4911`), updates the entry's metadata and
   expiration, and serves the cached body; any other response replaces the entry.
5. store (`InitCacheEntry`, `AddCacheEntryHeaders`, `UpdateExpirationTime`, `:5897-6420`):
   request method, request headers named by `Vary`, the response head, the security info for
   https, the expiration time; the body is written through a tee as it arrives, undecoded, as
   the main path stores it.
6. anything the copy does not cover (a range request, alt-data, compression dictionaries, an
   entry the main path is writing right now) takes the main-thread path, like the cases of stage 1.

Test: a page whose module worker imports scripts with `Cache-Control: max-age`, `ETag` and
`Last-Modified` responses, loaded twice; the server counts requests and conditional requests,
the path log shows which path served each, and the second load must make no request for the
fresh script and a 304 for the revalidated one, on the network thread.

### Stage 2 state (2026-11-18)

Built in `TRRServiceChannel` (`UseHttpCache`, `OpenCacheEntry`, `CheckCacheEntry`, `ReadFromCache`,
`ProcessNotModified`, `MaybeStoreResponse`), switched off by `VGE_WORKER_HTTP_CACHE_OFF`. The
`nw-cache` case of `test/run-net-worker.py` passes: the second worker makes no request for a
`max-age` script and gets 304 for the `ETag` and `Last-Modified` ones, on the network thread.

Measured cost on the RTS (dev server: every module `no-cache` with a weak `ETag`, so each load is
a conditional request, a 304, a cache read and a metadata write): per-load time (open to bytes,
`MOZ_LOG=timestamp,WorkerNetwork:4`) median 114-236 ms with the cache, 34-74 ms without; scene
`expand` mostly 1.5-3.4 s against 0.8-1.7 s. Phase log `MOZ_LOG=OffMainCache:4`:
- reading the body from the cache took ~100 ms: 2364 of 3463 reads found no bytes in memory. The
  main path opens the input stream during the entry check so the disk read overlaps the request
  (`nsHttpChannel::OnCacheEntryCheck`, `:5671`); done the same way, and entries opened with
  `OPEN_PRIORITY` so reads use the `READ_PRIORITY` level;
- concurrent loads of one URL from 22 workers wait for the entry being revalidated. A trial with
  `OPEN_BYPASS_IF_BUSY` sent them to the network instead; it was removed again, because the main
  path sets that flag only for `LOAD_BYPASS_LOCAL_CACHE_IF_BUSY` (`nsHttpChannel.cpp:5101`), which
  worker script loads never carry, so the network thread waits for a busy entry exactly as the
  main path does.

### Stage 2 after critic rounds 1-2 (2026-11-19)

Fixed after the critics: cancel while the entry is opening, suspend before the entry arrives, 304
accepted only after a conditional request, stale-while-revalidate, the request headers the main
path adds for `LOAD_BYPASS_CACHE` (`Pragma` and `Cache-Control: no-cache`) and `VALIDATE_ALWAYS`
(`Cache-Control: max-age=0`), a 304 whose merge fails dooms the entry and falls back to the main
path instead of serving an empty body, and the load flags.

Load flags, read in code. The main path's channel takes the worker's load flags and then, in
`nsLoadGroup::AddRequest` (`nsLoadGroup.cpp:435-443`), the group's flags at that moment: while a
document load is the group's default request it merges `mLoadFlags | mDefaultLoadFlags`
(`MergeLoadFlags`), once the document has loaded (`nsDocLoader::DocLoaderIsEmpty` clears the
default request, `nsDocLoader.cpp:816`) only `mDefaultLoadFlags` (`MergeDefaultLoadFlags`). So
after `location.reload(true)` an import made while the page is still loading bypasses the cache,
and one made after it has loaded does not. The load group lives on the main thread, so it keeps
exactly the value `AddRequest` would merge in a thread-safe cell (`net::LoadGroupFlags`, an
atomic in a thread-safe refcounted object, `netwerk/base/LoadGroupFlags.h`), updated by
`nsLoadGroup::PublishMergedLoadFlags` on every change of the flags or the default request. The
worker holds the same cell (`WorkerLoadInfo::mLoadGroupFlags`, taken through
`LoadGroupFlags::For` wherever the worker's load group is set), and the network thread reads it
per load: `worker->GetLoadFlags() | cell`. The main path replaces the worker's flags by the
docshell's default load flags (`ScriptLoader.cpp:984-988`), but those are the browsing context's
default load flags, which the docshell also sets on its load group
(`nsDocShell::SetLoadGroupDefaultLoadFlags`), so they are already in the cell. The first
version took a snapshot of the group's flags when the worker was created and so bypassed the
cache after every reload; the `nw-cache-reload` case caught it. `LOAD_ONLY_FROM_CACHE`,
`LOAD_FROM_CACHE`, `LOAD_NO_NETWORK_IO` and `INHIBIT_CACHING` go to the main path.

Tests, `test/run-net-worker.py`, all pass, and each case was first run on the main path
(`VGE_WORKER_NETWORK_OFF=1`) to take the expected requests from it:
- `nw-cache`: second worker, no request for a `max-age` script, 304 for `ETag` and
  `Last-Modified`, a script cached by the page's main path served to the worker from the cache and
  the reverse;
- `nw-cache-reload`: `reload(true)` after the page has loaded, the import is served from the cache
  (one request), flags 0 on both paths;
- `nw-cache-reload-loading`: `reload(true)` while an image keeps the page loading, the import
  bypasses the cache (two requests), flags 0x200 on both paths;
- `nw-cache-bypass`: the browsing context's default load flags set to `LOAD_BYPASS_CACHE` by the
  host (`VGE_DEFAULT_LOAD_FLAGS`, as devtools "disable cache" does), every import goes to the
  network on both workers; this is the case that fails if the group's default flags are left out.
Regressions: window proxy 24 of 24, `run-script-lifetime.py` pass (peak 10126, 26 left).

Measured on the RTS, quiet machine, 8 runs each, warm caches (`bench.py`, `stage-probe.js`):
- main path: scene `expand` 1629-1867 ms, "Ready" 11.9-13.8 s;
- network thread with the cache: `expand` 738-911 ms in 7 runs, 2061 ms in one, "Ready"
  10.9-11.9 s;
- network thread without the cache (`VGE_WORKER_HTTP_CACHE_OFF=1`): `expand` 746-872 ms, "Ready"
  10.3-11.5 s.
The cost of the cache on this dev server is that every module is `no-cache`: each load is a
conditional request, a 304, a cache read and a metadata write, as on the main path. The occasional slow `expand` with the cache (1 of 8 here, 3 of 8 with the phase log on),
explained 2026-11-19 from the game code and the phase log:
- the scene worker creates its pool of 22 tree workers when its module loads
  (`traceScene.worker.ts:10-11` in the game), and `expand` (`:41-44`) waits for free workers;
  a worker that has not finished loading its module graph (about 157 modules, 3464 loads for the
  pool) delays `expand`;
- in the fast runs the pool's loads (about 28 thousand phase-log events, all 3464 loads) end
  2-2.75 s before the `[BVH:scene]` line, before `expand` starts; in the slow runs (2183 and
  1872 ms) they fall in the last second before it, inside `expand`;
- with the cache each load is slower: the dev server sends every module `no-cache`, so each of
  the 22 workers revalidates the same URL, and concurrent requests for one entry wait for each
  other (open to entry available up to 285 ms at p90). Chrome's HTTP cache has the same rule:
  one transaction in the headers phase of an entry at a time
  (`chromium/net/http/http_cache.h:482-502`), so this serial revalidation is common browser
  behaviour, not a defect of the copy; the main path waits the same way and its `expand` is
  1.6-1.9 s every run.
It does not follow the number of disk reads (1306 disk reads 847 ms, 1027 reads 2183 ms).

Differences from the main path that cost a request but never wrong data: the network thread
serves from the cache and stores only 200 responses without `Set-Cookie`; the main path also
caches 203 and redirects (`nsHttpChannel.cpp:3384-3440`).

### Request headers like the main path (2026-11-19)

- Referer is computed by Gecko's own code: `ReferrerInfo::ComputeSameOriginReferrerOffMainThread`
  follows `ComputeReferrer` step by step for a load that is same-origin with its triggering
  principal and is not a document load (sending policy, scheme, secure-to-insecure, cross-origin
  sending policy, spoofing, exposable URI, same-origin policy, trimming, length limit). The one
  main-thread input, whether the default policy is the one for third-party trackers, is taken
  once per worker on the main thread in `WorkerLoadInfo::SetPrincipalsAndPolicyContainerFromChannel`
  (`ReferrerInfo::IsThirdPartyTrackerIsolated`, split out of `GetDefaultReferrerPolicy` so there
  is one source). The referrer prefs it reads are now `RelaxedAtomic*` in `StaticPrefList.yaml`
  so the network thread reads their current values. Fixed on the way: for `importScripts` of a
  top-level worker the main path uses an empty policy (`ReferrerInfo::CreateForFetch`,
  `ScriptLoader.cpp:1019`), the copy had used the worker's policy.
- DNT, Sec-GPC and Priority are added in `TRRServiceChannel::SetPrivacyAndPriorityHeaders` before
  a network request, as `nsHttpChannel::SetDoNotTrack`, `SetGlobalPrivacyControl` and
  `SetPriorityHeader` do; `privacy.donottrackheader.enabled` is now atomic too.
- Test: the server logs Referer, DNT, Sec-GPC and Priority of every request. On the default
  prefs both paths send the same headers line for line (`Priority: u=4`). `nw-headers-prefs`
  turns on DNT, GPC and `network.http.referer.trimmingPolicy=2`; the main path sends
  `Referer: http://localhost:5191/`, `DNT: 1`, `Sec-GPC: 1`, `Priority: u=4`, and the network
  thread the same. All 7 cases pass; window proxy 24 of 24, script lifetime pass.

A failure to create or open the channel on the network thread now goes to the main path
(`ScriptLoaderRunnable::Run` calls `FallBackToMainThread`, `ScriptLoader.cpp:1514-1518`) instead
of failing the load. Test `nw-open-fails` makes `AsyncOpen` fail (`VGE_WORKER_NETWORK_FAIL_OPEN`):
both imports go to the main path and all 11 checks of the page pass.

Tests added 2026-11-19, expectations taken from the main path, all 9 cases pass:
- `nw-csp`: under a worker CSP that allows only `/nw/allowed/`, a static module import from an
  allowed place loads on the network thread, a static import from a blocked place fails the
  module graph with a worker error, `importScripts` from an allowed place works on the network
  thread and from a blocked place throws;
- `nw-base`: a cookie set by one import and expired by the next (`Max-Age=0`) is gone;
- `nw-cookie-expiry`: after the only cookie of a site expires (`Max-Age=1`, then 2.5 s), the next
  import goes through the network thread again and the server sees no `Cookie`, as on the main
  path.
Observed cost, by design of stage 1: a response with `Set-Cookie` is handed to the main path,
which requests the URL again (`expiry-set.js` is requested twice on the network-thread run).
