<#
.SYNOPSIS
    Resolves the pinned UPX release, then optionally packs a binary with it.

.PARAMETER Pack
    When specified, perform the pack/copy step after resolving UPX.

.PARAMETER InputFile
    Source binary to compress (required with -Pack).

.PARAMETER OutputFile
    Destination path for the compressed/copied binary (required with -Pack).

.PARAMETER Platform
    MSBuild platform string (e.g. x64, x86, ARM64). ARM64 and CFG-protected
    binaries are copied verbatim to preserve the output layout and mitigations.

.PARAMETER PrintVersion
    Prints the pinned version for CI cache key generation without downloading it.
#>
[CmdletBinding()]
param(
    [switch]  $Pack,
    [string]  $InputFile,
    [string]  $OutputFile,
    [string]  $Platform = '',
    [switch]  $PrintVersion
)

Set-StrictMode -Version Latest
$ErrorActionPreference = 'Stop'

$version = '5.3.1'
# https://github.com/upx/upx/releases/tag/v5.3.1 (win64 ZIP and its upx.exe)
$archiveSha256 = '9ff51d1646153b33e8c595b02a4f042fe76be6e7f0abcb752918373ac1f9af04'
$exeSha256 = 'ec61b675940c2dae13d1fbff06dfce064f189ec046eb80a2319812f0a13956cb'
if ($PrintVersion) { $version; return }

function Test-PeControlFlowGuard([string] $Path) {
    # BinaryReader yields scalars consistently, including in Windows PowerShell 5.1.
    $stream = [System.IO.File]::OpenRead($Path)
    try {
        $reader = [System.IO.BinaryReader]::new($stream)
        if ($reader.ReadUInt16() -ne 0x5A4D) { throw "Missing MZ signature: $Path" }
        $stream.Position = 0x3C
        $stream.Position = $reader.ReadUInt32()
        if ($reader.ReadUInt32() -ne 0x00004550) { throw "Missing PE signature: $Path" }
        $stream.Position += 20 # IMAGE_FILE_HEADER
        $magic = $reader.ReadUInt16()
        if ($magic -notin 0x10B, 0x20B) { throw "Invalid PE optional header: $Path" }
        $stream.Position += 0x46 - 2 # DllCharacteristics in both PE32 and PE32+
        return ($reader.ReadUInt16() -band 0x4000) -ne 0
    } finally { $stream.Dispose() }
}

if ($Pack) {
    if (-not $InputFile -or -not $OutputFile) {
        throw '[ensure-upx] -InputFile and -OutputFile are required when -Pack is specified.'
    }
    $InputFile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($InputFile)
    $OutputFile = $ExecutionContext.SessionState.Path.GetUnresolvedProviderPathFromPSPath($OutputFile)
    if ($InputFile -eq $OutputFile) { throw '[ensure-upx] Input and output must be different files.' }

    # UPX 5.3.1 rejects GUARD_CF unless --force disables the mitigation. Keep
    # the expected output (release alias or embedded DLL) without weakening CFG.
    if ($Platform -eq 'ARM64' -or (Test-PeControlFlowGuard $InputFile)) {
        Write-Host "[ensure-upx] ARM64 or CFG-protected binary: copying $InputFile -> $OutputFile verbatim."
        Copy-Item -LiteralPath $InputFile -Destination $OutputFile -Force
        return
    }
}

$cacheDir = Join-Path $PSScriptRoot '.upx'
$upxPath = Join-Path $cacheDir 'upx.exe'
if (Test-Path -LiteralPath $upxPath) {
    if ((Get-FileHash -LiteralPath $upxPath -Algorithm SHA256).Hash -ne $exeSha256) {
        throw "[ensure-upx] Cached UPX does not match v$version. Remove '$upxPath' and retry."
    }
} else {
    $asset = "upx-$version-win64"
    $uri = "https://github.com/upx/upx/releases/download/v$version/$asset.zip"
    $staging = Join-Path ([System.IO.Path]::GetTempPath()) ([System.IO.Path]::GetRandomFileName())
    New-Item -ItemType Directory -Path $staging | Out-Null
    try {
        $zipPath = Join-Path $staging "$asset.zip"
        Invoke-WebRequest -Uri $uri -OutFile $zipPath -UseBasicParsing -TimeoutSec 120
        if ((Get-FileHash -LiteralPath $zipPath -Algorithm SHA256).Hash -ne $archiveSha256) {
            throw "[ensure-upx] UPX v$version archive SHA-256 mismatch."
        }
        Expand-Archive -LiteralPath $zipPath -DestinationPath $staging
        $extracted = Join-Path (Join-Path $staging $asset) 'upx.exe'
        if ((Get-FileHash -LiteralPath $extracted -Algorithm SHA256).Hash -ne $exeSha256) {
            throw "[ensure-upx] UPX v$version executable SHA-256 mismatch."
        }
        New-Item -ItemType Directory -Path $cacheDir -Force | Out-Null
        Move-Item -LiteralPath $extracted -Destination $upxPath -Force
    } finally {
        Remove-Item -LiteralPath $staging -Recurse -Force
    }
}

Write-Host "[ensure-upx] Using pinned UPX v$version`: $upxPath"
if (-not $Pack) { return }

if (Test-Path -LiteralPath $OutputFile) { Remove-Item -LiteralPath $OutputFile -Force }
& $upxPath -9 -o $OutputFile $InputFile
if ($LASTEXITCODE -ne 0) { throw "[ensure-upx] UPX failed with exit code $LASTEXITCODE." }
& $upxPath -t $OutputFile
if ($LASTEXITCODE -ne 0) { throw "[ensure-upx] UPX integrity test failed with exit code $LASTEXITCODE." }
