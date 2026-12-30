#pragma once
#include <curl/curl.h>
#include <atomic>
#include <list>
#include <mutex>
#include <optional>
#include <string>
#include <string_view>

#include "NetworkConfig.hpp"
#include "UpdateResponse.hpp"
#include "MergedConfig.hpp"
#include "NAuthenticode.h"
#include "../RegistrationScope.h"
#include "../Util.h"
#include "../Http.h"

using json = nlohmann::json;

struct zip;
typedef struct zip zip_t;

namespace models
{
    /**
     * \brief If hitting duplicate instructions, which configuration gets the priority.
     */
    enum class Authority
    {
        ///< The local config file (if any) gets priority
        Local,
        ///< The server-side instructions get priority
        Remote,
        Invalid = -1
    };

    NLOHMANN_JSON_SERIALIZE_ENUM(Authority,
                                 {
                                   {Authority::Invalid, nullptr},
                                   {Authority::Local, magic_enum::enum_name(Authority::Local)},
                                   {Authority::Remote, magic_enum::enum_name(Authority::Remote)},
                                 })

    /** An updater failure, separate from an installer's own exit code. */
    struct UpdaterFailure
    {
        int exitCode;
        std::string message;
    };

    /** Holds the outcome of a completed setup process. */
    struct SetupResult
    {
        DWORD exitCode{};
        DWORD win32Error{};
        bool  succeeded{};
    };

    class InstanceConfig
    {
        /** The application instance handle */
        HINSTANCE appInstance{};
        /** Handle of the main SFML window */
        HWND windowHandle{};
        /** Full pathname of the updater process file */
        std::filesystem::path appPath;
        /** The updater application version */
        semver::version appVersion;
        /** Filename of the updater file without extension */
        std::string appFilename;
        /** The manufacturer name */
        std::string manufacturer;
        /** The product name */
        std::string product;
        /** The tenant sub-path */
        std::string tenantSubPath;
        /** URL of the update request */
        std::string updateRequestUrl;
        /** Optional pre-rendered fallback URLs for the update request */
        std::vector<std::string> fallbackUpdateRequestUrls;
        /** Full pathname of the updater parent process file, if any */
        std::optional<std::filesystem::path> parentAppPath;
        // The fallback path is fixed before the first state lookup; the public
        // stateId can still change (e.g. JSON deserialization).
        mutable std::mutex stateIdentityMutex;
        mutable std::optional<std::string> cachedStateId;
        mutable std::string cachedStateIdentityHash;
        /**
         * Process to terminate before update. This is a handle received from an external
         * caller (--terminate-process-before-update), duplicated by them with
         * bInheritHandle so we can act on it; we therefore own it and must close it.
         * ExecuteSetup() closes it immediately after its one use (TerminateProcess);
         * the destructor closes it as a backstop for any path where setup never runs.
         */
        std::optional<HANDLE> terminateProcessBeforeUpdate;

        /** The local and remote shared configuration */
        MergedConfig merged;
        /** The remote API response */
        UpdateResponse remote;

        /** The download task */
        std::optional<std::shared_future<std::expected<int, std::string>>> downloadTask;
        /** The setup task */
        std::optional<std::shared_future<std::expected<SetupResult, UpdaterFailure>>> setupTask;
        /** The integrity-verification task */
        std::optional<std::shared_future<std::expected<void, UpdaterFailure>>> verifyTask;
        /** Cooperative cancel for verifyTask; fresh source per VerifyReleaseIntegrityAsync launch */
        std::optional<std::stop_source> verifyStopSource;
        /** The selected release numeric ID */
        int selectedRelease{0};
        /** Human-readable download failure reason from last attempt (if any) */
        std::string lastDownloadError{};
        /** True if the current download should abort ASAP */
        std::atomic_bool abortDownloadRequested{false};
        /** True if we run in any of the silent scenarios, false if not */
        bool isSilent{false};
        /** True if user chose to ignore postpone period */
        bool ignorePostponePeriod{false};
        /** True if this process is a temporary copy, false if not */
        bool isTemporaryCopy{false};
        /**
         * Inherited readiness event for a temporary child. The parent creates it and waits;
         * the child signals it after parent authentication and configuration loading, then closes it.
         */
        HANDLE temporaryReadyEvent{};
        /** True if NV_CLI_PARAM_FORCE_LOCAL_VERSION was specified, false if not */
        bool forceLocalVersion{false};
        /** Whether NV_CLI_PARAM_OVERRIDE_OK was supplied */
        bool overrideSuccessCode{false};
        /** The value supplied by NV_CLI_PARAM_OVERRIDE_OK */
        int overriddenSuccessCode{ERROR_SUCCESS};
        /** True if --strict-verification was passed or enabled via config */
        bool strictVerification{false};

