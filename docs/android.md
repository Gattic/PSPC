# PSPC for Android

The Android app packages the existing PSPC runtime as a JNI-loaded native library
(`libpspc.so`). It does not reimplement the emulator in Java: boot, the kernel and HLE,
the interpreter, the software renderer, media and networking all run in the same C++ code as
the desktop builds.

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
`./android/gradlew -p android :app:assembleRelease` builds the release variant; release signing
is left to the caller, as for any Android project.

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
  up to three folders deep and reads PBP/ISO titles, IDs and icons. SAF documents are exposed to
  the native runtime through a short-lived `/proc/self/fd` symlink, keeping seek and mmap working.
- **Playing.** Tapping a game opens the emulator screen in landscape with immersive system bars.
  Touch controls are drawn over the framebuffer: D-pad, analog nub, L/R, face buttons and
  SELECT/START. A connected gamepad is also mapped (D-pad, left/right stick, A/B/X/Y, shoulders,
  triggers, Start/Select, and Mode as HOME).
- **Quitting.** Back opens a confirmation dialog. Confirming stops the guest scheduler cleanly
  and returns to the library; leaving the activity also stops the running game.
- **Settings.** Volume, touch-control visibility, networking, ad hoc server, reported firmware
  version, and optional PSPC Network server/ID fields are stored in app preferences.

## Android platform backends

- **Video and presentation:** EGL/GLES2 over a `SurfaceView`, presenting the 480x272 guest
  framebuffer as an aspect-preserved RGBA texture. The renderer detaches before the surface is
  destroyed and reattaches when a new surface is provided.
- **Audio:** AAudio output with a lock-free stereo ring buffer fed by the runtime mixer.
- **Media:** `AMediaCodec` for MP3/AAC audio and H.264 video; `AImageDecoder` for JPEG and image
  decoding; `stb_truetype` with system fonts as the PPGE fallback.
- **Networking:** plain HTTP over POSIX sockets with redirects, chunked decoding, timeouts and
  cancellation. HTTPS is not implemented in the Android transport yet and reports a clear error.
- **Threads:** bionic has no `ucontext`, so guest thread scheduling uses a small AArch64/x86_64
  context-switch routine in `src/android/fiber_switch_*.S`, carrying the floating-point
  environment through `fenv_t`. Guest floating-point control maps between x86 MXCSR and
  AArch64 FPCR/FPSR (`src/common/fp_control.h`).

## Current limitations

- Games run in the interpreter (`aot = false`); native AOT compilation needs a host compiler and
  is not available inside the app.
- HTTPS and the online PSPC Network sign-in UI are not implemented. The settings fields expose
  the existing server/ID configuration, and the runtime's plain-HTTP transport is used where
  supported.
- The XMB and firmware installation UI are not provided. Firmware-specific resources such as
  Sony PGF fonts are not bundled; games and homebrew that rely on the built-in HLE and fallback
  fonts run without them.
- Plugin and desktop-launcher parity features (SEPlugins selection UI, server management, etc.)
  are not exposed on Android.
- Only `arm64-v8a` and `x86_64` are built.

## Verification

The debug APK was built for both ABIs and installed on an API 35 x86_64 emulator. Verified on
device:

- cold start, bundled asset extraction and library scanning of a synthetic PBP (title, ID and
  size shown);
- launching a synthetic guest ELF PBP: runtime boot, guest thread fiber switching, EGL
  presentation and AAudio output remained alive without crashes;
- clean stop via the Back/Quit dialog: the scheduler reported `Exited with code 0` and returned
  to the library;
- `libpspc_decrypt.so` extracted with execute permission and ran `pspc-decrypt version` as the
  app UID.

On the desktop Linux build, the portable FP/CMake changes were regression-checked with the
fixture-free CMake build and CTest suite after the AOT SDK header install was updated for
`common/fp_control.h`.
