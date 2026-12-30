#pragma once

#include <algorithm>
#include <charconv>
#include <cstdint>
#include <regex>
#include <string>
#include <string_view>

namespace windowsversion
{
    inline void Normalize(std::string& value)
    {
        static const std::regex fourPart(R"((\d*)\.(\d*)\.(\d*)\.(\d*))");
        static const std::regex unseparatedPrerelease(R"(([a-zA-Z_]+)(\d+))");
        static const std::regex leadingZeroes(R"(\b0*(\d+))");
        if (value.starts_with('v'))
            value.erase(value.begin());
        if (std::ranges::count(value, '.') > 2)
            value = std::regex_replace(value, fourPart, "$1.$2.$3+$4");
        value = std::regex_replace(value, unseparatedPrerelease, "$1.$2");
        value = std::regex_replace(value, leadingZeroes, "$1");
    }

    [[nodiscard]] inline std::uint64_t Revision(std::string_view metadata)
    {
        if (metadata.empty())
            return 0;
        std::uint64_t result{};
        const auto end = metadata.data() + metadata.size();
        const auto parsed = std::from_chars(metadata.data(), end, result);
        return parsed.ec == std::errc{} && parsed.ptr == end ? result : 0;
    }

    [[nodiscard]] inline int CompareRevisions(std::string_view lhs, std::string_view rhs)
    {
        const auto a = Revision(lhs);
        const auto b = Revision(rhs);
        return a < b ? -1 : a > b ? 1 : 0;
    }
}
