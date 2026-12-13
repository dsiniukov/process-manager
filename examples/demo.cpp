// process_manager_demo: a short, non-interactive tour of the library.
//
// The demo supervises copies of itself started in "--worker" mode, so it does not
// depend on, or touch, any other program on the machine. It finishes in a few seconds.
//
//   process_manager_demo [--log PATH]
//
// The log is appended to PATH (default: process_manager_demo.log in the current
// directory).

#include "process_manager/encoding.h"
#include "process_manager/process.h"

#include <windows.h>
#include <shellapi.h>

#include <chrono>
#include <condition_variable>
#include <cstdio>
#include <cwchar>
#include <filesystem>
#include <map>
#include <mutex>
#include <string>
#include <vector>

using namespace process_manager;
using namespace std::chrono_literals;

namespace {

std::vector<std::wstring> commandLineArguments() {
    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return {};
    }
    std::vector<std::wstring> arguments(argv, argv + argc);
    ::LocalFree(argv);
    return arguments;
}

std::wstring ownExecutablePath() {
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        const DWORD length = ::GetModuleFileNameW(nullptr, path.data(), static_cast<DWORD>(path.size()));
        if (length == 0) {
            throwLastError("GetModuleFileNameW");
        }
        if (length < path.size()) {
            path.resize(length);
            return path;
        }
        path.resize(path.size() * 2);
    }
}

/// Worker mode: sleep, then exit with the requested code.
int runWorker(const std::vector<std::wstring>& arguments) {
    DWORD lifetimeMs = 1000;
    int exitCode = 0;
    for (std::size_t i = 2; i + 1 < arguments.size(); i += 2) {
        if (arguments[i] == L"--lifetime-ms") {
            lifetimeMs = static_cast<DWORD>(std::wcstoul(arguments[i + 1].c_str(), nullptr, 10));
        } else if (arguments[i] == L"--exit-code") {
            exitCode = static_cast<int>(std::wcstol(arguments[i + 1].c_str(), nullptr, 10));
        }
    }
    ::Sleep(lifetimeMs);
    return exitCode;
}

std::mutex outputMutex;

void print(const std::string& line) {
    std::lock_guard<std::mutex> lock(outputMutex);
    std::printf("%s\n", line.c_str());
    std::fflush(stdout);
}

std::string utf8(const std::wstring& text) {
    return wideToUtf8Lossy(text);
}

/// Prints every event and lets the demo wait until an event has been delivered,
/// so that the output appears in a readable order.
class EventPrinter {
public:
    explicit EventPrinter(std::string label) : label_(std::move(label)) {}

    ProcessCallbacks callbacks() {
        const auto handler = [this](const ProcessEvent& event) { onEvent(event); };
        ProcessCallbacks callbacks;
        callbacks.onStart = handler;
        callbacks.onExit = handler;
        callbacks.onStop = handler;
        callbacks.onSuspend = handler;
        callbacks.onResume = handler;
        callbacks.onRestartFailed = handler;
        callbacks.onGiveUp = handler;
        return callbacks;
    }

    bool waitFor(EventKind kind, int count = 1, std::chrono::milliseconds timeout = 15s) {
        std::unique_lock<std::mutex> lock(mutex_);
        return changed_.wait_for(lock, timeout, [&] { return counts_[kind] >= count; });
    }

private:
    void onEvent(const ProcessEvent& event) {
        std::string line = "  [" + label_ + "] " + utf8(toString(event.kind));
        if (event.processId != 0) {
            line += " pid " + std::to_string(event.processId);
        }
        if (event.exit) {
            char code[16];
            std::snprintf(code, sizeof(code), "0x%08lX", static_cast<unsigned long>(event.exit->exitCode));
            line += std::string(" exit code ") + code +
                    (event.exit->requestedByStop ? std::string(" (terminated by stop)")
                                                 : " (" + utf8(toString(event.exit->kind)) + ")");
        }
        if (event.restartAttempt != 0) {
            line += " restart attempt " + std::to_string(event.restartAttempt);
        }
        if (event.errorCode != 0) {
            line += " Win32 error " + std::to_string(event.errorCode);
        }
        print(line);
        std::lock_guard<std::mutex> lock(mutex_);
        ++counts_[event.kind];
        changed_.notify_all();
    }

