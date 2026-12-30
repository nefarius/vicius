#include "pch.h"
#include "Util.h"
#include "InstanceConfig.hpp"
#include "NAuthenticode.h"
#include "Raii.h"

#include <array>
#include <limits>
#include <string_view>
#include <sddl.h>

namespace
{
    bool HasPin(const std::optional<std::string>& pin)
    {
        return pin && !pin->empty();
    }

    bool HasAnyPin(const models::SignatureConfig& pins)
    {
        return HasPin(pins.subjectName) || HasPin(pins.issuerName) || HasPin(pins.serialNumber) ||
               HasPin(pins.thumbprintSha1) || HasPin(pins.thumbprintSha256);
    }

    std::wstring Utf8ToWide(const std::string_view text)
    {
        if (text.empty() || text.size() > (std::numeric_limits<int>::max)())
            return {};
        const auto size = static_cast<int>(text.size());
        const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, nullptr, 0);
        if (!length)
            return {};
        std::wstring wide(length, L'\0');
        if (MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, text.data(), size, wide.data(), length) != length)
            return {};
        return wide;
    }

    bool CertificateNamesMatch(const std::wstring_view first, const std::wstring_view second)
    {
        constexpr auto maxLength = static_cast<std::size_t>((std::numeric_limits<int>::max)());
        return !first.empty() && !second.empty() && first.size() <= maxLength && second.size() <= maxLength &&
               CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
                                    second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
    }

    bool NamePinMatches(const std::optional<std::string>& pin, const std::wstring& actual)
    {
        return !HasPin(pin) || CertificateNamesMatch(Utf8ToWide(*pin), actual);
    }

    bool HexPinMatches(const std::optional<std::string>& pin, const std::string& actual)
    {
        return !HasPin(pin) || util::icompare(*pin, actual);
    }

    auto VerificationFailure(std::string message, int exitCode = NV_E_SIGNATURE_INVALID)
    {
        return std::unexpected(models::UpdaterFailure{exitCode, std::move(message)});
    }
}

std::expected<void, models::UpdaterFailure> models::InstanceConfig::VerifyReleaseIntegrityAsync()
{
    if (verifyTask.has_value())
        return VerificationFailure("Verification already in progress");

    try
    {
        // Fresh stop_source per launch so a prior shutdown cancel cannot poison a retry.
        verifyStopSource.emplace();
        verifyTask = std::async(std::launch::async, &InstanceConfig::VerifyReleaseIntegrity, this,
                                std::stop_token{verifyStopSource->get_token()});
    }
    catch (const std::system_error& e)
    {
        verifyStopSource.reset();
        return VerificationFailure(std::format("Failed to start verification thread: {}", e.what()));
    }

    return {};
}

std::optional<models::InstanceConfig::VerifyStatus> models::InstanceConfig::GetVerifyStatus() const
{
    if (!verifyTask.has_value())
        return std::nullopt;

    const std::future_status futureStatus = verifyTask->wait_for(std::chrono::seconds(0));
    VerifyStatus status{};
    status.isVerifying = futureStatus == std::future_status::timeout;
    status.hasFinished = futureStatus == std::future_status::ready;

    if (status.hasFinished)
    {
        // Guard against exceptions escaping the background task into the render loop.
        try
        {
            status.result = verifyTask->get();
        }
        catch (const std::exception& e)
        {
            status.result = VerificationFailure(std::format("Verification task failed with an exception: {}", e.what()));
        }
        catch (...)
        {
            status.result = VerificationFailure("Verification task failed with an unknown exception");
        }
    }

    return status;
}

void models::InstanceConfig::ResetVerifyState()
{
    if (!verifyTask.has_value())
        return;

    // Dropping a not-yet-ready shared_future launched with std::async can block the caller.
    if (verifyTask->wait_for(std::chrono::seconds(0)) == std::future_status::ready)
    {
        verifyTask.reset();
        verifyStopSource.reset();
    }
}

