using Minisign;
using Minisign.Models;

namespace Nefarius.Vicius.Example.Server.Services;

/// <summary>
///     Singleton service that can hold two independently loaded minisign private keys:
///     <list type="bullet">
///         <item>
///             Production (<c>MINISIGN_SECKEY</c> / <c>MINISIGN_PASSWORD</c>) — used by release
///             product routes such as BthPS3 and DsHidMini, and by the demo/Updater aliases.
///         </item>
///         <item>
///             E2E (<c>E2E_MINISIGN_SECKEY</c> / <c>E2E_MINISIGN_PASSWORD</c>) — used only by the
///             E2E dynamic-signing endpoint. Never applied to production routes.
///         </item>
///     </list>
///     A pair is ignored unless both values are set. Missing or unloadable credentials disable
///     that scope only.
/// </summary>
internal sealed class MinisignManifestSigner
{
    private readonly ILogger<MinisignManifestSigner> _logger;
    private readonly MinisignPrivateKey? _productionKey;
    private readonly MinisignPrivateKey? _e2eKey;
    private readonly Lock _lock = new();

    public MinisignManifestSigner(ILogger<MinisignManifestSigner> logger)
    {
        _logger = logger;
        _productionKey = TryLoadKey(logger, "MINISIGN_SECKEY", "MINISIGN_PASSWORD", "production");
        _e2eKey = TryLoadKey(logger, "E2E_MINISIGN_SECKEY", "E2E_MINISIGN_PASSWORD", "E2E");
    }

    /// <summary>Returns <c>true</c> when the production private key was successfully loaded.</summary>
    public bool IsConfigured => _productionKey is not null;

    /// <summary>Returns <c>true</c> when the E2E private key was successfully loaded.</summary>
    public bool IsE2EConfigured => _e2eKey is not null;

    /// <summary>
    ///     Signs <paramref name="manifestBytes" /> with the production private key using the prehashed
    ///     ("ED", Ed25519 over BLAKE2b-512) minisign format and returns the raw <c>.minisig</c> sidecar bytes.
    /// </summary>
    /// <exception cref="InvalidOperationException">Thrown when the production signer is not configured.</exception>
    public byte[] SignDetached(byte[] manifestBytes) =>
        SignWith(_productionKey, manifestBytes, "production");

    /// <summary>
    ///     Signs <paramref name="manifestBytes" /> with the E2E private key. Used only by E2E routes.
    /// </summary>
    /// <exception cref="InvalidOperationException">Thrown when the E2E signer is not configured.</exception>
    public byte[] SignE2EDetached(byte[] manifestBytes) =>
        SignWith(_e2eKey, manifestBytes, "E2E");

    private byte[] SignWith(MinisignPrivateKey? key, byte[] manifestBytes, string scope)
    {
        if (key is null)
            throw new InvalidOperationException($"MinisignManifestSigner {scope} key is not configured.");

        // Core.SignHashed requires a real file path; write a temp file, sign it, read the sidecar.
        string directory = CreatePrivateDirectory(Path.GetTempPath());
        string tmpFile = Path.Combine(directory, "manifest.json");
        string sigFile = tmpFile + ".minisig";
        try
        {
            File.WriteAllBytes(tmpFile, manifestBytes);
            lock (_lock)
                SignFile(tmpFile, key);
            return File.ReadAllBytes(sigFile);
        }
        finally
        {
            TryCleanup(() => File.Delete(tmpFile));
            TryCleanup(() => File.Delete(sigFile));
            TryCleanup(() => Directory.Delete(directory));
        }
    }

    internal static void SignFile(string path, MinisignPrivateKey key) =>
        Core.SignHashed(path, key, untrustedComment: "Vicius update manifest signature",
            trustedComment: "Vicius update manifest");

    internal static void GenerateE2EKeyPair(string outDir, string password)
    {
        Directory.CreateDirectory(outDir);
        string directory = CreatePrivateDirectory(outDir);
        try
        {
            Core.GenerateKeyPair(password, writeOutputFiles: true, outputFolder: directory, keyPairFileName: "e2e");
            string key = Path.Combine(directory, "e2e.key");
            if (!OperatingSystem.IsWindows())
                File.SetUnixFileMode(key, UnixFileMode.UserRead | UnixFileMode.UserWrite);

            File.Move(key, Path.Combine(outDir, "e2e.key"), overwrite: true);
            File.Move(Path.Combine(directory, "e2e.pub"), Path.Combine(outDir, "e2e.pub"), overwrite: true);
        }
        finally
        {
            Directory.Delete(directory, recursive: true);
        }
    }

    private static string CreatePrivateDirectory(string parent)
    {
        string path = Path.Combine(parent, $"vicius-signing-{Guid.NewGuid():N}");
        if (OperatingSystem.IsWindows())
            Directory.CreateDirectory(path);
        else
            Directory.CreateDirectory(path, UnixFileMode.UserRead | UnixFileMode.UserWrite | UnixFileMode.UserExecute);
        return path;
    }

    private void TryCleanup(Action cleanup)
    {
        try
        {
            cleanup();
        }
        catch (Exception ex) when (ex is IOException or UnauthorizedAccessException)
        {
            _logger.LogWarning(ex, "Failed to clean up temporary minisign files");
        }
    }

    private static MinisignPrivateKey? TryLoadKey(
        ILogger logger, string keyName, string passwordName, string scope)
    {
        if (!TryReadCredentialPair(keyName, passwordName, out string? secKeyPath, out string? password))
        {
            logger.LogInformation(
                "MinisignManifestSigner: {KeyName}/{PasswordName} not set; {Scope} signing disabled.",
                keyName, passwordName, scope);
            return null;
        }

        if (!File.Exists(secKeyPath))
        {
            logger.LogWarning(
                "MinisignManifestSigner: {Scope} key file '{Path}' not found; {Scope} signing disabled.",
                scope, secKeyPath, scope);
            return null;
        }

        try
        {
            MinisignPrivateKey key = Core.LoadPrivateKeyFromFile(secKeyPath, password);
            logger.LogInformation(
                "MinisignManifestSigner: {Scope} private key loaded from '{Path}'.", scope, secKeyPath);
            return key;
        }
        catch (Exception ex)
        {
            logger.LogError(ex,
                "MinisignManifestSigner: failed to load {Scope} private key; {Scope} signing disabled.",
                scope, scope);
            return null;
        }
    }

    /// <summary>
    ///     Returns <c>true</c> only when both values of a pair are non-empty, so a production key
    ///     is never combined with an E2E password (or the reverse).
    /// </summary>
    private static bool TryReadCredentialPair(
        string keyName, string passwordName, out string? secKeyPath, out string? password)
    {
        secKeyPath = Environment.GetEnvironmentVariable(keyName);
        password = Environment.GetEnvironmentVariable(passwordName);
        return !string.IsNullOrEmpty(secKeyPath) && !string.IsNullOrEmpty(password);
    }
}
