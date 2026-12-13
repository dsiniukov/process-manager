// Helpers for the integration tests. Everything here acts only on resources the test
// creates itself: its own child processes, named events and temporary directories.
#pragma once

#include "test_framework.h"

#include "process_manager/logger.h"
#include "process_manager/process.h"

#include <windows.h>
#include <shellapi.h>
#include <tlhelp32.h>

#include <atomic>
#include <chrono>
#include <condition_variable>
#include <filesystem>
#include <mutex>
#include <optional>
#include <stdexcept>
#include <string>
#include <system_error>
#include <thread>
#include <utility>
#include <vector>

namespace pmtest {

using process_manager::EventKind;
using process_manager::ProcessEvent;
using process_manager::UniqueHandle;
using namespace std::chrono_literals;

/// Upper bound for any single wait in the integration tests. Generous because CI
/// machines can be slow; tests normally finish far below it.
constexpr std::chrono::milliseconds kWait{20000};

inline DWORD toMs(std::chrono::milliseconds timeout) {
    return static_cast<DWORD>(timeout.count());
}

inline std::wstring uniqueSuffix() {
    static std::atomic<unsigned> counter{0};
    return std::to_wstring(::GetCurrentProcessId()) + L"-" + std::to_wstring(++counter) + L"-" +
           std::to_wstring(::GetTickCount64());
}

/// Path of pm_test_child.exe, passed as "--child PATH" (read as UTF-16).
inline const std::wstring& childExecutable() {
    static const std::wstring path = [] {
        int argc = 0;
        LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
        std::wstring result;
        for (int i = 1; argv != nullptr && i + 1 < argc; ++i) {
            if (std::wstring(argv[i]) == L"--child") {
                result = argv[i + 1];
            }
        }
        ::LocalFree(argv);
        return result;
    }();
    if (path.empty()) {
        PM_FAIL("missing --child <path to pm_test_child.exe>");
    }
    return path;
}

inline process_manager::LaunchSpec childSpec(const std::vector<std::wstring>& arguments) {
    return process_manager::LaunchSpec::fromArguments(childExecutable(), arguments);
}

inline process_manager::RestartPolicy policy(process_manager::RestartMode mode, unsigned maxRestarts = 3,
                                             std::chrono::milliseconds delay = 0ms) {
    process_manager::RestartPolicy result;
    result.mode = mode;
    result.maxConsecutiveRestarts = maxRestarts;
    result.initialDelay = delay;
    result.maxDelay = delay * 4;
    result.stableRunTime = std::chrono::hours(1);  // never reset the counter in tests
    return result;
}

/// Auto-reset named event: one signal releases exactly one waiter, even if the
/// waiter starts waiting later.
class NamedEvent {
public:
    NamedEvent() : name_(L"Local\\pm-test-" + uniqueSuffix()) {
        handle_.reset(::CreateEventW(nullptr, FALSE, FALSE, name_.c_str()));
        if (!handle_) {
            PM_FAIL("CreateEventW failed");
        }
    }
    const std::wstring& name() const { return name_; }
    void signal() const { ::SetEvent(handle_.get()); }
    bool wait(std::chrono::milliseconds timeout = kWait) const {
        return ::WaitForSingleObject(handle_.get(), toMs(timeout)) == WAIT_OBJECT_0;
    }

private:
    std::wstring name_;
    UniqueHandle handle_;
};

/// Temporary directory removed (best effort) on destruction.
class TempDir {
public:
    explicit TempDir(const std::wstring& label = L"pm-test") {
        wchar_t buffer[MAX_PATH + 1];
        if (::GetTempPathW(MAX_PATH + 1, buffer) == 0) {
            PM_FAIL("GetTempPathW failed");
        }
        path_ = std::filesystem::path(buffer) / (label + L" " + uniqueSuffix());
        std::filesystem::create_directories(path_);
    }
    ~TempDir() {
        std::error_code ignored;
        std::filesystem::remove_all(path_, ignored);
    }
    TempDir(const TempDir&) = delete;
    TempDir& operator=(const TempDir&) = delete;
    const std::filesystem::path& path() const { return path_; }

private:
    std::filesystem::path path_;
};

/// Terminates a test-owned process on scope exit, so that a failed check cannot leak it.
class TerminateOnExit {
public:
    explicit TerminateOnExit(UniqueHandle process) : process_(std::move(process)) {}
    ~TerminateOnExit() {
        if (process_) {
            ::TerminateProcess(process_.get(), 1);
            ::WaitForSingleObject(process_.get(), toMs(kWait));
        }
    }
    HANDLE get() const { return process_.get(); }

private:
    UniqueHandle process_;
};

inline bool hasExited(HANDLE process, std::chrono::milliseconds timeout = kWait) {
    return ::WaitForSingleObject(process, toMs(timeout)) == WAIT_OBJECT_0;
}

inline bool isAlive(HANDLE process) {
    return ::WaitForSingleObject(process, 0) == WAIT_TIMEOUT;
}

/// Records events delivered to callbacks and lets the test wait for them.
class EventRecorder {
public:
    process_manager::ProcessCallbacks callbacks() {
        const auto record = [this](const ProcessEvent& event) { add(event); };
        process_manager::ProcessCallbacks result;
        result.onStart = record;
        result.onExit = record;
        result.onStop = record;
        result.onSuspend = record;
        result.onResume = record;
        result.onRestartFailed = record;
        result.onGiveUp = record;
        return result;
    }

