# Opt-In Crash Reporting — Design and Plan

Status: implemented. Linux and live-collector verification are recorded in section 10;
Windows runtime/UI checks still need a Windows host.

PSPC should be able to capture what went wrong when it crashes, store a bounded report
locally and (when the user has opted in) deliver it to the project's crash collector so a
developer can reproduce the crash environment. Consent is explicit, default-off,
per-installation and revocable from every platform's Settings UI.

Relevant existing code:

- settings and paths: `src/common/settings.{h,cpp}`, `src/common/app_paths.{h,cpp}`
- runtime crash hooks: `src/runtime/core/backtrace.{h,cpp}`, `src/runtime/core/memory.cpp`,
  `src/common/log.{h,cpp}`, `src/runtime/runtime.cpp`
- desktop launchers and settings: `src/frontend/launcher.cpp` (Windows),
  `src/frontend/settings_dialog.cpp` (Windows),
  `src/frontend/launcher_gtk.cpp`, `src/frontend/gtk_dialogs.cpp` (Linux)
- Android: `src/android/pspc_jni.cpp`,
  `android/app/src/main/java/org/gattic/pspc/{MainActivity,EmulatorActivity,PspcEnv,NativeBridge}.java`,
  `android/app/src/main/AndroidManifest.xml`
- HTTP clients: `src/net/http_client.h` (WinHTTP/libcurl; Android plain HTTP only),
  `server/` (Python standard-library servers and tests)

## 1. Required outcomes

1. **Opt-in setting on Linux, Windows and Android.** One clear control, labelled
   "Send crash reports", is visible in the Settings UI of each platform and persists
   across restarts. The default is off.
2. **First-use prompt.** On the first GUI launch after this feature ships (when no
   decision has been recorded), the launcher/app asks once whether to enable crash
   reporting, with an explicit **Enable** button. Dismissing or declining records the
   decision as off and does not nag again; the user can still enable it later in Settings.
3. **Call stack capture.** When PSPC crashes while reporting is enabled, capture the host
   call stack of the crashing thread (with module-relative offsets, symbols where
   available and guest AOT function mapping), plus the crashing exception/signal details
   and registers. Fatal internal errors (`Fatal(...)`) are captured too.
4. **Reproduction environment.** Capture OS and architecture, PSPC version/build,
   graphics backend actually in use (software, OpenGL, D3D11, WARP, GLES or none, plus
   GPU vendor/renderer/version/driver strings), CPU/RAM and other hardware details,
   renderer settings, firmware version, game identity, loaded modules/plugins, approximate
   guest thread state, and a bounded recent log tail.
5. **Store and deliver.** Reports are written atomically into a bounded local queue, then
   uploaded by an opted-in client to a collector. Upload failures never block startup or
   gameplay. Turning the setting off stops capture and upload and clears queued reports.

Non-goals: telemetry, analytics, game-content collection, screenshot/save-file upload,
full-memory dumps, remote control, automatic crash reproduction, and a public report
browsing API.

Requirement traceability:

| Requirement | Design | Acceptance |
|---|---|---|
| Easily toggle-able Settings control on Linux, Windows and Android | 3.1, 3.3 | Phase 1 gate; 8.3, 8.4, 8.5 |
| First-use prompt with an **Enable** button | 3.2, 3.3 | Phase 1 gate; 8.3, 8.4, 8.5 |
| Collect and store PSPC's call stack on crash | 4.2–4.6, 5.2 | Phase 2 gate; 8.2 |
| Collect OS, active graphics backend, hardware and other reproduction context | 4.4, 5.2 | Phase 2 gate; 8.2, 8.6 |
| Store and deliver reports under explicit opt-in only | 2, 5, 6 | Phase 2/3 gates; 8.6, 8.7 |

## 2. Privacy and consent contract

- **Default off.** With `crash_reports` off, no crash handlers are installed for
  reporting, no crash directory is created, no crash data is written, and no upload
  connection is made. Existing stderr fatal output and core-dump behavior are unchanged.
- **One consent covers capture, local storage and upload.** Enabling the setting enables
  both local capture and upload to the configured collector endpoint. The prompt and
  Settings note say where reports are sent (the configured collector host) and how to
  turn it off.
- **What is collected:** crash signal/exception, fault address, registers, call-stack
  frames, module names/offsets/build IDs, guest thread snapshot, AOT guest function
  mapping, OS/architecture, CPU/RAM, GPU backend and GPU strings, renderer/runtime
  settings relevant to reproduction, firmware reported version, game disc ID/title,
  loaded host/AOT/M33 module names and hashes, plugin names/hashes, recent bounded log
  messages, app/build versions.
- **What is never collected:** game images, saves, screenshots, firmware files, memory
  dumps, account credentials/tokens (`np_token`), online ID, network server addresses,
  absolute user paths, input history, or the contents of `pspc.ini`.
- **Redaction:** logs and error strings pass through a fix-up pass that removes known
  secrets loaded from settings (at minimum `np_token`), replaces the user's home
  directory prefix with `~`, and truncates long strings. Settings are copied by explicit
  whitelist, never by dumping the file.
- **Revocation and deletion:** switching the setting off deletes all pending raw and
  queued report files. Turning it off while a game is already running stops capture on
  the next runtime start; reports already uploaded cannot be recalled, and the prompt
  says so in plain language.
- **Server treatment:** reports are untrusted data. The collector validates size/schema,
  never executes uploaded content, stores files under generated IDs, rate-limits
  unauthenticated submissions, and exposes no public listing/download route.

