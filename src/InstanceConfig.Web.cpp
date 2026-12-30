#include "pch.h"
#include "Http.h"
#include "Util.h"
#include "SetupPayload.h"
#include "UpdateTrustPolicy.h"
#include "InstanceConfig.hpp"

#include <charconv>
#include <limits>
#include <string_view>
#include <thread>

namespace
{
    namespace fs = std::filesystem;

    std::string_view Trim(std::string_view value)
    {
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        return value;
    }

    std::string_view Header(const web::HttpHeaders& headers, const char* name)
    {
        if (const auto it = headers.find(name); it != headers.end()) return it->second;
        return {};
    }

    std::optional<uint64_t> ParseSize(std::string_view data)
    {
        if (data.empty()) return std::nullopt;
        uint64_t value = 0;
        const auto [end, error] = std::from_chars(data.data(), data.data() + data.size(), value);
        if (error != std::errc{} || end != data.data() + data.size()) return std::nullopt;
        return value;
    }

    struct ContentRange
    {
        uint64_t start, end, total;
    };

    std::optional<ContentRange> ParseContentRange(std::string_view data)
    {
        if (!data.starts_with("bytes ")) return std::nullopt;
        data.remove_prefix(6);
        const auto dash = data.find('-');
        const auto slash = data.find('/');
        if (dash == std::string_view::npos || slash == std::string_view::npos || slash <= dash)
            return std::nullopt;
        const auto start = ParseSize(data.substr(0, dash));
        const auto end = ParseSize(data.substr(dash + 1, slash - dash - 1));
        const auto total = ParseSize(data.substr(slash + 1));
        if (!start || !end || !total || *start > *end || *end >= *total)
            return std::nullopt;
        return ContentRange{*start, *end, *total};
    }

    std::string_view StrongETag(std::string_view value)
    {
        if (value.size() < 2 || value.front() != '"' || value.back() != '"' ||
            std::ranges::any_of(value.substr(1, value.size() - 2),
                [](unsigned char ch) { return ch <= ' ' || ch == 0x7f || ch == '"'; }))
            return {};
        return value;
    }

    bool EqualWindowsName(std::wstring_view left, std::wstring_view right)
    {
        return CompareStringOrdinal(left.data(), static_cast<int>(left.size()), right.data(),
                                    static_cast<int>(right.size()), TRUE) == CSTR_EQUAL;
    }

