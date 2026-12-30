#pragma once

#include <windows.h>
#include <objbase.h>

#include <utility>

namespace winapi
{
    // Owns a CloseHandle-compatible resource. Pseudohandles and borrowed
    // handles must not be adopted.
    class UniqueHandle
    {
    public:
        UniqueHandle() noexcept = default;
        explicit UniqueHandle(HANDLE value) noexcept : value_(Normalize(value)) {}
        ~UniqueHandle() noexcept { reset(); }

        UniqueHandle(const UniqueHandle&) = delete;
        UniqueHandle& operator=(const UniqueHandle&) = delete;

        UniqueHandle(UniqueHandle&& other) noexcept : value_(other.release()) {}
        UniqueHandle& operator=(UniqueHandle&& other) noexcept
        {
            if (this != &other)
                reset(other.release());
            return *this;
        }

        [[nodiscard]] HANDLE get() const noexcept { return value_; }
        explicit operator bool() const noexcept { return value_ != nullptr; }
        [[nodiscard]] HANDLE release() noexcept { return std::exchange(value_, nullptr); }

        void reset(HANDLE value = nullptr) noexcept
        {
            value = Normalize(value);
            if (value == value_)
                return;
            if (value_)
            {
                const DWORD lastError = GetLastError();
                CloseHandle(value_);
                SetLastError(lastError);
            }
            value_ = value;
        }

    private:
        static HANDLE Normalize(HANDLE value) noexcept
        {
            return value == INVALID_HANDLE_VALUE ? nullptr : value;
        }
        HANDLE value_ = nullptr;
    };

    class ScopedComInit
    {
    public:
        explicit ScopedComInit(DWORD apartment) noexcept : result_(CoInitializeEx(nullptr, apartment)) {}
        ~ScopedComInit() noexcept
        {
            if (SUCCEEDED(result_))
                CoUninitialize();
        }

        ScopedComInit(const ScopedComInit&) = delete;
        ScopedComInit& operator=(const ScopedComInit&) = delete;

        // Callers that require a specific apartment must treat
        // RPC_E_CHANGED_MODE as an error.
        [[nodiscard]] HRESULT result() const noexcept { return result_; }

    private:
        HRESULT result_;
    };
}