## 3. Opt-in model, settings and first-use prompt

### 3.1 Settings keys and persistence

Add two boolean settings to `settings::Settings` (`src/common/settings.h`) and to the
`Keys()`, `Set()`, `Get()` and template code in `src/common/settings.cpp`:

| Key | Default | Meaning |
|---|---|---|
| `crash_reports` | `0` | User's opt-in. Shown in Settings as "Send crash reports". |
| `crash_reports_asked` | `0` | Internal marker recording that the first-use prompt was answered. Not shown as a control. |

`crash_reports_asked` is an internal setting so desktop launchers get atomic
`settings::Load`/`Save` persistence and existing comment-preserving writes for free. The
Linux GTK settings dialog must skip it (the same way it already skips `np_token`) and the
Windows dialog simply does not create a control for it. `pspc.ini`'s generated template
documents both keys as crash-reporting opt-in state. Existing `ParseBool` values
(`0/1`, `true/false`, `yes/no`, `on/off`) work unchanged.

Add runtime state: `runtime::Options::crashReports` (bool, default false), filled from
`Settings::crashReports` in `ApplySettings` in `src/frontend/main.cpp` (and overridable
with the existing `--set crash_reports=1` command-line mechanism). Android mirrors the
keys in SharedPreferences (`PspcEnv.KEY_CRASH_REPORTS`, `KEY_CRASH_ASKED`) and passes the
boolean through `NativeBridge.nativeStart(...)` into `runtime::Options`.

The collector endpoint is build configuration, not a normal settings control: a CMake
cache string `PSPC_CRASH_URL` (compiled into the runtime/launchers as the default
endpoint; Android passes the equivalent build-config constant to Java) with an optional
advanced `crash_server` setting override for self-hosted collectors and local tests. The
default public endpoint is `https://pspc.online`; only HTTPS endpoints are accepted. An
empty endpoint means local capture only; the uploader skips the network step.

### 3.2 Prompt lifecycle

The prompt is owned by GUI entry points only:

- Windows: `pspc-launcher` (`src/frontend/launcher.cpp`) after the main window is created.
- Linux: the GTK launcher (`src/frontend/launcher_gtk.cpp`) after the main window is
  shown. `--list`, `--help` and display-less invocations never prompt.
- Android: `MainActivity` (`android/app/src/main/java/org/gattic/pspc/MainActivity.java`)
  when the library opens, after `NativeBridge.ensureInit(this)`.
- Direct `pspc` runtime CLI runs never prompt; they capture only when
  `crash_reports=1` is already set.

Prompt rule:

```
if (!settings.crashReportsAsked && !settings.crashReports):
    show "Enable crash reporting?" prompt
    Enable       -> crash_reports=1, crash_reports_asked=1 (save, preserve ini comments)
    No thanks    -> crash_reports=0, crash_reports_asked=1 (save)
    dismissed/X  -> crash_reports=0, crash_reports_asked=1 (save)
if settings.crashReports is already 1: skip the prompt (treat as answered)
```

Every dismissal path records the decision, so the prompt appears exactly once. If saving
settings fails, show the write error using the existing settings error path and do not
write the asked marker; the prompt may appear again on the next launch rather than
pretending consent was recorded. The Enable button is the primary/affirmative button and
is never pre-checked; nothing is enabled until it is clicked. The dialog has two actions
only: **Enable** and **No thanks**. When Enable is chosen, the launcher updates its
in-memory settings, installs its own launcher capture for the rest of the session, and
the next runtime/game start reads the saved `crash_reports=1`.

Suggested wording (adapt per native dialog style, keep meaning and disclosure):

> **Help improve PSPC by sharing crash reports?**
> If PSPC crashes, it can save a report with the crash call stack, what the game and
> runtime were doing, your OS, graphics backend, hardware details and recent log
> messages, and send it to the PSPC crash collector at `<endpoint host>`. Game files,
> saves and screenshots are not included. You can turn this off any time in Settings.

For platforms/builds with no endpoint configured, the prompt either omits the "send it
to" sentence and says reports stay on this device, or is skipped when reporting is
unavailable. Release builds are expected to have an endpoint.

### 3.3 Per-platform Settings UI

**Windows (`src/frontend/settings_dialog.cpp`, `src/frontend/launcher.cpp`)**

- Add `IDC_CRASH_REPORTS` checkbox labelled "Send crash reports" to the existing settings
  dialog, load it from `s.crashReports`, write it back in `Apply`, and enlarge/reflow the
  generated dialog template if needed (`Template(..., 415, 322)` currently). Keep the
  existing comment-preserving `settings::Save` path.
- Add the first-use prompt as a small modal dialog owned by the main launcher window,
  with an accessible label. Skip it in snapshot/automation modes unless a new
  `PSPC_LAUNCHER_SNAPSHOT_DIALOG=crash_prompt` selects it, and ensure existing snapshots
  seed `crash_reports_asked=1` in their fixture or are unaffected.
- On saving Settings with crash reporting turned off, clear queued crash reports.

**Linux GTK (`src/frontend/gtk_dialogs.cpp`, `src/frontend/launcher_gtk.cpp`)**

- `settings::Keys()` drives the GTK settings form, so add `crash_reports` to the `bools`
  set, give it the label "Send crash reports" and a tooltip describing capture, upload
  and the endpoint, and exclude `crash_reports_asked` from the form (extend the existing
  `if (key == "np_token") continue;` skip list).
