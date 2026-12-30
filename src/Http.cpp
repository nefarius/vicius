#include "pch.h"
#include "Http.h"

#include <charconv>
#include <climits>
#include <cwctype>
#include <limits>
#include <memory>

#pragma comment(lib, "winhttp.lib")

namespace
{
    using UniqueCurlSlist = std::unique_ptr<curl_slist, decltype(&curl_slist_free_all)>;
    using UniqueCurlUrl = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;
    using UniqueWinHttpHandle = std::unique_ptr<void, decltype(&WinHttpCloseHandle)>;

    struct ScopedWinHttpIeProxyConfig : WINHTTP_CURRENT_USER_IE_PROXY_CONFIG
    {
        ScopedWinHttpIeProxyConfig() : WINHTTP_CURRENT_USER_IE_PROXY_CONFIG{} {}
        ScopedWinHttpIeProxyConfig(const ScopedWinHttpIeProxyConfig&) = delete;
        ScopedWinHttpIeProxyConfig& operator=(const ScopedWinHttpIeProxyConfig&) = delete;
        ~ScopedWinHttpIeProxyConfig()
        {
            GlobalFree(lpszProxy);
            GlobalFree(lpszProxyBypass);
            GlobalFree(lpszAutoConfigUrl);
        }
    };

    struct ScopedWinHttpProxyInfo : WINHTTP_PROXY_INFO
    {
        ScopedWinHttpProxyInfo() : WINHTTP_PROXY_INFO{} {}
        ScopedWinHttpProxyInfo(const ScopedWinHttpProxyInfo&) = delete;
        ScopedWinHttpProxyInfo& operator=(const ScopedWinHttpProxyInfo&) = delete;
        ~ScopedWinHttpProxyInfo()
        {
            GlobalFree(lpszProxy);
            GlobalFree(lpszProxyBypass);
        }
    };

    char LowerAscii(char ch)
    {
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
    }

    template <class Char>
    std::basic_string_view<Char> Trim(std::basic_string_view<Char> value)
    {
        const auto isWhitespace = [](Char ch) { return ch == ' ' || ch == '\t' || ch == '\r' || ch == '\n'; };
        while (!value.empty() && isWhitespace(value.front())) value.remove_prefix(1);
        while (!value.empty() && isWhitespace(value.back())) value.remove_suffix(1);
        return value;
    }

    UniqueCurlUrl ParseUrl(std::string_view url)
    {
        UniqueCurlUrl parsed(nullptr, curl_url_cleanup);
        if (std::ranges::any_of(url, [](unsigned char ch) { return ch <= ' ' || ch == 0x7f || ch == '\\'; }))
            return parsed;
        const auto separator = url.find("://");
        if (separator == std::string_view::npos || separator == 0 || separator + 3 == url.size() ||
            url[separator + 3] == '/' || url[separator + 3] == '?' || url[separator + 3] == '#')
            return parsed;

        parsed.reset(curl_url());
        if (parsed && curl_url_set(parsed.get(), CURLUPART_URL, std::string(url).c_str(),
                                  CURLU_DISALLOW_USER) != CURLUE_OK)
            parsed.reset();
        return parsed;
    }

    std::string UrlPart(CURLU* url, CURLUPart part, unsigned int flags = 0)
    {
        char* value = nullptr;
        const CURLUcode result = curl_url_get(url, part, &value, flags);
        std::unique_ptr<char, decltype(&curl_free)> ownedValue(value, curl_free);
        return result == CURLUE_OK ? std::string(ownedValue.get()) : std::string{};
    }

#if !defined(NDEBUG) || defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
    bool IsExplicitLoopback(std::string_view url)
    {
        auto authority = url.substr(url.find("://") + 3);
        authority = authority.substr(0, authority.find_first_of("/?#"));
        // Check the literal host too: curl canonicalizes alternate IPv4 spellings.
        const auto end = authority.starts_with('[') ? authority.find(']') + 1 : authority.find(':');
        std::string host(authority.substr(0, end));
        std::ranges::transform(host, host.begin(), LowerAscii);
        return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
    }
#endif