        /** Extended cert info for the updater exe (populated at startup when signed) */
        crypto::SignatureInformation appCertInfo{};
        /** True if the updater exe itself carries a valid Authenticode signature */
        bool isUpdaterSigned{false};

        /** Custom window/taskbar icon (big), created from merged.iconBase64; freed in dtor */
        HICON customIconBig{};
        /** Custom window/taskbar icon (small), created from merged.iconBase64; freed in dtor */
        HICON customIconSmall{};

        std::expected<int, std::string> DownloadRelease(curl_progress_callback progressFn, int releaseIndex);

        [[nodiscard]] std::list<std::string> BuildCommonHeaders() const;

        std::expected<SetupResult, UpdaterFailure> ExecuteSetup(const std::stop_token&);

    public:
        static constexpr int MAX_TIMEOUT_SECS = 180; // 3 minutes
        static constexpr int MAX_TIMEOUT_SECS_TOTAL = 3600; // 1 hour
        static constexpr int MAX_RETRY_COUNT = 10;
        static constexpr int MAX_REDIRECTS = 5;

        /**
         * \brief Builds an HttpGetOptions struct pre-populated from the NetworkConfig.
         *
         * Proxy is resolved according to proxyMode:
         *   System  → DetectSystemProxy() for targetUrl
         *   Manual  → network.proxyUrl
         *   None    → explicit empty proxy (disables even env-var proxies)
         * DoH, pinned hosts, and IP family are forwarded unchanged.
         *
         * \param targetUrl URL that will be fetched (used for PAC/WPAD evaluation).
         */
        [[nodiscard]] web::HttpGetOptions BuildBaseHttpOptions(const std::string& targetUrl) const;

        std::string serverUrlTemplate;
        std::optional<std::vector<std::string>> fallbackServerUrlTemplates;
        std::string filenameRegex;
        Authority authority;
        std::string channel;
        std::map<std::string, std::string> additionalHeaders;

        /**
         * \brief Optional network resilience settings loaded from the sidecar JSON
         * under \c instance.network.  When absent, sensible defaults apply (system
         * proxy auto-detect, direct DNS, no pinned hosts).
         */
        std::optional<NetworkConfig> network;

        /**
         * Optional local-only stable identity for persisted user state. When set, registry
         * keys are scoped to this ID instead of the updater's install path, so preferences
         * survive the binary being moved. Never accepted from a remote manifest.
         */
        std::optional<std::string> stateId;

        InstanceConfig() : authority(Authority::Remote) { }

        InstanceConfig(const InstanceConfig&) = delete;
        InstanceConfig(InstanceConfig&&) = delete;
        InstanceConfig& operator=(const InstanceConfig&) = delete;
        InstanceConfig& operator=(InstanceConfig&&) = delete;

        InstanceConfig(HINSTANCE hInstance, argh::parser& cmdl,
                       const std::vector<std::string>& headerArgs, PDWORD abortError);

        ~InstanceConfig();

        void SetWindowHandle(_In_ const HWND hWnd) { windowHandle = hWnd; }

        /**
         * \brief Decodes merged.iconBase64 and sets it as the window and taskbar icon.
         *
         * No-op when iconBase64 is absent or empty. On any decode or Win32 failure the
         * warning is logged and the compiled-in icon resource remains in effect.
         *
         * \param hWnd The main application window handle.
         */
        void ApplyCustomWindowIcon(HWND hWnd);

        std::filesystem::path GetAppPath() const { return appPath; }
        semver::version GetAppVersion() const { return appVersion; }
        const std::string& GetAppFilename() const { return appFilename; }

        /**
         * \brief Path used as the single-instance concurrency key.
         *
         * Temporary copies inherit the parent updater path so the original-to-temporary
         * handoff stays under one lock instead of opening a parallel run.
         */
        [[nodiscard]] std::filesystem::path GetSingleInstanceIdentityPath() const
        {
            if (isTemporaryCopy && parentAppPath.has_value())
                return parentAppPath.value();
            return appPath;
        }

