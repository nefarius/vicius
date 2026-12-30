using System.Net;
using System.Text.Json.Nodes;

using Microsoft.AspNetCore.Mvc.Testing;

using Minisign;

using Nefarius.Vicius.Example.Server.Services;

namespace Nefarius.Vicius.Example.Server.Tests;

[CollectionDefinition("E2E environment", DisableParallelization = true)]
public sealed class E2EEnvironmentCollection;

[Collection("E2E environment")]
public sealed class E2EFixtureTests
{
    [Fact]
    public async Task Enabled_fixtures_serve_artifacts_and_signed_manifests()
    {
        DirectoryInfo directory = Directory.CreateTempSubdirectory("vicius-fixtures-");
        Dictionary<string, string?> original = new();
        const string password = "temporary test password";
        const string signed = "/api/e2eSigDyn/DynamicSignedManifest/updates.json";
        const string tampered = "/api/e2eSigDyn/DynamicTamperedManifest/updates.json";
        try
        {
            string keyPath = Path.Combine(directory.FullName, "e2e.key");
            MinisignManifestSigner.GenerateE2EKeyPair(directory.FullName, password);
            if (!OperatingSystem.IsWindows())
                Assert.Equal(UnixFileMode.UserRead | UnixFileMode.UserWrite, File.GetUnixFileMode(keyPath));

            byte[] fixture = [1, 2, 3];
            await File.WriteAllBytesAsync(Path.Combine(directory.FullName, "payload.zip"), fixture);
            Set("VICIUS_E2E", "1");
            Set("E2E_BASE_URL", null);
            Set("E2E_ARTIFACTS_DIR", directory.FullName);
            Set("E2E_MINISIGN_SECKEY", keyPath);
            Set("E2E_MINISIGN_PASSWORD", password);

            using var factory = new WebApplicationFactory<Program>();
            using HttpClient client = factory.CreateClient();
            using HttpResponseMessage artifact = await client.GetAsync("/api/e2e/artifacts/payload.zip?delayMs=1");
            Assert.Equal(HttpStatusCode.OK, artifact.StatusCode);
            Assert.Equal(fixture.Length, artifact.Content.Headers.ContentLength);
            Assert.Equal(fixture, await artifact.Content.ReadAsByteArrayAsync());

            if (!OperatingSystem.IsWindows())
            {
                File.CreateSymbolicLink(Path.Combine(directory.FullName, "alias.zip"), "payload.zip");
                using HttpResponseMessage alias = await client.GetAsync("/api/e2e/artifacts/alias.zip");
                Assert.Equal(HttpStatusCode.NotFound, alias.StatusCode);
            }

            byte[] canonical = await client.GetByteArrayAsync(signed);
            byte[] modified = await client.GetByteArrayAsync(tampered);
            JsonNode? release = JsonNode.Parse(canonical)?["releases"]?[0];
            Assert.Equal("http://localhost/api/e2e/artifacts/payload.zip", release?["downloadUrl"]?.GetValue<string>());
            Assert.Equal("2.0.0", release?["version"]?.GetValue<string>());
            Assert.Equal("9.9.9", JsonNode.Parse(modified)?["releases"]?[0]?["version"]?.GetValue<string>());

            byte[] signatureBytes = await client.GetByteArrayAsync(signed + ".minisig");
            Assert.Equal(signatureBytes, await client.GetByteArrayAsync(tampered + ".minisig"));
            string signaturePath = Path.Combine(directory.FullName, "manifest.minisig");
            await File.WriteAllBytesAsync(signaturePath, signatureBytes);
            var signature = Core.LoadSignatureFromFile(signaturePath);
            var publicKey = Core.LoadPublicKeyFromFile(Path.Combine(directory.FullName, "e2e.pub"));
            Assert.True(Core.ValidateSignature(canonical, signature, publicKey));
            Assert.False(Core.ValidateSignature(modified, signature, publicKey));

            using var remote = factory.CreateClient(new WebApplicationFactoryClientOptions
            {
                BaseAddress = new Uri("http://fixtures.example")
            });
            using HttpResponseMessage denied = await remote.GetAsync(signed);
            Assert.Equal(HttpStatusCode.BadRequest, denied.StatusCode);

            Set("E2E_BASE_URL", "https://fixtures.example:8443");
            byte[] configured = await remote.GetByteArrayAsync(signed);
            Assert.Equal("https://fixtures.example:8443/api/e2e/artifacts/payload.zip",
                JsonNode.Parse(configured)?["releases"]?[0]?["downloadUrl"]?.GetValue<string>());
        }
        finally
        {
            foreach ((string name, string? value) in original)
                Environment.SetEnvironmentVariable(name, value);
            directory.Delete(recursive: true);
        }

        void Set(string name, string? value)
        {
            original.TryAdd(name, Environment.GetEnvironmentVariable(name));
            Environment.SetEnvironmentVariable(name, value);
        }
    }
}
