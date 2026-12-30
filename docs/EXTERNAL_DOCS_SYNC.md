# Proposed Vicius documentation updates

These snippets are intended for the corresponding Vicius pages in `nefarius/docs.nefarius.at`.

## Exit-Codes.md

| Code | Meaning |
|---|---|
| `107` (`NV_E_DOWNLOAD_FAILED`) | The selected release could not be downloaded. Check the updater log for the attempted URL and transfer error. |
| `108` (`NV_E_SETUP_LAUNCH_FAILED`) | The verified setup process could not be started. |
| `109` (`NV_E_SETUP_FAILED`) | Setup failed, or the updater could not prepare or apply the setup payload. Check the updater log for the installer or Windows error. |
| `115` (`NV_E_CHECKSUM_MISMATCH`) | The downloaded payload does not match the manifest checksum. |
| `116` (`NV_E_SIGNATURE_INVALID`) | Payload signature verification failed under the active policy. |
| `117` (`NV_E_PUBLISHER_MISMATCH`) | The verified publisher did not match the configured pin. |
| `118` (`NV_E_MANIFEST_SIGNATURE_INVALID`) | A manifest signature required by local policy was missing or invalid. |
| `119` (`NV_E_MANIFEST_DOWNGRADE`) | The manifest was rejected by the persisted rollback policy. |
| `123` (`NV_E_TEMPORARY_HANDOFF`) | The temporary updater could not authenticate or complete the handoff. |
| `124` (`NV_E_ELEVATION_REQUIRED`) | `--install --machine-wide` or `--uninstall --machine-wide` was requested from a process that is not an elevated Administrator or `SYSTEM`. Re-run from an elevated prompt or installer. |
| `125` (`NV_E_MACHINE_WIDE_PATH`) | `--install --machine-wide` or `--uninstall --machine-wide` was requested from an updater path that is not administrator-protected on the Windows system drive, or that contains a reparse point. Install the updater under an administrator-owned directory such as `Program Files` and retry. |

`201` (`NV_S_SELF_UPDATER`) reports that the updater handed off to the self-update process, not that replacement has already succeeded.

## Command-Line-Arguments.md

#### `--machine-wide`

Can be used with [`--install`](#-install) or [`--uninstall`](#-uninstall) to register or remove autostart and the daily Scheduled Task for every interactive user on the machine, instead of only the current user.

- `--install --machine-wide` writes `HKLM\SOFTWARE\Microsoft\Windows\CurrentVersion\Run` (64-bit view) with `"<updater>" --autostart --no-scheduled-task`, and creates one Scheduled Task that runs as `BUILTIN\Users` (`S-1-5-32-545`) in each interactive session.
- `--install --machine-wide` also removes the current user's leftover `HKCU` Run value for the same updater name, then recreates the shared Scheduled Task as machine-wide. Other users' per-user Run values are left in place and must be cleaned separately if they should not keep launching `--autostart`.
- `--uninstall --machine-wide` removes that machine-wide Run value and Scheduled Task. A missing value or task is not an error.
- A per-user `--uninstall` removes the current-user Run value and leaves a machine-wide Scheduled Task in place.
- The process must already be elevated (Administrator or `SYSTEM`). Unelevated callers exit with `124` (`NV_E_ELEVATION_REQUIRED`) and do not change registration.
- The updater must already be installed on an administrator-protected path on the Windows system drive, with no reparse points along the installation path. Callers that fail this check exit with `125` (`NV_E_MACHINE_WIDE_PATH`) and do not change registration.
- `--no-autostart` and `--no-scheduled-task` still skip the corresponding machine-wide step.
- Without `--machine-wide`, `--install` / `--uninstall` keep the existing per-user `HKCU` Run key and current-user Scheduled Task.

## Signature-Verification.md

`--strict-verification` requires a SHA-256 payload checksum and rejects MD5 and SHA-1 even if the supplied digest matches. Strict publisher comparison also requires a usable local publisher pin; an empty pin configuration does not satisfy it. A remote manifest cannot relax the local policy when strict verification is active or the updater is configured with local authority. Publish the detached signature for the exact manifest bytes served to clients and keep signed manifest versions monotonic for each channel.

Elevated self-update requires an administrator-protected installation on the Windows system drive, with no reparse points along the installation path. Use the normal installer for an installation that requires elevation but does not meet these prerequisites.

## Remote-Configuration.md

Use HTTPS for release and self-update artifact URLs, including mirrors and redirect targets. Browser links such as help, installation error, and emergency URLs accept only absolute HTTPS URLs without embedded credentials. Remote Markdown images also require HTTPS.

Supply `downloadSize` and `detectionSize` in bytes. Native x86 clients support values above 4 GiB. If the manifest includes a signed `manifestVersion`, use a monotonically increasing value within each channel. After a version is recorded, omitting it does not reset rollback protection.

## Local-Configuration.md

To select a channel from the sidecar, set `instance.channel`, for example:

```json
{
  "instance": {
    "channel": "preview"
  }
}
```

An explicit non-empty `--channel` takes precedence. An omitted or `null` `instance.channel` leaves the existing selection unchanged.

## Emergency-Feature.md

For interactive updates, the updater opens a configured `emergencyUrl` in the default browser after it accepts the update manifest. Silent updates do not open it. Use an absolute HTTPS URL with no embedded credentials; plain HTTP, local file paths, and custom URI schemes are rejected.
