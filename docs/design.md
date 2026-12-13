# Design notes

This page describes the behaviour contract of `process_manager::Process`: what it
does, what it promises and where its limits are. The public headers in
[`include/process_manager/`](../include/process_manager) are the API reference.
[migration.md](migration.md) explains how this contract differs from the 2014 code.

## Components

| Piece | File | Role |
|---|---|---|
| `Process` | `process.h`, `src/process.cpp` | Launches or attaches to one process, watches it and restarts it. |
| `RestartPolicy`, `classifyExitCode` | `restart_policy.h` | Pure logic: when and how quickly to restart. |
| `LaunchSpec`, `buildCommandLine`, `quoteArgument` | `process.h`, `command_line.h` | Builds a command line that the child splits back into the exact arguments. |
| `Logger`, `FileLogger` | `logger.h` | Optional diagnostics sink; file logging with UTF-8 lines. |
| `UniqueHandle` | `unique_handle.h` | Move-only owner of a Win32 `HANDLE`. |
| `Win32Error`, `ControlNotPermittedError` | `errors.h` | Error reporting. |
| internal helpers | `src/win32_support.*` | Command-line query, image path, thread suspension. |

```text
 caller threads ──► start / stop / restart / suspend / resume ──► operationMutex_ ──┐
                └─► status / processId / duplicate*Handle / ... ──► stateMutex_  ◄──┤
                                                                                    │
 watchdog thread ── WaitForMultipleObjects(wake event, own copy of process handle)  │
                 ├─ exit observed ──► classify, schedule restart (stateMutex_)      │
                 ├─ restart due ───► relaunch (operationMutex_) ────────────────────┘
                 └─ dispatch queued events ──► user callbacks (no lock held)
 Logger (optional) ◄── one line per lifecycle event
```

## Lifecycle

```mermaid
stateDiagram-v2
    [*] --> Running: constructed (launched or attached)
    Running --> Suspended: suspend()
    Suspended --> Running: resume()
    Running --> Restarting: exited, policy asks for a restart
    Suspended --> Restarting: exited, policy asks for a restart
    Restarting --> Running: relaunch succeeded
    Restarting --> Restarting: relaunch failed, attempts left
    Restarting --> Failed: retry limit reached
    Running --> Failed: exited, retry limit already reached
    Running --> Stopped: stop(), or exit not eligible for restart
    Suspended --> Stopped: stop(), or exit not eligible for restart
    Restarting --> Stopped: stop() cancels the pending restart
    Stopped --> Running: start() / restart()
    Failed --> Running: start() / restart()
```

| Status | Meaning |
|---|---|
| `Running` | A process is alive and watched. |
| `Suspended` | Alive; its threads were suspended by `suspend()`. |
| `Restarting` | The process exited without `stop()`; a relaunch is scheduled. |
| `Stopped` | No process and nothing pending. This covers `stop()`, an exit that the policy did not restart, and an attached process that exited without opt-in relaunch. `lastExit()` says which. |
| `Failed` | The retry limit was reached. `start()` still works. |

Construction launches the process synchronously and throws if that fails, so a
constructed `Process` always started in `Running`.

### Events and callbacks

| Event | Callback | When |
|---|---|---|
| `Started` | `onStart` | Initial launch, `start()`, `restart()`, or an automatic relaunch (`restartAttempt` > 0). Attaching does not emit it. |
| `Exited` | `onExit` | The process ended without `stop()`. `event.exit` holds the code and its `ExitKind`. |
| `Stopped` | `onStop` | `stop()`/`restart()` ended the process (`event.exit` set) or cancelled a pending restart (no `exit`, `processId` 0). `exit->requestedByStop` is `false` only in the rare race where the process had already exited by itself when `stop()` ran; it is still not restarted. |
| `Suspended` / `Resumed` | `onSuspend` / `onResume` | `suspend()` / `resume()` succeeded. |
| `RestartFailed` | `onRestartFailed` | An automatic relaunch failed; `errorCode` is the Win32 error. |
| `GaveUp` | `onGiveUp` | The retry limit was reached; status is `Failed`. |

**Callback contract.**

- Callbacks run on the watchdog thread of that `Process`, one at a time and in the
  order the events happened. No internal lock is held while they run.
- Delivery is asynchronous. A control method queues its event and returns, so for
  example `onStop` can run after `stop()` has returned.