        [[nodiscard]] bool IsTemporaryCopy() const { return isTemporaryCopy; }

        const std::string& GetWindowTitle() const { return merged.windowTitle; }
        const std::string& GetProductName() const { return merged.productName; }
        bool IsRemindButtonHidden() const { return merged.hideRemindButton; }
        bool CanUserDisableUpdates() const { return merged.allowUserToDisableUpdates; }

        bool SetSelectedRelease(const int releaseIndex = 0)
        {
            if (releaseIndex < 0 || static_cast<size_t>(releaseIndex) >= remote.releases.size())
            {
                return false;
            }

            selectedRelease = releaseIndex;

            return true;
        }

        [[nodiscard]] const UpdateRelease* GetSelectedRelease() const
        {
            if (selectedRelease < 0 || static_cast<size_t>(selectedRelease) >= remote.releases.size())
                return nullptr;
            return &remote.releases[ selectedRelease ];
        }

        int GetSelectedReleaseId() const { return selectedRelease; }

        /**
         * \brief Returns the filtered, version-sorted list of available releases.
         * \return The remote releases currently offered to the user.
         */
        [[nodiscard]] const std::vector<UpdateRelease>& GetReleases() const { return remote.releases; }

        /**
         * \brief Returns the most recent download failure reason, if any.
         */
        [[nodiscard]] const std::string& GetLastDownloadError() const { return lastDownloadError; }

        void SetLastDownloadError(const std::string& error) { lastDownloadError = error; }

        /**
         * \brief Requests the update configuration from the remote server.
         * \return True on success, false otherwise.
         */
        [[nodiscard]] std::expected<void, UpdaterFailure> RequestUpdateInfo();

        /**
         * \brief Checks if a newer release than the local version is available.
         * \param currentVersion The local product version to check against.
         * \return True if a newer version is available, false otherwise.
         */
        [[nodiscard]] bool IsProductUpdateAvailable(const semver::version& currentVersion)
        {
            const auto* release = GetSelectedRelease();
            return release && util::CompareVersions(release->GetSemVersion(), currentVersion) > 0;
        }

        /**
         * \brief Checks if a newer updater than the local version is available.
         * \return True if a newer version is available, false otherwise.
         */
        [[nodiscard]] bool IsNewerUpdaterAvailable() const
        {
            if (!remote.instance.has_value())
            {
                return false;
            }

            if (remote.instance.value().latestVersion.has_value() && remote.instance.value().latestUrl.has_value())
            {
                const auto latest = remote.instance.value().GetLatestUpdaterSemVersion();

                return util::CompareVersions(latest, appVersion) > 0;
            }

            return false;
        }

        /**
         * \brief Checks if we have one single update release.
         * \return True if single update release, false otherwise.
         */
        _Must_inspect_result_ [[nodiscard]] bool HasSingleRelease() const { return remote.releases.size() == 1; }

        /**
         * \brief Checks if we have multiple update releases.
         * \return True if multiple update releases, false otherwise.
         */
        _Must_inspect_result_ [[nodiscard]] bool HasMultipleReleases() const { return remote.releases.size() > 1; }

        /**
         * \brief Starts the update release download.
         * \param releaseIndex Zero-based release index.
         * \param progressFn The download progress callback.
         */
        bool DownloadReleaseAsync(int releaseIndex, curl_progress_callback progressFn);


        /**
        * \brief Extract the zip file containing updated executables.
        *
        * \param zip the zip file; the caller retains ownership.
        * \return Path of folder containing extracted zip file contents on success; unexpected error string on failure.
        */

        /** Returned by GetReleaseDownloadStatus when a download task has been invoked. */
        struct DownloadStatus
        {
            bool isDownloading{};
            bool hasFinished{};
            /** Present when hasFinished is true (task produced a terminal result). The inner expected
             *  holds HTTP 200 on success or an error string on failure — a present optional does NOT
             *  imply the operation succeeded; check result->has_value() for that. */
            std::optional<std::expected<int, std::string>> result{};
        };

        /**
         * \brief Checks the current download status.
         * \return nullopt if no download was invoked; otherwise a DownloadStatus snapshot.
         * \remarks Any exception escaping DownloadRelease is caught and reported as a
         *          human-readable failure in the returned result rather than propagating
         *          out of this polling call.
         */
        [[nodiscard]] std::optional<DownloadStatus> GetReleaseDownloadStatus() const;

