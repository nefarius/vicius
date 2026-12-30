#pragma once

#include <algorithm>
#include <optional>
#include <string_view>

namespace downloadfilename
{
    [[nodiscard]] inline std::string_view Trim(std::string_view value)
    {
        while (!value.empty() && (value.front() == ' ' || value.front() == '\t')) value.remove_prefix(1);
        while (!value.empty() && (value.back() == ' ' || value.back() == '\t')) value.remove_suffix(1);
        return value;
    }

    [[nodiscard]] inline std::optional<std::string_view> Candidate(std::string_view disposition)
    {
        std::optional<std::string_view> filename;
        bool quoted = false, escaped = false, isParameter = false;
        std::size_t start = 0;
        for (std::size_t i = 0; i <= disposition.size(); ++i)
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
                if (const auto eq = param.find('='); isParameter && eq != std::string_view::npos)
                {
                    if (std::ranges::equal(Trim(param.substr(0, eq)), std::string_view("filename"),
                            [](char left, char right) {
                                return (left >= 'A' && left <= 'Z' ? left + ('a' - 'A') : left) == right;
                            }))
                    {
                        if (filename) return std::nullopt;
                        filename = Trim(param.substr(eq + 1));
                    }
                }
                isParameter = true;
                start = i + 1;
            }
        }
        if (quoted || escaped || !filename)
            return std::nullopt;
        auto name = *filename;
        if (name.size() >= 2 && name.front() == '"' && name.back() == '"')
            name = name.substr(1, name.size() - 2);
        if (name.empty() || name.size() > 1020 || name.back() == '.' || name.back() == ' ' ||
            std::ranges::any_of(name, [](unsigned char ch) {
                return ch < ' ' || ch == 0x7f || std::string_view("/\\:<>\"|?*").find(ch) != std::string_view::npos;
            }))
            return std::nullopt;
        return name;
    }
}
