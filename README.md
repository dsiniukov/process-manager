# process-manager

[![Windows CI](https://github.com/dsiniukov/process-manager/actions/workflows/windows-ci.yml/badge.svg?branch=master)](https://github.com/dsiniukov/process-manager/actions/workflows/windows-ci.yml)
![Platform: Windows](https://img.shields.io/badge/platform-Windows-0078D6)
![C++17](https://img.shields.io/badge/C%2B%2B-17-00599C)
![Build: CMake](https://img.shields.io/badge/build-CMake-064F8C)

A small C++17 library for Windows. It launches a process, or attaches to one that is
already running, watches it from a background thread and restarts it according to a
configurable policy. It also offers lifecycle callbacks and optional file logging.

**Status:** a historical personal project, first written in 2014 and refactored in 2026.
It is a library with a demo, not a Windows Service, and it is not production software.
It has no releases and no packaging.

## Origin and modernization

- **2014:** Dmytro Siniukov wrote the original code in December 2014 as a C++ internship
  test task for Kodisoft. It targeted C++11 and Visual Studio 2013. The task statement
  is kept in [docs/history/TaskDirections.pdf](docs/history/TaskDirections.pdf).
- **2026:** the code was restructured with AI assistance (Claude Code). The work covered
  the CMake build, a rewrite of the library around the defects listed in
  [docs/migration.md](docs/migration.md), the test suites, CI and this documentation.
  The original sources remain in Git history; commit `b8a0a38` is the last one with the
  original layout.

## What it does

- **Launch** an executable with a list of arguments (quoted so the child receives them
  exactly) or with a verbatim command line. Text is UTF-16 throughout, and UTF-8
  helpers are included.
- **Watch** the process from one thread per `Process`. The thread waits on Win32
  handles and events and does not poll.
- **Restart** after an exit that `stop()` did not cause.
  - Policies: `Never`, `OnFailure` or `Always`.
  - Exponential backoff and a limit on consecutive attempts.
  - A process that ran long enough counts as stable and resets the attempt counter.
- **Control:** `start()`, `stop()` (terminates and waits), `restart()`, `suspend()`
  and `resume()`.
- **Query:** status, process ID, primary thread ID, last exit (code and
  classification), and handles duplicated for the caller.
- **Attach by PID:** reads the image path and command line of a running process.
  - Observe-only by default.
  - Control and relaunch after exit are explicit opt-ins.
- **Callbacks** for every event (`onStart`, `onExit`, `onStop`, `onSuspend`,
  `onResume`, `onRestartFailed`, `onGiveUp`). They run in order on the watchdog thread
  with no internal lock held, and they may call back into the same `Process`.
- **Logging** through a `Logger` interface.
  - `FileLogger` appends thread-safe UTF-8 lines.
  - Arguments are not logged unless enabled.

## Limitations

- **Windows only.** The implementation uses the Win32 process API. It builds with
  MSVC (CI uses Visual Studio 2026 and 2022) at the Windows 10 API level.
- **Exit classification is a heuristic.**
  - Exit code `0` is `Success`.
  - Codes `0xC0000000`–`0xFFFFFFFF` are `AbnormalTermination`, which is what unhandled
    exceptions produce.
  - Everything else is `Failure`.

  A program can return any of these on purpose, so the library never claims that a
  crash happened.
- **A relaunch reproduces the command line**, and the image path for attached
  processes. It does not reproduce the original environment, user, elevation or
  session. The working directory is reproduced only if you set it.
- **Attaching** relies on `NtQueryInformationProcess(ProcessCommandLineInformation)`.
  That information class is not in Microsoft's documented list; community headers
  date it to Windows 8.1. Elevated, protected and other-user processes usually cannot be
  opened.
- **Suspension** suspends every thread through Toolhelp snapshots and `SuspendThread`.
  It is not atomic, and Microsoft documents `SuspendThread` as a debugger tool. See
  [design notes](docs/design.md#suspension).
- **No Job object.** If the managing program crashes, its children keep running.
  `terminateOnDestruction` only applies when the `Process` object is destroyed
  normally.
- **Observe-only is a guard against accidents, not a security boundary.**
- **Not tested:**
  - managing a process of the other bitness (x86 ↔ x64);
  - ARM64;
  - elevated or other-session processes;
  - Windows versions other than the CI image.

The [design notes](docs/design.md) define the full behaviour contract: lifecycle,
threading, callbacks, ownership, restart policy and errors.

## Build and test

Prerequisites:

- Windows 10 or 11.
- Visual Studio 2022 or 2026 with the **Desktop development with C++** workload (MSVC
  and a Windows SDK).
- CMake 3.21 or newer on `PATH`; Visual Studio 2026 needs CMake 4.2 or newer. Visual
  Studio's bundled CMake is available in its Developer PowerShell, or install CMake
  with `winget install Kitware.CMake`.
- Git.

From a fresh clone, in PowerShell:

```powershell
git clone https://github.com/dsiniukov/process-manager.git
cd process-manager

cmake --preset msvc-x64                 # configure (newest Visual Studio found, x64)
cmake --build --preset msvc-x64-debug   # build Debug
ctest --preset msvc-x64-debug           # run unit + integration tests

cmake --build --preset msvc-x64-release
ctest --preset msvc-x64-release
```

For a 32-bit (x86) build, use the `msvc-x86` presets instead: `cmake --preset msvc-x86`,
then `msvc-x86-debug` or `msvc-x86-release`. Build trees go to `build/<preset>/`.

The presets do not name a Visual Studio version, so CMake uses the newest one it finds.
To pick one, set the generator before the first configure, for example
`$env:CMAKE_GENERATOR = "Visual Studio 17 2022"`.

Other generators such as Ninja also work from a Developer PowerShell
(`cmake -S . -B build/ninja -G Ninja -DCMAKE_BUILD_TYPE=Release`), but CI does not
test them.

CMake options:

| Option | Default | Effect |
|---|---|---|
| `PM_BUILD_EXAMPLES` | `ON` | Build `process_manager_demo`. |
| `PM_BUILD_TESTS` | `ON` | Build the tests and register them with CTest. |
| `PM_WARNINGS_AS_ERRORS` | `OFF` | `/WX` (CI turns it on). |
| `PM_BUILD_DOCS` | `OFF` | Add a `pm_docs` target that runs Doxygen on the public headers (needs Doxygen). |

**Why C++17 and these Visual Studio versions:** the code needs `std::optional`,
`std::string_view` and `std::filesystem`, and C++17's guaranteed copy elision. Nothing
requires C++20. Visual Studio 2026 and 2022 are the toolchains on GitHub's
`windows-2025` and `windows-2022` runners, so CI tests both. Other C++17 compilers for
Windows may work but are not tested.

## Example

`examples/demo.cpp` is a short, non-interactive tour. It supervises copies of itself
started in a `--worker` mode, so it never touches other programs. It finishes in a few
seconds.

```powershell
.\build\msvc-x64\Debug\process_manager_demo.exe                 # log: .\process_manager_demo.log
.\build\msvc-x64\Debug\process_manager_demo.exe --log C:\temp\pm.log
```

It prints one line per lifecycle event. The excerpt below is illustrative: it was
assembled from the demo's format strings, not captured from a run, and process IDs and
paths differ on every run.

```text
1) A worker that exits with code 3 after 300 ms; restart on failure, at most 2 attempts
  [flaky] Started pid 4312
  [flaky] Exited pid 4312 exit code 0x00000003 (failure)
  [flaky] Started pid 7720 restart attempt 1
  ...
  [flaky] GaveUp restart attempt 2
  status: Failed, automatic restarts: 2

2) A long-running worker controlled through the API
  [worker] Started pid 6100
  [worker] Suspended pid 6100
  suspend() returned true
  ...
3) Attaching to the running worker without control rights
  observed command line: "C:\...\process_manager_demo.exe" --worker --lifetime-ms 60000 --exit-code 0
  stop() refused: stop: the process was attached without AttachOptions::allowControl
```

The log file receives UTF-8 lines such as
`2026-01-01 12:00:00.000 [INFO] [worker] launched process 6100 (C:\...\process_manager_demo.exe)`.

Using the library from your own CMake project:

```cmake
add_subdirectory(process-manager)
target_link_libraries(your_app PRIVATE process_manager::process_manager)
```

```cpp
#include "process_manager/process.h"

using namespace process_manager;

ProcessOptions options;
options.restart.mode = RestartMode::OnFailure;
options.restart.maxConsecutiveRestarts = 5;
options.logger = std::make_shared<FileLogger>(L"supervisor.log");
options.callbacks.onExit = [](const ProcessEvent& event) {
    // event.exit->exitCode, event.exit->kind; runs on the watchdog thread
};

Process server(L"C:\\Tools\\server.exe", {L"--port", L"8080"}, options);  // throws on failure
// ... server.status(), server.processId(), server.suspend(), ...
server.stop();
```

[docs/migration.md](docs/migration.md) maps the 2014 API to the current one.

## Tests and CI

Tests use a small built-in runner, with no third-party test framework.

- **`pm_unit_tests`** (CTest name `unit`) needs no child processes. It covers:
  - command-line quoting, checked against `CommandLineToArgvW`;
  - UTF-8 and UTF-16 conversion and its error cases;
  - restart policy and backoff, and exit classification;
  - `UniqueHandle` ownership;
  - `Win32Error`;
  - `FileLogger`: appending, UTF-8, concurrent writers and open failure.
- **`pm_integration_tests`** (CTest name `integration`) drives `pm_test_child.exe`, a
  purpose-built child. The tests only start, stop, suspend or attach to children they
  launched themselves. Every wait is event-driven and bounded. It covers:
  - the lifecycle;
  - manual stop versus automatic restart, and retry limits and backoff;
  - failed relaunches;
  - abnormal termination (a real unhandled exception in the child);
  - Unicode, space-containing paths and arguments;
  - attach in observe-only, control and relaunch modes;
  - suspension, checked through per-thread suspend counts;
  - destruction behaviour;
  - callback ordering, threading, reentrancy (including the first callback, during
    construction) and exceptions;
  - logger failures, and a logger that takes an application lock;
  - a concurrency smoke test.

Run a subset directly:

```powershell
.\build\msvc-x64\Debug\pm_integration_tests.exe --child .\build\msvc-x64\Debug\pm_test_child.exe --list
.\build\msvc-x64\Debug\pm_integration_tests.exe --child .\build\msvc-x64\Debug\pm_test_child.exe --filter suspend
```

[`.github/workflows/windows-ci.yml`](.github/workflows/windows-ci.yml) runs on pushes
to `master`, on pull requests and on manual dispatch. It uses read-only permissions and
needs no secrets.

- **Runners:** `windows-2025` (Visual Studio 2026, CMake 4.x) and `windows-2022`
  (Visual Studio 2022, CMake 3.31).
- **Matrix:** x64 Debug and Release on both runners; x86 Debug and Release on
  `windows-2025`.
- **Steps per entry:** configure with warnings as errors, build, run CTest, then run
  the demo.

The badge at the top shows the real result of the latest run on `master`.

### Verification status

What has been checked so far, during the 2026 refactor:

- **MSVC build and Windows test runs: not confirmed yet.** The refactor was done on
  macOS without a Windows machine. The first CI run stopped at the configure step: the
  presets asked for Visual Studio 2022, and the `windows-2025` image ships only Visual
  Studio 2026. The presets no longer name a version. Treat the CI badge as the source
  of truth.
- **Cross-compilation:** every target (library, demo, tests, child) was compiled and
  linked for x64 (Debug) and x86 (Release) with clang (zig 0.17, MinGW-w64 headers) and
  `-Wall -Wextra -Wpedantic -Werror`. This checks compilation only.
- **Platform-independent logic** (quoting, restart policy, exit classification) was
  run on macOS with AddressSanitizer and UndefinedBehaviorSanitizer. That run included
  20,000 randomized round trips against a reference parser written from Microsoft's
  documented rules.

## Troubleshooting

- **"Could not find any instance of Visual Studio"** when configuring: install the
  *Desktop development with C++* workload. For Visual Studio 2026, use CMake 4.2 or
  newer; older versions do not know it. Delete `build/<preset>` after changing the
  generator.
- **No presets listed / preset not found:** the presets only apply on a Windows host.
  `cmake --list-presets` must be run from the repository root.
- **An integration test reports `ERROR_ACCESS_DENIED`:** security software may block
  creating, suspending or opening processes started from `%TEMP%`. The Unicode test
  copies the child executable there.
- **Leftover `pm_test_child.exe` processes:** they should not occur, because owned
  children are terminated when a test's `Process` is destroyed. As a last resort,
  every test child exits on its own after 120 seconds.
- **Attach fails with `ERROR_ACCESS_DENIED`:** the target is elevated, protected or
  owned by another user. Run the manager with matching rights, or do not attach to it.
- **No log file:** the `FileLogger` constructor throws `Win32Error` if the parent
  directory does not exist. Logging is off unless you set `ProcessOptions::logger`.
- **Non-ASCII text garbled in the console:** this depends on the console code page.
  Log files are always UTF-8.

## Repository layout

```text
include/process_manager/  public headers (API reference in the comments)
src/                      library implementation
examples/demo.cpp         non-interactive example
tests/                    unit tests, integration tests, test child (tests/child)
docs/design.md            behaviour contract and design notes
docs/migration.md         changes from the 2014 code
docs/history/             original task statement and README
.github/workflows/        Windows CI
```

## License

This repository does not contain a license file.
