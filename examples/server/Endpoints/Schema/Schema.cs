using System.Text;

using FastEndpoints;

using Nefarius.Vicius.Abstractions.Models;
using Nefarius.Vicius.Example.Server.Services;

using Newtonsoft.Json;
using Newtonsoft.Json.Serialization;

using NJsonSchema;
using NJsonSchema.Generation;
using NJsonSchema.NewtonsoftJson.Generation;

namespace Nefarius.Vicius.Example.Server.Endpoints.Schema;

/// <summary>
///     Delivers the JSON schema of all types involved in the update response.
/// </summary>
internal sealed class SchemaEndpoint : EndpointWithoutRequest
{
    private static readonly byte[] SchemaBytes = BuildSchema();

    public override void Configure()
    {
        Get("api/vicius/master/schema.json");
        AllowAnonymous();
        Options(x => x.WithTags("Schemas"));
    }

    public override Task HandleAsync(CancellationToken ct)
    {
        HttpContext.Response.Headers.CacheControl = "public, max-age=86400";
        return HttpContext.Response.WriteBytesAsync(SchemaBytes, "application/json", ct).AsTask();
    }

    private static byte[] BuildSchema()
    {
        NewtonsoftJsonSchemaGeneratorSettings settings = new()
        {
            SerializerSettings = new JsonSerializerSettings
            {
                Formatting = Formatting.Indented,
                // transform PascalCase properties to camelCase fields
                ContractResolver = new CamelCasePropertyNamesContractResolver()
            }
        };
        JsonSchemaGenerator generator = new(settings);
        JsonSchema schema = generator.Generate(typeof(UpdateResponse));
        return Encoding.UTF8.GetBytes(schema.ToJson());
    }
}