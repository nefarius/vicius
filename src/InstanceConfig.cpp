#include "pch.h"
#include "Common.h"
#include "Util.h"
#include "InstanceConfig.hpp"
#include "NAuthenticode.h"
#include "Raii.h"

#include <sddl.h>
#include <spdlog/sinks/base_sink.h>

namespace
{
    constexpr DWORD kTemporaryReadyWaitMs = 30000;

#if !defined(NV_FLAGS_NO_LOGGING)
    class AppendLogSink final : public spdlog::sinks::base_sink<std::mutex>
    {
    public:
        explicit AppendLogSink(winapi::UniqueHandle file) : file_(std::move(file)) {}

    private:
        void sink_it_(const spdlog::details::log_msg& message) override
        {
            spdlog::memory_buf_t line;
            formatter_->format(message, line);
            DWORD written = 0;
            if (line.size() > MAXDWORD ||
                !WriteFile(file_.get(), line.data(), static_cast<DWORD>(line.size()), &written, nullptr) ||
                written != line.size())
                spdlog::throw_spdlog_ex("Could not append to the updater log");
        }

        void flush_() override {} // WriteFile does not use a process-local stream buffer.

        winapi::UniqueHandle file_;
    };

    std::expected<spdlog::sink_ptr, std::string> OpenLogSink(const std::string& filename, bool truncate)
    {
        const auto path = ConvertAnsiToWide(filename);
        constexpr DWORD share = FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE;
        if (truncate)
        {
            const winapi::UniqueHandle reset(CreateFileW(path.c_str(), GENERIC_WRITE, share, nullptr,
                                                        CREATE_ALWAYS, FILE_ATTRIBUTE_NORMAL, nullptr));
            if (!reset) return std::unexpected(winapi::GetLastErrorStdStr());
        }
        // An append-only handle makes EOF selection part of each write. MSVC's
        // CRT append mode seeks separately and can overwrite the other process.
        winapi::UniqueHandle file(CreateFileW(path.c_str(), FILE_APPEND_DATA, share, nullptr, OPEN_ALWAYS,
                                             FILE_ATTRIBUTE_NORMAL, nullptr));
        if (!file) return std::unexpected(winapi::GetLastErrorStdStr());
        return std::make_shared<AppendLogSink>(std::move(file));
    }
#endif

    std::string PathForLog(const std::filesystem::path& path)
    {
        const auto text = path.u8string();
        return {text.begin(), text.end()};
    }

    std::expected<std::pair<std::string_view, std::string_view>, std::string> ParseAdditionalHeader(
        std::string_view argument)
    {
        const auto separator = argument.find('=');
        if (separator == std::string_view::npos || separator == 0)
            return std::unexpected("expected NAME=VALUE");

        const auto name = argument.substr(0, separator);
        const auto value = argument.substr(separator + 1);
        const auto isToken = [](unsigned char c)
        {
            return (c >= '0' && c <= '9') || (c >= 'A' && c <= 'Z') || (c >= 'a' && c <= 'z') ||
                std::string_view("!#$%&'*+-.^_`|~").find(c) != std::string_view::npos;
        };
        if (!std::ranges::all_of(name, isToken) ||
            std::ranges::any_of(value, [](unsigned char c) { return (c < 0x20 && c != '\t') || c == 0x7f; }))
            return std::unexpected("invalid header characters");

        return std::pair{name, value};
    }

    std::wstring QuoteWideArgument(std::wstring_view arg)
    {
        std::wstring result(1, L'"');
        size_t backslashes = 0;
        for (const wchar_t c : arg)
        {
            if (c == L'\\')
            {
                ++backslashes;
                continue;
            }
            result.append(c == L'"' ? 2 * backslashes + 1 : backslashes, L'\\');
            result += c;
            backslashes = 0;
        }
        result.append(2 * backslashes, L'\\');
        result += L'"';
        return result;
    }

