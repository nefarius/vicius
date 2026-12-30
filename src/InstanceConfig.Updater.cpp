#include "pch.h"
#include "Common.h"
#include "Http.h"
#include "InstanceConfig.hpp"
#include "Raii.h"
#include "Util.h"

#include <limits>

namespace
{
    using winapi::UniqueHandle;
    using winapi::QuoteArg;

    std::filesystem::path UpdaterStream(const std::filesystem::path& executable)
    {
        auto stream = executable;
        stream += NV_ADS_UPDATER_NAME;
        return stream;
    }

    std::expected<std::wstring, std::string> ToWideArgument(std::string_view value)
    {
        if (value.empty() || value.find('\0') != std::string_view::npos ||
            value.size() > static_cast<size_t>((std::numeric_limits<int>::max)()))
            return std::unexpected("Empty, oversized, or invalid self-updater argument");
        const auto size = static_cast<int>(value.size());
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
        if (length == 0) return std::unexpected("Self-updater argument is not valid UTF-8");
        std::wstring result(length, L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, result.data(), length))
            return std::unexpected(winapi::GetLastErrorStdStr());
        return result;
    }

    std::expected<std::wstring, std::string> SystemRundll32()
    {
        auto systemDirectory = GetSystemDirectoryW;
#if defined(_M_IX86)
        // ShellExecuteEx(runas) must launch the 32-bit host even if UAC bypasses
        // ordinary filesystem redirection of System32 on a 64-bit OS.
        BOOL wow64 = FALSE;
        if (!IsWow64Process(GetCurrentProcess(), &wow64))
            return std::unexpected(winapi::GetLastErrorStdStr());
        if (wow64)
            systemDirectory = GetSystemWow64DirectoryW;
#endif
        const UINT capacity = systemDirectory(nullptr, 0);
        if (capacity == 0) return std::unexpected(winapi::GetLastErrorStdStr());
        std::wstring dir(capacity, L'\0');
        const UINT length = systemDirectory(dir.data(), capacity);
        if (length == 0) return std::unexpected(winapi::GetLastErrorStdStr());
        if (length >= capacity) return std::unexpected("System directory path grew while resolving rundll32.exe");
        dir.resize(length);
        return (std::filesystem::path(dir) / L"rundll32.exe").native();
    }
}

