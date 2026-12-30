using System.Text.Json;
using System.Text.Json.Serialization;

using Nefarius.Vicius.Abstractions.Converters;

namespace Nefarius.Vicius.Example.Server.Services;

/// <summary>
///     Serializer options that match the FastEndpoints pipeline:
///     camelCase, omit nulls, ISO 8601 UTC timestamps, enum names.
///     Use these for both serving a manifest and computing its minisign sidecar
///     so the signed bytes equal the served bytes.
/// </summary>
internal static class ManifestJson
{
    internal static readonly JsonSerializerOptions SerializerOptions = Create();

    private static JsonSerializerOptions Create()
    {
        JsonSerializerOptions options = new(JsonSerializerDefaults.Web);
        Configure(options);
        return options;
    }

    internal static void Configure(JsonSerializerOptions options)
    {
        options.DefaultIgnoreCondition = JsonIgnoreCondition.WhenWritingNull;
        options.Converters.Add(new DateTimeOffsetConverter());
        options.Converters.Add(new JsonStringEnumConverter());
    }
}
