using System.Text.Json;
using System.Text.Json.Nodes;

using Nefarius.Vicius.Abstractions.Models;

namespace Nefarius.Vicius.Abstractions.Tests;

public sealed class ManifestSerializationTests
{
    [Fact]
    public void Optional_null_fields_are_omitted_and_empty_releases_are_kept()
    {
        string json = JsonSerializer.Serialize(new UpdateResponse(), ManifestJson.Options);
        JsonObject root = JsonNode.Parse(json)!.AsObject();

        Assert.True(root.ContainsKey("releases"));
        Assert.Empty(root["releases"]!.AsArray());
        Assert.False(root.ContainsKey("instance"));
        Assert.False(root.ContainsKey("shared"));
    }

    [Fact]
    public void Representative_manifest_uses_camel_case_string_enums_and_string_versions()
    {
        DateTimeOffset publishedAt = new(2024, 6, 1, 12, 0, 0, TimeSpan.Zero);
        UpdateResponse response = new()
        {
            Instance = new UpdateConfig
            {
                LatestVersion = Version.Parse("1.15.0"),
                HelpUrl = "https://docs.example.test/help"
            },
            Shared = new SharedConfig
            {
                ProductName = "Contoso",
                WindowTitle = "Contoso Updater",
                Detection = new RegistryValueConfig
                {
                    Hive = RegistryHive.HKLM,
                    Key = @"SOFTWARE\Contoso",
                    Value = "Version"
                },
                SignatureVerificationMode = SignatureVerificationMode.Required,
                SignaturePolicy = SignatureComparisonPolicy.Strict,
                AllowUserToDisableUpdates = true
            },
            Releases =
            {
                new UpdateRelease
                {
                    Name = "Contoso 2.0.0",
                    Version = Version.Parse("2.0.0"),
                    Summary = "Notes",
                    PublishedAt = publishedAt,
                    DownloadUrl = "https://example.test/setup.exe",
                    DownloadSize = 4_294_967_296L,
                    DetectionSize = 4_294_967_297L,
                    Checksum = new ChecksumParameters
                    {
                        Checksum = "abc",
                        ChecksumAlg = ChecksumAlgorithm.SHA256
                    },
                    ZipExtractDefaultFileDisposition = ZipExtractFileDisposition.CreateOrReplace
                }
            }
        };

        JsonObject root = JsonNode.Parse(JsonSerializer.Serialize(response, ManifestJson.Options))!.AsObject();

        Assert.Equal("1.15.0", root["instance"]?["latestVersion"]?.GetValue<string>());
        Assert.Equal("Contoso", root["shared"]?["productName"]?.GetValue<string>());
        Assert.Equal("RegistryValue", root["shared"]?["detectionMethod"]?.GetValue<string>());
        Assert.Equal("HKLM", root["shared"]?["detection"]?["hive"]?.GetValue<string>());
        Assert.Equal("Required", root["shared"]?["signatureVerificationMode"]?.GetValue<string>());
        Assert.Equal("Strict", root["shared"]?["signaturePolicy"]?.GetValue<string>());
        Assert.True(root["shared"]?["allowUserToDisableUpdates"]?.GetValue<bool>());
        Assert.Equal("2.0.0", root["releases"]?[0]?["version"]?.GetValue<string>());
        Assert.Equal("2024-06-01T12:00:00Z", root["releases"]?[0]?["publishedAt"]?.GetValue<string>());
        Assert.Equal(4_294_967_296L, root["releases"]?[0]?["downloadSize"]?.GetValue<long>());
        Assert.Equal(4_294_967_297L, root["releases"]?[0]?["detectionSize"]?.GetValue<long>());
        Assert.Equal("SHA256", root["releases"]?[0]?["checksum"]?["checksumAlg"]?.GetValue<string>());
        Assert.Equal("CreateOrReplace", root["releases"]?[0]?["zipExtractDefaultFileDisposition"]?.GetValue<string>());
        Assert.Null(root["releases"]?[0]?["mirrorUrls"]);
        Assert.Null(root["releases"]?[0]?["disabled"]);
    }

