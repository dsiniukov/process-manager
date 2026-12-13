#include "process_manager/process.h"

#include "process_manager/command_line.h"
#include "process_manager/encoding.h"
#include "win32_support.h"

#include <algorithm>
#include <cstdint>
#include <cwchar>
#include <deque>
#include <exception>
#include <mutex>
#include <stdexcept>
#include <string>
#include <thread>
#include <utility>
#include <vector>

namespace process_manager {

// ---------------------------------------------------------------------------
// Free functions and small helpers
// ---------------------------------------------------------------------------

const wchar_t* toString(ProcessStatus status) noexcept {
    switch (status) {
    case ProcessStatus::Running:
        return L"Running";
    case ProcessStatus::Suspended:
        return L"Suspended";
    case ProcessStatus::Restarting:
        return L"Restarting";
    case ProcessStatus::Stopped:
        return L"Stopped";
    case ProcessStatus::Failed:
        return L"Failed";
    }
    return L"Unknown";
}

const wchar_t* toString(EventKind kind) noexcept {
    switch (kind) {
    case EventKind::Started:
        return L"Started";
    case EventKind::Exited:
        return L"Exited";
    case EventKind::Stopped:
        return L"Stopped";
    case EventKind::Suspended:
        return L"Suspended";
    case EventKind::Resumed:
        return L"Resumed";
    case EventKind::RestartFailed:
        return L"RestartFailed";
    case EventKind::GaveUp:
        return L"GaveUp";
    }
    return L"Unknown";
}

LaunchSpec LaunchSpec::fromArguments(const std::wstring& executable, const std::vector<std::wstring>& arguments) {
    LaunchSpec spec;
    spec.commandLine = buildCommandLine(executable, arguments);
    return spec;
}

LaunchSpec LaunchSpec::fromCommandLine(std::wstring commandLine) {
    LaunchSpec spec;
    spec.commandLine = std::move(commandLine);
    return spec;
}

namespace {

using Clock = std::chrono::steady_clock;
using std::chrono::milliseconds;

// CreateProcessW limit, including the terminating null character.
constexpr std::size_t kMaxCommandLineChars = 32767;

// Rights an observe-only Process may hand out through duplicateProcessHandle().
constexpr DWORD kObserveAccess = SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION;

// Upper bound for a single restart delay. Keeps steady_clock arithmetic far from
// overflow when RestartPolicy::maxDelay is huge, and stays below the ~49.7-day limit
// of a finite Win32 wait.
constexpr milliseconds kMaxRestartWait = std::chrono::hours(24 * 30);

void validate(const LaunchSpec& spec) {
    if (spec.commandLine.empty()) {
        throw std::invalid_argument("LaunchSpec::commandLine must not be empty");
    }
    if (spec.commandLine.size() >= kMaxCommandLineChars) {
        throw std::invalid_argument("LaunchSpec::commandLine exceeds the 32767-character Windows limit");
    }
    const auto hasNul = [](const std::wstring& text) { return text.find(L'\0') != std::wstring::npos; };
    if (hasNul(spec.commandLine) || hasNul(spec.applicationPath) || hasNul(spec.workingDirectory)) {
        throw std::invalid_argument("LaunchSpec strings must not contain NUL characters");
    }
}

DWORD toTimeoutMs(milliseconds duration) noexcept {
    if (duration.count() <= 0) {
        return 0;
    }
    if (duration.count() >= static_cast<long long>(INFINITE)) {
        return INFINITE - 1;
    }
    return static_cast<DWORD>(duration.count());
}

std::wstring hex(DWORD value) {
    wchar_t buffer[16];
    std::swprintf(buffer, sizeof(buffer) / sizeof(buffer[0]), L"0x%08lX", static_cast<unsigned long>(value));
    return buffer;
}

std::wstring fileNameOf(const std::wstring& path) {
    const std::size_t separator = path.find_last_of(L"\\/");
    return separator == std::wstring::npos ? path : path.substr(separator + 1);
}

std::wstring executableOf(const LaunchSpec& spec) {
    return spec.applicationPath.empty() ? firstToken(spec.commandLine) : spec.applicationPath;
}

std::wstring widen(const char* text) {
    try {
        return utf8ToWideLossy(text != nullptr ? text : "");
    } catch (...) {
        return L"<unprintable>";
    }
}

UniqueHandle createWakeEvent() {
    // Auto-reset: one SetEvent wakes the watchdog once, and a signal sent while the
    // watchdog is busy is kept until its next wait, so no wake-up is lost.
    UniqueHandle event(::CreateEventW(nullptr, FALSE, FALSE, nullptr));
    if (!event) {
        throwLastError("CreateEventW");
    }
    return event;
}

UniqueHandle duplicate(HANDLE source, DWORD desiredAccess) {
    HANDLE copy = nullptr;
    if (!::DuplicateHandle(::GetCurrentProcess(), source, ::GetCurrentProcess(), &copy, desiredAccess, FALSE, 0)) {
        throwLastError("DuplicateHandle");
    }
    return UniqueHandle(copy);
}

/// A process currently managed by a Process object.
struct Child {
    UniqueHandle process;
    UniqueHandle thread;  // primary thread; empty for attached processes
    DWORD processId = 0;
    DWORD threadId = 0;
    bool owned = false;  // launched by this object
    Clock::time_point since{};
};

Child launchChild(const LaunchSpec& spec) {
    validate(spec);
    // CreateProcessW may write to the command-line buffer, so pass a private copy.
    std::wstring commandLine = spec.commandLine;
    STARTUPINFOW startup{};
    startup.cb = sizeof(startup);
    PROCESS_INFORMATION info{};
    const wchar_t* application = spec.applicationPath.empty() ? nullptr : spec.applicationPath.c_str();
    const wchar_t* directory = spec.workingDirectory.empty() ? nullptr : spec.workingDirectory.c_str();
    if (!::CreateProcessW(application, commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr, directory, &startup,
                          &info)) {
        throwLastError("CreateProcessW");
    }
    Child child;
    child.process.reset(info.hProcess);
    child.thread.reset(info.hThread);
    child.processId = info.dwProcessId;
    child.threadId = info.dwThreadId;
    child.owned = true;
    child.since = Clock::now();
    return child;
}

}  // namespace

// ---------------------------------------------------------------------------
// Process::Impl
// ---------------------------------------------------------------------------
//
// Concurrency design:
// - stateMutex_ guards all mutable state and is only held for short sections.
// - The Logger is never called while either mutex is held: lines produced under a
//   lock are collected in a LogBatch and written after the locks are released.
// - operationMutex_ serialises control operations (start/stop/restart/suspend/
//   resume) and automatic relaunches. It is never held while callbacks run.
// - The watchdog thread waits on the wake event and (when a process is running) on
//   its own duplicate of the process handle, so it never blocks other threads and
//   never waits on a handle that another thread may close.
// - generation_ changes whenever a control operation or the watchdog replaces or
//   drops the current process. The watchdog ignores an exit it observed for an older
//   generation, which is how a stop() is told apart from an unexpected exit.
// - Callbacks are queued under stateMutex_ and invoked by the watchdog thread with
//   no lock held. The watchdog is started by the Process constructor only after the
//   Impl is fully built and stored, so a callback never sees a half-built object.

class Process::Impl {
public:
    Impl(LaunchSpec spec, ProcessOptions options);
    Impl(AttachTo target, ProcessOptions options, AttachOptions attachOptions);
    ~Impl();

