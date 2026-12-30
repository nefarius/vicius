#pragma once

#include <string>
#include <string_view>
#include <span>
#include <vector>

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

namespace updatercli
{
    // Upstream argh stores one value per option. Preserve the order of options
    // that the updater intentionally allows callers to repeat.
    [[nodiscard]] inline std::vector<std::string> RepeatedOptionValues(
        std::span<const std::string> args, std::string_view name)
    {
        std::vector<std::string> values;
        for (std::size_t i = 0; i < args.size(); ++i)
        {
            std::string_view arg = args[i];
            if (!arg.starts_with('-')) continue;
            const auto first = arg.find_first_not_of('-');
            if (first == std::string_view::npos) continue;
            arg.remove_prefix(first);
            if (const auto equals = arg.find('='); equals != std::string_view::npos)
            {
                if (arg.substr(0, equals) == name)
                    values.emplace_back(arg.substr(equals + 1));
            }
            else if (arg == name && i + 1 < args.size() && !args[i + 1].starts_with('-'))
            {
                values.push_back(args[++i]);
            }
        }
        return values;
    }
}