- Show the first-use prompt from the GTK launcher after the window is shown, using the
  same two-button semantics and saving through `settings::Save`. Do not show it before
  `--list`/CLI dispatch or when no display can be opened.
- When the toggle is saved off, clear queued crash reports.

**Android (`MainActivity.java`, `PspcEnv.java`, `EmulatorActivity.java`)**

- Add `KEY_CRASH_REPORTS` (default false) and `KEY_CRASH_ASKED` (default false) to
  `PspcEnv`, with accessors. In `MainActivity.showSettings()`, add a "Send crash reports"
  `CheckBox` and a short explanatory note (data collected, no game files/saves, endpoint
  host, off clears queued reports). Persist both with the dialog's Save action.
- In `MainActivity.onCreate`, if the decision is unanswered, show an `AlertDialog` with
  "Enable" (positive) and "No thanks" (negative). Treat back/outside dismissal as "No
  thanks" via the cancel listener, and save `crash_reports_asked=true` on every outcome.
  Do not show the prompt from `EmulatorActivity` during gameplay; direct emulator starts
  stay off until the user answers in the library.
- Pass `PspcEnv.crashReports(this)` into `NativeBridge.nativeStart(...)` so the
  `:emulator` process configures native capture consistently.

## 4. Capture architecture

### 4.1 Components

New shared crash module linked through `pspc_common` so the runtime and desktop launchers
use one implementation (Android uses the same POSIX native path):

| File | Responsibility |
|---|---|
| `src/common/crash_report.{h,cpp}` | Report schema and JSON/text serialization, raw-record decoding, finalization, redaction, retention/pruning, queue bookkeeping. No runtime/guest dependencies. |
| `src/common/crash_context.{h,cpp}` | Preallocated session/environment snapshot: build, OS, CPU/RAM, runtime settings whitelist, renderer/GPU info, game/module/plugin table, bounded module registry, log-ring access. Written by the owning process at safe points. |
| `src/common/crash_platform_win.cpp` | Windows unhandled-exception/fatal capture, frame collection, stack-overflow fiber handoff, raw-record writer. |
| `src/common/crash_platform_posix.cpp` | Linux/Android signal capture, per-thread altstack hook, `ucontext` register capture, bounded unwind, raw-record writer. |
| `src/net/crash_upload.{h,cpp}` | Desktop upload queue flush over `hostnet::HttpExchange` (WinHTTP/libcurl); lives in `pspc_net` because `pspc_net` already depends on `pspc_common`. Android uses its Java uploader. |
| `src/runtime/core/crash_runtime.cpp` | Runtime hook-up: guest thread snapshot, AOT module/guest-function registry, renderer name/GPU strings, fatal-hook integration, `Options::crashReports` lifecycle. |

`src/common/log.cpp` gains a bounded in-memory log ring (fixed preallocated storage,
sequence-guarded writes, snapshot copy) enabled only when crash reporting is on. The
crash handler only copies from it; it never formats or allocates.

### 4.2 What is captured and when

Reporting is installed once per process when `crash_reports` is enabled:

- **Runtime process** (`pspc` desktop, `:emulator` Android native runtime): installed
  from `backtrace::InstallFatalHook()` before `mem::Init`, so the guest-memory fault
  handler is the first SIGSEGV handler and chains real host faults to the crash handler.
- **Desktop launchers** (`pspc-launcher` Windows/GTK): installed after settings load and
  the prompt decision, with process role `launcher` and no guest/renderer fields.
- **Android Java layer**: a `PspcApplication` (`android:name` in the manifest) installs a
  `Thread.UncaughtExceptionHandler` that writes a Java report (exception class, message,
  stack trace, OS/device/build fields, opted-in settings) before delegating to the
  default handler. Native crashes remain covered by the shared POSIX handler.

Capture paths:

1. **`Fatal(...)` path** (guest invalid jumps/instructions, strict memory, internal
   invariant failures): runs ordinary code, so it writes a complete structured report
   with best-effort symbolization, guest state and log tail, then preserves the existing
   stderr message, `logging::Shutdown()` and exit code 3.
2. **Host hardware fault/signal**: writes a minimal raw crash record (see 4.3) and then
   restores the default action and re-raises the signal so core dumps and exit status
   behave as before. On Windows, generic unhandled exceptions are captured through
   `SetUnhandledExceptionFilter`; the existing vectored handler keeps its special
   stack-overflow fiber handoff (extended to capture a report) and debugger checks.
3. **Stack overflow**: POSIX handlers run on alternate signal stacks; every host thread
   PSPC creates gets `backtrace::PrepareThread()` registering its altstack (guest
   scheduler host thread, GPU/transform workers, audio/network threads). Windows uses the
   existing 256 KiB crash fiber to capture after `EXCEPTION_STACK_OVERFLOW`.
4. **Guest memory faults are not crashes by default**: `mem::Init`'s handler continues to
   swallow bad guest accesses; only strict-mode `Fatal` or an unhandled host fault
   reaches the crash reporter. Tests must verify a normal ignored guest fault creates no
   report.

Install/uninstall is reference-counted and restores previous handlers, because runtime
tests call `runtime::Run` repeatedly in one process. When disabled, `Install` is a no-op
and no crash directory or handler is created.

### 4.3 Async-safe raw capture

The crash handler must not allocate, take application locks, call the filesystem
directory API, or use stdio:

- At install time (normal context), create `<state>/crashes/` and
  `<state>/crashes/incoming/`, remove stale `.tmp` files, pre-build the fixed-size module
  registry and environment snapshot, and allocate one reusable raw buffer (bounded, e.g.
  256 KiB). Module loads and context changes publish a fresh registry/context snapshot in
  normal context (double-buffered, read-only to the handler), never inside the handler.
- In the handler: atomically claim a single crash-in-progress flag; capture fault
  info, registers (Windows `CONTEXT`, POSIX per-arch `ucontext`: x86_64 `RIP/RSP/RBP` and
  general registers; AArch64 `PC/SP/LR`), up to 64 raw return addresses
  (`RtlCaptureStackBackTrace`/`StackWalk64` on Windows, bounded `_Unwind_Backtrace` on
  POSIX/Android), the active module table, the preallocated guest snapshot and the log
  ring. Copy/log-ring accesses are bounded and lock-free.
- Format a versioned line-based raw record into the preallocated buffer. Never symbolize
  in the handler. Open `incoming/<id>.raw.tmp` with `O_CREAT|O_EXCL|O_WRONLY`, write
  with a bounded `write` loop, best-effort `fsync`, close, then `rename` to
  `incoming/<id>.raw` (atomic publish so a partially written file is never finalized).
  ID is UTC timestamp + pid + sequence, e.g. `20260726T123456Z-4242-0`.
- Reentrancy: a second thread crashing while capture is in progress exits without
  corrupting the first record. All handler operations are bounded; no retry loops on
  device failure. Then reset/re-raise (or `TerminateProcess` on Windows) to preserve
  normal crash behavior. On Windows stack overflow, the fiber performs the same capture
  and then terminates with `0xC00000FD` as today.

### 4.4 Reproduction environment snapshot

Filled by `crash_context` from safe points (startup, renderer creation, game boot,
module load, vblank):

- **Build:** `PSPC_VERSION`, new generated build ID/commit (CMake-generated
  `PSPC_BUILD_ID` in `pspc_version.h`), and `PSPC_SEM_VERSION` where available; Android
  `versionName`/`versionCode` and ABI; ELF build-ID or PE timestamp/size per module.
- **OS/hardware:** OS name and version (Windows version/build; Linux `uname` +
  `/etc/os-release` when present; Android `Build.VERSION.RELEASE`/`SDK_INT`,
  manufacturer/model/device, SoC fields guarded by API level), architecture, CPU model
  and logical/physical core count, total physical RAM, page size.
- **Graphics backend:** requested renderer setting, active GE backend name
  (`software`/`opengl`/`d3d11`/`d3d11-warp`/`gles`/`none`) and why it differs from the
  requested one, GL/GLES `VENDOR`/`RENDERER`/`VERSION` strings (already queried in
  `opengl_backend.cpp`/`gles_backend.cpp`; extend the D3D11 backend to report DXGI
  adapter description, vendor/device IDs, driver version and feature level), renderer
  scale/filter/upscale, vsync, fullscreen/window scale; SDL version/video/audio driver
  and display mode on desktop; EGL configuration on Android.
- **Runtime/reproduction config:** `aot` on/off, firmware version reported to games,
  plugins on/off, boot mode (game/XMB/recovery/POPS), loader relaunch state if relevant,
  uptime and current VBlank count. Explicit whitelist only; never `np_*` values or raw
  paths.
- **Game/modules/plugins:** game disc ID and title from PARAM.SFO (no file path), loaded
  guest module names/NIDs and AOT cache keys (module SHA-1), host module table (name,
  base, size, build ID), M33 plugin names/hashes, AOT/miss counters relevant to repro.
- **Log tail:** last bounded lines (e.g. 64 KiB) from the log ring, redacted per section 2.

### 4.5 Guest state and stack mapping

Guest threads are fibers on the scheduler's host thread, so the crashing thread's host
stack contains the guest execution path. To add guest context without touching scheduler
locks in a signal handler, the scheduler periodically publishes an immutable snapshot at
safe points (context switches, vblank): current thread name/uid/PC/RA/SP/status, VBlank,
uptime, and up to 32 threads (name/uid/PC) into a double-buffered preallocated block.
The crash record carries the last snapshot and marks it approximate. AOT module loading
registers each module's guest address ranges/entry map into the module registry so stack
frames in AOT modules record `guest module key + guest function + offset` using
precomputed tables (no `dispatch::GuestFunctionAt` call inside the handler).

### 4.6 Call-stack fidelity and symbols

- Raw frames record absolute PC plus module name, module-relative offset and module
  identity (PE timestamp/size or ELF build-ID). Host system modules may appear as
  name+offset; PSPC executable/DLLs/SOs and AOT modules are always registered.
- Windows finalization (next start or Fatal path) resolves modules with PDBs next to the
  install using `dbghelp` (`SymFromAddr`/`SymGetLineFromAddr64`, reusing existing
  `backtrace.cpp` logic); report stores symbol/file/line when found.
- Linux/Android reports remain usable without local symbols: `stack.txt` prints
  `module+offset` and guest frames, and release builds must archive unstripped binaries
  (PDB for Windows; unstripped `pspc`/`pspc-launcher`/`libpspc.so` with build-IDs for
  Linux/Android) so symbolizers (`addr2line`/`llvm-symbolizer`) can decode a report by
  build ID. This symbol-archive step is a release requirement, not a runtime download.
- Symbolization is always best-effort; failure still leaves valid offsets and guest
  state. The report states which fields were symbolized.