    Impl(const Impl&) = delete;
    Impl& operator=(const Impl&) = delete;

    /// Starts the watchdog thread. Called once, by the Process constructor, after
    /// impl_ is set. If it throws, an owned child is terminated.
    void startWatchdog();

    bool start();
    bool stop();
    void restart();
    bool suspend();
    bool resume();

    ProcessStatus status() const;
    std::optional<DWORD> processId() const;
    std::optional<DWORD> primaryThreadId() const;
    UniqueHandle duplicateProcessHandle(DWORD desiredAccess) const;
    UniqueHandle duplicatePrimaryThreadHandle(DWORD desiredAccess) const;
    std::wstring commandLine() const;
    std::optional<ExitInfo> lastExit() const;
    unsigned restartCount() const;
    bool ownsProcess() const;
    bool canControl() const;
    void setCallbacks(ProcessCallbacks callbacks);

private:
    /// Collects log lines produced while an internal lock is held and writes them
    /// when it is destroyed. Declare it before the lock guards so that it is
    /// destroyed (and the Logger called) after they are released.
    class LogBatch {
    public:
        explicit LogBatch(const Impl& owner) noexcept : owner_(owner) {}
        ~LogBatch() { flush(); }
        LogBatch(const LogBatch&) = delete;
        LogBatch& operator=(const LogBatch&) = delete;

        void add(LogLevel level, std::wstring message) noexcept {
            if (!owner_.logger_) {
                return;
            }
            try {
                lines_.emplace_back(level, std::move(message));
            } catch (...) {
                // Dropping a diagnostic line is preferable to failing an operation.
            }
        }

        void flush() noexcept {
            for (const auto& [level, message] : lines_) {
                owner_.log(level, message);
            }
            lines_.clear();
        }

    private:
        const Impl& owner_;
        std::vector<std::pair<LogLevel, std::wstring>> lines_;
    };

    struct WaitPlan {
        std::uint64_t generation = 0;
        UniqueHandle process;  // watchdog-owned duplicate, empty if nothing to watch
        DWORD timeout = INFINITE;
        bool restartDue = false;
    };

    void watchdogMain() noexcept;
    bool watchdogIteration();
    void dispatchEvents();
    WaitPlan planWaitLocked();
    void handleExit(const WaitPlan& plan);
    void attemptRestart(std::uint64_t generation);
    void scheduleRestartLocked(LogBatch& logs);
    bool startLocked(LogBatch& logs);
    bool stopLocked(LogBatch& logs);
    void terminateLaunchedChild() noexcept;
    void finalizeOnDestruction() noexcept;

    void queueEventLocked(ProcessEvent event);
    void wake() const noexcept;
    bool canControlLocked() const noexcept { return child_.owned || allowControlBorrowed_; }
    EventCallback callbackForLocked(EventKind kind) const;
    std::wstring launchDescriptionLocked() const;
    void log(LogLevel level, const std::wstring& message) const noexcept;