    std::expected<std::filesystem::path, std::string> CreatePrivateUpdaterDirectory()
    {
        std::error_code ec;
        const auto temporaryRoot = std::filesystem::temp_directory_path(ec);
        if (ec)
            return std::unexpected(std::format("Could not resolve the temporary directory: {}", ec.message()));
        const auto root = std::filesystem::canonical(temporaryRoot, ec);
        if (ec)
            return std::unexpected(std::format("Could not resolve the temporary directory: {}", ec.message()));

        HANDLE rawToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken))
            return std::unexpected(std::format("OpenProcessToken failed: {}", winapi::GetLastErrorStdStr()));
        const winapi::UniqueHandle token(rawToken);
        DWORD length = 0;
        if (GetTokenInformation(token.get(), TokenUser, nullptr, 0, &length) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER || length < sizeof(TOKEN_USER))
            return std::unexpected("Could not determine the size of the current user SID");
        std::vector<BYTE> buffer(length);
        if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), length, &length))
            return std::unexpected(std::format("GetTokenInformation failed: {}", winapi::GetLastErrorStdStr()));
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid, &sid))
            return std::unexpected(std::format("ConvertSidToStringSidW failed: {}", winapi::GetLastErrorStdStr()));
        const auto freeSid = sg::make_scope_guard([sid]() noexcept { LocalFree(sid); });

        // Protect the DACL from inheritance and grant access only to this user and SYSTEM.
        const auto acl = std::format(L"D:P(A;OICI;FA;;;SY)(A;OICI;FA;;;{})", sid);
        PSECURITY_DESCRIPTOR descriptor = nullptr;
        if (!ConvertStringSecurityDescriptorToSecurityDescriptorW(acl.c_str(), SDDL_REVISION_1, &descriptor, nullptr))
            return std::unexpected(std::format("Could not build the temporary directory ACL: {}", winapi::GetLastErrorStdStr()));
        const auto freeDescriptor = sg::make_scope_guard([descriptor]() noexcept { LocalFree(descriptor); });
        SECURITY_ATTRIBUTES security{sizeof(SECURITY_ATTRIBUTES), descriptor, FALSE};

        const winapi::UniqueHandle rootHandle(CreateFileW(root.c_str(), FILE_READ_ATTRIBUTES,
            FILE_SHARE_READ | FILE_SHARE_WRITE | FILE_SHARE_DELETE, nullptr, OPEN_EXISTING,
            FILE_FLAG_BACKUP_SEMANTICS, nullptr));
        DWORD volumeFlags = 0;
        if (!rootHandle || !GetVolumeInformationByHandleW(rootHandle.get(), nullptr, 0, nullptr, nullptr,
                                                        &volumeFlags, nullptr, 0))
            return std::unexpected(std::format("Could not inspect the temporary volume: {}", winapi::GetLastErrorStdStr()));
        if (!(volumeFlags & FILE_PERSISTENT_ACLS))
            return std::unexpected("The temporary volume does not support private directories");

        for (int attempt = 0; attempt < 4; ++attempt)
        {
            GUID id{};
            wchar_t name[39]{};
            constexpr int nameSize = static_cast<int>(std::size(name));
            if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, name, nameSize) != nameSize)
                return std::unexpected("Could not generate a unique temporary updater directory name");
            auto directory = root / (std::wstring(L"Vicius-updater-") + name);
            if (CreateDirectoryW(directory.c_str(), &security))
                return directory;
            const auto error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS)
                return std::unexpected(std::format("Could not create the temporary updater directory: {}",
                                                   winapi::GetLastErrorStdStr(error)));
        }
        return std::unexpected("Could not reserve a unique temporary updater directory");
    }

    void ScheduleTemporaryRemoval(const std::filesystem::path& path)
    {
        if (!MoveFileExW(path.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
        {
            const auto error = GetLastError();
            if (error != ERROR_FILE_NOT_FOUND && error != ERROR_PATH_NOT_FOUND)
                spdlog::warn("Could not schedule removal of {}: {}", PathForLog(path), winapi::GetLastErrorStdStr(error));
        }
    }

    void CleanTemporaryDirectory(const std::filesystem::path& directory)
    {
        if (directory.empty())
            return;
        // This is a per-run directory. Never recurse or remove its parent.
        std::error_code ec;
        std::filesystem::remove(directory, ec);
        if (ec)
        {
            spdlog::warn("Could not remove temporary directory {}: {}", PathForLog(directory), ec.message());
            ScheduleTemporaryRemoval(directory);
        }
    }

    void CleanTemporaryFile(const std::filesystem::path& file)
    {
        std::error_code ec;
        std::filesystem::remove(file, ec);
        if (ec)
        {
            spdlog::warn("Could not remove temporary file {}: {}", PathForLog(file), ec.message());
            ScheduleTemporaryRemoval(file);
        }
    }

    std::expected<std::string, std::string> HashFileContents(const std::filesystem::path& path)
    {
        return crypto::HashFile(path, models::ChecksumAlgorithm::SHA256);
    }
}

models::InstanceConfig::InstanceConfig(HINSTANCE hInstance, argh::parser& cmdl,
                                       const std::vector<std::string>& headerArgs, PDWORD abortError)
    : appInstance(hInstance)
{
    //
    // Initialize everything in here that depends on CLI arguments, the environment and a potential configuration file
    //

#pragma region Logging

    //
    // Setup logger
    //

#if !defined(NV_FLAGS_NO_LOGGING)
    const auto logLevel = magic_enum::enum_cast<spdlog::level::level_enum>(cmdl(NV_CLI_PARAM_LOG_LEVEL).str());

    auto debugSink = std::make_shared<spdlog::sinks::msvc_sink_mt>(false);
    debugSink->set_level(logLevel.has_value() ? logLevel.value() : spdlog::level::info);

    std::shared_ptr<spdlog::logger> logger;

    try
    {
        if (cmdl({NV_CLI_PARAM_LOG_TO_FILE}))
        {
            const auto logFilename = cmdl({NV_CLI_PARAM_LOG_TO_FILE}).str();
            // A temporary child inherits the parent's log path and must not truncate it.
            const bool truncateLog = !cmdl[ {NV_CLI_TEMPORARY} ];
            if (auto fileSink = OpenLogSink(logFilename, truncateLog))
            {
                (*fileSink)->set_level(logLevel.value_or(spdlog::level::info));
                logger = std::make_shared<spdlog::logger>(spdlog::logger(NV_LOGGER_NAME, {debugSink, *fileSink}));
            }
            else
            {
                logger = std::make_shared<spdlog::logger>(NV_LOGGER_NAME, debugSink);
                logger->warn("Could not open updater log: {}", fileSink.error());
            }
        }
        else
        {
            logger = std::make_shared<spdlog::logger>(NV_LOGGER_NAME, debugSink);
        }
    }
    catch (...)
    {
        // fallback action; user might have specified an invalid path
        logger = std::make_shared<spdlog::logger>(NV_LOGGER_NAME, debugSink);
    }

    // override log level, if provided by CLI
    if (logLevel.has_value())
    {
        logger->set_level(logLevel.value());
        logger->flush_on(logLevel.value());
    }
    else
    {
        logger->set_level(spdlog::level::info);
        logger->flush_on(spdlog::level::info);
    }

    set_default_logger(logger);
#endif

#pragma endregion

    this->overrideSuccessCode = static_cast<bool>(cmdl({NV_CLI_PARAM_OVERRIDE_OK}) >> this->overriddenSuccessCode);

    spdlog::debug("Initializing updater instance (PID: {})", GetCurrentProcessId());

    //
    // Defaults and embedded stuff
    //

    this->isSilent = cmdl[ {NV_CLI_BACKGROUND} ] || cmdl[ {NV_CLI_SILENT} ] || cmdl[ {NV_CLI_AUTOSTART} ]
                  || cmdl[ {NV_CLI_SILENT_UPDATE} ];
    this->ignorePostponePeriod = cmdl[ {NV_CLI_IGNORE_POSTPONE} ];

#if !defined(NV_FLAGS_NO_SERVER_URL_RESOURCE)
    // grab our backend URL from string resource
    std::string idsServerUrl(NV_API_URL_MAX_CHARS, '\0');
    if (const int length = LoadStringA(hInstance, IDS_STRING_SERVER_URL, idsServerUrl.data(), NV_API_URL_MAX_CHARS);
        length > 0)
    {
        serverUrlTemplate.assign(idsServerUrl.data(), static_cast<size_t>(length));
    }
    else
    {
#endif
    // fallback to compiled-in value
    this->serverUrlTemplate = NV_API_URL_TEMPLATE;
#if !defined(NV_FLAGS_NO_SERVER_URL_RESOURCE)
    }
#endif

#if !defined(NDEBUG)
    if (cmdl({NV_CLI_PARAM_SERVER_URL}))
    {
        this->serverUrlTemplate = cmdl(NV_CLI_PARAM_SERVER_URL).str();
    }
#endif

    spdlog::debug("serverUrlTemplate = {}", this->serverUrlTemplate);
    spdlog::debug("fallbackServerUrlTemplates.has_value() = {}", this->fallbackServerUrlTemplates.has_value());
    spdlog::debug("fallbackServerUrlTemplates.size() = {}",
                  this->fallbackServerUrlTemplates.has_value() ? this->fallbackServerUrlTemplates.value().size() : 0);

    // optional update channel
    if (cmdl({NV_CLI_PARAM_CHANNEL}))
    {
        this->channel = cmdl(NV_CLI_PARAM_CHANNEL).str();
    }

    spdlog::debug("channel = `{}`", channel);

    this->appPath = util::GetImageBasePathW();
    spdlog::debug("appPath = {}", PathForLog(appPath));

    //
    // Main module checks
    // 

    const std::wregex renamingIssuePattern(LR"((\.exe){2,}$)", std::regex_constants::icase);

    /*
     * Catches a common issue with renaming the file thanks to Windows
     * Explorers' idiotic default settings of hiding the file extension
     **/
    if (std::regex_match(this->appPath.native(), renamingIssuePattern))
    {
        spdlog::error("Mangled module name detected (appPath: {})", PathForLog(appPath));
        if (abortError)
        {
            *abortError = NV_E_INVALID_MODULE_NAME;
        }
        return;
    }

    if (cmdl({NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE}))
    {
        HANDLE appHandle{};
        // A HANDLE is a pointer; cast it to a non-pointer type to make the command line parser to treat the input as decimal
        cmdl(NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE) >> reinterpret_cast<uintptr_t&>(appHandle);
        if (!appHandle)
        {
            spdlog::error("No handle or 0 passed to {}", NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE);
        }
        else if (appHandle == GetCurrentProcess())
        {
            spdlog::error(
                "Pseudo-handle (e.g. from GetCurrentProcess()) passed to {}; use DuplicateHandle() with bInheritHandle set",
                NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE);
        }
        else if (!GetProcessId(appHandle))
        {
            spdlog::error(
                "Value {} passed to {} was not a valid HANDLE; use DuplicateHandle() with bInheritHandle set. If you "
                "passed a PID, use OpenProcess(). Error: {:#010x}",
                reinterpret_cast<uintptr_t>(appHandle),
                NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE,
                static_cast<uint32_t>(GetLastError())
                );
        }
        else
        {
            this->terminateProcessBeforeUpdate = appHandle;
            spdlog::debug("Will terminate process with PID {} if there is an update", GetProcessId(appHandle));
        }
    }

#pragma region Temporary child process launch verification

    // Authenticate against the live parent before loading configuration. A failed check must
    // not fall back to the temp directory's sidecar or the compiled-in server URL.
    if (cmdl[ {NV_CLI_TEMPORARY} ])
    {
        const auto failHandoff = [&](const std::string& message)
        {
            spdlog::error("{}", message);
            if (abortError)
            {
                *abortError = NV_E_TEMPORARY_HANDOFF;
            }
        };

        if (!cmdl({NV_CLI_PARAM_TEMPORARY_READY_EVENT}))
        {
            failHandoff(std::format("Temporary copy is missing {}", NV_CLI_PARAM_TEMPORARY_READY_EVENT));
            return;
        }

        HANDLE readyEvent{};
        cmdl(NV_CLI_PARAM_TEMPORARY_READY_EVENT) >> reinterpret_cast<uintptr_t&>(readyEvent);
        if (!readyEvent || WaitForSingleObject(readyEvent, 0) == WAIT_FAILED)
        {
            failHandoff(std::format("Value {} passed to {} is not a valid inherited event handle",
                                    reinterpret_cast<uintptr_t>(readyEvent),
                                    NV_CLI_PARAM_TEMPORARY_READY_EVENT));
            return;
        }
        this->temporaryReadyEvent = readyEvent;

        const auto parentProcessId = nefarius::winapi::GetParentProcessID(GetCurrentProcessId());
        spdlog::debug("parentProcessId = {}", parentProcessId.value_or(0));

        const winapi::UniqueHandle parent(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE,
                                                      parentProcessId.value_or(0)));
        std::wstring parentPath(32768, L'\0');
        DWORD parentPathLength = static_cast<DWORD>(parentPath.size());
        if (!parent || !QueryFullProcessImageNameW(parent.get(), 0, parentPath.data(), &parentPathLength))
        {
            failHandoff(std::format("Temporary copy could not resolve its live parent process: {}",
                                    winapi::GetLastErrorStdStr()));
            return;
        }

        parentPath.resize(parentPathLength);
        const auto parentImage = std::filesystem::path(parentPath);
        const auto parentHash = HashFileContents(parentImage);
        if (!parentHash)
        {
            failHandoff(parentHash.error());
            return;
        }

        const auto currentHash = HashFileContents(appPath);
        if (!currentHash)
        {
            failHandoff(currentHash.error());
            return;
        }

        spdlog::debug("Hashes LHS {} vs. RHS {}", *parentHash, *currentHash);
        if (!util::icompare(*parentHash, *currentHash))
        {
            failHandoff(std::format("Parent SHA256 {} did not match current SHA256 {}", *parentHash, *currentHash));
            return;
        }

        this->parentAppPath = parentImage;
        this->isTemporaryCopy = true;
        spdlog::info("Temporary copy verified against parent {}", PathForLog(*parentAppPath));
    }

    spdlog::debug("isTemporaryCopy = {}", this->isTemporaryCopy);

#pragma endregion

    try
    {
        const auto fileVersion = util::GetVersionFromFile(appPath);
        if (const std::string suffix = NV_CUSTOM_VERSION_SUFFIX; suffix.empty())
        {
            // Keeps the 4th (revision) segment that GetVersionFromFile stashes as build metadata.
            appVersion = fileVersion;
        }
        else
        {
            // Custom suffix is a SemVer pre-release or build tail on the numeric core.
            // Keep the Win32 revision (already in build metadata) so distinct builds
            // do not compare equal after suffixing.
            const std::string& revision = fileVersion.build_meta();
            std::string suffixed;
            if (suffix.starts_with("+"))
            {
                suffixed = revision.empty()
                             ? std::format("{}.{}.{}{}", fileVersion.major(), fileVersion.minor(), fileVersion.patch(),
                                           suffix)
                             : std::format("{}.{}.{}+{}.{}", fileVersion.major(), fileVersion.minor(), fileVersion.patch(),
                                           revision, suffix.substr(1));
            }
            else
            {
                suffixed = std::format("{}.{}.{}{}", fileVersion.major(), fileVersion.minor(), fileVersion.patch(), suffix);
                if (!revision.empty())
                {
                    suffixed += std::format("+{}", revision);
                }
            }
            util::toSemVerCompatible(suffixed);
            appVersion = semver::version::parse(suffixed);
        }
    }
    catch (const std::exception& e)
    {
        spdlog::error("Failed to determine app version from {}: {}", PathForLog(appPath), e.what());
        appVersion = semver::version{0, 0, 0};
    }
    spdlog::debug("appVersion = {}", appVersion.str());

    appFilename = ConvertWideToANSI(appPath.stem().native());
    spdlog::debug("appFilename = {}", appFilename);

    filenameRegex = NV_FILENAME_REGEX;
    spdlog::debug("filenameRegex = {}", filenameRegex);

    authority = Authority::Remote;
    spdlog::debug("authority = {}", magic_enum::enum_name(authority));

    // parse optional additional HTTP headers
    for (const auto& param : headerArgs)
    {
        const auto header = ParseAdditionalHeader(param);
        if (!header)
        {
            spdlog::warn("Ignoring --add-header argument: {}", header.error());
            continue;
        }
        additionalHeaders.emplace(std::string(header->first), std::string(header->second));
    }

    //
    // Capture the updater's own Authenticode signature (used for FromUpdaterBinary publisher pinning).
    // We do NOT pass WTD_LIFETIME_SIGNING_FLAG so that time-stamped certs remain valid after expiry.
    //
    if (const auto cert = crypto::VerifyAuthenticode(appPath); cert)
    {
        if (auto info = crypto::ExtractSignatureInformation(cert->get()); info)
        {
            appCertInfo = std::move(*info);
            isUpdaterSigned = true;
        }
        else
            spdlog::warn("Could not read the updater's verified signing certificate: {}", info.error());
    }
    else if (crypto::IsUnsignedAuthenticodeStatus(cert.error()))
        spdlog::info("Updater executable is unsigned; FromUpdaterBinary pinning is unavailable");
    else
        spdlog::warn("Updater executable signature validation returned {:#x}",
                     static_cast<unsigned long>(cert.error()));

    //
    // Merge from config file, if available
    //

#if !defined(NV_FLAGS_NO_CONFIG_FILE)
    auto configFile = parentAppPath.value_or(appPath);
    configFile.replace_extension(L".json");

    if (exists(configFile))
    {
        std::ifstream configFileStream(configFile);

        try
        {
            json data = json::parse(configFileStream);

            //
            // Override defaults, if specified
            //

            serverUrlTemplate = data.value("/instance/serverUrlTemplate"_json_pointer, serverUrlTemplate);
            const auto fallbackUrlsKey = "/instance/fallbackServerUrlTemplates"_json_pointer;
            if (data.contains(fallbackUrlsKey) && !data.at(fallbackUrlsKey).is_null())
            {
                fallbackServerUrlTemplates = data.at(fallbackUrlsKey).get<std::vector<std::string>>();
            }
            filenameRegex = data.value("/instance/filenameRegex"_json_pointer, filenameRegex);
            authority = data.value("/instance/authority"_json_pointer, authority);

            if (data.contains("/instance/stateId"_json_pointer))
            {
                try
                {
                    auto parsed = data.at("/instance/stateId"_json_pointer).get<std::string>();
                    if (!parsed.empty())
                    {
                        stateId = std::move(parsed);
                        spdlog::info("Using configured stateId for persisted user state");
                    }
                }
                catch (const std::exception& e)
                {
                    spdlog::error("Failed to parse instance.stateId: {}", e.what());
                }
            }

            // CLI arg takes priority
            const auto channelKey = "/instance/channel"_json_pointer;
            if (channel.empty() && data.contains(channelKey) && !data.at(channelKey).is_null())
            {
                channel = data.at(channelKey).get<std::string>();
            }

            // Network resilience settings
            const auto networkKey = "/instance/network"_json_pointer;
            if (data.contains(networkKey) && !data.at(networkKey).is_null())
            {
                try
                {
                    network = data.at(networkKey).get<NetworkConfig>();
                    spdlog::info("Network config loaded: proxyMode={}, dohUrl={}, pinnedHosts={}",
                                 magic_enum::enum_name(network->proxyMode),
                                 network->dohUrl.empty() ? "(none)" : network->dohUrl,
                                 network->pinnedHosts.size());
                }
                catch (const std::exception& e)
                {
                    spdlog::error("Failed to parse instance.network: {}", e.what());
                }
            }

            // populate shared config first either from JSON file or with built-in defaults
            if (data.contains("shared"))
            {
                merged = data[ "shared" ].get<MergedConfig>();
            }
        }
        catch (...)
        {
            // invalid config, too bad
            spdlog::error("Couldn't deserialize contents of {}", PathForLog(configFile));
        }

        configFileStream.close();
    }
    else
    {
        spdlog::info("No local configuration found at {}", PathForLog(configFile));
    }
#endif

    spdlog::debug("state identity hash = {}", GetStateIdentityHash());

    this->forceLocalVersion = static_cast<bool>(cmdl({NV_CLI_PARAM_FORCE_LOCAL_VERSION}));

    // Strict verification: checksum required, Authenticode required, publisher pin must match
    this->strictVerification = static_cast<bool>(cmdl[{NV_CLI_STRICT_VERIFICATION}]);
    if (this->strictVerification)
    {
        spdlog::info("Strict verification mode is ACTIVE");
        // Strict mode implies Required signature verification mode if not already set higher
        if (merged.signatureVerificationMode == SignatureVerificationMode::WhenPresent ||
            merged.signatureVerificationMode == SignatureVerificationMode::Disabled)
        {
            merged.signatureVerificationMode = SignatureVerificationMode::Required;
        }
        if (merged.signaturePolicy == SignatureComparisonPolicy::Relaxed)
        {
            merged.signaturePolicy = SignatureComparisonPolicy::Strict;
        }
    }

    if (this->forceLocalVersion)
    {
        // Takes priority over config file; intended for manual debugging/fixing stuff
        merged.detectionMethod = ProductVersionDetectionMethod::FixedVersion;
        merged.detection = FixedVersionConfig{cmdl(NV_CLI_PARAM_FORCE_LOCAL_VERSION).str()};
    }
    else if (cmdl({NV_CLI_PARAM_LOCAL_VERSION}) && merged.detectionMethod == ProductVersionDetectionMethod::Invalid)
    {
        // Config files take priority; intended for use when launched by an application
        merged.detectionMethod = ProductVersionDetectionMethod::FixedVersion;
        merged.detection = FixedVersionConfig{cmdl(NV_CLI_PARAM_LOCAL_VERSION).str()};
    }

    // avoid accidental fork bomb :P
    if (this->isTemporaryCopy) this->merged.runAsTemporaryCopy = false;

    //
    // File name extraction
    //

    try
    {
        const std::regex productRegex(filenameRegex, std::regex_constants::icase);
        std::smatch match;
        if (!std::regex_search(appFilename, match, productRegex))
        {
            spdlog::info("Regex {} didn't match anything on {}", filenameRegex, appFilename);
        }
        else if (match.size() == 3)
        {
            manufacturer = match[ 1 ];
            product = match[ 2 ];

            spdlog::info("Extracted manufacturer {} and product {} values", manufacturer, product);
        }
        else
        {
            spdlog::warn("Unexpected match size using regex {} on {}", filenameRegex, appFilename);
        }
    }
    catch (const std::regex_error& e)
    {
        spdlog::warn("Invalid instance.filenameRegex; using the updater filename: {}", e.what());
    }

    // first try to build "manufacturer/product", then "manufacturer/product/channel" and
    // then use filename as fallback if extraction via regex didn't yield any results
    tenantSubPath = (!manufacturer.empty() && !product.empty())
                        ? channel.empty()
                              ? std::format("{}/{}", manufacturer, product)
                              : std::format("{}/{}/{}", manufacturer, product, channel)
                        : channel.empty()
                        ? appFilename
                        : std::format("{}/{}", channel, appFilename);
    spdlog::debug("tenantSubPath = {}", tenantSubPath);

    try
    {
        updateRequestUrl = std::vformat(serverUrlTemplate, std::make_format_args(tenantSubPath));
    }
    catch (const std::format_error& e)
    {
        spdlog::error("Invalid instance.serverUrlTemplate: {}", e.what());
        if (abortError)
            *abortError = isTemporaryCopy ? NV_E_TEMPORARY_HANDOFF : NV_E_INVALID_PARAMETERS;
        return;
    }
    spdlog::debug("updateRequestUrl = {}", updateRequestUrl);

    fallbackUpdateRequestUrls.clear();
    if (fallbackServerUrlTemplates.has_value())
    {
        fallbackUpdateRequestUrls.reserve(fallbackServerUrlTemplates.value().size());

        for (const auto& tpl : fallbackServerUrlTemplates.value())
        {
            try
            {
                fallbackUpdateRequestUrls.push_back(std::vformat(tpl, std::make_format_args(tenantSubPath)));
            }
            catch (const std::format_error& e)
            {
                spdlog::warn("Ignoring invalid instance.fallbackServerUrlTemplates entry: {}", e.what());
            }
        }
    }
}

