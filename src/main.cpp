#include "pch.h"
#include "Common.h"
#include "Util.h"
#include "WizardPage.h"
#include "InstanceConfig.hpp"
#include "DownloadAndInstall.hpp"
#include "SingleInstance.h"
#include "RegistrationScope.h"

#include <curlpp/cURLpp.hpp>
#include <imgui_internal.h>
#include <winrt/base.h>

#include <cstdlib>
#include <utility>


//
// Enable visual styles
//
#pragma comment(linker, "\"/manifestdependency:type='win32' \
name='Microsoft.Windows.Common-Controls' version='6.0.0.0' \
processorArchitecture='*' publicKeyToken='6595b64144ccf1df' language='*'\"")


#define AS_MB (1024 * 1024)

extern ImFont* G_Font_H1;
extern ImFont* G_Font_H2;
extern ImFont* G_Font_H3;

// Data
winrt::com_ptr<ID3D11Device> g_pd3dDevice;
static winrt::com_ptr<ID3D11DeviceContext> g_pd3dDeviceContext;
static winrt::com_ptr<IDXGISwapChain> g_pSwapChain;
static bool g_SwapChainOccluded = false;
static bool g_Minimized = false;
static UINT g_ResizeWidth = 0, g_ResizeHeight = 0;
static winrt::com_ptr<ID3D11RenderTargetView> g_mainRenderTargetView;
static bool g_Dx11BackendInitialized = false;

// Set by ui::IndeterminateProgressBar / the download ProgressBar; cleared at frame start.
bool g_AnimationActive = false;
// Extra frames after input so ImGui hover/click state and the next wizard page settle.
static int g_FramesToRender = 3;


// Forward declarations of helper functions
bool CreateDeviceD3D(HWND hWnd);
void CleanupDeviceD3D();
HRESULT CreateRenderTarget();
void CleanupRenderTarget();
void ShutdownDx11Backend();
bool RecreateDeviceD3D(HWND hWnd);
bool HandleDeviceLost(HWND hWnd, HRESULT hr);
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

//
// Product-in-use gate helpers
//

enum class WaitResult
{
    Timeout,
    SessionEnd,
};

// Atomic flag set by GateWndProc when WM_ENDSESSION arrives
static std::atomic_bool g_sessionEnding{false};

static LRESULT CALLBACK GateWndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    switch (msg)
    {
        case WM_QUERYENDSESSION:
            return TRUE; // never veto logoff/shutdown
        case WM_ENDSESSION:
            if (wParam)
                g_sessionEnding.store(true, std::memory_order_release);
            return 0;
        case WM_CLOSE:
            g_sessionEnding.store(true, std::memory_order_release);
            return 0;
        default:
            return DefWindowProcW(hWnd, msg, wParam, lParam);
    }
}

/** Creates a hidden top-level window that receives session-end broadcasts. */
static HWND CreateGateMessageWindow(HINSTANCE hInstance)
{
    static constexpr auto kGateClassName = L"NV_GateMessageWindow";

    WNDCLASSEXW wc = {};
    wc.cbSize = sizeof(wc);
    wc.lpfnWndProc = GateWndProc;
    wc.hInstance = hInstance;
    wc.lpszClassName = kGateClassName;
    RegisterClassExW(&wc); // idempotent; failure is harmless if already registered

    return CreateWindowExW(0, kGateClassName, nullptr, 0,
                           0, 0, 0, 0,
                           nullptr, nullptr, hInstance, nullptr);
}

/**
 * \brief Waits for up to \p seconds, pumping messages so session-end can be handled gracefully.
 * \return WaitResult::Timeout when the interval elapsed, WaitResult::SessionEnd when a
 *         logoff/shutdown signal was received.
 */
static WaitResult WakeableWait(int seconds)
{
    const DWORD deadlineMs = seconds * 1000u;
    DWORD elapsed = 0;
    DWORD waitStart = GetTickCount();

    while (elapsed < deadlineMs)
    {
        const DWORD remaining = deadlineMs - elapsed;
        const DWORD result = MsgWaitForMultipleObjectsEx(0, nullptr, remaining, QS_ALLINPUT, MWMO_INPUTAVAILABLE);

        if (result == WAIT_TIMEOUT || result == WAIT_FAILED)
        {
            break;
        }

        // Messages are available — drain the queue
        MSG msg = {};
        while (PeekMessageW(&msg, nullptr, 0, 0, PM_REMOVE))
        {
            if (msg.message == WM_QUIT)
                return WaitResult::SessionEnd;
            TranslateMessage(&msg);
            DispatchMessageW(&msg);
        }

        if (g_sessionEnding.load(std::memory_order_acquire))
        {
            return WaitResult::SessionEnd;
        }

        elapsed = GetTickCount() - waitStart;
    }

    return WaitResult::Timeout;
}

// DPI resizing
float g_scaleFactor = 1.0;
static std::optional<float> g_PendingDpiScale;
static bool g_PendingStyleUpdate = false;

// Active UI theme (dark / light), follows the OS and updated on WM_SETTINGCHANGE
static ui::Theme g_theme = ui::Theme::Dark;


