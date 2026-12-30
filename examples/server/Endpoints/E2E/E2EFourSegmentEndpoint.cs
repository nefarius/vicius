using FastEndpoints;

using Nefarius.Vicius.Abstractions.Models;

namespace Nefarius.Vicius.Example.Server.Endpoints.E2E;

/// <summary>
///     E2E scenario: update available, release version expressed as a 4-segment Win32 version
///     (2.0.0.1). Validates that the client's version normalisation honours the revision segment,
///     so a local version of "2.0.0" (revision 0) is correctly seen as outdated.
///     Expected updater exit code: <c>NV_S_UPDATE_FINISHED = 203</c>.
///     Only active when <c>VICIUS_E2E=1</c>.
/// </summary>
internal sealed class E2EFourSegmentEndpoint : EndpointWithoutRequest
{
    public override void Configure()
    {
        Get("api/e2e/FourSegment/updates.json");
        AllowAnonymous();
        Options(x => x.WithTags("E2E"));
    }

    public override async Task HandleAsync(CancellationToken ct)
    {
        if (!E2EGuard.IsEnabled)
        {
            await Send.NotFoundAsync(ct);
            return;
        }

        string artifactsDir = E2EGuard.ArtifactsDir;
        if (string.IsNullOrEmpty(artifactsDir))
            ThrowError("E2E_ARTIFACTS_DIR is not set", 500);

        string? zipPath = E2EGuard.FindArtifact(artifactsDir, "payload.zip");
        if (zipPath is null)
            ThrowError("E2E fixture 'payload.zip' not found in artifacts directory", 500);

        string checksum = await E2EGuard.ComputeSha256Async(zipPath, ct);
        string baseUrl = E2EGuard.BaseUrl(HttpContext);

        UpdateResponse response = new()
        {
            Shared = new SharedConfig
            {
                ProductName = "E2E Test Product",
                WindowTitle = "E2E FourSegment Updater"
            },
            Releases =
            {
                new UpdateRelease
                {
                    Name = "E2E ZIP Update v2.0.0.1",
                    // 4-segment version: the client must normalise "2.0.0.1" and compare it
                    // against a local "2.0.0" (revision 0), concluding it is outdated.
                    Version = System.Version.Parse("2.0.0.1"),
                    PublishedAt = DateTimeOffset.UtcNow,
                    Summary = string.Empty,
                    DownloadUrl = $"{baseUrl}/api/e2e/artifacts/payload.zip",
                    Checksum = new ChecksumParameters
                    {
                        ChecksumAlg = ChecksumAlgorithm.SHA256,
                        Checksum = checksum
                    }
                }
            }
        };

        await Send.OkAsync(response, ct);
    }
}
