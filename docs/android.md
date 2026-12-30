# PSPC for Android

The Android app packages the existing PSPC runtime as a JNI-loaded native library
(`libpspc.so`). It does not reimplement the emulator in Java: boot, the kernel and HLE,
the interpreter, the software renderer, the GLES 3.1 hardware GE renderer, media and networking
all run in the same C++ code as the desktop builds.

## Requirements

- Android SDK with Platform 36 and build-tools (the project uses `compileSdk 36`, `minSdk 30`).
- Android NDK `28.2.13676358` and CMake `3.31.6` installed through the SDK manager.
- JDK 17 or newer (JDK 21 was used for verification).
- A connected device or emulator with `arm64-v8a` or `x86_64`.

The checked-in Gradle wrapper uses Gradle 8.11.1 and Android Gradle Plugin 8.9.3.

## Building

From the repository root:

```bash
export ANDROID_HOME="$HOME/Android/Sdk"
./android/gradlew -p android :app:assembleDebug
```

The debug APK is written to `android/app/build/outputs/apk/debug/app-debug.apk`.
`./android/gradlew -p android :app:assembleRelease` builds the release APK. Release signing is
loaded from the local file `~/.config/pspc/upload-keystore.properties` (or the path passed with
`-PpspcKeystorePropertiesFile=/path/to/upload-keystore.properties`). The properties file contains
`storeFile`, `storePassword`, `keyAlias` and `keyPassword`; keep it and the keystore outside this
public repository. If the properties file is absent, Gradle produces the unsigned release APK.
Native code is compiled with `-O2` in every variant: Android's default Debug CMake configuration
is unoptimized, which makes the interpreter and software rasterizer several times slower on an
emulator; debug symbols are still produced.

The Gradle build invokes the root CMake project with the NDK toolchain for both ABIs. It builds:

- `libpspc.so` — the portable runtime plus the JNI bridge (`src/android/pspc_jni.cpp`) and the
  Android host backend (`src/runtime/host/android_host.cpp`).
- `libpspc_decrypt.so` — the separate GPL-3.0-or-later `tools/pspc-decrypt` executable, packaged
  as a native library so it is extracted with executable permissions. The runtime runs it as a
  subprocess for encrypted modules and the KIRK service, preserving the same license boundary as
  the desktop builds.

Bundled runtime tables (`data/*.csv`, `data/*.json`) are copied into the APK assets and unpacked
into the app-private data directory on first start.

## Using the app

- **Game library.** Put games in the app's external Games folder
  (`Android/data/org.gattic.pspc/files/Games`) or tap **Add folder** and choose a folder through
  the Storage Access Framework. The library scans ISO, CSO, ZSO, DAX, JSO, PBP, PRX and ELF files
  up to three folders deep and reads PBP/ISO titles, IDs and icons. SAF documents stay open for
  the library or the running game; their descriptors are duplicated into fd-backed random-access
  sources in the native runtime (`vfs::OpenFileSource(int)`, `media::MountDiscFd`). This keeps
  seeking and ISO/PBP reading working under scoped storage without copying large images or
  reopening provider files through `/proc/self/fd` paths.
- **Playing.** Tapping a game opens the emulator screen in landscape with immersive system bars.
  Touch controls are drawn over the framebuffer: D-pad, analog nub, L/R, face buttons and
  SELECT/START. A connected gamepad is also mapped (D-pad, left/right stick, A/B/X/Y, shoulders,
  triggers, Start/Select, and Mode as HOME).
- **Quitting.** Back opens a confirmation dialog. Confirming stops the guest scheduler cleanly
  and returns to the library; leaving the activity also stops the running game. The emulator runs
  in a private `:emulator` process that is retired after a game stops, so every launch starts
  with fresh runtime/HLE state while the library process stays alive.
- **Settings.** Volume, touch-control visibility, networking, ad hoc server, reported firmware
  version, PSPC Network server/online ID and the opt-in "Send crash reports" checkbox are stored
  in app preferences. The PSPC Network section also has online ID/password fields and **Sign in**,
  **Register** and **Sign out** actions; the password is only used for the request and is not
  saved, while a successful sign-in stores the normalized server, online ID and session token.
  Changing the server or online ID clears the stored token. Turning crash reports off clears
  queued reports.
- **Crash reporting.** Off by default. The library asks once with Enable / No thanks;
  `MainActivity` passes the saved boolean into `NativeBridge.nativeStart(...)`, and
  `PspcApplication` installs a Java uncaught-exception handler that writes a schema 1 report
  directly (`reports/<id>/report.json` + `stack.txt`) when enabled. Native crashes use the
  shared POSIX signal capture and are finalized by `NativeBridge.nativeInit`. The crash
  directory is `<app files>/pspc/state/crashes`; reports are bounded (20 reports / 64 MiB /
  30 days) and uploaded over HTTPS only by `CrashUploader` on a background thread from
  `MainActivity.onResume`, using `HttpsURLConnection` (independent of the runtime's
  native transport). Cleartext traffic is disabled. Configure the collector with the
  Gradle property/environment variable `PSPC_CRASH_URL` (default `https://pspc.online`,
  passed to CMake and `BuildConfig`); a non-HTTPS or empty endpoint keeps reports local.
  See [crash-reporting.md](crash-reporting.md).

