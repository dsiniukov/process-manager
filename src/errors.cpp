#include "process_manager/errors.h"

namespace process_manager {

void throwWin32Error(DWORD error, const char* operation) {
    throw Win32Error(error, operation);
}

void throwLastError(const char* operation) {
    // Read the error before constructing anything that could overwrite it.
    const DWORD error = ::GetLastError();
    throwWin32Error(error, operation);
}

}  // namespace process_manager
