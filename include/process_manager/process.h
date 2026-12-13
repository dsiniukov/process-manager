// Launching, watching and restarting a Windows process.
#pragma once

#include "process_manager/errors.h"
#include "process_manager/logger.h"
#include "process_manager/restart_policy.h"
#include "process_manager/unique_handle.h"

#include <windows.h>

#include <chrono>
#include <functional>
#include <memory>
#include <optional>
#include <string>
#include <vector>

namespace process_manager {

/// Exit code passed to TerminateProcess() by stop(), restart() and destruction.
/// The value comes from the 2014 version. It is informational only: manual stops
/// are recognised from internal state, never from the exit code.
inline constexpr DWORD kStopExitCode = 0x4D5A;

enum class ProcessStatus {
    /// A process is alive and being watched.
    Running,
    /// A process is alive and its threads were suspended by suspend().
    Suspended,
    /// The process exited without stop(); an automatic restart is pending.
    Restarting,
    /// No process and no pending restart: stopped by stop(), or it exited and the
    /// restart policy (or attach mode) did not ask for a restart. start() relaunches.
    Stopped,
    /// Automatic restarts gave up (retry limit reached). start() relaunches.
    Failed,
};

[[nodiscard]] const wchar_t* toString(ProcessStatus status) noexcept;

/// What to launch. All strings are UTF-16 and passed to CreateProcessW unchanged.
struct LaunchSpec {
    /// Full command line, including argv[0]. Required.
    std::wstring commandLine;
    /// Optional lpApplicationName. When set, no search path is used. When empty,
    /// CreateProcessW resolves argv[0] with its documented search order, so prefer
    /// absolute paths for anything security-sensitive.
    std::wstring applicationPath;
    /// Optional working directory; empty inherits the current directory of the
    /// calling process at launch time.
    std::wstring workingDirectory;