    std::optional<fs::path> SanitizeAttachmentName(std::string_view name)
    {
        if (name.size() >= 2 && name.front() == '"' && name.back() == '"')
            name = name.substr(1, name.size() - 2);
        if (name.empty() || name.size() > 1020 || name.back() == '.' || name.back() == ' ' ||
            std::ranges::any_of(name, [](unsigned char ch) {
                return ch < ' ' || ch == 0x7f || std::string_view("/\\:<>\"|?*").find(ch) != std::string_view::npos;
            }))
            return std::nullopt;

        wchar_t wideName[255];
        const auto length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, name.data(),
                                                static_cast<int>(name.size()), wideName, 255);
        if (length <= 0) return std::nullopt;
        const std::wstring_view filename(wideName, length);
        if (std::ranges::any_of(filename, [](wchar_t ch) { return ch >= 0x80 && ch <= 0x9f; }))
            return std::nullopt;
        auto stem = filename.substr(0, filename.find('.'));
        while (!stem.empty() && stem.back() == ' ') stem.remove_suffix(1);
        for (const std::wstring_view reserved : {L"CON", L"PRN", L"AUX", L"NUL", L"CLOCK$", L"CONIN$", L"CONOUT$"})
        {
            if (EqualWindowsName(stem, reserved)) return std::nullopt;
        }
        if (stem.size() == 4 && (EqualWindowsName(stem.substr(0, 3), L"COM") ||
                                 EqualWindowsName(stem.substr(0, 3), L"LPT")) &&
            std::wstring_view(L"0123456789\u00B9\u00B2\u00B3").find(stem.back()) != std::wstring_view::npos)
            return std::nullopt;
        return fs::path(filename);
    }

    std::optional<fs::path> AttachmentName(std::string_view disposition)
    {
        // Parse each semicolon-delimited parameter, without splitting quoted names.
        std::optional<std::string_view> filename;
        bool quoted = false, escaped = false, isParameter = false;
        size_t start = 0;
        for (size_t i = 0; i <= disposition.size(); ++i)
        {
            const char ch = i == disposition.size() ? ';' : disposition[i];
            if (escaped)
                escaped = false;
            else if (quoted && ch == '\\')
                escaped = true;
            else if (ch == '"')
                quoted = !quoted;
            else if (!quoted && ch == ';')
            {
                const auto param = Trim(disposition.substr(start, i - start));
                if (isParameter)
                {
                    if (const auto eq = param.find('='); eq != std::string_view::npos)
                    {
                        auto key = std::string(Trim(param.substr(0, eq)));
                        std::ranges::transform(key, key.begin(), [](unsigned char c) { return static_cast<char>(std::tolower(c)); });
                        if (key == "filename")
                        {
                            if (filename) return std::nullopt;
                            filename = Trim(param.substr(eq + 1));
                        }
                    }
                }
                isParameter = true;
                start = i + 1;
            }
        }
        return !quoted && !escaped && filename ? SanitizeAttachmentName(*filename) : std::nullopt;
    }

    bool IsWithin(const fs::path& path, const fs::path& root)
    {
        auto part = path.begin();
        for (const auto& parent : root)
        {
            if (part == path.end() || !EqualWindowsName(part->native(), parent.native())) return false;
            ++part;
        }
        return true;
    }

    std::expected<fs::path, std::string> CreateStagingDirectory(const fs::path& configured)
    {
        std::error_code ec;
        auto temporaryRoot = fs::temp_directory_path(ec);
        const auto isLocalDrivePath = [](const fs::path& path) {
            std::wstring_view native = path.native();
            if (native.starts_with(LR"(\\?\)")) native.remove_prefix(4);
            return native.size() >= 3 && native[1] == L':' && (native[2] == L'\\' || native[2] == L'/') &&
                ((native[0] >= L'A' && native[0] <= L'Z') || (native[0] >= L'a' && native[0] <= L'z'));
        };
        if (ec || !isLocalDrivePath(temporaryRoot))
            return std::unexpected("Could not resolve a local user temporary directory");
        temporaryRoot = fs::canonical(temporaryRoot, ec);
        if (ec || !isLocalDrivePath(temporaryRoot))
            return std::unexpected("Could not resolve the user temporary directory");

        auto parent = temporaryRoot;
        if (isLocalDrivePath(configured))
        {
            const auto candidate = fs::weakly_canonical(configured, ec);
            if (!ec && candidate.is_absolute() && IsWithin(candidate, temporaryRoot))
            {
                fs::create_directories(candidate, ec);
                if (!ec)
                {
                    const auto canonical = fs::canonical(candidate, ec);
                    if (!ec && IsWithin(canonical, temporaryRoot)) parent = canonical;
                }
            }
            if (parent == temporaryRoot)
                spdlog::debug("Using the user temporary directory for staging");
        }

        // Create the directory atomically. Never reuse an existing name (or a junction).
        for (int attempt = 0; attempt < 4; ++attempt)
        {
            GUID id{};
            wchar_t name[39]{};
            if (FAILED(CoCreateGuid(&id)) || StringFromGUID2(id, name, 39) != 39)
                return std::unexpected("Could not generate a unique download directory name");
            auto path = parent / (std::wstring(L"Vicius-") + name);
            if (CreateDirectoryW(path.c_str(), nullptr)) return path;
            if (const auto error = GetLastError(); error != ERROR_ALREADY_EXISTS)
                return std::unexpected(std::format("Could not create the download staging directory: {}",
                                                   winapi::GetLastErrorStdStr(error)));
        }
        return std::unexpected("Could not reserve a unique download staging directory");
    }

    void WaitBetweenAttempts(const std::atomic_bool* cancelled = nullptr)
    {
        thread_local std::mt19937_64 random{std::random_device{}()};
        const auto delay = std::chrono::milliseconds(std::uniform_int_distribution<int>{1000, 5000}(random));
        const auto deadline = std::chrono::steady_clock::now() + delay;
        do
        {
            if (cancelled && cancelled->load(std::memory_order_relaxed)) return;
            std::this_thread::sleep_until(std::min(deadline, std::chrono::steady_clock::now() + std::chrono::milliseconds(50)));
        } while (std::chrono::steady_clock::now() < deadline);
    }
}