- The watchdog thread is started at the end of the `Process` constructor, after the
  object is fully built. The first callback (`onStart` for the initial launch) can
  therefore run as soon as the constructor returns, but never earlier.
- A callback may call any member of the same `Process`, including `stop()`, `start()`
  and `setCallbacks()`. The integration tests cover stopping and starting from inside
  callbacks.
- A callback must not destroy its own `Process`, which includes move-assigning to it
  or resetting a pointer that owns it. The destructor detects this and calls
  `std::terminate()`, because the object would otherwise be freed while its watchdog
  is still running inside it.
- An exception thrown by a callback is caught and logged as an error, then discarded.
  Later events are still delivered.
- `setCallbacks()` replaces all callbacks. Events delivered after the call use the new
  set. To receive the initial `Started` event, pass callbacks in `ProcessOptions`.
- When destruction starts, undelivered events are discarded. No callback runs after the
  destructor returns.

## Threading model

- Two mutexes, always taken in the order `operationMutex_` → `stateMutex_`.
  - `stateMutex_` guards all state and is held only for short sections.
  - `operationMutex_` serialises `start`, `stop`, `restart`, `suspend`, `resume` and
    the watchdog's relaunch. It is never held while callbacks run.
  - Neither mutex is held while the `Logger` runs. Lines produced inside a locked
    section are collected and written after the locks are released, so a slow or
    lock-taking logger cannot stall queries such as `status()` or deadlock with them.
- The watchdog never waits on a handle that another thread can close. Each time it
  waits, it duplicates the process handle (`SYNCHRONIZE |
  PROCESS_QUERY_LIMITED_INFORMATION`) and waits on that copy plus an auto-reset
  *wake* event. Control methods signal the wake event whenever they change what the
  watchdog should wait for.
- A *generation* counter changes whenever a control operation or the watchdog replaces
  or drops the current process. When `stop()` terminates the process, the watchdog
  sees that the exit belongs to an older generation and ignores it. That is how a
  manual stop is told apart from an unexpected exit, without relying on the exit
  code.
- Waiting is event-driven: no polling, no fixed sleeps. Backoff delays are timeouts on
  the wake event, so `stop()` and destruction interrupt them immediately.
- If a Win32 wait or handle duplication fails unexpectedly, the watchdog logs the error
  and retries after one second. An exception never escapes the watchdog thread.

Every member function except the destructor and move assignment may be called
concurrently from any thread. A concurrency smoke test exercises this. The tests do
not prove that the code is free of every possible race; review the code before relying
on stronger guarantees.

## Ownership and handles

| | Launched (`Process(LaunchSpec, …)`) | Attached (`Process(AttachTo{pid}, …)`) |
|---|---|---|
| Rights requested | Whatever `CreateProcessW` returns | `SYNCHRONIZE \| PROCESS_QUERY_LIMITED_INFORMATION`, plus `PROCESS_TERMINATE` only with `allowControl` |
| `stop`, `restart`, `suspend` | allowed | only with `AttachOptions::allowControl` (else `ControlNotPermittedError`) |
| Automatic relaunch after exit | per `RestartPolicy` | only with `AttachOptions::restartAfterExit` |
| On destruction | terminated if `terminateOnDestruction` (default) | left running; resumed if this object suspended it |
| `primaryThreadId()` | known | not available |

- `stop()` calls `TerminateProcess`, which is asynchronous, and then waits up to
  `ProcessOptions::stopTimeout` for the process to finish. If the wait times out,
  `stop()` still returns `true` and reports exit code `kStopExitCode`, the code the
  process will end with, and logs a warning.
- A process that the `Process` relaunches is always *owned*, even if the first instance
  was attached.
- Internal handles are owned by `UniqueHandle` and never exposed.
  `duplicateProcessHandle()` and `duplicatePrimaryThreadHandle()` return a new handle
  that the caller owns. It stays valid after a stop or restart.
- An observe-only `Process` hands out only observation rights. This guards against
  accidental control; it is not a security boundary. Windows itself decides which
  rights a caller can obtain.
- `Process` is move-only. A moved-from object throws `std::logic_error` from every
  member except destruction and assignment.
- Not provided: a Job object. If the *managing* process crashes or is killed,
  destructors do not run and owned children keep running.

## Restart policy

```cpp
struct RestartPolicy {
    RestartMode mode = RestartMode::Always;     // Never | OnFailure | Always
    unsigned maxConsecutiveRestarts = 10;       // 0 = never restart
    std::chrono::milliseconds initialDelay{500};
    std::chrono::milliseconds maxDelay{30000};
    std::chrono::milliseconds stableRunTime{10000};
};
```

