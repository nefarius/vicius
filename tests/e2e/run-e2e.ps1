#!/usr/bin/env pwsh
#Requires -Version 7.0
<#
.SYNOPSIS
    Runs the vicius E2E test suite against a locally started example server.

.DESCRIPTION
    Each scenario copies the appropriate updater binary to an isolated temp dir,
    invokes it with --silent-update (headless mode) and --force-local-version
    to guarantee a deterministic "installed vs. available" comparison, then
    asserts the process exit code against the expected value.

    Exit codes tested:
        NV_S_UPDATE_FINISHED = 203
        NV_S_UP_TO_DATE      = 202
        NV_S_SELF_UPDATER    = 201
        NV_S_INSTANCE_ALREADY_RUNNING = 210
        NV_S_UPDATES_DISABLED = 211
        NV_S_POSTPONE_PERIOD = 205
        NV_S_POSTPONE_PURGE = 206
        NV_S_LAUNCHED_TEMPORARY = 207
        NV_E_TEMPORARY_HANDOFF = 123
        NV_E_ELEVATION_REQUIRED = 124
        NV_E_MACHINE_WIDE_PATH = 125
        NV_E_SERVER_RESPONSE = 104
        NV_E_SIGNATURE_INVALID = 116
        NV_E_DOWNLOAD_FAILED = 107

.PARAMETER MainBin
    Path to the main E2E updater binary (e2e_Main_Updater.exe), built with
    NV_FLAGS_ALLOW_HTTP_DOWNLOAD and pointing at localhost:5200.

.PARAMETER SigBin
    Path to the signed-manifest E2E updater binary (e2eSig_Sig_Updater.exe),
    same as MainBin plus NV_MANIFEST_PUBLIC_KEY compiled in.

.PARAMETER ProdBin
    Path to the standard release updater (example_Demo_Updater.exe) built WITHOUT
    NV_FLAGS_ALLOW_HTTP_DOWNLOAD, used for the HttpRejected negative-control test.

.PARAMETER ArtifactsDir
    E2E_ARTIFACTS_DIR: directory pre-populated by CI with payload.zip, payload_edge.zip,
    setup.exe, updater_selfupdate.exe, SignedManifest/, and TamperedManifest/ subdirectories.
    The MSI scenario fixtures (error-page.msi, compound-stub.msi, payload.msi) are generated
    into this directory when the script starts.

.PARAMETER ServerDir
    Path to the examples/server project directory (for 'dotnet run').

.PARAMETER LogDir
    Directory where per-scenario log files are written. Defaults to a 'e2e-logs'
    subdirectory next to this script.
#>
param(
    [Parameter(Mandatory)]
    [string] $MainBin,

    [Parameter(Mandatory)]
    [string] $SigBin,

    [Parameter(Mandatory)]
    [string] $ProdBin,

    [Parameter(Mandatory)]
    [string] $ArtifactsDir,

    [Parameter(Mandatory)]
    [string] $ServerDir,

    [string] $LogDir = (Join-Path $PSScriptRoot 'e2e-logs'),

    # Optional: path to the minisign .key file used by the server for dynamic manifest signing.
    # When supplied together with -MinisignPassword the DynamicSignedManifest / DynamicTamperedManifest
    # scenarios are enabled.
    [string] $MinisignSecKey = '',

    # Optional: password for the minisign secret key supplied via -MinisignSecKey.
    [string] $MinisignPassword = '',

    # Skip the implicit 'dotnet build' of the example server when the caller
    # (CI) has already built it in a previous step.
    [switch] $SkipBuild
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'
. (Join-Path $PSScriptRoot 'E2EHelpers.ps1')

# ---------------------------------------------------------------------------
# Helpers
# ---------------------------------------------------------------------------

function Write-Header([string] $title) {
    $line = '─' * 60
    Write-Host "`n$line"
    Write-Host "  $title"
    Write-Host $line
}

function Test-E2EProcessElevated {
    $identity = [Security.Principal.WindowsIdentity]::GetCurrent()
    $principal = [Security.Principal.WindowsPrincipal]::new($identity)
    return $principal.IsInRole([Security.Principal.WindowsBuiltInRole]::Administrator)
}

function Get-E2ERunValue {
    param(
        [ValidateSet('CurrentUser', 'LocalMachine')]
        [string] $Hive,
        [string] $Name
    )

    if ($Hive -eq 'CurrentUser') {
        $path = 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run'
        if (-not (Test-Path -LiteralPath $path)) { return $null }
        $property = Get-ItemProperty -LiteralPath $path -Name $Name -ErrorAction SilentlyContinue
        if ($null -eq $property) { return $null }
        return [string]$property.$Name
    }

    $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
        [Microsoft.Win32.RegistryHive]::LocalMachine,
        [Microsoft.Win32.RegistryView]::Registry64)
    try {
        $key = $base.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\Run')
        if ($null -eq $key) { return $null }
        try {
            $value = $key.GetValue($Name, $null)
            if ($null -eq $value) { return $null }
            return [string]$value
        } finally {
            $key.Dispose()
        }
    } finally {
        $base.Dispose()
    }
}

function Remove-E2ERegistrationArtifacts {
    param(
        [string] $Stem,
        [switch] $MachineWide
    )

    Remove-ItemProperty -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' `
        -Name $Stem -ErrorAction SilentlyContinue
    if ($MachineWide) {
        $base = [Microsoft.Win32.RegistryKey]::OpenBaseKey(
            [Microsoft.Win32.RegistryHive]::LocalMachine,
            [Microsoft.Win32.RegistryView]::Registry64)
        try {
            $key = $null
            try {
                $key = $base.OpenSubKey('SOFTWARE\Microsoft\Windows\CurrentVersion\Run', $true)
            } catch {
                $key = $null
            }
            if ($null -ne $key) {
                try { $key.DeleteValue($Stem, $false) } catch { } finally { $key.Dispose() }
            }
        } finally {
            $base.Dispose()
        }
    }
    Unregister-ScheduledTask -TaskName $Stem -TaskPath '\' -Confirm:$false -ErrorAction SilentlyContinue
}

function Invoke-UpdaterCli {
    param(
        [string] $ExePath,
        [string[]] $ArgumentList,
        [string] $LogFile,
        [string] $Description,
        [int] $TimeoutMs = 60000
    )

    Remove-Item -LiteralPath $LogFile -Force -ErrorAction SilentlyContinue
    $proc = Start-E2EChild -FilePath $ExePath -ArgumentList ($ArgumentList + @(
        '--silent', '--log-to-file', $LogFile, '--log-level', 'debug'
    ))
    Wait-ScenarioProcess $proc $Description $TimeoutMs
    return $proc.ExitCode
}

function New-SystemTimeBytes([datetime] $Utc) {
    $d = $Utc.ToUniversalTime()
    $bytes = New-Object byte[] 16
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Year), 0, $bytes, 0, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Month), 0, $bytes, 2, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16][int]$d.DayOfWeek), 0, $bytes, 4, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Day), 0, $bytes, 6, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Hour), 0, $bytes, 8, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Minute), 0, $bytes, 10, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Second), 0, $bytes, 12, 2)
    [Buffer]::BlockCopy([BitConverter]::GetBytes([uint16]$d.Millisecond), 0, $bytes, 14, 2)
    return ,$bytes
}

function Wait-ScenarioProcess {
    param(
        [System.Diagnostics.Process] $Process,
        [string] $Description,
        [int] $TimeoutMs = 60000
    )

    if (-not $Process.WaitForExit($TimeoutMs)) {
        try {
            $Process.Kill($true)
            [void]$Process.WaitForExit(5000)
        } catch {
            if (-not $Process.HasExited) { Write-Warning "Could not stop $Description`: $_" }
        }
        throw "$Description did not exit within ${TimeoutMs}ms."
    }
}

function Assert-SelfUpdatePreserved {
    param([string] $ExePath, [string] $OriginalHash, [string] $OriginalStreamHash, [int] $TimeoutMs)

    $serverLog = Join-Path $LogDir 'server.stdout.txt'
    $artifactResponse = 'E2E self-update fixture delivered'
    $longExePath = Get-LongWindowsPath $ExePath
    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    do {
        # Match only rundll32 for this invocation, not other self-updates on the machine.
        $hosts = @(Get-CimInstance Win32_Process -Filter "Name = 'rundll32.exe'" -OperationTimeoutSec 5 |
            Where-Object {
                $_.CommandLine -and (
                    $_.CommandLine.Contains($ExePath, [StringComparison]::OrdinalIgnoreCase) -or
                    $_.CommandLine.Contains($longExePath, [StringComparison]::OrdinalIgnoreCase)
                )
            })
        if ($hosts.Count -eq 0 -and (Select-String -LiteralPath $serverLog -Pattern $artifactResponse -Quiet)) {
            $stageDirs = Get-ChildItem -LiteralPath (Split-Path -Parent $ExePath) -Directory -Force -Filter '.vicius-update-*'
            foreach ($stage in $stageDirs) {
                $backup = Join-Path $stage.FullName 'backup.exe'
                if (Test-Path -LiteralPath $backup) {
                    throw "Self-update left an unrestored backup at '$backup'."
                }
            }
            if (-not (Test-Path -LiteralPath $ExePath -PathType Leaf)) {
                throw 'Self-update removed the original updater after downloading the unsigned fixture.'
            }
            if ((Get-FileHash -LiteralPath $ExePath -Algorithm SHA256).Hash -ne $OriginalHash) {
                throw 'Self-update changed the original updater after downloading the unsigned fixture.'
            }
            # CI serves a copy of the same EXE bytes; replacing the installed file with
            # those bytes would still lose the updater DLL attached by --install.
            if ((Get-SelfUpdaterStreamHash $ExePath) -ne $OriginalStreamHash) {
                throw 'Self-update changed the original updater DLL stream.'
            }
            Write-Host '  Self-update left the original updater unchanged.'
            return
        }
        Start-Sleep -Milliseconds 200
    } while ($timer.ElapsedMilliseconds -lt $TimeoutMs)

    foreach ($hostProcess in $hosts) {
        Stop-Process -Id $hostProcess.ProcessId -Force -ErrorAction SilentlyContinue
    }
    $delivered = Select-String -LiteralPath $serverLog -Pattern $artifactResponse -Quiet
    throw "Self-update did not fetch the unsigned fixture and finish within ${TimeoutMs}ms (fixture delivered: $delivered; active workers: $($hosts.Count))."
}

function Get-SelfUpdaterStreamHash([string] $ExePath) {
    $stream = [System.IO.File]::OpenRead("${ExePath}:updater.dll")
    try {
        return (Get-FileHash -InputStream $stream -Algorithm SHA256).Hash
    } finally {
        $stream.Dispose()
    }
}

