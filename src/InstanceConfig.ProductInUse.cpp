#include "pch.h"
#include <InstanceConfig.hpp>
#include "Common.h"
#include "Raii.h"

#include <tlhelp32.h>
#include <unordered_set>

namespace
{
    std::wstring Lowercase(std::wstring_view value)
    {
        std::wstring lower(value);
        if (!value.empty() && std::in_range<int>(value.size()))
        {
            const auto length = static_cast<int>(value.size());
            if (LCMapStringEx(LOCALE_NAME_INVARIANT, LCMAP_LOWERCASE,
                              value.data(), length, lower.data(), length, nullptr, nullptr, 0) == 0)
                lower.assign(value);
        }
        return lower;
    }

    std::wstring ToWide(std::string_view value)
    {
        auto wide = ConvertUtf8ToWide(value);
        return wide.empty() ? ConvertAnsiToWide(value) : wide;
    }
}

bool models::InstanceConfig::HasProductBusyDetection() const
{
    return merged.productBusyDetection.has_value();
}

int models::InstanceConfig::GetProductBusyPollSeconds() const
{
    if (!merged.productBusyDetection.has_value())
    {
        return 60;
    }

    const auto configured = merged.productBusyDetection.value().pollIntervalSeconds.value_or(60);
    return (std::max)(configured, 5); // never spin faster than 5s
}

int models::InstanceConfig::GetProductBusyMaxWaitMinutes() const
{
    if (!merged.productBusyDetection.has_value())
    {
        return NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES;
    }

    const auto configured = merged.productBusyDetection.value().maxWaitMinutes.value_or(NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES);
    return (std::max)(0, (std::min)(configured, NV_PRODUCT_IN_USE_MAX_WAIT_MINUTES));
}

std::expected<bool, std::string> models::InstanceConfig::IsProductInUse() const
{
    if (!merged.productBusyDetection.has_value())
    {
        return false;
    }

    const auto& cfg = merged.productBusyDetection.value();

    std::unordered_set<std::wstring> lowerImageNames;
    lowerImageNames.reserve(cfg.imageNames.size());
    for (const auto& name : cfg.imageNames)
    {
        if (auto wide = ToWide(name); !wide.empty())
            lowerImageNames.insert(Lowercase(wide));
    }

    // Render executable path templates (if any) up front
    std::unordered_set<std::wstring> pathImageNames;
    std::unordered_set<std::wstring> renderedPaths;
    if (cfg.executablePaths.has_value())
    {
        for (const auto& tpl : cfg.executablePaths.value())
        {
            auto rendered = RenderInjaTemplate(tpl, {});
            if (!rendered)
                return std::unexpected(rendered.error());
            const auto path = Lowercase(ToWide(*rendered));
            const auto separator = path.find_last_of(L"\\/");
            const auto filename = std::wstring_view(path).substr(separator == std::wstring::npos ? 0 : separator + 1);
            if (!filename.empty())
            {
                pathImageNames.emplace(filename);
                renderedPaths.insert(path);
            }
        }
    }
    if (lowerImageNames.empty() && renderedPaths.empty())
        return false;

    const winapi::UniqueHandle snapshot(CreateToolhelp32Snapshot(TH32CS_SNAPPROCESS, 0));
    if (!snapshot)
    {
        return std::unexpected(std::format("CreateToolhelp32Snapshot failed: {:#010x}",
                                           static_cast<uint32_t>(GetLastError())));
    }
    PROCESSENTRY32W entry = {};
    entry.dwSize = sizeof(PROCESSENTRY32W);

    if (!Process32FirstW(snapshot.get(), &entry))
    {
        if (GetLastError() == ERROR_NO_MORE_FILES)
        {
            return false; // no processes at all (should not happen in practice)
        }
        return std::unexpected(std::format("Process32FirstW failed: {:#010x}",
                                           static_cast<uint32_t>(GetLastError())));
    }

    const DWORD ownPid = GetCurrentProcessId();
    std::wstring imagePath;
    do
    {
        if (entry.th32ProcessID == ownPid)
            continue;

        // Selector 1: image base name (cheap, case-insensitive)
        const auto lowerName = Lowercase(entry.szExeFile);
        if (lowerImageNames.contains(lowerName))
        {
            spdlog::debug("IsProductInUse: matched process by name '{}' (PID {})",
                          ConvertWideToANSI(entry.szExeFile), entry.th32ProcessID);
            return true;
        }

        // Selector 2 is independent of imageNames: prefilter using the basename
        // extracted from each rendered path, then require a full path match.
        // A completely filled snapshot name may be truncated: don't rule it out.
        if (renderedPaths.empty() ||
            (!pathImageNames.contains(lowerName) && lowerName.size() < std::size(entry.szExeFile) - 1))
            continue;

        const winapi::UniqueHandle process(OpenProcess(PROCESS_QUERY_LIMITED_INFORMATION, FALSE, entry.th32ProcessID));
        if (!process)
            continue;
        if (imagePath.empty())
            imagePath.resize(MAX_PATH);
        DWORD length = static_cast<DWORD>(imagePath.size());
        if (!QueryFullProcessImageNameW(process.get(), 0, imagePath.data(), &length))
        {
            if (GetLastError() != ERROR_INSUFFICIENT_BUFFER || imagePath.size() >= 32768)
                continue;
            imagePath.resize(32768);
            length = static_cast<DWORD>(imagePath.size());
            if (!QueryFullProcessImageNameW(process.get(), 0, imagePath.data(), &length))
                continue;
        }
        const std::wstring_view actual(imagePath.data(), length);
        if (renderedPaths.contains(Lowercase(actual)))
        {
            spdlog::debug("IsProductInUse: matched process by path '{}' (PID {})",
                          ConvertWideToANSI(std::wstring(actual)), entry.th32ProcessID);
            return true;
        }
    }
    while (Process32NextW(snapshot.get(), &entry));

    return false;
}