models::InstanceConfig::~InstanceConfig()
{
    if (temporaryReadyEvent)
    {
        CloseHandle(temporaryReadyEvent);
        temporaryReadyEvent = nullptr;
    }

    // Ensure no in-flight download uses libcurl while we tear down global state.
    RequestAbortDownload();
    WaitForDownloadToFinish();

    // Defense in depth: member tasks capture `this` via std::async, so this object must
    // never be destroyed while one is still running. The normal shutdown path (main.cpp)
    // already requests a stop and waits before destroying `cfg`, so these are typically
    // no-ops by the time we get here; they remain a backstop for any other exit path.
    // WaitForVerifyToFinish requests stop on verifyStopSource before waiting so a long
    // checksum hash can bail between chunks rather than pinning destruction.
    WaitForSetupToFinish();
    WaitForVerifyToFinish();

    // Backstop: ExecuteSetup() normally closes this handle itself right after its one
    // use (TerminateProcess), but if setup never runs (e.g. no update was available, or
    // the app exited first) it is still open and we own it, so close it here.
    if (terminateProcessBeforeUpdate.has_value())
    {
        CloseHandle(terminateProcessBeforeUpdate.value());
        terminateProcessBeforeUpdate.reset();
    }

    // clean up release resources
    for (const auto& release : remote.releases)
    {
        if (release.localTempFilePath.empty())
        {
            continue;
        }

        CleanTemporaryFile(release.localTempFilePath);
        CleanTemporaryDirectory(release.localTempFilePath.parent_path());
    }

    if (customIconBig)   { DestroyIcon(customIconBig);   customIconBig   = nullptr; }
    if (customIconSmall) { DestroyIcon(customIconSmall); customIconSmall = nullptr; }

    // make sure everything ends up on file before shutting down
    spdlog::default_logger()->flush();
}