int WINAPI WinMain(HINSTANCE hInstance, HINSTANCE hPrevInstance, PSTR szCmdLine, int iCmdShow)
{
    const BOOL safeDllSearch = SetDefaultDllDirectories(LOAD_LIBRARY_SEARCH_SYSTEM32);
    if (const auto bootstrap = models::InstanceConfig::TryRunSelfUpdaterBootstrap(safeDllSearch ? hInstance : nullptr))
        return *bootstrap;
    UNREFERENCED_PARAMETER(hPrevInstance);
    UNREFERENCED_PARAMETER(szCmdLine);

    SetProcessDpiAwarenessContext(DPI_AWARENESS_CONTEXT_PER_MONITOR_AWARE_V2);

    argh::parser cmdl;

    cmdl.add_params({
        NV_CLI_PARAM_LOG_LEVEL,
        NV_CLI_PARAM_LOG_TO_FILE,
        NV_CLI_PARAM_CHANNEL,
        NV_CLI_PARAM_ADD_HEADER,
        NV_CLI_PARAM_OVERRIDE_OK,
        NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE,
        NV_CLI_PARAM_LOCAL_VERSION,
        NV_CLI_PARAM_FORCE_LOCAL_VERSION,
        NV_CLI_PARAM_TEMPORARY_READY_EVENT
    });

#if !defined(NDEBUG)
    cmdl.add_params({NV_CLI_PARAM_SERVER_URL});
#endif

    const auto headerArgs = util::ParseCommandLineArguments(cmdl);
    if (!headerArgs)
    {
        // TODO: better fallback action?
        spdlog::critical("Failed to parse command line arguments: {}", headerArgs.error());
        return NV_E_CLI_PARSING;
    }

    DWORD earlyAbortCode = 0;

    // curlpp/libcurl global state must outlive all network activity, including
    // async image fetches owned by the static
    // changelog renderer in markdown.cpp. Initialise here so it spans the
    // entire application lifetime and is torn down after cfg (and every task it
    // owns) has been destroyed.
    curlpp::initialize();
    const auto curlppGuard = sg::make_scope_guard([] { curlpp::terminate(); });

    // updater configuration, defaults and app state
    models::InstanceConfig cfg(hInstance, cmdl, *headerArgs, &earlyAbortCode);

    if (earlyAbortCode == NV_E_INVALID_MODULE_NAME)
    {
        spdlog::critical("Invalid module name detected");
        cfg.TryDisplayErrorDialog(
            "Invalid updater file name detected",
            "The updater file name contains some invalid sequences, "
            "make sure you have 'Hide extensions for known file types' "
            "turned OFF in Windows Explorer, fix the file name and try again."
            );
        return (int)earlyAbortCode;
    }

    if (earlyAbortCode)
    {
        spdlog::critical("Instance initialization failed");
        // The parent is waiting for readiness and reports the handoff failure. A modal dialog
        // here would keep the child alive until that wait times out.
        if (earlyAbortCode != NV_E_TEMPORARY_HANDOFF)
        {
            cfg.TryDisplayErrorDialog(
                "Instance initialization failed",
                std::format("Booting the updater failed with error code {}", earlyAbortCode)
                );
        }
        return (int)earlyAbortCode;
    }

    // The parent is still alive here and still owns the original-path instance lock.
    // Signal only after configuration initialization so it can exit and hand off that lock.
    if (cfg.IsTemporaryCopy())
    {
        if (const auto ready = cfg.SignalTemporaryReadiness(); !ready)
        {
            spdlog::critical("Failed to signal temporary-copy readiness: {}", ready.error());
            return NV_E_TEMPORARY_HANDOFF;
        }
    }

#pragma region Single-instance guard

    // Serialize concurrent invocations for the same updater executable path.
    // Temporary copies wait briefly so the parent can hand off ownership cleanly.
    std::optional<single_instance::Guard> instanceGuard;
    {
        auto acquire = single_instance::AcquireResult::TryAcquire(
            cfg.GetSingleInstanceIdentityPath(),
            cfg.IsTemporaryCopy());

        if (!acquire)
        {
            spdlog::critical("Failed to acquire single-instance lock: {}", acquire.error());
            cfg.TryDisplayErrorDialog("Failed to acquire single-instance lock", acquire.error());
            return NV_E_INVALID_PARAMETERS;
        }

        if (acquire->status == single_instance::AcquireStatus::Duplicate)
        {
            return cfg.GetSuccessExitCode(NV_S_INSTANCE_ALREADY_RUNNING);
        }

        instanceGuard = std::move(acquire->guard);
    }

#pragma endregion

    const auto registrationScope = registration::ResolveScope(cmdl[ {NV_CLI_MACHINE_WIDE} ]);
    const auto requireMachineWideElevation = [&]() -> std::optional<int>
    {
        if (registrationScope != registration::RegistrationScope::Machine)
        {
            return std::nullopt;
        }

        const auto elevated = winapi::IsProcessElevated();
        if (!elevated)
        {
            spdlog::critical("Failed to query process elevation: {}", elevated.error());
            cfg.TryDisplayErrorDialog("Machine-wide registration requires elevation", elevated.error());
            return NV_E_ELEVATION_REQUIRED;
        }
        if (!*elevated)
        {
            constexpr auto message =
                "Machine-wide registration requires an elevated Administrator or SYSTEM process. "
                "Re-run --install or --uninstall with --machine-wide from an elevated prompt or installer.";
            spdlog::critical("{}", message);
            cfg.TryDisplayErrorDialog("Machine-wide registration requires elevation", message);
            return NV_E_ELEVATION_REQUIRED;
        }
        return std::nullopt;
    };
    const auto requireMachineWidePath = [&]() -> std::optional<int>
    {
        if (registrationScope != registration::RegistrationScope::Machine)
        {
            return std::nullopt;
        }

        if (const auto pathRet = cfg.ValidateMachineWideRegistrationPath(); !pathRet)
        {
            spdlog::critical("{}", pathRet.error());
            cfg.TryDisplayErrorDialog("Machine-wide registration requires a protected install path", pathRet.error());
            return NV_E_MACHINE_WIDE_PATH;
        }
        return std::nullopt;
    };

#pragma region Install command

    // actions to perform when install is instructed
#ifndef NV_FLAGS_ALWAYS_RUN_INSTALL
    if (!cmdl[ {NV_CLI_TEMPORARY} ] && cmdl[ {NV_CLI_INSTALL} ])
    {
#endif
        if (const auto elevationError = requireMachineWideElevation())
        {
            return *elevationError;
        }
        if (const auto pathError = requireMachineWidePath())
        {
            return *pathError;
        }

        if (registrationScope == registration::RegistrationScope::Machine)
        {
            if (const auto leftover = cfg.RemoveAutostart(registration::RegistrationScope::CurrentUser); !leftover)
            {
                spdlog::critical("Failed to remove leftover per-user autostart: {}", leftover.error());
                cfg.TryDisplayErrorDialog("Failed to remove leftover per-user autostart", leftover.error());
                return NV_E_AUTOSTART;
            }
        }

        if (!cmdl[ {NV_CLI_NO_AUTOSTART} ])
        {
            if (const auto autoRet = cfg.RegisterAutostart(registrationScope); !autoRet)
            {
                // TODO: better fallback action?

                spdlog::critical("Failed to register in autostart: {}", autoRet.error());
                cfg.TryDisplayErrorDialog("Failed to register in autostart", autoRet.error());
                return NV_E_AUTOSTART;
            }
        }

        if (!cmdl[ {NV_CLI_NO_SCHEDULED_TASK} ])
        {
            if (const auto taskRet = cfg.CreateScheduledTask(NV_CLI_BACKGROUND, registrationScope); !taskRet)
            {
                // TODO: better fallback action?

                // Machine-wide logon skips task recreation, so a leftover HKLM Run
                // entry would not heal a missing task on the next sign-in.
                if (registrationScope == registration::RegistrationScope::Machine &&
                    !cmdl[ {NV_CLI_NO_AUTOSTART} ])
                {
                    if (const auto rollback = cfg.RemoveAutostart(registrationScope); !rollback)
                    {
                        spdlog::error("Failed to roll back machine-wide autostart after task creation failed: {}",
                                      rollback.error());
                    }
                }

                spdlog::critical("Failed to (re-)create Scheduled Task: {}", taskRet.error());
                cfg.TryDisplayErrorDialog("Failed to create scheduled task", taskRet.error());
                return NV_E_SCHEDULED_TASK;
            }
        }

        if (const auto extRet = cfg.ExtractSelfUpdater(); !extRet)
        {
            // TODO: better fallback action?

            spdlog::critical("Failed to extract self-updater: {}", extRet.error());
            cfg.TryDisplayErrorDialog("Failed to extract self-updater", extRet.error());
            return NV_E_EXTRACT_SELF_UPDATE;
        }

#ifndef NV_FLAGS_ALWAYS_RUN_INSTALL
        spdlog::info("Installation tasks finished successfully");

        return cfg.GetSuccessExitCode(NV_S_INSTALL);
    }
#endif

#pragma endregion

#pragma region Autostart tasks

    // actions to perform when running in autostart
    if (registration::ShouldRecreateTaskOnAutostart(
            cmdl[ {NV_CLI_TEMPORARY} ], cmdl[ {NV_CLI_AUTOSTART} ], cmdl[ {NV_CLI_NO_SCHEDULED_TASK} ]))
    {
        if (const auto ret = cfg.CreateScheduledTask(); !ret)
        {
            spdlog::error("Failed to (re-)create Scheduled Task: {}", ret.error());
            cfg.TryDisplayErrorDialog("Failed to create scheduled task", ret.error());

            // TODO: anything else we can do in this case?
        }
    }

#pragma endregion

#pragma region Uninstall command

    // uninstall tasks
    if (!cmdl[ {NV_CLI_TEMPORARY} ] && cmdl[ {NV_CLI_UNINSTALL} ])
    {
        if (const auto elevationError = requireMachineWideElevation())
        {
            return *elevationError;
        }
        if (const auto pathError = requireMachineWidePath())
        {
            return *pathError;
        }

        if (const auto autoRet = cfg.RemoveAutostart(registrationScope); !autoRet)
        {
            // TODO: better fallback action?

            spdlog::critical("Failed to de-register from autostart: {}", autoRet.error());
            cfg.TryDisplayErrorDialog("Failed to de-register from autostart", autoRet.error());
            return NV_E_AUTOSTART;
        }

        if (const auto taskRet = cfg.RemoveScheduledTask(registrationScope); !taskRet)
        {
            // TODO: better fallback action?

            spdlog::critical("Failed to delete scheduled task: {}", taskRet.error());
            cfg.TryDisplayErrorDialog("Failed to delete scheduled task", taskRet.error());
            return NV_E_SCHEDULED_TASK;
        }

        return cfg.GetSuccessExitCode(NV_S_INSTALL);
    }

#pragma endregion

    // purge postpone data, if any
    if (cmdl[ {NV_CLI_PURGE_POSTPONE} ])
    {
        if (const auto r = cfg.PurgePostponeData(); !r)
        {
            spdlog::error("Failed to purge postpone data: {}", r.error());
            return NV_E_POSTPONE_PURGE_FAILED;
        }
        return cfg.GetSuccessExitCode(NV_S_POSTPONE_PURGE);
    }

    // Offline recovery / inspection of the persistent user preference. Must run
    // before RequestUpdateInfo so a disabled updater can still re-enable checks.
    if (cmdl[ {NV_CLI_SHOW_OPTIONS} ])
    {
        if (const auto r = cfg.ShowUserOptionsDialog(); !r)
        {
            spdlog::error("Failed to show updater options: {}", r.error().message);
            cfg.TryDisplayErrorDialog("Failed to show updater options", r.error().message);
            return r.error().exitCode;
        }
        return cfg.GetSuccessExitCode(NV_S_SHOW_OPTIONS);
    }

    if (const auto disabled = cfg.AreUpdatesDisabled(); !disabled)
    {
        spdlog::error("Failed to read update-notification preference: {}", disabled.error());
        cfg.TryDisplayErrorDialog("Failed to read update-notification preference", disabled.error());
        return NV_E_UPDATES_DISABLED_QUERY_FAILED;
    }
    else if (*disabled)
    {
        spdlog::info("Update notifications are disabled by user preference, skipping update check");
        return cfg.GetSuccessExitCode(NV_S_UPDATES_DISABLED);
    }

    // contact update server and get latest state and config
    if (const auto ret = cfg.RequestUpdateInfo(); !ret)
    {
        // TODO: add fallback actions

        spdlog::critical("Failed to get server response: {}", ret.error().message);
        cfg.TryDisplayErrorDialog("Failed to get server response", ret.error().message);
        return ret.error().exitCode;
    }

    // launches emergency URL in default browser, if any
    if (!cfg.IsSilent() && cfg.HasEmergencyUrlSet())
    {
        cfg.LaunchEmergencySite();
    }

    // check for updater updates - updateception :D
    if (!cmdl[ {NV_CLI_TEMPORARY} ] && (!cmdl[ {NV_CLI_SKIP_SELF_UPDATE} ] && cfg.IsNewerUpdaterAvailable()))
    {
        spdlog::debug("Newer updater version available, invoking self-update");

        if (const auto selfUpdate = cfg.RunSelfUpdater(); selfUpdate)
        {
            return cfg.GetSuccessExitCode(NV_S_SELF_UPDATER);
        }
        else
        {
            spdlog::error("Failed to invoke self-update: {}", selfUpdate.error());
        }
    }

    // run local product detection
    const auto outdated = cfg.IsInstalledVersionOutdated();
    if (!outdated)
    {
        // TODO: add error handling

        spdlog::critical("Failed to detect installed product version: {}", outdated.error());
        cfg.TryDisplayErrorDialog("Failed to detect installed product version", outdated.error());
        return NV_E_PRODUCT_DETECTION;
    }

    // we're up2date and silent, exit
    if (!*outdated)
    {
        spdlog::info("Installed software is up-to-date");
        cfg.TryDisplayUpToDateDialog();
        return cfg.GetSuccessExitCode(NV_S_UP_TO_DATE);
    }

    // there's a pending update but user chose to postpone
    if (cfg.IsInPostponePeriod())
    {
        spdlog::info("Postpone period active, exiting");
        return cfg.GetSuccessExitCode(NV_S_POSTPONE_PERIOD);
    }

    // Install a pending update from a temporary copy so replacing this executable cannot
    // fail because the file is in use. Up-to-date and postponed runs stay in this process.
    if (const auto handoff = cfg.TryRunTemporaryProcess(); !handoff)
    {
        spdlog::critical("Failed to launch temporary updater copy: {}", handoff.error());
        cfg.TryDisplayErrorDialog("Failed to launch temporary updater copy", handoff.error());
        return NV_E_TEMPORARY_HANDOFF;
    }
    else if (*handoff)
    {
        return cfg.GetSuccessExitCode(NV_S_LAUNCHED_TEMPORARY);
    }

#pragma region Product-in-use gate

    // If the watched product is currently running, defer the update notification until it closes
    // rather than popping a dialog on top of it. The wait is bounded to NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES
    // so the process can never run indefinitely. MsgWaitForMultipleObjectsEx keeps the process
    // responsive to logoff/shutdown throughout the wait.
    if (!cmdl[ {NV_CLI_IGNORE_PRODUCT_IN_USE} ] && !cfg.HasTerminateProcessBeforeUpdate()
        && cfg.HasProductBusyDetection())
    {
        const int pollSeconds = cfg.GetProductBusyPollSeconds();
        const int maxSeconds  = cfg.GetProductBusyMaxWaitMinutes() * 60;
        int waitedSeconds = 0;

        const HWND gateWnd = CreateGateMessageWindow(hInstance);
        auto gateGuard = sg::make_scope_guard([&] { if (gateWnd) DestroyWindow(gateWnd); });

        while (true)
        {
            const auto inUse = cfg.IsProductInUse();
            if (!inUse)
            {
                spdlog::warn("Product-in-use detection failed: {}; proceeding with update", inUse.error());
                break;
            }
            if (!*inUse)
            {
                spdlog::debug("Product is no longer in use; proceeding with update notification");
                break;
            }

            // Hard safety cap: never wait longer than the configured ceiling in a single run
            if (waitedSeconds >= maxSeconds)
            {
                spdlog::info("Product still in use after {} min; aborting wait, will retry next run",
                             maxSeconds / 60);
                return cfg.GetSuccessExitCode(NV_S_PRODUCT_IN_USE_TIMEOUT);
            }

            // Clamp the final wait so we exit right at the boundary rather than overshooting
            const int waitSeconds = (std::min)(pollSeconds, maxSeconds - waitedSeconds);
            spdlog::debug("Product in use; re-checking in {}s ({}/{}s waited)", waitSeconds, waitedSeconds, maxSeconds);

            if (WakeableWait(waitSeconds) == WaitResult::SessionEnd)
            {
                spdlog::info("Session ending (logoff/shutdown) while waiting for product; exiting gracefully");
                return cfg.GetSuccessExitCode(NV_S_PRODUCT_IN_USE_TIMEOUT);
            }

            waitedSeconds += waitSeconds;
        }
    }

#pragma endregion

#pragma region Busy state check

    // check if we are currently bothering the user
    if (!cmdl[ {NV_CLI_IGNORE_BUSY_STATE} ] && cfg.IsSilent())
    {
        const auto gateWnd = CreateGateMessageWindow(hInstance);
        const auto gateGuard = sg::make_scope_guard([&] { if (gateWnd) DestroyWindow(gateWnd); });
        for (int attempt = 1;; ++attempt)
        {
            QUERY_USER_NOTIFICATION_STATE state = {};
            if (const HRESULT hr = SHQueryUserNotificationState(&state); FAILED(hr))
            {
                spdlog::warn("Querying notification state failed with HRESULT {}", hr);
                break;
            }
            if (state == QUNS_ACCEPTS_NOTIFICATIONS)
                break;
            if (attempt == 30)
                return NV_E_BUSY;
            if (WakeableWait(60) == WaitResult::SessionEnd)
                return cfg.GetSuccessExitCode(NV_S_PRODUCT_IN_USE_TIMEOUT);
        }
    }

#pragma endregion

#pragma region Silent update

    if (cmdl[ {NV_CLI_SILENT_UPDATE} ])
    {
        spdlog::info("Silent update mode: downloading and installing update");

        std::stop_source silentStopSource;

        // Download: no progress reporting needed in headless mode
        try
        {
            if (!cfg.DownloadReleaseAsync(cfg.GetSelectedReleaseId(),
                [](void*, double, double, double, double) -> int { return CURLE_OK; }))
            {
                spdlog::error("Silent update: failed to start download");
                cfg.TryDisplayErrorDialog("Silent update failed", "Failed to start download");
                return NV_E_DOWNLOAD_FAILED;
            }
        }
        catch (const std::exception& e)
        {
            spdlog::error("Silent update: failed to launch download: {}", e.what());
            cfg.TryDisplayErrorDialog("Silent update failed", "Failed to start download");
            return NV_E_DOWNLOAD_FAILED;
        }

        cfg.WaitForDownloadToFinish();

        const auto dlStatus = cfg.GetReleaseDownloadStatus();
        cfg.ResetReleaseDownloadState();

        if (!dlStatus.has_value() || !dlStatus->hasFinished
            || !dlStatus->result.has_value() || !dlStatus->result->has_value())
        {
            const std::string dlError = (dlStatus.has_value() && dlStatus->result.has_value())
                                            ? dlStatus->result->error()
                                            : "Download did not complete";
            spdlog::critical("Silent update: download failed: {}", dlError);
            cfg.TryDisplayErrorDialog("Silent update failed", dlError);
            return NV_E_DOWNLOAD_FAILED;
        }

        spdlog::info("Silent update: download succeeded, verifying integrity");

        if (const auto verResult = cfg.VerifyReleaseIntegrity(); !verResult)
        {
            spdlog::critical("Silent update: verification failed: {}", verResult.error().message);
            cfg.TryDisplayErrorDialog("Silent update failed", verResult.error().message);
            return verResult.error().exitCode;
        }

        spdlog::info("Silent update: verification passed, launching setup");

        bool setupLaunched = false;
        try
        {
            setupLaunched = cfg.InvokeSetupAsync(silentStopSource.get_token());
        }
        catch (const std::exception& e)
        {
            spdlog::error("Silent update: failed to launch setup: {}", e.what());
        }
        if (!setupLaunched)
        {
            spdlog::critical("Silent update: failed to launch setup (already in progress?)");
            cfg.TryDisplayErrorDialog("Silent update failed", "Failed to launch setup process");
            return NV_E_SETUP_LAUNCH_FAILED;
        }

        // Poll setup status; setup runs a child process so we just spin-wait.
        for (;;)
        {
            const auto setupStatus = cfg.GetSetupStatus();

            if (!setupStatus.has_value())
            {
                spdlog::critical("Silent update: setup task not found after launch");
                cfg.TryDisplayErrorDialog("Silent update failed", "Setup task not found after launch");
                return NV_E_SETUP_FAILED;
            }

            if (setupStatus->isRunning)
            {
                Sleep(250);
                continue;
            }

            cfg.ResetSetupState();
            if (setupStatus->hasFinished && setupStatus->result.has_value())
            {
                const auto& setupResult = *setupStatus->result;
                if (setupResult.has_value() && setupResult->succeeded)
                {
                    spdlog::info("Silent update: setup finished successfully; exitCode={}",
                                 setupResult->exitCode);
                    return cfg.GetSuccessExitCode(NV_S_UPDATE_FINISHED);
                }

                const std::string detail = setupResult.has_value()
                    ? std::format("Setup failed with exit code {}", setupResult->exitCode)
                    : setupResult.error().message;
                spdlog::critical("Silent update: setup failed: {}", detail);
                cfg.TryDisplayErrorDialog("Silent update failed", detail);
                return setupResult.has_value() ? NV_E_SETUP_FAILED : setupResult.error().exitCode;
            }

            // Neither running nor finished with a result — treat as failure.
            spdlog::critical("Silent update: setup ended in unknown state");
            cfg.TryDisplayErrorDialog("Silent update failed", "Setup ended in unknown state");
            return NV_E_SETUP_FAILED;
        }
    }

#pragma endregion

    //
    // Main GUI creation
    //

    constexpr int windowWidth = 640, windowHeight = 512;

    const auto windowTitle = nefarius::utilities::ConvertToWide(cfg.GetWindowTitle());

    //
    // Create application window and class
    //    

    WNDCLASSEXW wc = {
        sizeof(wc),
        CS_CLASSDC,
        WndProc,
        0L, 0L,
        hInstance,
        LoadIcon(hInstance, MAKEINTRESOURCE(IDI_ICON_MAIN)), nullptr, nullptr, nullptr,
        L"NefariusViciusUpdaterClass",
        nullptr
    };
    if (!::RegisterClassExW(&wc))
    {
        spdlog::error("Failed to register main window class: {}", winapi::GetLastErrorStdStr());
        return NV_E_CREATE_D3D_DEVICE;
    }
    const auto unregisterClass = sg::make_scope_guard([&] { ::UnregisterClassW(wc.lpszClassName, wc.hInstance); });
    const HWND hwnd = ::CreateWindowW(
        wc.lpszClassName, windowTitle.c_str(),
        WS_OVERLAPPEDWINDOW & ~WS_MAXIMIZEBOX & ~WS_THICKFRAME,
        CW_USEDEFAULT, CW_USEDEFAULT, windowWidth, windowHeight,
        nullptr, nullptr, wc.hInstance, nullptr
        );
    if (!hwnd)
    {
        spdlog::error("Failed to create main window: {}", winapi::GetLastErrorStdStr());
        return NV_E_CREATE_D3D_DEVICE;
    }
    const auto destroyWindow = sg::make_scope_guard([&] { ::DestroyWindow(hwnd); });

    // Initialize Direct3D
    const auto cleanupDevice = sg::make_scope_guard([] { CleanupDeviceD3D(); });
    if (!CreateDeviceD3D(hwnd))
        return NV_E_CREATE_D3D_DEVICE;

    cfg.SetWindowHandle(hwnd);
    cfg.ApplyCustomWindowIcon(hwnd);

    // Setup Dear ImGui context
    IMGUI_CHECKVERSION();
    ImGui::CreateContext();
    const auto destroyImGui = sg::make_scope_guard([] { ImGui::DestroyContext(); });

    // Enable keyboard navigation without persisting Dear ImGui settings.
    ImGuiIO& io = ImGui::GetIO();
    io.ConfigFlags |= ImGuiConfigFlags_NavEnableKeyboard;
    io.IniFilename = nullptr;
    io.LogFilename = nullptr;

    // Setup Platform/Renderer backends
    if (!ImGui_ImplWin32_Init(hwnd))
    {
        spdlog::error("Failed to initialize the ImGui Win32 backend");
        return NV_E_CREATE_D3D_DEVICE;
    }
    const auto shutdownWin32 = sg::make_scope_guard([] { ImGui_ImplWin32_Shutdown(); });
    g_Dx11BackendInitialized = ImGui_ImplDX11_Init(g_pd3dDevice.get(), g_pd3dDeviceContext.get());
    if (!g_Dx11BackendInitialized)
    {
        spdlog::error("Failed to initialize the ImGui DX11 backend");
        return NV_E_CREATE_D3D_DEVICE;
    }
    const auto shutdownDx11 = sg::make_scope_guard([] { ShutdownDx11Backend(); });
    const auto shutdownMarkdown = sg::make_scope_guard([] { markdown::Shutdown(); });

#define SCALED(_val_)   ((_val_) * g_scaleFactor)

#pragma warning(disable : 4244)

    // get DPI scale
    const UINT dpi = GetDpiForWindow(hwnd);
    spdlog::debug("GetDpiForWindow(hwnd) = {}", dpi);
    if (dpi != 0)
        g_scaleFactor = static_cast<float>(dpi) / USER_DEFAULT_SCREEN_DPI;
    spdlog::debug("scaleFactor = {}", g_scaleFactor);
    const int windowWidthPx = (int)SCALED(windowWidth);
    const int windowHeightPx = (int)SCALED(windowHeight);

    // Get the screen width and height
    int screenWidth = GetSystemMetrics(SM_CXSCREEN);  // Screen width
    int screenHeight = GetSystemMetrics(SM_CYSCREEN); // Screen height

    // Calculate the window's position to center it
    int xPos = (screenWidth - windowWidthPx) / 2;
    int yPos = (screenHeight - windowHeightPx) / 2;

    ::SetWindowPos(
        hwnd,
        HWND_TOP,
        xPos, yPos,
        windowWidthPx,
        windowHeightPx,
        SWP_NOZORDER
        );

#pragma warning(default : 4244)

    // Fonts are scaled by rebuilding the atlas (see ui::LoadFonts). Do not also use FontGlobalScale,
    // otherwise the effective font size becomes scale^2 on high DPI displays.
    ImGui::GetIO().FontGlobalScale = 1.0f;

    if (const auto lightTheme = winapi::IsLightThemeActive())
        g_theme = *lightTheme ? ui::Theme::Light : ui::Theme::Dark;
    else
    {
        spdlog::warn("Could not read Windows app theme, defaulting to dark: {}", lightTheme.error());
        g_theme = ui::Theme::Dark;
    }
    ui::LoadFonts(hInstance, 16, g_scaleFactor);
    ui::ApplyImGuiStyle(g_theme, g_scaleFactor);

    winapi::SetDarkMode(hwnd, g_theme == ui::Theme::Dark);

    // Show the window
    ::ShowWindow(hwnd, iCmdShow);
    ::UpdateWindow(hwnd);

    // Honour any activation request that arrived before the window existed.
    if (instanceGuard && instanceGuard->ConsumeActivationRequest())
    {
        single_instance::Guard::ActivateWindow(hwnd);
    }

    ImVec4 clear_color = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];

    // The GUI uses the filtered/sorted releases from RequestUpdateInfo() for
    // this entire run. Selection changes the index, not the underlying list.
    struct ReleaseLabels
    {
        std::string published;
        std::string size;
    };
    std::vector<ReleaseLabels> releaseLabels;
    if (!cfg.HasSingleRelease())
    {
        const auto& releases = cfg.GetReleases();
        releaseLabels.reserve(releases.size());
        for (const auto& release : releases)
            releaseLabels.push_back({util::FormatPublishedDate(release.publishedAt),
                                     util::FormatByteSize(release.downloadSize)});
    }

    auto currentPage = WizardPage::Start;
    auto instStep = DownloadAndInstallStep::Begin;
    bool isCancelDisabled = false;
    DWORD status = ERROR_SUCCESS;
    DWORD lastExitCode = 0;
    DWORD lastWin32Error = ERROR_SUCCESS;
    const auto resetInstallResult = [&]
    {
        status = ERROR_SUCCESS;
        lastExitCode = 0;
        lastWin32Error = ERROR_SUCCESS;
        cfg.SetLastDownloadError({});
    };
    std::once_flag errorUrlTriggered;
    std::stop_source stopSource;

