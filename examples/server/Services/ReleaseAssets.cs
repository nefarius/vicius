namespace Nefarius.Vicius.Example.Server.Services;

internal static class ReleaseAssets
{
    public static bool IsInstaller(Octokit.ReleaseAsset asset) =>
        Path.GetExtension(asset.Name).ToLowerInvariant() is ".msi" or ".exe" or ".zip";
}