void models::InstanceConfig::ApplyCustomWindowIcon(HWND hWnd)
{
    if (!merged.iconBase64.has_value() || merged.iconBase64->empty())
        return;

    spdlog::debug("Custom icon: decoding {} base64 characters", merged.iconBase64->size());

    const auto decoded = winapi::DecodeBase64(*merged.iconBase64);
    if (!decoded)
    {
        spdlog::warn("Custom icon: base64 decode failed: {}", decoded.error());
        return;
    }

    spdlog::debug("Custom icon: decoded {} bytes of ICO data", decoded->size());

    const int bigCx  = GetSystemMetrics(SM_CXICON);
    const int bigCy  = GetSystemMetrics(SM_CYICON);
    const int smCx   = GetSystemMetrics(SM_CXSMICON);
    const int smCy   = GetSystemMetrics(SM_CYSMICON);

    spdlog::debug("Custom icon: requesting big {}x{}, small {}x{}", bigCx, bigCy, smCx, smCy);

    // Helper: create one icon size, log the outcome, and return the result.
    const auto makeIcon = [&](int cx, int cy, std::string_view label) -> std::expected<HICON, std::string>
    {
        auto result = winapi::CreateIconFromIcoBuffer(*decoded, cx, cy);
        if (!result)
            spdlog::warn("Custom icon: failed to create {} icon ({}x{}): {}", label, cx, cy, result.error());
        else
            spdlog::debug("Custom icon: {} HICON={} created", label, static_cast<void*>(*result));
        return result;
    };

    const auto bigIcon = makeIcon(bigCx, bigCy, "big");
    if (!bigIcon) return;

    const auto smIcon = makeIcon(smCx, smCy, "small");
    if (!smIcon) { DestroyIcon(*bigIcon); return; }

    // Release any previously stored handles before overwriting, so re-invocation
    // does not leak GDI/USER resources.
    if (customIconBig)   { DestroyIcon(customIconBig);   customIconBig   = nullptr; }
    if (customIconSmall) { DestroyIcon(customIconSmall); customIconSmall = nullptr; }

    // Store handles so we can DestroyIcon them in the destructor.
    customIconBig   = *bigIcon;
    customIconSmall = *smIcon;

    // Apply to the window (title bar) and the window class (taskbar/Alt+Tab).
    SendMessageW(hWnd, WM_SETICON, ICON_BIG,   reinterpret_cast<LPARAM>(customIconBig));
    spdlog::debug("Custom icon: WM_SETICON ICON_BIG sent");

    SendMessageW(hWnd, WM_SETICON, ICON_SMALL,  reinterpret_cast<LPARAM>(customIconSmall));
    spdlog::debug("Custom icon: WM_SETICON ICON_SMALL sent");

    SetClassLongPtrW(hWnd, GCLP_HICON,   reinterpret_cast<LONG_PTR>(customIconBig));
    SetClassLongPtrW(hWnd, GCLP_HICONSM, reinterpret_cast<LONG_PTR>(customIconSmall));
    spdlog::debug("Custom icon: class icons updated (GCLP_HICON + GCLP_HICONSM)");

    spdlog::debug("Custom icon: successfully applied (big {}x{}, small {}x{})", bigCx, bigCy, smCx, smCy);
}