- Exit classification (`classifyExitCode`):
  - `0` is `Success`.
  - Codes in `0xC0000000`–`0xFFFFFFFF` are `AbnormalTermination`. This is the NTSTATUS
    error range that unhandled exceptions produce.
  - Anything else is `Failure`.

  Windows records only the exit code, not the reason. A program can return
  `0xC0000005` deliberately, and an external `TerminateProcess` can use any value. The
  classification is therefore evidence, not proof, and the API never calls an exit a
  "crash".
- `OnFailure` restarts on `Failure` and `AbnormalTermination`. `Always` also restarts
  after exit code 0, which preserves the original task's "restart on crash or exit".
- Attempt *n* (1-based) waits `min(initialDelay × 2^(n−1), maxDelay)`. Successful and
  failed relaunches both count as attempts. A single wait is additionally capped at
  30 days, so a huge `maxDelay` cannot overflow the clock arithmetic.
- A process that ran at least `stableRunTime` resets the attempt counter when it exits.
  So does `start()` or `restart()`.
- When the counter reaches `maxConsecutiveRestarts`, the status becomes `Failed` and
  `GaveUp` is emitted.
- A failed relaunch (for example a missing executable or working directory) emits
  `RestartFailed` and counts as an attempt. It never throws on the watchdog thread.
  The same failure from `start()` throws `Win32Error` to the caller.

## Launching and encoding

- All strings are UTF-16 (`std::wstring`) and passed to `CreateProcessW` unchanged.
  `utf8ToWide` and `wideToUtf8` convert at the edges without depending on the C locale
  or the ANSI code page. Malformed input throws `Win32Error`.
- `LaunchSpec::fromArguments` always quotes `argv[0]` and quotes the other arguments
  with the escaping rules of `CommandLineToArgvW` and the MSVC runtime. Spaces, quotes,
  trailing backslashes, empty strings and non-BMP characters all round-trip.
  - The unit tests check this against `CommandLineToArgvW`.
  - The integration tests also check it against a real child started from a directory
    whose name contains spaces and non-ASCII characters.
- If `applicationPath` is empty, `CreateProcessW` resolves `argv[0]` with its documented
  search order, which includes the current directory. Use absolute paths when this
  matters.
- Command lines are limited to 32,766 characters plus the terminator. Embedded NUL
  characters are rejected with `std::invalid_argument`.
- The child inherits the manager's environment and console. Handles are not
  inherited. The working directory comes from `LaunchSpec::workingDirectory` or is
  inherited.

## Attaching to a running process

`Process(AttachTo{pid}, options, attachOptions)` does the following:

1. Rejects PID 0 and the caller's own PID.
2. Opens the process with the rights in the table above and refuses a process that has
   already exited.
3. Reads its image path with `QueryFullProcessImageNameW`, which is documented.
4. Reads its command line with `NtQueryInformationProcess(ProcessCommandLineInformation)`.
   The kernel returns a copy (community headers date the class to Windows 8.1). This needs only
   `PROCESS_QUERY_LIMITED_INFORMATION` and reads no memory of the target. It replaces
   the 2014 approach of reading the PEB at hard-coded offsets.

   This information class is **not** in Microsoft's documented list, and the page for
   `NtQueryInformationProcess` warns that the function may change. It is resolved at
   run time, so if it disappears, attaching fails with a `Win32Error` instead of
   crashing.
5. With `restartAfterExit`, checks that the extracted command line can be passed to
   `CreateProcessW` (not empty, below 32,767 characters, no NUL characters) and throws
   `std::invalid_argument` otherwise. Without it, the same problem only surfaces if
   `start()` is called later.
6. A relaunch uses the image path as `lpApplicationName` and the extracted command line
   verbatim. It does **not** reproduce the original environment, working directory
   (unless `AttachOptions::workingDirectory` is set), integrity level, user, session or
   parent process.

Expected limits:

- Processes of other users, elevated processes (from a non-elevated manager) and
  protected processes usually cannot be opened (`ERROR_ACCESS_DENIED`).
- The PID identifies the process at the time of the call. If the PID is reused before
  the call, the wrong process is attached.