#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
    // E2E-only: lets the lifecycle test harness (tests/e2e) drive the wizard to the
    // download/verify/install steps without simulating mouse clicks against an ImGui
    // window (which has no OS accessibility tree), so it can send WM_CLOSE while a
    // download/verify/setup/image-fetch task is genuinely in flight. Compiled only into
    // E2E test binaries -- NV_FLAGS_ALLOW_HTTP_DOWNLOAD is never defined for production
    // builds -- and still requires an explicit opt-in env var so no existing E2E scenario
    // changes behavior.
    const bool e2eAutoAdvanceWizard = [] {
        char* value = nullptr;
        size_t len = 0;
        const bool isSet = _dupenv_s(&value, &len, "NV_E2E_AUTO_ADVANCE") == 0 && value != nullptr;
        free(value);
        return isSet;
    }();
#endif

    // Main loop
    DWORD timeoutMs = 0;
    bool done = false;
    while (!done)
    {
        HANDLE activationEvent = nullptr;
        DWORD handleCount = 0;
        if (instanceGuard)
        {
            activationEvent = instanceGuard->GetActivationEvent();
            if (activationEvent)
                handleCount = 1;
        }

        // MWMO_INPUTAVAILABLE is required because PeekMessage marks messages as seen;
        // without it a leftover QS_* bit would make the next wait return immediately.
        const DWORD waitResult = MsgWaitForMultipleObjectsEx(
            handleCount,
            handleCount ? &activationEvent : nullptr,
            timeoutMs,
            QS_ALLINPUT,
            MWMO_INPUTAVAILABLE);

        if (handleCount != 0 && waitResult == WAIT_OBJECT_0)
        {
            // Auto-reset event: WAIT_OBJECT_0 already consumed the signal.
            single_instance::Guard::ActivateWindow(hwnd);
            g_FramesToRender = 3;
        }
        else if (waitResult == WAIT_FAILED)
        {
            spdlog::warn("MsgWaitForMultipleObjectsEx failed: {}", winapi::GetLastErrorStdStr());
        }

        // Poll and handle messages (inputs, window resize, etc.)
        // See the WndProc() function below for our to dispatch events to the Win32 backend.
        MSG msg;
        bool dispatched = false;
        while (::PeekMessageW(&msg, nullptr, 0U, 0U, PM_REMOVE))
        {
            ::TranslateMessage(&msg);
            ::DispatchMessageW(&msg);
            dispatched = true;
            if (msg.message == WM_QUIT)
                done = true;
        }
        if (dispatched)
            g_FramesToRender = 3;
        if (done)
        {
            // Cooperatively cancel any in-progress setup (ExecuteSetup observes this token,
            // e.g. via CancellableWait on the launched installer process) before waiting for
            // it, so closing the window can never hang on an installer that would otherwise
            // run to completion on its own schedule.
            stopSource.request_stop();

            cfg.RequestAbortDownload();
            markdown::Shutdown();
            cfg.WaitForDownloadToFinish();
            cfg.WaitForSetupToFinish();
            cfg.WaitForVerifyToFinish();
            break;
        }

        if (g_Minimized)
        {
            // Restore, activation and close all wake through the Win32 queue/event.
            timeoutMs = INFINITE;
            continue;
        }

        // Legacy blt-model swap chains report occlusion; flip-model uses g_Minimized instead.
        if (g_SwapChainOccluded && g_pSwapChain)
        {
            const HRESULT testHr = g_pSwapChain->Present(0, DXGI_PRESENT_TEST);
            if (!HandleDeviceLost(hwnd, testHr))
            {
                status = NV_E_CREATE_D3D_DEVICE;
                PostQuitMessage(static_cast<int>(status));
                timeoutMs = 0;
                continue;
            }
            if (testHr == DXGI_STATUS_OCCLUDED)
            {
                timeoutMs = 250;
                continue;
            }
        }
        g_SwapChainOccluded = false;

        // Handle window resize (we don't resize directly in the WM_SIZE handler)
        if (g_ResizeWidth != 0 && g_ResizeHeight != 0)
        {
            CleanupRenderTarget();
            const HRESULT resizeHr = g_pSwapChain->ResizeBuffers(
                0, g_ResizeWidth, g_ResizeHeight, DXGI_FORMAT_UNKNOWN, 0);
            g_ResizeWidth = g_ResizeHeight = 0;
            if (!HandleDeviceLost(hwnd, resizeHr) ||
                (SUCCEEDED(resizeHr) && !HandleDeviceLost(hwnd, CreateRenderTarget())))
            {
                status = NV_E_CREATE_D3D_DEVICE;
                PostQuitMessage(static_cast<int>(status));
                timeoutMs = 0;
                continue;
            }
        }

        // Native modal dialogs can dispatch DPI/theme messages during an ImGui
        // frame. Only rebuild the atlas and reset style when no frame is active.
        if (const auto pendingDpi = std::exchange(g_PendingDpiScale, std::nullopt))
        {
            g_scaleFactor = *pendingDpi;
            spdlog::debug("Updated DPI scale factor to {}", g_scaleFactor);
            ImGui_ImplDX11_InvalidateDeviceObjects();
            ui::LoadFonts(hInstance, 16.0f, g_scaleFactor);
            g_PendingStyleUpdate = true;
        }
        if (std::exchange(g_PendingStyleUpdate, false))
            ui::ApplyImGuiStyle(g_theme, g_scaleFactor);

        // Start the Dear ImGui frame
        g_AnimationActive = false;
        ImGui_ImplDX11_NewFrame();
        ImGui_ImplWin32_NewFrame();
        ImGui::NewFrame();
        markdown::UpdateImages();

#pragma region Main ImGui content building

        const auto pageAtFrameStart = currentPage;
        const auto stepAtFrameStart = instStep;
        ImGuiWindowFlags flags =
            ImGuiWindowFlags_NoCollapse | ImGuiWindowFlags_NoMove | ImGuiWindowFlags_NoResize |
            ImGuiWindowFlags_NoTitleBar | ImGuiWindowFlags_NoScrollbar | ImGuiWindowFlags_NoScrollWithMouse;

        const ImGuiViewport* mainViewport = ImGui::GetMainViewport();
        ImGui::SetNextWindowPos(mainViewport->WorkPos);
        ImGui::SetNextWindowSize(mainViewport->WorkSize);

        ImGui::Begin("MainWindow", nullptr, flags);

        const bool installFailed = instStep == DownloadAndInstallStep::DownloadFailed ||
                                   instStep == DownloadAndInstallStep::VerificationFailed ||
                                   instStep == DownloadAndInstallStep::InstallFailed;
        ImGui::BeginDisabled(currentPage == WizardPage::Start || currentPage == WizardPage::Finish ||
                            (currentPage == WizardPage::DownloadAndInstall && !installFailed));
        if (ImGui::Button(ICON_FK_ARROW_LEFT))
        {
            resetInstallResult();
            --currentPage;

            if (currentPage == WizardPage::MultipleVersionsOverview && cfg.HasSingleRelease())
            {
                --currentPage;
            }
        }
        ImGui::EndDisabled();
        isCancelDisabled = false;

        ImGui::SameLine();
        ImGui::Text("Found Updates for %s", cfg.GetProductName().c_str());

        const float leftBorderIndent = SCALED(40.0f);

        // Footer geometry — computed once per frame in window-local coordinates so it
        // is correct at any DPI scale without relying on viewport WorkSize magic numbers.
        const float footerButtonY = ImGui::GetWindowHeight()
                                    - ImGui::GetStyle().WindowPadding.y
                                    - ImGui::GetFrameHeight();
        const float footerSepY    = footerButtonY - ImGui::GetStyle().ItemSpacing.y;

        switch (currentPage)
        {
            case WizardPage::Start:
            {
                ImGui::Indent(leftBorderIndent);
                ImGui::PushFont(G_Font_H1);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));
                ImGui::PushTextWrapPos(ImGui::GetCursorPosX() + ImGui::GetContentRegionAvail().x - SCALED(10.0f));
                ImGui::TextWrapped("Updates for %s are available", cfg.GetProductName().c_str());
                ImGui::PopTextWrapPos();
                ImGui::PopFont();

                ImGui::Indent(leftBorderIndent);
                ImGui::PushFont(G_Font_H2);

                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));
                ImGui::PushStyleColor(ImGuiCol_Button,        winapi::GetAccentColor());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, winapi::GetAccentColorHovered());
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  winapi::GetAccentColorActive());
                bool displayDetailsClicked = ImGui::Button(ICON_FK_DOWNLOAD " Display update details now");
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
                displayDetailsClicked = displayDetailsClicked || e2eAutoAdvanceWizard;