std::list<std::string> models::InstanceConfig::BuildCommonHeaders() const
{
    std::list<std::string> lines;

#if !defined(NV_FLAGS_NO_VENDOR_HEADERS)
    lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-Manufacturer: {}", manufacturer));
    lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-Product: {}", product));
    lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-Version: {}", appVersion.str()));
    if (!channel.empty())
        lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-Channel: {}", channel));

#if defined(_M_AMD64)
    lines.push_back("X-" NV_HTTP_HEADERS_NAME "-Process-Architecture: x64");
#elif defined(_M_ARM64)
    lines.push_back("X-" NV_HTTP_HEADERS_NAME "-Process-Architecture: arm64");
#else
    lines.push_back("X-" NV_HTTP_HEADERS_NAME "-Process-Architecture: x86");
#endif

    const SYSTEM_INFO si = nefarius::winapi::SafeGetNativeSystemInfo();
    std::string arch;
    switch (si.wProcessorArchitecture)
    {
        case PROCESSOR_ARCHITECTURE_AMD64: arch = "x64"; break;
        case PROCESSOR_ARCHITECTURE_ARM64: arch = "arm64"; break;
        case PROCESSOR_ARCHITECTURE_INTEL: arch = "x86"; break;
        default:                           arch = "<unknown>"; break;
    }
    lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-OS-Architecture: {}", arch));

    for (const auto& [key, value] : additionalHeaders)
        lines.push_back(std::format("X-" NV_HTTP_HEADERS_NAME "-{}: {}", key, value));
#endif
    return lines;
}

web::HttpGetOptions models::InstanceConfig::BuildBaseHttpOptions(const std::string& targetUrl) const
{
    web::HttpGetOptions opts;
    opts.allowLoopbackHttp = true;
    opts.proxy = std::string{}; // Explicit direct; libcurl must not override Windows bypass via the environment.
    if (!web::IsAllowedDownloadUrl(targetUrl)) return opts; // Loopback HTTP uses no proxy or DNS overrides.

    switch (network ? network->proxyMode : ProxyMode::System)
    {
        case ProxyMode::None:
            break;
        case ProxyMode::Manual:
            if (network) opts.proxy = network->proxyUrl;
            break;
        case ProxyMode::System:
        default:
            if (auto proxy = web::DetectSystemProxy(targetUrl)) opts.proxy = std::move(proxy);
            break;
    }

    if (network)
    {
        opts.dohUrl = network->dohUrl;
        switch (network->ipFamily)
        {
            case IpFamily::V4: opts.ipResolve = CURL_IPRESOLVE_V4; break;
            case IpFamily::V6: opts.ipResolve = CURL_IPRESOLVE_V6; break;
            default: break;
        }
        for (const auto& pin : network->pinnedHosts)
        {
            if (!pin.host.empty() && !pin.address.empty())
                opts.resolveHosts.push_back(pin.ToCurlResolveEntry());
        }
    }
    return opts;
}

