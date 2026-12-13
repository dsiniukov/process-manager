// Exception types used by the library.
#pragma once

#include <windows.h>

#include <stdexcept>
#include <string>
#include <system_error>

namespace process_manager {

/// A Win32 call failed. code() holds the GetLastError() value in
/// std::system_category(); what() names the failing operation.
class Win32Error : public std::system_error {
public:
    Win32Error(DWORD error, const std::string& operation)
        : std::system_error(static_cast<int>(error), std::system_category(), operation) {}

    [[nodiscard]] DWORD win32Error() const noexcept { return static_cast<DWORD>(code().value()); }
};

/// The operation needs control rights that this Process does not hold, for example
/// stopping or suspending a process that was attached in observe-only mode.
class ControlNotPermittedError : public std::logic_error {
public:
    using std::logic_error::logic_error;
};

/// Throws Win32Error. `error` must be captured with GetLastError() immediately after
/// the failing call, before anything else can overwrite it.
[[noreturn]] void throwWin32Error(DWORD error, const char* operation);

/// Reads GetLastError() first and then throws Win32Error.
[[noreturn]] void throwLastError(const char* operation);

}  // namespace process_manager
