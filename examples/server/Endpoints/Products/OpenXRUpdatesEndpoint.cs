using System.Diagnostics.CodeAnalysis;
using System.Text.Json;
using System.Text.RegularExpressions;

using FastEndpoints;

using Microsoft.Extensions.Caching.Memory;

using Nefarius.Vicius.Abstractions.Models;
using Nefarius.Vicius.Example.Server.Services;

using Octokit;

namespace Nefarius.Vicius.Example.Server.Endpoints.Products;

/// <summary>
///     Crafts update configuration for
///     <a href="https://github.com/fredemmott/OpenXR-API-Layers-GUI">OpenXR API Layers GUI</a>.
/// </summary>
[SuppressMessage("ReSharper", "InconsistentNaming")]
internal sealed partial class OpenXRUpdatesEndpoint(
    IGitHubApiService githubApiService,
    IMemoryCache cache,
    ILogger<OpenXRUpdatesEndpoint> logger) : EndpointWithoutRequest
{
    /// <summary>
    ///     Strips leading characters and zeroes from tag name to conform to SemVer conversion.
    /// </summary>
    [GeneratedRegex(@"^v|(?<=\D)0+(?=\d)")]
    private static partial Regex TagStripRegex();

    public override void Configure()
    {
        Get("api/fredemmott/OpenXR-API-Layers-GUI/updates.json");
        AllowAnonymous();
        Options(x => x.WithTags("Production"));
    }

    public override async Task HandleAsync(CancellationToken ct)
    {
        byte[]? snapshot = await ManifestSnapshotCache.GetOrCreateAsync(
            cache, "OpenXRUpdates", TimeSpan.FromHours(1), TryBuildSnapshotAsync, ct);
        if (snapshot is null)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        await HttpContext.Response.WriteBytesAsync(snapshot, "application/json", ct);
    }

    private async Task<byte[]?> TryBuildSnapshotAsync()
    {
        IEnumerable<Release>? releases = await githubApiService.GetAllReleases("fredemmott", "OpenXR-API-Layers-GUI");
        if (releases is null)
            return null;

        UpdateResponse response = new()
        {
            Shared = new SharedConfig
            {
                ProductName = "OpenXR API Layers GUI",
                WindowTitle = "OpenXR API Layers GUI Update",
                RunAsTemporaryCopy = true
            },
            Releases = releases
                .Select(release =>
                {
                    ReleaseAsset? asset = release.Assets.FirstOrDefault(ReleaseAssets.IsInstaller);

                    if (asset is null)
                    {
                        logger.LogWarning("OpenXR release {ReleaseId} has no installer assets, skipping", release.Id);
                        return null;
                    }

                    string strippedTag = TagStripRegex().Replace(release.TagName, string.Empty);

                    if (!System.Version.TryParse(strippedTag, out Version? version))
                    {
                        logger.LogWarning("Failed to parse version from tag {Tag} for OpenXR release {ReleaseId}, skipping",
                            release.TagName, release.Id);
                        return null;
                    }

                    return new UpdateRelease
                    {
                        Name = release.Name,
                        Version = version,
                        Summary = ReleaseSummaryFormatter.Format(release.Body),
                        PublishedAt = release.CreatedAt,
                        DownloadUrl = asset.BrowserDownloadUrl,
                        // NOTE: this is the default value on the client, it's set here for demonstration purposes
                        ZipExtractDefaultFileDisposition = ZipExtractFileDisposition.CreateOrReplace
                    };
                })
                .Where(y => y != null)
                .Cast<UpdateRelease>()
                .ToList()
        };

        return JsonSerializer.SerializeToUtf8Bytes(response, ManifestJson.SerializerOptions);
    }
}