# Migration from the 2014 code

The 2014 version is preserved in Git history. The last commit with the original layout
is `b8a0a38`. This page lists what changed and why, so that the new behaviour is never
a silent break.

## API mapping

| 2014 | Now | Notes |
|---|---|---|
| `Process(const wchar_t* cmdLine, const wchar_t* args, bool stopWhenDestruct, 6 × void(*)())` | `Process(executable, {args…}, ProcessOptions)` or `Process(LaunchSpec, ProcessOptions)` | Arguments are a list and are quoted correctly. A raw argument string is still possible through `LaunchSpec::fromCommandLine`. |
| `Process(const char* cmdLine, const char* args, …)` | `utf8ToWide()` + the wide overloads | The old conversion went through the C locale (`mbstowcs`), so non-ASCII text was corrupted. UTF-8 is now explicit. |
| `Process(DWORD pId, bool stopWhenDestruct = true, …)` | `Process(AttachTo{pid}, ProcessOptions, AttachOptions)` | **Behaviour change:** observe-only by default. See below. |
| `stopWhenDestruct` | `ProcessOptions::terminateOnDestruction` | Applies only to processes this object launched. |
| `startProcess()`, `stopProcess()`, `restartProcess()` | `start()`, `stop()`, `restart()` | `restart()` reports failures by exception instead of `false`. |
| `suspendProcess()`, `resumeProcess()` | `suspend()`, `resume()` | New mechanism; see below. |
| `getStatus()` returning `int` (0–3) | `status()` returning `enum class ProcessStatus` | New `Failed` status; `SUSPENDED` became `Suspended`. |
| `getProcessId(DWORD&)`, `getThreadID(DWORD&)` | `processId()`, `primaryThreadId()` returning `std::optional<DWORD>` | |
| `getProcessHandle(HANDLE)`, `getThreadHandle(HANDLE)` | `duplicateProcessHandle(access)`, `duplicatePrimaryThreadHandle(access)` returning `UniqueHandle` | The old functions assigned to a by-value parameter and never returned anything. A borrowed raw handle would also be unsafe because the watchdog closes it on exit or restart. The caller now gets an owned duplicate. |
| `getCommandLine()` / `getCommandLineW()` | `commandLine()` returning `std::wstring` (`wideToUtf8()` for UTF-8) | The old functions returned a pointer into internal storage, or leaked a new buffer on every call. |
| `setOnProcStart(void(*)())` etc. | `ProcessCallbacks` (in `ProcessOptions` or `setCallbacks`) with `std::function<void(const ProcessEvent&)>` | Callbacks now receive the PID, the exit code and its classification, the restart attempt and the error code. |
| `onProcCrash` and `onProcExit` | `onExit` with `event.exit->kind` | The old split treated any non-zero exit code as a crash. See "Exit classification". |
| `onProcManuallyStopped` | `onStop` | |
| (none) | `onRestartFailed`, `onGiveUp` | Failed relaunches and the retry limit. |
| `Logger` (one file per process, name from time and counter) | `Logger` interface, `FileLogger(path)`, `ProcessOptions::logger` | Explicit path, append mode, UTF-8 lines, shareable between processes. Logging is off by default. |
| `Exceptions.h` (8 classes built on `std::exception(const char*)`) | `Win32Error` (`std::system_error`), `ControlNotPermittedError`, `std::invalid_argument` | `std::exception(const char*)` is a Microsoft extension. Win32 error codes were lost. |
| `Process::testClassFunction()`, `driver.cpp` with `system("pause")` | `examples/demo.cpp` (non-interactive) and the test suites | The demo no longer drives the user's Notepad. |

## Behaviour changes and the defects behind them

### Watchdog

- **Before:** a loop polled `GetExitCodeProcess` with no wait, keeping one CPU core
  busy. It detected a manual stop from the exit code `0x4D5A`, so any program
  returning that value looked "manually stopped". It restarted forever.
  `createProc()` could throw on the watchdog thread, which terminates the program.
  It ignored the return value of `GetExitCodeProcess`.
- **Now:** event-driven waits. Manual stops are recognised from internal state. The
  restart policy has backoff and a retry limit. Launch failures become `RestartFailed`
  and `GaveUp` events instead of escaping the thread.

### Locking and callbacks

- **Before:** `lock()`/`unlock()` were called by hand, so an exception (for example
  from `createProc()` or the logger) left the mutex locked. Callbacks were invoked
  while the mutex was held, so a callback calling any method deadlocked. The callback
  setters were unsynchronised.
