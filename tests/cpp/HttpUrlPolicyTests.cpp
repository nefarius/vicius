#include "HttpUrlPolicy.h"

#include <array>
#include <cstdio>

int main()
{
    using web::urlpolicy::AllowsBrowser;
    using web::urlpolicy::AllowsDownload;
    struct Case
    {
        std::string_view url;
        bool browser;
        bool downloadWithLoopback;
    };
    constexpr auto cases = std::to_array<Case>({
        {"https://example.com/update.zip", true, true},
        {"HTTPS://example.com/update.zip?channel=stable", true, true},
        {"http://example.com/update.zip", false, false},
        {"http://localhost:5200/update.zip", false, true},
        {"http://127.0.0.1/update.zip", false, true},
        {"http://[::1]/update.zip", false, true},
        {"http://127.1/update.zip", false, false},
        {"https://user@example.com/update.zip", false, false},
        {"https:///update.zip", false, false},
        {"https://example.com/update .zip", false, false},
        {"file:///test/update.zip", false, false},
        {"/update.zip", false, false},
        {"", false, false},
    });

    int failures = 0;
    for (const auto& test : cases)
    {
        if (AllowsBrowser(test.url) != test.browser ||
            AllowsDownload(test.url, false) != test.browser ||
            AllowsDownload(test.url, true) != test.downloadWithLoopback)
        {
            std::fprintf(stderr, "Unexpected URL policy for '%.*s'\n",
                         static_cast<int>(test.url.size()), test.url.data());
            ++failures;
        }
    }
    return failures == 0 ? 0 : 1;
}
