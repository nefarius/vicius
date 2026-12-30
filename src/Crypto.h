#pragma once

#include <windows.h>
#include <wincrypt.h>

#include <expected>
#include <filesystem>
#include <stop_token>
#include <string>

namespace models
{
    enum class ChecksumAlgorithm;
}

namespace crypto
{
    struct SignatureInformation
    {
        std::wstring IssuerName;
        std::wstring SubjectName;
        std::string SerialNumber;
    };

    [[nodiscard]] std::expected<SignatureInformation, std::string> ExtractSignatureInformation(PCCERT_CONTEXT cert);
    [[nodiscard]] std::expected<std::string, std::string> CertificateThumbprint(PCCERT_CONTEXT cert, DWORD property);
    [[nodiscard]] std::expected<std::string, std::string> HashFile(
        const std::filesystem::path& path, models::ChecksumAlgorithm algorithm, std::stop_token stopToken = {});
}