    void add(const ProcessEvent& event) {
        std::lock_guard<std::mutex> lock(mutex_);
        events_.push_back(event);
        threads_.push_back(std::this_thread::get_id());
        times_.push_back(std::chrono::steady_clock::now());
        changed_.notify_all();
    }

    /// Waits until at least `count` events of `kind` were recorded.
    bool waitFor(EventKind kind, std::size_t count = 1, std::chrono::milliseconds timeout = kWait) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return countLocked(kind) >= count; });
    }

    std::size_t count(EventKind kind) const {
        std::lock_guard<std::mutex> lock(mutex_);
        return countLocked(kind);
    }

    std::vector<EventKind> kinds() const {
        std::lock_guard<std::mutex> lock(mutex_);
        std::vector<EventKind> result;
        for (const ProcessEvent& event : events_) {
            result.push_back(event.kind);
        }
        return result;
    }

    std::optional<ProcessEvent> last(EventKind kind) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (auto it = events_.rbegin(); it != events_.rend(); ++it) {
            if (it->kind == kind) {
                return *it;
            }
        }
        return std::nullopt;
    }

    /// Time at which the n-th (0-based) event of `kind` was recorded.
    std::chrono::steady_clock::time_point timeOf(EventKind kind, std::size_t n) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (std::size_t i = 0; i < events_.size(); ++i) {
            if (events_[i].kind == kind && n-- == 0) {
                return times_[i];
            }
        }
        PM_FAIL("event not recorded");
    }

    std::vector<std::thread::id> threads() const {
        std::lock_guard<std::mutex> lock(mutex_);
        return threads_;
    }

private:
    std::size_t countLocked(EventKind kind) const {
        std::size_t n = 0;
        for (const ProcessEvent& event : events_) {
            n += event.kind == kind ? 1 : 0;
        }
        return n;
    }

    mutable std::mutex mutex_;
    std::condition_variable changed_;
    std::vector<ProcessEvent> events_;
    std::vector<std::thread::id> threads_;
    std::vector<std::chrono::steady_clock::time_point> times_;
};

/// Logger that keeps messages in memory.
class MemoryLogger final : public process_manager::Logger {
public:
    void write(process_manager::LogLevel level, std::wstring_view, std::wstring_view message) override {
        std::lock_guard<std::mutex> lock(mutex_);
        lines_.emplace_back(level, std::wstring(message));
    }
    bool contains(std::wstring_view needle) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& line : lines_) {
            if (line.second.find(needle) != std::wstring::npos) {
                return true;
            }
        }
        return false;
    }
    bool contains(process_manager::LogLevel level, std::wstring_view needle) const {
        std::lock_guard<std::mutex> lock(mutex_);
        for (const auto& line : lines_) {
            if (line.first == level && line.second.find(needle) != std::wstring::npos) {
                return true;
            }
        }
        return false;
    }

private:
    mutable std::mutex mutex_;
    std::vector<std::pair<process_manager::LogLevel, std::wstring>> lines_;
};

/// Logger whose every write fails.
class ThrowingLogger final : public process_manager::Logger {
public:
    void write(process_manager::LogLevel, std::wstring_view, std::wstring_view) override {
        throw std::runtime_error("logger failure");
    }
};

/// Probes the suspend count of every thread of `processId` (a test-owned process)
/// by suspending and immediately resuming it; returns the previous counts.
inline std::vector<DWORD> probeSuspendCounts(DWORD processId) {
    std::vector<DWORD> counts;
    UniqueHandle snapshot(::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
    if (!snapshot) {
        PM_FAIL("CreateToolhelp32Snapshot failed");
    }
    THREADENTRY32 entry{};
    entry.dwSize = sizeof(entry);
    for (BOOL more = ::Thread32First(snapshot.get(), &entry); more;
         entry.dwSize = sizeof(entry), more = ::Thread32Next(snapshot.get(), &entry)) {
        if (entry.th32OwnerProcessID != processId) {
            continue;
        }
        UniqueHandle thread(::OpenThread(THREAD_SUSPEND_RESUME, FALSE, entry.th32ThreadID));
        if (!thread) {
            continue;
        }
        const DWORD previous = ::SuspendThread(thread.get());
        if (previous == static_cast<DWORD>(-1)) {
            continue;
        }
        ::ResumeThread(thread.get());
        counts.push_back(previous);
    }
    return counts;
}

}  // namespace pmtest