        /**
         * \brief Reset the download async task state.
         */
        void ResetReleaseDownloadState();

        /**
         * \brief Requests the running download (if any) to abort as soon as possible.
         */
        void RequestAbortDownload();

        /**
         * \brief Waits for the running download (if any) to finish.
         */
        void WaitForDownloadToFinish();

        /**
         * \brief Checks the version of the installed product against the latest available release.
         * \return True (outdated) or false (up-to-date) on success; unexpected error string on failure.
         */
        [[nodiscard]] std::expected<bool, std::string> IsInstalledVersionOutdated();

        /**
         * \brief Returns true when a productBusyDetection configuration is present.
         */
        [[nodiscard]] bool HasProductBusyDetection() const;

        /**
         * \brief Checks whether any of the configured processes are currently running.
         * \return True if the product is in use, false if it is not; unexpected error string on
         *         hard enumeration failure (callers should treat this as "not in use" and proceed).
         */
        [[nodiscard]] std::expected<bool, std::string> IsProductInUse() const;

        /**
         * \brief Returns the configured poll interval (seconds), clamped to a sane minimum of 5s.
         *        Default: 60s.
         */
        [[nodiscard]] int GetProductBusyPollSeconds() const;

        /**
         * \brief Returns the configured maximum wait (minutes), clamped to [0, NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES].
         *        Default: NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES (3 hours).
         */
        [[nodiscard]] int GetProductBusyMaxWaitMinutes() const;

        /**
         * \brief Returns true when a process handle to terminate before update has been configured.
         */
        [[nodiscard]] bool HasTerminateProcessBeforeUpdate() const { return terminateProcessBeforeUpdate.has_value(); }

        [[nodiscard]] std::expected<void, std::string> CreateScheduledTask(
            const std::string& launchArgs = NV_CLI_BACKGROUND,
            registration::RegistrationScope scope = registration::RegistrationScope::CurrentUser) const;

        [[nodiscard]] std::expected<void, std::string> RemoveScheduledTask(
            registration::RegistrationScope scope = registration::RegistrationScope::CurrentUser) const;

        /**
         * \brief Confirms the running updater is installed on an administrator-protected
         *        path on the Windows system drive, with no reparse points.
         * \return Empty on success; unexpected error string on failure.
         */
        [[nodiscard]] std::expected<void, std::string> ValidateMachineWideRegistrationPath() const;

        /**
         * \brief Registers the updater executable in autostart for the given scope.
         * \param scope Current-user HKCU Run, or machine-wide HKLM Run.
         * \param launchArgs Optional launch arguments when run at autostart.
         *        When omitted, uses the scope default (`--autostart` or
         *        `--autostart --no-scheduled-task`).
         * \return Empty on success; unexpected error string on failure.
         */
        [[nodiscard]] std::expected<void, std::string> RegisterAutostart(
            registration::RegistrationScope scope = registration::RegistrationScope::CurrentUser,
            const std::optional<std::string>& launchArgs = std::nullopt) const;

        /**
         * \brief Removes the autostart entry for the given scope.
         *        A missing value or key is treated as success so uninstall is idempotent.
         * \return Empty on success; unexpected error string on failure.
         */
        [[nodiscard]] std::expected<void, std::string> RemoveAutostart(
            registration::RegistrationScope scope = registration::RegistrationScope::CurrentUser) const;

        /**
         * \brief Extracts the embedded self-updater DLL resource into our own app as ADS.
         * \return Empty on success; unexpected error string on failure.
         */
        [[nodiscard]] std::expected<void, std::string> ExtractSelfUpdater() const;

        /**
         * \brief Checks if the current app working directory can be written to.
         * \return True if we can write, false otherwise.
         */
        bool HasWritePermissions() const;

        /**
         * \brief Attempts to spawn the self-updater component.
         * \return Empty on success (end this process if the case); unexpected error string on failure.
         */
        [[nodiscard]] std::expected<void, std::string> RunSelfUpdater() const;

        // Recognize the private elevated entry point before normal configuration or UI initialization.
        [[nodiscard]] static std::optional<int> TryRunSelfUpdaterBootstrap(HINSTANCE instance);

        /**
         * \brief Attempts to bing up the up-to-date dialog.
         * \param force True to force despite silent flags being present.
         */
        void TryDisplayUpToDateDialog(bool force = false) const;