#endif
                if (displayDetailsClicked)
                {
                    currentPage = cfg.HasSingleRelease()
                                      ? WizardPage::SingleVersionSummary
                                      : WizardPage::MultipleVersionsOverview;
                }
                ImGui::PopStyleColor(3);

                if (!cfg.IsRemindButtonHidden())
                {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(20));
                    if (ImGui::Button(ICON_FK_CLOCK_O " Remind me tomorrow"))
                    {
                        if (const auto r = cfg.SetPostponeData(); !r)
                        {
                            cfg.TryDisplayErrorDialog("Failed to postpone updates", r.error());
                        }
                        else
                        {
                            status = cfg.GetSuccessExitCode(NV_S_USER_POSTPONED);
                            PostQuitMessage((int)status);
                        }
                    }
                }

                if (const auto helpUrl = cfg.GetHelpUrl())
                {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(20));
                    if (ImGui::Button(ICON_FK_QUESTION " Open help web page"))
                    {
                        (void)winapi::OpenExternalUrl(*helpUrl);
                    }
                }

                if (cfg.CanUserDisableUpdates())
                {
                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(20));
                    if (ImGui::Button(ICON_FK_BELL_SLASH " Disable update notifications..."))
                    {
                        ImGui::OpenPopup("DisableUpdatesConfirm");
                    }
                }

                ImGui::PopFont();
                ImGui::Unindent(leftBorderIndent);
                ImGui::Unindent(leftBorderIndent);

                if (cfg.CanUserDisableUpdates())
                {
                    const ImVec2 center = ImGui::GetMainViewport()->GetCenter();
                    ImGui::SetNextWindowPos(center, ImGuiCond_Appearing, ImVec2(0.5f, 0.5f));
                    if (ImGui::BeginPopupModal("DisableUpdatesConfirm", nullptr, ImGuiWindowFlags_AlwaysAutoResize))
                    {
                        ImGui::PushTextWrapPos(ImGui::GetFontSize() * 28.0f);
                        ImGui::TextWrapped(
                            "If you disable update notifications, %s will no longer offer security or feature updates.\n\n"
                            "You can turn notifications back on later by launching this updater with --show-options "
                            "from the product it governs.",
                            cfg.GetProductName().c_str());
                        ImGui::PopTextWrapPos();
                        ImGui::Dummy(ImVec2(0.0f, SCALED(12)));

                        ImGui::PushStyleColor(ImGuiCol_Button,        ImVec4(0.75f, 0.20f, 0.20f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonHovered, ImVec4(0.85f, 0.28f, 0.28f, 1.0f));
                        ImGui::PushStyleColor(ImGuiCol_ButtonActive,  ImVec4(0.65f, 0.15f, 0.15f, 1.0f));
                        if (ImGui::Button("Disable update notifications"))
                        {
                            if (const auto r = cfg.SetUpdatesDisabled(true); !r)
                            {
                                status = NV_E_UPDATES_DISABLED_WRITE_FAILED;
                                spdlog::error("Failed to disable update notifications: {}", r.error());
                                cfg.TryDisplayErrorDialog("Failed to disable update notifications", r.error());
                            }
                            else
                            {
                                status = cfg.GetSuccessExitCode(NV_S_USER_DISABLED_UPDATES);
                                PostQuitMessage(static_cast<int>(status));
                            }
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::PopStyleColor(3);
                        ImGui::SameLine();
                        if (ImGui::Button("Keep receiving updates"))
                        {
                            ImGui::CloseCurrentPopup();
                        }
                        ImGui::EndPopup();
                    }
                }
                break;
            }
            case WizardPage::SingleVersionSummary:
            {
                ImGui::Indent(leftBorderIndent);
                ImGui::PushFont(G_Font_H1);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));
                ImGui::Text("Update Summary");
                ImGui::PopFont();

                const int releaseId = cfg.GetSelectedReleaseId();
                const auto& releases = cfg.GetReleases();
                if (releaseId < 0 || static_cast<size_t>(releaseId) >= releases.size())
                {
                    spdlog::error("No valid release selected for the summary page");
                    ImGui::TextUnformatted("No release is selected.");
                    ImGui::Unindent(leftBorderIndent);
                    break;
                }
                const auto& release = releases[static_cast<size_t>(releaseId)];
                ImGui::TextDisabled("%s (%s)", release.name.c_str(), release.version.c_str());

                const float changelogRegionWidth = ImGui::GetContentRegionAvail().x - SCALED(20);
                // Height: fill from the current cursor down to the footer separator,
                // leaving a single ItemSpacing gap so the separator is not obscured.
                const float changelogHeight = footerSepY - ImGui::GetCursorPosY()
                                              - ImGui::GetStyle().ItemSpacing.y;
                // border=true → ImGuiChildFlags_FrameStyle: draws the rounded frame border
                // from the style and uses FramePadding as inner content inset, giving a
                // clear, DPI-correct gap between the content and the visible frame edge.
                // imgui_md wraps via GetContentRegionAvail().x which already reflects the
                // frame-padded inner width, so no manual SetNextWindowContentSize needed.
                if (ImGui::BeginChild(
                    "Summary",
                    ImVec2(changelogRegionWidth, changelogHeight),
                    true,
                    ImGuiWindowFlags_None))
                {
                    static const std::string noSummary = "This release contains no summary.";
                    markdown::RenderChangelog(release.summary.empty() ? noSummary : release.summary, cfg);
                }
                ImGui::EndChild();

                // Place "Download and install" to the left of the always-present Cancel button.
                // Measure both buttons so there is a consistent ItemSpacing gap between them.
                {
                    const ImGuiStyle& st = ImGui::GetStyle();
                    const float cancelW  = ImGui::CalcTextSize("Cancel", nullptr, true).x + st.FramePadding.x * 2.0f;
                    const float dlW      = ImGui::CalcTextSize("Download and install", nullptr, true).x + st.FramePadding.x * 2.0f;
                    const float dlX      = ImGui::GetWindowWidth() - st.WindowPadding.x - cancelW - st.ItemSpacing.x - dlW;
                    ImGui::SetCursorPos(ImVec2(dlX, footerButtonY));
                }
                ImGui::PushStyleColor(ImGuiCol_Button,        winapi::GetAccentColor());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, winapi::GetAccentColorHovered());
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  winapi::GetAccentColorActive());
                bool downloadClicked = ImGui::Button("Download and install");
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
                downloadClicked = downloadClicked || e2eAutoAdvanceWizard;
