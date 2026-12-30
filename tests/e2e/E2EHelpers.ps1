function ConvertTo-E2ECommandLine([string[]] $ArgumentList) {
    # Start-Process joins its argument array with spaces without quoting.
    # Quote each token using the Windows CRT rules, including trailing slashes
    # and empty values, then pass the resulting command line as a single string.
    ($ArgumentList | ForEach-Object {
        '"' + ($_ -creplace '(\\*)"', '$1$1\"' -creplace '(\\+)$', '$1$1') + '"'
    }) -join ' '
}

function Start-E2EChild {
    param(
        [string] $FilePath,
        [string[]] $ArgumentList,
        [hashtable] $Environment = @{},
        [string] $RedirectStandardOutput,
        [string] $RedirectStandardError
    )

    $startParams = @{
        FilePath = $FilePath
        ArgumentList = ConvertTo-E2ECommandLine $ArgumentList
        PassThru = $true
        NoNewWindow = $true
    }
    if ($RedirectStandardOutput) { $startParams.RedirectStandardOutput = $RedirectStandardOutput }
    if ($RedirectStandardError) { $startParams.RedirectStandardError = $RedirectStandardError }

    # Keep compatibility with PowerShell 7.0 (Start-Process -Environment is 7.4+).
    # Restore the parent environment immediately after the child inherits it.
    $previous = @{}
    try {
        foreach ($name in $Environment.Keys) {
            $previous[$name] = [Environment]::GetEnvironmentVariable($name)
            if ($null -eq $Environment[$name]) {
                Remove-Item -LiteralPath "Env:\$name" -ErrorAction SilentlyContinue
            } else {
                [Environment]::SetEnvironmentVariable($name, $Environment[$name])
            }
        }
        Start-Process @startParams
    } finally {
        foreach ($name in $previous.Keys) {
            if ($null -eq $previous[$name]) {
                Remove-Item -LiteralPath "Env:\$name" -ErrorAction SilentlyContinue
            } else {
                [Environment]::SetEnvironmentVariable($name, $previous[$name])
            }
        }
    }
}

