#pragma once

//
// Constants
//

#define NV_ADS_UPDATER_NAME                          ":updater.dll"
#define NV_CLI_INSTALL                               "--install"
#define NV_CLI_UNINSTALL                             "--uninstall"
// internal
#define NV_CLI_AUTOSTART                             "--autostart"
// internal
#define NV_CLI_BACKGROUND                            "--background"
#define NV_CLI_PARAM_LOG_LEVEL                       "--log-level"
#define NV_CLI_SKIP_SELF_UPDATE                      "--skip-self-update"
#define NV_CLI_SILENT                                "--silent"
#define NV_CLI_SILENT_UPDATE                         "--silent-update"
#define NV_CLI_IGNORE_BUSY_STATE                     "--ignore-busy-state"
#define NV_CLI_PARAM_LOG_TO_FILE                     "--log-to-file"
#define NV_CLI_PARAM_SERVER_URL                      "--server-url"
#define NV_CLI_NO_SCHEDULED_TASK                     "--no-scheduled-task"
#define NV_CLI_NO_AUTOSTART                          "--no-autostart"
/** Register or unregister autostart and the scheduled task for every interactive user. */
#define NV_CLI_MACHINE_WIDE                          "--machine-wide"
#define NV_CLI_PARAM_CHANNEL                         "--channel"
#define NV_CLI_PARAM_ADD_HEADER                      "--add-header"
#define NV_CLI_PARAM_OVERRIDE_OK                     "--override-success-code"
#define NV_CLI_PARAM_TERMINATE_PROCESS_BEFORE_UPDATE "--terminate-process-before-update"
#define NV_CLI_IGNORE_POSTPONE                       "--ignore-postpone"
#define NV_CLI_PURGE_POSTPONE                        "--purge-postpone"
/** Offline dialog to inspect or re-enable user update-notification preferences. */
#define NV_CLI_SHOW_OPTIONS                          "--show-options"
#define NV_CLI_IGNORE_PRODUCT_IN_USE                 "--ignore-product-in-use"
#define NV_CLI_PARAM_LOCAL_VERSION                   "--local-version"
#define NV_CLI_PARAM_FORCE_LOCAL_VERSION             "--force-local-version"
// internal
#define NV_CLI_TEMPORARY                             "--temporary"
// internal inherited manual-reset event signaled once the temporary child is authenticated
#define NV_CLI_PARAM_TEMPORARY_READY_EVENT           "--temporary-ready-event"
/** Enable strict verification: checksum required, Authenticode required, pin must match */
#define NV_CLI_STRICT_VERIFICATION                   "--strict-verification"

//
// App exit codes
//

//
// Error codes
// 
#define NV_E_CLI_PARSING                             100
#define NV_E_AUTOSTART                               101
#define NV_E_SCHEDULED_TASK                          102
#define NV_E_EXTRACT_SELF_UPDATE                     103
#define NV_E_SERVER_RESPONSE                         104
#define NV_E_PRODUCT_DETECTION                       105
#define NV_E_BUSY                                    106
#define NV_E_DOWNLOAD_FAILED                         107
#define NV_E_SETUP_LAUNCH_FAILED                     108
#define NV_E_SETUP_FAILED                            109
#define NV_E_POSTPONE_PURGE_FAILED                   110
#define NV_E_TERMINATE_PROCESS_BEFORE_UPDATE_FAILED  111
#define NV_E_INVALID_PARAMETERS                      112
#define NV_E_INVALID_MODULE_NAME                     113
#define NV_E_CREATE_D3D_DEVICE                       114
#define NV_E_CHECKSUM_MISMATCH                       115
#define NV_E_SIGNATURE_INVALID                       116
#define NV_E_PUBLISHER_MISMATCH                      117
#define NV_E_MANIFEST_SIGNATURE_INVALID              118
#define NV_E_MANIFEST_DOWNGRADE                      119
#define NV_E_UPDATES_DISABLED_QUERY_FAILED           120
#define NV_E_UPDATES_DISABLED_WRITE_FAILED           121
#define NV_E_SHOW_OPTIONS_FAILED                     122
/** Temporary-copy launch, parent authentication, or readiness handshake failed. */
#define NV_E_TEMPORARY_HANDOFF                       123
/** Machine-wide --install / --uninstall was requested without an elevated Administrator or SYSTEM token. */
#define NV_E_ELEVATION_REQUIRED                      124
/** Machine-wide --install / --uninstall was requested from a path that is not administrator-protected. */
#define NV_E_MACHINE_WIDE_PATH                       125

//
// Success codes
// 
#define NV_S_INSTALL                                 200
#define NV_S_SELF_UPDATER                            201
#define NV_S_UP_TO_DATE                              202
#define NV_S_UPDATE_FINISHED                         203
#define NV_S_USER_POSTPONED                          204
#define NV_S_POSTPONE_PERIOD                         205
#define NV_S_POSTPONE_PURGE                          206
#define NV_S_LAUNCHED_TEMPORARY                      207
#define NV_S_CLOSED_WHILE_UPDATER_RUNNING            208
/** The watched product was still running after the maximum wait period; nothing shown or installed, retry on next run. */
#define NV_S_PRODUCT_IN_USE_TIMEOUT                  209
/** Another updater process for the same executable path is already running; activation was signaled and this process exited. */
#define NV_S_INSTANCE_ALREADY_RUNNING                210
/** User preference already disables update notifications; no server contact. */
#define NV_S_UPDATES_DISABLED                        211
/** Offline --show-options dialog completed. */
#define NV_S_SHOW_OPTIONS                            212
/** User just opted out of update notifications from the wizard. */
#define NV_S_USER_DISABLED_UPDATES                   213

/** Hard ceiling on the product-busy wait loop, in minutes. Configured values above this are clamped. */
#define NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES           180
