#include "win32_support.h"

#include "process_manager/errors.h"

#include <tlhelp32.h>

#include <algorithm>
#include <cstdint>
#include <cstring>

namespace process_manager::detail {
namespace {

// Minimal declarations so that <winternl.h> is not needed.
using NtQueryInformationProcessFn = LONG(NTAPI*)(HANDLE, ULONG, PVOID, ULONG, PULONG);
using RtlNtStatusToDosErrorFn = ULONG(NTAPI*)(LONG);

struct CountedUnicodeString {
    USHORT Length;  // in bytes, without terminator
    USHORT MaximumLength;
    PWSTR Buffer;
};

constexpr ULONG kProcessCommandLineInformation = 60;
constexpr LONG kStatusBufferOverflow = static_cast<LONG>(0x80000005UL);
constexpr LONG kStatusInfoLengthMismatch = static_cast<LONG>(0xC0000004UL);
constexpr LONG kStatusBufferTooSmall = static_cast<LONG>(0xC0000023UL);
constexpr ULONG kMaxCommandLineBuffer = 1024 * 1024;

template <typename Function>
Function asFunction(FARPROC proc) noexcept {
    // Going through void(*)() avoids function-cast warnings on some compilers.
    return reinterpret_cast<Function>(reinterpret_cast<void (*)()>(proc));
}

HMODULE ntdll() {
    HMODULE module = ::GetModuleHandleW(L"ntdll.dll");
    if (module == nullptr) {
        throwLastError("GetModuleHandleW(ntdll.dll)");
    }
    return module;
}

DWORD ntStatusToWin32(LONG status) {
    FARPROC proc = ::GetProcAddress(ntdll(), "RtlNtStatusToDosError");
    if (proc == nullptr) {
        return ERROR_INTERNAL_ERROR;
    }
    return asFunction<RtlNtStatusToDosErrorFn>(proc)(status);
}

struct LocalFreeGuard {
    HLOCAL memory;
    ~LocalFreeGuard() {
        if (memory != nullptr) {
            ::LocalFree(memory);
        }
    }
};

}  // namespace

std::wstring describeWin32Error(DWORD error) {
    wchar_t* buffer = nullptr;
    const DWORD length =
        ::FormatMessageW(FORMAT_MESSAGE_ALLOCATE_BUFFER | FORMAT_MESSAGE_FROM_SYSTEM | FORMAT_MESSAGE_IGNORE_INSERTS,
                         nullptr, error, 0, reinterpret_cast<LPWSTR>(&buffer), 0, nullptr);
    LocalFreeGuard guard{buffer};

    std::wstring text = L"Win32 error " + std::to_wstring(error);
    if (length != 0 && buffer != nullptr) {
        std::wstring message(buffer, length);
        while (!message.empty() && (message.back() == L'\r' || message.back() == L'\n' || message.back() == L' ' ||
                                    message.back() == L'.')) {
            message.pop_back();
        }
        text += L" (" + message + L")";
    }
    return text;
}

std::wstring queryImagePath(HANDLE process) {
    constexpr std::size_t kMaxPath = 32768;
    std::wstring path(MAX_PATH, L'\0');
    for (;;) {
        DWORD size = static_cast<DWORD>(path.size());
        if (::QueryFullProcessImageNameW(process, 0, path.data(), &size)) {
            path.resize(size);
            return path;
        }
        const DWORD error = ::GetLastError();
        if (error != ERROR_INSUFFICIENT_BUFFER || path.size() >= kMaxPath) {
            throwWin32Error(error, "QueryFullProcessImageNameW");
        }
        path.resize(std::min(path.size() * 4, kMaxPath));
    }
}

std::wstring queryCommandLine(HANDLE process) {
    FARPROC proc = ::GetProcAddress(ntdll(), "NtQueryInformationProcess");
    if (proc == nullptr) {
        throwLastError("GetProcAddress(NtQueryInformationProcess)");
    }
    const auto query = asFunction<NtQueryInformationProcessFn>(proc);

    ULONG size = 2048;
    for (int attempt = 0; attempt < 4; ++attempt) {
        // operator new returns storage aligned for any fundamental type, which is
        // enough for the UNICODE_STRING header at the start of the buffer.
        std::vector<unsigned char> buffer(size);
        ULONG returned = 0;
        const LONG status = query(process, kProcessCommandLineInformation, buffer.data(), size, &returned);
        if (status == kStatusInfoLengthMismatch || status == kStatusBufferTooSmall || status == kStatusBufferOverflow) {
            size = (returned > size) ? returned : size * 2;
            if (size > kMaxCommandLineBuffer) {
                break;
            }
            continue;
        }
        if (status < 0) {
            throwWin32Error(ntStatusToWin32(status), "NtQueryInformationProcess(ProcessCommandLineInformation)");
        }

        CountedUnicodeString header{};
        std::memcpy(&header, buffer.data(), sizeof(header));
        if (header.Length == 0 || header.Buffer == nullptr) {
            return {};
        }
        // The string must lie inside our buffer; never trust the returned pointer blindly.
        const auto begin = reinterpret_cast<std::uintptr_t>(buffer.data());
        const auto end = begin + buffer.size();
        const auto text = reinterpret_cast<std::uintptr_t>(header.Buffer);
        if (text < begin || text > end || header.Length > end - text || header.Length % sizeof(wchar_t) != 0) {
            throwWin32Error(ERROR_INVALID_DATA, "NtQueryInformationProcess(ProcessCommandLineInformation)");
        }
        std::wstring commandLine(header.Length / sizeof(wchar_t), L'\0');
        std::memcpy(commandLine.data(), header.Buffer, header.Length);
        return commandLine;
    }
    throwWin32Error(ERROR_INSUFFICIENT_BUFFER, "NtQueryInformationProcess(ProcessCommandLineInformation)");
}

SuspendedThreads suspendProcessThreads(DWORD processId) {
    // Threads can start or exit while we enumerate, so repeat until a pass finds no
    // thread that is not suspended yet. A thread suspended by us cannot create new
    // threads, but other processes can still add threads to the target later (for
    // example with CreateRemoteThread); see docs/design.md.
    constexpr int kMaxPasses = 8;
    constexpr DWORD kThreadAccess = THREAD_SUSPEND_RESUME | THREAD_QUERY_LIMITED_INFORMATION | SYNCHRONIZE;
    SuspendedThreads result;
    // IDs of suspended threads cannot be reused while we hold their handles, so
    // skipping them by ID is safe. Other IDs are looked at again in every pass.
    std::vector<DWORD> suspendedIds;
    try {
        for (int pass = 0; pass < kMaxPasses; ++pass) {
            UniqueHandle snapshot(::CreateToolhelp32Snapshot(TH32CS_SNAPTHREAD, 0));
            if (!snapshot) {
                throwLastError("CreateToolhelp32Snapshot");
            }
            THREADENTRY32 entry{};
            entry.dwSize = sizeof(entry);
            bool suspendedAny = false;
            BOOL more = ::Thread32First(snapshot.get(), &entry);
            if (!more) {
                const DWORD error = ::GetLastError();
                if (error != ERROR_NO_MORE_FILES) {
                    throwWin32Error(error, "Thread32First");
                }
            }
            for (; more; entry.dwSize = sizeof(entry), more = ::Thread32Next(snapshot.get(), &entry)) {
                if (entry.th32OwnerProcessID != processId ||
                    std::find(suspendedIds.begin(), suspendedIds.end(), entry.th32ThreadID) != suspendedIds.end()) {
                    continue;
                }
                UniqueHandle thread(::OpenThread(kThreadAccess, FALSE, entry.th32ThreadID));
                if (!thread) {
                    const DWORD error = ::GetLastError();
                    if (error == ERROR_INVALID_PARAMETER) {
                        continue;  // the thread exited after the snapshot was taken
                    }
                    throwWin32Error(error, "OpenThread");
                }
                // The ID may have been freed and reused by a thread of another process
                // after the snapshot. The open handle pins the ID, so check now.
                if (::GetProcessIdOfThread(thread.get()) != processId) {
                    continue;
                }
                if (::SuspendThread(thread.get()) == static_cast<DWORD>(-1)) {
                    const DWORD error = ::GetLastError();
                    // A thread that is already terminating cannot be suspended; Windows
                    // reports that as ERROR_ACCESS_DENIED even though we hold
                    // THREAD_SUSPEND_RESUME. It will not run user code again.
                    if (error == ERROR_ACCESS_DENIED || ::WaitForSingleObject(thread.get(), 0) == WAIT_OBJECT_0) {
                        continue;
                    }
                    throwWin32Error(error, "SuspendThread");
                }
                suspendedIds.push_back(entry.th32ThreadID);
                result.threads.push_back(std::move(thread));
                suspendedAny = true;
            }
            if (!suspendedAny) {
                return result;  // a full pass found nothing left to suspend
            }
        }
    } catch (...) {
        resumeThreads(result.threads);
        throw;
    }
    result.complete = false;
    return result;
}

void resumeThreads(std::vector<UniqueHandle>& threads) noexcept {
    for (UniqueHandle& thread : threads) {
        if (thread) {
            ::ResumeThread(thread.get());
        }
    }
    threads.clear();
}

}  // namespace process_manager::detail
