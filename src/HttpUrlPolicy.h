#pragma once

#include <curl/curl.h>

#include <algorithm>
#include <memory>
#include <string>
#include <string_view>

namespace web::urlpolicy
{
    using UrlHandle = std::unique_ptr<CURLU, decltype(&curl_url_cleanup)>;

    [[nodiscard]] inline UrlHandle ParseUrl(std::string_view url)
    {
        UrlHandle parsed(nullptr, curl_url_cleanup);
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

    [[nodiscard]] inline std::string UrlPart(CURLU* url, CURLUPart part, unsigned int flags = 0)
    {
        char* value = nullptr;
        const CURLUcode result = curl_url_get(url, part, &value, flags);
        const std::unique_ptr<char, decltype(&curl_free)> ownedValue(value, curl_free);
        return result == CURLUE_OK ? std::string(ownedValue.get()) : std::string{};
    }

    [[nodiscard]] inline bool AllowsDownload(std::string_view url, bool allowLoopbackHttp)
    {
        const auto parsed = ParseUrl(url);
        if (!parsed || UrlPart(parsed.get(), CURLUPART_HOST).empty()) return false;
        const auto scheme = UrlPart(parsed.get(), CURLUPART_SCHEME);
        if (scheme == "https") return true;
        if (!allowLoopbackHttp || scheme != "http") return false;

        auto authority = url.substr(url.find("://") + 3);
        authority = authority.substr(0, authority.find_first_of("/?#"));
        // Check the literal host too: curl canonicalizes alternate IPv4 spellings.
        const auto end = authority.starts_with('[') ? authority.find(']') + 1 : authority.find(':');
        std::string host(authority.substr(0, end));
        std::ranges::transform(host, host.begin(), [](char ch) {
            return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
        });
        return host == "localhost" || host == "127.0.0.1" || host == "[::1]";
    }

    [[nodiscard]] inline bool AllowsBrowser(std::string_view url)
    {
        return AllowsDownload(url, false);
    }
}