    /// For noexcept code: builds the message only if a logger is set, and drops it if
    /// building it throws (for example std::bad_alloc).
    template <typename MakeMessage>
    void logNoThrow(LogLevel level, MakeMessage&& makeMessage) const noexcept {
        if (!logger_) {
            return;
        }
        try {
            log(level, makeMessage());
        } catch (...) {
        }
    }

    // Configuration: written only during construction.
    RestartPolicy policy_;
    bool terminateOnDestruction_;
    milliseconds stopTimeout_;
    std::shared_ptr<Logger> logger_;
    std::wstring name_;
    bool logCommandLine_;
    bool allowControlBorrowed_ = false;
    bool restartBorrowed_ = false;

    std::mutex operationMutex_;
    mutable std::mutex stateMutex_;
    UniqueHandle wakeEvent_;
    std::thread watchdog_;

    // State guarded by stateMutex_.
    LaunchSpec spec_;
    ProcessStatus status_ = ProcessStatus::Stopped;
    Child child_;
    std::vector<UniqueHandle> suspendedThreads_;
    std::optional<ExitInfo> lastExit_;
    std::uint64_t generation_ = 0;
    unsigned consecutiveRestarts_ = 0;
    unsigned totalRestarts_ = 0;
    Clock::time_point nextRestartAt_{};
    std::deque<ProcessEvent> pendingEvents_;
    ProcessCallbacks callbacks_;
    bool shuttingDown_ = false;
};

Process::Impl::Impl(LaunchSpec spec, ProcessOptions options)
    : policy_(options.restart),
      terminateOnDestruction_(options.terminateOnDestruction),
      stopTimeout_(options.stopTimeout),
      logger_(std::move(options.logger)),
      name_(std::move(options.name)),
      logCommandLine_(options.logCommandLine),
      wakeEvent_(createWakeEvent()),
      spec_(std::move(spec)),
      callbacks_(std::move(options.callbacks)) {
    validate(spec_);
    if (name_.empty()) {
        name_ = fileNameOf(executableOf(spec_));
    }
    try {
        child_ = launchChild(spec_);
    } catch (const Win32Error& error) {
        log(LogLevel::Error,
            L"launch failed: " + launchDescriptionLocked() + L": " + detail::describeWin32Error(error.win32Error()));
        throw;
    }
    try {
        status_ = ProcessStatus::Running;
        ++generation_;
        log(LogLevel::Info,
            L"launched process " + std::to_wstring(child_.processId) + L" (" + launchDescriptionLocked() + L")");
        ProcessEvent event;
        event.kind = EventKind::Started;
        event.processId = child_.processId;
        queueEventLocked(std::move(event));
    } catch (...) {
        // The destructor will not run for a failed constructor: do not leave a
        // process behind that nobody can reach.
        terminateLaunchedChild();
        throw;
    }
    // The watchdog is started by the Process constructor; see startWatchdog().
}

Process::Impl::Impl(AttachTo target, ProcessOptions options, AttachOptions attachOptions)
    : policy_(options.restart),
      terminateOnDestruction_(options.terminateOnDestruction),
      stopTimeout_(options.stopTimeout),
      logger_(std::move(options.logger)),
      name_(std::move(options.name)),
      logCommandLine_(options.logCommandLine),
      allowControlBorrowed_(attachOptions.allowControl),
      restartBorrowed_(attachOptions.restartAfterExit),
      wakeEvent_(createWakeEvent()),
      callbacks_(std::move(options.callbacks)) {
    if (target.processId == 0) {
        throw std::invalid_argument("cannot attach to process ID 0");
    }
    if (target.processId == ::GetCurrentProcessId()) {
        throw std::invalid_argument("cannot attach to the calling process");
    }

    // Least privilege: observing needs only SYNCHRONIZE (wait) and limited query
    // rights (exit code, image path, command line). Termination is opt-in.
    const DWORD access = kObserveAccess | (allowControlBorrowed_ ? PROCESS_TERMINATE : 0);
    UniqueHandle process(::OpenProcess(access, FALSE, target.processId));
    if (!process) {
        throwLastError("OpenProcess");
    }
    if (::WaitForSingleObject(process.get(), 0) == WAIT_OBJECT_0) {
        throwWin32Error(ERROR_PROCESS_ABORTED, "attach: the process has already exited");
    }

    spec_.applicationPath = detail::queryImagePath(process.get());
    spec_.commandLine = detail::queryCommandLine(process.get());
    if (spec_.commandLine.empty()) {
        spec_.commandLine = L"\"" + spec_.applicationPath + L"\"";
    }
    spec_.workingDirectory = std::move(attachOptions.workingDirectory);
    if (restartBorrowed_) {
        validate(spec_);  // fail now rather than at the first relaunch
    }
    if (name_.empty()) {
        name_ = fileNameOf(spec_.applicationPath);
    }

    child_.process = std::move(process);
    child_.processId = target.processId;
    child_.owned = false;
    child_.since = Clock::now();
    status_ = ProcessStatus::Running;
    ++generation_;
    log(LogLevel::Info, L"attached to process " + std::to_wstring(child_.processId) + L" (" +
                            launchDescriptionLocked() + L"); control " +
                            (allowControlBorrowed_ ? L"allowed" : L"not allowed") + L"; relaunch after exit " +
                            (restartBorrowed_ ? L"enabled" : L"disabled"));
}

Process::Impl::~Impl() {
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        shuttingDown_ = true;
        pendingEvents_.clear();
    }
    wake();
    if (watchdog_.joinable()) {
        if (watchdog_.get_id() == std::this_thread::get_id()) {
            // Destroying a Process from its own callback would free the object while the
            // watchdog is still running inside it. Fail fast instead of corrupting memory.
            logNoThrow(LogLevel::Error,
                       [] { return std::wstring(L"Process destroyed from its own callback; terminating"); });
            std::terminate();
        }
        watchdog_.join();
    }
    // The watchdog has exited; callers must not use the object concurrently with its
    // destruction, so the remaining state is accessed by this thread only.
    finalizeOnDestruction();
}