        /**
         * \brief Attempts to bring up a Task Dialog with error information.
         * \param header The header text of the Task Dialog.
         * \param body The body text of the Task Dialog.
         * \param force True to ignore silent flags.
         */
        void TryDisplayErrorDialog(const std::string& header, const std::string& body, bool force = false) const;

        /**
         * \brief Queries whether we're run as background or silent.
         * \return True if silent/background requested.
         */
        [[nodiscard]] bool IsSilent() const { return isSilent; }

        /**
         * \brief Checks whether an emergency URL is specified by the server.
         * \return True if URL is set, false otherwise.
         */
        [[nodiscard]] bool HasEmergencyUrlSet() const
        {
            return remote.instance.has_value() ? remote.instance.value().emergencyUrl.has_value() : false;
        }

        /**
         * \brief Executes the emergency URL with the default local URL handler.
         */
        void LaunchEmergencySite() const;

        /**
         * \brief Returns the exit code check settings, if any.
         * \return The optional ExitCodeCheck.
         */
        std::optional<ExitCodeCheck> ExitCodeCheck()
        {
            // check if our release has the settings first
            if (const auto* release = GetSelectedRelease(); release && release->exitCode.has_value())
            {
                return release->exitCode;
            }

            // fallback to instance-global value, if any
            return remote.instance.has_value() ? remote.instance.value().exitCode : std::nullopt;
        }

        /**
         * \brief Whether the selected release's setup should be launched elevated (As Administrator).
         *
         * \remark The runAsAdmin flag is server-controlled metadata and is therefore only honoured
         *         when the operator's configuration provides strong authenticity guarantees.
         *         Specifically it requires either:
         *           (a) signatureVerificationMode == Required — VerifyReleaseIntegrity() (called
         *               before ExecuteSetup) has already enforced a valid Authenticode chain, so
         *               the binary is guaranteed to be signed; or
         *           (b) --strict-verification was passed on the command line — a local, non-server-
         *               controlled opt-in that implies (a) and enforces additional checks.
         *         In the default WhenPresent / Disabled modes the flag is silently ignored so that a
         *         compromised server cannot trigger a UAC prompt for an unauthenticated payload.
         *
         * \return True only when elevation is requested AND authenticity conditions are satisfied.
         */
        bool RunAsAdmin()
        {
            // Determine the raw flag (release-level first, then instance-level fallback).
            const bool wantsAdmin = [&]() -> bool
            {
                if (const auto* release = GetSelectedRelease(); release && release->runAsAdmin.has_value())
                {
                    return release->runAsAdmin.value();
                }
                return remote.instance.has_value() && remote.instance.value().runAsAdmin.value_or(false);
            }();

            if (!wantsAdmin)
            {
                return false;
            }

            // Guard: only honour the server-supplied flag when the active verification
            // configuration mandates strong payload authenticity.
            const bool verificationIsStrong =
                (merged.signatureVerificationMode == SignatureVerificationMode::Required) ||
                strictVerification;

            if (!verificationIsStrong)
            {
                spdlog::warn("RunAsAdmin: runAsAdmin requested but signature verification mode is "
                             "not Required and --strict-verification is not active; "
                             "ignoring elevation request to prevent unauthenticated UAC prompt");
                return false;
            }

            return true;
        }

        /**
         * \brief Attempts to display the UAC info dialog.
         * \param force True to ignore silent flags, false otherwise (default).
         */
        void TryDisplayUACDialog(bool force = false) const;

        /**
         * \brief Gets the help URL, if provided.
         * \return The optional help URL, if set.
         */
        std::optional<std::string_view> GetHelpUrl() const
        {
            if (remote.instance && remote.instance->helpUrl)
                return std::string_view(*remote.instance->helpUrl);
            return std::nullopt;
        }

        /**
         * \brief Gets the help URL for installation failures, if provided.
         * \return The optional help URL, if set.
         */
        std::optional<std::string_view> GetInstallErrorUrl() const
        {
            if (!merged.installationErrorUrl.empty())
                return std::string_view(merged.installationErrorUrl);
            return std::nullopt;
        }