std::expected<bool, std::string> models::InstanceConfig::IsInstalledVersionOutdated()
{
    const auto* selected = GetSelectedRelease();
    if (!selected)
    {
        spdlog::error("No release selected, no data to compare to");
        return std::unexpected("No release selected, no data to compare to");
    }

    const auto& release = *selected;

    switch (merged.detectionMethod)
    {
        //
        // We have a fixed version, either from command line, or - presumably local - config file.
        //
        case ProductVersionDetectionMethod::FixedVersion:
        {
            auto asString = merged.GetFixedVersionConfig().version;
            spdlog::debug("Using fixed product version {}", asString);
            try
            {
                util::toSemVerCompatible(asString);
                const semver::version localVersion = semver::version::parse(asString);

                const bool isOutdated =
                    util::CompareVersions(release.GetDetectionSemVersion().value_or(localVersion), localVersion) > 0;
                spdlog::debug("isOutdated = {}", isOutdated);
                return isOutdated;
            }
            catch (const std::exception& e)
            {
                // The version string is present but unparseable. Treat the local install as
                // outdated so the server's trusted update can proceed rather than hard-failing.
                spdlog::warn("Cannot parse local version '{}' as SemVer ({}); treating as outdated",
                             asString, e.what());
                return true;
            }
        }

        //
        // Detect product version via registry key and value
        //
        case ProductVersionDetectionMethod::RegistryValue:
        {
            spdlog::debug("Running product detection via registry value");
            const auto cfg = merged.GetRegistryValueConfig();
            HKEY hive = nullptr;

            switch (cfg.hive)
            {
                case RegistryHive::HKCU:
                    hive = HKEY_CURRENT_USER;
                    break;
                case RegistryHive::HKLM:
                    hive = HKEY_LOCAL_MACHINE;
                    break;
                case RegistryHive::HKCR:
                    hive = HKEY_CLASSES_ROOT;
                    break;
                case RegistryHive::Invalid:
                    return std::unexpected("Invalid hive value");
            }

            const auto subKey = ConvertAnsiToWide(cfg.key);
            const auto valueName = ConvertAnsiToWide(cfg.value);

            winreg::RegKey key;
            REGSAM flags = KEY_READ;

            if (cfg.view > RegistryView::Default)
            {
                flags |= static_cast<REGSAM>(cfg.view);
            }

            if (const winreg::RegResult result = key.TryOpen(hive, subKey, flags); !result)
            {
                spdlog::error("Failed to open {}\\{} key", magic_enum::enum_name(cfg.hive), cfg.key);
                return std::unexpected("Failed to open registry key for reading");
            }

            const auto resource = key.TryGetStringValue(valueName);

            if (!resource.IsValid())
            {
                spdlog::error("Failed to access value {}", cfg.value);
                return std::unexpected("Failed to read registry value");
            }

            const std::wstring value = resource.GetValue();

            // Convert once outside the try so the catch can log nVersion safely
            // without risk of a second conversion throwing and masking the fallback.
            const std::string nVersionRaw = ConvertWideToANSI(value);

            bool isOutdated = false;
            try
            {
                std::string nVersion = nVersionRaw;
                util::toSemVerCompatible(nVersion);
                const semver::version localVersion = semver::version::parse(nVersion);

                isOutdated =
                    util::CompareVersions(release.GetDetectionSemVersion().value_or(localVersion), localVersion) > 0;
                spdlog::debug("isOutdated = {}", isOutdated);
            }
            catch (const std::exception& e)
            {
                // The registry value is present but its content is not a parseable version string.
                // Treat the local install as outdated so the server's trusted update can proceed.
                spdlog::warn("Cannot parse registry version '{}' as SemVer ({}); treating as outdated",
                             nVersionRaw, e.what());
                return true;
            }

            return isOutdated;
        }
        //
        // Detect product by comparing version resource
        //
        case ProductVersionDetectionMethod::FileVersion:
        {
            spdlog::debug("Running product detection via file version");
            const auto cfg = merged.GetFileVersionConfig();
            const auto rendered = RenderInjaTemplate(cfg.input, cfg.data);
            if (!rendered) return std::unexpected(rendered.error());
            const auto filePath = std::filesystem::path(ConvertUtf8ToWide(*rendered));

            if (!std::filesystem::exists(filePath))
            {
                spdlog::error("File {} doesn't exist", filePath);
                return std::unexpected("Product detection file not found");
            }

            if (cfg.statement == VersionResource::Invalid)
            {
                spdlog::error("Invalid resource statement provided");
                return std::unexpected("Invalid resource statement provided");
            }

            bool isOutdated = false;
            switch (cfg.statement)
            {
                case VersionResource::FILEVERSION:
                {
                    const auto fileVer = winapi::GetWin32ResourceFileVersion(filePath);
                    if (!fileVer)
                    {
                        spdlog::warn("{}; treating as outdated", fileVer.error());
                        return true;
                    }
                    isOutdated =
                        util::CompareVersions(release.GetDetectionSemVersion().value_or(*fileVer), *fileVer) > 0;
                    break;
                }
                case VersionResource::PRODUCTVERSION:
                {
                    const auto prodVer = winapi::GetWin32ResourceProductVersion(filePath);
                    if (!prodVer)
                    {
                        spdlog::warn("{}; treating as outdated", prodVer.error());
                        return true;
                    }
                    isOutdated =
                        util::CompareVersions(release.GetDetectionSemVersion().value_or(*prodVer), *prodVer) > 0;
                    break;
                }
                case VersionResource::Invalid:
                    spdlog::warn("Unexpected version resource statement");
                    isOutdated = true;
                    break;
            }

            spdlog::debug("isOutdated = {}", isOutdated);
            return isOutdated;
        }
        //
        // Detect product by comparing expected file sizes
        //
        case ProductVersionDetectionMethod::FileSize:
        {
            spdlog::debug("Running product detection via file size");
            const auto cfg = merged.GetFileSizeConfig();

            if (!release.detectionSize.has_value())
            {
                spdlog::error("Selected release is missing size data");
                return std::unexpected("Selected release is missing size data");
            }

            bool isOutdated = false;
            try
            {
                const auto rendered = RenderInjaTemplate(cfg.input, cfg.data);
                if (!rendered) return std::unexpected(rendered.error());
                const auto filePath = std::filesystem::path(ConvertUtf8ToWide(*rendered));

                if (!std::filesystem::exists(filePath))
                {
                    spdlog::error("File {} doesn't exist", filePath);
                    return std::unexpected("Product detection file not found");
                }

                const std::filesystem::path file{filePath};

                isOutdated = file_size(file) != release.detectionSize.value();
                spdlog::debug("isOutdated = {}", isOutdated);
            }
            catch (...)
            {
                spdlog::error("Failed to get file size from {}", cfg.input);
                return std::unexpected("Failed to read file size");
            }

            return isOutdated;
        }
        //
        // Detect product by hashing a given file checksum
        //
        case ProductVersionDetectionMethod::FileChecksum:
        {
            spdlog::debug("Running product detection via file checksum");
            const auto cfg = merged.GetFileChecksumConfig();
            const auto rendered = RenderInjaTemplate(cfg.input, cfg.data);
            if (!rendered) return std::unexpected(rendered.error());
            const auto filePath = std::filesystem::path(ConvertUtf8ToWide(*rendered));

            if (!release.detectionChecksum.has_value())
            {
                spdlog::error("Selected release is missing checksum data");
                return std::unexpected("Selected release is missing checksum data");
            }

            if (!std::filesystem::exists(filePath))
            {
                spdlog::error("File {} doesn't exist", filePath);
                return std::unexpected("File to hash not found");
            }

            const auto& hashCfg = release.detectionChecksum.value();
            const auto actual = crypto::HashFile(filePath, hashCfg.checksumAlg);
            if (!actual) return std::unexpected(actual.error());
            return !util::icompare(*actual, hashCfg.checksum);
        }
        //
        // Evaluate custom expression
        //
        case ProductVersionDetectionMethod::CustomExpression:
        {
            spdlog::debug("Running product detection via custom expression");
            const auto cfg = merged.GetCustomExpressionConfig();

            if (cfg.input.empty())
            {
                spdlog::error("Custom expression is missing inja template");
                return std::unexpected("Custom expression is missing inja template");
            }

            json data;
            // provides local state to parser
            data[ "merged" ] = merged;
            data[ "remote" ] = remote;
            // provides user-supplied data under fixed variable name
            data[ "parameters" ] = cfg.data;

            try
            {
                // expected return value of "true" for outdated and "false" for up2date
                const auto result = RenderInjaTemplate(cfg.input, data);
                if (!result) return std::unexpected(result.error());

                // string to boolean conversion — fail explicitly on invalid output
                bool isOutdated = false;
                std::istringstream iss(*result);
                if (!(iss >> std::boolalpha >> isOutdated))
                {
                    spdlog::error("Custom expression returned non-boolean value: '{}'", *result);
                    return std::unexpected(std::format("Custom expression returned non-boolean value: '{}'", *result));
                }
                spdlog::debug("isOutdated = {}", isOutdated);

                return isOutdated;
            }
            catch (const std::exception& ex)
            {
                spdlog::error("Parsing custom expression failed, error: {}", ex.what());
                return std::unexpected("Parsing custom expression failed");
            }
        }
        case ProductVersionDetectionMethod::Invalid:
            spdlog::error("Invalid detection method specified");
            return std::unexpected("Invalid detection method");
    }

    spdlog::error("No detection method matched");
    return std::unexpected("Unsupported detection method");
}