void models::InstanceConfig::WaitForVerifyToFinish()
{
    if (!verifyTask.has_value())
        return;

    if (verifyStopSource.has_value())
        verifyStopSource->request_stop();

    verifyTask->wait();
}

std::expected<void, models::UpdaterFailure> models::InstanceConfig::VerifyReleaseIntegrity(std::stop_token stopToken)
{
    if (stopToken.stop_requested())
        return VerificationFailure("Verification cancelled");
    const auto* selected = GetSelectedRelease();
    if (!selected || selected->localTempFilePath.empty())
        return VerificationFailure("No downloaded release selected for verification");
    const auto& release = *selected;
    const auto& tempFile = release.localTempFilePath;

    if (release.checksum)
    {
        const auto& hash = *release.checksum;
        if (strictVerification && hash.checksumAlg != ChecksumAlgorithm::SHA256)
            return VerificationFailure("Strict verification requires a SHA-256 checksum");
        const auto computed = crypto::HashFile(tempFile, hash.checksumAlg, stopToken);
        if (!computed)
            return VerificationFailure(computed.error());
        if (!util::icompare(*computed, hash.checksum))
            return VerificationFailure(std::format("Checksum mismatch: expected {}, got {}", hash.checksum, *computed),
                                       NV_E_CHECKSUM_MISMATCH);
        spdlog::info("Checksum verification passed");
    }
    else if (strictVerification)
    {
        return VerificationFailure("No checksum provided by the update server and strict verification is enabled");
    }
    else
    {
        spdlog::warn("Checksum verification: no checksum provided, skipping (relaxed mode)");
    }

    if (stopToken.stop_requested())
        return VerificationFailure("Verification cancelled");

    if (!strictVerification && merged.signatureVerificationMode == SignatureVerificationMode::Disabled)
    {
        spdlog::info("Authenticode verification is disabled by configuration");
        return {};
    }

    // Web strips per-release overrides from unverified manifests before storing
    // them. Also enforce build-time trust, local authority and CLI strict mode here.
    bool allowReleaseOverrides = false;
#if defined(NV_MANIFEST_PUBLIC_KEY)
    allowReleaseOverrides = !strictVerification && authority != Authority::Local;
#endif
    const auto policy = strictVerification ? SignatureComparisonPolicy::Strict :
        (allowReleaseOverrides ? release.signaturePolicy.value_or(merged.signaturePolicy) : merged.signaturePolicy);
    const auto strategy = allowReleaseOverrides ?
        release.signatureStrategy.value_or(merged.signatureStrategy) : merged.signatureStrategy;
    const auto& pins = allowReleaseOverrides && release.signature ? release.signature : merged.signatureConfig;
    return VerifySetupSignature(tempFile, pins, policy, strategy);
}