## Android platform backends

- **Video and presentation:** EGL/GLES2 over a `SurfaceView`, presenting the 480x272 guest
  framebuffer as an aspect-preserved RGBA texture. The renderer detaches before the surface is
  destroyed and reattaches when a new surface is provided.
- **GE rendering:** a GLES 3.1 hardware backend (`src/gpu/hw/gles_backend.cpp`) renders into the
  same R32UI integer framebuffer/depth textures and shared GE pixel shader as the desktop OpenGL
  backend. An offscreen EGL pbuffer context owns the GPU state; a compute shader reads finished
  surfaces back into guest VRAM, which the existing EGL/GLES2 surface presenter displays. Because
  Android devices generally lack ordered fragment interlock, primitives are drawn one at a time
  with shader-image memory barriers. Unsupported batches (for example overlapping framebuffer and
  depth memory or ranges outside the target stride) are drawn synchronously by the CPU rasterizer.
  If an ES 3.1 compute/context is unavailable, the runtime logs the error and falls back to the
  software rasterizer (`PSPC_RENDERER_REQUIRE` makes that failure fatal for tests). The backend
  reports its counters with `PSPC_GPU_STATS`.
- **Audio:** AAudio output with a lock-free stereo ring buffer fed by the runtime mixer.
- **Media:** `AMediaCodec` for MP3/AAC audio and H.264 video; `AImageDecoder` for JPEG and image
  decoding; `stb_truetype` with system fonts as the PPGE fallback.
- **Networking:** plain `http://` uses POSIX sockets with redirects, chunked decoding, timeouts
  and cancellation. `https://` is routed through `HttpBridge` using Android's
  `HttpsURLConnection` and system trust store (with the same redirects, timeouts and
  cancellation); response bodies stream through a pipe so large responses are not buffered in
  memory. `CrashUploader` continues to upload crash reports independently through Java HTTPS.
- **Threads:** bionic has no `ucontext`, so guest thread scheduling uses a small AArch64/x86_64
  context-switch routine in `src/android/fiber_switch_*.S`, carrying the floating-point
  environment through `fenv_t`. Guest floating-point control maps between x86 MXCSR and
  AArch64 FPCR/FPSR (`src/common/fp_control.h`).

## Current limitations

- Games run in the interpreter (`aot = false`); native AOT compilation needs a host compiler and
  is not available inside the app.
- PSPC Network sign-in covers server/online ID/password authentication, registration and sign-out.
  Account/friend management screens and a local PSPC Network server manager remain desktop
  launcher features. HTTPS runtime requests use the Android system trust store; custom CA
  configuration is not exposed in the app.
- The XMB and firmware installation UI are not provided. Firmware-specific resources such as
  Sony PGF fonts are not bundled; games and homebrew that rely on the built-in HLE and fallback
  fonts run without them.
- Plugin and desktop-launcher parity features (SEPlugins selection UI, server management, etc.)
  are not exposed on Android.
- Only `arm64-v8a` and `x86_64` are built.
- The GLES 3.1 GE renderer requires OpenGL ES 3.1 with compute shaders and image load/store;
  devices without it fall back to the portable software rasterizer. Hardware rendering reads
  results back to guest VRAM at sync/display rather than upscaling the presented image. On the
  unaccelerated x86_64 emulator TCG still runs far slower than real time.

## Verification

The debug and release APKs were built for both ABIs with the default GLES 3.1 renderer. On the
API 35 x86_64 AVD, the software-only real-game run used the release APK and the GLES 3.1
hardware verification used the debug APK; the debug variant also builds its native code with
`-O2`. Verified on device:

- cold start, bundled asset extraction and library scanning of the synthetic PBP and of a real
  UMD game image (`Syphon Filter: Combat Ops`, `NPUG80114`);
- SAF folder picker persistence and scanning: chosen-folder PBP and ISO entries resolve titles,
  IDs and sizes through the fd bridge, and both launch from their SAF descriptors;
- real-game boot on the API 35 x86_64 AVD: the UMD game loaded its executable, rendered the
  publisher name, ESRB rating screen and animated SCE/copyright 3D globe through EGL/GLES2 with
  the aspect-preserved 480x272 framebuffer, then faded to the title screen with the automatic-save
  notice and `PRESS THE START BUTTON`. A touch press on Cross (`0x4000`) dismissed the notice and
  the game displayed the `Enter Profile Name` on-screen keyboard. F12 capture produced non-black
  2400x1080 screenshots of the title and profile-entry screens (over 100,000 non-black source
  pixels in the 480x272 guest frame);
