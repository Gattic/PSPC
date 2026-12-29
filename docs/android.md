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
is left to the caller, as for any Android project. Native code is compiled with `-O2` in every
variant: Android's default Debug CMake configuration is unoptimized, which makes the interpreter
and software rasterizer several times slower on an emulator; debug symbols are still produced.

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
- Without a hardware GE renderer, 3D-heavy games spend most of their time in the portable
  software rasterizer; on the unaccelerated x86_64 emulator this is far slower than real time.

## Verification

The debug and release APKs were built for both ABIs. On the API 35 x86_64 AVD, the release APK
was used for the long real-game run; the debug variant also builds its native code with `-O2`.
Verified on device:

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
VBlank stream. To reach the post-globe screens without a KVM AVD, triangle rasterization was
temporarily bypassed through runtime debugging while the game logic advanced, then restored
before the title and profile-entry frames were rendered and captured. Real-time progression
still requires a KVM-accelerated AVD or a physical device; this is an emulator-speed limit, not
an observed runtime defect.

On the desktop Linux build, the fixture-free CMake build and CTest suite passed (40/40 tests,
with `pspc_decrypt_tests` excluded because it requires external M33 fixtures). The AOT pipeline
tests discover the Ninja and CMake used to configure the build from `CMakeCache.txt`, so they
pass with a minimal `PATH`.