std::expected<void, std::string> models::InstanceConfig::ExtractSelfUpdater() const
{
    const HRSRC resource = FindResource(appInstance, MAKEINTRESOURCE(IDR_DLL_SELF_UPDATER), RT_RCDATA);
    if (!resource) return std::unexpected(winapi::GetLastErrorStdStr());
    const HGLOBAL loaded = LoadResource(appInstance, resource);
    if (!loaded) return std::unexpected(winapi::GetLastErrorStdStr());

    const DWORD size = SizeofResource(appInstance, resource);
    if (size == 0) return std::unexpected("Self-updater resource is empty");
    const void* data = LockResource(loaded);
    if (!data) return std::unexpected("Failed to lock self-updater resource");

    const auto ads = UpdaterStream(appPath);
    const UniqueHandle stream(CreateFileW(ads.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                          FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!stream) return std::unexpected(winapi::GetLastErrorStdStr());
    DWORD written = 0;
    if (!WriteFile(stream.get(), data, size, &written, nullptr))
        return std::unexpected(winapi::GetLastErrorStdStr());
    if (written != size) return std::unexpected("Could not write the complete self-updater DLL resource");
    if (!FlushFileBuffers(stream.get())) return std::unexpected(winapi::GetLastErrorStdStr());
    return {};
}

bool models::InstanceConfig::HasWritePermissions() const
{
    // Test the directory, rather than trying to write to the running executable.
    const auto dir = appPath.parent_path();
    wchar_t probePath[MAX_PATH]{};
    if (GetTempFileNameW(dir.c_str(), L"NVW", 0, probePath) == 0)
    {
        spdlog::debug("HasWritePermissions: GetTempFileNameW failed (Win32 error {})", GetLastError());
        return false;
    }
    if (!DeleteFileW(probePath))
    {
        spdlog::debug("HasWritePermissions: DeleteFileW failed (Win32 error {})", GetLastError());
        return false;
    }
    return true;
}

std::expected<void, std::string> models::InstanceConfig::RunSelfUpdater() const
{
    if (!remote.instance || !remote.instance->latestUrl || remote.instance->latestUrl->empty())
        return std::unexpected("No self-updater URL was provided");
    const auto& inst = *remote.instance;
    const auto& latestUrl = *inst.latestUrl;

    // Use the same argument construction for regular and elevated launches. The
    // manifest values are UTF-8 and are never treated as rundll32 switch names.
    std::string arguments = std::format(" --silent --log-level {} --pid {} --url {}",
                                        magic_enum::enum_name(spdlog::get_level()), GetCurrentProcessId(), QuoteArg(latestUrl));
    if (inst.latestChecksum)
    {
        const auto& checksum = *inst.latestChecksum;
        size_t hexLength = 0;
        switch (checksum.checksumAlg)
        {
        case ChecksumAlgorithm::MD5:    hexLength = 32; break;
        case ChecksumAlgorithm::SHA1:   hexLength = 40; break;
        case ChecksumAlgorithm::SHA256: hexLength = 64; break;
        default: return std::unexpected("Unsupported self-update checksum algorithm");
        }
        if (checksum.checksum.size() != hexLength ||
            !std::ranges::all_of(checksum.checksum, [](char c)
            {
                return (c >= '0' && c <= '9') || (c >= 'a' && c <= 'f') || (c >= 'A' && c <= 'F');
            }))
            return std::unexpected("Invalid self-update checksum format");
        arguments += " --checksum " + QuoteArg(checksum.checksum)
                     + " --checksum-alg " + QuoteArg(std::string(magic_enum::enum_name(checksum.checksumAlg)));
    }
    if (inst.latestMirrorUrls)
    {
        for (const auto& mirror : *inst.latestMirrorUrls)
        {
            if (!mirror.empty()) arguments += " --mirror-url " + QuoteArg(mirror);
        }
    }

    const auto net = BuildBaseHttpOptions(latestUrl);
    if (net.proxy)
        arguments += net.proxy->empty() ? " --no-proxy" : " --proxy " + QuoteArg(*net.proxy);
    if (!net.dohUrl.empty())
        arguments += " --doh-url " + QuoteArg(net.dohUrl);
#if defined(NV_SELF_UPDATER_ALLOW_LOOPBACK_HTTP)
    // Both the client and the embedded DLL must be built with the E2E opt-in.
    // The DLL still enforces direct loopback-only HTTP and verifies Authenticode.
    const auto needsLoopback = [](const std::string& url)
    {
        return web::IsAllowedDownloadUrl(url, true) && !web::IsAllowedDownloadUrl(url);
    };
    if (needsLoopback(latestUrl) ||
        (inst.latestMirrorUrls && std::ranges::any_of(*inst.latestMirrorUrls, needsLoopback)))
        arguments += " --allow-loopback-http";
#endif

    const auto wideArgs = ToWideArgument(arguments);
    if (!wideArgs) return std::unexpected(wideArgs.error());
    const auto runDll = SystemRundll32();
    if (!runDll) return std::unexpected("Failed to resolve rundll32.exe: " + runDll.error());
    const auto ads = UpdaterStream(appPath);
    // Confirm the stream exists and is not empty. Keep the read handle open
    // through process creation to prevent a concurrent stream write.
    const UniqueHandle stream(CreateFileW(ads.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                          nullptr, OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!stream) return std::unexpected("Self-updater DLL stream is unavailable: " + winapi::GetLastErrorStdStr());
    LARGE_INTEGER size{};
    if (!GetFileSizeEx(stream.get(), &size))
        return std::unexpected("Could not read the self-updater DLL stream size: " + winapi::GetLastErrorStdStr());
    if (size.QuadPart == 0) return std::unexpected("Self-updater DLL stream is empty");

    // Quotes cannot occur in a filename. Preserve rundll32's DLL,EntryPoint syntax.
    const std::wstring parameters = L"\"" + ads.native() + L"\",PerformUpdate --path \""
        + appPath.native() + L"\"" + *wideArgs;
    const auto workDir = appPath.parent_path();
    if (HasWritePermissions())
    {
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION process{};
        std::wstring command = L"\"" + *runDll + L"\" " + parameters;
        if (!CreateProcessW(runDll->c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, workDir.c_str(), &startup, &process))
            return std::unexpected("Failed to launch self-updater process: " + winapi::GetLastErrorStdStr());
        const UniqueHandle child(process.hProcess), thread(process.hThread);
    }
    else
    {
        TryDisplayUACDialog();
        SHELLEXECUTEINFOW info{};
        info.cbSize = sizeof(info);
        info.fMask = SEE_MASK_NOCLOSEPROCESS;
        info.lpVerb = L"runas";
        info.lpFile = runDll->c_str();
        info.lpParameters = parameters.c_str();
        info.lpDirectory = workDir.c_str();
        info.nShow = SW_HIDE;
        if (!ShellExecuteExW(&info))
            return std::unexpected("Failed to launch elevated self-updater process: " + winapi::GetLastErrorStdStr());
        const UniqueHandle child(info.hProcess);
    }

    return {};
}
