#pragma once

#include <cstddef>
#include <optional>
#include <span>
#include <string>
#include <string_view>

// Dependency-free payload classification. The unit-test project compiles this header
// directly, so it must not include Windows headers or anything from vcpkg.

namespace setuppayload
{

    /**
     * \brief Extension of the last path segment of a download URL, without the dot.
     *
     * The fragment and query are discarded first. The extension is accepted only when it
     * is 1 to 8 ASCII letters or digits, and it is returned lowercased. Anything else
     * (no extension, separators, traversal, overlong or punctuated junk) is rejected so
     * it can never become part of a file name.
     */
    [[nodiscard]] inline std::optional<std::string> ExtensionFromUrl(std::string_view url)
    {
        const auto hash = url.find('#');
        if (hash != std::string_view::npos)
        {
            url = url.substr(0, hash);
        }

        const auto query = url.find('?');
        if (query != std::string_view::npos)
        {
            url = url.substr(0, query);
        }

        if (const auto scheme = url.find("://"); scheme != std::string_view::npos)
        {
            url.remove_prefix(scheme + 3);
            const auto pathStart = url.find('/');
            if (pathStart == std::string_view::npos)
            {
                return std::nullopt;
            }
            url.remove_prefix(pathStart);
        }

        if (url.empty())
        {
            return std::nullopt;
        }

        const auto slash = url.find_last_of("/\\");
        const auto segment = slash == std::string_view::npos ? url : url.substr(slash + 1);
        if (segment.empty() || segment == "." || segment == "..")
        {
            return std::nullopt;
        }

        const auto dot = segment.rfind('.');
        if (dot == std::string_view::npos || dot + 1 >= segment.size())
        {
            return std::nullopt;
        }

        const auto extension = segment.substr(dot + 1);
        if (extension.size() > 8)
        {
            return std::nullopt;
        }

        std::string lower;
        lower.reserve(extension.size());
        for (const char ch : extension)
        {
            const auto c = static_cast<unsigned char>(ch);
            if (c >= 'A' && c <= 'Z')
            {
                lower.push_back(static_cast<char>(c - 'A' + 'a'));
            }
            else if ((c >= 'a' && c <= 'z') || (c >= '0' && c <= '9'))
            {
                lower.push_back(static_cast<char>(c));
            }
            else
            {
                return std::nullopt;
            }
        }

        return lower;
    }

    /**
     * \brief True when the bytes start with the OLE compound-file signature every MSI uses.
     */
    [[nodiscard]] inline bool LooksLikeCompoundFile(std::span<const std::byte> bytes)
    {
        static constexpr unsigned char kSignature[] = {0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1};
        if (bytes.size() < sizeof(kSignature))
        {
            return false;
        }

        for (std::size_t i = 0; i < sizeof(kSignature); ++i)
        {
            if (std::to_integer<unsigned char>(bytes[i]) != kSignature[i])
            {
                return false;
            }
        }

        return true;
    }

    /**
     * \brief True when the bytes look like HTML, XML, JSON, or other plain text.
     *
     * This is the shape of a captive portal, an error page, or a JSON error body saved
     * where an installer was expected. A NUL byte (typical of PE and other binaries)
     * is treated as not text. A UTF-16 BOM is treated as text.
     */
    [[nodiscard]] inline bool LooksLikeText(std::span<const std::byte> bytes, bool truncated = false)
    {
        if (bytes.empty())
        {
            return false;
        }

        if (bytes.size() >= 2)
        {
            const auto b0 = std::to_integer<unsigned char>(bytes[0]);
            const auto b1 = std::to_integer<unsigned char>(bytes[1]);
            if ((b0 == 0xFF && b1 == 0xFE) || (b0 == 0xFE && b1 == 0xFF))
            {
                return true;
            }
        }

        std::size_t index = 0;
        if (bytes.size() >= 3 && std::to_integer<unsigned char>(bytes[0]) == 0xEF &&
            std::to_integer<unsigned char>(bytes[1]) == 0xBB && std::to_integer<unsigned char>(bytes[2]) == 0xBF)
        {
            index = 3;
        }

        const auto at = [&](std::size_t i) { return std::to_integer<unsigned char>(bytes[i]); };
        while (index < bytes.size())
        {
            const auto lead = at(index++);
            if (lead < 0x80)
            {
                if ((lead < 0x20 && lead != '\t' && lead != '\n' && lead != '\r') || lead == 0x7F)
                {
                    return false;
                }
                continue;
            }

            const unsigned continuationCount = lead >= 0xC2 && lead <= 0xDF ? 1 :
                                               lead >= 0xE0 && lead <= 0xEF ? 2 :
                                               lead >= 0xF0 && lead <= 0xF4 ? 3 : 0;
            if (continuationCount == 0)
            {
                return false;
            }
            for (unsigned i = 0; i < continuationCount; ++i)
            {
                if (index == bytes.size())
                {
                    return truncated;
                }
                const auto c = at(index++);
                if (c < 0x80 || c > 0xBF ||
                    (i == 0 && ((lead == 0xE0 && c < 0xA0) || (lead == 0xED && c > 0x9F) ||
                                (lead == 0xF0 && c < 0x90) || (lead == 0xF4 && c > 0x8F))))
                {
                    return false;
                }
            }
        }

        return true;
    }

