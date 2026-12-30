using Microsoft.Extensions.Caching.Memory;

using Octokit;
using Octokit.Internal;

namespace Nefarius.Vicius.Example.Server.Services;

/// <summary>
///     Abstracts calls to GitHub REST API so endpoints can be exercised without a live network.
/// </summary>
internal interface IGitHubApiService
{
    /// <summary>
    ///     Gets the latest release of a given GitHub repository.
    /// </summary>
    Task<Release?> GetLatestRelease(string owner, string name, CancellationToken ct = default);

    /// <summary>
    ///     Gets all releases of a given GitHub repository.
    /// </summary>
    Task<IEnumerable<Release>?> GetAllReleases(string owner, string name, CancellationToken ct = default);
}

/// <summary>
///     Abstracts calls to GitHub REST API and caches them to avoid hitting rate limits.
/// </summary>
internal sealed class GitHubApiService(
    IMemoryCache cache,
    IGitHubClient client,
    IHostApplicationLifetime lifetime,
    ILogger<GitHubApiService> logger) : IGitHubApiService
{
    private static readonly TimeSpan CacheDuration = TimeSpan.FromHours(1);
    private static readonly Uri ApiBase = new("https://api.github.com/");

    internal static IGitHubClient CreateClient(HttpClientAdapter transport, IConfiguration configuration)
    {
        string? token = configuration["GitHub:Token"];
        Credentials credentials = string.IsNullOrEmpty(token)
            ? Credentials.Anonymous
            : new Credentials(token, AuthenticationType.Bearer);
        return new GitHubClient(new Connection(new ProductHeaderValue("Nefarius.Vicius.Server"), ApiBase,
            new InMemoryCredentialStore(credentials), transport, new SimpleJsonSerializer()));
    }

    public Task<Release?> GetLatestRelease(string owner, string name, CancellationToken ct = default) =>
        GetCachedAsync($"latest:{owner}/{name}",
            async token => (await client.Connection.Get<Release>(new Uri(ReleasePath(owner, name) + "/latest",
                UriKind.Relative), null, null, token)).Body, ct);

    public Task<IEnumerable<Release>?> GetAllReleases(string owner, string name, CancellationToken ct = default) =>
        GetCachedAsync<IEnumerable<Release>>($"all:{owner}/{name}", async token =>
        {
            List<Release> releases = [];
            Uri? page = new(ReleasePath(owner, name) + "?per_page=100", UriKind.Relative);
            while (page is not null)
            {
                var response = await client.Connection.Get<List<Release>>(page, null, null, token);
                releases.AddRange(response.Body);
                if (!response.HttpResponse.ApiInfo.Links.TryGetValue("next", out page))
                    break;
                if (!page.IsAbsoluteUri || page.Scheme != ApiBase.Scheme ||
                    !string.Equals(page.Authority, ApiBase.Authority, StringComparison.OrdinalIgnoreCase) ||
                    page.UserInfo.Length != 0)
                    throw new HttpRequestException("GitHub pagination returned an invalid next URL.");
            }
            return releases.AsReadOnly();
        }, ct);

    private Task<T?> GetCachedAsync<T>(string key, Func<CancellationToken, Task<T>> fetch, CancellationToken ct)
        where T : class =>
        ManifestSnapshotCache.GetOrCreateAsync<T>(cache, $"github:{key}", CacheDuration, async () =>
        {
            // The request token only cancels its own wait; shared IO is bounded by the
            // host lifetime and an overall deadline, including pagination.
            using var timeout = CancellationTokenSource.CreateLinkedTokenSource(lifetime.ApplicationStopping);
            timeout.CancelAfter(TimeSpan.FromSeconds(30));
            try
            {
                return await fetch(timeout.Token);
            }
            catch (NotFoundException)
            {
                logger.LogInformation("GitHub release lookup {Lookup} was not found", key);
            }
            catch (RateLimitExceededException ex)
            {
                logger.LogWarning("GitHub release lookup {Lookup} was rate limited until {Reset}", key, ex.Reset);
            }
            catch (ApiException ex)
            {
                logger.LogWarning("GitHub release lookup {Lookup} failed with status {Status}", key, ex.StatusCode);
            }
            catch (HttpRequestException ex)
            {
                logger.LogWarning("GitHub release lookup {Lookup} failed: {Error}", key, ex.HttpRequestError);
            }
            catch (OperationCanceledException) when (!lifetime.ApplicationStopping.IsCancellationRequested)
            {
                logger.LogWarning("GitHub release lookup {Lookup} timed out", key);
            }
            return null;
        }, ct);

    private static string ReleasePath(string owner, string name)
    {
        return $"repos/{Uri.EscapeDataString(owner)}/{Uri.EscapeDataString(name)}/releases";
    }
}