std::expected<int, std::string> models::InstanceConfig::DownloadRelease(curl_progress_callback progressFn, const int releaseIndex)
{
    if (releaseIndex < 0 || static_cast<size_t>(releaseIndex) >= remote.releases.size())
        return std::unexpected("Invalid release selected for download");
    const auto cancelled = [this] { return abortDownloadRequested.load(std::memory_order_relaxed); };
    if (cancelled()) return std::unexpected("Download cancelled.");

    fs::path configured;
    if (!merged.downloadLocation.input.empty())
    {
        const auto rendered = RenderInjaTemplate(merged.downloadLocation.input, merged.downloadLocation.data);
        if (!rendered) return std::unexpected(std::format("Invalid download location template: {}", rendered.error()));
        if (rendered->find('\0') != std::string::npos)
            return std::unexpected("Invalid NUL character in the configured download location");
        configured = fs::path(std::u8string(rendered->begin(), rendered->end()));
    }
    const auto staging = CreateStagingDirectory(configured);
    if (!staging) return std::unexpected(staging.error());
    bool published = false;
    const auto cleanup = sg::make_scope_guard([&]() noexcept {
        if (!published)
        {
            std::error_code ignored;
            fs::remove_all(*staging, ignored);
        }
    });

    auto& release = remote.releases[releaseIndex];
    std::vector<std::string_view> urls{release.downloadUrl};
    if (release.mirrorUrls) urls.insert(urls.end(), release.mirrorUrls->begin(), release.mirrorUrls->end());
    const std::optional<uint64_t> configuredSize = release.downloadSize;
    if (configuredSize && *configuredSize > static_cast<uint64_t>((std::numeric_limits<curl_off_t>::max)()))
        return std::unexpected("Release download size exceeds the supported range");
    std::string failure = "No allowed download URL is available";

    for (size_t urlIndex = 0; urlIndex < urls.size(); ++urlIndex)
    {
        if (cancelled()) return std::unexpected("Download cancelled.");
        const auto candidate = urls[urlIndex];
        if (!web::IsAllowedDownloadUrl(candidate, true)) continue;
        if (urlIndex != 0)
            spdlog::warn("Switching to mirror URL ({}/{})", urlIndex + 1, urls.size());
        const std::string url(candidate);
        auto opts = BuildBaseHttpOptions(url);
        opts.userAgent = std::format("{}/{}", appFilename, appVersion.str());
        opts.headers = BuildCommonHeaders();
        opts.headers.push_back("Accept-Encoding: identity");
        opts.timeoutSecs = MAX_TIMEOUT_SECS;
        opts.maxRedirects = MAX_REDIRECTS;
        const auto extension = setuppayload::ExtensionFromUrl(candidate).value_or("tmp");
        // The partial file never has an installer extension and is never published.
        const auto partial = *staging / L"download.part";
        uint64_t offset = 0;
        std::string validator;
        std::optional<uint64_t> representationSize;
        std::optional<fs::path> attachment;

        for (int attempt = 0; attempt < MAX_RETRY_COUNT; ++attempt)
        {
            if (cancelled()) return std::unexpected("Download cancelled.");
            const bool resuming = offset != 0;
            std::ofstream output(partial, std::ios::binary | (resuming ? std::ios::app : std::ios::trunc));
            if (!output) return std::unexpected("Could not open the staged download for writing");

            auto attemptOpts = opts;
            web::HttpTransferCallbacks callbacks;
            if (resuming)
            {
                // Never append bytes from a different URL/representation. If a CDN starts
                // redirecting, restart the full download and follow the redirect normally.
                attemptOpts.maxRedirects = 0;
                attemptOpts.headers.push_back("If-Range: " + validator);
                callbacks.range = std::format("{}-", offset);
            }
            uint64_t written = 0;
            bool accepted = false, invalidResponse = false, writeError = false, wasCancelled = false;
            std::optional<uint64_t> responseBytes;
            std::optional<uint64_t> total;
            std::string etag;
            callbacks.progress = [&](curl_off_t dltotal, curl_off_t dlnow, curl_off_t ultotal, curl_off_t ulnow) {
                wasCancelled = cancelled() || (progressFn && progressFn(
                    nullptr, dltotal ? static_cast<double>(offset) + static_cast<double>(dltotal) : 0.0,
                    static_cast<double>(offset) + static_cast<double>(dlnow),
                    static_cast<double>(ultotal), static_cast<double>(ulnow)) != 0);
                return wasCancelled ? 1 : 0;
            };
            const auto rejectResponse = [&] {
                invalidResponse = true;
                return false;
            };
            callbacks.write = [&](long status, const web::HttpHeaders& headers, std::string_view bytes) {
                if (cancelled()) return false;
                if (!accepted)
                {
                    const auto encoding = Header(headers, "content-encoding");
                    etag = StrongETag(Header(headers, "etag"));
                    const auto length = Header(headers, "content-length");
                    responseBytes = ParseSize(length);
                    if ((!encoding.empty() && _stricmp(std::string(encoding).c_str(), "identity") != 0) ||
                        (headers.contains("content-length") && !responseBytes))
                        return rejectResponse();

                    if (resuming)
                    {
                        const auto range = ParseContentRange(Header(headers, "content-range"));
                        if (status != 206 || !range || range->start != offset ||
                            etag != validator || (representationSize && range->total != *representationSize))
                            return rejectResponse();
                        total = range->total;
                        const auto rangeBytes = range->end - range->start + 1;
                        if (responseBytes && *responseBytes != rangeBytes) return rejectResponse();
                        responseBytes = rangeBytes;
                    }
                    else
                    {
                        if (status != 200 || headers.contains("content-range")) return rejectResponse();
                        total = responseBytes;
                    }
                    if (configuredSize && total && *total != *configuredSize) return rejectResponse();
                    if (const auto disposition = Header(headers, "content-disposition"); !disposition.empty())
                    {
                        if (auto name = AttachmentName(disposition)) attachment = std::move(name);
                        else if (disposition.size() >= 10 && _strnicmp(disposition.data(), "attachment", 10) == 0)
                            spdlog::warn("Rejecting Content-Disposition filename: expected a safe Windows basename");
                    }
                    accepted = true;
                }
                if ((responseBytes && bytes.size() > *responseBytes - written) ||
                    bytes.size() > configuredSize.value_or(static_cast<uint64_t>((std::numeric_limits<curl_off_t>::max)())) - offset - written)
                    return rejectResponse();
                output.write(bytes.data(), static_cast<std::streamsize>(bytes.size()));
                if (!output)
                {
                    writeError = true;
                    return false;
                }
                written += bytes.size();
                return true;
            };

            const auto transfer = web::StreamHttpGet(url, attemptOpts, callbacks);
            output.close();
            if (wasCancelled || cancelled()) return std::unexpected("Download cancelled.");
            if (writeError || !output) return std::unexpected("Could not write or close the staged download");
            if (!transfer)
            {
                failure = transfer.error().message;
                break;
            }

            const auto size = offset + written;
            const auto expectedTotal = configuredSize ? configuredSize : total;
            const bool complete = accepted && !invalidResponse && size > 0 &&
                (!responseBytes || written == *responseBytes) && (!expectedTotal || size == *expectedTotal);
            if (transfer->transferCode == CURLE_OK && complete)
            {
                auto finalPath = *staging / fs::path("payload." + extension);
                if (attachment && !EqualWindowsName(partial.filename().native(), attachment->native()))
                    finalPath = *staging / *attachment;
                if (!MoveFileW(partial.c_str(), finalPath.c_str()))
                {
                    finalPath = *staging / fs::path("payload." + extension);
                    if (!MoveFileW(partial.c_str(), finalPath.c_str()))
                        return std::unexpected("Could not publish the staged download");
                }

                if (!release.localTempFilePath.empty())
                {
                    std::error_code ec;
                    fs::remove(release.localTempFilePath, ec);
                    if (ec) return std::unexpected("Could not remove the previous staged download");
                    fs::remove(release.localTempFilePath.parent_path(), ec);
                }
                release.localTempFilePath = std::move(finalPath);
                published = true;
                const auto displayPath = release.localTempFilePath.u8string();
                spdlog::debug("tempFile = {}", std::string(displayPath.begin(), displayPath.end()));
                return web::HttpStatus::Ok;
            }

            const long status = transfer->httpCode;
            if (status == web::HttpStatus::NotFound)
            {
                failure = "HTTP 404: Not Found";
                break;
            }
            if (transfer->transferCode == CURLE_UNSUPPORTED_PROTOCOL)
                failure = curl_easy_strerror(transfer->transferCode);
            else if (status != 0 && status != 200 && status != 206)
                failure = std::format("HTTP {}: {}", status, web::HttpStatus::ReasonPhrase(status));
            else if (invalidResponse || transfer->transferCode == CURLE_OK)
                failure = "Download returned an invalid or incomplete response";
            else
                failure = curl_easy_strerror(transfer->transferCode);

            // A retry can resume only a validated partial response, with the same strong
            // validator and ranged metadata. Keep it across transient error responses, but
            // discard it when the origin ignores/refuses Range or changes its representation.
            const bool rangeRejected = resuming && (status == 200 || status == 416 ||
                                                    (status >= 300 && status < 400) || invalidResponse);
            const auto code = transfer->transferCode;
            const bool recoverable = code == CURLE_OK || code == CURLE_PARTIAL_FILE ||
                code == CURLE_RECV_ERROR || code == CURLE_OPERATION_TIMEDOUT;
            if (accepted && !invalidResponse && recoverable && transfer->redirectCount == 0 && !etag.empty() &&
                !complete && size > 0 && (!expectedTotal || size < *expectedTotal))
            {
                validator = etag;
                representationSize = total;
                offset = size;
            }
            else if (!resuming || rangeRejected || accepted || status == 206)
            {
                offset = 0;
                validator.clear();
                representationSize.reset();
                attachment.reset();
            }
            if (transfer->transferCode == CURLE_OPERATION_TIMEDOUT)
                opts.timeoutSecs = std::min(opts.timeoutSecs * 2, static_cast<long>(MAX_TIMEOUT_SECS_TOTAL));
            if (transfer->transferCode == CURLE_UNSUPPORTED_PROTOCOL) break;

            if (attempt + 1 < MAX_RETRY_COUNT && !rangeRejected)
                WaitBetweenAttempts(&abortDownloadRequested);
        }
        spdlog::warn("Release download candidate failed: {}", failure);
    }
    return std::unexpected(failure);
}

