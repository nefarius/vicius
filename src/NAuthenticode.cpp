// Authenticode verification originally based on routines by
// Nikolaos D. Bougalis <nikb@bougalis.net>, copyright 2008-2012.

#include "pch.h"
#include "NAuthenticode.h"
#include "Raii.h"

#include <wintrust.h>
#include <softpub.h>

#pragma comment(lib, "wintrust")
#pragma comment(lib, "crypt32")

namespace
{
    class ScopedWinTrustState
    {
    public:
        explicit ScopedWinTrustState(WINTRUST_DATA& trust) noexcept : trust_(trust) {}
        ~ScopedWinTrustState() noexcept
        {
            trust_.dwStateAction = WTD_STATEACTION_CLOSE;
            WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action_, &trust_);
        }

        ScopedWinTrustState(const ScopedWinTrustState&) = delete;
        ScopedWinTrustState& operator=(const ScopedWinTrustState&) = delete;

        [[nodiscard]] LONG Verify() noexcept
        {
            trust_.dwStateAction = WTD_STATEACTION_VERIFY;
            return WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &action_, &trust_);
        }

    private:
        WINTRUST_DATA& trust_;
        GUID action_ = WINTRUST_ACTION_GENERIC_VERIFY_V2;
    };
}

std::expected<crypto::UniqueCertContext, LONG> crypto::VerifyAuthenticode(const std::filesystem::path& path)
{
    const winapi::UniqueHandle input(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ, nullptr,
                                               OPEN_EXISTING, FILE_ATTRIBUTE_NORMAL, nullptr));
    if (!input)
        return std::unexpected(HRESULT_FROM_WIN32(GetLastError()));

    WINTRUST_FILE_INFO file{};
    file.cbStruct = sizeof(file);
    file.pcwszFilePath = path.c_str();
    file.hFile = input.get();

    WINTRUST_SIGNATURE_SETTINGS signature{};
    signature.cbStruct = sizeof(signature);
    signature.dwFlags = WSS_VERIFY_SPECIFIC;
    // Verify the primary signature explicitly so signer zero below describes
    // the same signature that established trust, including on dual-signed files.
    signature.dwIndex = 0;

    WINTRUST_DATA trust{};
    trust.cbStruct = sizeof(trust);
    trust.dwUIChoice = WTD_UI_NONE;
    trust.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
    trust.dwUnionChoice = WTD_CHOICE_FILE;
    trust.pFile = &file;
    trust.pSignatureSettings = &signature;

    ScopedWinTrustState state(trust);
    const LONG status = state.Verify();
    if (status != ERROR_SUCCESS)
        return std::unexpected(status);

    const auto provider = trust.hWVTStateData ? WTHelperProvDataFromStateData(trust.hWVTStateData) : nullptr;
    const auto signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
    const auto leaf = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
    if (!leaf || !leaf->pCert)
        return std::unexpected(TRUST_E_SYSTEM_ERROR);

    // The provider owns its chain and releases it on WTD_STATEACTION_CLOSE.
    UniqueCertContext certificate{CertDuplicateCertificateContext(leaf->pCert)};
    if (!certificate)
        return std::unexpected(TRUST_E_SYSTEM_ERROR);
    return certificate;
}

bool crypto::IsUnsignedAuthenticodeStatus(const LONG status) noexcept
{
    // Non-PE artifacts such as ZIP files can have no applicable subject form.
    // Other provider or signature errors are never treated as unsigned.
    return status == TRUST_E_NOSIGNATURE || status == TRUST_E_SUBJECT_FORM_UNKNOWN;
}
