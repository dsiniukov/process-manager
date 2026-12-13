// Owning RAII wrapper for Win32 kernel object handles.
#pragma once

#include <windows.h>

namespace process_manager {

/// Owns a Win32 kernel object HANDLE and closes it with CloseHandle().
///
/// Win32 reports failure with either nullptr or INVALID_HANDLE_VALUE depending on
/// the API, so both are normalised to "no handle". As a consequence the
/// GetCurrentProcess() pseudo-handle (whose value equals INVALID_HANDLE_VALUE) is
/// never stored or closed. The type is move-only: a handle has exactly one owner.
class UniqueHandle {
public:
    UniqueHandle() noexcept = default;
    explicit UniqueHandle(HANDLE handle) noexcept : handle_(normalize(handle)) {}
    ~UniqueHandle() { reset(); }

    UniqueHandle(const UniqueHandle&) = delete;
    UniqueHandle& operator=(const UniqueHandle&) = delete;

    UniqueHandle(UniqueHandle&& other) noexcept : handle_(other.release()) {}
    UniqueHandle& operator=(UniqueHandle&& other) noexcept {
        if (this != &other) {
            reset(other.release());
        }
        return *this;
    }

    /// Borrowed view of the handle; ownership stays with this object.
    [[nodiscard]] HANDLE get() const noexcept { return handle_; }
    [[nodiscard]] bool valid() const noexcept { return handle_ != nullptr; }
    explicit operator bool() const noexcept { return valid(); }

    /// Gives up ownership without closing the handle.
    [[nodiscard]] HANDLE release() noexcept {
        HANDLE handle = handle_;
        handle_ = nullptr;
        return handle;
    }

    /// Closes the current handle (if any) and takes ownership of `handle`.
    void reset(HANDLE handle = nullptr) noexcept {
        handle = normalize(handle);
        if (handle == handle_) {
            return;
        }
        HANDLE old = handle_;
        handle_ = handle;
        if (old != nullptr) {
            ::CloseHandle(old);
        }
    }

private:
    static HANDLE normalize(HANDLE handle) noexcept { return handle == INVALID_HANDLE_VALUE ? nullptr : handle; }

    HANDLE handle_ = nullptr;
};

}  // namespace process_manager
