#include "pch.h"
#include "Common.h"
#include "Http.h"
#include "InstanceConfig.hpp"
#include "Raii.h"
#include "Util.h"

#include <aclapi.h>
#include <bcrypt.h>
#include <sddl.h>
#include <winternl.h>

#include <array>
#include <charconv>
#include <cstring>
#include <limits>
#include <malloc.h>

namespace
{
    using winapi::UniqueHandle;
    using winapi::QuoteArg;

    constexpr auto BootstrapSwitch = L"--vicius-elevated-self-update";
    constexpr DWORD ReadyTimeoutMs = 10000;

    struct LocalFreeDeleter
    {
        void operator()(void* value) const noexcept { LocalFree(value); }
    };

    auto Error(std::string_view action, DWORD code = GetLastError())
    {
        return std::unexpected(std::format("{} failed (Win32 error {})", action, code));
    }

    struct EmbeddedUpdater
    {
        const char* data;
        DWORD size;
    };

    std::expected<EmbeddedUpdater, std::string> ReadEmbeddedUpdater(HINSTANCE instance)
    {
        const auto resource = FindResource(instance, MAKEINTRESOURCE(IDR_DLL_SELF_UPDATER), RT_RCDATA);
        if (!resource) return Error("Finding the embedded updater DLL");
        const auto loaded = LoadResource(instance, resource);
        if (!loaded) return Error("Loading the embedded updater DLL resource");
        const auto size = SizeofResource(instance, resource);
        const auto data = static_cast<const char*>(LockResource(loaded));
        if (!data || !size) return std::unexpected("Embedded updater DLL resource is empty or unavailable");
        return EmbeddedUpdater{data, size};
    }

    std::expected<void, std::string> WriteEmbeddedUpdater(HANDLE file, EmbeddedUpdater resource)
    {
        DWORD written = 0;
        if (!WriteFile(file, resource.data, resource.size, &written, nullptr))
            return Error("Writing the embedded updater DLL");
        if (written != resource.size) return std::unexpected("Incomplete embedded updater DLL write");
        if (!FlushFileBuffers(file)) return Error("Flushing the embedded updater DLL");
        return {};
    }

    std::expected<void, std::string> CheckEmbeddedUpdater(HANDLE file, EmbeddedUpdater resource)
    {
        LARGE_INTEGER size{};
        if (!GetFileSizeEx(file, &size)) return Error("Reading the updater DLL size");
        if (size.QuadPart != resource.size) return std::unexpected("Self-updater DLL size does not match the embedded DLL");
        std::array<char, 16384> buffer{};
        for (DWORD offset = 0; offset < resource.size;)
        {
            const auto remaining = (std::min)(resource.size - offset, static_cast<DWORD>(buffer.size()));
            DWORD count = 0;
            if (!ReadFile(file, buffer.data(), remaining, &count, nullptr)) return Error("Reading the updater DLL");
            if (count != remaining || std::memcmp(buffer.data(), resource.data + offset, count) != 0)
                return std::unexpected("Self-updater DLL does not match the embedded DLL");
            offset += count;
        }
        return {};
    }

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

    std::expected<std::wstring, std::string> VolumePath(HANDLE file)
    {
        const auto count = GetFinalPathNameByHandleW(file, nullptr, 0, VOLUME_NAME_GUID);
        if (!count) return Error("Resolving the updater on a local volume");
        std::wstring name(count, L'\0');
        const auto length = GetFinalPathNameByHandleW(file, name.data(), count, VOLUME_NAME_GUID);
        if (!length) return Error("Resolving the updater on a local volume");
        if (length >= count) return std::unexpected("Updater path changed during resolution");
        name.resize(length);
        if (!name.starts_with(L"\\\\?\\Volume{") || name.find(L"}\\") == std::wstring::npos)
            return std::unexpected("Self-update requires a canonical local volume path");
        return name;
    }