void Process::Impl::startWatchdog() {
    try {
        watchdog_ = std::thread([this] { watchdogMain(); });
    } catch (...) {
        // Process's constructor is failing and the caller never gets the object, so
        // terminate an owned child even if terminateOnDestruction is off.
        terminateLaunchedChild();
        throw;
    }
}

void Process::Impl::terminateLaunchedChild() noexcept {
    if (child_.owned && child_.process) {
        ::TerminateProcess(child_.process.get(), kStopExitCode);
        ::WaitForSingleObject(child_.process.get(), toTimeoutMs(stopTimeout_));
    }
    child_ = Child{};
}

void Process::Impl::finalizeOnDestruction() noexcept {
    if (!child_.process) {
        logNoThrow(LogLevel::Info, [] { return std::wstring(L"Process object destroyed"); });
        return;
    }
    const DWORD processId = child_.processId;
    const auto describe = [processId](const wchar_t* what) {
        return L"Process object destroyed; process " + std::to_wstring(processId) + what;
    };
    if (child_.owned && terminateOnDestruction_) {
        const BOOL terminated = ::TerminateProcess(child_.process.get(), kStopExitCode);
        const DWORD error = terminated ? ERROR_SUCCESS : ::GetLastError();
        if (terminated || ::WaitForSingleObject(child_.process.get(), 0) == WAIT_OBJECT_0) {
            suspendedThreads_.clear();  // termination ends the threads; only close the handles
            if (::WaitForSingleObject(child_.process.get(), toTimeoutMs(stopTimeout_)) == WAIT_OBJECT_0) {
                logNoThrow(LogLevel::Info, [&] { return describe(L" terminated"); });
            } else {
                logNoThrow(LogLevel::Warning,
                           [&] { return describe(L" terminated, but did not finish within the stop timeout"); });
            }
        } else {
            // It keeps running: never leave it suspended.
            detail::resumeThreads(suspendedThreads_);
            logNoThrow(LogLevel::Error,
                       [&] { return describe(L" could not be terminated: ") + detail::describeWin32Error(error); });
        }
    } else {
        // Never leave a process that we do not terminate in a suspended state.
        detail::resumeThreads(suspendedThreads_);
        logNoThrow(LogLevel::Info, [&] { return describe(L" left running"); });
    }
}

// ----- watchdog --------------------------------------------------------------

void Process::Impl::watchdogMain() noexcept {
    for (;;) {
        try {
            if (!watchdogIteration()) {
                return;
            }
        } catch (const std::exception& error) {
            logNoThrow(LogLevel::Error,
                       [&] { return L"watchdog error: " + widen(error.what()) + L"; retrying in 1 s"; });
            ::WaitForSingleObject(wakeEvent_.get(), 1000);
        } catch (...) {
            logNoThrow(LogLevel::Error,
                       [] { return std::wstring(L"watchdog error (unknown exception); retrying in 1 s"); });
            ::WaitForSingleObject(wakeEvent_.get(), 1000);
        }
    }
}

bool Process::Impl::watchdogIteration() {
    dispatchEvents();

    WaitPlan plan;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (shuttingDown_) {
            return false;
        }
        if (!pendingEvents_.empty()) {
            return true;  // deliver events queued meanwhile before waiting
        }
        plan = planWaitLocked();
    }

    DWORD result;
    if (plan.process) {
        const HANDLE handles[2] = {wakeEvent_.get(), plan.process.get()};
        result = ::WaitForMultipleObjects(2, handles, FALSE, INFINITE);
    } else {
        result = ::WaitForSingleObject(wakeEvent_.get(), plan.timeout);
    }

    if (result == WAIT_OBJECT_0) {
        return true;  // woken: re-plan
    }
    if (result == WAIT_OBJECT_0 + 1) {
        handleExit(plan);
        return true;
    }
    if (result == WAIT_TIMEOUT) {
        if (plan.restartDue) {
            attemptRestart(plan.generation);
        }
        return true;
    }
    const DWORD error = ::GetLastError();
    throwWin32Error(error, "watchdog wait");
}

