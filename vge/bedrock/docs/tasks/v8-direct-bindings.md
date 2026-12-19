# V8 direct bindings for hot DOM calls

Status: in progress (2026-11-20).

## Why

On the RTS after "Ready", Magma misses 1-41 vsyncs per 5 s, Chrome 0-4 (quiet machine, occlusion tracking
off). The main-thread profile shows our binding layer where Chrome has none: every object argument of a
generic call gets a JSAPI cell (`InvokeNative` -> `ValueFromV8` -> `ObjectFromV8` -> `NewObjectCell`:
private-key lookup, `SetPrivate` on the page's object, `v8::External`, weak handle, two hash-set inserts),
dictionaries are read property by property through JSAPI and proxy interceptors, buffer sources are pinned
through `AutoJSAPI`. `queue.writeBuffer` was 6.6% of the main thread, `beginRenderPass` 3%.

Chrome's Blink bindings read V8 values directly. The direct path in `Codegen.py` (`V8DirectTarget`,
`CGV8DirectCall`) does the same for the types it supports and falls back to the generic call
(`DirectSlowPath`) whenever a value does not fit, so the slow path still produces every spec error.

## Measure

`test/webgpu-call-cost.html`, ns per call, median of 7 runs. `VGE_V8_DIRECT_OFF=1` turns the direct callbacks
off for A/B on one build. Chrome through `tools/chromebench.mjs` with `BENCH_URL`.

## Stage 1 (done, 3ebb8e82e8)

Optional arguments (default value or `Optional<T>`, `undefined` = missing), `[EnforceRange]` integers up to
64 bits, enums. Direct off / on / Chrome:

| call | off | on | Chrome |
|---|---|---|---|
| draw(3) | 100-150 | 50 | 70 |
| drawIndexed | 150-200 | 100 | 65 |
| setVertexBuffer | 200 | 100-150 | 85 |
| setIndexBuffer | 200 | 100 | 75 |
| dispatchWorkgroups | 150 | 100 | 55 |
| writeBuffer, same array | 1200 | 1300 | 125 |
| writeBuffer, new array | 2550-2750 | 2900-3200 | 1260 |
| beginRenderPass + end | 5800-6200 | 6000-6200 | 1340 |

## Stage 2: buffer sources (done, d0bbf83649)

`AllowSharedBufferSource` arguments of methods listed in `V8_DIRECT_BUFFER_SOURCE_METHODS` are read with
`ArrayBufferView::GetContents` (on-heap contents copied into 64 bytes of stack, off-heap viewed in place) or
`ArrayBuffer::Data`, and passed as `mozilla::dom::BufferSourceView` to a native overload. Resizable and
growable buffers take the slow path. Listed: `GPUQueue.writeBuffer`. Same array 1250 -> 150-200 ns, new array
3050-3600 -> 200 ns (Chrome 125 and 1260).

## Stage 3: dictionaries and sequences (done)

A dictionary argument (required, or optional with `{}` default) whose members are all supported gets a
generated `V8DirectRead_<Dictionary>` reader per interface namespace. Members are read in the dictionary's order
with `DirectReadMember`: own data properties only, an accessor or a property found on the prototype sends the call
to the slow path, so the fast path runs no script and the slow path rereads from scratch. The object must be plain
(`Object.prototype` of the callee's realm or null, no interceptors). Supported members: primitives, enums,
strings, interfaces, unions of interfaces, nested and nullable dictionaries, sequences read by index from plain
arrays whose `@@iterator` and `%ArrayIteratorPrototype%.next` are untouched (holes go slow), and the
`(sequence<double> or Dictionary)` union. Missing members get their defaults, required members missing go slow,
and `IsAnyMemberPresent` matches the generated `Init`.

`test/webgpu-renderpass-check.html` (22 cases, values and error messages) prints the same with direct on and off.
`beginRenderPass + end`: 6000-6200 -> 2800-3200 ns (Chrome 1340).

## Also open

- `NewObjectCell`: `objectCells` and `youngTails` are `unordered_set`s touched on every cell; `objectCells`
  serves diagnostics only.
- Wrappers created per call (`GPURenderPassEncoder_Binding::Wrap` on every `beginRenderPass`).