    std::expected<void, std::string> CheckFileType(HANDLE file, bool directory)
    {
        FILE_ATTRIBUTE_TAG_INFO info{};
        if (!GetFileInformationByHandleEx(file, FileAttributeTagInfo, &info, sizeof(info)))
            return Error("Inspecting the updater path");
        if ((info.FileAttributes & FILE_ATTRIBUTE_REPARSE_POINT) ||
            ((info.FileAttributes & FILE_ATTRIBUTE_DIRECTORY) != 0) != directory)
            return std::unexpected("Updater path contains a reparse point or an unexpected file type");
        return {};
    }

    bool IsTrustedOwner(PSID sid)
    {
        // Windows servicing owns some of the standard installation ancestors.
        static const auto trustedInstaller = []
        {
            PSID service = nullptr;
            ConvertStringSidToSidW(L"S-1-5-80-956008885-3418522649-1831038044-1853292631-2271478464", &service);
            return std::unique_ptr<void, LocalFreeDeleter>(service);
        }();
        return sid && (IsWellKnownSid(sid, WinBuiltinAdministratorsSid) || IsWellKnownSid(sid, WinLocalSystemSid) ||
                       (trustedInstaller && EqualSid(sid, trustedInstaller.get())));
    }

    std::expected<void, std::string> CheckProtectedAcl(HANDLE file, ACCESS_MASK extra)
    {
        PSECURITY_DESCRIPTOR raw = nullptr;
        PSID owner = nullptr;
        PACL acl = nullptr;
        const auto status = GetSecurityInfo(file, SE_FILE_OBJECT, OWNER_SECURITY_INFORMATION | DACL_SECURITY_INFORMATION,
                                            &owner, nullptr, &acl, nullptr, &raw);
        const std::unique_ptr<void, LocalFreeDeleter> descriptor(raw);
        if (status != ERROR_SUCCESS) return Error("Reading the updater path security descriptor", status);
        if (!acl || !IsTrustedOwner(owner))
            return std::unexpected("Elevated self-update requires an administrator-owned installation path");

        constexpr ACCESS_MASK changes = DELETE | WRITE_DAC | WRITE_OWNER |
                                        FILE_WRITE_EA | FILE_WRITE_ATTRIBUTES | GENERIC_WRITE | GENERIC_ALL;
        for (DWORD index = 0; index < acl->AceCount; ++index)
        {
            void* entry = nullptr;
            if (!GetAce(acl, index, &entry)) return Error("Reading updater path permissions");
            const auto* header = static_cast<const ACE_HEADER*>(entry);
            if (header->AceFlags & INHERIT_ONLY_ACE) continue;
            if (header->AceType == ACCESS_DENIED_ACE_TYPE) continue; // Do not rely on deny ACEs to establish trust.
            if (header->AceType != ACCESS_ALLOWED_ACE_TYPE)
                return std::unexpected("Cannot establish trust in the updater path's access rules");
            const auto* allow = static_cast<const ACCESS_ALLOWED_ACE*>(entry);
            if ((allow->Mask & (changes | extra)) && !IsTrustedOwner(const_cast<DWORD*>(&allow->SidStart)))
                return std::unexpected("Elevated self-update requires a path not writable by non-administrators");
        }
        return {};
    }