Process::Impl::WaitPlan Process::Impl::planWaitLocked() {
    WaitPlan plan;
    plan.generation = generation_;
    if ((status_ == ProcessStatus::Running || status_ == ProcessStatus::Suspended) && child_.process) {
        // A private duplicate: control operations may close child_.process at any time.
        plan.process = duplicate(child_.process.get(), kObserveAccess);
    } else if (status_ == ProcessStatus::Restarting) {
        plan.restartDue = true;
        const Clock::time_point now = Clock::now();
        plan.timeout = now >= nextRestartAt_ ? 0 : toTimeoutMs(std::chrono::ceil<milliseconds>(nextRestartAt_ - now));
    }
    return plan;
}

void Process::Impl::dispatchEvents() {
    for (;;) {
        ProcessEvent event;
        EventCallback callback;
        {
            std::lock_guard<std::mutex> lock(stateMutex_);
            if (shuttingDown_ || pendingEvents_.empty()) {
                return;
            }
            event = std::move(pendingEvents_.front());
            pendingEvents_.pop_front();
            callback = callbackForLocked(event.kind);
        }
        if (!callback) {
            continue;
        }
        try {
            callback(event);
        } catch (const std::exception& error) {
            logNoThrow(LogLevel::Error, [&] {
                return std::wstring(L"callback for ") + toString(event.kind) + L" threw: " + widen(error.what());
            });
        } catch (...) {
            logNoThrow(LogLevel::Error, [&] {
                return std::wstring(L"callback for ") + toString(event.kind) + L" threw an unknown exception";
            });
        }
    }
}

void Process::Impl::handleExit(const WaitPlan& plan) {
    DWORD exitCode = 0;
    const BOOL haveExitCode = ::GetExitCodeProcess(plan.process.get(), &exitCode);
    const DWORD exitCodeError = haveExitCode ? ERROR_SUCCESS : ::GetLastError();

    // Declared before the lock so that handles are closed and lines logged after it
    // is released.
    Child exited;
    std::vector<UniqueHandle> releasedThreads;
    LogBatch logs(*this);
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (shuttingDown_ || plan.generation != generation_) {
        return;  // a control operation already took over this process
    }
    if (!haveExitCode) {
        logs.add(LogLevel::Warning, L"could not read exit code: " + detail::describeWin32Error(exitCodeError));
        exitCode = static_cast<DWORD>(-1);
    }

    ExitInfo info;
    info.processId = child_.processId;
    info.exitCode = exitCode;
    info.kind = classifyExitCode(exitCode);
    info.requestedByStop = false;
    info.runTime = std::chrono::duration_cast<milliseconds>(Clock::now() - child_.since);
    lastExit_ = info;

    exited = std::move(child_);
    child_ = Child{};
    releasedThreads = std::move(suspendedThreads_);
    suspendedThreads_.clear();
    ++generation_;

    logs.add(info.kind == ExitKind::Success ? LogLevel::Info : LogLevel::Warning,
             L"process " + std::to_wstring(info.processId) + L" exited with code " + hex(exitCode) + L" (" +
                 toString(info.kind) + L") after " + std::to_wstring(info.runTime.count()) + L" ms");

    ProcessEvent event;
    event.kind = EventKind::Exited;
    event.processId = info.processId;
    event.exit = info;
    queueEventLocked(std::move(event));

    if (!exited.owned && !restartBorrowed_) {
        status_ = ProcessStatus::Stopped;
        logs.add(LogLevel::Info, L"not relaunching: attached process and AttachOptions::restartAfterExit is off");
        return;
    }
    if (!shouldRestart(policy_.mode, info.kind) || policy_.maxConsecutiveRestarts == 0) {
        status_ = ProcessStatus::Stopped;
        logs.add(LogLevel::Info, L"not restarting: restart policy does not apply to this exit");
        return;
    }
    if (info.runTime >= policy_.stableRunTime) {
        consecutiveRestarts_ = 0;
    }
    scheduleRestartLocked(logs);
}

void Process::Impl::scheduleRestartLocked(LogBatch& logs) {
    if (consecutiveRestarts_ >= policy_.maxConsecutiveRestarts) {
        status_ = ProcessStatus::Failed;
        logs.add(LogLevel::Error,
                 L"giving up after " + std::to_wstring(consecutiveRestarts_) + L" consecutive restart attempts");
        ProcessEvent event;
        event.kind = EventKind::GaveUp;
        event.restartAttempt = consecutiveRestarts_;
        queueEventLocked(std::move(event));
        return;
    }
    ++consecutiveRestarts_;
    const milliseconds delay = std::min(restartDelay(policy_, consecutiveRestarts_), kMaxRestartWait);
    nextRestartAt_ = Clock::now() + delay;
    status_ = ProcessStatus::Restarting;
    logs.add(LogLevel::Info, L"restart attempt " + std::to_wstring(consecutiveRestarts_) + L"/" +
                                 std::to_wstring(policy_.maxConsecutiveRestarts) + L" in " +
                                 std::to_wstring(delay.count()) + L" ms");
}