        /**
         * \brief Looks up a per-exit-code UI message entry for the given setup exit code.
         *
         * Uses the same release-over-instance precedence as ExitCodeCheck().
         *
         * \param exitCode The exit code returned by the setup process.
         * \return The matching ExitCodeMessage, or std::nullopt if none is configured.
         */
        std::optional<models::ExitCodeMessage> GetExitCodeMessage(DWORD exitCode)
        {
            const auto check = ExitCodeCheck();
            if (!check.has_value() || !check->messages.has_value())
            {
                return std::nullopt;
            }

            const auto& map = check->messages.value();
            auto it = map.find(std::to_string(exitCode));
            if (it == map.end() && exitCode > INT32_MAX)
                it = map.find(std::to_string(static_cast<int32_t>(exitCode))); // Legacy signed representation.
            if (it == map.end())
            {
                return std::nullopt;
            }

            return it->second;
        }

        /**
         * \brief Stores the current timestamp in a volatile isolated registry key.
         */
        [[nodiscard]] std::expected<void, std::string> SetPostponeData();

        /**
         * \brief Removes the postpone data from the registry, if any.
         */
        [[nodiscard]] std::expected<void, std::string> PurgePostponeData();

        /**
         * \brief Checks whether we're still in the postpone window.
         * \return True if we're still within a 24 hour window, false otherwise.
         */
        bool IsInPostponePeriod();

        /**
         * \brief Reads the persistent per-user update-notification preference.
         * \return True if the user disabled notifications; false if absent/enabled.
         *         Registry access failures are returned as unexpected.
         */
        [[nodiscard]] std::expected<bool, std::string> AreUpdatesDisabled() const;

        /**
         * \brief Persists or clears the per-user update-notification preference.
         * \param disabled True to opt out, false to restore the default (enabled).
         */
        [[nodiscard]] std::expected<void, std::string> SetUpdatesDisabled(bool disabled);

        /**
         * \brief Shows the offline native options dialog (--show-options).
         *
         * When notifications are disabled the user can re-enable them. Otherwise the
         * dialog reports that checks are already enabled. Does not contact the server.
         */
        [[nodiscard]] std::expected<void, UpdaterFailure> ShowUserOptionsDialog();

        /**
         * \brief Original updater path used for path-scoped state (parent path for
         *        trusted temporary copies).
         */
        [[nodiscard]] std::filesystem::path GetOriginalUpdaterPath() const;

        /**
         * \brief SHA-256 hex of the typed state identity (`id:` or `path:`).
         */
        [[nodiscard]] std::string GetStateIdentityHash() const;

        /**
         * \brief Uses the template engine to render a string consisting of inja syntax.
         * \param tpl The template string.
         * \param data The data to process in the template.
         * \return The rendered string or a template error.
         */
        std::expected<std::string, std::string> RenderInjaTemplate(const std::string& tpl, const json& data) const;

        bool InvokeSetupAsync(const std::stop_token&);

        /**
         * \brief Discards the completed setup task.
         *
         * Nonblocking guard, matching ResetVerifyState(): dropping the last reference to a
         * not-yet-ready shared_future created via std::async blocks the calling thread (the
         * render thread) until the background setup finishes. If the task is still running,
         * this is a no-op; call WaitForSetupToFinish() first (e.g. after requesting a stop)
         * when the task truly needs to end.
         */
        void ResetSetupState();

        /** Returned by GetSetupStatus when a setup task has been invoked. */
        struct SetupStatus
        {
            bool isRunning{};
            bool hasFinished{};
            std::optional<std::expected<SetupResult, UpdaterFailure>> result{};
        };

        /** \brief Polls the in-progress setup task.
         *  \return nullopt if no task was started; otherwise a SetupStatus snapshot.
         *  \remarks Any exception escaping ExecuteSetup is caught and reported as a
         *           human-readable failure in the returned result rather than propagating
         *           out of this polling call. */
        [[nodiscard]] std::optional<SetupStatus> GetSetupStatus() const;

        /**
         * \brief Blocks until the running setup task (if any) finishes.
         * \remarks Call stop_source::request_stop() on the token passed to InvokeSetupAsync
         *          first so the wait is bounded; ExecuteSetup observes it at safe points
         *          (e.g. CancellableWait on the launched installer process).
         */
        void WaitForSetupToFinish();

        /**
         * \brief Signals the inherited readiness event after this temporary child is authenticated.
         * \return Empty on success; unexpected when the event is missing or SetEvent fails.
         */
        [[nodiscard]] std::expected<void, std::string> SignalTemporaryReadiness();

