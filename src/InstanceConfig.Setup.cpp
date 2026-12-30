#include "pch.h"
#include "InstanceConfig.hpp"
#include "Raii.h"
#include "SetupPayload.h"
#include "Util.h"

#include <Msi.h>
#include <zip.h>

#include <array>
#include <cstdio>
#include <limits>
#include <map>
#include <memory>
#include <set>

namespace
{
    namespace fs = std::filesystem;
    using Disposition = models::ZipExtractFileDisposition;
    using UniqueZip = std::unique_ptr<zip_t, decltype(&zip_discard)>;

    std::string Win32Failure(std::string_view operation, DWORD error)
    {
        return std::format("{}: {} (win32Error={:#x})", operation, winapi::GetLastErrorStdStr(error), error);
    }

    std::string PathText(const fs::path& path)
    {
        const auto text = path.u8string();
        return {text.begin(), text.end()};
    }

    std::expected<std::wstring, std::string> ToWide(std::string_view text)
    {
        if (text.empty())
            return std::wstring{};
        if (text.find('\0') != text.npos || text.size() > static_cast<size_t>(std::numeric_limits<int>::max()))
            return std::unexpected("Invalid UTF-8 setup path or arguments");

        const auto size = static_cast<int>(text.size());
        const auto count = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
        if (!count)
            return std::unexpected("Invalid UTF-8 setup path or arguments");
        std::wstring wide(count, L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, wide.data(), count) != count)
            return std::unexpected("Failed to convert UTF-8 setup path or arguments");
        return wide;
    }

    std::wstring QuotePath(const fs::path& path)
    {
        // QuoteArg inserts only ASCII quoting characters into a valid UTF-8 path.
        return ToWide(winapi::QuoteArg(PathText(path))).value();
    }

    std::expected<std::optional<DWORD>, std::string> CancellableWait(
        const winapi::UniqueHandle& process, const std::stop_token& stopToken)
    {
        if (!process)
            return std::unexpected("Setup launch did not return a process handle");

        winapi::UniqueHandle stopEvent(CreateEventW(nullptr, TRUE, FALSE, nullptr));
        if (!stopEvent)
            return std::unexpected(Win32Failure("Failed to create setup cancellation event", GetLastError()));

        // The callback unregisters (waiting for an in-flight call if needed) before
        // stopEvent is destroyed. An already-requested stop signals it immediately.
        const std::stop_callback stopCallback(stopToken, [event = stopEvent.get()] { SetEvent(event); });
        const HANDLE events[] = {process.get(), stopEvent.get()};
        switch (WaitForMultipleObjects(static_cast<DWORD>(std::size(events)), events, FALSE, INFINITE))
        {
            case WAIT_OBJECT_0:
            {
                DWORD exitCode = 0;
                if (!GetExitCodeProcess(process.get(), &exitCode))
                    return std::unexpected(Win32Failure("Failed to read setup exit code", GetLastError()));
                return std::optional<DWORD>{exitCode};
            }
            case WAIT_OBJECT_0 + 1:
                return std::optional<DWORD>{};
            default:
                return std::unexpected(Win32Failure("Failed to wait for setup", GetLastError()));
        }
    }

    std::expected<winapi::UniqueHandle, std::string> LaunchProcess(
        const fs::path& executable, const std::wstring& arguments, bool useShell, bool elevate, HWND window)
    {
        if (useShell)
        {
            SHELLEXECUTEINFOW info{};
            info.cbSize = sizeof(info);
            info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_FLAG_NO_UI | SEE_MASK_NOASYNC;
            info.hwnd = window;
            info.lpVerb = elevate ? L"runas" : L"open";
            info.lpFile = executable.c_str();
            info.lpParameters = arguments.empty() ? nullptr : arguments.c_str();
            info.nShow = SW_SHOW;
            if (!ShellExecuteExW(&info))
                return std::unexpected(Win32Failure("Failed to launch setup", GetLastError()));
            winapi::UniqueHandle process(info.hProcess);
            if (!process)
                return std::unexpected("Setup shell association did not return a process handle");
            return process;
        }

        auto commandLine = QuotePath(executable);
        if (!arguments.empty())
            commandLine += L" " + arguments;
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        PROCESS_INFORMATION info{};
        if (!CreateProcessW(executable.c_str(), commandLine.data(), nullptr, nullptr, FALSE, 0, nullptr,
                            nullptr, &startup, &info))
        {
            return std::unexpected(Win32Failure("Failed to launch setup", GetLastError()));
        }
        winapi::UniqueHandle thread(info.hThread);
        return winapi::UniqueHandle(info.hProcess);
    }

    std::expected<fs::path, std::string> MakeWorkDirectory(const fs::path& parent)
    {
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            GUID id{};
            wchar_t name[39]{};
            if (FAILED(CoCreateGuid(&id)) || !StringFromGUID2(id, name, static_cast<int>(std::size(name))))
                return std::unexpected("Failed to generate setup staging directory name");

            const auto directory = parent / (std::wstring(L"vicius-") + name);
            if (CreateDirectoryW(directory.c_str(), nullptr))
                return directory;
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS)
                return std::unexpected(Win32Failure("Failed to create setup staging directory", error));
        }
        return std::unexpected("Could not allocate a unique setup staging directory");
    }

    void CleanWorkDirectory(const fs::path& directory) noexcept
    {
        std::error_code ec;
        fs::remove_all(directory, ec);
    }

    UniqueZip OpenZip(const fs::path& path)
    {
        FILE* file = nullptr;
        if (_wfopen_s(&file, path.c_str(), L"rb") != 0)
            return UniqueZip(nullptr, zip_discard);
        std::unique_ptr<FILE, decltype(&std::fclose)> fileOwner(file, std::fclose);
        zip_error_t error;
        zip_error_init(&error);
        const auto errorGuard = sg::make_scope_guard([&] { zip_error_fini(&error); });
        auto* source = zip_source_filep_create(fileOwner.get(), 0, -1, &error);
        if (!source)
            return UniqueZip(nullptr, zip_discard);
        fileOwner.release(); // The libzip source now owns the FILE.
        auto* zip = zip_open_from_source(source, ZIP_RDONLY | ZIP_CHECKCONS, &error);
        if (!zip)
            zip_source_free(source);
        return UniqueZip(zip, zip_discard);
    }

    std::expected<void, std::string> ExtractReleaseZip(zip_t* zip, const fs::path& stage,
                                                       const std::stop_token& stopToken)
    {
        const auto count = zip_get_num_entries(zip, 0);
        if (count < 0)
            return std::unexpected("Failed to enumerate setup ZIP entries");

        // Apply directory timestamps after extracting the children.
        std::vector<std::pair<fs::path, fs::file_time_type>> directoryTimes;
        for (zip_int64_t index = 0; index < count; ++index)
        {
            if (stopToken.stop_requested())
                return std::unexpected("Setup cancelled while extracting ZIP");
            zip_stat_t stat{};
            zip_stat_init(&stat);
            constexpr auto required = ZIP_STAT_NAME | ZIP_STAT_SIZE;
            if (zip_stat_index(zip, index, 0, &stat) != 0 || (stat.valid & required) != required || !stat.name)
                return std::unexpected(std::format("Failed to read metadata for ZIP entry {}", index));

            const std::string_view name(stat.name);
            const auto normalized = setuppayload::NormalizeArchivePath(name);
            if (!normalized)
                return std::unexpected(std::format("Unsafe name for ZIP entry {}", index));
            const bool isDirectory = name == "." || name.ends_with('/') || name.ends_with('\\');
            if (normalized->empty())
            {
                if (isDirectory && stat.size == 0)
                    continue;
                return std::unexpected("ZIP file entry cannot name the extraction root");
            }
            const auto relative = ToWide(*normalized);
            if (!relative)
                return std::unexpected(relative.error());
            const auto out = stage / *relative;
            const auto time = (stat.valid & ZIP_STAT_MTIME)
                ? std::chrono::clock_cast<std::chrono::file_clock>(
                      std::chrono::system_clock::from_time_t(stat.mtime))
                : fs::file_time_type{};

            if (isDirectory)
            {
                if (stat.size != 0)
                    return std::unexpected(std::format("ZIP directory entry {} has file contents", index));
                fs::create_directories(out);
                if (stat.valid & ZIP_STAT_MTIME)
                    directoryTimes.emplace_back(out, time);
                continue;
            }

            fs::create_directories(out.parent_path());
            // Staging is fresh; an existing path here is a conflicting archive entry.
            if (fs::exists(out))
                return std::unexpected(std::format("Conflicting ZIP entry {}", index));
            std::unique_ptr<zip_file_t, decltype(&zip_fclose)> input(zip_fopen_index(zip, index, 0), zip_fclose);
            if (!input)
                return std::unexpected(std::format("Failed to open ZIP entry {}: {}", index, zip_strerror(zip)));
            std::ofstream output(out, std::ios::binary);
            if (!output)
                return std::unexpected(std::format("Failed to create staged file '{}'", PathText(out)));

            std::array<char, 64 * 1024> buffer;
            zip_uint64_t remaining = stat.size;
            for (;;)
            {
                if (stopToken.stop_requested())
                    return std::unexpected("Setup cancelled while extracting ZIP");
                const auto read = zip_fread(input.get(), buffer.data(), buffer.size());
                if (read < 0)
                    return std::unexpected(std::format("Failed to read ZIP entry {}: {}", index, zip_file_strerror(input.get())));
                if (read == 0)
                    break;
                if (static_cast<zip_uint64_t>(read) > remaining)
                    return std::unexpected(std::format("ZIP entry {} exceeds its declared size", index));
                remaining -= static_cast<zip_uint64_t>(read);
                if (!output.write(buffer.data(), static_cast<std::streamsize>(read)))
                    return std::unexpected(std::format("Failed to write staged file '{}'", PathText(out)));
            }
            if (remaining || zip_fclose(input.release()) != 0)
                return std::unexpected(std::format("Incomplete or corrupt ZIP entry {}", index));
            output.close();
            if (!output)
                return std::unexpected(std::format("Failed to close staged file '{}'", PathText(out)));
            if (stat.valid & ZIP_STAT_MTIME)
                fs::last_write_time(out, time);
        }
        for (const auto& [directory, time] : directoryTimes)
            fs::last_write_time(directory, time);
        return {};
    }

    struct IgnoreCase
    {
        bool operator()(const std::wstring& left, const std::wstring& right) const
        {
            return CompareStringOrdinal(left.c_str(), -1, right.c_str(), -1, TRUE) == CSTR_LESS_THAN;
        }
    };

    using Overrides = std::map<std::wstring, Disposition, IgnoreCase>;

    std::expected<DWORD, std::string> CheckedDestination(const fs::path& root, const fs::path& relative)
    {
        if (relative.empty() || relative == L"." || relative.has_root_path())
            return std::unexpected("ZIP operation cannot target the installation root");

        auto current = root;
        DWORD attributes = INVALID_FILE_ATTRIBUTES;
        for (const auto& component : relative)
        {
            if (component.empty() || component == L"." || component == L"..")
                return std::unexpected("ZIP destination contains an invalid component");
            current /= component;
            attributes = GetFileAttributesW(current.c_str());
            if (attributes == INVALID_FILE_ATTRIBUTES)
            {
                const auto error = GetLastError();
                if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                    return std::unexpected(Win32Failure("Failed to inspect ZIP destination", error));
                // Subsequent components cannot exist under a missing parent.
                break;
            }
            if (attributes & FILE_ATTRIBUTE_REPARSE_POINT)
                return std::unexpected(std::format("ZIP destination uses a reparse point: '{}'", PathText(current)));
            if (current != root / relative && !(attributes & FILE_ATTRIBUTE_DIRECTORY))
                return std::unexpected(std::format("ZIP destination parent is not a directory: '{}'", PathText(current)));
        }
        const auto canonical = fs::weakly_canonical(root / relative);
        const auto relCheck = canonical.lexically_relative(root);
        if (canonical == root || relCheck.empty() || relCheck == L"." || *relCheck.begin() == L"..")
            return std::unexpected("ZIP destination is not strictly below the installation root");
        return attributes;
    }

    std::expected<void, std::string> CheckDeleteTree(const fs::path& root, const fs::path& relative)
    {
        const auto attributes = CheckedDestination(root, relative);
        if (!attributes)
            return std::unexpected(attributes.error());
        if (*attributes == INVALID_FILE_ATTRIBUTES || !(*attributes & FILE_ATTRIBUTE_DIRECTORY))
            return {};
        for (const auto& entry : fs::recursive_directory_iterator(root / relative))
        {
            const auto childAttributes = GetFileAttributesW(entry.path().c_str());
            if (childAttributes == INVALID_FILE_ATTRIBUTES || (childAttributes & FILE_ATTRIBUTE_REPARSE_POINT))
                return std::unexpected(std::format("Refusing to delete ZIP destination with an unsafe descendant: '{}'",
                                                    PathText(entry.path())));
        }
        return {};
    }

    struct ZipDeployment
    {
        struct Entry
        {
            fs::path relative;
            Disposition disposition;
            bool isDirectory;
        };
        fs::path root;
        std::vector<Entry> writes;
        std::vector<fs::path> deletes;
    };

    std::expected<ZipDeployment, std::string> PlanZipDeployment(
        const fs::path& stage, const fs::path& root, const models::UpdateRelease& release)
    {
        const auto defaultDisposition = release.zipExtractDefaultFileDisposition.value_or(Disposition::CreateOrReplace);
        if (defaultDisposition == Disposition::Invalid)
            return std::unexpected("Invalid default ZIP file disposition");

        ZipDeployment deployment{.root = fs::canonical(root)};
        Overrides overrides;
        if (release.zipExtractFileDispositionOverrides)
        {
            for (const auto& [name, disposition] : *release.zipExtractFileDispositionOverrides)
            {
                if (disposition == Disposition::Invalid)
                    return std::unexpected("Invalid ZIP file disposition for '" + name + "'");
                const auto normalized = setuppayload::NormalizeArchivePath(name);
                if (!normalized || normalized->empty())
                    return std::unexpected("ZIP disposition must name a path strictly below the installation root");
                auto path = ToWide(*normalized);
                if (!path)
                    return std::unexpected(path.error());
                if (!overrides.emplace(std::move(*path), disposition).second)
                    return std::unexpected("Conflicting ZIP dispositions for the same Windows path");
            }
        }
        for (const auto& [name, disposition] : overrides)
        {
            if (disposition != Disposition::DeleteIfPresent)
                continue;
            if (auto result = CheckDeleteTree(deployment.root, name); !result)
                return std::unexpected(result.error());
            deployment.deletes.emplace_back(name);
        }

        std::set<std::wstring, IgnoreCase> stagedPaths;
        const fs::recursive_directory_iterator end;
        for (auto it = fs::recursive_directory_iterator(stage); it != end; ++it)
        {
            const auto relative = it->path().lexically_relative(stage);
            const bool isDirectory = it->is_directory();
            const auto [path, inserted] = stagedPaths.insert(relative.generic_wstring());
            if (!inserted)
                return std::unexpected("Conflicting staged ZIP paths under Windows case folding");
            const auto override = overrides.find(*path);
            const auto disposition = override == overrides.end() ? defaultDisposition : override->second;
            if (disposition == Disposition::DeleteIfPresent)
            {
                if (isDirectory && override != overrides.end())
                    it.disable_recursion_pending();
                continue;
            }
            const auto attributes = CheckedDestination(deployment.root, relative);
            if (!attributes)
                return std::unexpected(attributes.error());
            if (*attributes != INVALID_FILE_ATTRIBUTES &&
                isDirectory != static_cast<bool>(*attributes & FILE_ATTRIBUTE_DIRECTORY))
            {
                return std::unexpected(std::format("ZIP would change the type of '{}'", PathText(relative)));
            }
            deployment.writes.push_back({relative, disposition, isDirectory});
        }
        return deployment;
    }

    std::expected<void, std::string> DeployZip(const fs::path& stage, const ZipDeployment& plan)
    {
        // Publish each file with a same-volume rename; a failed copy cannot truncate
        // the installed file, and replacing a name doesn't write through a hard link.
        fs::path work;
        const auto cleanup = sg::make_scope_guard([&] { if (!work.empty()) CleanWorkDirectory(work); });
        std::vector<fs::path> directoryTimes;
        for (const auto& [relative, disposition, isDirectory] : plan.writes)
        {
            const auto attributes = CheckedDestination(plan.root, relative);
            if (!attributes)
                return std::unexpected(attributes.error());
            const auto dest = plan.root / relative;
            const bool exists = *attributes != INVALID_FILE_ATTRIBUTES;
            if (isDirectory)
            {
                if (!exists || disposition == Disposition::CreateOrReplace)
                {
                    if (fs::create_directories(dest) || disposition == Disposition::CreateOrReplace)
                        directoryTimes.push_back(relative);
                }
                continue;
            }
            if (exists && disposition == Disposition::CreateIfAbsent)
                continue;

            fs::create_directories(dest.parent_path());
            if (work.empty())
            {
                auto result = MakeWorkDirectory(plan.root);
                if (!result)
                    return std::unexpected(result.error());
                work = std::move(*result);
            }
            const auto pending = work / L"file";
            fs::copy_file(stage / relative, pending);
            fs::last_write_time(pending, fs::last_write_time(stage / relative));
            if (const auto checked = CheckedDestination(plan.root, relative); !checked)
                return std::unexpected(checked.error());
            const auto flags = disposition == Disposition::CreateOrReplace ? MOVEFILE_REPLACE_EXISTING : 0;
            if (!MoveFileExW(pending.c_str(), dest.c_str(), flags))
            {
                const auto error = GetLastError();
                if (disposition != Disposition::CreateIfAbsent ||
                    (error != ERROR_ALREADY_EXISTS && error != ERROR_FILE_EXISTS))
                    return std::unexpected(Win32Failure("Failed to replace installed file", error));
                fs::remove(pending);
            }
        }
        for (const auto& relative : plan.deletes)
        {
            if (auto checked = CheckDeleteTree(plan.root, relative); !checked)
                return std::unexpected(checked.error());
            fs::remove_all(plan.root / relative);
        }
        for (auto it = directoryTimes.rbegin(); it != directoryTimes.rend(); ++it)
        {
            const auto attributes = CheckedDestination(plan.root, *it);
            if (!attributes)
                return std::unexpected(attributes.error());
            if (*attributes != INVALID_FILE_ATTRIBUTES && (*attributes & FILE_ATTRIBUTE_DIRECTORY))
                fs::last_write_time(plan.root / *it, fs::last_write_time(stage / *it));
        }
        return {};
    }

    bool HasExtension(const fs::path& path, const wchar_t* extension)
    {
        return CompareStringOrdinal(path.extension().c_str(), -1, extension, -1, TRUE) == CSTR_EQUAL;
    }

    auto SetupFailure(std::string message, int exitCode = NV_E_SETUP_FAILED)
    {
        return std::unexpected(models::UpdaterFailure{exitCode, std::move(message)});
    }
}