void Process::Impl::attemptRestart(std::uint64_t generation) {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    LaunchSpec spec;
    unsigned attempt = 0;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (shuttingDown_ || status_ != ProcessStatus::Restarting || generation != generation_) {
            return;  // stopped, restarted manually or shutting down meanwhile
        }
        if (Clock::now() < nextRestartAt_) {
            return;  // woke slightly early; the next plan waits for the remainder
        }
        spec = spec_;
        attempt = consecutiveRestarts_;
    }

    // Only the launch itself is inside the try block: once a child exists it is
    // stored in child_ immediately, so a later failure cannot orphan it.
    Child child;
    try {
        child = launchChild(spec);
    } catch (const Win32Error& error) {
        std::lock_guard<std::mutex> lock(stateMutex_);
        logs.add(LogLevel::Error, L"restart attempt " + std::to_wstring(attempt) + L" failed: " +
                                      detail::describeWin32Error(error.win32Error()));
        ProcessEvent event;
        event.kind = EventKind::RestartFailed;
        event.errorCode = error.win32Error();
        event.restartAttempt = attempt;
        queueEventLocked(std::move(event));
        scheduleRestartLocked(logs);
        return;
    } catch (const std::exception& error) {
        // Invalid spec or out of memory: retrying cannot help.
        std::lock_guard<std::mutex> lock(stateMutex_);
        logs.add(LogLevel::Error, L"restart attempt " + std::to_wstring(attempt) + L" failed: " + widen(error.what()));
        status_ = ProcessStatus::Failed;
        ProcessEvent event;
        event.kind = EventKind::GaveUp;
        event.restartAttempt = attempt;
        queueEventLocked(std::move(event));
        return;
    }

    std::lock_guard<std::mutex> lock(stateMutex_);
    const DWORD processId = child.processId;
    child_ = std::move(child);
    status_ = ProcessStatus::Running;
    ++generation_;
    ++totalRestarts_;
    logs.add(LogLevel::Info,
             L"restart attempt " + std::to_wstring(attempt) + L": launched process " + std::to_wstring(processId));
    ProcessEvent event;
    event.kind = EventKind::Started;
    event.processId = processId;
    event.restartAttempt = attempt;
    queueEventLocked(std::move(event));
}

// ----- control operations ----------------------------------------------------
//
// Each public operation declares its LogBatch before taking operationMutex_, so
// everything it logs is written after both locks are released.

bool Process::Impl::start() {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    return startLocked(logs);
}

bool Process::Impl::startLocked(LogBatch& logs) {
    LaunchSpec spec;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (status_ == ProcessStatus::Running || status_ == ProcessStatus::Suspended ||
            status_ == ProcessStatus::Restarting) {
            return false;
        }
        spec = spec_;
    }
    // State cannot change meanwhile: the watchdog only touches it for a running
    // process (there is none) or under operationMutex_ (held by the caller).
    Child child;
    try {
        child = launchChild(spec);
    } catch (const Win32Error& error) {
        logs.add(LogLevel::Error, L"start failed: " + detail::describeWin32Error(error.win32Error()));
        throw;
    } catch (const std::invalid_argument& error) {
        // Only possible for an attached process whose command line cannot be reused.
        logs.add(LogLevel::Error, L"start failed: " + widen(error.what()));
        throw;
    }
    std::lock_guard<std::mutex> lock(stateMutex_);
    const DWORD processId = child.processId;
    child_ = std::move(child);
    status_ = ProcessStatus::Running;
    ++generation_;
    consecutiveRestarts_ = 0;
    logs.add(LogLevel::Info,
             L"launched process " + std::to_wstring(processId) + L" (" + launchDescriptionLocked() + L")");
    ProcessEvent event;
    event.kind = EventKind::Started;
    event.processId = processId;
    queueEventLocked(std::move(event));
    return true;
}

bool Process::Impl::stop() {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    return stopLocked(logs);
}