## 5. Report format and local storage

### 5.1 Locations

`<StateRoot>/crashes/` on every platform (`apppaths::StateRoot()`):

- Linux: `${XDG_STATE_HOME:-$HOME/.local/state}/pspc/crashes/`
- Windows: `<pspc.exe directory>/crashes/`
- Android: `<app files>/pspc/state/crashes/`

Inside it:

- `incoming/<id>.raw` — crash-time raw record published atomically by the handler
  (unfinalized; `.tmp` files are ignored and pruned after an hour).
- `reports/<id>/` — finalized bundle: `report.json` (all structured fields) and
  `stack.txt` (human-readable stack and guest summary). No minidump/core/memory file.
- `claim/` — transient claim marker used by uploaders to avoid two processes uploading
  the same report concurrently.

On Android, finalization runs in `NativeBridge.nativeInit` (library process start) using
the shared finalizer; the library process's Java uploader then reads `reports/<id>/`.

### 5.2 Schema (version 1)

`report.json` is a single versioned JSON object; all strings are length-bounded and all
arrays capped. Example shape:

```json
{
  "schema": 1,
  "crash_id": "20260726T123456Z-4242-0",
  "kind": "signal",
  "process": "runtime",
  "time_utc": "2026-07-26T12:34:56Z",
  "build": {"version": "0.1.2", "build_id": "...", "sem_version": "0x...", "platform": "linux", "abi": "x86_64"},
  "crash": {
    "signal": "SIGSEGV", "signal_number": 11, "exception_code": null,
    "fault_address": "0x0", "fault_in_guest_memory": false,
    "message": null, "thread_id": 4242,
    "registers": {"rip": "0x...", "rsp": "0x...", "rbp": "0x..."}
  },
  "stack": [
    {"frame": 0, "module": "pspc", "module_offset": "0x1234", "build_id": "...",
     "symbol": "mem::...", "file": null, "line": null,
     "guest_module": null, "guest_function": null, "guest_offset": null}
  ],
  "guest": {
    "approximate": true, "vblank": 1234, "uptime_ms": 56789,
    "thread": {"name": "MainThread", "uid": "0x...", "pc": "0x...", "ra": "0x...", "sp": "0x..."},
    "threads": [{"name": "MainThread", "uid": "0x...", "pc": "0x..."}]
  },
  "environment": {
    "os": {"name": "Linux", "version": "...", "kernel": "..."},
    "cpu": {"model": "...", "logical_cores": 16, "physical_cores": 8},
    "memory_mb": 16384,
    "gpu": {"setting": "opengl", "backend": "opengl", "vendor": "...", "renderer": "...",
            "version": "...", "driver": "..."},
    "display": {"width": 960, "height": 544, "fullscreen": false, "vsync": true},
    "sdl": {"version": "...", "video_driver": "x11", "audio_driver": "pulseaudio"}
  },
  "runtime": {"firmware": "6.60", "aot": true, "plugins": true, "render_scale": 1,
              "texture_filter": "auto", "texture_upscale": 1, "window_scale": 2},
  "game": {"id": "NPUG80114", "title": "...", "boot_mode": "game", "modules": [], "plugins": []},
  "modules": [{"name": "pspc", "role": "host", "build_id": "...", "base": "0x...", "size": 0}],
  "log_tail": {"truncated": false, "lines": ["[I][RUNTIME] ..."]},
  "upload": {"endpoint": null, "attempts": 0}
}
```

The finalizer fills `stack` symbol fields where possible, converts the raw record,
sanitizes/truncates fields, and deletes the raw file after publishing `reports/<id>/`
atomically via temp directory + rename. If the process crashes again before finalization,
the next launch finalizes pending records. Reports are identified by `crash_id`; module
paths are stored as basenames only.

### 5.3 Bounded retention and cleanup

- Limits: at most 20 finalized reports and 64 MiB total under `crashes/` (incoming +
  reports), oldest/pruned first by timestamp; a single raw record is capped at 256 KiB,
  log tail at 64 KiB, 64 stack frames, 32 guest threads, 256 modules. A report that
  exceeds the upload size is not grown; stack/log fields are truncated during
  finalization.
- Upload attempt counter and last error live in `report.json`/sidecar; the report is
  removed after a 2xx receipt, after a permanent 4xx rejection (except 429), or after 7
  failed attempts / 30 days. Every prune/delete is deterministic and tested.
- Turning `crash_reports` off deletes `incoming/` and `reports/` contents immediately
  (desktop launcher settings save calls `crash::ClearQueue(StateRoot()/crashes)`; Android
  settings save and `PspcEnv.ensureRoots` cleanup delete the directory contents). Upload
  and finalization check the current opt-in setting first and discard queued reports if
  it is now off.

## 6. Uploading and the collector

### 6.1 Client upload flow

Only when `crash_reports` is enabled:

- **Desktop:** `pspc` at startup and the desktop launchers at startup run a background
  queue flush after logging/settings are ready, so a crashed game uploads on the next
  PSPC launch even if no game is started. The flush claims a report by atomically
  renaming its directory into `claim/<id>` (or `mkdir` lock file), finalizes pending raw
  records first, sends a `POST` with:
  - URL: `<crash_server or PSPC_CRASH_URL>/v1/crashes` (only `https://`;
    empty endpoint skips upload)
  - `Content-Type: application/json`, `User-Agent: PSPC/<version>`, body =
    `report.json` (bounded ≤ 2 MiB)
  - timeouts: 10 s connect/send/receive; existing `HttpExchange`/WinHTTP/libcurl handles
    TLS.
  On 2xx the report is deleted; on 429/5xx/network timeout/connection failure the claim is
  returned for a later launch with incremented attempts; invalid/oversize 4xx drops the
  report. No UI popup, no startup blocking; failures are logged to the runtime log.