#endif
                if (downloadClicked)
                {
                    resetInstallResult();
                    instStep = DownloadAndInstallStep::Begin;
                    currentPage = WizardPage::DownloadAndInstall;
                }
                ImGui::PopStyleColor(3);

                ImGui::Unindent(leftBorderIndent);

                break;
            }
            case WizardPage::MultipleVersionsOverview:
            {
                ImGui::Indent(leftBorderIndent);
                ImGui::PushFont(G_Font_H1);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));
                ImGui::Text("Available Updates");
                ImGui::PopFont();

                ImGui::TextDisabled("Select a version to view its summary and install:");

                const float listRegionWidth = ImGui::GetContentRegionAvail().x - SCALED(20);
                const float listHeight = footerSepY - ImGui::GetCursorPosY()
                                         - ImGui::GetStyle().ItemSpacing.y;
                ImGui::BeginChild(
                    "ReleasesList",
                    ImVec2(listRegionWidth, listHeight),
                    true,
                    ImGuiWindowFlags_None
                );

                constexpr ImGuiTableFlags tableFlags =
                    ImGuiTableFlags_RowBg | ImGuiTableFlags_BordersInnerH |
                    ImGuiTableFlags_SizingStretchProp | ImGuiTableFlags_ScrollY;
                if (ImGui::BeginTable("Releases", 4, tableFlags, ImVec2(0.0f, ImGui::GetContentRegionAvail().y)))
                {
                    ImGui::TableSetupScrollFreeze(0, 1);
                    ImGui::TableSetupColumn("Release", ImGuiTableColumnFlags_WidthStretch, 2.4f);
                    ImGui::TableSetupColumn("Version", ImGuiTableColumnFlags_WidthStretch, 1.0f);
                    ImGui::TableSetupColumn("Published", ImGuiTableColumnFlags_WidthStretch, 1.1f);
                    ImGui::TableSetupColumn("Size", ImGuiTableColumnFlags_WidthStretch, 0.8f);
                    ImGui::TableHeadersRow();

                    const auto& releases = cfg.GetReleases();
                    for (int i = 0; i < static_cast<int>(releases.size()); ++i)
                    {
                        const auto& release = releases[ static_cast<size_t>(i) ];
                        ImGui::PushID(i);
                        ImGui::TableNextRow();

                        const bool isSelected = cfg.GetSelectedReleaseId() == i;
                        if (isSelected)
                        {
                            ImVec4 selectedBg = winapi::GetAccentColor();
                            selectedBg.w = 0.35f;
                            ImGui::TableSetBgColor(
                                ImGuiTableBgTarget_RowBg0,
                                ImGui::ColorConvertFloat4ToU32(selectedBg));
                        }

                        ImGui::TableNextColumn();

                        const bool rowClicked = ImGui::Selectable(
                            "##release",
                            isSelected,
                            ImGuiSelectableFlags_SpanAllColumns | ImGuiSelectableFlags_AllowDoubleClick);
                        if (rowClicked && cfg.SetSelectedRelease(i))
                        {
                            if (ImGui::IsMouseDoubleClicked(ImGuiMouseButton_Left))
                            {
                                currentPage = WizardPage::SingleVersionSummary;
                            }
                        }

                        ImGui::SameLine();
                        if (i == 0)
                        {
                            ImGui::Text("%s (Latest)", release.name.c_str());
                        }
                        else
                        {
                            ImGui::TextUnformatted(release.name.c_str());
                        }

                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(release.version.c_str());

                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(releaseLabels[ i ].published.c_str());

                        ImGui::TableNextColumn();
                        ImGui::TextUnformatted(releaseLabels[ i ].size.c_str());

                        ImGui::PopID();
                    }

                    ImGui::EndTable();
                }

                ImGui::EndChild();

                // Place "View details" to the left of the always-present Cancel button.
                {
                    const ImGuiStyle& st = ImGui::GetStyle();
                    const float cancelW  = ImGui::CalcTextSize("Cancel", nullptr, true).x + st.FramePadding.x * 2.0f;
                    const float viewW    = ImGui::CalcTextSize("View details", nullptr, true).x + st.FramePadding.x * 2.0f;
                    const float viewX    = ImGui::GetWindowWidth() - st.WindowPadding.x - cancelW - st.ItemSpacing.x - viewW;
                    ImGui::SetCursorPos(ImVec2(viewX, footerButtonY));
                }
                ImGui::PushStyleColor(ImGuiCol_Button,        winapi::GetAccentColor());
                ImGui::PushStyleColor(ImGuiCol_ButtonHovered, winapi::GetAccentColorHovered());
                ImGui::PushStyleColor(ImGuiCol_ButtonActive,  winapi::GetAccentColorActive());
                bool viewDetailsClicked = ImGui::Button("View details");
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
                viewDetailsClicked = viewDetailsClicked || e2eAutoAdvanceWizard;