namespace
{
    struct AutostartHive
    {
        HKEY hive;
        const wchar_t* subKey;
        REGSAM access;
    };

    AutostartHive AutostartTarget(const registration::RegistrationScope scope)
    {
        if (scope == registration::RegistrationScope::Machine)
        {
            return {HKEY_LOCAL_MACHINE, L"SOFTWARE\\Microsoft\\Windows\\CurrentVersion\\Run",
                    KEY_SET_VALUE | KEY_WOW64_64KEY};
        }
        return {HKEY_CURRENT_USER, L"Software\\Microsoft\\Windows\\CurrentVersion\\Run", KEY_SET_VALUE};
    }

    bool IsMissingRegistryKey(const winreg::RegResult& result)
    {
        return result.Code() == ERROR_FILE_NOT_FOUND || result.Code() == ERROR_PATH_NOT_FOUND;
    }
}

std::expected<void, std::string> models::InstanceConfig::RegisterAutostart(
    const registration::RegistrationScope scope, const std::optional<std::string>& launchArgs) const
{
    const auto target = AutostartTarget(scope);
    const std::string args = launchArgs.value_or(std::string(registration::DefaultAutostartLaunchArgs(scope)));

    winreg::RegKey key;
    if (const winreg::RegResult result = key.TryOpen(target.hive, target.subKey, target.access); !result)
    {
        spdlog::error("Failed to open {} (code: {}, message: {})",
                      ConvertWideToANSI(target.subKey), result.Code(), ConvertWideToANSI(result.ErrorMessage()));
        return std::unexpected("Failed to open registry key");
    }

    const auto commandLine = registration::BuildAutostartCommandLine(appPath.native(), args);
    spdlog::debug("String value: {}", ConvertWideToANSI(commandLine));

    if (const auto writeResult = key.TrySetStringValue(ConvertAnsiToWide(appFilename), commandLine); !writeResult)
    {
        spdlog::error("Failed to write autostart value (code: {}, message: {})",
                      writeResult.Code(), ConvertWideToANSI(writeResult.ErrorMessage()));
        return std::unexpected("Failed to write registry value");
    }

    return {};
}