function Invoke-Scenario {
    param(
        [string]      $Name,
        [string]      $SourceBin,                  # full path to the binary to copy
        [string]      $ExeName,                    # name the binary is copied to (determines tenant path)
        [string]      $LocalVersion    = '',        # --force-local-version value; empty = omit the flag
        [int]         $ExpectedExit,
        [bool]        $SkipSelfUpdate  = $true,
        [bool]        $NeedsInstall    = $false,
        [bool]        $UseLocalVersion = $true,     # false = omit --force-local-version (server-driven detection)
        [hashtable]   $Sidecar         = $null,    # optional: @{ name = "..."; content = "..." }
        [scriptblock] $PreScenario        = $null,    # runs before the binary is invoked
        [scriptblock] $PostScenario       = $null,   # runs in finally, even on failure
        [string[]]    $ExpectLogContains    = @(),   # each substring must appear in the log file
        [string[]]    $ExpectLogNotContains = @(),   # none of these substrings may appear in the log file
        [string[]]    $ExpectLogMatches     = @(),   # each regex must match the log file
        [string[]]    $ExtraArgs            = @(),   # additional CLI tokens (e.g. --strict-verification)
        [hashtable]   $ExtraEnv             = @{},
        [int]         $TimeoutMs            = 60000
    )

    Write-Header "Scenario: $Name (expect exit $ExpectedExit)"

    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    $workDir = Join-Path $env:TEMP "vicius E2E $Name $(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null

    $exePath = Join-Path $workDir $ExeName
    $logFile = Join-Path $LogDir "$Name.log"

    $result = $null
    $got = $null
    $stateHash = $null
    try {
        Copy-Item -LiteralPath $SourceBin -Destination $exePath
        $stateHash = Get-ViciusStateIdentityHash -ExePath $exePath
        if ($null -ne $Sidecar) {
            $sidecarPath = Join-Path $workDir $Sidecar.Name
            $Sidecar.Content | Set-Content -LiteralPath $sidecarPath -Encoding utf8
        }
        Remove-Item -LiteralPath $logFile -Force -ErrorAction SilentlyContinue
        if ($null -ne $PreScenario) {
            Write-Host "  Running pre-scenario hook..."
            & $PreScenario $exePath
        }

        # ── Optional install step (extracts DLL to Alternate Data Stream) ────
        if ($NeedsInstall) {
            Write-Host "  Running --install step..."
            $remaining = Get-E2ERemainingMs $timer $TimeoutMs $Name
            $installProc = Start-E2EChild `
                -FilePath $exePath `
                -ArgumentList '--install', '--no-autostart', '--no-scheduled-task',
                              '--log-to-file', $logFile, '--log-level', 'debug'
            Wait-ScenarioProcess $installProc "$Name install step" $remaining
            $installCode = $installProc.ExitCode
            Write-Host "  Install step exit code: $installCode"
            if ($installCode -ne 200) {
                Write-Warning "  Install step returned $installCode (expected 200); skipping test."
                $result = @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $installCode;
                             LogFailures = @(); Note = "install step failed" }
            }
        }

        if ($null -eq $result) {
            # ── Main test invocation ─────────────────────────────────────────────
            $args = @(
                '--silent-update',
                '--ignore-busy-state',
                '--log-to-file', $logFile,
                '--log-level', 'debug'
            )
            # Only pass --force-local-version when the scenario uses FixedVersion detection.
            # Server-driven detection scenarios (registry, file version) must omit it so the
            # manifest's shared.detection block is honoured.
            if ($UseLocalVersion -and $LocalVersion -ne '') {
                $args = @('--force-local-version', $LocalVersion) + $args
            }
            if ($SkipSelfUpdate) { $args += '--skip-self-update' }
            if ($ExtraArgs.Count -gt 0) { $args += $ExtraArgs }

            $originalHash = if ($Name -eq 'SelfUpdate') {
                (Get-FileHash -LiteralPath $exePath -Algorithm SHA256).Hash
            }
            $originalStreamHash = if ($Name -eq 'SelfUpdate') {
                Get-SelfUpdaterStreamHash $exePath
            }
            $remaining = Get-E2ERemainingMs $timer $TimeoutMs $Name
            Write-Host "  Running: $ExeName $args"
            $proc = Start-E2EChild `
                -FilePath $exePath `
                -ArgumentList $args `
                -Environment $ExtraEnv
            Wait-ScenarioProcess $proc "$Name updater" $remaining
            $got = $proc.ExitCode

            if ($Name -eq 'SelfUpdate' -and $got -eq 201) {
                Assert-SelfUpdatePreserved -ExePath $exePath -OriginalHash $originalHash -OriginalStreamHash $originalStreamHash `
                    -TimeoutMs (Get-E2ERemainingMs $timer $TimeoutMs $Name)
            }

            # ── Log assertions ────────────────────────────────────────────────────
            $logPassed   = $true
            $logFailures = @()
            if ($ExpectLogContains.Count -gt 0 -or $ExpectLogNotContains.Count -gt 0 -or $ExpectLogMatches.Count -gt 0) {
                $logContent = if (Test-Path $logFile) {
                    Get-Content $logFile -Raw -ErrorAction SilentlyContinue
                } else { '' }
                foreach ($substr in $ExpectLogContains) {
                    if ($logContent -notlike "*$substr*") {
                        $logPassed = $false
                        $logFailures += "Expected in log: '$substr'"
                    }
                }
                foreach ($substr in $ExpectLogNotContains) {
                    if ($logContent -like "*$substr*") {
                        $logPassed = $false
                        $logFailures += "NOT expected in log: '$substr'"
                    }
                }
                foreach ($pattern in $ExpectLogMatches) {
                    if ($logContent -notmatch $pattern) {
                        $logPassed = $false
                        $logFailures += "Expected log to match: '$pattern'"
                    }
                }
            }

            $passed = ($got -eq $ExpectedExit) -and $logPassed
            $status = if ($passed) { 'PASS' } else { 'FAIL' }
            Write-Host "  $status  exit=$got  expected=$ExpectedExit"

            if (-not $passed) {
                Write-Host "  Log tail:"
                if (Test-Path $logFile) {
                    Get-Content $logFile -Tail 30 | ForEach-Object { Write-Host "    $_" }
                }
                foreach ($msg in $logFailures) {
                    Write-Host "  LOG ASSERTION FAILED: $msg"
                }
            }

            $result = @{ Name = $Name; Passed = $passed; Expected = $ExpectedExit; Got = $got; LogFailures = $logFailures }
        }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        $result = @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $got;
                     LogFailures = @($_.Exception.Message) }
    }
    finally {
        if ($null -ne $PostScenario) {
            Write-Host "  Running post-scenario hook..."
            try {
                & $PostScenario $exePath
            }
            catch {
                Write-Host "  FAIL  post-scenario: $($_.Exception.Message)"
                if ($null -eq $result) {
                    $result = @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $null; LogFailures = @() }
                }
                $result.Passed = $false
                $result.LogFailures += $_.Exception.Message
            }
        }
        try {
            if ($stateHash) { Remove-E2EIsolatedState $stateHash }
        } finally {
            if ($Name -eq 'SelfUpdate' -and -not $result.Passed) {
                Write-Warning "Preserving the failed self-update workspace at '$workDir'."
            } else {
                Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
    }

    return $result
}