    std::wstring Utf8ToWide(const std::string& value)
    {
        if (value.empty() || value.size() > INT_MAX) return {};
        const auto size = static_cast<int>(value.size());
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, nullptr, 0);
        if (length <= 0) return {};
        std::wstring result(length, L'\0');
        if (!MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(), size, result.data(), length))
            return {};
        return result;
    }

    std::string WideToUtf8(std::wstring_view value)
    {
        if (value.empty() || value.size() > INT_MAX) return {};
        const auto size = static_cast<int>(value.size());
        const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), size, nullptr, 0, nullptr, nullptr);
        if (length <= 0) return {};
        std::string result(length, '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), size, result.data(), length, nullptr, nullptr))
            return {};
        return result;
    }

    bool HostMatches(std::wstring_view pattern, std::wstring_view host)
    {
        // WinINET's '*' wildcard can appear anywhere in a bypass entry.
        size_t p = 0, h = 0, afterStar = std::wstring_view::npos, restart = 0;
        while (h < host.size())
        {
            if (p < pattern.size() && pattern[p] == L'*')
            {
                afterStar = ++p;
                restart = h;
            }
            else if (p < pattern.size() && std::towlower(pattern[p]) == std::towlower(host[h]))
            {
                ++p;
                ++h;
            }
            else if (afterStar != std::wstring_view::npos)
            {
                p = afterStar;
                h = ++restart;
            }
            else
                return false;
        }
        return pattern.substr(p).find_first_not_of(L'*') == std::wstring_view::npos;
    }

    bool BypassesProxy(const wchar_t* list, const std::wstring& host, const std::wstring& hostPort)
    {
        if (!list) return false;
        std::wstring_view entries(list);
        while (!entries.empty())
        {
            const auto end = entries.find_first_of(L"; \t");
            const auto entry = entries.substr(0, end);
            const auto colon = entry.rfind(L':');
            const bool hasPort = colon != std::wstring_view::npos && entry.find(L']', colon) == std::wstring_view::npos;
            const bool isLocal = host.find_first_of(L".:") == std::wstring::npos;
            const bool localToken = entry.size() == 7 &&
                CompareStringOrdinal(entry.data(), 7, L"<local>", 7, TRUE) == CSTR_EQUAL;
            if ((isLocal && localToken) ||
                (!entry.empty() && HostMatches(entry, hasPort ? hostPort : host)))
                return true;
            if (end == std::wstring_view::npos) break;
            entries.remove_prefix(end + 1);
        }
        return false;
    }

    std::optional<std::string> WinHttpProxyToUrl(const wchar_t* list, std::wstring_view targetScheme)
    {
        if (!list) return std::nullopt;
        std::wstring_view entries(list);
        std::wstring_view matching, generic, socks;
        while (!entries.empty())
        {
            const auto end = entries.find(L';');
            auto entry = Trim(entries.substr(0, end));
            const auto separator = entry.find(L'=');
            if (separator != std::wstring_view::npos)
            {
                const auto protocol = Trim(entry.substr(0, separator));
                auto endpoint = Trim(entry.substr(separator + 1));
                endpoint = endpoint.substr(0, endpoint.find_first_of(L" \t"));
                if (matching.empty() && HostMatches(targetScheme, protocol))
                    matching = endpoint;
                else if (socks.empty() && HostMatches(L"socks", protocol))
                    socks = endpoint;
            }
            else if (generic.empty() && !entry.empty())
                generic = entry.substr(0, entry.find_first_of(L" \t"));
            if (end == std::wstring_view::npos) break;
            entries.remove_prefix(end + 1);
        }

        // A scheme= selector indicates the destination scheme, not TLS to the proxy.
        const bool useSocks = matching.empty() && generic.empty();
        auto endpoint = WideToUtf8(!matching.empty() ? matching : !generic.empty() ? generic : socks);
        if (endpoint.empty()) return std::nullopt;
        if (endpoint.find("://") == std::string::npos)
            endpoint.insert(0, useSocks ? "socks5h://" : "http://");
        return endpoint;
    }

    bool AppendList(UniqueCurlSlist& list, const std::string& value)
    {
        if (auto* appended = curl_slist_append(list.get(), value.c_str()))
        {
            list.release();
            list.reset(appended);
            return true;
        }
        return false;
    }

    bool IsValidHeader(const std::string& line)
    {
        const auto colon = line.find(':');
        if (colon == 0 || colon == std::string::npos) return false;
        const std::string_view key(line.data(), colon);
        return std::ranges::all_of(key, [](unsigned char ch) {
            return (ch >= 'a' && ch <= 'z') || (ch >= 'A' && ch <= 'Z') || (ch >= '0' && ch <= '9') ||
                std::string_view("!#$%&'*+-.^_`|~").find(ch) != std::string_view::npos;
        }) && !std::ranges::any_of(line, [](unsigned char ch) { return (ch < ' ' && ch != '\t') || ch == 0x7f; });
    }

    struct CurlCallbacks
    {
        static constexpr size_t MaxHeaderBytes = 256 * 1024;
        web::HttpTransferResult& result;
        const web::HttpTransferCallbacks& callbacks;
        long responseStatus{0};
        size_t headerBytes{0};
        bool headersComplete{false};

        static size_t Header(char* buffer, size_t size, size_t count, void* opaque) noexcept
        {
            try
            {
                auto& context = *static_cast<CurlCallbacks*>(opaque);
                if (size != 0 && count > (MaxHeaderBytes - context.headerBytes) / size) return 0;
                const size_t bytes = size * count;
                if (bytes == 0) return 0;
                context.headerBytes += bytes;
                const std::string_view rawLine(buffer, bytes);
                auto line = Trim(rawLine);
                if (line.starts_with("HTTP/"))
                {
                    context.result.headers.clear();
                    context.responseStatus = 0;
                    context.headersComplete = false;
                    if (const auto sep = line.find(' '); sep != std::string_view::npos)
                    {
                        line.remove_prefix(sep + 1);
                        const auto code = line.substr(0, line.find(' '));
                        long status = 0;
                        if (code.size() == 3)
                        {
                            const auto [end, error] = std::from_chars(code.data(), code.data() + code.size(), status);
                            if (error == std::errc{} && end == code.data() + code.size())
                                context.responseStatus = status;
                        }
                    }
                }
                else if (line.empty())
                    context.headersComplete = true;
                else if (!context.headersComplete) // Never merge trailers into transfer metadata.
                {
                    if (rawLine.starts_with(' ') || rawLine.starts_with('\t'))
                        return 0; // Obsolete folded fields are ambiguous in security-sensitive metadata.
                    if (const auto colon = line.find(':'); colon != std::string_view::npos)
                    {
                        std::string key(Trim(line.substr(0, colon)));
                        std::ranges::transform(key, key.begin(), LowerAscii);
                        const auto value = Trim(line.substr(colon + 1));
                        const auto [it, inserted] = context.result.headers.try_emplace(std::move(key), value);
                        if (!inserted)
                        {
                            if (it->first == "content-range" || it->first == "content-length" ||
                                it->first == "etag" || it->first == "content-encoding")
                                return 0; // Ambiguous framing or representation metadata.
                            if (it->first == "content-disposition")
                                it->second.clear(); // Ambiguous filename; ignore it.
                            else
                                it->second.append(", ").append(value);
                        }
                    }
                }
                return bytes;
            }
            catch (...)
            {
                return 0;
            }
        }

        static size_t Write(char* data, size_t size, size_t count, void* opaque) noexcept
        {
            try
            {
                auto& context = *static_cast<CurlCallbacks*>(opaque);
                if (size != 0 && count > (std::numeric_limits<size_t>::max)() / size) return 0;
                const size_t bytes = size * count;
                if (context.responseStatus != web::HttpStatus::Ok &&
                    context.responseStatus != web::HttpStatus::PartialContent)
                    return bytes; // No error, proxy or redirect body may reach the destination.
                if (!context.headersComplete) return 0;
                return context.callbacks.write(context.responseStatus, context.result.headers,
                                               std::string_view(data, bytes)) ? bytes : 0;
            }
            catch (...)
            {
                return 0;
            }
        }

        static int Progress(void* opaque, curl_off_t dltotal, curl_off_t dlnow,
                            curl_off_t ultotal, curl_off_t ulnow) noexcept
        {
            try
            {
                auto& context = *static_cast<CurlCallbacks*>(opaque);
                return context.callbacks.progress(dltotal, dlnow, ultotal, ulnow);
            }
            catch (...)
            {
                return 1;
            }
        }
    };
}