#endif
                if (viewDetailsClicked)
                {
                    currentPage = WizardPage::SingleVersionSummary;
                }
                ImGui::PopStyleColor(3);

                ImGui::Unindent(leftBorderIndent);

                break;
            }
            case WizardPage::DownloadAndInstall:
            {
                static std::atomic<double> totalToDownload = 0;
                static std::atomic<double> totalDownloaded = 0;
                isCancelDisabled = true;

                // use this state to reset everything since the user might retry on error
                if (instStep == DownloadAndInstallStep::Begin)
                {
                    resetInstallResult();

                    totalToDownload = 0;
                    totalDownloaded = 0;

                    cfg.ResetReleaseDownloadState();
                    cfg.ResetSetupState();
                    cfg.ResetVerifyState();
                }

                ImGui::Indent(leftBorderIndent);
                ImGui::PushFont(G_Font_H1);
                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));
                ImGui::Text("Installing Updates");
                ImGui::PopFont();

                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(30));

                if (instStep == DownloadAndInstallStep::Begin)
                {
                    bool downloadLaunched = false;
                    try
                    {
                        downloadLaunched = cfg.DownloadReleaseAsync(
                            cfg.GetSelectedReleaseId(),
                            [](void*, double downloadTotal, double downloaded, double, double) -> int
                            {
                                totalToDownload.store(downloadTotal, std::memory_order_relaxed);
                                totalDownloaded.store(downloaded, std::memory_order_relaxed);
                                return CURLE_OK;
                            });
                    }
                    catch (const std::exception& e)
                    {
                        spdlog::error("Failed to launch download: {}", e.what());
                    }
                    if (downloadLaunched)
                        instStep = DownloadAndInstallStep::Downloading;
                    else
                    {
                        cfg.SetLastDownloadError("Failed to start download.");
                        instStep = DownloadAndInstallStep::DownloadFailed;
                    }
                }

                if (instStep == DownloadAndInstallStep::Downloading)
                {
                    if (const auto downloadStatus = cfg.GetReleaseDownloadStatus(); !downloadStatus)
                    {
                        cfg.SetLastDownloadError("Download task was not found.");
                        instStep = DownloadAndInstallStep::DownloadFailed;
                    }
                    else if (!downloadStatus->isDownloading)
                    {
                        if (downloadStatus->result.has_value() && downloadStatus->result->has_value())
                        {
                            spdlog::debug("Download finished successfully");
                            instStep = DownloadAndInstallStep::DownloadSucceeded;
                        }
                        else
                        {
                            const std::string dlError = downloadStatus->result.has_value()
                                                            ? downloadStatus->result->error()
                                                            : "Download task completed without a result";
                            spdlog::debug("Download failed: {}", dlError);
                            cfg.SetLastDownloadError(dlError);
                            instStep = DownloadAndInstallStep::DownloadFailed;
                        }
                        cfg.ResetReleaseDownloadState();
                    }
                }

                switch (instStep)
                {
                    case DownloadAndInstallStep::Downloading:

                        {
                            const double dlNow = totalDownloaded.load(std::memory_order_relaxed);
                            const double dlTotal = totalToDownload.load(std::memory_order_relaxed);
                            if (dlNow <= 0 || dlTotal <= 0)
                            {
                                ImGui::Text("Starting download...");
                                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(5));
                                ui::IndeterminateProgressBar(ImVec2(ImGui::GetContentRegionAvail().x - leftBorderIndent, 0.0f));
                            }
                            else
                            {
                                ImGui::Text("Downloading (%.2f MB of %.2f MB)", dlNow / AS_MB, dlTotal / AS_MB);
                                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(5));
                                g_AnimationActive = true;
                                ImGui::ProgressBar(static_cast<float>(dlNow / dlTotal),
                                                   ImVec2(ImGui::GetContentRegionAvail().x - leftBorderIndent, 0.0f));
                            }
                        }

                        break;
                    case DownloadAndInstallStep::DownloadSucceeded:

                        spdlog::info("Download finished successfully, advancing to verification step");
                        instStep = DownloadAndInstallStep::Verifying;

                        break;

                    case DownloadAndInstallStep::Verifying:
                    {
                        // Launch the verification task on first entry; subsequent frames just poll.
                        // "already running" is the expected result on frames 2+, so only treat
                        // other errors (thread-start failure) as fatal.
                        if (const auto launched = cfg.VerifyReleaseIntegrityAsync(); !launched)
                        {
                            if (!cfg.GetVerifyStatus().has_value())
                            {
                                spdlog::error("Failed to start verification task: {}", launched.error().message);
                                cfg.SetLastDownloadError(launched.error().message);
                                status = launched.error().exitCode;
                                instStep = DownloadAndInstallStep::VerificationFailed;
                                break;
                            }
                        }

                        const auto verStatus = cfg.GetVerifyStatus();

                        if (!verStatus.has_value() || verStatus->isVerifying)
                        {
                            ImGui::Text(ICON_FK_SHIELD " Verifying download integrity...");
                            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(5));
                            ui::IndeterminateProgressBar(ImVec2(ImGui::GetContentRegionAvail().x - leftBorderIndent, 0.0f));
                        }
                        else
                        {
                            cfg.ResetVerifyState();
                            if (!verStatus->result.has_value())
                            {
                                cfg.SetLastDownloadError("Verification task completed without a result.");
                                status = NV_E_DOWNLOAD_FAILED;
                                instStep = DownloadAndInstallStep::VerificationFailed;
                            }
                            else if (*verStatus->result)
                            {
                                spdlog::info("Verification passed, advancing to install");
                                instStep = DownloadAndInstallStep::PrepareInstall;
                            }
                            else
                            {
                                const auto& verResult = *verStatus->result;
                                spdlog::error("Verification failed: {}", verResult.error().message);
                                cfg.SetLastDownloadError(verResult.error().message);
                                status = verResult.error().exitCode;
                                instStep = DownloadAndInstallStep::VerificationFailed;
                            }
                        }

                        break;
                    }

                    case DownloadAndInstallStep::VerificationFailed:

                        isCancelDisabled = false;

                        ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE " Verification failed");
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(10));

                        if (const auto& details = cfg.GetLastDownloadError(); !details.empty())
                        {
                            ImGui::TextWrapped("%s", details.c_str());
                        }
                        else
                        {
                            ImGui::TextWrapped("The downloaded file could not be verified. "
                                               "It may have been tampered with or corrupted.");
                        }

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(35));
                        if (ImGui::Button("Retry download"))
                        {
                            resetInstallResult();
                            instStep = DownloadAndInstallStep::Begin;
                            isCancelDisabled = true;
                        }

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                        ImGui::Text("Press 'Cancel' to abort and close.");

                        break;
                    case DownloadAndInstallStep::DownloadFailed:

                        isCancelDisabled = false;
                        status = NV_E_DOWNLOAD_FAILED;

                        ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE " Download failed");
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(10));
                        if (const auto& details = cfg.GetLastDownloadError(); !details.empty())
                        {
                            ImGui::TextWrapped("%s", details.c_str());
                        }
                        else
                        {
                            ImGui::TextWrapped("The download failed. Please check your internet connection and retry.");
                        }

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(35));
                        if (ImGui::Button("Retry now"))
                        {
                            resetInstallResult();
                            instStep = DownloadAndInstallStep::Begin;
                            isCancelDisabled = true;
                        }

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                        ImGui::Text("You can also press the " ICON_FK_ARROW_LEFT " button in the top left to retry.");

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                        ImGui::Text("Press the 'Cancel' button to abort and close.");

                        break;
                    case DownloadAndInstallStep::PrepareInstall:
                    {
                        bool setupLaunched = false;
                        try
                        {
                            setupLaunched = cfg.InvokeSetupAsync(stopSource.get_token());
                        }
                        catch (const std::exception& e)
                        {
                            spdlog::error("Failed to launch setup: {}", e.what());
                        }
                        if (setupLaunched)
                        {
                            spdlog::debug("Setup process launched asynchronously");
                            instStep = DownloadAndInstallStep::InstallRunning;
                        }
                        else
                        {
                            cfg.SetLastDownloadError("Failed to launch setup process.");
                            status = NV_E_SETUP_LAUNCH_FAILED;
                            instStep = DownloadAndInstallStep::InstallFailed;
                        }

                        break;
                    }
                    case DownloadAndInstallStep::InstallRunning:
                    {
                        const auto setupStatus = cfg.GetSetupStatus();

                        if (!setupStatus.has_value())
                        {
                            cfg.SetLastDownloadError("Setup task was not found.");
                            status = NV_E_SETUP_FAILED;
                            instStep = DownloadAndInstallStep::InstallFailed;
                        }
                        else if (setupStatus->isRunning)
                        {
                            ImGui::Text("Installing...");
                            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(5));
                            ui::IndeterminateProgressBar(ImVec2(ImGui::GetContentRegionAvail().x - leftBorderIndent, 0.0f));
                        }
                        else if (setupStatus->hasFinished && setupStatus->result.has_value())
                        {
                            cfg.ResetSetupState();
                            const auto& setupResult = *setupStatus->result;
                            if (setupResult.has_value())
                            {
                                const auto& sr = *setupResult;
                                if (sr.succeeded)
                                {
                                    spdlog::info("Setup finished successfully; exitCode: {}, win32Error: {}",
                                                 sr.exitCode, sr.win32Error);
                                    lastExitCode = sr.exitCode;
                                    status = cfg.GetSuccessExitCode(NV_S_UPDATE_FINISHED);
                                    instStep = DownloadAndInstallStep::InstallSucceeded;
                                }
                                else
                                {
                                    spdlog::error("Setup failed; exitCode: {}, win32Error: {}",
                                                  sr.exitCode, sr.win32Error);
                                    lastExitCode   = sr.exitCode;
                                    lastWin32Error = sr.win32Error;
                                    cfg.SetLastDownloadError({});
                                    status = NV_E_SETUP_FAILED;
                                    instStep = DownloadAndInstallStep::InstallFailed;
                                }
                            }
                            else
                            {
                                // Updater failure, not an installer exit code.
                                spdlog::error("Setup failed: {}", setupResult.error().message);
                                lastExitCode   = 0;
                                lastWin32Error = ERROR_SUCCESS;
                                cfg.SetLastDownloadError(setupResult.error().message);
                                status = setupResult.error().exitCode;
                                instStep = DownloadAndInstallStep::InstallFailed;
                            }
                        }
                        else
                        {
                            cfg.ResetSetupState();
                            cfg.SetLastDownloadError("Setup task completed without a result.");
                            status = NV_E_SETUP_FAILED;
                            instStep = DownloadAndInstallStep::InstallFailed;
                        }
                    }

                    break;
                    case DownloadAndInstallStep::InstallFailed:

                        std::call_once(errorUrlTriggered,
                                       [ &cfg ]()
                                       {
                                           if (const auto url = cfg.GetInstallErrorUrl())
                                           {
                                               (void)winapi::OpenExternalUrl(*url);
                                           }
                                       });

                        if (lastWin32Error == ERROR_SUCCESS && lastExitCode != 0)
                        {
                            // Check for a distributor-configured message for this specific exit code.
                            const auto mappedMsg = cfg.GetExitCodeMessage(lastExitCode);
                            if (mappedMsg.has_value() && !mappedMsg->message.empty())
                            {
                                ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE " Installation failed (exit code %lu).",
                                            lastExitCode);
                                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                                ImGui::TextWrapped("%s", mappedMsg->message.c_str());

                                if (mappedMsg->helpUrl.has_value())
                                {
                                    ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                                    const std::string btnLabel = std::string(ICON_FK_EXTERNAL_LINK " ") +
                                        mappedMsg->buttonText.value_or("Open help page");
                                    if (ImGui::Button(btnLabel.c_str()))
                                    {
                                        (void)winapi::OpenExternalUrl(*mappedMsg->helpUrl);
                                    }
                                }
                            }
                            else
                            {
                                // Process ran but returned a non-success exit code.
                                ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE
                                            " Error! Installation failed with an unexpected exit code (%lu).",
                                            lastExitCode);

                                ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                                if (winapi::IsMsiExecErrorCode(lastExitCode))
                                {
                                    ImGui::TextWrapped("Setup engine error: %s", winapi::GetLastErrorStdStr(lastExitCode).c_str());
                                }
                                else
                                {
                                    ImGui::Text("Setup exit code: %lu", lastExitCode);
                                }
                            }
                        }
                        else if (const auto& details = cfg.GetLastDownloadError(); !details.empty())
                        {
                            // Launch or extraction failure — surface the descriptive error string.
                            ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE " Error! Installation failed.");
                            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                            ImGui::TextWrapped("%s", details.c_str());
                        }
                        else
                        {
                            ImGui::Text(ICON_FK_EXCLAMATION_TRIANGLE " Error! Installation failed, error %s.",
                                        winapi::GetLastErrorStdStr(lastWin32Error).c_str());
                        }

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(35));
                        ImGui::Text("You can also press the " ICON_FK_ARROW_LEFT " button in the top left to retry.");

                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                        ImGui::Text("Press the 'Cancel' button to abort and close.");

                        isCancelDisabled = false;

                        break;
                    case DownloadAndInstallStep::InstallSucceeded:
                    {
                        status = cfg.GetSuccessExitCode(NV_S_UPDATE_FINISHED);

                        const auto successMsg = cfg.GetExitCodeMessage(lastExitCode);
                        if (!successMsg.has_value() || successMsg->message.empty())
                        {
                            // No custom message — close immediately (original behaviour).
                            ++currentPage;
                            break;
                        }

                        // A custom message is configured for this exit code: show a success
                        // screen and let the user dismiss it explicitly.
                        isCancelDisabled = false;

                        ImGui::Text(ICON_FK_CHECK_CIRCLE " Installation complete.");
                        ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(15));
                        ImGui::TextWrapped("%s", successMsg->message.c_str());

                        if (successMsg->helpUrl.has_value())
                        {
                            ImGui::SetCursorPosY(ImGui::GetCursorPosY() + SCALED(20));
                            const std::string btnLabel = std::string(ICON_FK_EXTERNAL_LINK " ") +
                                successMsg->buttonText.value_or("Open help page");
                            if (ImGui::Button(btnLabel.c_str()))
                            {
                                (void)winapi::OpenExternalUrl(*successMsg->helpUrl);
                            }
                        }

                        break;
                    }
                }

                ImGui::Unindent(leftBorderIndent);

                break;
            }
            case WizardPage::Finish:
            {
                PostQuitMessage(status);

                break;
            }
        }

        ImGui::SetCursorPosY(footerSepY);
        ImGui::Separator();

        const char* cancelLabel = currentPage == WizardPage::Finish ||
            (currentPage == WizardPage::DownloadAndInstall && instStep == DownloadAndInstallStep::InstallSucceeded)
            ? "Finish" : "Cancel";
        ImGui::SetCursorPos(ImVec2(ui::RightAlignButtonX(cancelLabel), footerButtonY));
        ImGui::BeginDisabled(isCancelDisabled);
        if (ImGui::Button(cancelLabel))
        {
            PostQuitMessage(status);
        }
        ImGui::EndDisabled();

        ImGui::End();

