using System.Threading.RateLimiting;

using FastEndpoints;
using FastEndpoints.Swagger;

using Microsoft.AspNetCore.RateLimiting;

using Minisign;

using Nefarius.Utilities.AspNetCore;
using Nefarius.Vicius.Example.Server.Endpoints.E2E;
using Nefarius.Vicius.Example.Server.Services;

using Octokit;
using Octokit.Internal;

// ── One-off CLI modes for E2E tooling (no web server started) ────────────────
//
// e2e-keygen <outDir>
//   Generates a fresh minisign key pair using the password from E2E_MINISIGN_PASSWORD,
//   writes e2e.key / e2e.pub to <outDir>, and prints the base64 public key string
//   (the second line of the .pub file, i.e. the RW... token) to stdout.
//   CI reads this value and compiles it into the updater as NV_MANIFEST_PUBLIC_KEY.
//
// e2e-sign <manifestPath>
//   Signs <manifestPath> using the key at E2E_MINISIGN_SECKEY decrypted with
//   E2E_MINISIGN_PASSWORD.  Produces <manifestPath>.minisig beside the manifest.
//   Replaces the minisign CLI's "minisign -S" step for the static E2E scenarios.
//
if (args.Length >= 2 && args[0] == "e2e-keygen")
{
    string outDir = args[1];
    string password = GetE2EPassword();

    MinisignManifestSigner.GenerateE2EKeyPair(outDir, password);

    // The .pub file written by minisign-net has two lines:
    //   untrusted comment: ...
    //   <base64 pubkey>   ← this is the RW... token compiled into NV_MANIFEST_PUBLIC_KEY
    string pubKeyFile = Path.Combine(outDir, "e2e.pub");
    string pubKeyLine = File.ReadLines(pubKeyFile).Skip(1).First();
    Console.WriteLine(pubKeyLine);
    return 0;
}

if (args.Length >= 2 && args[0] == "e2e-sign")
{
    string manifestPath = args[1];
    string secKeyPath = Environment.GetEnvironmentVariable("E2E_MINISIGN_SECKEY")
                        ?? throw new InvalidOperationException("E2E_MINISIGN_SECKEY is not set.");
    string password = GetE2EPassword();

    var key = Core.LoadPrivateKeyFromFile(secKeyPath, password);
    MinisignManifestSigner.SignFile(manifestPath, key);
    Console.WriteLine($"Signed: {manifestPath}.minisig");
    return 0;
}

// ── Normal web-server startup ─────────────────────────────────────────────────

WebApplicationBuilder bld = WebApplication.CreateBuilder(args).Setup();
bld.Services.AddFastEndpoints(o =>
{
    bool e2eEnabled = E2EGuard.IsEnabled;
    o.Filter = type => e2eEnabled || type.Namespace != typeof(E2EGuard).Namespace;
});

bool swaggerEnabled = bld.Environment.IsDevelopment() || bld.Configuration.GetValue<bool>("Swagger:Enabled");
if (swaggerEnabled)
{
    bld.Services.SwaggerDocument(o =>
    {
        o.AutoTagPathSegmentIndex = 0;
        o.TagDescriptions = t =>
        {
            t["Schemas"] = "Schema definitions";
            t["Examples"] = "Example update configurations";
            t["Production"] = "Real-world product update configurations";
        };
        o.DocumentSettings = s =>
        {
            s.Title = "vīcĭus updater API";
            s.Version = "v1";
        };
    });
}

bld.Services.AddProblemDetails();
bld.Services.AddRateLimiter(options =>
{
    options.RejectionStatusCode = StatusCodes.Status429TooManyRequests;
    options.GlobalLimiter = PartitionedRateLimiter.Create<HttpContext, string>(ctx =>
        RateLimitPartition.GetFixedWindowLimiter(ctx.Connection.RemoteIpAddress?.ToString() ?? "unknown",
            _ => new FixedWindowRateLimiterOptions
            {
                PermitLimit = 240,
                Window = TimeSpan.FromMinutes(1)
            }));
});

bld.Services.AddMemoryCache(options => options.SizeLimit = 256);
bld.Services.AddSingleton(_ => new HttpClientAdapter(() => new SocketsHttpHandler
{
    AllowAutoRedirect = false,
    PooledConnectionLifetime = TimeSpan.FromMinutes(5)
}));
bld.Services.AddSingleton<IGitHubClient>(sp =>
    GitHubApiService.CreateClient(sp.GetRequiredService<HttpClientAdapter>(), sp.GetRequiredService<IConfiguration>()));
bld.Services.AddSingleton<IGitHubApiService, GitHubApiService>();
bld.Services.AddSingleton<MinisignManifestSigner>();

WebApplication app = bld.Build().Setup();

app.Use(async (ctx, next) =>
{
    ctx.Response.OnStarting(() =>
    {
        ctx.Response.Headers.XContentTypeOptions = "nosniff";
        return Task.CompletedTask;
    });
    await next(ctx);
});
app.UseExceptionHandler(new ExceptionHandlerOptions
{
    StatusCodeSelector = error => error is BadHttpRequestException badRequest
        ? badRequest.StatusCode
        : StatusCodes.Status500InternalServerError
});
app.UseRouting();
app.UseRateLimiter();
app.UseFastEndpoints(c => ManifestJson.Configure(c.Serializer.Options));
if (swaggerEnabled)
    app.UseSwaggerGen();

app.Run();
return 0;

static string GetE2EPassword() =>
    Environment.GetEnvironmentVariable("E2E_MINISIGN_PASSWORD") is { Length: > 0 } password
        ? password
        : throw new InvalidOperationException("E2E_MINISIGN_PASSWORD must not be empty.");