std::expected<void, std::string> models::InstanceConfig::RemoveAutostart(
    const registration::RegistrationScope scope) const
{
    const auto target = AutostartTarget(scope);

    winreg::RegKey key;
    if (const winreg::RegResult result = key.TryOpen(target.hive, target.subKey, target.access); !result)
    {
        if (IsMissingRegistryKey(result))
        {
            return {};
        }
        spdlog::error("Failed to open {}", ConvertWideToANSI(target.subKey));
        return std::unexpected("Failed to open registry key");
    }

    if (const auto result = key.TryDeleteValue(ConvertAnsiToWide(appFilename)); !result)
    {
        if (result.Code() == ERROR_FILE_NOT_FOUND)
        {
            return {};
        }
        spdlog::error("Failed to delete autostart value");
        return std::unexpected("Failed to delete autostart value");
    }

    return {};
}

void models::InstanceConfig::LaunchEmergencySite() const
{
    if (!this->remote.instance.has_value()) return;

    if (!this->remote.instance.value().emergencyUrl.has_value()) return;

    (void)winapi::OpenExternalUrl(*remote.instance->emergencyUrl);
}

std::expected<void, std::string> models::InstanceConfig::SignalTemporaryReadiness()
{
    if (!temporaryReadyEvent)
    {
        return std::unexpected("Temporary copy has no readiness event");
    }

    const winapi::UniqueHandle event(std::exchange(temporaryReadyEvent, nullptr));
    if (!SetEvent(event.get()))
    {
        return std::unexpected(std::format("SetEvent failed: {}", winapi::GetLastErrorStdStr()));
    }

    spdlog::info("Temporary copy signaled readiness");
    return {};
}

