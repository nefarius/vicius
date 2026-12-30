using System.Net;
using System.Text.Json;
using System.Text.Json.Nodes;
using System.Text.Json.Serialization;

using Microsoft.AspNetCore.Mvc.Testing;
using Microsoft.AspNetCore.Routing;
using Microsoft.Extensions.DependencyInjection;

using Nefarius.Vicius.Abstractions.Converters;
using Nefarius.Vicius.Abstractions.Models;

namespace Nefarius.Vicius.Example.Server.Tests;

public sealed class ExampleEndpointContractTests : IClassFixture<ServerFactory>
{
    private static readonly JsonSerializerOptions SerializerOptions = CreateSerializerOptions();

    private readonly HttpClient _client;
    private readonly ServerFactory _factory;

    public ExampleEndpointContractTests(ServerFactory factory)
    {
        _factory = factory;
        _client = factory.CreateClient();
    }

    [Theory]
    [InlineData("/api/contoso/Minimal/updates.json", ".NET Runtime")]
    [InlineData("/api/demo/Showcase/updates.json", "Vicius Demo Product")]
    [InlineData("/api/Updater/updates.json", "Vicius Demo Product")]
    [InlineData("/api/example/Demo/updates.json", "Vicius Demo Product")]
    public async Task Example_update_endpoints_return_deserializable_manifests(
        string path,
        string expectedProduct)
    {
        HttpResponseMessage response = await _client.GetAsync(path);
        string body = await response.Content.ReadAsStringAsync();
        JsonObject root = JsonNode.Parse(body)!.AsObject();
        UpdateResponse? manifest = JsonSerializer.Deserialize<UpdateResponse>(body, SerializerOptions);

        Assert.Equal(HttpStatusCode.OK, response.StatusCode);
        Assert.NotNull(manifest);
        Assert.Equal(expectedProduct, manifest.Shared?.ProductName);
        Assert.NotEmpty(manifest.Releases);
        Assert.False(string.IsNullOrWhiteSpace(manifest.Releases[0].DownloadUrl));
        Assert.Equal(JsonValueKind.String, root["releases"]?[0]?["version"]?.GetValueKind());
        Assert.Equal(JsonValueKind.String, root["releases"]?[0]?["publishedAt"]?.GetValueKind());
        Assert.EndsWith("Z", root["releases"]?[0]?["publishedAt"]?.GetValue<string>());
        Assert.Null(root["releases"]?[0]?["disabled"]);
    }

    [Fact]
    public async Task Schema_endpoint_returns_update_response_schema()
    {
        using HttpResponseMessage response = await _client.GetAsync("/api/vicius/master/schema.json");
        byte[] bytes = await response.Content.ReadAsByteArrayAsync();
        JsonObject schema = JsonNode.Parse(bytes)!.AsObject();
        using HttpResponseMessage subsequent = await _client.GetAsync("/api/vicius/master/schema.json");

        Assert.Equal(HttpStatusCode.OK, response.StatusCode);
        Assert.True(response.Headers.CacheControl?.Public);
        Assert.Equal(TimeSpan.FromDays(1), response.Headers.CacheControl?.MaxAge);
        Assert.Equal(bytes.Length, response.Content.Headers.ContentLength);
        Assert.Equal(bytes, await subsequent.Content.ReadAsByteArrayAsync());
        Assert.Equal("nosniff", Assert.Single(response.Headers.GetValues("X-Content-Type-Options")));
        Assert.Equal("object", schema["type"]?.GetValue<string>());
        Assert.True(schema["properties"]?["releases"] is not null);
        Assert.True(schema["properties"]?["shared"] is not null);
        Assert.True(schema["properties"]?["instance"] is not null);
    }

    [Fact]
    public async Task E2E_routes_are_unavailable_when_the_guard_is_disabled()
    {
        HttpResponseMessage response = await _client.GetAsync("/api/e2e/HappyExe/updates.json");

        Assert.Equal(HttpStatusCode.NotFound, response.StatusCode);
        var routes = _factory.Services.GetServices<EndpointDataSource>()
            .SelectMany(source => source.Endpoints).OfType<RouteEndpoint>().ToArray();
        Assert.NotEmpty(routes);
        Assert.DoesNotContain(routes, endpoint =>
            endpoint.RoutePattern.RawText?.TrimStart('/').StartsWith("api/e2e", StringComparison.OrdinalIgnoreCase) == true);
    }

    [Fact]
    public async Task Swagger_is_available_in_development()
    {
        using HttpResponseMessage response = await _client.GetAsync("/swagger/v1/swagger.json");
        Assert.Equal(HttpStatusCode.OK, response.StatusCode);
        JsonObject document = JsonNode.Parse(await response.Content.ReadAsStringAsync())!.AsObject();
        Assert.Equal("vīcĭus updater API", document["info"]?["title"]?.GetValue<string>());
    }

    [Fact]
    public async Task Swagger_is_disabled_in_production_by_default()
    {
        using var factory = new WebApplicationFactory<Program>()
            .WithWebHostBuilder(builder => builder.UseSetting("environment", "Production"));
        using HttpClient client = factory.CreateClient();
        using HttpResponseMessage response = await client.GetAsync("/swagger/v1/swagger.json");
        Assert.Equal(HttpStatusCode.NotFound, response.StatusCode);
    }

    [Fact]
    public async Task Rate_limit_rejects_requests_after_the_client_budget()
    {
        using var factory = new ServerFactory();
        using HttpClient client = factory.CreateClient();
        for (int i = 0; i < 240; i++)
        {
            using HttpResponseMessage allowed = await client.GetAsync("/api/vicius/master/schema.json");
            Assert.Equal(HttpStatusCode.OK, allowed.StatusCode);
        }

        using HttpResponseMessage rejected = await client.GetAsync("/api/vicius/master/schema.json");
        Assert.Equal(HttpStatusCode.TooManyRequests, rejected.StatusCode);
        Assert.Equal("nosniff", Assert.Single(rejected.Headers.GetValues("X-Content-Type-Options")));
    }

    [Fact]
    public async Task Production_route_without_a_github_release_does_not_call_the_network()
    {
        HttpResponseMessage response = await _client.GetAsync("/api/nefarius/HidHide/updates.json");

        Assert.Equal(HttpStatusCode.NotFound, response.StatusCode);
    }

    private static JsonSerializerOptions CreateSerializerOptions()
    {
        JsonSerializerOptions options = new()
        {
            PropertyNamingPolicy = JsonNamingPolicy.CamelCase,
            PropertyNameCaseInsensitive = true,
            DefaultIgnoreCondition = JsonIgnoreCondition.WhenWritingNull,
            PreferredObjectCreationHandling = JsonObjectCreationHandling.Populate
        };
        options.Converters.Add(new DateTimeOffsetConverter());
        options.Converters.Add(new JsonStringEnumConverter());
        return options;
    }
}
