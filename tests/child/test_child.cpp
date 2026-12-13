// Child program controlled by the integration tests. It never touches anything but
// its own process, the named events it is given and the file passed to --write-args.
//
// Options (processed in this order):
//   --write-args PATH     write argv[1..] as UTF-8, each followed by a NUL byte
//   --threads N           start N extra threads that block until the process ends
//   --ready-event NAME    signal the named event once the above is done
//   --hold-event NAME     wait until the named event is signalled (safety limit 120 s)
//   --crash               raise an unhandled access violation
//   --exit-code N         exit code to return (default 0)

#include <windows.h>
#include <shellapi.h>

#include <cstdlib>
#include <string>
#include <vector>

namespace {

constexpr DWORD kHoldSafetyLimitMs = 120000;
constexpr int kUsageError = 90;
constexpr int kHoldTimedOut = 91;

DWORD WINAPI blockForever(LPVOID) {
    ::Sleep(INFINITE);
    return 0;
}

LONG WINAPI terminateWithExceptionCode(EXCEPTION_POINTERS* info) {
    // Terminate the way Windows does for an unhandled exception (exit code = exception
    // code), but without Windows Error Reporting or a JIT debugger prompt that could
    // block an unattended test run.
    ::TerminateProcess(::GetCurrentProcess(), info->ExceptionRecord->ExceptionCode);
    return EXCEPTION_EXECUTE_HANDLER;
}

bool writeArguments(const std::wstring& path, const std::vector<std::wstring>& arguments) {
    std::string bytes;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        const std::wstring& argument = arguments[i];
        if (!argument.empty()) {
            const int size = ::WideCharToMultiByte(CP_UTF8, 0, argument.data(), static_cast<int>(argument.size()),
                                                   nullptr, 0, nullptr, nullptr);
            std::string utf8(static_cast<std::size_t>(size), '\0');
            ::WideCharToMultiByte(CP_UTF8, 0, argument.data(), static_cast<int>(argument.size()), utf8.data(), size,
                                  nullptr, nullptr);
            bytes += utf8;
        }
        bytes.push_back('\0');
    }
    HANDLE file = ::CreateFileW(path.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr);
    if (file == INVALID_HANDLE_VALUE) {
        return false;
    }
    DWORD written = 0;
    const BOOL ok = ::WriteFile(file, bytes.data(), static_cast<DWORD>(bytes.size()), &written, nullptr);
    ::CloseHandle(file);
    return ok && written == bytes.size();
}

HANDLE openEvent(const std::wstring& name) {
    return ::OpenEventW(SYNCHRONIZE | EVENT_MODIFY_STATE, FALSE, name.c_str());
}

}  // namespace

int main() {
    ::SetErrorMode(SEM_FAILCRITICALERRORS | SEM_NOGPFAULTERRORBOX | SEM_NOOPENFILEERRORBOX);

    int argc = 0;
    LPWSTR* argv = ::CommandLineToArgvW(::GetCommandLineW(), &argc);
    if (argv == nullptr) {
        return kUsageError;
    }
    std::vector<std::wstring> arguments(argv, argv + argc);
    ::LocalFree(argv);

    std::wstring writeArgsPath, readyEvent, holdEvent;
    int threads = 0;
    bool crash = false;
    int exitCode = 0;
    for (std::size_t i = 1; i < arguments.size(); ++i) {
        const std::wstring& option = arguments[i];
        const bool hasValue = i + 1 < arguments.size();
        if (option == L"--write-args" && hasValue) {
            writeArgsPath = arguments[++i];
        } else if (option == L"--threads" && hasValue) {
            threads = std::wcstol(arguments[++i].c_str(), nullptr, 10);
        } else if (option == L"--ready-event" && hasValue) {
            readyEvent = arguments[++i];
        } else if (option == L"--hold-event" && hasValue) {
            holdEvent = arguments[++i];
        } else if (option == L"--crash") {
            crash = true;
        } else if (option == L"--exit-code" && hasValue) {
            exitCode = static_cast<int>(std::wcstoul(arguments[++i].c_str(), nullptr, 0));
        }
        // Unknown arguments are ignored: tests pass arbitrary payload arguments.
    }

    if (!writeArgsPath.empty() && !writeArguments(writeArgsPath, arguments)) {
        return kUsageError;
    }
    for (int i = 0; i < threads; ++i) {
        HANDLE thread = ::CreateThread(nullptr, 0, blockForever, nullptr, 0, nullptr);
        if (thread == nullptr) {
            return kUsageError;
        }
        ::CloseHandle(thread);
    }
    if (!readyEvent.empty()) {
        HANDLE event = openEvent(readyEvent);
        if (event == nullptr || !::SetEvent(event)) {
            return kUsageError;
        }
        ::CloseHandle(event);
    }
    if (!holdEvent.empty()) {
        HANDLE event = openEvent(holdEvent);
        if (event == nullptr) {
            return kUsageError;
        }
        const DWORD result = ::WaitForSingleObject(event, kHoldSafetyLimitMs);
        ::CloseHandle(event);
        if (result != WAIT_OBJECT_0) {
            return kHoldTimedOut;
        }
    }
    if (crash) {
        ::SetUnhandledExceptionFilter(terminateWithExceptionCode);
        ::RaiseException(EXCEPTION_ACCESS_VIOLATION, EXCEPTION_NONCONTINUABLE, 0, nullptr);
    }
    // ExitProcess ends the blocked helper threads as well.
    ::ExitProcess(static_cast<UINT>(exitCode));
}