function Invoke-TempCopyHandoffScenario {
    param(
        [Parameter(Mandatory)]
        [string] $SourceBin,

        [Parameter(Mandatory)]
        [ValidateSet('SilentUpdate', 'Background', 'Interactive', 'TerminateHandle')]
        [string] $Mode
    )

    $Name = "TempCopy$Mode"
    $ParentExit = 207  # NV_S_LAUNCHED_TEMPORARY
    $ChildExit = 203   # NV_S_UPDATE_FINISHED
    Write-Header "Scenario: $Name (expect parent $ParentExit, child $ChildExit)"

    if (-not ('TempCopyInheritedLaunch' -as [type])) {
        Add-Type -TypeDefinition @'
using System;
using System.ComponentModel;
using System.Runtime.InteropServices;
using System.Text;

public static class TempCopyInheritedLaunch {
    const uint PROCESS_TERMINATE = 0x0001;
    const uint PROCESS_QUERY_LIMITED_INFORMATION = 0x1000;

    [StructLayout(LayoutKind.Sequential, CharSet = CharSet.Unicode)]
    struct STARTUPINFOW {
        public int cb;
        public IntPtr lpReserved;
        public IntPtr lpDesktop;
        public IntPtr lpTitle;
        public int dwX;
        public int dwY;
        public int dwXSize;
        public int dwYSize;
        public int dwXCountChars;
        public int dwYCountChars;
        public int dwFillAttribute;
        public int dwFlags;
        public short wShowWindow;
        public short cbReserved2;
        public IntPtr lpReserved2;
        public IntPtr hStdInput;
        public IntPtr hStdOutput;
        public IntPtr hStdError;
    }

    [StructLayout(LayoutKind.Sequential)]
    struct PROCESS_INFORMATION {
        public IntPtr hProcess;
        public IntPtr hThread;
        public uint dwProcessId;
        public uint dwThreadId;
    }

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern IntPtr OpenProcess(uint dwDesiredAccess, bool bInheritHandle, uint dwProcessId);

    [DllImport("kernel32.dll", SetLastError = true, CharSet = CharSet.Unicode)]
    static extern bool CreateProcessW(
        string lpApplicationName,
        StringBuilder lpCommandLine,
        IntPtr lpProcessAttributes,
        IntPtr lpThreadAttributes,
        bool bInheritHandles,
        uint dwCreationFlags,
        IntPtr lpEnvironment,
        string lpCurrentDirectory,
        ref STARTUPINFOW lpStartupInfo,
        out PROCESS_INFORMATION lpProcessInformation);

    [DllImport("kernel32.dll", SetLastError = true)]
    static extern bool CloseHandle(IntPtr hObject);

    public static long OpenInheritableTerminateHandle(uint processId) {
        IntPtr handle = OpenProcess(PROCESS_TERMINATE | PROCESS_QUERY_LIMITED_INFORMATION, true, processId);
        if (handle == IntPtr.Zero) {
            throw new Win32Exception(Marshal.GetLastWin32Error());
        }
        return handle.ToInt64();
    }

    public static uint StartInherited(string application, string commandLine, long terminateHandle) {
        IntPtr inherited = new IntPtr(terminateHandle);
        try {
            STARTUPINFOW startup = new STARTUPINFOW();
            startup.cb = Marshal.SizeOf(typeof(STARTUPINFOW));
            StringBuilder command = new StringBuilder(commandLine, 32768);
            PROCESS_INFORMATION process;
            if (!CreateProcessW(application, command, IntPtr.Zero, IntPtr.Zero, true, 0,
                                IntPtr.Zero, null, ref startup, out process)) {
                throw new Win32Exception(Marshal.GetLastWin32Error());
            }
            CloseHandle(process.hThread);
            CloseHandle(process.hProcess);
            return process.dwProcessId;
        }
        finally {
            if (inherited != IntPtr.Zero) {
                CloseHandle(inherited);
            }
        }
    }
}
'@
    }

    $workDir = Join-Path $env:TEMP "vicius-e2e-$Name-$(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null

    $exeName = "e2e_${Name}_Updater.exe"
    $exePath = Join-Path $workDir $exeName
    Copy-Item -Path $SourceBin -Destination $exePath

    $logPath = Join-Path $LogDir "$Name.log"
    Remove-Item -Path $logPath -Force -ErrorAction SilentlyContinue

    $feedUrl = 'http://localhost:5200/api/e2e/HappyExe/updates.json'
    $stateId = "e2e-tempcopy-$($Mode.ToLowerInvariant())-$(New-Guid)"
    $sidecar = @{
        instance = @{
            serverUrlTemplate = $feedUrl
            authority         = 'Local'
            stateId           = $stateId
        }
        shared = @{
            runAsTemporaryCopy = $true
            windowTitle        = "E2E $Name"
        }
    } | ConvertTo-Json -Depth 6
    Set-Content -Path (Join-Path $workDir "$([System.IO.Path]::GetFileNameWithoutExtension($exeName)).json") -Value $sidecar -Encoding utf8

    $previousTemp = $env:TEMP
    $previousTmp = $env:TMP
    $previousAutoAdvance = $env:NV_E2E_AUTO_ADVANCE
    $tempRoot = Join-Path $workDir 'temp'
    New-Item -ItemType Directory -Path $tempRoot | Out-Null
    $parentProc = $null
    $childProc = $null
    $childImage = $null
    $victim = $null
    $autoAdvance = $Mode -in @('Background', 'Interactive')

    try {
        # Phase 1 creates a private directory under the process temp root.
        # Put it under our work directory so cleanup never touches other updates.
        $env:TEMP = $tempRoot
        $env:TMP = $tempRoot
        if ($autoAdvance) {
            $env:NV_E2E_AUTO_ADVANCE = '1'
        }
        else {
            Remove-Item Env:\NV_E2E_AUTO_ADVANCE -ErrorAction SilentlyContinue
        }

        $parentArgs = @(
            '--force-local-version', '0.0.1',
            '--ignore-busy-state',
            '--skip-self-update',
            '--log-to-file', $logPath,
            '--log-level', 'debug'
        )
        if ($Mode -eq 'SilentUpdate' -or $Mode -eq 'TerminateHandle') {
            $parentArgs = @('--silent-update') + $parentArgs
        }
        elseif ($Mode -eq 'Background') {
            $parentArgs = @('--background') + $parentArgs
        }

        if ($Mode -eq 'TerminateHandle') {
            $victim = Start-Process -FilePath "$env:SystemRoot\System32\ping.exe" `
                -ArgumentList '-n', '180', '127.0.0.1' -WindowStyle Hidden -PassThru
            $handle = [TempCopyInheritedLaunch]::OpenInheritableTerminateHandle([uint32]$victim.Id)
            $commandLine = ConvertTo-E2ECommandLine (@($exePath) + $parentArgs +
                @('--terminate-process-before-update', "$handle"))
            Write-Host "  Starting parent with inherited terminate handle: $commandLine"
            $parentPid = [TempCopyInheritedLaunch]::StartInherited($exePath, $commandLine, [int64]$handle)
            $parentProc = Get-Process -Id $parentPid -ErrorAction Stop
            $null = $parentProc.Handle
        }
        else {
            Write-Host "  Starting parent: $exeName $($parentArgs -join ' ')"
            $parentProc = Start-E2EChild -FilePath $exePath -ArgumentList $parentArgs
            $null = $parentProc.Handle
        }

        $deadline = (Get-Date).AddSeconds(120)
        while ((Get-Date) -lt $deadline) {
            if (-not $childProc) {
                $child = Get-CimInstance Win32_Process -Filter "Name = '$exeName' AND ParentProcessId = $($parentProc.Id)" -OperationTimeoutSec 5 |
                    Where-Object { $_.CommandLine -like '*--temporary*' } |
                    Select-Object -First 1
                if ($null -ne $child) {
                    try {
                        $childProc = Get-Process -Id $child.ProcessId -ErrorAction Stop
                        # Open the process handle while it is still running. ExitCode stays empty
                        # if the handle is opened only after the process has already exited.
                        $null = $childProc.Handle
                        $childImage = $child.ExecutablePath
                        Write-Host "  Temporary copy started (PID $($childProc.Id))"
                    }
                    catch {
                        $childProc = $null
                        Write-Host "  Temporary copy PID $($child.ProcessId) exited before it could be tracked"
                    }
                }
            }

            $parentDone = $parentProc.HasExited
            $childDone = $null -ne $childProc -and $childProc.HasExited
            if ($parentDone -and $childDone) {
                break
            }
            if ($parentDone -and $null -eq $childProc -and ((Get-Date) -gt $parentProc.StartTime.AddSeconds(20))) {
                break
            }
            Start-Sleep -Milliseconds 100
        }

        if (-not $parentProc.HasExited) {
            Stop-Process -Id $parentProc.Id -Force -ErrorAction SilentlyContinue
            $parentProc.WaitForExit(5000) | Out-Null
            throw 'Parent did not finish the temporary-copy handoff within 120 seconds.'
        }
        if ($null -eq $childProc) {
            throw 'Temporary copy did not start.'
        }
        if (-not $childProc.HasExited) {
            throw 'Temporary copy did not exit within the 120-second scenario timeout.'
        }

        $parentCode = $parentProc.ExitCode
        $childCode = $childProc.ExitCode
        $logFailures = @()
        # Windows can provide TEMP as an 8.3 alias while CIM reports the long image path.
        $longTempRoot = Get-LongWindowsPath $tempRoot
        $expectedChildImage = Join-Path ([WildcardPattern]::Escape($longTempRoot)) "Vicius-updater-*\$exeName"
        if ($childImage -notlike $expectedChildImage) {
            $logFailures += "Temporary copy was not launched from a private scenario directory: '$childImage'"
        }
        $logText = if (Test-Path $logPath) { Get-Content $logPath -Raw -ErrorAction SilentlyContinue } else { '' }
        if ([string]::IsNullOrEmpty($logText)) {
            $logFailures += "Missing handoff log at $logPath"
            $logText = ''
        }

        $required = @(
            "Temporary copy verified against parent $exePath",
            'Using configured stateId for persisted user state',
            'Temporary copy signaled readiness',
            # The parent and child append to the same log from separate processes.
            # The parent's "reported ready" message can be lost when the child's
            # file sink opens the log concurrently. Parent exit 207 plus the child
            # readiness, lock acquisition and successful exit below prove handoff.
            "Acquired single-instance lock for $exePath",
            "Requesting update info from $feedUrl"
        )
        if ($Mode -eq 'SilentUpdate' -or $Mode -eq 'TerminateHandle') {
            $required += 'Silent update: setup finished successfully'
        }
        else {
            $required += 'Setup finished successfully'
        }
        if ($Mode -eq 'TerminateHandle') {
            $required += "Terminated PID $($victim.Id)"
        }

        foreach ($needle in $required) {
            $count = ([regex]::Matches($logText, [regex]::Escape($needle))).Count
            $minimum = if ($needle -like 'Using configured stateId*' -or $needle -like 'Requesting update info*' -or $needle -like 'Acquired single-instance lock*') { 2 } else { 1 }
            if ($count -lt $minimum) {
                $logFailures += "Expected '$needle' at least $minimum time(s), found $count"
            }
        }

        $product = ($exeName -replace '^(\w+)_(\w+)_Updater\.exe$', '$2')
        foreach ($forbidden in @(
            'No local configuration found',
            "api/e2e/$product",
            'GET request failed',
            'Another updater instance is already running',
            'Temporary and silent switches can not be used together',
            'not a valid HANDLE'
        )) {
            if ($logText.Contains($forbidden)) {
                $logFailures += "Unexpected log text: '$forbidden'"
            }
        }

        if ($null -ne $victim) {
            $victim.Refresh()
            if (-not $victim.HasExited) {
                $logFailures += "Victim PID $($victim.Id) was still running after setup"
            }
        }

        $passed = ($parentCode -eq $ParentExit) -and ($childCode -eq $ChildExit) -and ($logFailures.Count -eq 0)
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  parent=$parentCode child=$childCode  expected=$ParentExit/$ChildExit"
        if (-not $passed) {
            Write-Host "  Handoff log tail:"
            if (Test-Path $logPath) {
                Get-Content $logPath -Tail 40 | ForEach-Object { Write-Host "    $_" }
            }
            foreach ($msg in $logFailures) {
                Write-Host "  LOG ASSERTION FAILED: $msg"
            }
        }

        return @{
            Name = $Name
            Passed = $passed
            Expected = "$ParentExit/$ChildExit"
            Got = "$parentCode/$childCode"
            LogFailures = $logFailures
        }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        if (Test-Path $logPath) {
            Write-Host "  Handoff log tail:"
            Get-Content $logPath -Tail 40 | ForEach-Object { Write-Host "    $_" }
        }
        return @{
            Name = $Name
            Passed = $false
            Expected = "$ParentExit/$ChildExit"
            Got = $null
            LogFailures = @($_.Exception.Message)
        }
    }
    finally {
        $env:NV_E2E_AUTO_ADVANCE = $previousAutoAdvance
        $env:TEMP = $previousTemp
        $env:TMP = $previousTmp
        if ($null -ne $childProc -and -not $childProc.HasExited) {
            Stop-Process -Id $childProc.Id -Force -ErrorAction SilentlyContinue
            [void]$childProc.WaitForExit(5000)
        }
        if ($null -ne $parentProc -and -not $parentProc.HasExited) {
            Stop-Process -Id $parentProc.Id -Force -ErrorAction SilentlyContinue
            [void]$parentProc.WaitForExit(5000)
        }
        if ($null -ne $victim -and -not $victim.HasExited) {
            Stop-Process -Id $victim.Id -Force -ErrorAction SilentlyContinue
        }
        try {
            Remove-E2EIsolatedState (Get-ViciusStateIdentityHash -StateId $stateId)
        } finally {
            Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Invoke-DuplicateInstanceScenario {
    param(
        [string] $SourceBin,
        [string] $ExeName = 'e2e_HappyZip_Updater.exe'
    )

    $Name = 'DuplicateInstance'
    $ExpectedExit = 210  # NV_S_INSTANCE_ALREADY_RUNNING
    Write-Header "Scenario: $Name (expect exit $ExpectedExit)"

    $workDir = Join-Path $env:TEMP "vicius-e2e-$Name-$(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null

    $exePath = Join-Path $workDir $ExeName
    Copy-Item -Path $SourceBin -Destination $exePath
    $stateHash = Get-ViciusStateIdentityHash -ExePath $exePath

    # Fresh logs each run — stale content must not signal readiness or satisfy assertions.
    $ownerLog = Join-Path $LogDir "$Name-owner.log"
    $dupLog   = Join-Path $LogDir "$Name-duplicate.log"
    Remove-Item -Path $ownerLog, $dupLog -Force -ErrorAction SilentlyContinue

    # Hold process keeps the owner in the product-in-use wait after lock acquisition
    # until we release it (after the duplicate has finished).
    $holdImageName = 'vicius-e2e-hold.exe'
    $holdExe = Join-Path $workDir $holdImageName
    Copy-Item -Path (Join-Path $env:SystemRoot 'System32\ping.exe') -Destination $holdExe

    $sidecarPath = Join-Path $workDir ([System.IO.Path]::GetFileNameWithoutExtension($ExeName) + '.json')
    $sidecar = @{
        instance = @{
            authority = 'Local'
        }
        shared = @{
            productBusyDetection = @{
                imageNames          = @($holdImageName)
                pollIntervalSeconds = 5
                maxWaitMinutes      = 5
            }
        }
    } | ConvertTo-Json -Depth 6
    Set-Content -Path $sidecarPath -Value $sidecar -Encoding utf8

    $ownerProc = $null
    $holdProc  = $null

    try {
        Write-Host "  Starting hold process ($holdImageName)..."
        $holdProc = Start-Process `
            -FilePath $holdExe `
            -ArgumentList '-t', '127.0.0.1' `
            -PassThru -WindowStyle Hidden

        $ownerArgs = @(
            '--force-local-version', '0.0.1',
            '--silent-update',
            '--ignore-busy-state',
            '--skip-self-update',
            '--log-to-file', $ownerLog,
            '--log-level', 'debug'
        )

        Write-Host "  Starting owner: $ExeName $ownerArgs"
        $ownerProc = Start-E2EChild `
            -FilePath $exePath `
            -ArgumentList $ownerArgs

        # Wait until the owner holds the single-instance lock (or exits unexpectedly).
        $deadline = (Get-Date).AddSeconds(30)
        $lockAcquired = $false
        while ((Get-Date) -lt $deadline) {
            if ($ownerProc.HasExited) {
                throw "Owner exited early with code $($ownerProc.ExitCode) before acquiring the lock."
            }
            if (Test-Path $ownerLog) {
                $ownerLogText = Get-Content $ownerLog -Raw -ErrorAction SilentlyContinue
                if ($ownerLogText -like '*Acquired single-instance lock for*') {
                    $lockAcquired = $true
                    break
                }
            }
            Start-Sleep -Milliseconds 100
        }

        if (-not $lockAcquired) {
            throw 'Owner did not acquire the single-instance lock within 30 seconds.'
        }

        # Confirm the owner entered the product-in-use hold (still alive + hold active).
        $holdDeadline = (Get-Date).AddSeconds(60)
        $inUseHold = $false
        while ((Get-Date) -lt $holdDeadline) {
            if ($ownerProc.HasExited) {
                throw "Owner exited with code $($ownerProc.ExitCode) before the product-in-use hold."
            }
            if (Test-Path $ownerLog) {
                $ownerLogText = Get-Content $ownerLog -Raw -ErrorAction SilentlyContinue
                if ($ownerLogText -like '*Product in use*' -or $ownerLogText -like '*matched process by name*') {
                    $inUseHold = $true
                    break
                }
            }
            Start-Sleep -Milliseconds 200
        }
        if (-not $inUseHold) {
            throw 'Owner did not enter the product-in-use hold before duplicate launch.'
        }

        Write-Host "  Owner holds the lock (PID $($ownerProc.Id)); launching duplicate..."
        $dupArgs = @(
            '--force-local-version', '0.0.1',
            '--silent-update',
            '--ignore-busy-state',
            '--skip-self-update',
            '--log-to-file', $dupLog,
            '--log-level', 'debug'
        )

        $dupProc = Start-E2EChild `
            -FilePath $exePath `
            -ArgumentList $dupArgs
        Wait-ScenarioProcess $dupProc 'Duplicate updater' 15000
        $got = $dupProc.ExitCode

        # Owner must still be holding the lock through the entire duplicate run.
        if ($ownerProc.HasExited) {
            throw "Owner exited with code $($ownerProc.ExitCode) before the duplicate finished."
        }

        # Release the hold only after the duplicate has completed.
        if ($null -ne $holdProc -and -not $holdProc.HasExited) {
            Write-Host "  Releasing hold process (PID $($holdProc.Id))..."
            Stop-Process -Id $holdProc.Id -Force -ErrorAction SilentlyContinue
            $holdProc.WaitForExit(5000) | Out-Null
        }

        $logFailures = @()
        $dupLogText = if (Test-Path $dupLog) {
            Get-Content $dupLog -Raw -ErrorAction SilentlyContinue
        } else { '' }

        $expectedLog = 'Another updater instance is already running for'
        if ($dupLogText -notlike "*$expectedLog*") {
            $logFailures += "Expected in duplicate log: '$expectedLog'"
        }

        $passed = ($got -eq $ExpectedExit) -and ($logFailures.Count -eq 0)
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  exit=$got  expected=$ExpectedExit"

        if (-not $passed) {
            Write-Host "  Duplicate log tail:"
            if (Test-Path $dupLog) {
                Get-Content $dupLog -Tail 30 | ForEach-Object { Write-Host "    $_" }
            }
            foreach ($msg in $logFailures) {
                Write-Host "  LOG ASSERTION FAILED: $msg"
            }
        }

        return @{ Name = $Name; Passed = $passed; Expected = $ExpectedExit; Got = $got; LogFailures = $logFailures }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        if (Test-Path $ownerLog) {
            Write-Host "  Owner log tail:"
            Get-Content $ownerLog -Tail 30 | ForEach-Object { Write-Host "    $_" }
        }
        return @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $null;
                  LogFailures = @($_.Exception.Message) }
    }
    finally {
        if ($null -ne $holdProc -and -not $holdProc.HasExited) {
            Stop-Process -Id $holdProc.Id -Force -ErrorAction SilentlyContinue
            $holdProc.WaitForExit(5000) | Out-Null
        }
        if ($null -ne $ownerProc -and -not $ownerProc.HasExited) {
            Write-Host "  Stopping owner (PID $($ownerProc.Id))..."
            Stop-Process -Id $ownerProc.Id -Force -ErrorAction SilentlyContinue
            $ownerProc.WaitForExit(5000) | Out-Null
        }
        try {
            Remove-E2EIsolatedState $stateHash
        } finally {
            Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
        }
    }
}