bool Process::Impl::stopLocked(LogBatch& logs) {
    Child victim;
    std::vector<UniqueHandle> threads;
    ProcessStatus previous = ProcessStatus::Stopped;
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (status_ == ProcessStatus::Restarting) {
            status_ = ProcessStatus::Stopped;
            ++generation_;
            consecutiveRestarts_ = 0;
            logs.add(LogLevel::Info, L"pending restart cancelled by stop()");
            ProcessEvent event;
            event.kind = EventKind::Stopped;
            queueEventLocked(std::move(event));
            return true;
        }
        if (!child_.process) {
            return false;
        }
        if (!canControlLocked()) {
            throw ControlNotPermittedError("stop: the process was attached without AttachOptions::allowControl");
        }
        previous = status_;
        victim = std::move(child_);
        child_ = Child{};
        threads = std::move(suspendedThreads_);
        suspendedThreads_.clear();
        status_ = ProcessStatus::Stopped;
        ++generation_;  // the watchdog will ignore this process's exit
        consecutiveRestarts_ = 0;
    }
    wake();

    const bool terminated = ::TerminateProcess(victim.process.get(), kStopExitCode) != FALSE;
    if (!terminated) {
        const DWORD error = ::GetLastError();
        // TerminateProcess also fails (ERROR_ACCESS_DENIED) when the process has
        // already exited by itself; only a process that is still alive is an error.
        if (::WaitForSingleObject(victim.process.get(), 0) != WAIT_OBJECT_0) {
            {
                std::lock_guard<std::mutex> lock(stateMutex_);
                logs.add(LogLevel::Error, L"stop: TerminateProcess failed: " + detail::describeWin32Error(error));
                child_ = std::move(victim);
                suspendedThreads_ = std::move(threads);
                status_ = previous;
                ++generation_;
            }
            wake();
            throwWin32Error(error, "TerminateProcess");
        }
    }
    // TerminateProcess is asynchronous; wait so that callers observe a finished process.
    DWORD exitCode = kStopExitCode;
    if (::WaitForSingleObject(victim.process.get(), toTimeoutMs(stopTimeout_)) == WAIT_OBJECT_0) {
        if (!::GetExitCodeProcess(victim.process.get(), &exitCode)) {
            exitCode = kStopExitCode;
        }
    } else {
        // Only reachable after a successful TerminateProcess: the process is still
        // being torn down and will end with kStopExitCode. Do not report STILL_ACTIVE.
        logs.add(LogLevel::Warning, L"process " + std::to_wstring(victim.processId) +
                                        L" did not finish terminating within the stop timeout");
    }

    ExitInfo info;
    info.processId = victim.processId;
    info.exitCode = exitCode;
    info.kind = classifyExitCode(exitCode);
    info.requestedByStop = terminated;
    info.runTime = std::chrono::duration_cast<milliseconds>(Clock::now() - victim.since);

    std::lock_guard<std::mutex> lock(stateMutex_);
    lastExit_ = info;
    if (terminated) {
        logs.add(LogLevel::Info, L"process " + std::to_wstring(info.processId) + L" stopped by request");
    } else {
        logs.add(LogLevel::Info, L"process " + std::to_wstring(info.processId) + L" had already exited with code " +
                                     hex(exitCode) + L" when stop() was called");
    }
    ProcessEvent event;
    event.kind = EventKind::Stopped;
    event.processId = info.processId;
    event.exit = info;
    queueEventLocked(std::move(event));
    return true;
}

void Process::Impl::restart() {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (child_.process && !canControlLocked()) {
            throw ControlNotPermittedError("restart: the process was attached without AttachOptions::allowControl");
        }
    }
    stopLocked(logs);
    startLocked(logs);
}

bool Process::Impl::suspend() {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    DWORD processId = 0;
    std::uint64_t generation = 0;
    UniqueHandle keepAlive;  // keeps the process ID from being reused while we enumerate
    {
        std::lock_guard<std::mutex> lock(stateMutex_);
        if (status_ != ProcessStatus::Running || !child_.process) {
            return false;
        }
        if (!canControlLocked()) {
            throw ControlNotPermittedError("suspend: the process was attached without AttachOptions::allowControl");
        }
        processId = child_.processId;
        generation = generation_;
        keepAlive = duplicate(child_.process.get(), SYNCHRONIZE);
    }
    if (::WaitForSingleObject(keepAlive.get(), 0) == WAIT_OBJECT_0) {
        return false;  // already exited; the watchdog reports it
    }

    detail::SuspendedThreads suspended = detail::suspendProcessThreads(processId);
    if (suspended.threads.empty()) {
        return false;
    }

    std::lock_guard<std::mutex> lock(stateMutex_);
    if (generation != generation_ || status_ != ProcessStatus::Running) {
        detail::resumeThreads(suspended.threads);  // it exited meanwhile
        return false;
    }
    logs.add(LogLevel::Info, L"suspended process " + std::to_wstring(processId) + L" (" +
                                 std::to_wstring(suspended.threads.size()) + L" threads)");
    if (!suspended.complete) {
        logs.add(LogLevel::Warning, L"process " + std::to_wstring(processId) +
                                        L" kept creating threads during suspension; some may still be running");
    }
    suspendedThreads_ = std::move(suspended.threads);
    status_ = ProcessStatus::Suspended;
    ProcessEvent event;
    event.kind = EventKind::Suspended;
    event.processId = processId;
    queueEventLocked(std::move(event));
    return true;
}

bool Process::Impl::resume() {
    LogBatch logs(*this);
    std::lock_guard<std::mutex> operation(operationMutex_);
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (status_ != ProcessStatus::Suspended) {
        return false;
    }
    // Resumed under stateMutex_ so that the Resumed event is queued before any exit
    // the watchdog can observe afterwards. ResumeThread does not block.
    detail::resumeThreads(suspendedThreads_);
    status_ = ProcessStatus::Running;
    logs.add(LogLevel::Info, L"resumed process " + std::to_wstring(child_.processId));
    ProcessEvent event;
    event.kind = EventKind::Resumed;
    event.processId = child_.processId;
    queueEventLocked(std::move(event));
    return true;
}

// ----- queries -----------------------------------------------------------------

ProcessStatus Process::Impl::status() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return status_;
}

std::optional<DWORD> Process::Impl::processId() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!child_.process) {
        return std::nullopt;
    }
    return child_.processId;
}

std::optional<DWORD> Process::Impl::primaryThreadId() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!child_.thread) {
        return std::nullopt;
    }
    return child_.threadId;
}

