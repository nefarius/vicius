using System.Diagnostics.CodeAnalysis;
using System.Text.Json;

using FastEndpoints;

using Microsoft.Extensions.Caching.Memory;

using Nefarius.Vicius.Abstractions.Models;
using Nefarius.Vicius.Example.Server.Services;

using Octokit;

namespace Nefarius.Vicius.Example.Server.Endpoints.Products;

[SuppressMessage("ReSharper", "InconsistentNaming")]
[SuppressMessage("ReSharper", "ClassNeverInstantiated.Global")]
internal class BthPS3UpdatesEndpointRequest
{
    /// <summary>
    ///     Gets the Operating System CPU architecture the updater is running on.
    ///     Possible values are: <c>x64</c> for Intel/AMD 64-Bit, <c>arm64</c> for ARM 64-Bit or <c>x86</c> for Intel/AMD
    ///     32-Bit.
    ///     Optional for legacy clients that predate this header; defaults to <c>x64</c> when absent.
    /// </summary>
    /// <example>x64</example>
    [FromHeader("X-Vicius-OS-Architecture", isRequired: false)]
    public string OsArchitecture { get; set; } = "x64";

    public string Filename { get; set; } = string.Empty;
}

/// <summary>
///     Crafts update configuration for <a href="https://github.com/nefarius/BthPS3">BthPS3</a>.
///     Serves both <c>updates.json</c> and the optional detached <c>updates.json.minisig</c>
///     sidecar (same serialized bytes) when <see cref="MinisignManifestSigner" /> is configured.
/// </summary>
[SuppressMessage("ReSharper", "InconsistentNaming")]
internal sealed class BthPS3UpdatesEndpoint(
    IGitHubApiService githubApiService,
    MinisignManifestSigner signer,
    IMemoryCache cache,
    ILogger<BthPS3UpdatesEndpoint> logger)
    : Endpoint<BthPS3UpdatesEndpointRequest>
{
    private static readonly TimeSpan CacheDuration = TimeSpan.FromHours(1);

    public override void Configure()
    {
        Get("api/nefarius/BthPS3/{Filename}");
        AllowAnonymous();
        Options(x => x.WithTags("Production"));
    }

    public override async Task HandleAsync(BthPS3UpdatesEndpointRequest req, CancellationToken ct)
    {
        HttpContext.Response.Headers.Append("Vary", "X-Vicius-OS-Architecture");
        bool isManifest = req.Filename == "updates.json";
        bool isMinisig = req.Filename == "updates.json.minisig";

        if (!isManifest && !isMinisig)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        if (isMinisig && !signer.IsConfigured)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        string arch = !HttpContext.Request.Headers.TryGetValue("X-Vicius-OS-Architecture", out var header)
            ? "x64"
            : header.ToString().Trim().ToLowerInvariant();
        if (arch is not ("x64" or "arm64" or "x86"))
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        // One snapshot per architecture (JSON + sidecar) so both routes serve the same
        // bytes, including in Development and across a GitHub cache refresh.
        string cacheKey = $"BthPS3Updates:{arch}";
        CachedManifest? cached = await ManifestSnapshotCache.GetOrCreateAsync(
            cache, cacheKey, CacheDuration, () => TryBuildSnapshotAsync(arch), ct);
        if (cached is null)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        HttpContext.Response.Headers.CacheControl = "public, max-age=3600";

        if (isMinisig)
        {
            if (cached.Minisig is null)
            {
                await Send.NotFoundAsync(ct);
                return;
            }

            await HttpContext.Response.WriteBytesAsync(cached.Minisig, "application/octet-stream", ct);
            return;
        }

        await HttpContext.Response.WriteBytesAsync(cached.Json, "application/json", ct);
    }

    private sealed record CachedManifest(byte[] Json, byte[]? Minisig);

    private async Task<CachedManifest?> TryBuildSnapshotAsync(string arch)
    {
        Release? release = await githubApiService.GetLatestRelease("nefarius", "BthPS3");
        if (release is null)
            return null;

        ReleaseAsset? asset =
            release.Assets.FirstOrDefault(a => ReleaseAssets.IsInstaller(a) &&
                a.Name.Contains(arch, StringComparison.OrdinalIgnoreCase));
        if (asset is null)
            return null;

        if (!SetupReleaseTagParser.TryParse(release.TagName, out System.Version? version))
        {
            logger.LogWarning(
                "Failed to parse version from tag {Tag} for release {Release}, skipping",
                release.TagName,
                release.Name);
            return null;
        }

        byte[] json = JsonSerializer.SerializeToUtf8Bytes(
            BuildResponse(release, asset, version), ManifestJson.SerializerOptions);
        byte[]? minisig = signer.IsConfigured ? signer.SignDetached(json) : null;
        return new CachedManifest(json, minisig);
    }

    private UpdateResponse BuildResponse(Release release, ReleaseAsset asset, System.Version version)
    {
        return new UpdateResponse
        {
            Shared = new SharedConfig
            {
                ProductName = "BthPS3",
                WindowTitle = "BthPS3 Updater",
                AllowUserToDisableUpdates = true,
                Detection =
                    new RegistryValueConfig
                    {
                        Hive = RegistryHive.HKLM,
                        Key = @"SOFTWARE\Nefarius Software Solutions e.U.\Nefarius BthPS3 Bluetooth Drivers",
                        Value = "Version"
                    }
            },
            Releases =
            {
                new UpdateRelease
                {
                    Name = release.Name,
                    PublishedAt = release.CreatedAt,
                    Version = version,
                    Summary = ReleaseSummaryFormatter.Format(release.Body),
                    DownloadUrl = asset.BrowserDownloadUrl,
                    DownloadSize = asset.Size,
                    LaunchArguments = """
                                      FILTERNOTFOUND="1"
                                      """,
                    ExitCode = new ExitCodeCheck
                    {
                        SuccessCodes = [0, 3010] // Regular success or reboot required.
                    }
                }
            }
        };
    }
}