function Invoke-SameNameIsolationScenario {
    param([string] $SourceBin)

    $Name = 'SameNamePathIsolation'
    $ExpectedExitA = 211
    $ExpectedExitB = 203
    Write-Header "Scenario: $Name (expect A=$ExpectedExitA, B=$ExpectedExitB)"

    $workRoot = Join-Path $env:TEMP "vicius-e2e-$Name-$(New-Guid)"
    $dirA = Join-Path $workRoot 'productA'
    $dirB = Join-Path $workRoot 'productB'
    New-Item -ItemType Directory -Path $dirA | Out-Null
    New-Item -ItemType Directory -Path $dirB | Out-Null

    # Shared filename (same stem) in two directories; avoid updater.exe so leftover
    # HKCU legacy keys from a real product named "updater" cannot leak into this test.
    $exeName = 'e2e_SameNameIsolation_Updater.exe'
    $sidecarName = 'e2e_SameNameIsolation_Updater.json'
    $exeA = Join-Path $dirA $exeName
    $exeB = Join-Path $dirB $exeName
    Copy-Item -Path $SourceBin -Destination $exeA
    Copy-Item -Path $SourceBin -Destination $exeB

    $sidecar = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/HappyZip/updates.json"}}'
    Set-Content -Path (Join-Path $dirA $sidecarName) -Value $sidecar -Encoding utf8
    Set-Content -Path (Join-Path $dirB $sidecarName) -Value $sidecar -Encoding utf8

    $logA = Join-Path $LogDir "$Name-A.log"
    $logB = Join-Path $LogDir "$Name-B.log"
    $hashA = Get-ViciusStateIdentityHash -ExePath $exeA
    $hashB = Get-ViciusStateIdentityHash -ExePath $exeB
    $keyA = Get-ViciusIsolatedStateKey $hashA
    $keyB = Get-ViciusIsolatedStateKey $hashB

    $legacyStem = [System.IO.Path]::GetFileNameWithoutExtension($exeName)
    $legacyOpt = "HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\Vicius\$legacyStem"
    $legacyApp = "HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\$legacyStem"
    $legacyOptExisted = Test-Path -Path $legacyOpt
    $legacyAppExisted = Test-Path -Path $legacyApp
    $savedLegacyDisabled = $null
    if ($legacyOptExisted) {
        $savedLegacyDisabled = Get-ItemProperty -Path $legacyOpt -Name 'UpdatesDisabled' -ErrorAction SilentlyContinue
    }

    try {
        if ($hashA -eq $hashB) {
            throw "Path-based state hashes collided for same-named updaters in different directories"
        }

        Write-Host "  Seeding isolated disable flag for product A only ($keyA)..."
        $null = New-Item -Path $keyA -Force
        Set-ItemProperty -Path $keyA -Name 'UpdatesDisabled' -Value 1 -Type DWord

        $commonArgs = @(
            '--silent-update', '--ignore-busy-state', '--skip-self-update',
            '--force-local-version', '0.0.1', '--log-level', 'debug'
        )

        Remove-Item -LiteralPath $logA, $logB -Force -ErrorAction SilentlyContinue
        $procA = Start-E2EChild -FilePath $exeA -ArgumentList ($commonArgs + @('--log-to-file', $logA))
        Wait-ScenarioProcess $procA 'Same-name updater A'
        $procB = Start-E2EChild -FilePath $exeB -ArgumentList ($commonArgs + @('--log-to-file', $logB))
        Wait-ScenarioProcess $procB 'Same-name updater B'

        $logFailures = @()
        $logAText = if (Test-Path $logA) { Get-Content $logA -Raw -ErrorAction SilentlyContinue } else { '' }
        $logBText = if (Test-Path $logB) { Get-Content $logB -Raw -ErrorAction SilentlyContinue } else { '' }
        if ($logAText -notlike '*Update notifications are disabled by user preference, skipping update check*') {
            $logFailures += 'Product A did not honor its isolated disable flag'
        }
        if ($logBText -like '*Update notifications are disabled by user preference, skipping update check*') {
            $logFailures += 'Product B incorrectly inherited product A disable state'
        }
        if ($logBText -notlike '*Requesting update info*') {
            $logFailures += 'Product B did not contact the server'
        }

        $passed = ($procA.ExitCode -eq $ExpectedExitA) -and ($procB.ExitCode -eq $ExpectedExitB) -and ($logFailures.Count -eq 0)
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  A=$($procA.ExitCode) B=$($procB.ExitCode)"

        return @{
            Name = $Name
            Passed = $passed
            Expected = "$ExpectedExitA/$ExpectedExitB"
            Got = "$($procA.ExitCode)/$($procB.ExitCode)"
            LogFailures = $logFailures
        }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        return @{ Name = $Name; Passed = $false; Expected = "$ExpectedExitA/$ExpectedExitB"; Got = $null;
                  LogFailures = @($_.Exception.Message) }
    }
    finally {
        Remove-Item -Path $keyA -Recurse -Force -ErrorAction SilentlyContinue
        Remove-Item -Path $keyB -Recurse -Force -ErrorAction SilentlyContinue
        if ($legacyOptExisted) {
            if ($null -ne $savedLegacyDisabled) {
                $null = New-Item -Path $legacyOpt -Force
                Set-ItemProperty -Path $legacyOpt -Name 'UpdatesDisabled' `
                    -Value ([int]$savedLegacyDisabled.UpdatesDisabled) -Type DWord
            } else {
                Remove-ItemProperty -Path $legacyOpt -Name 'UpdatesDisabled' -ErrorAction SilentlyContinue
            }
        } else {
            Remove-Item -Path $legacyOpt -Recurse -Force -ErrorAction SilentlyContinue
        }
        if (-not $legacyAppExisted) {
            Remove-Item -Path $legacyApp -Recurse -Force -ErrorAction SilentlyContinue
        }
        Remove-Item -Path $workRoot -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function New-E2EProtectedWorkDir {
    param([string] $Name)

    $workDir = Join-Path ${env:ProgramFiles} "vicius E2E $Name $(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null
    return $workDir
}

function Invoke-RegistrationScenario {
    param(
        [string] $SourceBin,
        [bool] $MachineWide
    )

    $Name = if ($MachineWide) { 'MachineWideRegistration' } else { 'CurrentUserRegistration' }
    $ExpectedExit = 200
    Write-Header "Scenario: $Name (expect exit $ExpectedExit)"

    $exeName = if ($MachineWide) { 'e2e_RegMachine_Updater.exe' } else { 'e2e_RegUser_Updater.exe' }
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($exeName)
    $workDir = if ($MachineWide) {
        New-E2EProtectedWorkDir -Name $Name
    } else {
        $dir = Join-Path $env:TEMP "vicius E2E $Name $(New-Guid)"
        New-Item -ItemType Directory -Path $dir | Out-Null
        $dir
    }
    $exePath = Join-Path $workDir $exeName
    $installLog = Join-Path $LogDir "$Name-install.log"
    $autostartLog = Join-Path $LogDir "$Name-autostart.log"
    $uninstallLog = Join-Path $LogDir "$Name-uninstall.log"
    $failures = [System.Collections.Generic.List[string]]::new()
    $got = $null

    try {
        Copy-Item -LiteralPath $SourceBin -Destination $exePath
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide:$MachineWide
        if ($MachineWide) {
            New-Item -Path 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' -Force | Out-Null
            Set-ItemProperty -LiteralPath 'HKCU:\Software\Microsoft\Windows\CurrentVersion\Run' `
                -Name $stem -Value "`"$exePath`" --autostart"
        }

        $installArgs = @('--install')
        if ($MachineWide) { $installArgs += '--machine-wide' }
        $got = Invoke-UpdaterCli -ExePath $exePath -ArgumentList $installArgs -LogFile $installLog `
            -Description "$Name install"
        if ($got -ne 200) {
            $failures.Add("install exit $got, expected 200")
        }

        $hive = if ($MachineWide) { 'LocalMachine' } else { 'CurrentUser' }
        $runValue = Get-E2ERunValue -Hive $hive -Name $stem
        if ([string]::IsNullOrEmpty($runValue)) {
            $failures.Add("missing $hive Run value '$stem'")
        } else {
            if ($runValue -notlike "*$exePath*") {
                $failures.Add("Run value does not contain the updater path: $runValue")
            }
            if ($MachineWide) {
                if ($runValue -notlike '*--autostart --no-scheduled-task*') {
                    $failures.Add("machine-wide Run value missing --autostart --no-scheduled-task: $runValue")
                }
                if ($null -ne (Get-E2ERunValue -Hive CurrentUser -Name $stem)) {
                    $failures.Add('machine-wide install left the current-user HKCU Run value in place')
                }
            } elseif ($runValue -notlike '*--autostart*') {
                $failures.Add("per-user Run value missing --autostart: $runValue")
            } elseif ($runValue -like '*--no-scheduled-task*') {
                $failures.Add("per-user Run value unexpectedly includes --no-scheduled-task: $runValue")
            }
        }

        $task = Get-ScheduledTask -TaskName $stem -TaskPath '\' -ErrorAction SilentlyContinue
        if ($null -eq $task) {
            $failures.Add("Scheduled Task '$stem' was not created")
        } elseif ($MachineWide) {
            $groupId = [string]$task.Principal.GroupId
            if ($groupId -ne 'S-1-5-32-545' -and $groupId -notmatch '(^|\\)Users$') {
                $failures.Add("machine-wide task GroupId was '$groupId', expected S-1-5-32-545")
            }
            if ([string]$task.Principal.LogonType -ne 'Group') {
                $failures.Add("machine-wide task LogonType was '$($task.Principal.LogonType)', expected Group")
            }
            if ([string]$task.Settings.MultipleInstances -ne 'Parallel') {
                $failures.Add("machine-wide task MultipleInstances was '$($task.Settings.MultipleInstances)', expected Parallel")
            }

            $autostartExit = Invoke-UpdaterCli -ExePath $exePath `
                -ArgumentList @('--autostart', '--no-scheduled-task', '--skip-self-update', '--ignore-busy-state') `
                -LogFile $autostartLog -Description "$Name autostart"
            $autostartText = if (Test-Path $autostartLog) { Get-Content $autostartLog -Raw -ErrorAction SilentlyContinue } else { '' }
            if ($autostartText -like '*Failed to (re-)create Scheduled Task*') {
                $failures.Add("machine-wide --autostart --no-scheduled-task attempted to rewrite the task (exit $autostartExit)")
            }

            $perUserUninstall = Invoke-UpdaterCli -ExePath $exePath -ArgumentList @('--uninstall') `
                -LogFile $uninstallLog -Description "$Name per-user uninstall"
            if ($perUserUninstall -ne 200) {
                $failures.Add("per-user uninstall after machine-wide install exit $perUserUninstall, expected 200")
            }
            if ($null -eq (Get-ScheduledTask -TaskName $stem -TaskPath '\' -ErrorAction SilentlyContinue)) {
                $failures.Add('per-user uninstall deleted the machine-wide Scheduled Task')
            }
            if ($null -eq (Get-E2ERunValue -Hive LocalMachine -Name $stem)) {
                $failures.Add('per-user uninstall removed the machine-wide HKLM Run value')
            }
        } elseif ([string]$task.Principal.LogonType -ne 'Interactive') {
            $failures.Add("per-user task LogonType was '$($task.Principal.LogonType)', expected Interactive")
        }

        $uninstallArgs = @('--uninstall')
        if ($MachineWide) { $uninstallArgs += '--machine-wide' }
        $uninstallExit = Invoke-UpdaterCli -ExePath $exePath -ArgumentList $uninstallArgs -LogFile $uninstallLog `
            -Description "$Name uninstall"
        if ($uninstallExit -ne 200) {
            $failures.Add("uninstall exit $uninstallExit, expected 200")
        }
        if ($null -ne (Get-E2ERunValue -Hive $hive -Name $stem)) {
            $failures.Add("$hive Run value '$stem' remained after uninstall")
        }
        if ($null -ne (Get-ScheduledTask -TaskName $stem -TaskPath '\' -ErrorAction SilentlyContinue)) {
            $failures.Add("Scheduled Task '$stem' remained after uninstall")
        }

        $secondUninstall = Invoke-UpdaterCli -ExePath $exePath -ArgumentList $uninstallArgs -LogFile $uninstallLog `
            -Description "$Name idempotent uninstall"
        if ($secondUninstall -ne 200) {
            $failures.Add("second uninstall exit $secondUninstall, expected 200")
        }

        $passed = $failures.Count -eq 0
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  install=$got"
        foreach ($msg in $failures) { Write-Host "  ASSERTION FAILED: $msg" }
        return @{ Name = $Name; Passed = $passed; Expected = $ExpectedExit; Got = $got; LogFailures = @($failures) }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        return @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $got; LogFailures = @($_.Exception.Message) }
    }
    finally {
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide:$MachineWide
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-MachineWideUnelevatedScenario {
    param([string] $SourceBin)

    $Name = 'MachineWideUnelevated'
    $ExpectedExit = 124
    Write-Header "Scenario: $Name (expect exit $ExpectedExit)"

    $exeName = 'e2e_RegUnelevated_Updater.exe'
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($exeName)
    $workDir = Join-Path $env:TEMP "vicius E2E $Name $(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null
    $exePath = Join-Path $workDir $exeName
    $installLog = Join-Path $LogDir "$Name-install.log"
    $uninstallLog = Join-Path $LogDir "$Name-uninstall.log"
    $failures = [System.Collections.Generic.List[string]]::new()
    $got = $null

    try {
        Copy-Item -LiteralPath $SourceBin -Destination $exePath
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide

        $got = Invoke-UpdaterCli -ExePath $exePath -ArgumentList @('--install', '--machine-wide') `
            -LogFile $installLog -Description "$Name install"
        if ($got -ne 124) {
            $failures.Add("unelevated machine-wide install exit $got, expected 124")
        }
        if ($null -ne (Get-E2ERunValue -Hive LocalMachine -Name $stem)) {
            $failures.Add('unelevated machine-wide install wrote an HKLM Run value')
        }
        if ($null -ne (Get-ScheduledTask -TaskName $stem -TaskPath '\' -ErrorAction SilentlyContinue)) {
            $failures.Add('unelevated machine-wide install created a Scheduled Task')
        }

        $uninstallExit = Invoke-UpdaterCli -ExePath $exePath -ArgumentList @('--uninstall', '--machine-wide') `
            -LogFile $uninstallLog -Description "$Name uninstall"
        if ($uninstallExit -ne 124) {
            $failures.Add("unelevated machine-wide uninstall exit $uninstallExit, expected 124")
        }

        $passed = $failures.Count -eq 0
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  install=$got"
        foreach ($msg in $failures) { Write-Host "  ASSERTION FAILED: $msg" }
        return @{ Name = $Name; Passed = $passed; Expected = $ExpectedExit; Got = $got; LogFailures = @($failures) }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        return @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $got; LogFailures = @($_.Exception.Message) }
    }
    finally {
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

function Invoke-MachineWideUnprotectedPathScenario {
    param([string] $SourceBin)

    $Name = 'MachineWideUnprotectedPath'
    $ExpectedExit = 125
    Write-Header "Scenario: $Name (expect exit $ExpectedExit)"

    $exeName = 'e2e_RegUnprotected_Updater.exe'
    $stem = [System.IO.Path]::GetFileNameWithoutExtension($exeName)
    $workDir = Join-Path $env:TEMP "vicius E2E $Name $(New-Guid)"
    New-Item -ItemType Directory -Path $workDir | Out-Null
    $exePath = Join-Path $workDir $exeName
    $installLog = Join-Path $LogDir "$Name-install.log"
    $uninstallLog = Join-Path $LogDir "$Name-uninstall.log"
    $failures = [System.Collections.Generic.List[string]]::new()
    $got = $null

    try {
        Copy-Item -LiteralPath $SourceBin -Destination $exePath
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide

        $got = Invoke-UpdaterCli -ExePath $exePath -ArgumentList @('--install', '--machine-wide') `
            -LogFile $installLog -Description "$Name install"
        if ($got -ne 125) {
            $failures.Add("unprotected machine-wide install exit $got, expected 125")
        }
        if ($null -ne (Get-E2ERunValue -Hive LocalMachine -Name $stem)) {
            $failures.Add('unprotected machine-wide install wrote an HKLM Run value')
        }
        if ($null -ne (Get-ScheduledTask -TaskName $stem -TaskPath '\' -ErrorAction SilentlyContinue)) {
            $failures.Add('unprotected machine-wide install created a Scheduled Task')
        }

        $uninstallExit = Invoke-UpdaterCli -ExePath $exePath -ArgumentList @('--uninstall', '--machine-wide') `
            -LogFile $uninstallLog -Description "$Name uninstall"
        if ($uninstallExit -ne 125) {
            $failures.Add("unprotected machine-wide uninstall exit $uninstallExit, expected 125")
        }

        $passed = $failures.Count -eq 0
        $status = if ($passed) { 'PASS' } else { 'FAIL' }
        Write-Host "  $status  install=$got"
        foreach ($msg in $failures) { Write-Host "  ASSERTION FAILED: $msg" }
        return @{ Name = $Name; Passed = $passed; Expected = $ExpectedExit; Got = $got; LogFailures = @($failures) }
    }
    catch {
        Write-Host "  FAIL  $($_.Exception.Message)"
        return @{ Name = $Name; Passed = $false; Expected = $ExpectedExit; Got = $got; LogFailures = @($_.Exception.Message) }
    }
    finally {
        Remove-E2ERegistrationArtifacts -Stem $stem -MachineWide
        Remove-Item -LiteralPath $workDir -Recurse -Force -ErrorAction SilentlyContinue
    }
}

# ---------------------------------------------------------------------------
# Main
# ---------------------------------------------------------------------------

New-Item -ItemType Directory -Path $LogDir -Force | Out-Null

# Validate inputs
foreach ($p in @($MainBin, $SigBin, $ProdBin, $ArtifactsDir, $ServerDir)) {
    if (-not (Test-Path $p)) { throw "Required path not found: $p" }
}

$serverJob = $null
$results   = [System.Collections.Generic.List[hashtable]]::new()
$ArtifactsDir = (Resolve-Path -LiteralPath $ArtifactsDir).ProviderPath
$ServerDir = (Resolve-Path -LiteralPath $ServerDir).ProviderPath
$LogDir = (Resolve-Path -LiteralPath $LogDir).ProviderPath

try {
    # Payloads the MSI scenarios download. Generated here so no installer binary is committed.
    # error-page.msi is an HTML document; compound-stub.msi has only the OLE signature.
    $htmlPayload = "<!DOCTYPE html>`r`n<html><body>Not an installer</body></html>"
    [System.IO.File]::WriteAllText((Join-Path $ArtifactsDir 'error-page.msi'), $htmlPayload)
    [System.IO.File]::WriteAllBytes(
        (Join-Path $ArtifactsDir 'compound-stub.msi'),
        [byte[]](0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1, 0, 0, 0, 0, 0, 0, 0, 0))
    . (Join-Path $PSScriptRoot 'New-E2EMinimalMsi.ps1')
    New-E2EMinimalMsi -Path (Join-Path $ArtifactsDir 'payload.msi') | Out-Null

    # Build the server before launching its DLL, unless CI already built it.
    if (-not $SkipBuild) {
        Write-Host 'Building example server...'
        & dotnet build $ServerDir -c Release --nologo -v quiet
        if ($LASTEXITCODE -ne 0) { throw "dotnet build failed with exit $LASTEXITCODE" }
    } else {
        Write-Host 'Skipping example server build (-SkipBuild).'
        $serverDll = Join-Path $ServerDir 'bin' 'Release' 'net10.0' 'server.dll'
        if (-not (Test-Path -LiteralPath $serverDll)) {
            throw "SkipBuild was set but the example server is not built: $serverDll"
        }
    }

    $serverJob = Start-E2EServerProcess -ServerDir $ServerDir -ArtifactsDir $ArtifactsDir -LogDir $LogDir `
        -MinisignSecKey $MinisignSecKey -MinisignPassword $MinisignPassword

    # ── HttpRejected sidecar content ────────────────────────────────────────
    # The production binary's config file can override serverUrlTemplate.
    # The binary lacks NV_FLAGS_ALLOW_HTTP_DOWNLOAD so http://localhost is rejected.
    $httpRejectedSidecar = @{
        Name    = 'example_Demo_Updater.json'
        Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/{}/updates.json"}}'
    }

    # ── Scenario table ───────────────────────────────────────────────────────
    $isolatedDisableStateId = "e2e-stable-disable-$(New-Guid)"
    $scenarios = @(
        @{
            Name           = 'HappyZip'
            SourceBin      = $MainBin
            ExeName        = 'e2e_HappyZip_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
            # A normal operator-supplied header must survive the stricter parsing path.
            ExtraArgs      = @('--add-header', 'E2E-Scenario=HappyZip')
            ExpectLogNotContains = @('Ignoring --add-header argument')
            ExpectLogMatches = @('tempFile = .+\.zip')
        },
        @{
            # Archive-extraction edge cases: empty directory entry, a DeleteIfPresent
            # override for a file absent at the destination, and a normal create entry.
            # Regression coverage for crashes/uncaught exceptions previously thrown out
            # of the setup task by malformed or edge-case ZIP payloads.
            Name           = 'ZipEdgeCases'
            SourceBin      = $MainBin
            ExeName        = 'e2e_ZipEdgeCases_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
        },
        @{
            Name           = 'HappyExe'
            SourceBin      = $MainBin
            ExeName        = 'e2e_HappyExe_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
            ExpectLogMatches = @('tempFile = .+\.exe')
        },
        @{
            Name           = 'UpToDate'
            SourceBin      = $MainBin
            ExeName        = 'e2e_UpToDate_Updater.exe'
            LocalVersion   = '2.0.0'
            ExpectedExit   = 202
            SkipSelfUpdate = $true
        },
        @{
            # Persistent per-user opt-out must short-circuit before RequestUpdateInfo.
            # Seeds the isolated State\v1\<hash> key computed from the updater path.
            Name                 = 'UpdatesDisabled'
            SourceBin            = $MainBin
            ExeName              = 'e2e_UpdatesDisabled_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 211
            SkipSelfUpdate       = $true
            PreScenario          = {
                param($ExePath)
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $key = Get-ViciusIsolatedStateKey $hash
                Write-Host "  Seeding $key UpdatesDisabled=1..."
                $null = New-Item -Path $key -Force
                Set-ItemProperty -Path $key -Name 'UpdatesDisabled' -Value 1 -Type DWord
            }
            PostScenario         = {
                param($ExePath)
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $key = Get-ViciusIsolatedStateKey $hash
                Write-Host "  Cleaning up $key..."
                Remove-Item -Path $key -Recurse -Force -ErrorAction SilentlyContinue
            }
            ExpectLogContains    = @('Update notifications are disabled by user preference, skipping update check')
            ExpectLogNotContains = @('Requesting update info')
        },
        @{
            # Compatibility: a pre-isolation UpdatesDisabled DWORD under Vicius\{filename}
            # must still be honored and copied onto the isolated key.
            Name                 = 'UpdatesDisabledLegacyMigration'
            SourceBin            = $MainBin
            ExeName              = 'e2e_UpdatesDisabledLegacy_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 211
            SkipSelfUpdate       = $true
            PreScenario          = {
                $key = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\Vicius\e2e_UpdatesDisabledLegacy_Updater'
                Write-Host "  Seeding legacy $key UpdatesDisabled=1..."
                $null = New-Item -Path $key -Force
                Set-ItemProperty -Path $key -Name 'UpdatesDisabled' -Value 1 -Type DWord
            }
            PostScenario         = {
                param($ExePath)
                $legacy = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\Vicius\e2e_UpdatesDisabledLegacy_Updater'
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $isolated = Get-ViciusIsolatedStateKey $hash
                Write-Host "  Cleaning up legacy and isolated disable keys..."
                Remove-Item -Path $legacy -Recurse -Force -ErrorAction SilentlyContinue
                Remove-Item -Path $isolated -Recurse -Force -ErrorAction SilentlyContinue
            }
            ExpectLogContains    = @(
                'Migrated UpdatesDisabled from legacy filename key to isolated state',
                'Update notifications are disabled by user preference, skipping update check'
            )
            ExpectLogNotContains = @('Requesting update info')
        },
        @{
            # Explicit local stateId must hash independently of the install path.
            Name                 = 'UpdatesDisabledStateId'
            SourceBin            = $MainBin
            ExeName              = 'e2e_UpdatesDisabledStateId_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 211
            SkipSelfUpdate       = $true
            Sidecar              = @{
                Name    = 'e2e_UpdatesDisabledStateId_Updater.json'
                Content = '{"instance":{"stateId":"' + $isolatedDisableStateId + '"}}'
            }
            PreScenario          = {
                $hash = Get-ViciusStateIdentityHash -StateId $isolatedDisableStateId
                $key = Get-ViciusIsolatedStateKey $hash
                Write-Host "  Seeding stateId key $key UpdatesDisabled=1..."
                $null = New-Item -Path $key -Force
                Set-ItemProperty -Path $key -Name 'UpdatesDisabled' -Value 1 -Type DWord
            }
            PostScenario         = {
                Remove-E2EIsolatedState (Get-ViciusStateIdentityHash -StateId $isolatedDisableStateId)
            }
            ExpectLogContains    = @(
                'Using configured stateId for persisted user state',
                'Update notifications are disabled by user preference, skipping update check'
            )
            ExpectLogNotContains = @('Requesting update info')
        },
        @{
            # A still-valid legacy postpone timestamp must migrate and suppress the UI (205).
            Name                 = 'PostponeLegacyMigration'
            SourceBin            = $MainBin
            ExeName              = 'e2e_PostponeLegacy_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 205
            SkipSelfUpdate       = $true
            Sidecar              = @{
                Name    = 'e2e_PostponeLegacy_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/HappyZip/updates.json"}}'
            }
            PreScenario          = {
                $key = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PostponeLegacy_Updater\Postpone'
                Write-Host "  Seeding legacy postpone timestamp under $key..."
                $null = New-Item -Path $key -Force
                Set-ItemProperty -Path $key -Name 'LastTimestamp' -Value (New-SystemTimeBytes ([datetime]::UtcNow)) -Type Binary
            }
            PostScenario         = {
                param($ExePath)
                $legacy = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PostponeLegacy_Updater'
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $isolated = Get-ViciusIsolatedStateKey $hash
                Remove-Item -Path $legacy -Recurse -Force -ErrorAction SilentlyContinue
                Remove-Item -Path $isolated -Recurse -Force -ErrorAction SilentlyContinue
            }
            ExpectLogContains    = @('Migrated postpone timestamp from legacy filename key to isolated state')
        },
        @{
            # Truncated legacy SYSTEMTIME must not be treated as a valid postpone window.
            Name                 = 'PostponeMalformedLegacy'
            SourceBin            = $MainBin
            ExeName              = 'e2e_PostponeMalformed_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 203
            SkipSelfUpdate       = $true
            Sidecar              = @{
                Name    = 'e2e_PostponeMalformed_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/HappyZip/updates.json"}}'
            }
            PreScenario          = {
                $key = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PostponeMalformed_Updater\Postpone'
                Write-Host "  Seeding malformed legacy postpone timestamp under $key..."
                $null = New-Item -Path $key -Force
                Set-ItemProperty -Path $key -Name 'LastTimestamp' -Value ([byte[]](1, 2, 3)) -Type Binary
            }
            PostScenario         = {
                Remove-Item -Path 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PostponeMalformed_Updater' `
                    -Recurse -Force -ErrorAction SilentlyContinue
            }
            ExpectLogContains    = @('Ignoring malformed postpone timestamp')
        },
        @{
            # --purge-postpone must clear this identity's postpone state and ignore
            # the shared legacy timestamp, without deleting that timestamp for
            # other same-named updaters that have not migrated yet.
            Name                 = 'PurgePostponeBothLocations'
            SourceBin            = $MainBin
            ExeName              = 'e2e_PurgePostpone_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 206
            SkipSelfUpdate       = $true
            ExtraArgs            = @('--purge-postpone')
            PreScenario          = {
                param($ExePath)
                $legacy = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PurgePostpone_Updater\Postpone'
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $isolated = "$(Get-ViciusIsolatedStateKey $hash)\Postpone"
                Write-Host "  Seeding postpone values at legacy and isolated keys..."
                $null = New-Item -Path $legacy -Force
                $null = New-Item -Path $isolated -Force
                $ts = New-SystemTimeBytes ([datetime]::UtcNow)
                Set-ItemProperty -Path $legacy -Name 'LastTimestamp' -Value $ts -Type Binary
                Set-ItemProperty -Path $isolated -Name 'LastTimestamp' -Value $ts -Type Binary
            }
            PostScenario         = {
                param($ExePath)
                $legacy = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\e2e_PurgePostpone_Updater'
                $hash = Get-ViciusStateIdentityHash -ExePath $ExePath
                $isolated = Get-ViciusIsolatedStateKey $hash
                try {
                    $legacyValue = Get-ItemProperty -Path "$legacy\Postpone" -Name 'LastTimestamp' -ErrorAction SilentlyContinue
                    $isolatedValue = Get-ItemProperty -Path "$isolated\Postpone" -Name 'LastTimestamp' -ErrorAction SilentlyContinue
                    $purged = Get-ItemProperty -Path $isolated -Name 'PostponePurged' -ErrorAction SilentlyContinue
                    if ($null -eq $legacyValue) {
                        throw "Purge deleted the shared legacy postpone timestamp"
                    }
                    if ($null -ne $isolatedValue) {
                        throw "Purge left isolated LastTimestamp behind"
                    }
                    if ($null -eq $purged -or [int]$purged.PostponePurged -ne 1) {
                        throw "Purge did not record isolated PostponePurged=1"
                    }
                }
                finally {
                    Remove-Item -Path $legacy -Recurse -Force -ErrorAction SilentlyContinue
                    Remove-Item -Path $isolated -Recurse -Force -ErrorAction SilentlyContinue
                }
            }
            ExpectLogContains    = @('Purged postpone data for isolated state; left shared legacy timestamp in place')
        },
        @{
            Name           = 'ChecksumMismatch'
            SourceBin      = $MainBin
            ExeName        = 'e2e_ChecksumMismatch_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 115
            SkipSelfUpdate = $true
        },
        @{
            Name           = 'ServerError'
            SourceBin      = $MainBin
            ExeName        = 'e2e_ServerError_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 104
            SkipSelfUpdate = $true
        },
        @{
            Name           = 'HttpRejected'
            SourceBin      = $ProdBin
            ExeName        = 'example_Demo_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 104
            SkipSelfUpdate = $true
            Sidecar        = $httpRejectedSidecar
        },
        @{
            Name           = 'SelfUpdate'
            SourceBin      = $MainBin
            ExeName        = 'e2e_SelfUpdate_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 201
            SkipSelfUpdate = $false
            NeedsInstall   = $true
        },
        @{
            # SignedManifest's fixture (tests/e2e's SignedManifest/updates.json) sets
            # shared.signatureVerificationMode = "Disabled" and is served with a valid
            # minisig signature against $SigBin's compiled-in NV_MANIFEST_PUBLIC_KEY, so the
            # override must be applied (not rejected) — proving a verified manifest CAN apply
            # an allowed policy override. Absence of the "Ignoring remote ... override" log
            # lines (added by the verification-policy trust-boundary hardening) is the
            # positive-control signal for this.
            Name              = 'SignedManifest'
            SourceBin         = $SigBin
            ExeName           = 'e2eSig_SignedManifest_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            ExpectLogNotContains = @('Ignoring remote signatureVerificationMode override')
        },
        @{
            Name           = 'TamperedManifest'
            SourceBin      = $SigBin
            ExeName        = 'e2eSig_TamperedManifest_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 118
            SkipSelfUpdate = $true
        },
        @{
            # Negative control for SignedManifest: same signed manifest/override, but
            # --strict-verification is passed locally on the CLI. A local operator flag must
            # remain dominant over even a *verified* remote override: the override is
            # rejected (log line present) even though the manifest signature itself is valid,
            # AND --strict-verification additionally escalates the local default policy from
            # WhenPresent/Relaxed to Required/Strict (see InstanceConfig::InstanceConfig).
            # Since the test payload.zip is unsigned, Required mode then hard-fails it with
            # NV_E_SIGNATURE_INVALID (116) instead of the 203 every other happy-path scenario
            # gets — the strongest possible proof that the remote "Disabled" override never
            # took effect. Reuses the SignedManifest fixture/endpoint (same tenant path via
            # ExeName) so the manifest and its signature are identical to that scenario —
            # only the local --strict-verification flag differs.
            Name                 = 'StrictVerificationDominant'
            SourceBin            = $SigBin
            ExeName              = 'e2eSig_SignedManifest_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 116
            SkipSelfUpdate       = $true
            ExtraArgs            = @('--strict-verification')
            ExpectLogContains    = @('Ignoring remote signatureVerificationMode override')
        },
        @{
            # Unsigned manifest (no NV_MANIFEST_PUBLIC_KEY / .minisig involved, served over
            # $MainBin's plain HTTP loopback) attempts to weaken all four signature-policy
            # fields. The update still succeeds (local default WhenPresent already accepts
            # the unsigned test payload) but every override must be logged as rejected,
            # proving an unsigned manifest cannot disable verification.
            Name              = 'UnsignedOverrideRejected'
            SourceBin         = $MainBin
            ExeName           = 'e2e_UnsignedOverrideRejected_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            ExpectLogContains = @(
                'Ignoring remote signatureVerificationMode override',
                'Ignoring remote signaturePolicy override',
                'Ignoring remote signatureStrategy override',
                'Ignoring remote signatureConfig (certificate pin) override'
            )
        },

        # ── Dynamic server-side signing (minisign-net) scenarios ─────────────
        # Reuse $SigBin (same compiled NV_MANIFEST_PUBLIC_KEY); the server signs
        # the manifest at request time via MinisignManifestSigner.
        # These scenarios are skipped when -MinisignSecKey / -MinisignPassword are absent.

        @{
            Name           = 'DynamicSignedManifest'
            SourceBin      = $SigBin
            ExeName        = 'e2eSigDyn_DynamicSignedManifest_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
            SkipWhen       = (-not $MinisignSecKey -or -not $MinisignPassword)
        },
        @{
            # Server returns a tampered manifest body but signs the canonical body,
            # so the client's Ed25519 verification fails → NV_E_MANIFEST_SIGNATURE_INVALID (118).
            Name           = 'DynamicTamperedManifest'
            SourceBin      = $SigBin
            ExeName        = 'e2eSigDyn_DynamicTamperedManifest_Updater.exe'
            LocalVersion   = '0.0.1'
            ExpectedExit   = 118
            SkipSelfUpdate = $true
            SkipWhen       = (-not $MinisignSecKey -or -not $MinisignPassword)
        },

        # ── Version parsing / 4-segment revision scenarios ───────────────────
        # Reuse HappyZip (serves 2.0.0) by varying --force-local-version only.

        @{
            # Corrupt local version string must fall back to "outdated" (203)
            # rather than hard-failing with NV_E_PRODUCT_DETECTION (105).
            Name           = 'CorruptLocalVersion'
            SourceBin      = $MainBin
            ExeName        = 'e2e_HappyZip_Updater.exe'
            LocalVersion   = 'not.a.version'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
        },
        @{
            # Local 4-segment "2.0.0.5" > server "2.0.0" (revision 0) => up-to-date.
            Name           = 'LocalRevisionUpToDate'
            SourceBin      = $MainBin
            ExeName        = 'e2e_HappyZip_Updater.exe'
            LocalVersion   = '2.0.0.5'
            ExpectedExit   = 202
            SkipSelfUpdate = $true
        },
        @{
            # Local "2.0.0.0" equals server "2.0.0" (absent revision == 0) => up-to-date.
            Name           = 'LocalRevisionEqual'
            SourceBin      = $MainBin
            ExeName        = 'e2e_HappyZip_Updater.exe'
            LocalVersion   = '2.0.0.0'
            ExpectedExit   = 202
            SkipSelfUpdate = $true
        },
        @{
            # Server advertises 4-segment "2.0.0.1"; local "2.0.0" (revision 0) is older => outdated.
            Name           = 'ServerRevisionOutdated'
            SourceBin      = $MainBin
            ExeName        = 'e2e_FourSegment_Updater.exe'
            LocalVersion   = '2.0.0'
            ExpectedExit   = 203
            SkipSelfUpdate = $true
        },

        # ── Detection-config corruption scenarios (no --force-local-version) ─

        @{
            # Registry value present but unparseable => treated as outdated (203).
            Name            = 'CorruptRegistryVersion'
            SourceBin       = $MainBin
            ExeName         = 'e2e_CorruptRegistry_Updater.exe'
            ExpectedExit    = 203
            SkipSelfUpdate  = $true
            UseLocalVersion = $false
            PreScenario     = {
                Write-Host "  Seeding HKCU:\Software\Nefarius\ViciusE2E with corrupt version..."
                $null = New-Item -Path 'HKCU:\Software\Nefarius\ViciusE2E' -Force
                Set-ItemProperty -Path 'HKCU:\Software\Nefarius\ViciusE2E' `
                    -Name 'Version' -Value 'not_a_version' -Type String
            }
            PostScenario    = {
                Write-Host "  Cleaning up HKCU:\Software\Nefarius\ViciusE2E..."
                Remove-Item -Path 'HKCU:\Software\Nefarius\ViciusE2E' -Recurse -Force `
                    -ErrorAction SilentlyContinue
            }
        },
        @{
            # Non-PE file has no version resource; GetWin32ResourceFileVersion returns
            # std::unexpected, which the caller maps to outdated => 203.
            Name            = 'CorruptFileVersion'
            SourceBin       = $MainBin
            ExeName         = 'e2e_CorruptFileVersion_Updater.exe'
            ExpectedExit    = 203
            SkipSelfUpdate  = $true
            UseLocalVersion = $false
        },
        @{
            # Negative control: registry key absent entirely => NV_E_PRODUCT_DETECTION (105).
            # Confirms missing-key stays a hard error, not a graceful outdated fallback.
            Name            = 'MissingRegistryKey'
            SourceBin       = $MainBin
            ExeName         = 'e2e_MissingRegistry_Updater.exe'
            ExpectedExit    = 105
            SkipSelfUpdate  = $true
            UseLocalVersion = $false
        },

        # ── Network-resilience scenarios ─────────────────────────────────────

        @{
            # Primary manifest URL has no matching endpoint (404).
            # Sidecar provides a fallback URL pointing to the working HappyZip endpoint.
            # The updater must detect the HTTP error and retry the fallback => 203.
            Name              = 'ManifestFallback'
            SourceBin         = $MainBin
            ExeName           = 'e2e_ManifestFallback_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            Sidecar           = @{
                Name    = 'e2e_ManifestFallback_Updater.json'
                Content = '{"instance":{"fallbackServerUrlTemplates":["http://localhost:5200/api/e2e/HappyZip/updates.json"]}}'
            }
            ExpectLogContains = @('attempting fallback')
        },
        @{
            # Primary manifest URL returns text/html 200 (captive-portal / block-page response).
            # Sidecar provides a fallback URL. The updater must detect the non-JSON body
            # and try the fallback URL => 203.
            Name              = 'BlockPageFallback'
            SourceBin         = $MainBin
            ExeName           = 'e2e_BlockPage_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            Sidecar           = @{
                Name    = 'e2e_BlockPage_Updater.json'
                Content = '{"instance":{"fallbackServerUrlTemplates":["http://localhost:5200/api/e2e/HappyZip/updates.json"]}}'
            }
            ExpectLogContains = @('Non-JSON response received, attempting fallback')
        },
        @{
            # Manifest advertises a broken primary download URL (404) plus a working mirror.
            # The updater must exhaust the primary, switch to the mirror, and complete => 203.
            Name              = 'DownloadMirrorFailover'
            SourceBin         = $MainBin
            ExeName           = 'e2e_MirrorFailover_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            ExpectLogContains = @('Switching to mirror URL')
        },
        @{
            # A configured DNS pin does not make a non-loopback HTTP hostname eligible.
            Name                 = 'PinnedHostHttpRejected'
            SourceBin            = $MainBin
            ExeName              = 'e2e_PinnedHostResolve_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 104
            SkipSelfUpdate       = $true
            TimeoutMs            = 15000
            Sidecar              = @{
                Name    = 'e2e_PinnedHostResolve_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhostpinned:5200/api/e2e/HappyZip/updates.json","network":{"pinnedHosts":[{"host":"localhostpinned","port":5200,"address":"127.0.0.1"}]}}}'
            }
            ExpectLogContains    = @('pinnedHosts=1', 'Failed to get server response')
            ExpectLogNotContains = @('Requesting update info', 'retrying with DoH/pinned-IP recovery')
        },
        @{
            # Loading a pins list must not interfere with a permitted literal-loopback request.
            # The loopback transport deliberately does not exercise DNS pin resolution.
            Name              = 'LoopbackWithPinnedHostConfigured'
            SourceBin         = $MainBin
            ExeName           = 'e2e_LoopbackWithPin_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            Sidecar           = @{
                Name    = 'e2e_LoopbackWithPin_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://127.0.0.1:5200/api/e2e/HappyZip/updates.json","network":{"pinnedHosts":[{"host":"localhost","port":5200,"address":"127.0.0.1"}]}}}'
            }
            ExpectLogContains = @('pinnedHosts=1', 'Requesting update info from http://127.0.0.1:5200/')
        },
        @{
            # Sidecar sets network.proxyMode = "None" (direct connection, disables any inherited proxy).
            # The update must still succeed against the local test server => 203.
            Name              = 'DirectNoProxy'
            SourceBin         = $MainBin
            ExeName           = 'e2e_NoProxy_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            Sidecar           = @{
                Name    = 'e2e_NoProxy_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/HappyZip/updates.json","network":{"proxyMode":"None"}}}'
            }
            ExpectLogContains = @('Network config loaded:')
        },

        # ── Download/URL boundary hardening scenarios ────────────────────────

        @{
            # The loopback HTTP transport cannot follow the artifact's plain-HTTP 302 target.
            Name              = 'RedirectDowngradeRejected'
            SourceBin         = $MainBin
            ExeName           = 'e2e_RedirectDowngrade_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 107  # NV_E_DOWNLOAD_FAILED
            SkipSelfUpdate    = $true
            Sidecar           = @{
                Name    = 'e2e_RedirectDowngrade_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/RedirectDowngrade/updates.json"}}'
            }
        },
        @{
            # Server sends a quoted, path-traversal Content-Disposition filename
            # ("..\..\evil.exe"). The sanitizer must reject it outright (log warning),
            # keep the original temp file name, and the update must still complete.
            Name              = 'MaliciousContentDispositionRejected'
            SourceBin         = $MainBin
            ExeName           = 'e2e_MaliciousCD_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            Sidecar           = @{
                Name    = 'e2e_MaliciousCD_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/MaliciousContentDisposition/updates.json"}}'
            }
            ExpectLogContains = @('Rejecting Content-Disposition filename')
            # The artifact URL has no extension, so the download must stay a .tmp name.
            ExpectLogMatches  = @('tempFile = .+\.tmp')
        },

        # ── MSI payload launch ───────────────────────────────────────────────
        # The artifact route sends no Content-Disposition. The updater names the temp
        # file from the URL and must prove the bytes are a Windows Installer package
        # before it will run msiexec.

        @{
            Name                 = 'MsiPayloadRejectedHtml'
            SourceBin            = $MainBin
            ExeName              = 'e2e_MsiHtmlRejected_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 109  # NV_E_SETUP_FAILED
            SkipSelfUpdate       = $true
            ExpectLogContains    = @('Silent update: setup failed: Refusing non-MSI payload: MsiVerifyPackage returned')
            ExpectLogMatches     = @('tempFile = .+\.msi')
        },
        @{
            Name                 = 'MsiPayloadRejectedCompound'
            SourceBin            = $MainBin
            ExeName              = 'e2e_MsiStubRejected_Updater.exe'
            LocalVersion         = '0.0.1'
            ExpectedExit         = 109  # NV_E_SETUP_FAILED
            SkipSelfUpdate       = $true
            ExpectLogContains    = @('Silent update: setup failed: Refusing non-MSI payload: MsiVerifyPackage returned')
            ExpectLogMatches     = @('tempFile = .+\.msi')
        },
        @{
            Name              = 'MsiPayloadLaunch'
            SourceBin         = $MainBin
            ExeName           = 'e2e_MsiPayload_Updater.exe'
            LocalVersion      = '0.0.1'
            ExpectedExit      = 203
            SkipSelfUpdate    = $true
            TimeoutMs         = 120000
            ExpectLogContains = @('Silent update: setup finished successfully; exitCode=0')
            ExpectLogMatches  = @('tempFile = .+\.msi')
            PostScenario      = {
                $proc = Start-Process -FilePath "$env:SystemRoot\System32\msiexec.exe" `
                    -ArgumentList @('/x', '{7E2A9C4B-1D55-4E8F-9A31-6C0B5F2E8D17}', '/qn', '/norestart') `
                    -PassThru
                Wait-ScenarioProcess $proc 'E2E MSI uninstall' 120000
                # 1605 = ERROR_UNKNOWN_PRODUCT, which is fine when launch never installed it.
                if ($proc.ExitCode -ne 0 -and $proc.ExitCode -ne 1605) {
                    throw "Failed to remove the E2E MSI (msiexec /x exit $($proc.ExitCode))"
                }
                Remove-Item -Path 'HKCU:\Software\ViciusE2E' -Recurse -Force -ErrorAction SilentlyContinue
            }
        }
    )

    foreach ($s in $scenarios) {
        if ($s.ContainsKey('SkipWhen') -and $s.SkipWhen) {
            Write-Host "  SKIP  $($s.Name) (prerequisites not available)"
            $results.Add(@{ Name = $s.Name; Passed = $true; Expected = $s.ExpectedExit; Got = $null; LogFailures = @(); Skipped = $true })
            continue
        }

        $invokeParams = @{
            Name            = $s.Name
            SourceBin       = $s.SourceBin
            ExeName         = $s.ExeName
            LocalVersion    = $s.ContainsKey('LocalVersion')    ? $s.LocalVersion                    : ''
            ExpectedExit    = $s.ExpectedExit
            SkipSelfUpdate  = $s.ContainsKey('SkipSelfUpdate')  ? [bool]$s.SkipSelfUpdate             : $true
            NeedsInstall    = $s.ContainsKey('NeedsInstall')    ? [bool]$s.NeedsInstall               : $false
            UseLocalVersion = $s.ContainsKey('UseLocalVersion') ? [bool]$s.UseLocalVersion            : $true
            Sidecar              = $s.ContainsKey('Sidecar')              ? $s.Sidecar              : $null
            PreScenario          = $s.ContainsKey('PreScenario')          ? $s.PreScenario          : $null
            PostScenario         = $s.ContainsKey('PostScenario')         ? $s.PostScenario         : $null
            ExpectLogContains    = $s.ContainsKey('ExpectLogContains')    ? $s.ExpectLogContains    : @()
            ExpectLogNotContains = $s.ContainsKey('ExpectLogNotContains') ? $s.ExpectLogNotContains : @()
            ExpectLogMatches     = $s.ContainsKey('ExpectLogMatches')     ? $s.ExpectLogMatches     : @()
            ExtraArgs            = $s.ContainsKey('ExtraArgs')            ? $s.ExtraArgs            : @()
            TimeoutMs            = $s.ContainsKey('TimeoutMs')            ? $s.TimeoutMs            : 60000
        }

        $results.Add((Invoke-Scenario @invokeParams))
    }

    # Concurrency regression: second launch of the same executable must exit with
    # NV_S_INSTANCE_ALREADY_RUNNING (210) after signaling the owner.
    $results.Add((Invoke-DuplicateInstanceScenario -SourceBin $MainBin))
    $results.Add((Invoke-SameNameIsolationScenario -SourceBin $MainBin))
    foreach ($mode in 'SilentUpdate', 'Background', 'Interactive', 'TerminateHandle') {
        $results.Add((Invoke-TempCopyHandoffScenario -SourceBin $MainBin -Mode $mode))
    }

    $notNeededTemp = Join-Path $env:TEMP "vicius-e2e-no-handoff-$(New-Guid)"
    $notNeededStateId = "e2e-tempcopy-not-needed-$(New-Guid)"
    New-Item -ItemType Directory -Path $notNeededTemp | Out-Null
    $previousTemp = $env:TEMP
    $previousTmp = $env:TMP
    try {
        $env:TEMP = $notNeededTemp
        $env:TMP = $notNeededTemp
        $results.Add((Invoke-Scenario -Name 'TempCopyNotNeeded' `
            -SourceBin $MainBin -ExeName 'e2e_TempCopyNotNeeded_Updater.exe' `
            -LocalVersion '2.0.0' -ExpectedExit 202 -SkipSelfUpdate $true `
            -Sidecar @{
                Name    = 'e2e_TempCopyNotNeeded_Updater.json'
                Content = '{"instance":{"serverUrlTemplate":"http://localhost:5200/api/e2e/UpToDate/updates.json","authority":"Local","stateId":"' + $notNeededStateId + '"},"shared":{"runAsTemporaryCopy":true}}'
            } `
            -PostScenario {
                if (Get-ChildItem -LiteralPath $notNeededTemp -Directory -Filter 'Vicius-updater-*') {
                    throw "Temporary updater directory was created under $notNeededTemp"
                }
            } `
            -ExpectLogContains @('Installed software is up-to-date') `
            -ExpectLogNotContains @('Waiting up to', 'Temporary copy')))
    } finally {
        $env:TEMP = $previousTemp
        $env:TMP = $previousTmp
        try {
            Remove-E2EIsolatedState (Get-ViciusStateIdentityHash -StateId $notNeededStateId)
        } finally {
            Remove-Item -LiteralPath $notNeededTemp -Recurse -Force -ErrorAction SilentlyContinue
        }
    }

    $results.Add((Invoke-Scenario -Name 'TempCopyDirectLaunchRejected' `
        -SourceBin $MainBin -ExeName 'e2e_TempCopyDirect_Updater.exe' `
        -LocalVersion '0.0.1' -ExpectedExit 123 -SkipSelfUpdate $true `
        -ExtraArgs @('--temporary') `
        -ExpectLogContains @('Temporary copy is missing --temporary-ready-event') `
        -ExpectLogNotContains @('Requesting update info')))

    # ── Win32 process-launch argument round trip ─────────────────────────────
    # The manifest's launchArguments for ProcessArgsRoundTrip is a raw command-line
    # fragment with a quoted space, an embedded escaped quote, and a trailing escaped
    # backslash (see E2EProcessArgsRoundTripEndpoint). ExecuteSetup appends it verbatim
    # after the quoted setup.exe path and launches it via a writable CreateProcessW
    # command-line buffer with an explicit lpApplicationName. The setup stub echoes its
    # received argv (post CreateProcess-splitting) to E2E_ARGS_LOG_FILE, which the
    # updater process propagates to it by simple environment inheritance. Regression
    # coverage for the const_cast<LPSTR> removal / quoting changes in
    # src/InstanceConfig.Setup.cpp: a broken writable buffer or bad quoting would
    # corrupt or drop these tokens even though the exit code alone would still be 0/203.
    $processArgsLogFile = Join-Path $LogDir 'ProcessArgsRoundTrip.args.log'
    Remove-Item -Path $processArgsLogFile -ErrorAction SilentlyContinue

    $processArgsResult = Invoke-Scenario -Name 'ProcessArgsRoundTrip' `
        -SourceBin $MainBin -ExeName 'e2e_ProcessArgsRoundTrip_Updater.exe' `
        -LocalVersion '0.0.1' -ExpectedExit 203 -SkipSelfUpdate $true `
        -ExtraEnv @{ E2E_ARGS_LOG_FILE = $processArgsLogFile }

    $expectedArgs = @('arg with spaces', 'quote"inside', 'trailingback\')
    $actualArgs   = @(if (Test-Path $processArgsLogFile) { Get-Content $processArgsLogFile })
    if ($expectedArgs.Count -ne $actualArgs.Count -or
        @(Compare-Object $expectedArgs $actualArgs -SyncWindow 0 -CaseSensitive).Count -ne 0) {
        $processArgsResult.Passed = $false
        $processArgsResult.LogFailures += "argv round-trip mismatch: expected [$($expectedArgs -join '|')], got [$($actualArgs -join '|')]"
        Write-Host "  FAIL  ProcessArgsRoundTrip argv mismatch: expected [$($expectedArgs -join '|')], got [$($actualArgs -join '|')]"
    }
    $results.Add($processArgsResult)

    $results.Add((Invoke-RegistrationScenario -SourceBin $MainBin -MachineWide $false))
    $elevated = Test-E2EProcessElevated
    if ($elevated) {
        $results.Add((Invoke-RegistrationScenario -SourceBin $MainBin -MachineWide $true))
        $results.Add((Invoke-MachineWideUnprotectedPathScenario -SourceBin $MainBin))
        Write-Host '  SKIP  MachineWideUnelevated (process is elevated)'
        $results.Add(@{ Name = 'MachineWideUnelevated'; Passed = $true; Expected = 124; Got = $null; LogFailures = @(); Skipped = $true })
    } else {
        Write-Host '  SKIP  MachineWideRegistration (process is not elevated)'
        $results.Add(@{ Name = 'MachineWideRegistration'; Passed = $true; Expected = 200; Got = $null; LogFailures = @(); Skipped = $true })
        Write-Host '  SKIP  MachineWideUnprotectedPath (process is not elevated)'
        $results.Add(@{ Name = 'MachineWideUnprotectedPath'; Passed = $true; Expected = 125; Got = $null; LogFailures = @(); Skipped = $true })
        $results.Add((Invoke-MachineWideUnelevatedScenario -SourceBin $MainBin))
    }

} finally {
    Stop-E2EServer $serverJob
}

# ---------------------------------------------------------------------------
# Summary
# ---------------------------------------------------------------------------

Write-Header 'E2E Test Summary'

$passed  = 0
$failed  = 0
$skipped = 0
foreach ($r in $results) {
    if ($r.ContainsKey('Skipped') -and $r.Skipped) {
        Write-Host "  -  $($r.Name) (skipped)"
        $skipped++
        continue
    }
    $icon   = if ($r.Passed) { '✔' } else { '✘' }
    $detail = if ($r.Passed) { '' } else { " (got $($r.Got), expected $($r.Expected))" }
    if (-not $r.Passed -and $r.LogFailures.Count -gt 0) {
        $detail += " [$($r.LogFailures -join '; ')]"
    }
    Write-Host "  $icon  $($r.Name)$detail"
    if ($r.Passed) { $passed++ } else { $failed++ }
}

Write-Host ''
Write-Host "  Passed: $passed   Failed: $failed   Skipped: $skipped"
Write-Host ''

if ($failed -gt 0) {
    Write-Error "E2E suite FAILED: $failed scenario(s) did not meet their assertions."
    exit 1
}

Write-Host 'All E2E scenarios passed.'
exit 0
