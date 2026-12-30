using System.Security.Cryptography;

using Nefarius.Vicius.Example.Server.Services;

namespace Nefarius.Vicius.Example.Server.Endpoints.E2E;

/// <summary>
///     Shared helpers for all E2E test endpoints.
/// </summary>
internal static class E2EGuard
{
    /// <summary>Returns <c>true</c> when <c>VICIUS_E2E=1</c> is set in the environment.</summary>
    public static bool IsEnabled =>
        string.Equals(Environment.GetEnvironmentVariable("VICIUS_E2E"), "1",
            StringComparison.Ordinal);

    /// <summary>Returns the value of the <c>E2E_ARTIFACTS_DIR</c> environment variable.</summary>
    public static string ArtifactsDir =>
        Environment.GetEnvironmentVariable("E2E_ARTIFACTS_DIR") ?? string.Empty;

    /// <summary>Computes the lowercase hex SHA-256 digest of a file.</summary>
    /// <exception cref="FileNotFoundException">Thrown when <paramref name="filePath"/> does not exist.</exception>
    public static async Task<string> ComputeSha256Async(string filePath, CancellationToken ct)
    {
        await using FileStream fs = RawResponse.OpenRead(filePath);
        byte[] hash = await SHA256.HashDataAsync(fs, ct);
        return Convert.ToHexString(hash).ToLowerInvariant();
    }

    /// <summary>Resolves existing regular fixtures inside the configured, test-owned directory.</summary>
    public static string? FindArtifact(string artifactsDir, params string[] segments)
    {
        if (string.IsNullOrWhiteSpace(artifactsDir) || segments.Length == 0 ||
            segments.Any(segment => string.IsNullOrEmpty(segment) ||
                segment.EndsWith('.') || segment.EndsWith(' ') ||
                segment.IndexOfAny(['/', '\\', ':', '\0']) >= 0 ||
                segment.IndexOfAny(Path.GetInvalidFileNameChars()) >= 0))
            return null;

        try
        {
            string root = Path.TrimEndingDirectorySeparator(Path.GetFullPath(artifactsDir));
            string path = root;
            if ((File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                return null;

            foreach (string segment in segments)
            {
                path = Path.GetFullPath(Path.Combine(path, segment));
                string relative = Path.GetRelativePath(root, path);
                if (Path.IsPathRooted(relative) || relative == ".." ||
                    relative.StartsWith($"..{Path.DirectorySeparatorChar}", StringComparison.Ordinal) ||
                    (File.GetAttributes(path) & FileAttributes.ReparsePoint) != 0)
                    return null;
            }

            return File.Exists(path) ? path : null;
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException or ArgumentException)
        {
            return null;
        }
    }

    /// <summary>Uses the configured E2E origin, or the request origin only if it is loopback.</summary>
    public static string BaseUrl(HttpContext ctx)
    {
        if (Environment.GetEnvironmentVariable("E2E_BASE_URL") is { Length: > 0 } configured)
        {
            return ParseOrigin(configured)?.GetLeftPart(UriPartial.Authority)
                ?? throw new InvalidOperationException("E2E_BASE_URL must be an absolute HTTP(S) origin.");
        }

        Uri? origin = ParseOrigin($"{ctx.Request.Scheme}://{ctx.Request.Host}");
        if (origin is not { IsLoopback: true })
            throw new BadHttpRequestException("E2E fixtures require a loopback host or a configured E2E_BASE_URL.");

        return origin.GetLeftPart(UriPartial.Authority);
    }

    private static Uri? ParseOrigin(string value) =>
        !value.Contains('\\') && Uri.TryCreate(value, UriKind.Absolute, out Uri? uri) &&
        uri.Scheme is ("http" or "https") && uri.Host.Length > 0 && uri.UserInfo.Length == 0 &&
        uri.AbsolutePath == "/" && uri.Query.Length == 0 && uri.Fragment.Length == 0
            ? uri
            : null;
}
