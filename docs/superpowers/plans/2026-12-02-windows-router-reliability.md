# Windows and Router Reliability Implementation Plan

> **For agentic workers:** REQUIRED SUB-SKILL: Use superpowers:executing-plans to implement this plan task-by-task. Steps use checkbox (`- [ ]`) syntax for tracking.

**Goal:** Show and control Windows automatic reconnection, and restore router logging and validate router configuration before applying it.

**Architecture:** The Windows daemon remains the only source of retry and pause state; IPC returns a snapshot to Avalonia and accepts an explicit pause value. The router daemon periodically retries its configured log destination, while a separate offline CLI mode validates rendered configuration before OpenWrt replaces the active file.

**Tech Stack:** C++17/Win32, C#/Avalonia, C99/OpenWrt shell, CMake, Make, Python.

## Global Constraints

- Preserve existing uncommitted IPC changes.
- Pause is process-local; manual reconnect works while paused.
- Router logging never creates `/mnt/data/...` on overlay when `/mnt/data` is unmounted.
- `--check-config` has no network calls and does not print credentials.

---

### Task 1: Windows retry state and pause control

**Files:** `src/native/core/Scheduler.h`, `src/native/core/Scheduler.cpp`, `src/native/ipc/DaemonCommands.cpp`, `src/native/tray/TrayIcon.cpp`, `src/ui/CampusNet.UI/ViewModels/MainViewModel.cs`, `src/ui/CampusNet.UI/Views/OverviewView.axaml`, `tests/scheduler_test.cpp`.

**Interfaces:** `get_status.data` adds `paused: bool`, `consecutive_auth_failures: int`, `retry_stopped: bool`; `set_pause` consumes `{ "paused": bool }` and returns the resulting `paused` value.

- [x] Add a scheduler/IPC regression test that reads the three fields, calls `set_pause` twice, and rejects missing or nonboolean `paused`.
- [x] Run `cnk_tests.exe` and confirm the new assertions fail against current code.
- [x] Add the snapshot field, IPC branch, and a synchronized snapshot update in `SetPaused`. Keep the scheduler's existing manual override behavior.
- [x] Bind pause status, failure count, and a pause/resume command on Overview. Clear stale values on disconnect and sync the tray's menu state from the scheduler during its message loop.
- [x] Run C++ tests, `dotnet build`, and Avalonia self-test; document the new controls in `README.md`.

### Task 2: Router log return to persistent storage

**Files:** `router/src/main.c`, `router/tests/test_log_recovery.py`, `router/Makefile`.

**Interfaces:** Existing `log_write` transparently retries the configured directory at most once per five minutes; a successful retry switches the active stream and emits one recovery notice.

- [x] Add a subprocess test with a missing configured directory and a writable fallback, then create the configured directory and verify that later log lines land there. Check an unmounted `/mnt/data` path inside an isolated container.
- [x] Run the new test and confirm it fails on the current logger.
- [x] Add a retry timestamp and mount guard to the logger; keep the existing daily rotation and fallback semantics.
- [x] Run the new test plus `make test`, then update `router/README.md`.

### Task 3: Router configuration preflight

**Files:** `router/src/main.c`, `router/packaging/openwrt/files/etc/init.d/cnkrouter`, `router/tests/test_init_render.sh`, `router/README.md`.

**Interfaces:** `cnkrouter --check-config --config=PATH` returns 0 for a complete supported config, 4 for an invalid config, and never probes or logs in. The init script checks the temporary rendered file before `mv`.

- [x] Add CLI tests for valid, missing credentials, malformed, and unsupported URL configurations. Extend init render stubs so a failed preflight leaves the previous file byte-identical.
- [x] Run tests and confirm they fail on current code.
- [x] Implement the CLI mode and invoke it from `render_config` before `mv`; report errors without echoing raw values.
- [x] Run `make test`, review rendered init script behavior, and document the command.

## Final verification

- [x] Review `git diff` for unrelated changes and credentials.
- [x] Run Windows and router test commands once after all edits, and report any environmental limits precisely.