    /// Builds a spec from an executable and separately quoted arguments.
    static LaunchSpec fromArguments(const std::wstring& executable, const std::vector<std::wstring>& arguments = {});
    /// Uses `commandLine` verbatim.
    static LaunchSpec fromCommandLine(std::wstring commandLine);
};

/// How a watched process ended.
struct ExitInfo {
    DWORD processId = 0;
    DWORD exitCode = 0;
    ExitKind kind = ExitKind::Success;
    /// True when stop() or restart() terminated the process. False for an exit the
    /// watchdog observed, and in the rare case where the process had already exited
    /// by itself when stop() ran (the event is still Stopped, and no restart follows).
    /// Destruction does not report exits.
    bool requestedByStop = false;
    /// Time from launch (or attach) until the exit was observed.
    std::chrono::milliseconds runTime{0};
};

enum class EventKind {
    Started,        ///< A process was launched (initially, by start()/restart(), or automatically).
    Exited,         ///< The process ended without stop(); see ProcessEvent::exit.
    Stopped,        ///< stop()/restart() ended the process (see ExitInfo) or cancelled a pending restart.
    Suspended,      ///< suspend() succeeded.
    Resumed,        ///< resume() succeeded.
    RestartFailed,  ///< An automatic relaunch attempt failed; see ProcessEvent::errorCode.
    GaveUp,         ///< The retry limit was reached; status is now Failed.
};

[[nodiscard]] const wchar_t* toString(EventKind kind) noexcept;

struct ProcessEvent {
    EventKind kind = EventKind::Started;
    /// The process the event refers to; 0 if there is none (for example a cancelled
    /// restart or a failed launch).
    DWORD processId = 0;
    /// Set for Exited, and for Stopped when a process was terminated.
    std::optional<ExitInfo> exit;
    /// Win32 error code of the failed launch (RestartFailed only).
    DWORD errorCode = 0;
    /// For automatic restarts (Started, RestartFailed, GaveUp): the consecutive
    /// attempt number, starting at 1. 0 for launches requested through the API.
    unsigned restartAttempt = 0;
};

using EventCallback = std::function<void(const ProcessEvent&)>;

/// Optional callbacks; empty members are skipped. See "Callback contract" in Process.
struct ProcessCallbacks {
    EventCallback onStart;
    EventCallback onExit;
    EventCallback onStop;
    EventCallback onSuspend;
    EventCallback onResume;
    EventCallback onRestartFailed;
    EventCallback onGiveUp;
};

struct ProcessOptions {
    RestartPolicy restart;
    /// Terminate a process that this object launched when the Process is destroyed.
    /// Processes obtained by attaching are never terminated on destruction.
    bool terminateOnDestruction = true;
    /// How long stop() and destruction wait for a terminated process to finish.
    std::chrono::milliseconds stopTimeout{5000};
    /// Optional diagnostics sink; nullptr disables logging.
    std::shared_ptr<Logger> logger;
    /// Label used as the log source; defaults to the executable file name.
    std::wstring name;
    /// Log the full command line. Off by default because arguments can contain
    /// secrets; only the executable path is logged otherwise.
    bool logCommandLine = false;
    ProcessCallbacks callbacks;
};

/// Identifies an already running process for the attaching constructor.
struct AttachTo {
    DWORD processId = 0;
};

/// Opt-in rights for an attached (not launched) process. By default the Process
/// only observes it: it can report status and exit, but never terminates, suspends
/// or relaunches it on its own.
struct AttachOptions {
    /// Allow stop(), restart(), suspend() and resume() on the attached process.
    /// Requests PROCESS_TERMINATE access in addition to the observation rights.
    bool allowControl = false;
    /// After the attached process exits, relaunch it from its extracted command line
    /// according to ProcessOptions::restart. Relaunched processes are owned.
    bool restartAfterExit = false;
    /// Working directory for relaunches; empty inherits the current directory.
    std::wstring workingDirectory;
};

/// Launches (or attaches to) one Windows process, watches it from a dedicated
/// thread and restarts it according to a RestartPolicy.
///
/// Ownership: a process launched by this object is *owned*: it can be stopped,
/// suspended and restarted, and is terminated on destruction when
/// ProcessOptions::terminateOnDestruction is set. An attached process is *borrowed*:
/// control requires AttachOptions::allowControl, and it is never terminated on
/// destruction. Process objects are move-only; a moved-from object may only be
/// destroyed or assigned to (other calls throw std::logic_error).
///
/// Thread safety: all member functions except the destructor and assignment may be
/// called concurrently from any thread. Control operations (start, stop, restart,
/// suspend, resume) are serialised.
///
/// Callback contract:
/// - Callbacks run on the watchdog thread of this object, one at a time, in the
///   order the events happened, without any internal lock held.
/// - They are delivered asynchronously: for example onStop may run after stop() has
///   returned. The first callback can run as soon as the constructor has returned,
///   never earlier.
/// - A callback may call any member function of the same Process (including stop(),
///   start() and setCallbacks()), but must not destroy it. Destroying it from a
///   callback, including move-assigning to it or resetting a pointer that owns it,
///   calls std::terminate().
/// - Exceptions thrown by a callback are caught, logged and discarded.
/// - Events not yet delivered when destruction starts are discarded; no callback runs
///   after the destructor has returned.
class Process {
public:
    /// Launches `spec` and starts watching it. Throws std::invalid_argument for an
    /// invalid spec and Win32Error if the process cannot be created.
    explicit Process(LaunchSpec spec, ProcessOptions options = {});

    /// Convenience overload: LaunchSpec::fromArguments(executable, arguments).
    explicit Process(const std::wstring& executable, const std::vector<std::wstring>& arguments = {},
                     ProcessOptions options = {});