- **Now:** RAII locks, a documented lock order, callbacks with no lock held on one
  thread, and setters under the lock. The logger is also called with no internal lock
  held, and the watchdog starts only after construction has finished. See the
  [callback contract](design.md#events-and-callbacks).

### Handles and resources

- **Before:**
  - Raw `HANDLE`s in a `PROCESS_INFORMATION` were closed and replaced in place.
    `CloseHandle(NULL)` ran before the first launch. A handle given out would have been
    closed under the caller by the next restart, had `getProcessHandle` worked.
  - Every launch leaked a converted command-line buffer (`multToUni`), as did the
    narrow-string constructor and every `getCommandLineW()` call.
  - The attach path leaked its PEB buffers.
- **Now:** `UniqueHandle` owns every handle, and the watchdog waits on its own
  duplicate. `Process` is move-only; it was already non-copyable because of its
  `std::mutex` member. Construction failures clean up through RAII. If the watchdog
  thread cannot be created, the just-launched child is terminated.

### Suspension

- **Before:** `suspendProcess()` called `DebugActiveProcess`. That attaches the manager
  as a *debugger*. The system then sends debug events, and the target's threads stay
  frozen until the debugger handles them. The old code never handled them, which is
  the only reason the target appeared suspended. Side effects:
  - Microsoft documents that exiting the debugger also exits the process unless
    `DebugSetProcessKillOnExit` is used. Ending the debugging thread or the manager
    could kill the target.
  - A process that already has a debugger could not be "suspended".
  - The state was read with `CheckRemoteDebuggerPresent`, which also reports Visual
    Studio or any other debugger as "suspended".
  - `resumeProcess()` could run on a different thread from the one that attached.
- **Now:** documented thread suspension (`SuspendThread`/`ResumeThread` over Toolhelp
  snapshots), with the limits listed in [design.md](design.md#suspension). No debugger
  is ever attached.

### Attach by PID

- **Before:**
  - Opened the process with `PROCESS_ALL_ACCESS`.
  - Read the command line from the target's PEB at hard-coded offsets.
  - Used the unchecked, undocumented `NtWow64ReadVirtualMemory64` on WOW64.
  - Leaked its buffers and did not null-terminate the copied string.
  - **Terminated the attached process when the object was destroyed** (the default was
    `stopWhenDestruct = true`).
- **Now:**
  - Least-privilege access. Control and relaunch are separate opt-ins
    (`AttachOptions::allowControl`, `AttachOptions::restartAfterExit`).
  - An attached process is never terminated on destruction.
  - The command line comes from `ProcessCommandLineInformation`, a kernel-made copy,
    with every return value checked. This information class is not in Microsoft's
    documented list; [design.md](design.md#attaching-to-a-running-process) records that
    trade-off.
  - Relaunches use the image path from `QueryFullProcessImageNameW`, so a relative
    `argv[0]` cannot resolve to a different program.

To get the 2014 "restart whatever was attached" behaviour:

```cpp
process_manager::AttachOptions attach;
attach.allowControl = true;       // stop()/suspend() on the attached process
attach.restartAfterExit = true;   // relaunch it from its command line after it exits
process_manager::Process p(process_manager::AttachTo{pid}, options, attach);
```

### Exit classification

- **Before:** exit code 0 meant "unexpected closing" (`onProcExit`) and any other code
  meant "a crash" (`onProcCrash`).
- **Now:** `ExitKind::Success`, `Failure` or `AbnormalTermination` (NTSTATUS error
  range). Each is a statement about the exit code only, documented as a heuristic.
  The restart decision is configurable (`RestartMode`).

### Logging

- **Before:**
  - File names came from the time and a non-atomic static counter, so names collided.
    Every write reopened the file, and `open()` truncated existing files.
  - Write failures were ignored, and `std::cout` was used for errors.
  - The fallback date string `"00\XXX\0000"` contained invalid escape sequences.
  - The full command line was logged.
- **Now:** described in [design.md](design.md#logging). Arguments are not logged unless
  enabled.

### Build and repository

- **Before:** a VS2013 (`v120`) project, x86 only, with build output, IDE databases
  (a 34 MB `.sdf`), a generated `test.txt` and generated Doxygen HTML/LaTeX committed.
- **Now:**
  - CMake with presets, x64 and x86, Debug and Release.
  - Generated files removed from the tree (they remain in history) and a `.gitignore`.
  - API docs can be regenerated with `-DPM_BUILD_DOCS=ON` and the `pm_docs` target
    (requires Doxygen).