std::expected<void, models::UpdaterFailure> models::InstanceConfig::VerifySetupSignature(
    const std::filesystem::path& filePath,
    const std::optional<models::SignatureConfig>& releaseSig,
    models::SignatureComparisonPolicy policy,
    models::SignatureVerificationStrategy strategy) const
{
    if (policy != SignatureComparisonPolicy::Relaxed && policy != SignatureComparisonPolicy::Strict)
        return VerificationFailure("Invalid publisher signature comparison policy");

    const bool hasPins = releaseSig && HasAnyPin(*releaseSig);
    if (policy == SignatureComparisonPolicy::Strict && releaseSig && !hasPins)
        return VerificationFailure("Strict verification requires a non-empty configured publisher pin");

    const auto certificate = crypto::VerifyAuthenticode(filePath);
    if (!certificate)
    {
        if (crypto::IsUnsignedAuthenticodeStatus(certificate.error()))
        {
            if (!strictVerification && merged.signatureVerificationMode == SignatureVerificationMode::WhenPresent)
            {
                spdlog::warn("Authenticode verification: file is unsigned, accepting (WhenPresent mode)");
                return {};
            }
            return VerificationFailure("File is not signed");
        }
        return VerificationFailure(std::format("Authenticode chain validation failed ({:#x})",
                                               static_cast<unsigned long>(certificate.error())));
    }

    if (!releaseSig && strategy == SignatureVerificationStrategy::FromUpdaterBinary &&
        isUpdaterSigned && !appCertInfo.SubjectName.empty())
    {
        const auto info = crypto::ExtractSignatureInformation(certificate->get());
        if (!info)
            return VerificationFailure(info.error());
        if (!CertificateNamesMatch(appCertInfo.SubjectName, info->SubjectName))
            return VerificationFailure("Setup publisher does not match updater publisher", NV_E_PUBLISHER_MISMATCH);
        spdlog::info("Authenticode chain valid and publisher matches updater");
        return {};
    }

    if (!hasPins)
    {
        if (policy == SignatureComparisonPolicy::Strict)
            return VerificationFailure("Strict verification requires a publisher pin but none could be resolved "
                                       "(check signatureStrategy / signatureConfig settings)");
        spdlog::info("Authenticode chain valid, no publisher pin configured (relaxed mode)");
        return {};
    }

    const auto& pins = *releaseSig;
    if (HasPin(pins.subjectName) || HasPin(pins.issuerName) || HasPin(pins.serialNumber))
    {
        const auto info = crypto::ExtractSignatureInformation(certificate->get());
        if (!info)
            return VerificationFailure(info.error());
        if (!NamePinMatches(pins.subjectName, info->SubjectName) ||
            !NamePinMatches(pins.issuerName, info->IssuerName) ||
            !HexPinMatches(pins.serialNumber, info->SerialNumber))
            return VerificationFailure("Publisher certificate does not match the configured pin", NV_E_PUBLISHER_MISMATCH);
    }

    for (const auto& [pin, property] : {
             std::pair{&pins.thumbprintSha1, CERT_SHA1_HASH_PROP_ID},
             std::pair{&pins.thumbprintSha256, CERT_SHA256_HASH_PROP_ID}})
    {
        if (!HasPin(*pin))
            continue;
        const auto actual = crypto::CertificateThumbprint(certificate->get(), property);
        if (!actual)
            return VerificationFailure(actual.error());
        if (!HexPinMatches(*pin, *actual))
            return VerificationFailure("Publisher certificate does not match the configured pin", NV_E_PUBLISHER_MISMATCH);
    }

    spdlog::info("Authenticode chain valid and publisher matches configured pin");
    return {};
}

#if defined(NV_MANIFEST_PUBLIC_KEY)
namespace
{
    constexpr std::size_t kKeyIdSize = 8;
    constexpr std::size_t kPayloadOffset = 2 + kKeyIdSize;
    constexpr std::string_view kTrustedCommentPrefix = "trusted comment: ";
    constexpr std::string_view kUntrustedCommentPrefix = "untrusted comment: ";
    constexpr auto kVersionValueName = L"ManifestVersion";

    struct MinisignSignature
    {
        std::array<unsigned char, kPayloadOffset + crypto_sign_BYTES> packet;
        std::array<unsigned char, crypto_sign_BYTES> globalSignature;
        std::string_view trustedComment;
    };

    template <std::size_t Size>
    bool DecodeMinisignBase64(const std::string_view input, std::array<unsigned char, Size>& output)
    {
        if (input.size() != sodium_base64_ENCODED_LEN(Size, sodium_base64_VARIANT_ORIGINAL) - 1)
            return false;
        std::size_t length = 0;
        return sodium_base642bin(output.data(), output.size(), input.data(), input.size(), nullptr,
                                &length, nullptr, sodium_base64_VARIANT_ORIGINAL) == 0 &&
               length == output.size();
    }

    std::expected<MinisignSignature, std::string> ParseMinisigFile(std::string_view sidecar)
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