    [[nodiscard]] inline bool LooksLikeScriptText(std::span<const std::byte> bytes, bool truncated = false)
    {
        if (!LooksLikeText(bytes, truncated))
            return false;
        const auto at = [&](std::size_t i) { return std::to_integer<unsigned char>(bytes[i]); };
        const bool littleEndian = bytes.size() >= 2 && at(0) == 0xFF && at(1) == 0xFE;
        const bool bigEndian = bytes.size() >= 2 && at(0) == 0xFE && at(1) == 0xFF;
        const auto width = littleEndian || bigEndian ? std::size_t{2} : std::size_t{1};
        const bool utf8Bom = bytes.size() >= 3 && at(0) == 0xEF && at(1) == 0xBB && at(2) == 0xBF;
        const auto start = width == 2 ? std::size_t{2} : (utf8Bom ? std::size_t{3} : std::size_t{0});
        for (auto i = start; bytes.size() - i >= width; i += width)
        {
            const auto code = littleEndian ? at(i) | (at(i + 1) << 8) :
                              bigEndian ? (at(i) << 8) | at(i + 1) : at(i);
            if (code != ' ' && code != '\t' && code != '\r' && code != '\n')
            {
                // Refuse obvious HTML/XML or JSON error documents regardless
                // of their supplied extension. This is not a script parser.
                return code != '<' && code != '{' && code != '[' && code != 0;
            }
        }
        return false;
    }

    [[nodiscard]] inline bool IsShellScriptExtension(std::wstring_view extension)
    {
        constexpr std::wstring_view allowedExtensions[] = {L".bat", L".cmd", L".vbs"};
        for (const auto allowed : allowedExtensions)
        {
            if (extension.size() != allowed.size())
            {
                continue;
            }
            std::size_t i = 0;
            while (i < extension.size())
            {
                const auto c = extension[i];
                if ((c >= L'A' && c <= L'Z' ? c - L'A' + L'a' : c) != allowed[i])
                {
                    break;
                }
                ++i;
            }
            if (i == extension.size())
            {
                return true;
            }
        }
        return false;
    }

    // Archive names and disposition keys share one Windows-relative path grammar.
    // The empty result string denotes only the explicit "." directory marker.
    [[nodiscard]] inline std::optional<std::string> NormalizeArchivePath(std::string_view name)
    {
        if (name.empty() || name.front() == '/' || name.front() == '\\')
        {
            return std::nullopt;
        }
        std::string normalized;
        while (!name.empty())
        {
            const auto separator = name.find_first_of("/\\");
            auto part = name.substr(0, separator);
            if (separator == std::string_view::npos)
            {
                name = {};
            }
            else
            {
                name.remove_prefix(separator + 1);
            }
            if (part.empty() || part == ".")
            {
                continue;
            }
            if (part.back() == '.' || part.back() == ' ' || part.find_first_of(":<>\"|?*") != part.npos)
            {
                return std::nullopt;
            }
            for (const auto c : part)
            {
                if (static_cast<unsigned char>(c) < 0x20 || c == 0x7F)
                {
                    return std::nullopt;
                }
            }
            auto stem = part.substr(0, part.find('.'));
            while (!stem.empty() && stem.back() == ' ')
            {
                stem.remove_suffix(1);
            }
            std::string device(stem);
            for (auto& c : device)
            {
                if (c >= 'A' && c <= 'Z')
                {
                    c += 'a' - 'A';
                }
            }
            if (device == "con" || device == "prn" || device == "aux" || device == "nul" ||
                device == "conin$" || device == "conout$")
            {
                return std::nullopt;
            }
            if (device.starts_with("com") || device.starts_with("lpt"))
            {
                const std::string_view suffix(device.data() + 3, device.size() - 3);
                if ((suffix.size() == 1 && suffix[0] >= '0' && suffix[0] <= '9') ||
                    suffix == "\xC2\xB9" || suffix == "\xC2\xB2" || suffix == "\xC2\xB3")
                {
                    return std::nullopt;
                }
            }
            if (!normalized.empty())
            {
                normalized += '/';
            }
            normalized += part;
        }
        return normalized;
    }

    // Archive directory markers may describe the root; deployment instructions may not.
    [[nodiscard]] inline std::optional<std::string> NormalizeDispositionPath(std::string_view name)
    {
        auto normalized = NormalizeArchivePath(name);
        if (!normalized || normalized->empty())
            return std::nullopt;
        return normalized;
    }

}