- **Android:** native reports are finalized by `NativeBridge.nativeInit`; Java
  `CrashUploader` runs on a background executor from `MainActivity.onResume` (and after
  the first-use prompt if enabled), using `HttpsURLConnection` on
  `<endpoint>/v1/crashes` with the same JSON payload/timeouts (native HTTP lacks HTTPS on
  Android; do not add a native TLS stack). Success deletes the report directory; failures
  increment attempts and leave it for the next resume. Java-process exceptions are
  written as finalized `reports/<id>/report.json` directly by the uncaught handler and
  uploaded the same way.

Two processes can race to flush; the claim rename ensures at most one uploader sends a
given report. Uploader threads never touch the crash handler state and are never started
when the setting is off.

### 6.2 Collector service (`server/pspc_crash/`)

A new small Python 3.9+ standard-library server following `server/pspc_network`'s
conventions:

- `python -m pspc_crash --db crashes.sqlite --reports-dir reports serve --listen
  0.0.0.0:8424 [--tls-cert/--tls-key] [--behind-proxy]` (TLS via certificate or reverse
  proxy; plain HTTP requests are rejected by the collector).
- `POST /v1/crashes`: `application/json` only, hard body limit (2 MiB default),
  rate-limited per client address (e.g., 30/hour), parses JSON, validates `schema == 1`,
  `crash_id` charset/length, and required top-level keys; rejects malformed/oversize
  input with 400/413/429; assigns a server-generated storage ID, writes the report
  atomically under `--reports-dir` and inserts metadata into SQLite (received time,
  schema, platform, app version, crash kind, game ID, size, SHA-256). Returns
  `201 {"id": "<storage id>"}`. No public GET/list route and never serves the stored
  files over HTTP.
- Admin CLI: `list`, `show <id>`, `delete <id>` operating on the database/files.
- Tests in `server/tests/test_crash.py`: valid upload and stored content, schema/type
  rejection, oversize rejection, rate limiting, no public retrieval route, TLS option
  plumbing (mirroring existing server tests). Update `server/README.md`.

### 6.3 Collector deployment notes

The collector has no accounts; protect it with rate limits, body caps, TLS (reverse proxy
recommended), private report storage and normal backups. It never executes uploaded
data. Reports are developer evidence; retention on the collector is an operator policy
(admin delete command provided), distinct from the client's bounded queue.

## 7. Implementation phases and touched files

Each phase ends with the listed acceptance gate; later phases depend on earlier ones but
do not require changing the public setting semantics.

### Phase 1 — Opt-in setting, Settings UI and first-use prompt (all platforms)

Deliverables:

- `src/common/settings.h/.cpp`: add `crashReports`, `crashReportsAsked`, keys, template,
  parse/serialize.
- `src/runtime/runtime.h`, `src/frontend/main.cpp`: `Options::crashReports` + `ApplySettings`.
- Windows: `src/frontend/settings_dialog.cpp` checkbox + layout; `src/frontend/launcher.cpp`
  first-use modal dialog and snapshot handling; clear queue on disable.
- Linux: `src/frontend/gtk_dialogs.cpp` bool entry/label/skip internal key;
  `src/frontend/launcher_gtk.cpp` first-use prompt after window show.
- Android: `PspcEnv.java` keys/accessors, `MainActivity.java` settings checkbox + prompt,
  `EmulatorActivity.java` and `NativeBridge.java` / `src/android/pspc_jni.cpp` pass the
  bool into `runtime::Options`.
- `docs/linux-port.md` path table mention and `docs/android.md` settings list (summary
  updates; full doc in Phase 4).

Acceptance gate: on Linux GTK, Windows launcher and Android, a fresh profile shows the
prompt once; "Enable" persists on; "No thanks"/dismiss persists off; Settings shows the
toggle and persists both directions; `crash_reports_asked` is not shown as a control;
runtime direct launch with default settings creates no crash directory and behaves as
before.

### Phase 2 — Crash capture, context snapshot, finalization and local retention

Deliverables:

- New `src/common/crash_report.{h,cpp}`, `crash_context.{h,cpp}`,
  `crash_platform_posix.cpp`, `crash_platform_win.cpp`; add sources to `pspc_common` in
  `src/CMakeLists.txt`.
- `src/common/log.cpp/.h`: bounded log ring when crash reporting enabled.
- `src/runtime/core/crash_runtime.cpp` (or extensions to `backtrace.cpp`): guest snapshot
  integration, module/AOT registry, renderer/GPU context; install/uninstall lifecycle from
  `runtime::Run` before `mem::Init`; `Fatal` hook integration.
- `src/gpu/hw/*`: expose active backend + GPU adapter/driver strings for context (GL/GLES
  strings already logged; add D3D11 DXGI info).
- `src/runtime/host/*`: SDL version/driver/display info and per-thread altstack
  registration (`backtrace::PrepareThread`) for host-created threads.
- `src/runtime/core/backtrace.cpp`: Windows VEH/SEH + stack-overflow fiber capture,
  POSIX altstack capture, restore/re-raise behavior; desktop launchers install the shared
  crash module after settings load.