bool models::InstanceConfig::InvokeSetupAsync(const std::stop_token& stopToken)
{
    if (setupTask)
        return false;
    setupTask = std::async(std::launch::async, &InstanceConfig::ExecuteSetup, this, std::stop_token{stopToken});
    return true;
}

void models::InstanceConfig::ResetSetupState()
{
    // Dropping the last async future while it is running would block the UI.
    if (setupTask && setupTask->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
        setupTask.reset();
}

void models::InstanceConfig::WaitForSetupToFinish()
{
    if (setupTask)
        setupTask->wait();
}

std::optional<models::InstanceConfig::SetupStatus> models::InstanceConfig::GetSetupStatus() const
{
    if (!setupTask)
        return std::nullopt;

    const auto futureStatus = setupTask->wait_for(std::chrono::seconds(0));
    SetupStatus status{};
    status.isRunning = futureStatus == std::future_status::timeout;
    status.hasFinished = futureStatus == std::future_status::ready;
    if (status.hasFinished)
    {
        try
        {
            status.result = setupTask->get();
        }
        catch (const std::exception& e)
        {
            status.result = SetupFailure(std::format("Setup task failed with an exception: {}", e.what()));
        }
        catch (...)
        {
            status.result = SetupFailure("Setup task failed with an unknown exception");
        }
    }
    return status;
}

std::expected<models::SetupResult, models::UpdaterFailure> models::InstanceConfig::ExecuteSetup(
    const std::stop_token& stopToken)
{
    const auto stopTarget = [&]() -> std::expected<void, UpdaterFailure> {
        if (stopToken.stop_requested())
            return SetupFailure("Setup cancelled before installing");
        if (terminateProcessBeforeUpdate.has_value())
        {
            winapi::UniqueHandle target(*terminateProcessBeforeUpdate);
            terminateProcessBeforeUpdate.reset();
            const auto pid = GetProcessId(target.get());
            if (!TerminateProcess(target.get(), 0))
                return SetupFailure(Win32Failure("Failed to terminate process before update", GetLastError()),
                                    NV_E_TERMINATE_PROCESS_BEFORE_UPDATE_FAILED);
            spdlog::debug("Terminated PID {} due to {}", pid, NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE);
        }
        return {};
    };

    try
    {
        const auto index = GetSelectedReleaseId();
        if (index < 0 || static_cast<size_t>(index) >= GetReleases().size())
            return SetupFailure("No valid release selected for setup");
        const auto& release = GetReleases()[index];
        const auto& payload = release.localTempFilePath;
        if (!payload.is_absolute())
            return SetupFailure("Selected release does not have an absolute setup file path");
        const auto attributes = GetFileAttributesW(payload.c_str());
        if (attributes == INVALID_FILE_ATTRIBUTES || (attributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)))
            return SetupFailure("Selected release does not have a regular setup file");
        if (stopToken.stop_requested())
            return SetupFailure("Setup cancelled before validating payload");

        auto executable = payload;
        DWORD binaryType = 0;
        const bool portableExecutable = GetBinaryTypeW(payload.c_str(), &binaryType) &&
            (binaryType == SCS_32BIT_BINARY || binaryType == SCS_64BIT_BINARY);
        const bool elevate = RunAsAdmin();
        bool useShell = elevate;
        auto arguments = ToWide(release.launchArguments.value_or(std::string{}));
        if (!arguments)
            return SetupFailure(arguments.error());

        if (!portableExecutable)
        {
            if (auto zip = OpenZip(payload))
            {
                const auto stage = MakeWorkDirectory(fs::temp_directory_path());
                if (!stage)
                    return SetupFailure(stage.error());
                const auto cleanup = sg::make_scope_guard([&] { CleanWorkDirectory(*stage); });
                if (auto extracted = ExtractReleaseZip(zip.get(), *stage, stopToken); !extracted)
                    return SetupFailure(extracted.error());
                // A temporary updater is outside the installation. Use the original,
                // verified executable path when setup was handed off to a temp copy.
                const auto plan = PlanZipDeployment(*stage, GetSingleInstanceIdentityPath().parent_path(), release);
                if (!plan)
                    return SetupFailure(plan.error());
                if (auto stopped = stopTarget(); !stopped)
                    return std::unexpected(stopped.error());
                if (auto deployed = DeployZip(*stage, *plan); !deployed)
                    return SetupFailure(deployed.error());
                return SetupResult{.exitCode = NV_SUCCESS_EXIT_CODE, .win32Error = ERROR_SUCCESS, .succeeded = true};
            }

            // Read one extra byte so UTF-8 that straddles the prefix boundary can be
            // distinguished from a complete file containing an incomplete sequence.
            std::ifstream input(payload, std::ios::binary);
            std::array<std::byte, 513> buffer{};
            if (!input)
                return SetupFailure("Failed to open setup payload");
            input.read(reinterpret_cast<char*>(buffer.data()), buffer.size());
            if (input.bad() || (input.fail() && !input.eof()))
                return SetupFailure("Failed to read setup payload");
            const auto count = static_cast<std::size_t>(input.gcount());
            const auto prefix = std::span(buffer).first((std::min)(count, std::size_t{512}));
            if (setuppayload::LooksLikeCompoundFile(prefix) || HasExtension(payload, L".msi"))
            {
                const auto verified = MsiVerifyPackageW(payload.c_str());
                if (verified != ERROR_SUCCESS)
                    return SetupFailure(std::format("Refusing non-MSI payload: MsiVerifyPackage returned {}", verified));

                wchar_t systemDir[MAX_PATH]{};
                const auto length = GetSystemDirectoryW(systemDir, static_cast<UINT>(std::size(systemDir)));
                if (length == 0)
                    return SetupFailure(Win32Failure("Failed to resolve Windows Installer", GetLastError()));
                if (length >= std::size(systemDir))
                    return SetupFailure("Windows system directory exceeds setup path capacity");
                executable = fs::path(systemDir) / L"msiexec.exe";
                *arguments = L"/i " + QuotePath(payload) + (arguments->empty() ? L"" : L" " + *arguments);
            }
            else if (setuppayload::IsShellScriptExtension(payload.extension().native()) &&
                     setuppayload::LooksLikeScriptText(prefix, count > prefix.size()))
            {
                useShell = true;
            }
            else
            {
                return SetupFailure("Refusing unsupported setup payload; expected a Windows executable, ZIP, MSI, or supported script");
            }
        }
        else if (elevate && !HasExtension(payload, L".exe"))
        {
            return SetupFailure("Refusing to elevate an executable without an .exe extension");
        }

        const auto launch = [&]() -> std::expected<winapi::UniqueHandle, UpdaterFailure> {
            if (auto stopped = stopTarget(); !stopped)
                return std::unexpected(stopped.error());
            auto launched = LaunchProcess(executable, *arguments, useShell, elevate, windowHandle);
            if (!launched)
                return SetupFailure(launched.error());
            return std::move(*launched);
        };
        auto process = [&]() -> std::expected<winapi::UniqueHandle, UpdaterFailure> {
            if (!useShell)
                return launch();
            const winapi::ScopedComInit apartment(COINIT_APARTMENTTHREADED | COINIT_DISABLE_OLE1DDE);
            if (FAILED(apartment.result()))
                return SetupFailure(std::format("Failed to initialize COM for setup launch: {:#x}", apartment.result()));
            return launch();
        }();
        if (!process)
            return std::unexpected(process.error());

        const auto waited = CancellableWait(*process, stopToken);
        if (!waited)
            return SetupFailure(waited.error());
        if (!waited->has_value())
        {
            return SetupResult{.exitCode = static_cast<DWORD>(GetSuccessExitCode(NV_S_CLOSED_WHILE_UPDATER_RUNNING)),
                               .win32Error = ERROR_SUCCESS, .succeeded = true};
        }

        const DWORD exitCode = **waited;
        bool success = exitCode == NV_SUCCESS_EXIT_CODE;
        if (const auto check = ExitCodeCheck())
        {
            success = success || check->skipCheck ||
                      std::ranges::any_of(check->successCodes, [exitCode](int32_t code) {
                          return static_cast<DWORD>(code) == exitCode;
                      });
            if (!success && check->messages)
                if (const auto message = GetExitCodeMessage(exitCode))
                    success = message->isSuccess.value_or(false);
        }
        return SetupResult{.exitCode = exitCode, .win32Error = ERROR_SUCCESS, .succeeded = success};
    }
    catch (const std::exception& ex)
    {
        return SetupFailure(std::format("Setup failed: {}", ex.what()));
    }
}
