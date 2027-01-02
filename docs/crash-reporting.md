# Crash reporting

PSPC has opt-in crash reporting: when it is enabled, a crash saves a report locally (call
stack, what the runtime and guest were doing, OS/graphics/hardware details and recent log
messages) and uploads it to the configured PSPC crash collector. Reporting is **off by
default** and nothing is captured while it is off.

When reporting is enabled, users can also submit a **bug report** from the launchers
(desktop **Report a bug** action, Android Settings → **Report a bug…**). A bug report
contains the same environment, settings, game, guest, module and recent-log information
as a crash report, with the user-entered description in place of the crash details and
call stack. Submitting a bug report requires the reporting setting to be on.

This document is the user and operator guide. The design record is
[crash-reporting-plan.md](crash-reporting-plan.md); the collector service lives in
[`server/pspc_crash`](../server/README.md#crash-collector).

## Enabling and disabling

The desktop launchers and the Android library ask once on first use, with two actions:
**Enable** and **No thanks** (dismissing the prompt counts as No thanks). Nothing is
enabled until Enable is clicked. Until the prompt is answered, direct runtime runs and
Android game launches stay off.

After that, the setting is in **Settings → "Send crash reports"**. Turning it off removes
the handlers on the next launch and clears all queued local crash reports immediately.
Reports already uploaded cannot be recalled.

Settings keys in `pspc.ini` (desktop):

| Key | Default | Meaning |
|---|---|---|
| `crash_reports` | `0` | User opt-in; also shown as "Send crash reports" in Settings. |
| `crash_reports_asked` | `0` | Internal marker that the first-use prompt was answered. |
| `crash_server` | empty | Optional crash collector URL override (`https://` only). |

Android stores the same `crash_reports` / `crash_reports_asked` booleans in its app
preferences and mirrors the setting in Settings.

### Collector endpoint

The collector URL is build configuration, not a normal user setting:

- Desktop/runtime builds default to `https://pspc.online`. The CMake cache variable
  `PSPC_CRASH_URL` sets another HTTPS default; it can be overridden for tests/self-hosting
  with the `crash_server` setting or the `PSPC_CRASH_URL` environment variable.
- Android passes the Gradle property/environment variable `PSPC_CRASH_URL` (default
  `https://pspc.online`) to both the native build and `BuildConfig.PSPC_CRASH_URL`; its
  Java uploader uses it.
- Endpoints must use `https://`: plain `http://` overrides are rejected everywhere, and
  Android has cleartext traffic disabled. An empty or invalid endpoint means local capture
  only: reports are stored but no network request is made.
- Reports are accepted by the HTTPS-only endpoint at `https://pspc.online/v1/crashes`
  (served by the `pspc-web` repository's crash collector).

Prompt wording names the collector host when an endpoint is configured; with no endpoint
it says reports stay on this device.

## What is collected

A report can contain:

- **Crash**: signal/exception code, fault address, top call frames with module name,
  module offset and raw address, host registers, thread id, and the fatal message.
- **Modules**: loaded host libraries/executables with base address, size, role
  (`host` or `aot`) and GNU build ID (ELF) / module info, plus guest/AOT module IDs where
  applicable.
- **Guest state** (runtime crashes): a best-effort snapshot of the current guest thread
  (name, UID, PC, RA, SP), VBlank count and runtime uptime. It is labelled approximate
  because the host crash may interrupt the emulation thread between guest instructions.
- **Environment**: PSPC version, build id, platform, ABI, semantic/AOT version, OS name
  and version/kernel, CPU model and core count, RAM, device model/ABI on Android, SDL
  and audio/video driver names, active graphics backend plus GPU vendor/renderer/driver
  strings.
- **Runtime settings**: firmware version, AOT/plugin flags, renderer settings, window
  scale, fullscreen and vsync (an explicit whitelist; the full settings file is never
  copied).
- **Game identity**: game ID, title and boot mode (game/XMB/recovery/net-selftest).
- **Recent log lines**: up to 512 lines from the bounded in-memory 64 KiB log ring.

It does **not** collect game files, saves, screenshots, input recordings, passwords or
the full `pspc.ini`. Report strings are redacted before finalization: the user's home
directory prefix becomes `~`, configured secrets (such as `np_token`) become
`[redacted]`, control characters are escaped, long fields/log lines are truncated.

A **bug report** adds one field: `bug.description`, the user-entered text describing the
bug. On the client it is trimmed, its line endings are normalized, home paths and
configured secrets are redacted, control characters are replaced, invalid UTF-8 is
replaced and the text is capped at 8192 bytes. It replaces `crash` and `stack`.
The collector applies its own sanitization independently (see below).

## Local storage and retention

Reports are stored under the PSPC state/data directory:

- **Windows**: `<pspc dir>\crashes\`
- **Linux**: `$XDG_STATE_HOME/pspc/crashes/` (default `~/.local/state/pspc/crashes/`)
- **Android**: `<app files>/pspc/state/crashes/`

Layout:

```
incoming/   raw crash records written by the signal/exception handler (or fatal hook)
reports/<crash-id>/report.json + stack.txt   finalized report ready for upload
claim/<crash-id>/   single-uploader rename claim held while a POST is in flight
```

A crashing process writes only a bounded fixed-size raw record without allocating or
taking locks; finalization happens on the next startup (or immediately in the `Fatal()`
path and after Java exceptions), so the crash handler never blocks on disk/network work.
Finalization creates `report.json` (schema 1 JSON) and a human-readable `stack.txt`.

Retention is bounded on every finalize/prune pass: at most **20 reports / 64 MiB**,
reports older than **30 days** are removed, stale temporary raw/claim files older than
1 hour are cleaned, uploaded payloads are capped at **2 MiB**, and background upload
attempts stop after **7** failures or 30 days. Turning reporting off deletes the queue
contents.

## Report format (schema 1)

`report.json` is a JSON object. Required top-level fields are `schema` (`1`), `crash_id`
(matching `[A-Za-z0-9._-]{1,64}`), `kind`, `process`, `time_utc`, `build` and either
`crash` (crash reports) or `bug` (bug reports). PSPC also writes `environment`, `runtime`,
`game`, `upload`, `stack`, `guest`, `modules` and `log_tail` for crash reports; bug reports
keep those sections except `crash` and `stack`, which are replaced by
`bug: {"description": "..."}`. Example (abridged):

```json
{
  "schema": 1,
  "crash_id": "20261230T102447Z-809221-0",
  "kind": "fatal",
  "process": "runtime",
  "time_utc": "2026-12-30T10:24:47Z",
  "build": { "version": "0.1.2", "build_id": "92679a6", "platform": "linux", "abi": "x86_64" },
  "crash": { "signal": null, "signal_number": null, "exception_code": null,
             "fault_address": "0x0", "fault_in_guest_memory": false,
             "message": "Guest jumped to invalid address deadbeef ...", "thread_id": 809221,
             "registers": {} },
  "stack": [ { "frame": 0, "module": "pspc", "module_offset": "0x2caa58", "symbol": null } ],
  "guest": { "approximate": true, "vblank": 1,
             "thread": { "name": "ELF", "uid": "0x100003", "pc": "0x8804008" } },
  "modules": [ { "name": "pspc", "role": "host", "build_id": "c04a4a00...", "base": "0x...", "size": 4733208 } ],
  "upload": { "endpoint": null },
  "log_tail": { "truncated": false, "lines": ["..."] }
}
```

`kind` is `signal`, `exception`, `fatal`, `java_exception` (Android Java process) or
`bug` (user-submitted bug report). Bug reports contain `bug.description` and must not
contain `crash` details or a non-empty `stack`.
Guest/AOT frames use the 40-hex-character guest module SHA-1 as their module name so
symbolization can map them back to the AOT module and function. Windows exception reports
include the exception code and register state; Android native reports use the same POSIX
signal capture as Linux, and Java exceptions are written directly as finalized reports by
`PspcApplication`.

## Upload protocol and collector

Finalized reports are uploaded in the background at startup by `pspc` and the desktop
launchers; Android uploads from `MainActivity.onResume` (and after the prompt enables it)
on a background thread. Uploader threads never touch crash-handler state and never start
while reporting is off.

Each report is claimed by renaming its directory into `claim/`, so at most one uploader
sends it. The client sends `POST https://<endpoint>/v1/crashes` (HTTPS only; non-HTTPS
endpoints are not contacted and reports remain queued) with `Content-Type:
application/json`, the exact `report.json` bytes, normal TLS certificate verification,
and timeouts of 10 s per connect/send/receive phase. It parses no response body.

| Result | Client action |
|---|---|
| HTTP 2xx | Delete the claimed report. |
| HTTP 429 or 5xx, network timeout/error | Increment `attempts`, restore to `reports/` for retry (up to 7 attempts / 30 days). |
| HTTP 4xx (other than 429) | Drop the report (invalid for the collector). |
| Empty endpoint | No request; leave reports queued locally. |

The production collector endpoint is `https://pspc.online/v1/crashes`, hosted by the
`pspc-web` repository's `crash_collector` service. It accepts only `POST /v1/crashes`
(plus `GET /v1/info`) over HTTPS (direct TLS or a trusted TLS reverse proxy that sends
`X-Forwarded-Proto: https`), validates schema/size/rate limits (2 MiB body, 30
submissions per address per hour), stores reports under server-generated IDs with SQLite
metadata, and exposes no public listing/download route. Plain HTTP is refused with 403.

Before storing, the collector parses the body strictly and sanitizes every input
(`server/pspc_crash/sanitize.py`): duplicate JSON keys, non-finite numbers, excessive
nesting and unknown top-level fields are rejected; `kind` must be a known value; known
fields are type- and bound-checked (frames, modules, log lines, registers, string
lengths); control/format characters (ANSI escapes, NUL, bidi overrides) are replaced in
all strings; bug descriptions must be non-empty and are capped at 8192 characters; and the
stored JSON is the sanitized form (ASCII-escaped) whenever anything needed changing.
Ambiguous body framing (`Transfer-Encoding`, conflicting `Content-Length`) is rejected.

A self-hosted copy of the collector lives in `server/pspc_crash/` (standard library only,
Python 3.9+) and uses the same HTTPS-only rules:

```sh
cd server
python -m pspc_crash --db crashes.sqlite --reports-dir reports serve --listen 0.0.0.0:8424 \
  --tls-cert cert.pem --tls-key key.pem
```

Administration (`list`, `show`, `delete`) is local CLI only. See
[`server/README.md`](../server/README.md) for details.
Bug reports use the same endpoint and queue as crash reports and are uploaded the same
way; the local queue holds `report.json` for both kinds.

## Build metadata and symbolization

- The runtime and launchers embed `PSPC_CRASH_URL` (default endpoint) and
  `PSPC_BUILD_ID` (from git unless overridden) in the generated `pspc_version.h`; reports
  include these values so a crash can be matched to its build.
- ELF modules include GNU build IDs in reports. Archive unstripped Linux/Android
  binaries (or separate debug files) for each release build alongside the build id so
  module offsets can be symbolized with `addr2line`/`llvm-symbolizer`.
- Windows reports use module + module offset; archive the matching PDBs for release
  builds (and the source revision in `PSPC_BUILD_ID`) to resolve addresses in WinDbg or
  `llvm-symbolizer`.
- AOT guest frames identify the guest module by its SHA-1 and offset; keep the matching
  native-code symbols/build cache for the release.

## Tests

Relevant checks:

- `tests/unit/test_crash_report.cpp`: raw capture, finalization, schema, redaction,
  retention/pruning, sanitized bug report generation and a child-process signal crash finalized on the next start.
- `tests/unit/test_crash_upload.cpp`: payload/claim flow, 2xx delete, 4xx drop, 429 retry
  and attempt cap, unreachable endpoint, size/attempt limits, live-claim protection and
  uploading a queued bug report.
- `tests/unit/test_settings.cpp`: `crash_reports`, `crash_reports_asked` and
  `crash_server` validation.
- `server/tests/test_crash.py`: collector validation and sanitization (bug reports,
  control-character stripping, duplicate-key/non-finite rejection, field bounds), size/rate
  limits, storage, admin CLI and TLS/proxy options.
- Runtime crash tests and the Android crash uploader path are exercised with isolated
  XDG/app data directories as described in the plan's verification section.
