#pragma once

#include <sodium/crypto_sign.h>
#include <sodium/utils.h>

#include <array>
#include <expected>
#include <string>
#include <string_view>

namespace minisign
{
    inline constexpr std::size_t kKeyIdSize = 8;
    inline constexpr std::size_t kPayloadOffset = 2 + kKeyIdSize;
    inline constexpr std::string_view kTrustedCommentPrefix = "trusted comment: ";
    inline constexpr std::string_view kUntrustedCommentPrefix = "untrusted comment: ";

    using PublicKeyPacket = std::array<unsigned char, kPayloadOffset + crypto_sign_PUBLICKEYBYTES>;

    struct MinisignSignature
    {
        std::array<unsigned char, kPayloadOffset + crypto_sign_BYTES> packet;
        std::array<unsigned char, crypto_sign_BYTES> globalSignature;
        std::string_view trustedComment;
    };

    template <std::size_t Size>
    bool DecodeMinisignBase64(std::string_view input, std::array<unsigned char, Size>& output)
    {
        if (input.size() != sodium_base64_ENCODED_LEN(Size, sodium_base64_VARIANT_ORIGINAL) - 1)
            return false;
        std::size_t length = 0;
        return sodium_base642bin(output.data(), output.size(), input.data(), input.size(), nullptr,
                                &length, nullptr, sodium_base64_VARIANT_ORIGINAL) == 0 &&
               length == output.size();
    }

    // Checks the sidecar's wire format only; a parsed packet is not a verified signature.
    [[nodiscard]] inline std::expected<MinisignSignature, std::string> ParseMinisigFile(std::string_view sidecar)
    {
        if (sidecar.find('\0') != std::string_view::npos)
            return std::unexpected("Manifest signature file contains a NUL byte");

        std::array<std::string_view, 4> lines;
        for (std::size_t i = 0; i < lines.size(); ++i)
        {
            const auto newline = sidecar.find('\n');
            if (newline == std::string_view::npos && i != lines.size() - 1)
                return std::unexpected("Manifest signature file is missing required lines");
            auto line = sidecar.substr(0, newline);
            if (newline != std::string_view::npos && line.ends_with('\r'))
                line.remove_suffix(1);
            lines[i] = line;
            sidecar.remove_prefix(newline == std::string_view::npos ? sidecar.size() : newline + 1);
        }
        if (!sidecar.empty() || !lines[0].starts_with(kUntrustedCommentPrefix) ||
            !lines[2].starts_with(kTrustedCommentPrefix) || lines[2].find('\r') != std::string_view::npos)
            return std::unexpected("Invalid manifest signature file layout");

        MinisignSignature parsed;
        if (!DecodeMinisignBase64(lines[1], parsed.packet) ||
            !DecodeMinisignBase64(lines[3], parsed.globalSignature) ||
            parsed.packet[0] != 'E' || (parsed.packet[1] != 'd' && parsed.packet[1] != 'D'))
            return std::unexpected("Invalid minisign Ed25519 signature encoding");
        parsed.trustedComment = lines[2].substr(kTrustedCommentPrefix.size());
        return parsed;
    }

    [[nodiscard]] inline bool KeyIdMatches(const MinisignSignature& signature, const PublicKeyPacket& key) noexcept
    {
        return sodium_memcmp(signature.packet.data() + 2, key.data() + 2, kKeyIdSize) == 0;
    }
}