    /// Attaches to a running process: reads its image path and command line (needed
    /// for relaunching) and starts watching it. Throws std::invalid_argument for
    /// PID 0 or the calling process, or when AttachOptions::restartAfterExit is set and
    /// the command line cannot be used for a launch. Throws Win32Error if the process
    /// cannot be opened or queried (for example access denied, or a protected process).
    explicit Process(AttachTo target, ProcessOptions options = {}, AttachOptions attachOptions = {});

    ~Process();

    Process(Process&&) noexcept;
    Process& operator=(Process&&) noexcept;
    Process(const Process&) = delete;
    Process& operator=(const Process&) = delete;

    /// Launches a new process if none is running and no restart is pending.
    /// Returns false (and does nothing) in Running, Suspended and Restarting.
    /// Throws Win32Error if the launch fails; the status is then unchanged. For an
    /// attached process whose command line cannot be reused, throws
    /// std::invalid_argument.
    bool start();

    /// Terminates the current process without restarting it, waits up to
    /// ProcessOptions::stopTimeout for it to finish, and enters Stopped. In
    /// Restarting it cancels the pending restart. Returns false in Stopped/Failed.
    /// If the process has not finished within the timeout, the reported exit code is
    /// kStopExitCode, the code it will end with.
    /// Throws ControlNotPermittedError for a borrowed process without control rights,
    /// and Win32Error if TerminateProcess fails (the process then keeps running).
    bool stop();

    /// stop() (if anything is running or pending) followed by start(). Throws like
    /// stop() and start(). If the launch fails, no process is running and the status
    /// is Stopped (or stays Failed if it was Failed).
    void restart();

    /// Suspends every thread of the running process (see "Suspension" in the
    /// repository's docs/design.md for the mechanism and its limits). Returns false
    /// if the status is not Running.
    /// Throws ControlNotPermittedError or Win32Error.
    bool suspend();

    /// Resumes the threads suspended by suspend(). Returns false if not Suspended.
    bool resume();

    [[nodiscard]] ProcessStatus status() const;
    /// ID of the current process while Running or Suspended.
    [[nodiscard]] std::optional<DWORD> processId() const;
    /// ID of the primary thread; only known for processes launched by this object.
    [[nodiscard]] std::optional<DWORD> primaryThreadId() const;

    /// Returns a new handle to the current process, owned by the caller and valid
    /// even after the process is stopped or replaced. Empty if no process is running.
    /// An observe-only Process only hands out SYNCHRONIZE and
    /// PROCESS_QUERY_LIMITED_INFORMATION (ControlNotPermittedError otherwise). This is
    /// a guard against accidental control, not a security boundary: whether a right
    /// can be granted is decided by Windows (Win32Error if DuplicateHandle fails).
    [[nodiscard]] UniqueHandle duplicateProcessHandle(DWORD desiredAccess = SYNCHRONIZE |
                                                                            PROCESS_QUERY_LIMITED_INFORMATION) const;

    /// Like duplicateProcessHandle() for the primary thread. Empty for attached
    /// processes and when no process is running.
    [[nodiscard]] UniqueHandle duplicatePrimaryThreadHandle(
        DWORD desiredAccess = SYNCHRONIZE | THREAD_QUERY_LIMITED_INFORMATION) const;

    /// Command line used for (re)launching: the launch spec, or the command line
    /// read from an attached process.
    [[nodiscard]] std::wstring commandLine() const;

    /// How the most recent process ended, if any has.
    [[nodiscard]] std::optional<ExitInfo> lastExit() const;

    /// Number of successful automatic restarts since construction.
    [[nodiscard]] unsigned restartCount() const;

    /// Whether the current process was launched by this object.
    [[nodiscard]] bool ownsProcess() const;

    /// Whether stop()/suspend() are permitted for the current process.
    [[nodiscard]] bool canControl() const;

    /// Replaces all callbacks. Takes effect for events delivered after the call.
    void setCallbacks(ProcessCallbacks callbacks);

private:
    class Impl;
    Impl& impl() const;
    std::unique_ptr<Impl> impl_;
};

}  // namespace process_manager
