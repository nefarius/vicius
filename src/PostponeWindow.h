#pragma once

#include <cstdint>

namespace postpone
{
    inline constexpr std::uint64_t WindowTicks = 24ULL * 60 * 60 * 10'000'000; // Windows FILETIME units

    [[nodiscard]] constexpr bool IsTimestampInPostponeWindow(std::uint64_t last, std::uint64_t now) noexcept
    {
        return last <= now && now - last < WindowTicks;
    }
}
