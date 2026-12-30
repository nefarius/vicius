#pragma once

#include <optional>
#include <string>

namespace updatetrust
{
    [[nodiscard]] inline bool HasPin(const std::optional<std::string>& pin)
    {
        return pin && !pin->empty();
    }

    template <typename Pins>
    [[nodiscard]] bool HasAnyPin(const Pins& pins)
    {
        return HasPin(pins.subjectName) || HasPin(pins.issuerName) || HasPin(pins.serialNumber) ||
               HasPin(pins.thumbprintSha1) || HasPin(pins.thumbprintSha256);
    }

    [[nodiscard]] constexpr bool AllowsRemoteOverrides(bool manifestVerified, bool strict, bool localAuthority)
    {
        return manifestVerified && !strict && !localAuthority;
    }
}