    [Theory]
    [InlineData("2.0.0", "1.5.0")]
    [InlineData("2.0.0.17", "1.5.0.42")]
    public void Representative_manifest_round_trips_through_the_server_serializer(string version, string detectionVersion)
    {
        UpdateResponse original = new()
        {
            Shared = new SharedConfig
            {
                ProductName = "Contoso",
                Detection = new FixedVersionConfig { Version = "0.0.1" }
            },
            Releases =
            {
                new UpdateRelease
                {
                    Name = "Contoso 2.0.0",
                    Version = Version.Parse(version),
                    DetectionVersion = Version.Parse(detectionVersion),
                    Summary = "Notes",
                    PublishedAt = new DateTimeOffset(2024, 6, 1, 12, 0, 0, TimeSpan.Zero),
                    DownloadUrl = "https://example.test/setup.exe",
                    ExitCode = new ExitCodeCheck
                    {
                        SuccessCodes = [0, 3010],
                        Messages = new Dictionary<string, ExitCodeMessage>
                        {
                            ["3010"] = new()
                            {
                                Message = "Reboot required",
                                IsSuccess = true
                            }
                        }
                    }
                }
            }
        };

        string json = JsonSerializer.Serialize(original, ManifestJson.Options);
        JsonNode? releaseJson = JsonNode.Parse(json)?["releases"]?[0];
        Assert.Equal(version, releaseJson?["version"]?.GetValue<string>());
        Assert.Equal(detectionVersion, releaseJson?["detectionVersion"]?.GetValue<string>());
        UpdateResponse? roundTripped = JsonSerializer.Deserialize<UpdateResponse>(json, ManifestJson.Options);

        Assert.NotNull(roundTripped);
        Assert.Equal("Contoso", roundTripped.Shared?.ProductName);
        Assert.Equal(ProductVersionDetectionMethod.FixedVersion, roundTripped.Shared?.DetectionMethod);
        FixedVersionConfig detection = Assert.IsType<FixedVersionConfig>(roundTripped.Shared?.Detection);
        Assert.Equal("0.0.1", detection.Version);
        UpdateRelease release = Assert.Single(roundTripped.Releases);
        Assert.Equal(Version.Parse(version), release.Version);
        Assert.Equal(Version.Parse(detectionVersion), release.DetectionVersion);
        Assert.Equal(new DateTimeOffset(2024, 6, 1, 12, 0, 0, TimeSpan.Zero), release.PublishedAt);
        Assert.Equal([0, 3010], release.ExitCode?.SuccessCodes);
        Assert.True(release.ExitCode?.Messages?["3010"].IsSuccess);
    }

    [Fact]
    public void InstanceConfig_omits_null_stateId_and_channel_and_round_trips_when_set()
    {
        InstanceConfig omitted = new()
        {
            ServerUrlTemplate = "https://example.test/{{ product }}/updates.json",
            FilenameRegex = @".+\.msi$"
        };

        JsonObject omittedRoot = JsonNode.Parse(JsonSerializer.Serialize(omitted, ManifestJson.Options))!.AsObject();
        Assert.False(omittedRoot.ContainsKey("stateId"));
        Assert.False(omittedRoot.ContainsKey("channel"));

        InstanceConfig original = new()
        {
            ServerUrlTemplate = omitted.ServerUrlTemplate,
            FilenameRegex = omitted.FilenameRegex,
            StateId = "hidhide",
            Channel = "beta"
        };

        string json = JsonSerializer.Serialize(original, ManifestJson.Options);
        JsonObject root = JsonNode.Parse(json)!.AsObject();
        Assert.Equal("hidhide", root["stateId"]!.GetValue<string>());
        Assert.Equal("beta", root["channel"]!.GetValue<string>());

        InstanceConfig? roundTripped = JsonSerializer.Deserialize<InstanceConfig>(json, ManifestJson.Options);
        Assert.Equal("hidhide", roundTripped?.StateId);
        Assert.Equal("beta", roundTripped?.Channel);
    }

    [Fact]
    public void SharedConfig_omits_null_allowUserToDisableUpdates()
    {
        string json = JsonSerializer.Serialize(new SharedConfig { ProductName = "Contoso" }, ManifestJson.Options);
        JsonObject root = JsonNode.Parse(json)!.AsObject();

        Assert.Equal("Contoso", root["productName"]?.GetValue<string>());
        Assert.False(root.ContainsKey("allowUserToDisableUpdates"));
    }

