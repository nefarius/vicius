#pragma once
#include <windows.h>
#include <limits>
#include <string>
#include <string_view>

inline std::string ConvertWideToANSI(const std::wstring& wstr)
{
    if (wstr.empty() || wstr.size() > (std::numeric_limits<int>::max)()) return {};
    const auto length = static_cast<int>(wstr.size());
    const int count = WideCharToMultiByte(CP_ACP, 0, wstr.data(), length, nullptr, 0, nullptr, nullptr);
    if (!count) return {};
    std::string str(count, '\0');
    if (!WideCharToMultiByte(CP_ACP, 0, wstr.data(), length, str.data(), count, nullptr, nullptr))
        return {};
    return str;
}

inline std::wstring ConvertToWide(std::string_view str, UINT codePage, DWORD flags = 0)
{
    if (str.empty() || str.size() > (std::numeric_limits<int>::max)()) return {};
    const auto length = static_cast<int>(str.size());
    const int count = MultiByteToWideChar(codePage, flags, str.data(), length, nullptr, 0);
    if (!count) return {};
    std::wstring wstr(count, L'\0');
    if (!MultiByteToWideChar(codePage, flags, str.data(), length, wstr.data(), count)) return {};
    return wstr;
}

inline std::wstring ConvertAnsiToWide(std::string_view str)
{
    return ConvertToWide(str, CP_ACP);
}

inline std::wstring ConvertUtf8ToWide(std::string_view str)
{
    return ConvertToWide(str, CP_UTF8, MB_ERR_INVALID_CHARS);
}