namespace web
{
    std::string_view HttpStatus::ReasonPhrase(long status) noexcept
    {
        switch (status)
        {
        case Ok: return "OK";
        case 201: return "Created";
        case 202: return "Accepted";
        case 204: return "No Content";
        case PartialContent: return "Partial Content";
        case 301: return "Moved Permanently";
        case 302: return "Found";
        case 303: return "See Other";
        case 304: return "Not Modified";
        case 307: return "Temporary Redirect";
        case 308: return "Permanent Redirect";
        case 400: return "Bad Request";
        case 401: return "Unauthorized";
        case 403: return "Forbidden";
        case NotFound: return "Not Found";
        case 405: return "Method Not Allowed";
        case 408: return "Request Timeout";
        case 409: return "Conflict";
        case 410: return "Gone";
        case 416: return "Range Not Satisfiable";
        case 422: return "Unprocessable Content";
        case 429: return "Too Many Requests";
        case 500: return "Internal Server Error";
        case 501: return "Not Implemented";
        case 502: return "Bad Gateway";
        case 503: return "Service Unavailable";
        case 504: return "Gateway Timeout";
        default: return "Unknown";
        }
    }

    bool IsAllowedBrowserUrl(std::string_view url)
    {
        return IsAllowedDownloadUrl(url);
    }

