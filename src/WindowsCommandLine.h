#pragma once

#include <string>
#include <string_view>

namespace winapi
{
    // Inverse of Windows argv parsing for an argument, excluding argv[0].
    template <typename Char>
    [[nodiscard]] std::basic_string<Char> QuoteWindowsArgument(std::basic_string_view<Char> arg)
    {
        constexpr auto quote = static_cast<Char>('"');
        constexpr auto slash = static_cast<Char>('\\');
        std::basic_string<Char> result(1, quote);
        std::size_t backslashes = 0;
        for (const Char c : arg)
        {
            if (c == slash)
            {
                ++backslashes;
                continue;
            }
            result.append(c == quote ? 2 * backslashes + 1 : backslashes, slash);
            result += c;
            backslashes = 0;
        }
        result.append(2 * backslashes, slash);
        result += quote;
        return result;
    }
}