#pragma endregion

        // Rendering — refresh clear color every frame so theme changes take effect immediately
        clear_color = ImGui::GetStyle().Colors[ImGuiCol_WindowBg];
        ImGui::Render();
        const float clear_color_with_alpha[ 4 ] = {
            clear_color.x * clear_color.w,
            clear_color.y * clear_color.w,
            clear_color.z * clear_color.w,
            clear_color.w
        };
        auto* renderTarget = g_mainRenderTargetView.get();
        g_pd3dDeviceContext->OMSetRenderTargets(1, &renderTarget, nullptr);
        g_pd3dDeviceContext->ClearRenderTargetView(renderTarget, clear_color_with_alpha);
        ImGui_ImplDX11_RenderDrawData(ImGui::GetDrawData());

        // Present
        HRESULT hr = g_pSwapChain->Present(1, 0); // Present with vsync
        if (!HandleDeviceLost(hwnd, hr))
        {
            status = NV_E_CREATE_D3D_DEVICE;
            PostQuitMessage(static_cast<int>(status));
            timeoutMs = 0;
            continue;
        }
        g_SwapChainOccluded = (hr == DXGI_STATUS_OCCLUDED);

        if (g_Minimized)
        {
            timeoutMs = INFINITE;
        }
        else if (g_SwapChainOccluded)
        {
            // Legacy swap chains need a bounded Present(TEST) probe: an
            // overlapping window moving away need not send us a message.
            timeoutMs = 250;
        }
        else if (currentPage != pageAtFrameStart || instStep != stepAtFrameStart ||
                 g_PendingDpiScale || g_PendingStyleUpdate || (g_ResizeWidth && g_ResizeHeight))
        {
            // Also covers programmatic navigation and fast async completions
            // which can advance the state without drawing a progress bar.
            g_FramesToRender = 3;
            timeoutMs = 0;
        }
        else if (!ImGui::GetCurrentContext()->InputEventsQueue.empty())
        {
            // ImGui may deliberately split a burst of queued Win32 input over
            // several frames; draining only the Win32 queue isn't sufficient.
            timeoutMs = 0;
        }
        else if (g_FramesToRender > 0 || g_AnimationActive ||
                 ImGui::IsMouseDown(ImGuiMouseButton_Left) ||
                 ImGui::IsKeyDown(ImGuiKey_Tab) || ImGui::IsKeyDown(ImGuiKey_LeftArrow) ||
                 ImGui::IsKeyDown(ImGuiKey_RightArrow) || ImGui::IsKeyDown(ImGuiKey_UpArrow) ||
                 ImGui::IsKeyDown(ImGuiKey_DownArrow) || ImGui::IsKeyDown(ImGuiKey_PageUp) ||
                 ImGui::IsKeyDown(ImGuiKey_PageDown))
        {
            if (g_FramesToRender > 0)
                --g_FramesToRender;
            timeoutMs = 16;
        }
        else if (const auto imageDelay = markdown::ImageRedrawDelay())
        {
            timeoutMs = static_cast<DWORD>(imageDelay->count());
        }
        else
        {
            timeoutMs = INFINITE;
        }
    }

    return static_cast<int>(status);
}

// Helper functions

namespace
{
    const char* SwapEffectName(DXGI_SWAP_EFFECT effect)
    {
        switch (effect)
        {
            case DXGI_SWAP_EFFECT_FLIP_DISCARD: return "FLIP_DISCARD";
            case DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL: return "FLIP_SEQUENTIAL";
            case DXGI_SWAP_EFFECT_DISCARD: return "DISCARD";
            default: return "unknown";
        }
    }

    bool IsDeviceLostHr(HRESULT hr)
    {
        return hr == DXGI_ERROR_DEVICE_REMOVED || hr == DXGI_ERROR_DEVICE_RESET;
    }

    void LogSwapChainStatus(HRESULT hr)
    {
        if (hr == S_OK)
            return;

        static HRESULT lastLogged = S_OK;
        if (hr == lastLogged)
            return;
        lastLogged = hr;

        if (FAILED(hr))
            spdlog::warn("Swap chain Present/Resize failed: {:#010x}", static_cast<unsigned>(hr));
        else
            spdlog::debug("Swap chain Present status: {:#010x}", static_cast<unsigned>(hr));
    }
}