    // Work from the volume root down. A file share lock does not pin the names
    // of ancestors. Use the same no-reparse, volume-qualified path in the worker.
    std::expected<std::vector<UniqueHandle>, std::string> GuardDirectories(const std::wstring& name,
                                                                          bool requireProtected,
                                                                          bool includeLast)
    {
        std::vector<UniqueHandle> handles;
        const auto rootEnd = name.find(L"}\\") + 2;
        const auto lastSeparator = name.rfind(L'\\');
        auto end = rootEnd;
        while (end <= name.size())
        {
            const auto dir = name.substr(0, end);
            SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
            UniqueHandle handle(CreateFileW(dir.c_str(), FILE_LIST_DIRECTORY | FILE_READ_ATTRIBUTES |
                                            (requireProtected ? READ_CONTROL : 0), FILE_SHARE_READ | FILE_SHARE_WRITE,
                                            requireProtected ? nullptr : &inheritable, OPEN_EXISTING,
                                            FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
            if (!handle) return Error("Guarding an updater path directory");
            if (auto type = CheckFileType(handle.get(), true); !type) return std::unexpected(type.error());
            if (requireProtected)
            {
                const bool finalDirectory = includeLast ? end == name.size() :
                    lastSeparator == (end == rootEnd ? rootEnd - 1 : end);
                const auto mask = FILE_DELETE_CHILD |
                    (finalDirectory ? FILE_ADD_FILE | FILE_ADD_SUBDIRECTORY : 0);
                if (auto acl = CheckProtectedAcl(handle.get(), mask); !acl) return std::unexpected(acl.error());
            }
            handles.push_back(std::move(handle));
            if (end == name.size()) break;
            const auto next = name.find(L'\\', end + (end == rootEnd ? 0 : 1));
            if (next == std::wstring::npos && !includeLast) break;
            end = next == std::wstring::npos ? name.size() : next;
        }
        return handles;
    }

    struct ProtectedImage
    {
        std::wstring path;
        UniqueHandle file;
        std::vector<UniqueHandle> directories;
    };

    std::expected<ProtectedImage, std::string> ProtectRunningImage(const std::filesystem::path& path)
    {
        const UniqueHandle initial(CreateFileW(path.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                               nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!initial) return Error("Opening the installed updater image");
        const auto name = VolumePath(initial.get());
        if (!name) return std::unexpected(name.error());
        auto dirs = GuardDirectories(*name, true, false);
        if (!dirs) return std::unexpected(dirs.error());
        UniqueHandle file(CreateFileW(name->c_str(), GENERIC_READ | FILE_EXECUTE | READ_CONTROL, FILE_SHARE_READ,
                                     nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!file) return Error("Guarding the installed updater image");
        if (auto type = CheckFileType(file.get(), false); !type) return std::unexpected(type.error());
        if (auto acl = CheckProtectedAcl(file.get(), FILE_WRITE_DATA | FILE_APPEND_DATA); !acl)
            return std::unexpected(acl.error());

        // A filename comparison cannot identify the mapped EXE after a rename.
        // Query Windows for identity with the file behind our process image.
        using QueryProcess = NTSTATUS (NTAPI*)(HANDLE, PROCESSINFOCLASS, PVOID, ULONG, PULONG);
        const auto nt = GetModuleHandleW(L"ntdll.dll");
        const auto query = nt ? reinterpret_cast<QueryProcess>(GetProcAddress(nt, "NtQueryInformationProcess")) : nullptr;
        HANDLE image = file.get();
        constexpr auto imageFileMapping = static_cast<PROCESSINFOCLASS>(44); // ProcessImageFileMapping
        if (!query || query(GetCurrentProcess(), imageFileMapping, &image, sizeof(image), nullptr) != 0)
            return std::unexpected("The installed updater path is not the running image");

        return ProtectedImage{*name, std::move(file), std::move(*dirs)};
    }

    std::expected<std::wstring, std::string> SystemVolumeDosPath(const std::wstring& name)
    {
        wchar_t windows[MAX_PATH]{};
        const auto length = GetSystemWindowsDirectoryW(windows, ARRAYSIZE(windows));
        if (length < 3 || length >= ARRAYSIZE(windows) || windows[1] != L':' || windows[2] != L'\\')
            return std::unexpected("Could not resolve the system drive for elevated self-update");
        const UniqueHandle systemRoot(CreateFileW(L"\\\\?\\GLOBALROOT\\SystemRoot\\", FILE_READ_ATTRIBUTES,
                                                   FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr,
                                                   OPEN_EXISTING, FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!systemRoot) return Error("Opening the global Windows root");
        const auto volume = VolumePath(systemRoot.get());
        if (!volume) return std::unexpected(volume.error());
        const auto prefix = volume->find(L"}\\") + 1;
        if (name.size() <= prefix || CompareStringOrdinal(name.data(), static_cast<int>(prefix), volume->data(),
                                 static_cast<int>(prefix), TRUE) != CSTR_EQUAL)
            return std::unexpected("Elevated self-update requires an installation on the system drive");
        // ShellExecuteEx cannot reliably start an EXE using a volume GUID.
        // Only use the OS system drive (never mapped/substituted caller drives),
        // and confirm that the shell spelling resolves to the same pinned file.
        auto dos = std::wstring(windows, 2) + name.substr(prefix);
        if (dos.size() >= MAX_PATH) return std::unexpected("The elevated updater path is too long for the shell");
        const UniqueHandle alias(CreateFileW(dos.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                              nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!alias) return Error("Confirming the system drive updater path");
        const auto actual = VolumePath(alias.get());
        if (!actual) return std::unexpected(actual.error());
        if (CompareStringOrdinal(actual->c_str(), -1, name.c_str(), -1, TRUE) != CSTR_EQUAL)
            return std::unexpected("The system drive updater path resolved to a different file");
        return dos;
    }

    std::wstring HandleArgument(HANDLE handle) { return std::to_wstring(reinterpret_cast<UINT_PTR>(handle)); }

    // Quote each argv element when reserializing the elevated command line.
    std::wstring QuoteWide(std::wstring_view arg)
    {
        std::wstring result(1, L'"');
        size_t slashes = 0;
        for (const auto c : arg)
        {
            if (c == L'\\') { ++slashes; continue; }
            result.append(c == L'"' ? 2 * slashes + 1 : slashes, L'\\');
            result += c;
            slashes = 0;
        }
        result.append(2 * slashes, L'\\');
        return result + L'"';
    }

    std::expected<void, std::string> LaunchWorker(const std::wstring& runDll, const std::wstring& module,
                                                  const std::wstring& original, const std::wstring& arguments,
                                                  HANDLE adsGuard, std::vector<HANDLE> inherited)
    {
        // rundll32 does not handle the extended-length spelling of a volume
        // GUID path. Its Win32 device spelling names the same volume without
        // falling back to a potentially remapped drive letter.
        if (!module.starts_with(L"\\\\?\\Volume{"))
            return std::unexpected("The updater DLL path is not volume-qualified");
        auto workerModule = module;
        workerModule[2] = L'.';
        const UniqueHandle alias(CreateFileW(workerModule.c_str(), FILE_READ_ATTRIBUTES,
                                             FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!alias) return Error("Opening the updater DLL through its worker path");
        const auto actualModule = VolumePath(alias.get());
        if (!actualModule) return std::unexpected(actualModule.error());
        if (*actualModule != module)
            return std::unexpected("The updater worker path did not resolve to the guarded DLL");

        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        const UniqueHandle ready(CreateEventW(&inheritable, TRUE, FALSE, nullptr));
        if (!ready) return Error("Creating the updater readiness event");
        const UniqueHandle proceed(CreateEventW(&inheritable, TRUE, FALSE, nullptr));
        if (!proceed) return Error("Creating the updater authorization event");
        HANDLE parentHandle = nullptr;
        if (!DuplicateHandle(GetCurrentProcess(), GetCurrentProcess(), GetCurrentProcess(), &parentHandle,
                             SYNCHRONIZE, TRUE, 0))
            return Error("Sharing the updater parent process with the worker");
        const UniqueHandle parent(parentHandle);
        inherited.push_back(ready.get());
        inherited.push_back(proceed.get());
        inherited.push_back(parent.get());

        SIZE_T bytes = 0;
        InitializeProcThreadAttributeList(nullptr, 1, 0, &bytes);
        if (!bytes) return Error("Sizing the updater process attributes");
        const std::unique_ptr<void, decltype(&_aligned_free)> storage(
            _aligned_malloc(bytes, MEMORY_ALLOCATION_ALIGNMENT), &_aligned_free);
        if (!storage) return std::unexpected("Could not allocate updater process attributes");
        auto* attrs = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(storage.get());
        if (!InitializeProcThreadAttributeList(attrs, 1, 0, &bytes)) return Error("Initializing updater process attributes");
        const auto cleanup = sg::make_scope_guard([&] { DeleteProcThreadAttributeList(attrs); });
        if (!UpdateProcThreadAttribute(attrs, 0, PROC_THREAD_ATTRIBUTE_HANDLE_LIST, inherited.data(),
                                       inherited.size() * sizeof(HANDLE), nullptr, nullptr))
            return Error("Restricting inherited updater handles");

        // The helper path, target and inherited capabilities are positional,
        // before any manifest-derived arguments. The DLL never accepts path or
        // handle overrides as options.
        std::wstring command = QuoteWide(runDll) + L" " + QuoteWide(workerModule) + L",PerformUpdate " +
            QuoteWide(original) + L" " + HandleArgument(parent.get()) + L" " + HandleArgument(ready.get()) + L" " +
            HandleArgument(proceed.get()) + L" " + HandleArgument(adsGuard) + arguments;
        const auto working = std::filesystem::path(runDll).parent_path();
        STARTUPINFOEXW startup{};
        startup.StartupInfo.cb = sizeof(startup);
        startup.StartupInfo.dwFlags = STARTF_USESHOWWINDOW;
        startup.StartupInfo.wShowWindow = SW_HIDE;
        startup.lpAttributeList = attrs;
        PROCESS_INFORMATION process{};
        if (!CreateProcessW(runDll.c_str(), command.data(), nullptr, nullptr, TRUE,
                            EXTENDED_STARTUPINFO_PRESENT | CREATE_NO_WINDOW, nullptr, working.c_str(),
                            &startup.StartupInfo, &process))
            return Error("Starting the updater worker");
        const UniqueHandle child(process.hProcess), thread(process.hThread);
        const HANDLE waits[]{child.get(), ready.get()};
        switch (WaitForMultipleObjects(ARRAYSIZE(waits), waits, FALSE, ReadyTimeoutMs))
        {
        case WAIT_OBJECT_0 + 1:
            if (!SetEvent(proceed.get())) return Error("Authorizing the ready updater worker");
            return {};
        case WAIT_OBJECT_0: return std::unexpected("The updater worker exited before loading the DLL");
        case WAIT_TIMEOUT:
            // The child owns its own copies of the guard/lease. Cancellation
            // need not finish before we return to keep the delayed load safe.
            TerminateProcess(child.get(), ERROR_TIMEOUT);
            return std::unexpected("The updater worker did not report readiness in time");
        default:
        {
            const auto error = GetLastError();
            TerminateProcess(child.get(), error);
            return Error("Waiting for updater readiness", error);
        }
        }
    }

    struct StagedDll
    {
        std::wstring path;
        UniqueHandle lease;
    };

    std::expected<StagedDll, std::string> StageElevatedDll(EmbeddedUpdater resource)
    {
        const UniqueHandle root(CreateFileW(L"\\\\?\\GLOBALROOT\\SystemRoot\\", FILE_READ_ATTRIBUTES,
                                            FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
                                            FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        if (!root) return Error("Opening the system Windows directory");
        const auto name = VolumePath(root.get());
        if (!name) return std::unexpected(name.error());
        const auto directories = GuardDirectories(*name, true, true);
        if (!directories) return std::unexpected(directories.error());

        // There is no caller-controlled TEMP path, writable staging directory,
        // or separate directory to remove. The new file is private from its
        // creation, and the worker inherits its delete-on-close lease.
        PSECURITY_DESCRIPTOR raw = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:BAG:BAD:P(A;;FA;;;SY)(A;;FA;;;BA)", SDDL_REVISION_1, &raw, nullptr))
            return Error("Creating private updater DLL permissions");
        const std::unique_ptr<void, LocalFreeDeleter> descriptor(raw);
        SECURITY_ATTRIBUTES security{sizeof(security), raw, FALSE};
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            unsigned long long nonce = 0;
            if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce),
                                BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
                return std::unexpected("Could not generate an updater staging name");
            auto path = (std::filesystem::path(*name) / std::format(L"ViciusSelfUpdater-{:016x}.dll", nonce)).native();
            UniqueHandle writer(CreateFileW(path.c_str(), GENERIC_WRITE, 0, &security, CREATE_NEW,
                                           FILE_ATTRIBUTE_TEMPORARY, nullptr));
            if (!writer)
            {
                if (GetLastError() == ERROR_FILE_EXISTS) continue;
                return Error("Creating the private updater DLL");
            }
            bool leased = false;
            const auto removeOnFailure = sg::make_scope_guard([&]
            {
                if (!leased) { writer.reset(); DeleteFileW(path.c_str()); }
            });
            if (auto written = WriteEmbeddedUpdater(writer.get(), resource); !written)
                return std::unexpected(written.error());
            writer.reset();
            SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
            UniqueHandle lease(CreateFileW(path.c_str(), GENERIC_READ | DELETE, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                            &inheritable, OPEN_EXISTING, FILE_FLAG_DELETE_ON_CLOSE, nullptr));
            if (!lease) return Error("Opening the private updater DLL for auto-cleanup");
            // Normal rundll32 teardown unloads the module before it closes the
            // lease. Windows can refuse that deletion on abrupt termination if
            // the image is still mapped, so queue cleanup before starting it.
            const auto cleanupPath = SystemVolumeDosPath(path);
            if (!cleanupPath) return std::unexpected(cleanupPath.error());
            if (!MoveFileExW(cleanupPath->c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
                return Error("Scheduling fallback removal of the private updater DLL");
            leased = true;
            return StagedDll{std::move(path), std::move(lease)};
        }
        return std::unexpected("Could not reserve a private updater DLL name");
    }

    unsigned long long FileTimeValue(const FILETIME& time)
    {
        return (static_cast<unsigned long long>(time.dwHighDateTime) << 32) | time.dwLowDateTime;
    }

    std::expected<unsigned long long, std::string> ProcessStartTime(HANDLE process)
    {
        FILETIME created{}, exited{}, kernel{}, user{};
        if (!GetProcessTimes(process, &created, &exited, &kernel, &user)) return Error("Identifying the updater parent");
        return FileTimeValue(created);
    }

    template <typename T>
    bool ParseNumber(std::wstring_view value, T& result)
    {
        if (value.empty() || value.size() > 20 ||
            !std::ranges::all_of(value, [](wchar_t c) { return c >= L'0' && c <= L'9'; })) return false;
        const std::string ascii(value.begin(), value.end());
        const auto parsed = std::from_chars(ascii.data(), ascii.data() + ascii.size(), result);
        return parsed.ec == std::errc{} && parsed.ptr == ascii.data() + ascii.size() && result != 0;
    }

    std::expected<void, std::string> WaitForOrigin(DWORD pid, unsigned long long timestamp)
    {
        const auto deadline = GetTickCount64() + 30000;
        for (;;)
        {
            const auto now = GetTickCount64();
            if (now >= deadline) break;
            const UniqueHandle process(OpenProcess(SYNCHRONIZE | PROCESS_QUERY_LIMITED_INFORMATION, FALSE, pid));
            if (process)
            {
                const auto actual = ProcessStartTime(process.get());
                if (!actual) return std::unexpected(actual.error());
                if (*actual != timestamp) return {}; // PID reused; original has exited.
                const DWORD wait = WaitForSingleObject(process.get(), static_cast<DWORD>(deadline - now));
                if (wait == WAIT_OBJECT_0) return {};
                if (wait != WAIT_TIMEOUT) return Error("Waiting for the original updater process");
                break;
            }
            const auto error = GetLastError();
            if (error == ERROR_INVALID_PARAMETER) return {}; // Already exited.
            if (error != ERROR_ACCESS_DENIED) return Error("Opening the original updater process", error);
            // An over-the-shoulder UAC account may not have query rights on
            // the caller. Wait for disappearance rather than assuming it died.
            Sleep(100);
        }
        return std::unexpected("The original updater did not finish before elevated self-update");
    }
}

std::expected<void, std::string> models::InstanceConfig::ExtractSelfUpdater() const
{
    const auto resource = ReadEmbeddedUpdater(appInstance);
    if (!resource) return std::unexpected(resource.error());

    const auto ads = UpdaterStream(appPath);
    const UniqueHandle stream(CreateFileW(ads.c_str(), GENERIC_WRITE, 0, nullptr, CREATE_ALWAYS,
                                          FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!stream) return std::unexpected(winapi::GetLastErrorStdStr());
    return WriteEmbeddedUpdater(stream.get(), *resource);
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
    std::string arguments = std::format(" --silent --log-level {} --url {}",
                                        magic_enum::enum_name(spdlog::get_level()), QuoteArg(latestUrl));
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
    if (HasWritePermissions())
    {
        const auto runDll = SystemRundll32();
        if (!runDll) return std::unexpected("Failed to resolve rundll32.exe: " + runDll.error());
        const auto resource = ReadEmbeddedUpdater(appInstance);
        if (!resource) return std::unexpected(resource.error());
        const UniqueHandle initial(CreateFileW(appPath.c_str(), FILE_READ_ATTRIBUTES, FILE_SHARE_READ | FILE_SHARE_DELETE,
                                               nullptr, OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!initial) return Error("Locating the installed updater");
        const auto image = VolumePath(initial.get());
        if (!image) return std::unexpected(image.error());
        const auto module = UpdaterStream(*image);
        auto dirs = GuardDirectories(*image, false, false);
        if (!dirs) return std::unexpected(dirs.error());
        SECURITY_ATTRIBUTES inheritable{sizeof(inheritable), nullptr, TRUE};
        const UniqueHandle stream(CreateFileW(module.c_str(), GENERIC_READ, FILE_SHARE_READ, &inheritable,
                                             OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!stream) return Error("Guarding the updater DLL stream against write and delete");
        if (auto type = CheckFileType(stream.get(), false); !type) return std::unexpected(type.error());
        if (auto same = CheckEmbeddedUpdater(stream.get(), *resource); !same) return std::unexpected(same.error());
        std::vector<HANDLE> inherited{stream.get()};
        for (const auto& dir : *dirs) inherited.push_back(dir.get());
        return LaunchWorker(*runDll, module.native(), appPath.native(), *wideArgs, stream.get(), std::move(inherited));
    }

    // Never ask UAC to elevate rundll32 with an ADS argument. Elevate only
    // this installed image, and only from a path independently protected from
    // standard-user mutation in case the caller dies while UAC is pending.
    const auto self = ProtectRunningImage(appPath);
    if (!self) return std::unexpected(self.error());
    const auto shellPath = SystemVolumeDosPath(self->path);
    if (!shellPath) return std::unexpected(shellPath.error());
    const auto started = ProcessStartTime(GetCurrentProcess());
    if (!started) return std::unexpected(started.error());
    const auto parameters = std::format(L"{} {} {}{}", BootstrapSwitch, GetCurrentProcessId(), *started, *wideArgs);
    const auto working = std::filesystem::path(*shellPath).parent_path();
    TryDisplayUACDialog();
    SHELLEXECUTEINFOW info{};
    info.cbSize = sizeof(info);
    info.fMask = SEE_MASK_NOCLOSEPROCESS | SEE_MASK_NOASYNC;
    info.lpVerb = L"runas";
    info.lpFile = shellPath->c_str();
    info.lpParameters = parameters.c_str();
    info.lpDirectory = working.c_str();
    info.nShow = SW_HIDE;
    if (!ShellExecuteExW(&info)) return Error("Starting the elevated updater bootstrap");
    const UniqueHandle bootstrap(info.hProcess);
    if (!bootstrap) return std::unexpected("Windows did not return the elevated updater bootstrap process");
    return {};
}

std::optional<int> models::InstanceConfig::TryRunSelfUpdaterBootstrap(HINSTANCE instance)
{
    int count = 0;
    const std::unique_ptr<LPWSTR, LocalFreeDeleter> argv(CommandLineToArgvW(GetCommandLineW(), &count));
    if (!argv || count < 2 || std::wstring_view(argv.get()[1]) != BootstrapSwitch) return std::nullopt;

    const auto run = [&]() -> std::expected<void, std::string>
    {
        if (!instance) return std::unexpected("Could not restrict the elevated bootstrap's DLL search path");
        HANDLE token = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &token)) return Error("Opening the bootstrap token");
        const UniqueHandle tokenHandle(token);
        TOKEN_ELEVATION elevation{};
        DWORD received = 0;
        if (!GetTokenInformation(tokenHandle.get(), TokenElevation, &elevation, sizeof(elevation), &received))
            return Error("Checking the bootstrap elevation");
        if (!elevation.TokenIsElevated) return std::unexpected("The self-update bootstrap requires elevation");

        DWORD pid = 0;
        unsigned long long started = 0;
        if (count < 5 || !ParseNumber(argv.get()[2], pid) || !ParseNumber(argv.get()[3], started) ||
            pid == GetCurrentProcessId())
            return std::unexpected("Invalid self-update bootstrap arguments");
        std::wstring arguments;
        for (auto index = 4; index < count; ++index)
            arguments += L" " + QuoteWide(argv.get()[index]);

        std::wstring image(32768, L'\0');
        const auto length = GetModuleFileNameW(instance, image.data(), static_cast<DWORD>(image.size()));
        if (!length || length >= image.size()) return std::unexpected("Could not locate the running self-update bootstrap");
        image.resize(length);
        const auto self = ProtectRunningImage(image);
        if (!self) return std::unexpected(self.error());
        const auto target = SystemVolumeDosPath(self->path);
        if (!target) return std::unexpected(target.error());
        if (auto origin = WaitForOrigin(pid, started); !origin) return std::unexpected(origin.error());
        const auto resource = ReadEmbeddedUpdater(instance);
        if (!resource) return std::unexpected(resource.error());
        const auto runDll = SystemRundll32();
        if (!runDll) return std::unexpected(runDll.error());
        const auto stage = StageElevatedDll(*resource);
        if (!stage) return std::unexpected(stage.error());
        return LaunchWorker(*runDll, stage->path, *target, arguments, nullptr, {stage->lease.get()});
    };
    if (const auto result = run(); !result)
    {
        const auto message = ToWideArgument("Vicius: elevated self-update bootstrap failed: " + result.error() + "\n");
        if (message) OutputDebugStringW(message->c_str());
        return NV_E_EXTRACT_SELF_UPDATE;
    }
    return 0;
}

std::expected<void, std::string> models::InstanceConfig::ValidateMachineWideRegistrationPath() const
{
    const auto self = ProtectRunningImage(appPath);
    if (!self)
    {
        return std::unexpected(
            "Machine-wide registration requires an administrator-protected installation path: " + self.error());
    }

    const auto shellPath = SystemVolumeDosPath(self->path);
    if (!shellPath)
    {
        return std::unexpected(
            "Machine-wide registration requires an installation on the Windows system drive: " + shellPath.error());
    }

    return {};
}