- GLES 3.1 hardware GE renderer: on the API 35 x86_64 AVD the device exposes OpenGL ES 3.1 through
  ANGLE/Vulkan (`Android Emulator OpenGL ES Translator` on an NVIDIA RTX 4080 SUPER); the runtime
  logged `[RUNTIME] Hardware GE renderer: gles` and HOST/GLES initialization. The real UMD game
  rendered its automatic-save notice, `PRESS THE START BUTTON` title screen and `Enter Profile
  Name` keyboard through the hardware backend. F12 capture again produced non-black 2400x1080
  screenshots (about 124,000 and 113,000 non-black source pixels in the 480x272 guest frames), and
  Start (`0x0008`) and Cross (`0x4000`) input advanced from the notice to title and profile entry;
- GLES/software equivalence probe on device: a standalone NDK test linked the Android
  `pspc_gpu_gles` and `pspc_gpu` libraries and rendered a 512x272 frame containing a color clear, a
  32x32 RGBA texture with nearest filtering and an alpha-blended rectangle through the GLES 3.1
  backend, then compared the full frame with the CPU reference: `diff=0/139264`, maximum channel
  difference 0. The CPU fallback inside the backend was also exercised with an unsupported
  depth-clear-without-depth-buffer batch and produced the same expected clear and rectangle colors;
- input and audio: Start (`0x0008`) and Cross (`0x4000`) touch presses reached the runtime and
  were logged by the Android host (`Input buttons=...`), and Cross advanced the title screen to
  profile entry. AAudio started at 44100 Hz stereo, its host output callback consumed stereo
  frames continuously (about 10-15 kHz per wall second on the slow emulator, with non-zero mixed
  peaks in `AUDIO` debug output), and the guest ATRAC3+ decode thread was active while the
  profile-entry screen was shown;
- clean stop via Back/Quit and activity exit: the scheduler reported `Exited with code 0`, the
  `:emulator` process retired, and the library process returned normally so the next launch got
  a fresh runtime;
- launching the synthetic guest ELF PBP from both direct storage and SAF: runtime boot, guest
  thread fiber switching, EGL presentation and AAudio output remained alive without crashes;
- `libpspc_decrypt.so` extracted with execute permission and ran `pspc-decrypt version` as the
  app UID.

This AVD is the only available emulator image and the current user cannot read or write
`/dev/kvm`, so TCG runs far slower than real time and guest threads can fall behind the 60 Hz
VBlank stream. During the hardware-renderer run, the guest `VSyncThread` priority was lowered in
process memory through emulator debugging so the main thread could advance through the title
screens; no source change was needed. The earlier software-only verification similarly bypassed
triangle rasterization while advancing, then restored it before capturing the title and
profile-entry frames. Real-time progression still requires a KVM-accelerated AVD or a physical
device; this is an emulator-speed limit, not an observed runtime defect.

On the desktop Linux build, the fixture-free CMake build and CTest suite passed (40/40 tests,
with `pspc_decrypt_tests` excluded because it requires external M33 fixtures). The AOT pipeline
tests discover the Ninja and CMake used to configure the build from `CMakeCache.txt`, so they
pass with a minimal `PATH`. The default (non-`--gles`) output of `tools/gl_shaders.py` is
byte-identical to the previous `opengl_shaders.h`, and both Android debug and release APKs built
successfully after the GLES backend was added.

### Android HTTPS and PSPC Network verification

Debug and signed release APKs built for both ABIs (`assembleDebug`, `assembleRelease`, including
release vital lint); the release APK was signed from local credentials stored outside the
repository under `~/.config/pspc/` and verified with `apksigner`. Verified on the API 35 x86_64
AVD with the signed release APK and with the debug APK:

- cold start, the first-run crash-report prompt, library screen and Settings dialog; a stale
  string-typed `volume` preference (`80`) was read as 80% instead of throwing a
  `ClassCastException`;
- HTTPS runtime transport: signing in to `https://pspc.online` sent `GET /v1/info` followed by
  `POST /v1/sessions` through `HttpBridge` and displayed the server's `404` response for
  `/v1/sessions`. That host is the crash collector, not a PSPC Network account server, so this
  verified TLS connection, request/response handling and error propagation rather than a
  successful HTTPS account login;
- local HTTP PSPC Network against `http://10.0.2.2:8423`: `GET /v1/info` returned 200 and
  registration (`POST /v1/accounts`) returned 201; Settings showed the signed-in account on that
  server, cleared the password field and saved the session token. Sign out sent
  `DELETE /v1/sessions/current` (204) and removed the token; signing in again sent
  `POST /v1/sessions` (200);
- the signed release APK completed the same register, sign-in and sign-out flow on the emulator,
  including the password field being cleared after success;
- the fixture-free Linux CMake build and CTest suite passed (41/41 tests with
  `pspc_decrypt_tests` excluded because it needs external M33 fixtures), including
  `crash_runtime`, and the PSPC server suite passed (202 tests, 2 skipped). The runtime
  game-network path with a game title was not exercised in this pass, and no physical device or
  Windows host was available.
