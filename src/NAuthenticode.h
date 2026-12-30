// NAuthenticode.h: Functions for checking signatures in files
//
// Copyright (c) 2008-2012, Nikolaos D. Bougalis <nikb@bougalis.net>

#pragma once

#include <windows.h>
#include <wincrypt.h>

#include <expected>
#include <filesystem>
#include <memory>

namespace crypto
{
    struct CertContextDeleter
    {
        void operator()(PCCERT_CONTEXT cert) const noexcept { CertFreeCertificateContext(cert); }
    };

    using UniqueCertContext = std::unique_ptr<const CERT_CONTEXT, CertContextDeleter>;

    // On success owns the exact leaf certificate used by WinVerifyTrust.
    // On failure returns a WinVerifyTrust status.
    [[nodiscard]] std::expected<UniqueCertContext, LONG> VerifyAuthenticode(
        const std::filesystem::path& path);

    [[nodiscard]] bool IsUnsignedAuthenticodeStatus(LONG status) noexcept;
}