    bool IsAllowedDownloadUrl(std::string_view url, bool allowLoopbackHttp)
    {
        const auto parsed = ParseUrl(url);
        if (!parsed || UrlPart(parsed.get(), CURLUPART_HOST).empty()) return false;
        const auto scheme = UrlPart(parsed.get(), CURLUPART_SCHEME);
        if (scheme == "https") return true;
#if !defined(NDEBUG) || defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
        if (allowLoopbackHttp && scheme == "http" && IsExplicitLoopback(url)) return true;
#else
        (void)allowLoopbackHttp;
#endif
        return false;
    }

    std::string GetUrlHost(std::string_view url)
    {
        const auto parsed = ParseUrl(url);
        return parsed ? UrlPart(parsed.get(), CURLUPART_HOST) : std::string{};
    }

    std::expected<std::string, std::string> ManifestSignatureUrl(std::string_view url)
    {
        const auto parsed = ParseUrl(url);
        if (!parsed) return std::unexpected("Invalid manifest URL");
        auto path = UrlPart(parsed.get(), CURLUPART_PATH);
        if (path.empty()) return std::unexpected("Missing manifest URL path");
        path.append(".minisig");
        if (curl_url_set(parsed.get(), CURLUPART_PATH, path.c_str(), 0) != CURLUE_OK)
            return std::unexpected("Could not set the manifest signature URL path");
        auto signatureUrl = UrlPart(parsed.get(), CURLUPART_URL, CURLU_GET_EMPTY);
        if (signatureUrl.empty()) return std::unexpected("Could not build the manifest signature URL");
        return signatureUrl;
    }

