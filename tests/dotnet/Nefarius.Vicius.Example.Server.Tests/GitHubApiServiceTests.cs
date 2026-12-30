using System.Net;
using System.Text;

using Microsoft.Extensions.Caching.Memory;
using Microsoft.Extensions.Configuration;
using Microsoft.Extensions.Hosting;
using Microsoft.Extensions.Logging.Abstractions;

using Nefarius.Vicius.Example.Server.Services;

using Octokit;
using Octokit.Internal;

namespace Nefarius.Vicius.Example.Server.Tests;

public sealed class GitHubApiServiceTests
{
    [Fact]
    public async Task Latest_and_all_use_distinct_cache_entries_and_follow_pagination()
    {
        int requests = 0;
        using var cache = new MemoryCache(new MemoryCacheOptions { SizeLimit = 8 });
        using var transport = new HttpClientAdapter(() => new StubHandler((request, _) =>
        {
            requests++;
            string path = request.RequestUri!.PathAndQuery;
            if (path.EndsWith("/latest", StringComparison.Ordinal))
                return Task.FromResult(Json("""{"tag_name":"v3.0.0"}"""));
            if (path.EndsWith("page=2", StringComparison.Ordinal))
                return Task.FromResult(Json("""[{"tag_name":"v1.0.0"}]"""));

            var first = Json("""[{"tag_name":"v2.0.0"}]""");
            first.Headers.Add("Link",
                """<https://api.github.com/repos/example/product/releases?per_page=100&page=2>; rel="next" """);
            return Task.FromResult(first);
        }));
        var service = CreateService(cache, transport);

        var latest = await service.GetLatestRelease("example", "product");
        var all = await service.GetAllReleases("example", "product");
        Assert.Equal("v3.0.0", latest?.TagName);
        Assert.NotNull(all);
        Assert.Equal(["v2.0.0", "v1.0.0"], all.Select(release => release.TagName));
        Assert.Same(latest, await service.GetLatestRelease("example", "product"));
        Assert.Same(all, await service.GetAllReleases("example", "product"));
        Assert.Equal(3, requests);
    }

    [Fact]
    public async Task Cancelling_one_waiter_leaves_the_shared_fetch_running()
    {
        int requests = 0;
        var entered = new TaskCompletionSource(TaskCreationOptions.RunContinuationsAsynchronously);
        var result = new TaskCompletionSource<HttpResponseMessage>(TaskCreationOptions.RunContinuationsAsynchronously);
        using var cache = new MemoryCache(new MemoryCacheOptions());
        using var transport = new HttpClientAdapter(() => new StubHandler((_, ct) =>
        {
            Interlocked.Increment(ref requests);
            entered.TrySetResult();
            return result.Task.WaitAsync(ct);
        }));
        var service = CreateService(cache, transport);
        using var cancellation = new CancellationTokenSource();

        Task<Release?> cancelled = service.GetLatestRelease("example", "product", cancellation.Token);
        await entered.Task.WaitAsync(TimeSpan.FromSeconds(5));
        cancellation.Cancel();
        await Assert.ThrowsAnyAsync<OperationCanceledException>(() => cancelled);
        Task<Release?> stillWaiting = service.GetLatestRelease("example", "product");
        result.SetResult(Json("""{"tag_name":"v2.0.0"}"""));

        Assert.Equal("v2.0.0", (await stillWaiting)?.TagName);
        Assert.Equal(1, requests);
    }

    [Theory]
    [InlineData(HttpStatusCode.NotFound)]
    [InlineData(HttpStatusCode.ServiceUnavailable)]
    public async Task Failed_fetches_can_be_retried(HttpStatusCode error)
    {
        int requests = 0;
        using var cache = new MemoryCache(new MemoryCacheOptions());
        using var transport = new HttpClientAdapter(() => new StubHandler((_, _) =>
            Task.FromResult(Interlocked.Increment(ref requests) == 1
                ? new HttpResponseMessage(error)
                : Json("""{"tag_name":"v1.0.0"}"""))));
        var service = CreateService(cache, transport);

        Assert.Null(await service.GetLatestRelease("example", "product"));
        Assert.Equal("v1.0.0", (await service.GetLatestRelease("example", "product"))?.TagName);
        Assert.Equal(2, requests);
    }

    private static GitHubApiService CreateService(IMemoryCache cache, HttpClientAdapter transport) =>
        new(cache, GitHubApiService.CreateClient(transport, new ConfigurationBuilder().Build()),
            new StubLifetime(), NullLogger<GitHubApiService>.Instance);

    private static HttpResponseMessage Json(string json) =>
        new(HttpStatusCode.OK) { Content = new StringContent(json, Encoding.UTF8, "application/json") };

    private sealed class StubHandler(Func<HttpRequestMessage, CancellationToken, Task<HttpResponseMessage>> send)
        : HttpMessageHandler
    {
        protected override Task<HttpResponseMessage> SendAsync(HttpRequestMessage request, CancellationToken ct) =>
            send(request, ct);
    }

    private sealed class StubLifetime : IHostApplicationLifetime
    {
        public CancellationToken ApplicationStarted => CancellationToken.None;
        public CancellationToken ApplicationStopping => CancellationToken.None;
        public CancellationToken ApplicationStopped => CancellationToken.None;
        public void StopApplication() { }
    }
}