bool CreateDeviceD3D(HWND hWnd)
{
    // Setup swap chain. Flip model (Win8+/Win10+) is tried first; the legacy blt
    // model (DISCARD) remains the Windows 7 fallback. ALLOW_MODE_SWITCH is omitted
    // because we never go exclusive-fullscreen and ResizeBuffers passes flags 0.
    DXGI_SWAP_CHAIN_DESC sd;
    ZeroMemory(&sd, sizeof(sd));
    sd.BufferCount = 2;
    sd.BufferDesc.Width = 0;
    sd.BufferDesc.Height = 0;
    sd.BufferDesc.Format = DXGI_FORMAT_R8G8B8A8_UNORM;
    // Flip-model swap chains reject a non-zero refresh rate on CreateSwapChain;
    // 0/0 is also the correct windowed value for the DISCARD fallback.
    sd.BufferDesc.RefreshRate.Numerator = 0;
    sd.BufferDesc.RefreshRate.Denominator = 0;
    sd.Flags = 0;
    sd.BufferUsage = DXGI_USAGE_RENDER_TARGET_OUTPUT;
    sd.OutputWindow = hWnd;
    sd.SampleDesc.Count = 1;
    sd.SampleDesc.Quality = 0;
    sd.Windowed = TRUE;

    constexpr DXGI_SWAP_EFFECT effects[] = {
        DXGI_SWAP_EFFECT_FLIP_DISCARD,      // Windows 10+
        DXGI_SWAP_EFFECT_FLIP_SEQUENTIAL,   // Windows 8+
        DXGI_SWAP_EFFECT_DISCARD,           // Windows 7
    };

    UINT createDeviceFlags = 0;
    //createDeviceFlags |= D3D11_CREATE_DEVICE_DEBUG;
    D3D_FEATURE_LEVEL featureLevel;
    constexpr D3D_FEATURE_LEVEL featureLevelArray[ 2 ] = {
        D3D_FEATURE_LEVEL_11_0,
        D3D_FEATURE_LEVEL_10_0,
    };

    HRESULT res = E_FAIL;
    DXGI_SWAP_EFFECT chosen = DXGI_SWAP_EFFECT_DISCARD;
    for (const DXGI_SWAP_EFFECT effect : effects)
    {
        sd.SwapEffect = effect;
        res = D3D11CreateDeviceAndSwapChain(
            nullptr,
            D3D_DRIVER_TYPE_HARDWARE,
            nullptr,
            createDeviceFlags,
            featureLevelArray,
            2,
            D3D11_SDK_VERSION,
            &sd,
            g_pSwapChain.put(),
            g_pd3dDevice.put(),
            &featureLevel,
            g_pd3dDeviceContext.put()
            );
        if (res == DXGI_ERROR_UNSUPPORTED) // Try high-performance WARP software driver if hardware is not available.
        {
            CleanupDeviceD3D();
            res = D3D11CreateDeviceAndSwapChain(
                nullptr,
                D3D_DRIVER_TYPE_WARP,
                nullptr,
                createDeviceFlags,
                featureLevelArray,
                2,
                D3D11_SDK_VERSION,
                &sd,
                g_pSwapChain.put(),
                g_pd3dDevice.put(), &featureLevel,
                g_pd3dDeviceContext.put()
                );
        }
        if (SUCCEEDED(res))
        {
            chosen = effect;
            break;
        }

        // Failed call should already null the outputs; drop anything leftover before the next try.
        CleanupDeviceD3D();
    }
    if (FAILED(res))
    {
        spdlog::error("Failed to create D3D11 device and swap chain: {:#010x}", static_cast<unsigned>(res));
        return false;
    }

    spdlog::debug("Created D3D11 swap chain with SwapEffect {}", SwapEffectName(chosen));
    return SUCCEEDED(CreateRenderTarget());
}

bool RecreateDeviceD3D(HWND hWnd)
{
    const HRESULT reason = g_pd3dDevice ? g_pd3dDevice->GetDeviceRemovedReason() : E_FAIL;
    spdlog::warn("D3D device lost (GetDeviceRemovedReason={:#010x}), recreating",
                 static_cast<unsigned>(reason));

    ShutdownDx11Backend();
    markdown::InvalidateDeviceResources();
    CleanupDeviceD3D();

    if (!CreateDeviceD3D(hWnd))
    {
        spdlog::error("Failed to recreate D3D device after device loss");
        return false;
    }

    g_Dx11BackendInitialized = ImGui_ImplDX11_Init(g_pd3dDevice.get(), g_pd3dDeviceContext.get());
    if (!g_Dx11BackendInitialized)
    {
        spdlog::error("Failed to reinitialize the ImGui DX11 backend");
        return false;
    }
    g_ResizeWidth = g_ResizeHeight = 0;
    g_SwapChainOccluded = false;
    g_FramesToRender = 3;
    return true;
}

bool HandleDeviceLost(HWND hWnd, HRESULT hr)
{
    LogSwapChainStatus(hr);
    if (IsDeviceLostHr(hr))
        return RecreateDeviceD3D(hWnd);
    // S_OK and DXGI status codes (e.g. OCCLUDED) continue; other failures are fatal.
    return SUCCEEDED(hr);
}

void CleanupDeviceD3D()
{
    CleanupRenderTarget();
    g_pSwapChain = nullptr;
    g_pd3dDeviceContext = nullptr;
    g_pd3dDevice = nullptr;
}

HRESULT CreateRenderTarget()
{
    if (!g_pSwapChain || !g_pd3dDevice)
        return E_POINTER;
    winrt::com_ptr<ID3D11Texture2D> pBackBuffer;
    HRESULT hr = g_pSwapChain->GetBuffer(0, IID_PPV_ARGS(pBackBuffer.put()));
    if (FAILED(hr) || !pBackBuffer)
    {
        spdlog::error("Failed to get the swap chain back buffer: {:#010x}", static_cast<unsigned>(hr));
        return FAILED(hr) ? hr : E_POINTER;
    }
    hr = g_pd3dDevice->CreateRenderTargetView(pBackBuffer.get(), nullptr, g_mainRenderTargetView.put());
    if (FAILED(hr) || !g_mainRenderTargetView)
    {
        spdlog::error("Failed to create the D3D11 render target: {:#010x}", static_cast<unsigned>(hr));
        return FAILED(hr) ? hr : E_POINTER;
    }
    return hr;
}

void CleanupRenderTarget()
{
    // The immediate context can hold its own back-buffer reference after rendering.
    if (g_pd3dDeviceContext)
        g_pd3dDeviceContext->OMSetRenderTargets(0, nullptr, nullptr);
    g_mainRenderTargetView = nullptr;
}

void ShutdownDx11Backend()
{
    if (std::exchange(g_Dx11BackendInitialized, false))
        ImGui_ImplDX11_Shutdown();
}

// Forward declare message handler from imgui_impl_win32.cpp
extern IMGUI_IMPL_API LRESULT ImGui_ImplWin32_WndProcHandler(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam);

// Win32 message handler
// You can read the io.WantCaptureMouse, io.WantCaptureKeyboard flags to tell if dear imgui wants to use your inputs.
// - When io.WantCaptureMouse is true, do not dispatch mouse input data to your main application, or clear/overwrite your copy of the mouse data.
// - When io.WantCaptureKeyboard is true, do not dispatch keyboard input data to your main application, or clear/overwrite your copy of the keyboard data.
// Generally you may always pass all inputs to dear imgui, and hide them from your application based on those two flags.
LRESULT WINAPI WndProc(HWND hWnd, UINT msg, WPARAM wParam, LPARAM lParam)
{
    if (ImGui::GetCurrentContext() && ImGui_ImplWin32_WndProcHandler(hWnd, msg, wParam, lParam))
        return true;

    switch (msg)
    {
        case WM_SIZE:
            if (wParam == SIZE_MINIMIZED)
            {
                g_Minimized = true;
                return 0;
            }
            g_Minimized = false;
            g_ResizeWidth = static_cast<UINT>(LOWORD(lParam)); // Queue resize
            g_ResizeHeight = static_cast<UINT>(HIWORD(lParam));
            return 0;
        case WM_SYSCOMMAND:
            if ((wParam & 0xfff0) == SC_KEYMENU) // Disable ALT application menu
                return 0;
            if (wParam == SC_MAXIMIZE) // Disable maximize
                return 0;
            break;
        case WM_DESTROY:
            PostQuitMessage(0);
            return 0;
        case WM_DPICHANGED:
        {
            if (const UINT dpi = HIWORD(wParam); dpi != 0)
                g_PendingDpiScale = static_cast<float>(dpi) / USER_DEFAULT_SCREEN_DPI;
            if (const auto* suggestedRect = reinterpret_cast<const RECT*>(lParam))
            {
                SetWindowPos(hWnd, nullptr, suggestedRect->left, suggestedRect->top,
                             suggestedRect->right - suggestedRect->left,
                             suggestedRect->bottom - suggestedRect->top,
                             SWP_NOZORDER | SWP_NOACTIVATE);
            }
            return 0;
        }
        case WM_SETTINGCHANGE:
        {
            // "ImmersiveColorSet" is broadcast when the user switches between
            // light and dark app mode in Windows Settings.
            if (lParam && lstrcmpW(reinterpret_cast<LPCWSTR>(lParam), L"ImmersiveColorSet") == 0)
            {
                // The theme change affects both the fallback accent color (light/dark hue) and
                // the ImGui style, so invalidate the cache before re-reading either.
                winapi::InvalidateAccentColorCache();
                g_PendingStyleUpdate = true;

                const auto lightResult = winapi::IsLightThemeActive();
                if (!lightResult)
                {
                    spdlog::warn("ImmersiveColorSet: could not read Windows app theme: {}", lightResult.error());
                    break;
                }
                const ui::Theme newTheme = *lightResult ? ui::Theme::Light : ui::Theme::Dark;

                if (newTheme != g_theme)
                {
                    g_theme = newTheme;
                    winapi::SetDarkMode(hWnd, g_theme == ui::Theme::Dark);
                    spdlog::debug("OS theme changed to {}", g_theme == ui::Theme::Dark ? "dark" : "light");
                }
            }
            break;
        }
        case WM_DWMCOLORIZATIONCOLORCHANGED:
        {
            // Sent when the user changes the accent / colorization color in Settings.
            winapi::InvalidateAccentColorCache();
            g_PendingStyleUpdate = true;
            break;
        }

    }
    return DefWindowProcW(hWnd, msg, wParam, lParam);
}
