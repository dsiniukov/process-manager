// Internal Win32 helpers (not part of the public API).
#pragma once

#include "process_manager/unique_handle.h"

#include <windows.h>

#include <string>
#include <vector>

namespace process_manager::detail {

/// Human-readable text for a Win32 error code (FormatMessageW, no trailing newline).
std::wstring describeWin32Error(DWORD error);

/// Full path of the process image (QueryFullProcessImageNameW).
/// Requires PROCESS_QUERY_LIMITED_INFORMATION. Throws Win32Error.
std::wstring queryImagePath(HANDLE process);

/// Command line of another process. Requires PROCESS_QUERY_LIMITED_INFORMATION.
///
/// Uses NtQueryInformationProcess(ProcessCommandLineInformation), which returns a
/// copy of the command line made by the kernel (dated to Windows 8.1 by community
/// headers). This avoids reading the target's memory at hard-coded PEB offsets; mixed
/// bitness (x86 <-> x64) is untested. The information class is not in Microsoft's documented
/// list, and the function is resolved at run time; if it is unavailable, Win32Error
/// is thrown. Throws Win32Error on failure.
std::wstring queryCommandLine(HANDLE process);

struct SuspendedThreads {
    /// Owned handles of the threads that were suspended (each exactly once).
    std::vector<UniqueHandle> threads;
    /// False if new threads were still appearing when the pass limit was reached.
    bool complete = true;
};

/// Suspends every thread of `processId`. Threads are enumerated with Toolhelp
/// snapshots, repeated until a pass finds no thread that is not suspended yet
/// (bounded number of passes). Each opened thread is checked to still belong to
/// `processId`, because thread IDs can be reused between the snapshot and
/// OpenThread. Threads that are exiting are skipped. On failure, threads suspended
/// so far are resumed and Win32Error is thrown. `threads` is empty if the process
/// has no threads left (it is exiting).
SuspendedThreads suspendProcessThreads(DWORD processId);

/// Resumes and closes the given threads (each exactly once). Never throws.
void resumeThreads(std::vector<UniqueHandle>& threads) noexcept;

}  // namespace process_manager::detail