    std::expected<std::wstring, std::string> CurrentUserSid()
    {
        HANDLE rawToken = nullptr;
        if (!OpenProcessToken(GetCurrentProcess(), TOKEN_QUERY, &rawToken))
            return std::unexpected(std::format("OpenProcessToken failed ({})", GetLastError()));
        const winapi::UniqueHandle token(rawToken);
        DWORD length = 0;
        if (GetTokenInformation(token.get(), TokenUser, nullptr, 0, &length) ||
            GetLastError() != ERROR_INSUFFICIENT_BUFFER || length < sizeof(TOKEN_USER))
            return std::unexpected("Could not determine size of user SID");
        std::vector<BYTE> buffer(length);
        if (!GetTokenInformation(token.get(), TokenUser, buffer.data(), length, &length))
            return std::unexpected(std::format("GetTokenInformation failed ({})", GetLastError()));
        LPWSTR sid = nullptr;
        if (!ConvertSidToStringSidW(reinterpret_cast<const TOKEN_USER*>(buffer.data())->User.Sid, &sid))
            return std::unexpected(std::format("ConvertSidToStringSidW failed ({})", GetLastError()));
        const auto freeSid = sg::make_scope_guard([sid] { LocalFree(sid); });
        return std::wstring(sid);
    }

    std::expected<std::optional<uint64_t>, std::string> ReadManifestVersion(const winreg::RegKey& key)
    {
        const auto result = key.TryGetQwordValue(kVersionValueName);
        if (result)
            return std::optional<uint64_t>(result.GetValue());
        const auto error = result.GetError();
        if (error.Code() == ERROR_FILE_NOT_FOUND)
            return std::nullopt;
        return std::unexpected(std::format("Could not read manifest version from registry ({})", error.Code()));
    }
}

std::expected<void, std::string> models::InstanceConfig::VerifyManifestSignature(
    const std::string& manifestBody, const std::string& minisigBody)
{
    if (sodium_init() < 0)
        return std::unexpected("Failed to initialize libsodium");

    std::array<unsigned char, kPayloadOffset + crypto_sign_PUBLICKEYBYTES> key;
    if (!DecodeMinisignBase64(NV_MANIFEST_PUBLIC_KEY, key) || key[0] != 'E' || key[1] != 'd')
        return std::unexpected("Invalid compiled-in manifest public key (NV_MANIFEST_PUBLIC_KEY)");

    const auto signature = ParseMinisigFile(minisigBody);
    if (!signature)
        return std::unexpected(signature.error());
    if (sodium_memcmp(signature->packet.data() + 2, key.data() + 2, kKeyIdSize) != 0)
        return std::unexpected("Manifest signature key ID does not match the compiled-in public key");

    const auto* publicKey = key.data() + kPayloadOffset;
    const auto* fileSignature = signature->packet.data() + kPayloadOffset;
    const auto* message = reinterpret_cast<const unsigned char*>(manifestBody.data());
    auto messageLength = manifestBody.size();
    std::array<unsigned char, crypto_generichash_BYTES_MAX> digest;
    if (signature->packet[1] == 'D')
    {
        // Minisign ED signs a BLAKE2b-512 digest with ordinary Ed25519, not Ed25519ph.
        if (crypto_generichash(digest.data(), digest.size(), message, messageLength, nullptr, 0) != 0)
            return std::unexpected("Failed to hash update manifest for signature verification");
        message = digest.data();
        messageLength = digest.size();
    }
    if (crypto_sign_verify_detached(fileSignature, message, messageLength, publicKey) != 0)
        return std::unexpected("Manifest signature is invalid");

    // The global signature covers the 64-byte file signature followed by the
    // exact trusted-comment bytes (excluding its line prefix and ending).
    std::string signedComment(reinterpret_cast<const char*>(fileSignature), crypto_sign_BYTES);
    signedComment.append(signature->trustedComment);
    if (crypto_sign_verify_detached(signature->globalSignature.data(),
                                   reinterpret_cast<const unsigned char*>(signedComment.data()),
                                   signedComment.size(), publicKey) != 0)
        return std::unexpected("Manifest trusted comment signature is invalid");

    spdlog::info("VerifyManifestSignature: manifest signature valid");
    return {};
}