- `src/android/pspc_jni.cpp` + Android `PspcApplication`/manifest for Java uncaught
  exceptions; finalization invoked from `nativeInit`.
- Retention/pruning and opt-out clearing in `crash_report.cpp`; tests in
  `tests/unit/test_crash_report.cpp` and `tests/unit/test_settings.cpp`.

Acceptance gate: with reporting enabled in an isolated state directory, a child process
that crashes with a host signal/exception produces `incoming/*.raw` and, after
finalization, `reports/*/report.json` + `stack.txt` with non-empty frames, module
offsets, registers, environment fields and guest snapshot (runtime case); `Fatal()`
produces a report without changing its exit code 3; a normal ignored guest fault produces
no report; with reporting off no files or handlers are created; handler returns/re-raises
so core-dump/signal behavior is preserved; stack overflow, concurrent crash attempts and
repeated `runtime::Run` startup/shutdown in tests do not deadlock or emit stale state.

### Phase 3 — Upload path and collector service

Deliverables:

- `src/net/crash_upload.{h,cpp}`: desktop claim/finalize/POST/delete flow over
  `hostnet::HttpExchange`, background startup in `pspc` and desktop launchers; endpoint
  from `PSPC_CRASH_URL` (CMake cache/generated define, default `https://pspc.online`) with
  `crash_server` override;
  max size/retry/attempt rules.
- Android `CrashUploader.java` (or equivalent) using `HttpsURLConnection` from
  `MainActivity.onResume`, same payload and limits; delete on 2xx, increment attempts on
  retryable failures.
- `server/pspc_crash/{__init__,__main__,server,store}.py`, `server/tests/test_crash.py`,
  `server/README.md` section.
- Tests: `tests/unit/test_crash_upload.cpp` (payload/claim/retry/limits), server tests,
  end-to-end local collector run.

Acceptance gate: a local collector receives a report generated by a crashed patched
runtime, content matches `report.json`, and the client deletes its queued copy; an
unreachable collector leaves the report queued for retry; a 400 drops it; disabling the
setting before upload deletes it and makes no request; Android AVD uploads a finalized
report over HTTPS/HTTP against a test endpoint and shows no upload attempt while off.

### Phase 4 — Documentation, release metadata and cross-platform verification

Deliverables:

- Finish `docs/crash-reporting.md` (user privacy explanation, setting/prompt behavior,
  report fields, collector deployment) or keep this plan as the design record and add the
  user-facing doc; update `docs/android.md`, `docs/linux-port.md`, `README` settings
  references, `server/README.md`.
- Release/build metadata: `PSPC_BUILD_ID` in `pspc_version.h` generation; symbol archive
  step documented for Windows PDBs and Linux/Android unstripped ELF/build-ID binaries;
  `PSPC_CRASH_URL` release configuration documented.
- Cross-platform verification matrix (below) and evidence notes.

Acceptance gate: Linux, Windows and Android matrix cases pass; existing CTest/unit/
launcher/server suites pass; symbol archive procedure is reproducible for each release
artifact.

## 8. Verification plan

1. **Settings/unit tests:** extend `tests/unit/test_settings.cpp` for both keys, defaults,
   invalid values, comment-preserving save; test path/retention/redaction/schema in
   `tests/unit/test_crash_report.cpp`; test claim/retry/payload in
   `tests/unit/test_crash_upload.cpp`.
2. **Crash process tests (`tests/runtime` / `tests/host` or unit child process):** spawn a
   child with isolated XDG/state dir and `crash_reports=1`; trigger (a) `Fatal(...)` in a
   runtime guest fixture (e.g. strict-memory/bad guest access), (b) host `SIGSEGV`/null
   dereference, (c) host stack overflow; assert raw/finalized report, frames,
   environment, guest snapshot, preserved exit code/signal, no report when setting off.
   Repeat on Windows for SEH/stack-overflow fibers.
3. **Linux UI (GTK):** extend the isolated XDG/AT-SPI launcher test (or add a focused
   script alongside `tests/launcher/test_ui.py`) to verify first-run prompt, Enable and
   No-thanks persistence, settings checkbox and internal-key hiding, and no prompt on
   second launch; keep `tests/launcher/test_cli.py` passing (no prompt in CLI/list mode).
4. **Windows UI:** verify the settings checkbox and first-use prompt via launcher
   snapshot/dialog automation (`PSPC_LAUNCHER_SNAPSHOT_DIALOG=settings|crash_prompt`) and
   a fresh-profile manual/scripted run; confirm draft comments and existing dialogs still
   render.
5. **Android device/AVD:** fresh install shows the prompt once; Enable/No thanks persist
   in SharedPreferences and Settings checkbox matches; launch a game/synthetic guest,
   trigger a native crash in a debug build (e.g. injected signal via debuggable
   `run-as`/`kill -SEGV`, or a debug-only test fixture), confirm `state/crashes` raw
   record, relaunch library to finalize/upload to a local test collector
   (`10.0.2.2`), and confirm Java uncaught exception report for a deliberately thrown
   exception. Re-run with reporting off and confirm no crash dir/upload.
6. **End-to-end collector:** `python -m unittest discover -s server/tests` (new
   `test_crash.py`), plus local `serve` + patched descriptor run verifying valid,
   oversize/invalid, rate-limited, and retry behavior; verify no public read route.
7. **Non-regression:** full existing CMake/CTest suite (Linux desktop), Windows build/test
   as available, Android debug/release APK builds for both ABIs; check default-off runs
   never create state under the repository or user directories outside isolated tests;
   confirm no secrets/user paths in sample reports.