    std::optional<std::string> DetectSystemProxy(const std::string& targetUrl)
    {
        const auto url = ParseUrl(targetUrl);
        if (!url) return std::nullopt;
        const auto host = Utf8ToWide(UrlPart(url.get(), CURLUPART_HOST));
        const auto scheme = Utf8ToWide(UrlPart(url.get(), CURLUPART_SCHEME));
        const auto hostPort = host + L":" + Utf8ToWide(UrlPart(url.get(), CURLUPART_PORT, CURLU_DEFAULT_PORT));
        ScopedWinHttpIeProxyConfig ieConfig;
        if (!WinHttpGetIEProxyConfigForCurrentUser(&ieConfig)) return std::nullopt;

        if (ieConfig.fAutoDetect || ieConfig.lpszAutoConfigUrl)
        {
            const auto target = Utf8ToWide(targetUrl);
            const UniqueWinHttpHandle session(
                WinHttpOpen(L"Vicius/ProbeProxy", WINHTTP_ACCESS_TYPE_NO_PROXY,
                            WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0),
                WinHttpCloseHandle);
            if (session && !target.empty())
            {
                WINHTTP_AUTOPROXY_OPTIONS options{};
                if (ieConfig.lpszAutoConfigUrl)
                {
                    options.dwFlags |= WINHTTP_AUTOPROXY_CONFIG_URL;
                    options.lpszAutoConfigUrl = ieConfig.lpszAutoConfigUrl;
                }
                if (ieConfig.fAutoDetect)
                {
                    options.dwFlags |= WINHTTP_AUTOPROXY_AUTO_DETECT;
                    options.dwAutoDetectFlags = WINHTTP_AUTO_DETECT_TYPE_DHCP | WINHTTP_AUTO_DETECT_TYPE_DNS_A;
                }
                options.fAutoLogonIfChallenged = FALSE;
                ScopedWinHttpProxyInfo proxy;
                if (WinHttpGetProxyForUrl(session.get(), target.c_str(), &options, &proxy))
                {
                    if (proxy.dwAccessType == WINHTTP_ACCESS_TYPE_NO_PROXY ||
                        BypassesProxy(proxy.lpszProxyBypass, host, hostPort) ||
                        BypassesProxy(ieConfig.lpszProxyBypass, host, hostPort))
                        return std::nullopt;
                    return WinHttpProxyToUrl(proxy.lpszProxy, scheme);
                }
            }
        }
        if (BypassesProxy(ieConfig.lpszProxyBypass, host, hostPort))
            return std::nullopt;
        return WinHttpProxyToUrl(ieConfig.lpszProxy, scheme);
    }

    FailureKind ClassifyTransportError(CURLcode code)
    {
        switch (code)
        {
        case CURLE_OK: return FailureKind::None;
        case CURLE_COULDNT_RESOLVE_HOST:
        case CURLE_COULDNT_RESOLVE_PROXY: return FailureKind::DnsFailure;
        case CURLE_COULDNT_CONNECT: return FailureKind::ConnectionRefused;
        case CURLE_OPERATION_TIMEDOUT: return FailureKind::Timeout;
        case CURLE_SSL_CONNECT_ERROR:
        case CURLE_PEER_FAILED_VERIFICATION:
        case CURLE_SSL_CERTPROBLEM:
        case CURLE_SSL_CIPHER:
        case CURLE_SSL_CACERT_BADFILE:
        case CURLE_SSL_ISSUER_ERROR:
        case CURLE_SSL_CRL_BADFILE:
        case CURLE_SSL_PINNEDPUBKEYNOTMATCH:
        case CURLE_SSL_INVALIDCERTSTATUS:
        case CURLE_SSL_CLIENTCERT: return FailureKind::TlsError;
        default: return FailureKind::Other;
        }
    }

    std::expected<void, std::string> RestrictRedirectProtocols(CURL* handle)
    {
        if (const auto rc = curl_easy_setopt(handle, CURLOPT_REDIR_PROTOCOLS_STR, "https"); rc != CURLE_OK)
            return std::unexpected(std::format("CURLOPT_REDIR_PROTOCOLS_STR failed: {}", curl_easy_strerror(rc)));
        return {};
    }

