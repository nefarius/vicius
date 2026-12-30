using System.Text.Json;
using FastEndpoints;

using Microsoft.Extensions.Caching.Memory;

using Nefarius.Vicius.Abstractions.Models;
using Nefarius.Vicius.Example.Server.Services;

using Octokit;

namespace Nefarius.Vicius.Example.Server.Endpoints.Products;

/// <summary>
///     Crafts update configuration for <a href="https://github.com/nefarius/HidHide">HidHide</a>.
/// </summary>
internal sealed class HidHideUpdatesEndpoint(IGitHubApiService githubApiService, IMemoryCache cache,
    ILogger<HidHideUpdatesEndpoint> logger) : EndpointWithoutRequest
{
    public override void Configure()
    {
        Get("api/nefarius/HidHide/updates.json");
        AllowAnonymous();
        Options(x => x.WithTags("Production"));
    }

    public override async Task HandleAsync(CancellationToken ct)
    {
        byte[]? snapshot = await ManifestSnapshotCache.GetOrCreateAsync(
            cache, "HidHideUpdates", TimeSpan.FromHours(1), TryBuildSnapshotAsync, ct);
        if (snapshot is null)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        await HttpContext.Response.WriteBytesAsync(snapshot, "application/json", ct);
    }

    private async Task<byte[]?> TryBuildSnapshotAsync()
    {
        Release? release = await githubApiService.GetLatestRelease("nefarius", "HidHide");
        if (release is null)
            return null;

        ReleaseAsset? asset = release.Assets.FirstOrDefault(ReleaseAssets.IsInstaller);

        if (asset is null)
            return null;

        if (!System.Version.TryParse(release.TagName.TrimStart('v', 'V'), out Version? version))
        {
            logger.LogWarning("Skipping HidHide release {ReleaseId} with invalid tag {Tag}", release.Id, release.TagName);
            return null;
        }

        UpdateResponse response = new()
        {
            Instance = new UpdateConfig { HelpUrl = "https://docs.nefarius.at/projects/HidHide/" },
            Shared = new SharedConfig
            {
                ProductName = "HidHide",
                WindowTitle = "HidHide Updater",
                Detection =
                    new RegistryValueConfig
                    {
                        Hive = RegistryHive.HKLM,
                        Key = @"SOFTWARE\Nefarius Software Solutions e.U.\HidHide",
                        Value = "Version"
                    },
                RunAsTemporaryCopy = true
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
                    LaunchArguments = "/exebasicui /qb",
                    ExitCode = new ExitCodeCheck
                    {
                        SuccessCodes = [0, 3010, 1641] // Regular success, reboot required, or restart initiated.
                    }
                }
            }
        };

        return JsonSerializer.SerializeToUtf8Bytes(response, ManifestJson.SerializerOptions);
    }
}