UniqueHandle Process::Impl::duplicateProcessHandle(DWORD desiredAccess) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!child_.process) {
        return {};
    }
    if (!canControlLocked() && (desiredAccess & ~kObserveAccess) != 0) {
        throw ControlNotPermittedError(
            "duplicateProcessHandle: an observe-only Process hands out only SYNCHRONIZE and "
            "PROCESS_QUERY_LIMITED_INFORMATION");
    }
    return duplicate(child_.process.get(), desiredAccess);
}

UniqueHandle Process::Impl::duplicatePrimaryThreadHandle(DWORD desiredAccess) const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    if (!child_.thread) {
        return {};
    }
    return duplicate(child_.thread.get(), desiredAccess);
}

std::wstring Process::Impl::commandLine() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return spec_.commandLine;
}

std::optional<ExitInfo> Process::Impl::lastExit() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return lastExit_;
}

unsigned Process::Impl::restartCount() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return totalRestarts_;
}

bool Process::Impl::ownsProcess() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return child_.process && child_.owned;
}

bool Process::Impl::canControl() const {
    std::lock_guard<std::mutex> lock(stateMutex_);
    return child_.process && canControlLocked();
}

void Process::Impl::setCallbacks(ProcessCallbacks callbacks) {
    std::lock_guard<std::mutex> lock(stateMutex_);
    callbacks_ = std::move(callbacks);
}

// ----- helpers -------------------------------------------------------------------

void Process::Impl::queueEventLocked(ProcessEvent event) {
    if (shuttingDown_) {
        return;
    }
    pendingEvents_.push_back(std::move(event));
    wake();
}

void Process::Impl::wake() const noexcept {
    ::SetEvent(wakeEvent_.get());
}

EventCallback Process::Impl::callbackForLocked(EventKind kind) const {
    switch (kind) {
    case EventKind::Started:
        return callbacks_.onStart;
    case EventKind::Exited:
        return callbacks_.onExit;
    case EventKind::Stopped:
        return callbacks_.onStop;
    case EventKind::Suspended:
        return callbacks_.onSuspend;
    case EventKind::Resumed:
        return callbacks_.onResume;
    case EventKind::RestartFailed:
        return callbacks_.onRestartFailed;
    case EventKind::GaveUp:
        return callbacks_.onGiveUp;
    }
    return {};
}

std::wstring Process::Impl::launchDescriptionLocked() const {
    return logCommandLine_ ? spec_.commandLine : executableOf(spec_);
}

void Process::Impl::log(LogLevel level, const std::wstring& message) const noexcept {
    if (!logger_) {
        return;
    }
    try {
        logger_->write(level, name_, message);
    } catch (...) {
        // Logger failures must never break process management.
    }
}

// ---------------------------------------------------------------------------
// Process (public wrapper)
// ---------------------------------------------------------------------------

// The watchdog is started only after impl_ is assigned: a callback may call back into
// this object as soon as the first event is dispatched.
Process::Process(LaunchSpec spec, ProcessOptions options)
    : impl_(std::make_unique<Impl>(std::move(spec), std::move(options))) {
    impl_->startWatchdog();
}

Process::Process(const std::wstring& executable, const std::vector<std::wstring>& arguments, ProcessOptions options)
    : Process(LaunchSpec::fromArguments(executable, arguments), std::move(options)) {}

Process::Process(AttachTo target, ProcessOptions options, AttachOptions attachOptions)
    : impl_(std::make_unique<Impl>(target, std::move(options), std::move(attachOptions))) {
    impl_->startWatchdog();
}

Process::~Process() = default;
Process::Process(Process&&) noexcept = default;
Process& Process::operator=(Process&&) noexcept = default;

Process::Impl& Process::impl() const {
    if (!impl_) {
        throw std::logic_error("process_manager::Process: the object has been moved from");
    }
    return *impl_;
}

bool Process::start() {
    return impl().start();
}
bool Process::stop() {
    return impl().stop();
}
void Process::restart() {
    impl().restart();
}
bool Process::suspend() {
    return impl().suspend();
}
bool Process::resume() {
    return impl().resume();
}
ProcessStatus Process::status() const {
    return impl().status();
}
std::optional<DWORD> Process::processId() const {
    return impl().processId();
}
std::optional<DWORD> Process::primaryThreadId() const {
    return impl().primaryThreadId();
}
UniqueHandle Process::duplicateProcessHandle(DWORD desiredAccess) const {
    return impl().duplicateProcessHandle(desiredAccess);
}
UniqueHandle Process::duplicatePrimaryThreadHandle(DWORD desiredAccess) const {
    return impl().duplicatePrimaryThreadHandle(desiredAccess);
}
std::wstring Process::commandLine() const {
    return impl().commandLine();
}
std::optional<ExitInfo> Process::lastExit() const {
    return impl().lastExit();
}
unsigned Process::restartCount() const {
    return impl().restartCount();
}
bool Process::ownsProcess() const {
    return impl().ownsProcess();
}
bool Process::canControl() const {
    return impl().canControl();
}
void Process::setCallbacks(ProcessCallbacks callbacks) {
    impl().setCallbacks(std::move(callbacks));
}

}  // namespace process_manager