    std::string label_;
    std::mutex mutex_;
    std::condition_variable changed_;
    std::map<EventKind, int> counts_;
};

std::vector<std::wstring> workerArguments(int lifetimeMs, int exitCode) {
    return {L"--worker", L"--lifetime-ms", std::to_wstring(lifetimeMs), L"--exit-code", std::to_wstring(exitCode)};
}

int runDemo(const std::vector<std::wstring>& arguments) {
    std::wstring logPath = L"process_manager_demo.log";
    for (std::size_t i = 1; i + 1 < arguments.size(); ++i) {
        if (arguments[i] == L"--log") {
            logPath = arguments[i + 1];
        }
    }
    auto logger = std::make_shared<FileLogger>(logPath);
    const std::wstring self = ownExecutablePath();

    print("process_manager demo (log file: " + utf8(std::filesystem::absolute(logPath).wstring()) + ")");

    // 1) Automatic restarts with backoff and a retry limit.
    print("");
    print("1) A worker that exits with code 3 after 300 ms; restart on failure, at most 2 attempts");
    {
        EventPrinter events("flaky");
        ProcessOptions options;
        options.name = L"flaky";
        options.logger = logger;
        options.callbacks = events.callbacks();
        options.restart.mode = RestartMode::OnFailure;
        options.restart.maxConsecutiveRestarts = 2;
        options.restart.initialDelay = 200ms;
        options.restart.maxDelay = 1s;
        Process flaky(self, workerArguments(300, 3), options);
        if (!events.waitFor(EventKind::GaveUp)) {
            print("  timed out waiting for the restart limit");
            return 1;
        }
        print("  status: " + utf8(toString(flaky.status())) +
              ", automatic restarts: " + std::to_string(flaky.restartCount()));
    }

    // 2) Explicit control of a long-running, owned process.
    print("");
    print("2) A long-running worker controlled through the API");
    EventPrinter workerEvents("worker");
    ProcessOptions workerOptions;
    workerOptions.name = L"worker";
    workerOptions.logger = logger;
    workerOptions.callbacks = workerEvents.callbacks();
    Process worker(self, workerArguments(60000, 0), workerOptions);
    workerEvents.waitFor(EventKind::Started);

    // Callbacks arrive asynchronously on the watchdog thread; waiting for each event
    // before printing the return value keeps the output in a fixed order.
    const auto report = [](const char* call, bool result) {
        print(std::string("  ") + call + " returned " + (result ? "true" : "false"));
    };
    bool result = worker.suspend();
    workerEvents.waitFor(EventKind::Suspended);
    report("suspend()", result);
    result = worker.resume();
    workerEvents.waitFor(EventKind::Resumed);
    report("resume()", result);
    result = worker.stop();
    workerEvents.waitFor(EventKind::Stopped);
    report("stop()", result);
    report("stop() again", worker.stop());
    result = worker.start();
    workerEvents.waitFor(EventKind::Started, 2);
    report("start()", result);

    // 3) Attaching is observe-only unless control is explicitly allowed.
    print("");
    print("3) Attaching to the running worker without control rights");
    {
        EventPrinter observerEvents("observer");
        ProcessOptions observerOptions;
        observerOptions.name = L"observer";
        observerOptions.logger = logger;
        observerOptions.callbacks = observerEvents.callbacks();
        Process observer(AttachTo{*worker.processId()}, observerOptions);
        print("  observed command line: " + utf8(observer.commandLine()));
        try {
            observer.stop();
            print("  unexpected: stop() succeeded");
            return 1;
        } catch (const ControlNotPermittedError& error) {
            print(std::string("  stop() refused: ") + error.what());
        }
    }
    print("  observer destroyed; worker still " + utf8(toString(worker.status())));

    print("");
    print("Destroying the worker terminates it, because this demo launched it.");
    return 0;
}

}  // namespace

int main() {
    const std::vector<std::wstring> arguments = commandLineArguments();
    if (arguments.size() > 1 && arguments[1] == L"--worker") {
        return runWorker(arguments);
    }
    try {
        return runDemo(arguments);
    } catch (const std::exception& error) {
        std::fprintf(stderr, "error: %s\n", error.what());
        return 1;
    }
}