function Start-E2EServerProcess {
    param(
        [string] $ServerDir,
        [string] $ArtifactsDir,
        [string] $LogDir,
        [string] $MinisignSecKey,
        [string] $MinisignPassword
    )

    $serverDll = Join-Path $ServerDir 'bin' 'Release' 'net10.0' 'server.dll'
    if (-not (Test-Path -LiteralPath $serverDll -PathType Leaf)) {
        throw "The example server is not built: $serverDll"
    }
    $serverEnvironment = @{
        VICIUS_E2E = '1'
        E2E_ARTIFACTS_DIR = (Resolve-Path -LiteralPath $ArtifactsDir).ProviderPath
        ASPNETCORE_URLS = 'http://localhost:5200'
        ASPNETCORE_ENVIRONMENT = 'Development'
        'Logging__LogLevel__Microsoft.AspNetCore.Hosting.Diagnostics' = 'Information'
        'Serilog__MinimumLevel__Override__Microsoft.AspNetCore.Hosting.Diagnostics' = 'Information'
        E2E_MINISIGN_SECKEY = $null
        E2E_MINISIGN_PASSWORD = $null
    }
    if ($MinisignSecKey -and $MinisignPassword) {
        $serverEnvironment.E2E_MINISIGN_SECKEY = (Resolve-Path -LiteralPath $MinisignSecKey).ProviderPath
        $serverEnvironment.E2E_MINISIGN_PASSWORD = $MinisignPassword
    }
    $stdout = Join-Path $LogDir 'server.stdout.txt'
    $stderr = Join-Path $LogDir 'server.stderr.txt'
    Write-Host 'Starting example server...'
    $job = Start-E2EChild -FilePath 'dotnet' -ArgumentList @($serverDll) -Environment $serverEnvironment `
        -RedirectStandardOutput $stdout -RedirectStandardError $stderr

    $timer = [System.Diagnostics.Stopwatch]::StartNew()
    try {
        $readyUrl = 'http://localhost:5200/api/vicius/master/schema.json'
        while ($timer.ElapsedMilliseconds -lt 60000) {
            if ($job.HasExited) {
                $recent = Get-Content -LiteralPath $stderr -Tail 30 -ErrorAction SilentlyContinue
                throw "Example server exited unexpectedly (exit code $($job.ExitCode)).`nRecent stderr:`n$recent"
            }
            try {
                $response = Invoke-WebRequest -Uri $readyUrl -TimeoutSec 2
                # Require the launched process to have bound the port; a stale server
                # might also respond 200. Serilog may colorize the URL separately.
                $listening = $response.StatusCode -eq 200 -and (
                    Select-String -LiteralPath $stdout -Pattern 'Now listening on:' -SimpleMatch |
                        Where-Object { ($_.Line -replace '\x1b\[[0-9;]*m', '') -match 'Now listening on: http://localhost:5200\s*$' } |
                        Select-Object -First 1
                )
                if ($listening) {
                    Write-Host "  Server is ready (PID $($job.Id))."
                    return $job
                }
            } catch { }
            Start-Sleep -Milliseconds 100
        }
        throw 'Example server did not become ready within 60 seconds.'
    } catch {
        Stop-E2EServer $job
        throw
    }
}

function Stop-E2EServer([System.Diagnostics.Process] $Job) {
    if ($Job -and -not $Job.HasExited) {
        Write-Host 'Stopping example server...'
        $Job.Kill($true)
        if (-not $Job.WaitForExit(5000)) { throw "Example server PID $($Job.Id) did not stop." }
    }
}

function Get-E2ERemainingMs([System.Diagnostics.Stopwatch] $Timer, [int] $TimeoutMs, [string] $Description) {
    $remaining = $TimeoutMs - $Timer.ElapsedMilliseconds
    if ($remaining -le 0) { throw "$Description exceeded the ${TimeoutMs}ms scenario deadline." }
    return [int]$remaining
}

function Get-LongWindowsPath([string] $Path) {
    if (-not ([System.Management.Automation.PSTypeName]'ViciusNativePath').Type) {
        Add-Type -TypeDefinition @'
using System.Runtime.InteropServices;
using System.Text;
public static class ViciusNativePath {
    [DllImport("kernel32.dll", CharSet = CharSet.Unicode, SetLastError = true)]
    public static extern uint GetLongPathName(string lpszShortPath, StringBuilder lpszLongPath, uint cchBuffer);
}
'@
    }
    $buffer = [System.Text.StringBuilder]::new(32768)
    $length = [ViciusNativePath]::GetLongPathName($Path, $buffer, [uint32]$buffer.Capacity)
    if ($length -eq 0 -or $length -ge $buffer.Capacity) {
        throw "Could not resolve the Windows path: '$Path'."
    }
    return $buffer.ToString()
}

function Get-ViciusStateIdentityHash {
    param([string] $ExePath, [string] $StateId)

    $typed = if ($StateId) { "id:$StateId" } else {
        $fullPath = [System.IO.Path]::GetFullPath($ExePath)
        $longPath = Get-LongWindowsPath $fullPath
        if ($longPath.Length -le 260) { $fullPath = $longPath }
        'path:' + $fullPath.ToLowerInvariant()
    }
    $sha = [System.Security.Cryptography.SHA256]::Create()
    try {
        ($sha.ComputeHash([System.Text.Encoding]::UTF8.GetBytes($typed)) | ForEach-Object { $_.ToString('x2') }) -join ''
    } finally { $sha.Dispose() }
}

function Get-ViciusIsolatedStateKey([string] $Hash) {
    "HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\Vicius\State\v1\$Hash"
}

function Remove-E2EIsolatedState([string] $Hash) {
    $stateKey = Get-ViciusIsolatedStateKey $Hash
    if (Test-Path -LiteralPath $stateKey) { Remove-Item -LiteralPath $stateKey -Recurse -Force }

    # Manifest rollback state adds a channel hash suffix to the same identity.
    $rollbackRoot = 'HKCU:\SOFTWARE\Nefarius Software Solutions e.U.\Vicius\ManifestVersions\v1'
    if (Test-Path -LiteralPath $rollbackRoot) {
        Get-ChildItem -LiteralPath $rollbackRoot |
            Where-Object { $_.PSChildName -match "^$Hash-[0-9a-f]{64}$" } |
            ForEach-Object { Remove-Item -LiteralPath $_.PSPath -Recurse -Force }
    }
}