std::expected<bool, std::string> models::InstanceConfig::TryRunTemporaryProcess() const
{
    if (!this->merged.runAsTemporaryCopy || this->isTemporaryCopy)
    {
        return false;
    }

    const auto directory = CreatePrivateUpdaterDirectory();
    if (!directory)
        return std::unexpected(directory.error());

    const auto temporaryUpdaterPath = *directory / (appPath.stem().native() + L".exe");
    // On a successful handoff the image is in use, so defer removal. On failures
    // remove it immediately when possible, after the child has been stopped.
    bool handedOff = false;
    const auto cleanupDirectory = sg::make_scope_guard([&]() noexcept
    {
        if (handedOff)
            ScheduleTemporaryRemoval(*directory);
        else
            CleanTemporaryDirectory(*directory);
    });

    // Keep the new directory in place from copy through image launch, and do
    // not follow a reparse point when opening it.
    const winapi::UniqueHandle updaterDirectory(CreateFileW(directory->c_str(), FILE_READ_ATTRIBUTES,
        FILE_SHARE_READ | FILE_SHARE_WRITE, nullptr, OPEN_EXISTING,
        FILE_FLAG_BACKUP_SEMANTICS | FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
    FILE_ATTRIBUTE_TAG_INFO directoryInfo{};
    if (!updaterDirectory || !GetFileInformationByHandleEx(updaterDirectory.get(), FileAttributeTagInfo,
                                                           &directoryInfo, sizeof(directoryInfo)))
        return std::unexpected(std::format("Could not open the temporary updater directory: {}", winapi::GetLastErrorStdStr()));
    if ((directoryInfo.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) !=
        FILE_ATTRIBUTE_DIRECTORY)
        return std::unexpected("The temporary updater directory is no longer a normal directory");

    const auto cleanupFile = sg::make_scope_guard([&]() noexcept
    {
        if (handedOff)
            ScheduleTemporaryRemoval(temporaryUpdaterPath);
        else
            CleanTemporaryFile(temporaryUpdaterPath);
    });
    if (!CopyFileW(appPath.c_str(), temporaryUpdaterPath.c_str(), TRUE))
    {
        return std::unexpected(std::format("Failed to copy the updater: {}",
                                           winapi::GetLastErrorStdStr()));
    }

    SECURITY_ATTRIBUTES eventSecurity{};
    eventSecurity.nLength = sizeof(eventSecurity);
    eventSecurity.bInheritHandle = TRUE;
    const winapi::UniqueHandle readyEvent(CreateEventW(&eventSecurity, TRUE, FALSE, nullptr));
    if (!readyEvent)
    {
        return std::unexpected(std::format("CreateEventW failed: {}", winapi::GetLastErrorStdStr()));
    }
    SIZE_T attributeSize = 0;
    InitializeProcThreadAttributeList(nullptr, 1, 0, &attributeSize);
    if (attributeSize == 0)
    {
        return std::unexpected(std::format("InitializeProcThreadAttributeList failed: {}", winapi::GetLastErrorStdStr()));
    }

    auto* attributeList = static_cast<LPPROC_THREAD_ATTRIBUTE_LIST>(
        _aligned_malloc(attributeSize, MEMORY_ALLOCATION_ALIGNMENT));
    if (!attributeList)
    {
        return std::unexpected("Failed to allocate the process attribute list");
    }
    auto attributeGuard = sg::make_scope_guard([&]() noexcept
    {
        if (attributeList)
        {
            _aligned_free(attributeList);
            attributeList = nullptr;
        }
    });

    if (!InitializeProcThreadAttributeList(attributeList, 1, 0, &attributeSize))
    {
        return std::unexpected(std::format("InitializeProcThreadAttributeList failed: {}", winapi::GetLastErrorStdStr()));
    }
    auto initializedGuard = sg::make_scope_guard([&]() noexcept
    {
        DeleteProcThreadAttributeList(attributeList);
    });

    // The readiness event is the only handle the child needs by default. A caller-supplied
    // --terminate-process-before-update handle must be listed too, or the restricted
    // inheritance list drops it and the child cannot close the product before setup.
    std::vector<HANDLE> inheritedHandles{readyEvent.get()};
    const HANDLE terminateHandle = terminateProcessBeforeUpdate.value_or(nullptr);
    bool restoreInheritFlag = false;
    const auto restoreHandle = sg::make_scope_guard([&]() noexcept
    {
        if (restoreInheritFlag)
            SetHandleInformation(terminateHandle, HANDLE_FLAG_INHERIT, 0);
    });
    if (terminateHandle)
    {
        DWORD flags = 0;
        if (!GetHandleInformation(terminateHandle, &flags))
            return std::unexpected(std::format("Could not read the {} handle flags: {}",
                                               NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE,
                                               winapi::GetLastErrorStdStr()));
        if (!(flags & HANDLE_FLAG_INHERIT))
        {
            if (!SetHandleInformation(terminateHandle, HANDLE_FLAG_INHERIT, HANDLE_FLAG_INHERIT))
                return std::unexpected(std::format("Failed to mark the {} handle inheritable: {}",
                                                   NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE,
                                                   winapi::GetLastErrorStdStr()));
            restoreInheritFlag = true;
        }
        inheritedHandles.push_back(terminateHandle);
    }

    if (!UpdateProcThreadAttribute(attributeList,
                                   0,
                                   PROC_THREAD_ATTRIBUTE_HANDLE_LIST,
                                   inheritedHandles.data(),
                                   inheritedHandles.size() * sizeof(HANDLE),
                                   nullptr,
                                   nullptr))
    {
        return std::unexpected(std::format("UpdateProcThreadAttribute failed: {}", winapi::GetLastErrorStdStr()));
    }

    std::wstring commandLine = std::format(L"{} {} {} {}",
                                           QuoteWideArgument(temporaryUpdaterPath.native()),
                                           ConvertAnsiToWide(NV_CLI_TEMPORARY),
                                           ConvertAnsiToWide(NV_CLI_PARAM_TEMPORARY_READY_EVENT),
                                           reinterpret_cast<uintptr_t>(readyEvent.get()));
    int argumentCount = 0;
    const auto arguments = CommandLineToArgvW(GetCommandLineW(), &argumentCount);
    if (!arguments)
        return std::unexpected(std::format("Could not read updater arguments: {}", winapi::GetLastErrorStdStr()));
    const auto freeArguments = sg::make_scope_guard([arguments]() noexcept { LocalFree(arguments); });
    for (int i = 1; i < argumentCount; ++i)
    {
        commandLine += L' ';
        commandLine += QuoteWideArgument(arguments[i]);
    }

    STARTUPINFOEXW startup{};
    startup.StartupInfo.cb = sizeof(startup);
    startup.lpAttributeList = attributeList;
    PROCESS_INFORMATION process{};

    if (!CreateProcessW(temporaryUpdaterPath.c_str(),
                        commandLine.data(),
                        nullptr,
                        nullptr,
                        TRUE,
                        EXTENDED_STARTUPINFO_PRESENT,
                        nullptr,
                        nullptr,
                        &startup.StartupInfo,
                        &process))
    {
        return std::unexpected(std::format("Failed to launch the temporary updater: {}",
                                           winapi::GetLastErrorStdStr()));
    }

    const winapi::UniqueHandle child(process.hProcess);
    const winapi::UniqueHandle thread(process.hThread);
    if (restoreInheritFlag && SetHandleInformation(terminateHandle, HANDLE_FLAG_INHERIT, 0))
    {
        restoreInheritFlag = false;
    }

    spdlog::info("Waiting up to {} ms for temporary copy readiness", kTemporaryReadyWaitMs);
    HANDLE waits[] = {readyEvent.get(), child.get()};
    const DWORD wait = WaitForMultipleObjects(static_cast<DWORD>(std::size(waits)), waits, FALSE, kTemporaryReadyWaitMs);
    if (wait == WAIT_OBJECT_0)
    {
        handedOff = true;
        spdlog::info("Temporary copy reported ready");
        return true;
    }

    if (wait == WAIT_OBJECT_0 + 1)
    {
        DWORD childExit = 0;
        if (!GetExitCodeProcess(child.get(), &childExit))
            return std::unexpected(std::format("Could not read the temporary updater exit code: {}",
                                               winapi::GetLastErrorStdStr()));
        return std::unexpected(std::format("Temporary copy exited before signaling readiness (exit code {})", childExit));
    }

    const auto message = wait == WAIT_TIMEOUT
        ? std::string("Temporary copy did not become ready before the deadline")
        : std::format("Waiting for temporary copy failed: {}", winapi::GetLastErrorStdStr());
    spdlog::error("{}; terminating it", message);
    if (TerminateProcess(child.get(), NV_E_TEMPORARY_HANDOFF))
    {
        WaitForSingleObject(child.get(), 5000);
    }
    return std::unexpected(message);
}