    std::expected<HttpTransferResult, HttpError> StreamHttpGet(
        const std::string& url, const HttpGetOptions& opts, const HttpTransferCallbacks& callbacks)
    {
        if (!IsAllowedDownloadUrl(url, opts.allowLoopbackHttp))
            return std::unexpected(HttpError{CURLE_URL_MALFORMAT, "Disallowed HTTP request URL"});
        const bool isLoopbackHttp = !IsAllowedDownloadUrl(url);
        if (!isLoopbackHttp && !opts.dohUrl.empty() && !IsAllowedDownloadUrl(opts.dohUrl))
            return std::unexpected(HttpError{CURLE_URL_MALFORMAT, "Disallowed DNS-over-HTTPS URL"});
        if (!callbacks.write || std::ranges::any_of(opts.userAgent, [](unsigned char ch) { return ch < ' ' || ch == 0x7f; }))
            return std::unexpected(HttpError{CURLE_BAD_FUNCTION_ARGUMENT, "Invalid HTTP request options"});

        UniqueCurlSlist headers(nullptr, curl_slist_free_all), resolve(nullptr, curl_slist_free_all);
        for (const auto& line : opts.headers)
        {
            if (!IsValidHeader(line))
                return std::unexpected(HttpError{CURLE_BAD_FUNCTION_ARGUMENT, "Invalid HTTP request header"});
            if (!AppendList(headers, line))
                return std::unexpected(HttpError{CURLE_OUT_OF_MEMORY, "Could not allocate HTTP request headers"});
        }
        if (!isLoopbackHttp)
        {
            for (const auto& line : opts.resolveHosts)
            {
                if (!AppendList(resolve, line))
                    return std::unexpected(HttpError{CURLE_OUT_OF_MEMORY, "Could not allocate DNS pins"});
            }
        }
        HttpTransferResult result;
        CurlCallbacks context{result, callbacks};
        const std::unique_ptr<CURL, decltype(&curl_easy_cleanup)> handle(curl_easy_init(), curl_easy_cleanup);
        if (!handle)
            return std::unexpected(HttpError{CURLE_FAILED_INIT, "Could not initialize HTTP request"});

#define SET_CURL(option, value)                                                                           \
        do {                                                                                              \
            if (const auto rc = curl_easy_setopt(handle.get(), option, value); rc != CURLE_OK)              \
                return std::unexpected(HttpError{rc, std::format(#option " failed: {}", curl_easy_strerror(rc))}); \
        } while (false)

        SET_CURL(CURLOPT_URL, url.c_str());
        SET_CURL(CURLOPT_PROTOCOLS_STR, isLoopbackHttp ? "http,https" : "https");
        SET_CURL(CURLOPT_REDIR_PROTOCOLS_STR, "https");
        SET_CURL(CURLOPT_DISALLOW_USERNAME_IN_URL, 1L);
        SET_CURL(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
        SET_CURL(CURLOPT_SSL_VERIFYPEER, 1L);
        SET_CURL(CURLOPT_SSL_VERIFYHOST, 2L);
        SET_CURL(CURLOPT_PROXY_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2));
        SET_CURL(CURLOPT_PROXY_SSL_VERIFYPEER, 1L);
        SET_CURL(CURLOPT_PROXY_SSL_VERIFYHOST, 2L);
        SET_CURL(CURLOPT_FOLLOWLOCATION, opts.maxRedirects > 0 ? 1L : 0L);
        SET_CURL(CURLOPT_MAXREDIRS, opts.maxRedirects);
        SET_CURL(CURLOPT_NOSIGNAL, 1L);
        SET_CURL(CURLOPT_CONNECTTIMEOUT, opts.connectTimeoutSecs);
        SET_CURL(CURLOPT_TIMEOUT, opts.totalTimeoutSecs);
        SET_CURL(CURLOPT_SUPPRESS_CONNECT_HEADERS, 1L);
        SET_CURL(CURLOPT_HEADEROPT, static_cast<long>(CURLHEADER_SEPARATE));
        if (opts.timeoutSecs > 0)
        {
            SET_CURL(CURLOPT_LOW_SPEED_LIMIT, 1L);
            SET_CURL(CURLOPT_LOW_SPEED_TIME, opts.timeoutSecs);
        }
        if (isLoopbackHttp)
            SET_CURL(CURLOPT_PROXY, "");
        else
        {
            if (opts.proxy)
            {
                SET_CURL(CURLOPT_PROXY, opts.proxy->c_str());
                SET_CURL(CURLOPT_NOPROXY, "");
            }
            if (!opts.dohUrl.empty())
            {
                SET_CURL(CURLOPT_DOH_URL, opts.dohUrl.c_str());
                SET_CURL(CURLOPT_DOH_SSL_VERIFYPEER, 1L);
                SET_CURL(CURLOPT_DOH_SSL_VERIFYHOST, 2L);
            }
        }
        SET_CURL(CURLOPT_IPRESOLVE, opts.ipResolve);
        if (!opts.userAgent.empty()) SET_CURL(CURLOPT_USERAGENT, opts.userAgent.c_str());
        if (headers) SET_CURL(CURLOPT_HTTPHEADER, headers.get());
        if (resolve) SET_CURL(CURLOPT_RESOLVE, resolve.get());
        if (!callbacks.range.empty()) SET_CURL(CURLOPT_RANGE, callbacks.range.c_str());
        if (callbacks.maxTransferBytes) SET_CURL(CURLOPT_MAXFILESIZE_LARGE, *callbacks.maxTransferBytes);
        SET_CURL(CURLOPT_HEADERFUNCTION, &CurlCallbacks::Header);
        SET_CURL(CURLOPT_HEADERDATA, &context);
        SET_CURL(CURLOPT_WRITEFUNCTION, &CurlCallbacks::Write);
        SET_CURL(CURLOPT_WRITEDATA, &context);
        if (callbacks.progress)
        {
            SET_CURL(CURLOPT_NOPROGRESS, 0L);
            SET_CURL(CURLOPT_XFERINFOFUNCTION, &CurlCallbacks::Progress);
            SET_CURL(CURLOPT_XFERINFODATA, &context);
        }
#undef SET_CURL

        result.transferCode = curl_easy_perform(handle.get());
        if (const auto rc = curl_easy_getinfo(handle.get(), CURLINFO_RESPONSE_CODE, &result.httpCode); rc != CURLE_OK)
            return std::unexpected(HttpError{rc, "Could not read the HTTP response status"});
        if (const auto rc = curl_easy_getinfo(handle.get(), CURLINFO_REDIRECT_COUNT, &result.redirectCount); rc != CURLE_OK)
            return std::unexpected(HttpError{rc, "Could not read the HTTP redirect count"});
        return result;
    }

    std::expected<HttpResult, HttpError> HttpGet(const std::string& url, const HttpGetOptions& opts)
    {
        HttpResult result;
        bool limitExceeded = false;
        auto transfer = StreamHttpGet(url, opts, {
            .write = [&](long, const HttpHeaders&, std::string_view bytes) {
                if (bytes.size() > opts.maxBodyBytes - result.body.size())
                {
                    limitExceeded = true;
                    return false;
                }
                result.body.append(bytes);
                return true;
            },
            .maxTransferBytes = static_cast<curl_off_t>(std::min<uint64_t>(
                opts.maxBodyBytes, static_cast<uint64_t>((std::numeric_limits<curl_off_t>::max)()))),
        });
        if (!transfer) return std::unexpected(transfer.error());
        if (limitExceeded || transfer->transferCode == CURLE_FILESIZE_EXCEEDED)
            return std::unexpected(HttpError{CURLE_FILESIZE_EXCEEDED, "HTTP response exceeded the size limit"});
        if (transfer->transferCode != CURLE_OK)
            return std::unexpected(HttpError{transfer->transferCode, curl_easy_strerror(transfer->transferCode)});
        if (transfer->httpCode == 0)
            return std::unexpected(HttpError{CURLE_GOT_NOTHING, "Request completed without an HTTP status"});
        result.httpCode = transfer->httpCode;
        result.headers = std::move(transfer->headers);
        return result;
    }
}
