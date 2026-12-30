#pragma once

#include <curl/curl.h>
#include <string>
#include <list>
#include <unordered_map>
#include <optional>
#include <expected>
#include <functional>
#include <string_view>


namespace web
{
    namespace HttpStatus
    {
        inline constexpr long Ok = 200;
        inline constexpr long PartialContent = 206;
        inline constexpr long NotFound = 404;

        [[nodiscard]] std::string_view ReasonPhrase(long status) noexcept;
    }

    /**
     * \brief Payload returned by a successful HttpGet call.
     *
     * httpCode holds CURLINFO_RESPONSE_CODE.
     * The caller is responsible for checking whether the status is acceptable
     * (e.g. 200 OK vs 404 Not Found); HttpGet only fails at the transport level.
     */
    struct HttpResult
    {
        long httpCode{0};
        std::string body;
        std::unordered_map<std::string, std::string> headers;
    };

    /**
     * \brief Options for HttpGet.
     */
    struct HttpGetOptions
    {
        std::string userAgent;
        std::list<std::string> headers;
        long timeoutSecs{0};      // Low-speed stall timeout.
        long totalTimeoutSecs{0}; // Whole transfer, including redirects; zero means unlimited.
        long connectTimeoutSecs{60};
        long maxRedirects{5};
        size_t maxBodyBytes{8 * 1024 * 1024};
        bool allowLoopbackHttp{false}; // additionally requires the E2E build flag

        /**
         * Proxy URL, e.g. "http://user:pass@proxy.corp:8080".
         * An explicit empty string forces a direct request; nullopt leaves
         * libcurl's environment-based proxy selection intact.
         */
        std::optional<std::string> proxy;

        /**
         * DNS-over-HTTPS resolver URL, e.g. "https://cloudflare-dns.com/dns-query".
         * When non-empty, curl uses DoH for name resolution of this request.
         * Requires libcurl >= 7.62.
         */
        std::string dohUrl;

        /**
         * Static host→IP pin entries fed to CURLOPT_RESOLVE.
         * Each entry must be in curl's format: "host:port:address[,address2]"
         * e.g. "vicius.api.nefarius.systems:443:104.21.0.1"
         */
        std::list<std::string> resolveHosts;

        /**
         * IP version preference for DNS resolution (CURLOPT_IPRESOLVE).
         * Accepted values: CURL_IPRESOLVE_WHATEVER (0), CURL_IPRESOLVE_V4 (1),
         * CURL_IPRESOLVE_V6 (2).
         */
        long ipResolve{CURL_IPRESOLVE_WHATEVER};
    };

    /**
     * \brief Coarse failure category for a CURLcode returned by HttpGet.
     *
     * Used by callers to apply category-specific recovery (DoH retry on DnsFailure,
     * fast failover on ConnectionRefused/TlsError, timeout escalation on Timeout).
     */
    enum class FailureKind
    {
        None,
        DnsFailure,        ///< Could not resolve the host name
        ConnectionRefused, ///< Host reachable but refused the connection
        TlsError,          ///< TLS/SSL handshake or certificate failure
        Timeout,           ///< Connection or transfer stall timeout
        Other,             ///< Any other transport error
    };

    struct HttpError
    {
        CURLcode code;
        std::string message;
    };

    FailureKind ClassifyTransportError(CURLcode code);
    [[nodiscard]] bool IsAllowedBrowserUrl(std::string_view url);
    [[nodiscard]] bool IsAllowedDownloadUrl(std::string_view url, bool allowLoopbackHttp = false);
    [[nodiscard]] std::string GetUrlHost(std::string_view url);
    [[nodiscard]] std::expected<std::string, std::string> ManifestSignatureUrl(std::string_view url);

    using HttpHeaders = std::unordered_map<std::string, std::string>;

    struct HttpTransferResult
    {
        long httpCode{0};
        long redirectCount{0};
        CURLcode transferCode{CURLE_OK};
        HttpHeaders headers;
    };

    struct HttpTransferCallbacks
    {
        std::function<bool(long status, const HttpHeaders&, std::string_view)> write;
        std::function<int(curl_off_t, curl_off_t, curl_off_t, curl_off_t)> progress;
        std::string range; // CURLOPT_RANGE syntax, e.g. "123-"; empty for a full GET
        std::optional<curl_off_t> maxTransferBytes;
    };

    // Setup errors return unexpected. Transfer errors also report status and headers so
    // a streaming caller can distinguish a rejected range from an interrupted body.
    [[nodiscard]] std::expected<HttpTransferResult, HttpError> StreamHttpGet(
        const std::string& url, const HttpGetOptions& opts, const HttpTransferCallbacks& callbacks);

    /**
     * \brief Restricts libcurl to only ever follow https:// Location redirects.
     *
     * A request that gets redirected to plain http:// is a classic TLS-downgrade vector: the
     * initial-URL scheme check (see IsAllowedDownloadUrl) does nothing to stop it, because it
     * only ever inspects the URL the caller asked for, not where a redirect chain ends up.
     * Call this on every curl handle that has FollowLocation enabled.
     *
     * This applies unconditionally, including in debug/E2E builds: the existing loopback HTTP
     * allowance in IsAllowedDownloadUrl only ever covers the URL a caller explicitly requests,
     * never an automatic redirect target, so there is no legitimate case where following a
     * redirect to a non-https scheme is required.
     *
     * \return Empty on success; unexpected with a human-readable reason if
     *         CURLOPT_REDIR_PROTOCOLS_STR could not be applied (callers must not start the
     *         transfer in that case — the handle would otherwise follow redirects with the
     *         libcurl default protocol allow-list).
     */
    [[nodiscard]] std::expected<void, std::string> RestrictRedirectProtocols(CURL* handle);

    /**
     * \brief Detects the Windows system/WinINET proxy for the given target URL.
     *
     * Reads the per-user IE/WinINET proxy settings and, when a PAC script or
     * WPAD auto-detect is configured, evaluates the PAC for the supplied URL.
     *
     * \param targetUrl The URL that will be fetched (used for PAC evaluation).
     * \return A proxy URL string (e.g. "http://proxy.corp:8080") when a proxy
     *         is configured for the target; std::nullopt when the connection
     *         should be direct (no proxy).
     */
    std::optional<std::string> DetectSystemProxy(const std::string& targetUrl);

    /**
     * \brief Performs an in-memory HTTP GET, buffering only 200/206 bodies.
     *
     * Returns the response on success. Returns std::unexpected with a
     * CURLcode and human-readable message on transport failure (connection error, TLS
     * handshake failure, stall timeout, etc.). HTTP error status codes (4xx,
     * 5xx) are NOT transport failures — they are returned inside HttpResult so
     * the caller can apply its own retry / fallback logic.
     */
    std::expected<HttpResult, HttpError> HttpGet(const std::string& url, const HttpGetOptions& opts);
}
