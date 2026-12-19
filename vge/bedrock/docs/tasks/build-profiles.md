# Build profiles: assemble only the modules a product needs

## Request (user, 2026-11-18)

Features must not be one big piece. A build is assembled from modules, so each product gets
exactly what it needs and the smallest bundle. Examples named by the user:
- Embedded UI: only page rendering and the V8 runner, driven by the host. No sandbox, no
  web security rules, nothing else.
- Game runtime: UI, JavaScript and WebGPU.
- Full browser: everything a safe, useful browser needs.

## State of the build today (read 2026-11-18)

`config/mozconfig` already removes: WebRTC, accessibility, crash reporter, background tasks,
EME, Web Speech, JPEG XL, parental controls, Necko Wi-Fi, geckodriver, WebDriver, sandbox,
tests, SpiderMonkey JIT (V8 is the only engine). `moz.configure` turns on `MOZ_PLACES`.

`dist/bin` of the current objdir holds, besides `xul.dll` (200 MB, not yet split into
code and symbols): `dxcompiler.dll` (Dawn), `libEGL.dll` and `libGLESv2.dll` (ANGLE, WebGL),
`gkcodecs.dll`, `mozavcodec.dll`, `mozavutil.dll` (media), `nss3.dll`, `freebl3.dll`,
`softokn3.dll` (TLS), `onnxruntime.dll` and `mozinference.dll` (local ML inference), and the
Windows App SDK DLLs.

## To do

1. List every module of the build with its size, its configure switch if one exists, and what
   depends on it.
2. Define the profiles as configure fragments (`config/profiles/<name>`), with the module list
   of each and a size gate per profile.
3. Where Gecko has no switch for a module (inside `xul.dll`), add one in the build, so the code
   is not compiled in rather than compiled and disabled by a pref.
4. Decide which modules can be separate libraries loaded on first use, so one installed runtime
   can serve several profiles.
5. A test per profile: the profile's own pages work, and an excluded module's API is absent.