std::expected<void, models::UpdaterFailure> models::InstanceConfig::RequestUpdateInfo()
{
    const auto serverFailure = [](std::string message) {
        return std::unexpected(UpdaterFailure{NV_E_SERVER_RESPONSE, std::move(message)});
    };
    const auto ua = std::format("{}/{}", appFilename, appVersion.str());
    std::vector<std::string> urls{updateRequestUrl};
    urls.insert(urls.end(), fallbackUpdateRequestUrls.begin(), fallbackUpdateRequestUrls.end());
    std::string failure = "No allowed update server URL could be reached";
#if defined(NV_MANIFEST_PUBLIC_KEY)
    std::optional<UpdaterFailure> missingSignature;
#endif

    for (size_t i = 0; i < urls.size(); ++i)
    {
        const auto& requestUrl = urls[i];
        if (!web::IsAllowedDownloadUrl(requestUrl, true))
        {
            failure = "Update server URL is not allowed; an HTTPS URL is required";
            continue;
        }

        spdlog::info("Requesting update info from {} ({}/{})", requestUrl, i + 1, urls.size());
        auto opts = BuildBaseHttpOptions(requestUrl);
        opts.userAgent = ua;
        opts.headers = BuildCommonHeaders();
        opts.headers.push_front("Accept: application/json");
        opts.timeoutSecs = MAX_TIMEOUT_SECS;
        opts.maxRedirects = MAX_REDIRECTS;
        bool dnsRecoveryAttempted = false;

        for (int retries = 5; retries > 0; --retries)
        {
            auto result = web::HttpGet(requestUrl, opts);
            if (!result)
            {
                failure = result.error().message;
                const auto kind = web::ClassifyTransportError(result.error().code);
                if (kind == web::FailureKind::DnsFailure && network &&
                    !dnsRecoveryAttempted && web::IsAllowedDownloadUrl(requestUrl))
                {
                    const auto host = web::GetUrlHost(requestUrl);
                    const bool pinned = std::ranges::any_of(network->pinnedHosts, [&](const PinnedHost& pin) {
                        return _stricmp(host.c_str(), pin.host.c_str()) == 0;
                    });
                    if (pinned || !network->dohUrl.empty())
                    {
                        dnsRecoveryAttempted = true;
                        spdlog::warn("DNS resolution failed; retrying with DoH/pinned-IP recovery");
                        if (opts.dohUrl.empty()) opts.dohUrl = "https://cloudflare-dns.com/dns-query";
                        continue;
                    }
                }
                if (kind == web::FailureKind::ConnectionRefused || kind == web::FailureKind::TlsError)
                    retries = std::min(retries, 2);
                else if (kind == web::FailureKind::Timeout)
                    opts.timeoutSecs = std::min(std::lround(opts.timeoutSecs * 1.5), 900L);
                else if (result.error().code == CURLE_BAD_FUNCTION_ARGUMENT ||
                         result.error().code == CURLE_URL_MALFORMAT ||
                         result.error().code == CURLE_FILESIZE_EXCEEDED)
                    break;
                else if (retries > 1)
                    WaitBetweenAttempts();
                continue;
            }

            if (result->httpCode != web::HttpStatus::Ok)
            {
                failure = std::format("HTTP {} {}", result->httpCode, web::HttpStatus::ReasonPhrase(result->httpCode));
                if (result->httpCode == web::HttpStatus::NotFound) break;
                if (retries > 1) WaitBetweenAttempts();
                continue;
            }

            try
            {
                bool manifestSignatureVerified = false;
#if defined(NV_MANIFEST_PUBLIC_KEY)
                const auto sidecar = web::ManifestSignatureUrl(requestUrl);
                if (!sidecar)
                    return std::unexpected(UpdaterFailure{NV_E_MANIFEST_SIGNATURE_INVALID, sidecar.error()});
                auto sigOpts = opts;
                sigOpts.headers = BuildCommonHeaders();
                sigOpts.timeoutSecs = MAX_TIMEOUT_SECS;
                sigOpts.maxBodyBytes = 16 * 1024;
                const auto signature = web::HttpGet(*sidecar, sigOpts);
                if (!signature || signature->httpCode != web::HttpStatus::Ok || signature->body.empty())
                {
                    failure = "Manifest signature (.minisig) could not be fetched. Update blocked because NV_MANIFEST_PUBLIC_KEY is configured.";
                    missingSignature = UpdaterFailure{NV_E_MANIFEST_SIGNATURE_INVALID, failure};
                    break; // A configured fallback may have a working sidecar.
                }
                const auto verified = VerifyManifestSignature(result->body, signature->body);
                if (!verified)
                    return std::unexpected(UpdaterFailure{NV_E_MANIFEST_SIGNATURE_INVALID,
                        std::format("Manifest signature invalid: {}", verified.error())});
                missingSignature.reset();
                manifestSignatureVerified = true;
                spdlog::info("Manifest signature verified successfully");
#endif

                const auto reply = json::parse(result->body);
                auto response = reply.get<UpdateResponse>();
                std::erase_if(response.releases, [](const UpdateRelease& release) { return release.disabled.value_or(false); });
                std::ranges::sort(response.releases, [](const UpdateRelease& lhs, const UpdateRelease& rhs) {
                    return util::CompareVersions(lhs.GetSemVersion(), rhs.GetSemVersion()) > 0;
                });

                const bool allowSignaturePolicyOverride = updatetrust::AllowsRemoteOverrides(
                    manifestSignatureVerified, strictVerification, authority == Authority::Local);
                for (auto& release : response.releases)
                {
                    if (!web::IsAllowedDownloadUrl(release.downloadUrl, true))
                        return serverFailure(std::format("Release '{}' uses a disallowed download URL; HTTPS is required.", release.name));
                    if (release.mirrorUrls && !std::ranges::all_of(*release.mirrorUrls, [](const std::string& url) {
                        return web::IsAllowedDownloadUrl(url, true);
                    }))
                        return serverFailure(std::format("Release '{}' uses a disallowed mirror URL; HTTPS is required.", release.name));
                    if (!allowSignaturePolicyOverride)
                    {
                        release.signature.reset();
                        release.signaturePolicy.reset();
                        release.signatureStrategy.reset();
                    }
                }

                if (response.instance)
                {
                    const auto& instance = *response.instance;
                    if (instance.latestUrl && !web::IsAllowedDownloadUrl(*instance.latestUrl, true))
                        return serverFailure("The self-updater URL (instance.latestUrl) is not allowed; HTTPS is required.");
                    if (instance.latestMirrorUrls && !std::ranges::all_of(*instance.latestMirrorUrls, [](const std::string& url) {
                        return web::IsAllowedDownloadUrl(url, true);
                    }))
                        return serverFailure("An instance.latestMirrorUrl is not allowed; HTTPS is required.");
                }

                auto nextMerged = merged;
                if (authority != Authority::Local && response.shared)
                {
                    const auto& shared = *response.shared;
                    if (shared.windowTitle) nextMerged.windowTitle = *shared.windowTitle;
                    if (shared.productName) nextMerged.productName = *shared.productName;
                    if (!forceLocalVersion)
                    {
                        if (shared.detectionMethod) nextMerged.detectionMethod = *shared.detectionMethod;
                        if (shared.detection) nextMerged.detection = *shared.detection;
                    }
                    if (shared.installationErrorUrl) nextMerged.installationErrorUrl = *shared.installationErrorUrl;
                    if (shared.downloadLocation) nextMerged.downloadLocation = *shared.downloadLocation;
                    if (shared.runAsTemporaryCopy) nextMerged.runAsTemporaryCopy = *shared.runAsTemporaryCopy;
                    if (allowSignaturePolicyOverride)
                    {
                        if (shared.signatureVerificationMode) nextMerged.signatureVerificationMode = *shared.signatureVerificationMode;
                        if (shared.signaturePolicy) nextMerged.signaturePolicy = *shared.signaturePolicy;
                        if (shared.signatureStrategy) nextMerged.signatureStrategy = *shared.signatureStrategy;
                        if (shared.signatureConfig) nextMerged.signatureConfig = *shared.signatureConfig;
                    }
                    else
                    {
                        if (shared.signatureVerificationMode)
                            spdlog::warn("Ignoring remote signatureVerificationMode override under the current manifest trust policy");
                        if (shared.signaturePolicy)
                            spdlog::warn("Ignoring remote signaturePolicy override under the current manifest trust policy");
                        if (shared.signatureStrategy)
                            spdlog::warn("Ignoring remote signatureStrategy override under the current manifest trust policy");
                        if (shared.signatureConfig)
                            spdlog::warn("Ignoring remote signatureConfig (certificate pin) override under the current manifest trust policy");
                    }
                    if (shared.hideRemindButton) nextMerged.hideRemindButton = *shared.hideRemindButton;
                    if (shared.allowUserToDisableUpdates) nextMerged.allowUserToDisableUpdates = *shared.allowUserToDisableUpdates;
                    if (shared.iconBase64) nextMerged.iconBase64 = *shared.iconBase64;
                    if (shared.productBusyDetection) nextMerged.productBusyDetection = *shared.productBusyDetection;
                }

#if defined(NV_MANIFEST_PUBLIC_KEY)
                std::optional<uint64_t> manifestVersion;
                if (const auto version = reply.find("manifestVersion"); version != reply.end())
                {
                    if (!version->is_number_unsigned())
                        return serverFailure("Signed manifest has an invalid manifestVersion; an unsigned integer is required.");
                    manifestVersion = version->get<uint64_t>();
                }
                if (const auto checked = CheckAndUpdateManifestVersion(manifestVersion); !checked)
                    return std::unexpected(checked.error());
#endif
                remote = std::move(response);
                merged = std::move(nextMerged);
                return {};
            }
            catch (const json::exception& e)
            {
                failure = std::format("JSON parsing error: {}", e.what());
                if (i + 1 < urls.size()) spdlog::warn("Non-JSON response received, attempting fallback");
                break;
            }
            catch (const std::exception& e)
            {
                failure = std::format("Unexpected error validating update response: {}", e.what());
                break;
            }
        }
        spdlog::warn("Manifest request candidate {}/{} failed: {}", i + 1, urls.size(), failure);
        if (i + 1 < urls.size()) spdlog::warn("Manifest unavailable from this URL, attempting fallback");
    }
#if defined(NV_MANIFEST_PUBLIC_KEY)
    // Retry fallbacks as before, but don't mask a required-sidecar failure with a later transport error.
    if (missingSignature)
        return std::unexpected(std::move(*missingSignature));
#endif
    return serverFailure(std::move(failure));
}
