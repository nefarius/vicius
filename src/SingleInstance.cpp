#include "pch.h"
#include "SingleInstance.h"
#include "Util.h"

namespace
{
    constexpr DWORD kTemporaryHandoffWaitMs = 15000;

    std::expected<std::wstring, std::string> NormalizeIdentityPath(const std::filesystem::path& identityPath)
    {
        DWORD capacity = GetFullPathNameW(identityPath.c_str(), 0, nullptr, nullptr);
        std::wstring full;
        while (capacity != 0)
        {
            full.resize(capacity);
            const DWORD written = GetFullPathNameW(identityPath.c_str(), capacity, full.data(), nullptr);
            if (written == 0)
            {
                return std::unexpected(std::format("GetFullPathNameW failed: {}", winapi::GetLastErrorStdStr()));
            }
            if (written < capacity)
            {
                full.resize(written);
                break;
            }
            capacity = written;
        }
        if (full.empty())
        {
            return std::unexpected(std::format("GetFullPathNameW failed: {}", winapi::GetLastErrorStdStr()));
        }

        const auto length = static_cast<int>(full.size());
        const int size = LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                                      full.data(), length, nullptr, 0, nullptr, nullptr, 0);
        if (size == 0)
        {
            return std::unexpected(std::format("LCMapStringEx failed: {}", winapi::GetLastErrorStdStr()));
        }

        std::wstring normalized(size, L'\0');
        if (!LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE, full.data(), length,
                           normalized.data(), size, nullptr, nullptr, 0))
        {
            return std::unexpected(std::format("LCMapStringEx failed: {}", winapi::GetLastErrorStdStr()));
        }
        return normalized;
    }

    std::string HashIdentityPath(const std::wstring& normalizedPath)
    {
        SHA256 alg;
        alg.add(reinterpret_cast<const char*>(normalizedPath.data()),
                normalizedPath.size() * sizeof(wchar_t));
        return alg.getHash();
    }

    std::wstring MakeObjectName(const wchar_t* prefix, const std::string& hashHex)
    {
        return std::wstring(prefix) + ConvertAnsiToWide(hashHex);
    }
}

namespace single_instance
{
    Guard::Guard(winapi::UniqueHandle mutex, winapi::UniqueHandle activateEvent) noexcept
        : mutex_(std::move(mutex)), activateEvent_(std::move(activateEvent))
    {
    }

    Guard::Guard(Guard&& other) noexcept = default;

    Guard& Guard::operator=(Guard&& other) noexcept
    {
        if (this != &other)
        {
            if (mutex_)
            {
                ReleaseMutex(mutex_.get());
            }
            mutex_ = std::move(other.mutex_);
            activateEvent_ = std::move(other.activateEvent_);
        }
        return *this;
    }

    Guard::~Guard()
    {
        if (mutex_)
        {
            ReleaseMutex(mutex_.get());
        }
    }

    bool Guard::ConsumeActivationRequest() const
    {
        if (!activateEvent_)
            return false;

        // Auto-reset event: a successful wait consumes exactly one signal, so a
        // request that arrives between observation and the next poll stays pending.
        return WaitForSingleObject(activateEvent_.get(), 0) == WAIT_OBJECT_0;
    }

    void Guard::ActivateWindow(HWND hwnd)
    {
        if (!hwnd || !IsWindow(hwnd))
            return;

        if (IsIconic(hwnd))
            ShowWindow(hwnd, SW_RESTORE);
        else
            ShowWindow(hwnd, SW_SHOW);

        BringWindowToTop(hwnd);
        SetForegroundWindow(hwnd);

        FLASHWINFO fi = {};
        fi.cbSize = sizeof(fi);
        fi.hwnd = hwnd;
        fi.dwFlags = FLASHW_TRAY | FLASHW_TIMERNOFG;
        fi.uCount = 3;
        fi.dwTimeout = 0;
        FlashWindowEx(&fi);

        spdlog::debug("Activated existing updater window {:#x}",
                      static_cast<std::uintptr_t>(reinterpret_cast<ULONG_PTR>(hwnd)));
    }

    std::expected<AcquireResult, std::string>
    AcquireResult::TryAcquire(const std::filesystem::path& identityPath, bool waitForHandoff)
    {
        const auto normalized = NormalizeIdentityPath(identityPath);
        if (!normalized)
        {
            return std::unexpected(normalized.error());
        }
        const std::string hashHex = HashIdentityPath(*normalized);
        const auto pathForLog = ConvertWideToANSI(identityPath.native());

        const std::wstring mutexName = MakeObjectName(L"Local\\Nefarius.Vicius.SingleInstance.", hashHex);
        const std::wstring eventName = MakeObjectName(L"Local\\Nefarius.Vicius.Activate.", hashHex);

        const auto duplicate = [&](HANDLE activationEvent)
        {
            winapi::UniqueHandle signalOnly;
            if (!activationEvent)
            {
                signalOnly.reset(OpenEventW(EVENT_MODIFY_STATE, FALSE, eventName.c_str()));
                activationEvent = signalOnly.get();
            }
            const bool signaled = activationEvent && SetEvent(activationEvent);
            if (!signaled)
            {
                spdlog::warn("Failed to signal activation event: {}", winapi::GetLastErrorStdStr());
            }
            spdlog::info("Another updater instance is already running for {}; exiting", pathForLog);
            return AcquireResult{};
        };

        winapi::UniqueHandle mutex{
            CreateMutexExW(nullptr, mutexName.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE)};
        if (!mutex)
        {
            const DWORD err = GetLastError();
            if (err == ERROR_ACCESS_DENIED)
            {
                // An elevated primary's mutex may not be accessible at this integrity level.
                // Do not launch a second updater just because activation is unavailable.
                return duplicate(nullptr);
            }
            return std::unexpected(
                std::format("CreateMutexExW failed: {}", winapi::GetLastErrorStdStr(err)));
        }

        winapi::UniqueHandle activateEvent{
            CreateEventExW(nullptr, eventName.c_str(), 0 /* auto-reset */, SYNCHRONIZE | EVENT_MODIFY_STATE)};
        const DWORD eventError = activateEvent ? ERROR_SUCCESS : GetLastError();

        const DWORD waitMs = waitForHandoff ? kTemporaryHandoffWaitMs : 0;
        if (waitForHandoff)
        {
            spdlog::debug("Temporary copy waiting up to {} ms for single-instance handoff ({})",
                          waitMs, pathForLog);
        }

        const DWORD waitResult = WaitForSingleObject(mutex.get(), waitMs);
        if (waitResult == WAIT_OBJECT_0 || waitResult == WAIT_ABANDONED)
        {
            Guard guard(std::move(mutex), std::move(activateEvent));
            if (!guard.GetActivationEvent())
            {
                return std::unexpected(
                    std::format("CreateEventExW failed: {}", winapi::GetLastErrorStdStr(eventError)));
            }
            spdlog::info("Acquired single-instance lock for {}", pathForLog);
            AcquireResult result;
            result.status = AcquireStatus::Primary;
            result.guard = std::move(guard);
            return result;
        }

        if (waitResult != WAIT_TIMEOUT)
        {
            const DWORD err = GetLastError();
            return std::unexpected(
                std::format("WaitForSingleObject failed (result={}): {}",
                            waitResult, winapi::GetLastErrorStdStr(err)));
        }

        return duplicate(activateEvent.get());
    }
}