    [Fact]
    public void SharedConfig_allowUserToDisableUpdates_round_trips()
    {
        SharedConfig original = new() { AllowUserToDisableUpdates = true };
        string json = JsonSerializer.Serialize(original, ManifestJson.Options);
        SharedConfig? roundTripped = JsonSerializer.Deserialize<SharedConfig>(json, ManifestJson.Options);

        Assert.True(JsonNode.Parse(json)!["allowUserToDisableUpdates"]!.GetValue<bool>());
        Assert.True(roundTripped?.AllowUserToDisableUpdates);
    }

    [Fact]
    public void SharedConfig_deserializes_omitted_allowUserToDisableUpdates_as_null()
    {
        SharedConfig? parsed = JsonSerializer.Deserialize<SharedConfig>("""{"productName":"Contoso"}""", ManifestJson.Options);

        Assert.NotNull(parsed);
        Assert.Equal("Contoso", parsed.ProductName);
        Assert.Null(parsed.AllowUserToDisableUpdates);
    }

    [Theory]
    [InlineData(ChecksumAlgorithm.MD5, "MD5")]
    [InlineData(ChecksumAlgorithm.SHA1, "SHA1")]
    [InlineData(ChecksumAlgorithm.SHA256, "SHA256")]
    [InlineData(RegistryHive.HKCU, "HKCU")]
    [InlineData(RegistryHive.HKLM, "HKLM")]
    [InlineData(RegistryHive.HKCR, "HKCR")]
    [InlineData(RegistryView.Default, "Default")]
    [InlineData(RegistryView.WOW64_64KEY, "WOW64_64KEY")]
    [InlineData(RegistryView.WOW64_32KEY, "WOW64_32KEY")]
    [InlineData(VersionResource.FILEVERSION, "FILEVERSION")]
    [InlineData(VersionResource.PRODUCTVERSION, "PRODUCTVERSION")]
    [InlineData(ZipExtractFileDisposition.CreateIfAbsent, "CreateIfAbsent")]
    [InlineData(ZipExtractFileDisposition.CreateOrReplace, "CreateOrReplace")]
    [InlineData(ZipExtractFileDisposition.DeleteIfPresent, "DeleteIfPresent")]
    [InlineData(ProxyMode.System, "System")]
    [InlineData(ProxyMode.None, "None")]
    [InlineData(ProxyMode.Manual, "Manual")]
    [InlineData(IpFamily.Any, "Any")]
    [InlineData(IpFamily.V4, "V4")]
    [InlineData(IpFamily.V6, "V6")]
    [InlineData(Authority.Local, "Local")]
    [InlineData(Authority.Remote, "Remote")]
    [InlineData(SignatureComparisonPolicy.Relaxed, "Relaxed")]
    [InlineData(SignatureComparisonPolicy.Strict, "Strict")]
    [InlineData(SignatureVerificationStrategy.FromUpdaterBinary, "FromUpdaterBinary")]
    [InlineData(SignatureVerificationStrategy.FromConfiguration, "FromConfiguration")]
    [InlineData(SignatureVerificationMode.Disabled, "Disabled")]
    [InlineData(SignatureVerificationMode.WhenPresent, "WhenPresent")]
    [InlineData(SignatureVerificationMode.Required, "Required")]
    [InlineData(ProductVersionDetectionMethod.RegistryValue, "RegistryValue")]
    [InlineData(ProductVersionDetectionMethod.FileVersion, "FileVersion")]
    [InlineData(ProductVersionDetectionMethod.FileSize, "FileSize")]
    [InlineData(ProductVersionDetectionMethod.FileChecksum, "FileChecksum")]
    [InlineData(ProductVersionDetectionMethod.CustomExpression, "CustomExpression")]
    [InlineData(ProductVersionDetectionMethod.FixedVersion, "FixedVersion")]
    public void Enum_wire_values_are_the_member_names(Enum value, string expected)
    {
        string json = JsonSerializer.Serialize(value, value.GetType(), ManifestJson.Options);

        Assert.Equal($"\"{expected}\"", json);
        Assert.Equal(value, JsonSerializer.Deserialize(json, value.GetType(), ManifestJson.Options));
        Assert.Equal(json, Newtonsoft.Json.JsonConvert.SerializeObject(value));
        Assert.Equal(value, Newtonsoft.Json.JsonConvert.DeserializeObject(json, value.GetType()));
    }
}