- Attaching across bitness (an x86 manager watching an x64 process, or the reverse) is
  untested. No memory of the target is read, but for a 32-bit manager the query goes
  through the WOW64 layer, and whether that layer translates this undocumented
  information class has not been verified. The x86 CI jobs run the attach tests
  between two 32-bit processes, which exercises the WOW64 path for the same bitness.

## Suspension

`suspend()` takes a Toolhelp snapshot of the system's threads and suspends every thread
of the target with `OpenThread` and `SuspendThread`. Details:

- It repeats the snapshot until a full pass finds no thread left to suspend, because
  a running thread can create threads during a pass. It stops after at most 8 passes
  and then logs a warning that some threads may still be running.
- Thread IDs can be reused. A thread listed in the snapshot may exit before
  `OpenThread`, and its ID may then belong to a thread of another process. After
  opening a thread, `suspend()` checks `GetProcessIdOfThread` and skips threads that
  no longer belong to the target. The open handle keeps the ID reserved until it is
  closed.
- A thread that is already terminating cannot be suspended; Windows reports
  `ERROR_ACCESS_DENIED`. Such threads are skipped, since they will not run
  application code again.
- `resume()` resumes exactly the threads that this `Process` suspended, once each, so
  suspensions made by other tools are left alone.

Limitations:

- This is not an atomic, kernel-level "suspend process" operation.
- Microsoft documents `SuspendThread` as intended for debuggers. A process that holds a
  lock which another process needs (for example a shared mutex) blocks that other
  process while it is suspended.
- Threads of the target cannot create new threads once suspended, but other
  processes can still add threads afterwards (a debugger break-in,
  `CreateRemoteThread`, a console control handler). Such threads are not suspended.
- Suspension is tracked by this object. Status `Suspended` means "suspended by this
  `Process`", not "every thread currently has a non-zero suspend count".
- `stop()` works while the process is suspended. A process left running on destruction
  is resumed first. So is an owned process that destruction fails to terminate.

The 2014 code used `DebugActiveProcess`, which is debugger attachment rather than
suspension. [migration.md](migration.md) explains why it was replaced.

## Logging

- `ProcessOptions::logger` takes any `Logger`; `nullptr` (the default) disables
  logging.
- `FileLogger` appends UTF-8 lines in the form
  `YYYY-MM-DD HH:MM:SS.mmm [LEVEL] [name] message`.
  - It never truncates the file and opens it with `FILE_APPEND_DATA`.
  - It writes each line with one `WriteFile` call, under a mutex. One logger can be
    shared by several `Process` objects.
- `write()` never throws. Failed writes are counted (`failedWrites()`), and the first
  failure is reported through `OutputDebugStringW`.
- If the file cannot be opened, the constructor throws `Win32Error`. The parent
  directory must exist.
- Logged by default: lifecycle events, process IDs, exit codes, the executable path and
  Win32 error text. Arguments are logged only with
  `ProcessOptions::logCommandLine = true`, because they can contain secrets.
- `Process` never calls the logger while it holds an internal lock. Logger
  implementations must be thread-safe, should be quick (they run on the calling
  thread or the watchdog thread), and should not call back into the `Process` that is
  logging. `Process` catches and discards exceptions thrown by a logger.

## Errors

| Situation | Reported as |
|---|---|
| Invalid `LaunchSpec`, PID 0 or own PID | `std::invalid_argument` |
| A Win32 call failed (launch, open, query, terminate, duplicate…) | `Win32Error`: `code()` is the `GetLastError()` value in `std::system_category()`, captured before any other call |
| Control requested without rights | `ControlNotPermittedError` (`std::logic_error`) |
| Call on a moved-from `Process` | `std::logic_error` |
| Failure on the watchdog thread | logged, plus `RestartFailed` or `GaveUp` events; never thrown |

## Platform and architecture

- Windows only.
- Built as C++17 with `_WIN32_WINNT=0x0A00` (Windows 10 API level), Unicode Win32 API,
  `/W4 /permissive- /utf-8` under MSVC.
- CI builds and tests Debug and Release with Visual Studio 2026 on the `windows-2025`
  GitHub runner (x64 and x86/Win32) and with Visual Studio 2022 on `windows-2022`
  (x64). The presets leave the generator to CMake's default, the newest Visual Studio
  installed. An x86 build running on an x64 runner tests WOW64 against WOW64 only. It
  is not evidence that one bitness can manage the other.
- Not tested: ARM64, cross-bitness attach or suspend, elevated, other-user or
  other-session processes, and Windows versions other than the CI image.