        /**
         * \brief Copies this executable to the user temp directory and waits until that child is ready.
         * \return false when a temporary relaunch was not requested; true when the child signaled readiness.
         *         unexpected with the failure reason when the copy, launch, or handshake fails.
         */
        [[nodiscard]] std::expected<bool, std::string> TryRunTemporaryProcess() const;

        int GetSuccessExitCode(int exitCode) const
        {
            return this->overrideSuccessCode ? this->overriddenSuccessCode : exitCode;
        }

        /**
         * \brief Verifies the downloaded setup file integrity (checksum + Authenticode publisher pin).
         * \param stopToken Cooperative cancel observed between hash chunks (and before Authenticode).
         *                  Default (empty) token never stops — used by the synchronous silent-update path.
         * \return Empty on success; updater failure with an exit code and message otherwise.
         * \remarks Called between DownloadSucceeded and PrepareInstall in the UI state machine.
         *          Checksum: if present in the release it MUST match; absent = allowed in Relaxed, rejected in strict mode.
         *          Signature: governed by merged.signatureVerificationMode (WhenPresent / Required).
         */
        [[nodiscard]] std::expected<void, UpdaterFailure> VerifyReleaseIntegrity(std::stop_token stopToken = {});

        /**
         * \brief Launches VerifyReleaseIntegrity on a background thread with a fresh stop_source.
         * \return Empty on success; updater failure if one is already running or
         *         if the system cannot start the background thread (std::system_error).
         */
        std::expected<void, UpdaterFailure> VerifyReleaseIntegrityAsync();

        struct VerifyStatus
        {
            bool isVerifying{false};
            bool hasFinished{false};
            /** Populated only when hasFinished == true. */
            std::optional<std::expected<void, UpdaterFailure>> result;
        };

        /**
         * \brief Polls the background verification task without blocking.
         * \return nullopt if no task has been started; otherwise a VerifyStatus snapshot.
         * \remarks Any exception escaping VerifyReleaseIntegrity is caught and reported as
         *          a human-readable failure in the returned result rather than propagating
         *          out of this polling call.
         */
        [[nodiscard]] std::optional<VerifyStatus> GetVerifyStatus() const;

        /**
         * \brief Discards the completed or in-progress verification task.
         */
        void ResetVerifyState();

        /**
         * \brief Requests stop on the verify task's stop_source (if any), then blocks until it finishes.
         * \remarks Mirrors the download abort-then-wait pattern so shutdown never destroys
         *          InstanceConfig while hashing/Authenticode is still touching `this`.
         */
        void WaitForVerifyToFinish();

        /**
         * \brief Validates the Authenticode signature of a file and optionally pins the publisher.
         * \param filePath The file to verify.
         * \param releaseSig Optional per-release certificate pin (overrides global strategy).
         * \param policy The comparison policy to apply.
         * \param strategy The pin strategy to use.
         * \return Empty on success; updater failure with an exit code and message otherwise.
         */
        [[nodiscard]] std::expected<void, UpdaterFailure> VerifySetupSignature(
            const std::filesystem::path& filePath,
            const std::optional<models::SignatureConfig>& releaseSig,
            models::SignatureComparisonPolicy policy,
            models::SignatureVerificationStrategy strategy) const;

#if defined(NV_MANIFEST_PUBLIC_KEY)
        /**
         * \brief Verifies a detached minisign Ed25519 signature over the raw manifest body.
         * \param manifestBody The raw bytes of the fetched JSON.
         * \param minisigBody The raw contents of the .minisig sidecar file.
         * \return Empty on success; unexpected error string on failure.
         */
        [[nodiscard]] static std::expected<void, std::string> VerifyManifestSignature(
            const std::string& manifestBody,
            const std::string& minisigBody);

        /**
         * \brief Reads and enforces the manifest version anti-rollback counter from the registry.
         * \param signedVersion The monotonic version from the verified manifest.
         * \return Empty on success; updater failure on downgrade or rollback-state error.
         */
        [[nodiscard]] std::expected<void, UpdaterFailure> CheckAndUpdateManifestVersion(
            std::optional<uint64_t> signedVersion) const;
#endif
    };

    NLOHMANN_DEFINE_TYPE_NON_INTRUSIVE_WITH_DEFAULT(InstanceConfig, serverUrlTemplate, fallbackServerUrlTemplates, filenameRegex,
                                                    authority, network, stateId, channel)
}