## 9. Decisions, risks and open deployment input

Decisions made in this plan:

- Capture, local storage and upload are all gated by the single explicit opt-in; default
  off; turning off clears queued reports.
- After the first GUI launch, the prompt appears once; CLI/headless modes never prompt.
- Capture uses raw frame/register records rather than minidumps/core dumps (privacy and
  cross-platform consistent schema); no full-memory dumps.
- The runtime, desktop launchers and Android app processes are covered; guest faults that
  PSPC normally ignores are not reports.
- Desktop uploads use existing `hostnet::HttpExchange` (WinHTTP/libcurl); Android uploads
  use Java HTTPS because native Android HTTP lacks TLS.
- A small stdlib-only collector lives in `server/pspc_crash`; its public URL is supplied
  by release build configuration (`PSPC_CRASH_URL`).

Risks and mitigations:

| Risk | Mitigation |
|---|---|
| Signal-handler deadlock/reentrancy, especially in crashes inside allocation/locks | Preallocated buffers, no allocation/locks/stdio/loader calls in handler, single-writer guard, bounded writes, restore/re-raise; test crashes inside storage/loader code paths. |
| Guest fault handler masks or duplicates crashes on POSIX/Windows | Install order and handler chaining verified by tests; only unhandled host faults/strict `Fatal` are reported. |
| Stack overflow leaves no normal stack | Altstack on every created host thread + Windows crash fiber; tested with recursion crash. |
| Release reports lack symbols | Record module-relative offsets and build IDs; archive PDBs/unstripped binaries per release build; symbolization is best-effort and report states missing symbols. |
| Secrets or user paths leak into logs/reports | Explicit settings whitelist, redaction of known tokens/home prefixes, no raw config dump, bounded log tail, review of sample reports in tests. |
| Upload storms or server abuse | Client background-only bounded retries and single-claim; server body cap, schema validation, per-IP rate limit, TLS, no public retrieval. |
| Android process death loses reports | Raw report written/fsynced by native handler before re-raise; library `nativeInit` finalizes and Java uploads on next `onResume`; app-private shared state dir. |
| Repeated runtime init in tests leaves handlers/state | Reference-counted install/uninstall restores previous handlers; explicit directory injection in tests; default-off no-op. |

Hosting: the public collector endpoint is `https://pspc.online/v1/crashes`, implemented
by `pspc-web`'s `crash_collector` service behind Cloudflare Tunnel/Nginx and reachable only
over HTTPS. Release builds default `PSPC_CRASH_URL` to `https://pspc.online`; plain HTTP
endpoints are rejected, in which case opted-in builds store reports locally and the prompt
says so.


## 10. Implementation and verification record

Implementation is complete on the `pspc-crash-reporting-plan` branch: settings and
first-use prompts for Linux GTK, Windows and Android; POSIX/Windows native capture and
Android Java exception reporting; report schema, redaction, bounded retention and
opt-out cleanup; desktop/Android uploaders; the standard-library collector; and
documentation. The default HTTPS endpoint is `https://pspc.online`.

Verification run on the Linux x86_64 development machine on 2026-12-30:

- `pspc_unittests`: **183 tests, 0 failures** (including endpoint resolution, raw
  finalization/redaction/guest snapshot, restart state reset, stack-overflow capture,
  concurrent signal children, upload claim/retry/drop limits and collector settings).
- `python3 tests/runtime/test_crash_runtime.py --pspc build/CrashVerify2/bin/pspc`:
  passed — default-off creates no crash files; enabled fatal/signal capture preserves
  exit codes, guest state, redaction and logs; local TLS collector upload matches
  `report.json` and deletes the queued copy; plain-HTTP override leaves the report
  queued.
- `cd server && python3 -m unittest discover -s tests -v`: **202 tests OK** (2 skipped),
  including the crash collector validation, storage, body/rate limits, admin CLI and
  TLS/proxy tests.
- Android (`ANDROID_HOME=/home/robert/Android/Sdk ./gradlew --offline assembleDebug
  assembleRelease`): debug and release APKs built; generated `BuildConfig.PSPC_CRASH_URL`
  is `https://pspc.online` for both; merged manifests set
  `android:usesCleartextTraffic="false"`; non-HTTPS `PSPC_CRASH_URL` Gradle override was
  rejected.
- Live collector end to end: an instrumented fatal guest run (`crash_reports=1`, isolated
  XDG state, no endpoint override) produced a 24,461-byte `report.json` (SHA-256
  `3965a78fd64c754152cbe109ec4c51f2c39e541e55ed58588949510edb30795a`) with
  `upload.endpoint` `https://pspc.online`; the next run uploaded it over HTTPS and
  removed the local report/claim. The collector stored report
  `20261230T142026Z-6b0d6c0e786a7bcb` with the same 24,461 bytes and SHA-256; its
  metadata row reports schema 1, platform `linux`, app version `0.1.2`, kind `fatal`.
  `GET https://pspc.online/v1/info` returned 200, and plain HTTP to `/v1/crashes`
  returned 403 `https_required`.
- Not run on this dev machine: Windows SEH/stack-overflow/UI runs (no Windows host or
  MinGW toolchain) and the AT-SPI GTK dialog automation (X11 accessibility bus
  unavailable in this session). Their implementations are present and reviewed; run
  the Windows matrix and the opt-in GTK UI check on a host with those environments before
  release.
