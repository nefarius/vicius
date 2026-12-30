#include "pch.h"
#include "Crypto.h"
#include "CommonTypes.hpp"

#include <array>

namespace
{
    template <typename Algorithm>
    std::expected<std::string, std::string> HashFileImpl(
        const std::filesystem::path& path, const std::stop_token& stopToken)
    {
        std::ifstream file(path, std::ios::binary);
        if (!file)
            return std::unexpected("Could not open file for checksum verification");

        Algorithm hash;
        std::array<char, 64 * 1024> buffer;
        while (file)
        {
            if (stopToken.stop_requested())
                return std::unexpected("Verification cancelled");
            file.read(buffer.data(), static_cast<std::streamsize>(buffer.size()));
            if (const auto bytes = file.gcount(); bytes > 0)
                hash.add(buffer.data(), static_cast<std::size_t>(bytes));
        }

        if (file.bad() || !file.eof())
            return std::unexpected("Could not read all bytes for checksum verification");
        if (stopToken.stop_requested())
            return std::unexpected("Verification cancelled");
        return hash.getHash();
    }

    std::expected<std::wstring, std::string> CertificateName(PCCERT_CONTEXT cert, const DWORD flags)
    {
        const DWORD length = CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, flags, nullptr, nullptr, 0);
        if (length == 0)
            return std::unexpected("Could not determine certificate name length");

        std::wstring name(length, L'\0');
        if (CertGetNameStringW(cert, CERT_NAME_SIMPLE_DISPLAY_TYPE, flags, nullptr, name.data(), length) != length)
            return std::unexpected("Could not read certificate name");
        name.pop_back(); // length includes the terminating NUL.
        return name;
    }

    void AppendHexByte(std::string& result, const unsigned char value, const char* alphabet)
    {
        result.push_back(alphabet[value >> 4]);
        result.push_back(alphabet[value & 0x0F]);
    }
}

std::expected<std::string, std::string> crypto::HashFile(
    const std::filesystem::path& path, const models::ChecksumAlgorithm algorithm, const std::stop_token stopToken)
{
    using models::ChecksumAlgorithm;
    switch (algorithm)
    {
        case ChecksumAlgorithm::MD5: return HashFileImpl<MD5>(path, stopToken);
        case ChecksumAlgorithm::SHA1: return HashFileImpl<SHA1>(path, stopToken);
        case ChecksumAlgorithm::SHA256: return HashFileImpl<SHA256>(path, stopToken);
        default: return std::unexpected("Invalid checksum algorithm");
    }
}

std::expected<crypto::SignatureInformation, std::string> crypto::ExtractSignatureInformation(PCCERT_CONTEXT cert)
{
    if (!cert || !cert->pCertInfo)
        return std::unexpected("Could not locate verified signing certificate");

    auto subject = CertificateName(cert, 0);
    if (!subject)
        return std::unexpected(subject.error());
    auto issuer = CertificateName(cert, CERT_NAME_ISSUER_FLAG);
    if (!issuer)
        return std::unexpected(issuer.error());

    SignatureInformation info{std::move(*issuer), std::move(*subject), {}};
    const auto& serial = cert->pCertInfo->SerialNumber;
    if ((serial.cbData != 0 && !serial.pbData) || serial.cbData > info.SerialNumber.max_size() / 2)
        return std::unexpected("Invalid signing certificate serial number");
    info.SerialNumber.reserve(static_cast<std::size_t>(serial.cbData) * 2);
    for (DWORD i = serial.cbData; i > 0; --i)
        AppendHexByte(info.SerialNumber, serial.pbData[i - 1], "0123456789ABCDEF");
    return info;
}

std::expected<std::string, std::string> crypto::CertificateThumbprint(PCCERT_CONTEXT cert, const DWORD property)
{
    const DWORD expectedSize = property == CERT_SHA256_HASH_PROP_ID ? 32 :
                               property == CERT_SHA1_HASH_PROP_ID ? 20 : 0;
    std::array<BYTE, 32> bytes{};
    DWORD size = static_cast<DWORD>(bytes.size());
    if (!cert || !expectedSize ||
        !CertGetCertificateContextProperty(cert, property, bytes.data(), &size) || size != expectedSize)
        return std::unexpected("Could not read verified signing certificate thumbprint");

    std::string result;
    result.reserve(size * 2);
    for (DWORD i = 0; i < size; ++i)
        AppendHexByte(result, bytes[i], "0123456789abcdef");
    return result;
}