std::expected<void, models::UpdaterFailure> models::InstanceConfig::CheckAndUpdateManifestVersion(
    const std::optional<uint64_t> signedVersion) const
{
    const auto rollbackFailure = [](int exitCode = NV_E_SERVER_RESPONSE) {
        return std::unexpected(UpdaterFailure{exitCode,
            "Manifest downgrade protection rejected the update or could not access its rollback state."});
    };

    SHA256 channelHash;
    channelHash.add(channel.data(), channel.size());
    const auto scope = Utf8ToWide(GetStateIdentityHash() + "-" + channelHash.getHash());
    const auto sid = CurrentUserSid();
    if (!sid)
    {
        spdlog::error("Could not identify rollback state owner: {}", sid.error());
        return rollbackFailure();
    }

    // Serialize the read/compare/write across processes, including across
    // sessions sharing this HKCU hive, without coupling distinct users/channels.
    const auto mutexName = std::format(L"Global\\ViciusManifestVersion-{}-{}", *sid, scope);
    const winapi::UniqueHandle mutex(CreateMutexExW(nullptr, mutexName.c_str(), 0, SYNCHRONIZE | MUTEX_MODIFY_STATE));
    if (!mutex)
    {
        spdlog::error("Could not open manifest rollback lock ({})", GetLastError());
        return rollbackFailure();
    }
    const DWORD wait = WaitForSingleObject(mutex.get(), 5000);
    if (wait != WAIT_OBJECT_0 && wait != WAIT_ABANDONED)
    {
        spdlog::error("Could not acquire manifest rollback lock (status {:#x})", wait);
        return rollbackFailure();
    }
    const auto releaseMutex = sg::make_scope_guard([&mutex] { ReleaseMutex(mutex.get()); });

    const auto subKey = std::format(
        L"SOFTWARE\\Nefarius Software Solutions e.U.\\Vicius\\ManifestVersions\\v1\\{}", scope);
    winreg::RegKey key;
    if (const auto result = key.TryCreate(HKEY_CURRENT_USER, subKey, KEY_QUERY_VALUE | KEY_SET_VALUE); !result)
    {
        spdlog::error("Could not open/create manifest rollback state ({})", result.Code());
        return rollbackFailure();
    }

    const auto scopedVersion = ReadManifestVersion(key);
    if (!scopedVersion)
    {
        spdlog::error("{}", scopedVersion.error());
        return rollbackFailure();
    }

    auto stored = *scopedVersion;
    if (!stored)
    {
        // Older versions shared one high-water mark without recording a channel.
        // Use it as the initial floor, then keep each channel independent.
        const auto legacyKeyName = std::format(L"Software\\{}\\{}\\Vicius",
            ConvertAnsiToWide(manufacturer.empty() ? appFilename : manufacturer),
            ConvertAnsiToWide(product.empty() ? appFilename : product));
        winreg::RegKey legacyKey;
        if (const auto opened = legacyKey.TryOpen(HKEY_CURRENT_USER, legacyKeyName, KEY_QUERY_VALUE); opened)
        {
            const auto legacyVersion = ReadManifestVersion(legacyKey);
            if (!legacyVersion)
            {
                spdlog::error("{}", legacyVersion.error());
                return rollbackFailure();
            }
            stored = *legacyVersion;
        }
        else if (opened.Code() != ERROR_FILE_NOT_FOUND)
        {
            spdlog::error("Could not open legacy manifest rollback state ({})", opened.Code());
            return rollbackFailure();
        }
    }

    if (signedVersion.value_or(0) < stored.value_or(0))
    {
        if (signedVersion)
            spdlog::error("Manifest rollback detected (signed version {} < stored {})", *signedVersion, *stored);
        else
            spdlog::error("Versioned manifest required (stored version {})", *stored);
        return rollbackFailure(NV_E_MANIFEST_DOWNGRADE);
    }

    if (signedVersion && (!*scopedVersion || *signedVersion > **scopedVersion))
    {
        if (const auto write = key.TrySetQwordValue(kVersionValueName, *signedVersion); !write)
        {
            spdlog::error("Could not persist manifest version ({})", write.Code());
            return rollbackFailure();
        }
    }
    return {};
}
#endif // NV_MANIFEST_PUBLIC_KEY
