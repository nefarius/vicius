#include "framework.h"
#include "dll.h"
#include "../src/Raii.h"

#include <bcrypt.h>
#include <sddl.h>
#include <wincrypt.h>
#include <wintrust.h>
#include <softpub.h>

#include <array>
#include <charconv>
#include <limits>
#include <memory>
#include <optional>
#include <string_view>

#pragma comment(lib, "bcrypt.lib")
#pragma comment(lib, "advapi32.lib")
#pragma comment(lib, "crypt32.lib")
#pragma comment(lib, "wintrust.lib")

#if defined(_M_IX86)
// rundll32 looks up the undecorated entry point; x86 __stdcall decorates the export.
#pragma comment(linker, "/EXPORT:PerformUpdate=_PerformUpdate@16")
#endif

namespace
{
    using winapi::UniqueHandle;

    template <auto Close>
    struct Deleter
    {
        template <typename T>
        void operator()(T* resource) const noexcept { Close(resource); }
    };

    using UniqueCurl = std::unique_ptr<CURL, Deleter<curl_easy_cleanup>>;
    using UniqueCurlUrl = std::unique_ptr<CURLU, Deleter<curl_url_cleanup>>;
    using UniqueCurlString = std::unique_ptr<char, Deleter<curl_free>>;
    using UniqueArgv = std::unique_ptr<LPWSTR, Deleter<LocalFree>>;
    using UniqueAlgorithm = std::unique_ptr<void, decltype([](void* h) { BCryptCloseAlgorithmProvider(h, 0); })>;
    using UniqueHash = std::unique_ptr<void, Deleter<BCryptDestroyHash>>;

    struct SignerIdentity
    {
        std::wstring subject;
        std::wstring issuer;
        bool issuerIsOrganization;
    };

    std::expected<std::wstring, std::string> CertificateName(PCCERT_CONTEXT certificate, DWORD type,
                                                             DWORD flags, void* typeParameter = nullptr)
    {
        const DWORD length = CertGetNameStringW(certificate, type, flags, typeParameter, nullptr, 0);
        if (length == 0 || length > static_cast<DWORD>((std::numeric_limits<int>::max)()))
            return std::unexpected("Invalid verified signer name length");
        std::wstring name(length, L'\0');
        if (CertGetNameStringW(certificate, type, flags, typeParameter, name.data(), length) != length)
            return std::unexpected("Could not read the verified signer name");
        name.pop_back();
        if (name.find(L'\0') != std::wstring::npos)
            return std::unexpected("Verified signer name contains an embedded NUL");
        return name;
    }

    bool NamesMatch(std::wstring_view first, std::wstring_view second)
    {
        return !first.empty() && !second.empty() &&
            CompareStringOrdinal(first.data(), static_cast<int>(first.size()),
                                 second.data(), static_cast<int>(second.size()), TRUE) == CSTR_EQUAL;
    }

    bool SamePublisher(const SignerIdentity& first, const SignerIdentity& second)
    {
        return NamesMatch(first.subject, second.subject) &&
            first.issuerIsOrganization == second.issuerIsOrganization && NamesMatch(first.issuer, second.issuer);
    }

    std::string Win32Error(std::string_view action, DWORD error)
    {
        return std::format("{} failed (Win32 error {})", action, error);
    }

    std::string Utf8(std::wstring_view value)
    {
        if (value.empty()) return {};
        const auto size = static_cast<int>(value.size());
        const int length = WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), size, nullptr, 0, nullptr, nullptr);
        if (length == 0) return {};
        std::string result(length, '\0');
        if (!WideCharToMultiByte(CP_UTF8, WC_ERR_INVALID_CHARS, value.data(), size, result.data(), length, nullptr, nullptr))
            return {};
        return result;
    }

    constexpr char LowerAscii(char ch)
    {
        return ch >= 'A' && ch <= 'Z' ? static_cast<char>(ch + ('a' - 'A')) : ch;
    }

    struct ChecksumAlgorithm
    {
        LPCWSTR provider;
        size_t hexLength;
    };

    std::expected<ChecksumAlgorithm, std::string> ParseChecksum(std::string algorithm, const std::string& checksum)
    {
        std::ranges::transform(algorithm, algorithm.begin(), LowerAscii);
        const ChecksumAlgorithm info =
            algorithm == "sha256" ? ChecksumAlgorithm{BCRYPT_SHA256_ALGORITHM, 64} :
            algorithm == "sha1" ? ChecksumAlgorithm{BCRYPT_SHA1_ALGORITHM, 40} :
            algorithm == "md5" ? ChecksumAlgorithm{BCRYPT_MD5_ALGORITHM, 32} :
            ChecksumAlgorithm{nullptr, 0};
        if (!info.provider)
            return std::unexpected("Unsupported self-update checksum algorithm");
        if (checksum.size() != info.hexLength || !std::ranges::all_of(checksum, [](char c)
            { return (c >= '0' && c <= '9') || (LowerAscii(c) >= 'a' && LowerAscii(c) <= 'f'); }))
            return std::unexpected("Invalid self-update checksum format");
        return info;
    }

    std::expected<std::string, std::string> ComputeFileHash(HANDLE file, ChecksumAlgorithm algorithm)
    {
        BCRYPT_ALG_HANDLE rawAlgorithm = nullptr;
        if (BCryptOpenAlgorithmProvider(&rawAlgorithm, algorithm.provider, nullptr, 0) != 0)
            return std::unexpected("BCryptOpenAlgorithmProvider failed");
        const UniqueAlgorithm provider(rawAlgorithm);

        DWORD objectLength = 0, resultLength = 0;
        if (BCryptGetProperty(provider.get(), BCRYPT_OBJECT_LENGTH, reinterpret_cast<PUCHAR>(&objectLength),
                              sizeof(objectLength), &resultLength, 0) != 0)
            return std::unexpected("BCryptGetProperty(OBJECT_LENGTH) failed");
        std::vector<BYTE> object(objectLength), digest(algorithm.hexLength / 2);
        BCRYPT_HASH_HANDLE rawHash = nullptr;
        if (BCryptCreateHash(provider.get(), &rawHash, object.data(), objectLength, nullptr, 0, 0) != 0)
            return std::unexpected("BCryptCreateHash failed");
        const UniqueHash hash(rawHash);

        std::array<BYTE, 65536> buffer;
        for (;;)
        {
            DWORD count = 0;
            if (!ReadFile(file, buffer.data(), static_cast<DWORD>(buffer.size()), &count, nullptr))
                return std::unexpected(Win32Error("Reading the downloaded updater", GetLastError()));
            if (count == 0) break;
            if (BCryptHashData(hash.get(), buffer.data(), count, 0) != 0)
                return std::unexpected("BCryptHashData failed");
        }
        if (BCryptFinishHash(hash.get(), digest.data(), static_cast<ULONG>(digest.size()), 0) != 0)
            return std::unexpected("BCryptFinishHash failed");
        if (!SetFilePointerEx(file, LARGE_INTEGER{}, nullptr, FILE_BEGIN))
            return std::unexpected(Win32Error("Rewinding the downloaded updater", GetLastError()));

        constexpr char hex[] = "0123456789abcdef";
        std::string result;
        result.reserve(algorithm.hexLength);
        for (const BYTE byte : digest)
        {
            result += hex[byte >> 4];
            result += hex[byte & 0x0f];
        }
        return result;
    }

    struct TrustState
    {
        GUID policy = WINTRUST_ACTION_GENERIC_VERIFY_V2;
        WINTRUST_DATA data{};

        ~TrustState()
        {
            if (data.hWVTStateData)
            {
                data.dwStateAction = WTD_STATEACTION_CLOSE;
                WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &policy, &data);
            }
        }
    };

    std::expected<SignerIdentity, std::string> VerifyAuthenticode(const std::filesystem::path& path, HANDLE file)
    {
        WINTRUST_FILE_INFO fileInfo{};
        fileInfo.cbStruct = sizeof(fileInfo);
        fileInfo.pcwszFilePath = path.c_str();
        fileInfo.hFile = file;

        // Make sure signer zero corresponds to the signature Windows verified, even
        // when an EXE contains nested secondary signatures.
        WINTRUST_SIGNATURE_SETTINGS signature{};
        signature.cbStruct = sizeof(signature);
        signature.dwFlags = WSS_VERIFY_SPECIFIC;
        signature.dwIndex = 0;

        TrustState trust;
        trust.data.cbStruct = sizeof(trust.data);
        trust.data.dwUIChoice = WTD_UI_NONE;
        trust.data.fdwRevocationChecks = WTD_REVOKE_WHOLECHAIN;
        trust.data.dwUnionChoice = WTD_CHOICE_FILE;
        trust.data.pFile = &fileInfo;
        trust.data.dwStateAction = WTD_STATEACTION_VERIFY;
        trust.data.pSignatureSettings = &signature;
        // Keep timestamped signatures valid beyond the signing certificate's lifetime.
        trust.data.dwProvFlags = WTD_REVOCATION_CHECK_CHAIN | WTD_DISABLE_MD2_MD4;

        const LONG status = WinVerifyTrust(reinterpret_cast<HWND>(INVALID_HANDLE_VALUE), &trust.policy, &trust.data);
        if (status != ERROR_SUCCESS)
            return std::unexpected(std::format("WinVerifyTrust failed (status=0x{:08X})", static_cast<DWORD>(status)));

        // Read the verified primary signer's leaf, not a certificate from the
        // untrusted PKCS#7 bag or a timestamp countersigner.
        auto* provider = trust.data.hWVTStateData ? WTHelperProvDataFromStateData(trust.data.hWVTStateData) : nullptr;
        auto* signer = provider ? WTHelperGetProvSignerFromChain(provider, 0, FALSE, 0) : nullptr;
        auto* leaf = signer ? WTHelperGetProvCertFromChain(signer, 0) : nullptr;
        if (!leaf || !leaf->pCert)
            return std::unexpected("WinVerifyTrust did not return a verified signer certificate");
        auto subject = CertificateName(leaf->pCert, CERT_NAME_SIMPLE_DISPLAY_TYPE, 0);
        if (!subject) return std::unexpected(subject.error());
        if (subject->empty()) return std::unexpected("Verified signer has no subject name");

        // Match the same Windows subject representation as FromUpdaterBinary.
        // Use the issuer organization so routine leaf and intermediate rollover
        // can keep working without accepting a change of issuing organization.
        char organizationOid[] = szOID_ORGANIZATION_NAME;
        auto issuer = CertificateName(leaf->pCert, CERT_NAME_ATTR_TYPE, CERT_NAME_ISSUER_FLAG, organizationOid);
        if (!issuer) return std::unexpected(issuer.error());
        if (!issuer->empty())
            return SignerIdentity{std::move(*subject), std::move(*issuer), true};

        // Private CAs may not have an organization attribute; use their full
        // issuer name rather than silently dropping the issuer comparison.
        DWORD nameFormat = CERT_X500_NAME_STR;
        issuer = CertificateName(leaf->pCert, CERT_NAME_RDN_TYPE, CERT_NAME_ISSUER_FLAG, &nameFormat);
        if (!issuer) return std::unexpected(issuer.error());
        if (issuer->empty()) return std::unexpected("Verified signer has no issuer name");
        return SignerIdentity{std::move(*subject), std::move(*issuer), false};
    }

    struct Options
    {
        HANDLE parent = nullptr;
        HANDLE ready = nullptr;
        HANDLE proceed = nullptr;
        HANDLE adsGuard = nullptr;
        std::filesystem::path original;
        std::vector<std::string> urls;
        std::string checksum;
        std::string checksumAlg;
        std::string proxy;
        std::string dohUrl;
        std::string logLevel;
        bool noProxy = false;
        bool silent = false;
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
        bool allowLoopbackHttp = false;
#else
        static constexpr bool allowLoopbackHttp = false;
#endif
    };

    std::expected<HANDLE, std::string> InheritedHandle(std::wstring_view argument, bool optional = false)
    {
        if (optional && argument == L"0") return nullptr;
        const auto text = Utf8(argument);
        UINT_PTR value = 0;
        const auto end = text.data() + text.size();
        const auto parsed = std::from_chars(text.data(), end, value);
        if (!value || parsed.ec != std::errc{} || parsed.ptr != end)
            return std::unexpected("Invalid self-updater inherited handle");
        const auto handle = reinterpret_cast<HANDLE>(value);
        DWORD flags = 0;
        if (!GetHandleInformation(handle, &flags) || !(flags & HANDLE_FLAG_INHERIT))
            return std::unexpected("Missing self-updater inherited handle");
        return handle;
    }

    std::expected<Options, std::string> ReadOptions()
    {
        int argc = 0;
        const UniqueArgv argv(CommandLineToArgvW(GetCommandLineW(), &argc));
        if (!argv) return std::unexpected("Failed to parse rundll32 command line");

        if (argc < 7) return std::unexpected("Missing self-updater launch arguments");
        Options options;
        options.original = argv.get()[2];
        const auto parent = InheritedHandle(argv.get()[3]);
        const auto ready = InheritedHandle(argv.get()[4]);
        const auto proceed = InheritedHandle(argv.get()[5]);
        const auto adsGuard = InheritedHandle(argv.get()[6], true);
        if (!parent || !ready || !proceed || !adsGuard)
            return std::unexpected("Invalid self-updater launch capabilities");
        options.parent = *parent;
        options.ready = *ready;
        options.proceed = *proceed;
        options.adsGuard = *adsGuard;
        if (options.parent == options.ready || options.parent == options.proceed || options.ready == options.proceed ||
            options.adsGuard == options.parent || options.adsGuard == options.ready || options.adsGuard == options.proceed)
            return std::unexpected("Duplicate self-updater launch capabilities");
        std::string primaryUrl;
        // argv[1] is the DLL path and entry point. The target and capabilities
        // above cannot be overridden by manifest data. Consume option values
        // even if they start with '-'.
        for (int i = 7; i < argc; ++i)
        {
            const std::wstring_view arg = argv.get()[i];
            if (arg == L"--silent") options.silent = true;
            else if (arg == L"--no-proxy") options.noProxy = true;
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
            else if (arg == L"--allow-loopback-http") options.allowLoopbackHttp = true;
#endif
            else
            {
                if (++i >= argc) return std::unexpected("Missing self-updater option value");
                auto value = Utf8(argv.get()[i]);
                if (value.empty()) return std::unexpected("Empty or invalid self-updater option value");
                if (arg == L"--url") primaryUrl = std::move(value);
                else if (arg == L"--mirror-url") options.urls.emplace_back(std::move(value));
                else if (arg == L"--checksum") options.checksum = std::move(value);
                else if (arg == L"--checksum-alg") options.checksumAlg = std::move(value);
                else if (arg == L"--proxy") options.proxy = std::move(value);
                else if (arg == L"--doh-url") options.dohUrl = std::move(value);
                else if (arg == L"--log-level") options.logLevel = std::move(value);
                else return std::unexpected("Unknown self-updater option");
            }
        }
        if (primaryUrl.empty() || !options.original.is_absolute()
            || !options.original.has_filename())
            return std::unexpected("Missing or invalid self-updater URL or absolute path");
        options.urls.insert(options.urls.begin(), std::move(primaryUrl));
        return options;
    }

    std::expected<void, std::string> WaitForParent(HANDLE parent)
    {
        const DWORD wait = WaitForSingleObject(parent, 30000);
        if (wait == WAIT_OBJECT_0) return {};
        if (wait == WAIT_TIMEOUT) return std::unexpected("Timed out waiting for the self-updater parent process");
        return std::unexpected(Win32Error("Waiting for the self-updater parent process", GetLastError()));
    }

    // HTTPS may redirect only to HTTPS. Explicitly enabled test HTTP is direct and
    // loopback-only, with no redirects or proxy/DoH configuration.
    enum class Transport { Https, LoopbackHttp };

    std::expected<Transport, std::string> CheckUrl(const std::string& url, bool allowLoopbackHttp)
    {
        const auto separator = url.find("://");
        if (separator == std::string::npos)
            return std::unexpected("Missing self-updater URL scheme");
        std::string prefix = url.substr(0, separator);
        std::ranges::transform(prefix, prefix.begin(), LowerAscii);
        const UniqueCurlUrl parsed(curl_url());
        if (!parsed || curl_url_set(parsed.get(), CURLUPART_URL, url.c_str(), CURLU_DISALLOW_USER) != CURLUE_OK)
            return std::unexpected("Invalid self-updater URL");
        char* value = nullptr;
        if (curl_url_get(parsed.get(), CURLUPART_SCHEME, &value, 0) != CURLUE_OK)
            return std::unexpected("Missing self-updater URL scheme");
        const UniqueCurlString scheme(value);
        if (prefix == "https" && std::string_view(scheme.get()) == "https") return Transport::Https;
#if defined(NV_FLAGS_ALLOW_HTTP_DOWNLOAD)
        if (allowLoopbackHttp && prefix == "http" && std::string_view(scheme.get()) == "http")
        {
            // Check the literal host as well: curl canonicalizes alternate IPv4 spellings.
            auto authority = std::string_view(url).substr(separator + 3);
            authority = authority.substr(0, authority.find_first_of("/?#"));
            const auto end = authority.starts_with('[') ? authority.find(']') + 1 : authority.find(':');
            std::string literalHost(authority.substr(0, end));
            std::ranges::transform(literalHost, literalHost.begin(), LowerAscii);
            value = nullptr;
            if (curl_url_get(parsed.get(), CURLUPART_HOST, &value, 0) == CURLUE_OK)
            {
                const UniqueCurlString host(value);
                std::string name(host.get());
                std::ranges::transform(name, name.begin(), LowerAscii);
                if (name == literalHost && (name == "localhost" || name == "127.0.0.1" || name == "[::1]"))
                    return Transport::LoopbackHttp;
            }
        }
#else
        (void)allowLoopbackHttp;
#endif
        return std::unexpected("Self-updater URLs must use HTTPS");
    }

    size_t WriteDownload(char* data, size_t size, size_t count, void* context) noexcept
    {
        // libcurl guarantees size == 1 for CURLOPT_WRITEFUNCTION.
        DWORD written = 0;
        if (size != 1 || !WriteFile(context, data, static_cast<DWORD>(count), &written, nullptr))
            return 0;
        return written;
    }

    std::expected<void, std::string> Download(const std::string& url, Transport transport, const Options& options,
                                              HANDLE output)
    {
        if (!SetFilePointerEx(output, LARGE_INTEGER{}, nullptr, FILE_BEGIN) || !SetEndOfFile(output))
            return std::unexpected(Win32Error("Resetting the staged updater", GetLastError()));
        const UniqueCurl request(curl_easy_init());
        if (!request) return std::unexpected("Could not initialize the updater download");

        auto set = [&](CURLoption option, auto value)
        {
            return curl_easy_setopt(request.get(), option, value) == CURLE_OK;
        };
        const bool loopback = transport == Transport::LoopbackHttp;
        if (!set(CURLOPT_PROTOCOLS_STR, loopback ? "http" : "https")
            || !set(CURLOPT_REDIR_PROTOCOLS_STR, "https")
            || !set(CURLOPT_FOLLOWLOCATION, loopback ? 0L : 1L)
            || !set(CURLOPT_MAXREDIRS, 10L)
            || !set(CURLOPT_SSLVERSION, static_cast<long>(CURL_SSLVERSION_TLSv1_2))
            || !set(CURLOPT_CONNECTTIMEOUT, 60L)
            || !set(CURLOPT_LOW_SPEED_LIMIT, 1L)
            || !set(CURLOPT_LOW_SPEED_TIME, 300L)
            || !set(CURLOPT_URL, url.c_str())
            || !set(CURLOPT_WRITEFUNCTION, static_cast<curl_write_callback>(WriteDownload))
            || !set(CURLOPT_WRITEDATA, output))
            return std::unexpected("Could not configure self-updater download policy");

        if ((loopback || options.noProxy) && !set(CURLOPT_PROXY, ""))
            return std::unexpected("Could not disable the self-updater proxy");
        if (!loopback && !options.noProxy && !options.proxy.empty() && !set(CURLOPT_PROXY, options.proxy.c_str()))
            return std::unexpected("Could not configure the self-updater proxy");
        if (!loopback && !options.dohUrl.empty())
        {
            if (!CheckUrl(options.dohUrl, false))
                return std::unexpected("Self-updater DoH resolver URL must use HTTPS");
            if (!set(CURLOPT_DOH_URL, options.dohUrl.c_str()))
                return std::unexpected("Could not configure the self-updater DoH resolver");
        }

        const CURLcode result = curl_easy_perform(request.get());
        if (result != CURLE_OK) return std::unexpected(curl_easy_strerror(result));
        long response = 0;
        if (curl_easy_getinfo(request.get(), CURLINFO_RESPONSE_CODE, &response) != CURLE_OK || response != 200)
            return std::unexpected(std::format("Expected HTTP 200, got {}", response));
        if (!FlushFileBuffers(output))
            return std::unexpected(Win32Error("Flushing the staged updater", GetLastError()));
        return {};
    }

    std::expected<UniqueHandle, std::string> OpenForVerification(const std::filesystem::path& path)
    {
        UniqueHandle file(CreateFileW(path.c_str(), GENERIC_READ, FILE_SHARE_READ | FILE_SHARE_DELETE, nullptr,
                                      OPEN_EXISTING, FILE_FLAG_OPEN_REPARSE_POINT, nullptr));
        if (!file) return std::unexpected(Win32Error("Opening the updater for verification", GetLastError()));
        FILE_ATTRIBUTE_TAG_INFO attributes{};
        if (!GetFileInformationByHandleEx(file.get(), FileAttributeTagInfo, &attributes, sizeof(attributes)))
            return std::unexpected(Win32Error("Inspecting the updater before verification", GetLastError()));
        if ((attributes.FileAttributes & (FILE_ATTRIBUTE_DIRECTORY | FILE_ATTRIBUTE_REPARSE_POINT)) != 0)
            return std::unexpected("Updater path is a directory or reparse point");
        return file;
    }

    struct VerifiedFile
    {
        UniqueHandle handle;
        SignerIdentity identity;
    };

    std::expected<VerifiedFile, std::string> VerifyDownload(const std::filesystem::path& path,
                                                           const std::optional<ChecksumAlgorithm>& checksum,
                                                           const std::string& expectedChecksum)
    {
        auto file = OpenForVerification(path);
        if (!file) return std::unexpected(file.error());
        if (checksum)
        {
            const auto hash = ComputeFileHash(file->get(), *checksum);
            if (!hash) return std::unexpected(hash.error());
            if (!std::ranges::equal(*hash, expectedChecksum, [](char lhs, char rhs) { return lhs == LowerAscii(rhs); }))
                return std::unexpected("Self-updater checksum mismatch");
        }
        auto identity = VerifyAuthenticode(path, file->get());
        if (!identity) return std::unexpected(identity.error());
        return VerifiedFile{std::move(*file), std::move(*identity)};
    }

    struct Stage
    {
        std::filesystem::path directory;
        std::filesystem::path payload;
        std::filesystem::path backup;
        bool created = false;
        bool keepBackup = false;

        ~Stage()
        {
            if (!created) return;
            DeleteFileW(payload.c_str());
            if (!keepBackup) RemoveDirectoryW(directory.c_str());
        }
    };

    std::expected<void, std::string> CreateStage(Stage& stage, const std::filesystem::path& workDir)
    {
        for (int attempt = 0; attempt < 8; ++attempt)
        {
            unsigned long long nonce = 0;
            if (BCryptGenRandom(nullptr, reinterpret_cast<PUCHAR>(&nonce), sizeof(nonce),
                                BCRYPT_USE_SYSTEM_PREFERRED_RNG) != 0)
                return std::unexpected("Failed to generate a self-updater staging directory name");
            stage.directory = workDir / std::format(L".vicius-update-{:016x}", nonce);
            stage.payload = stage.directory / L"download.exe";
            stage.backup = stage.directory / L"backup.exe";
            if (CreateDirectoryW(stage.directory.c_str(), nullptr))
            {
                stage.created = true;
                return {};
            }
            const DWORD error = GetLastError();
            if (error != ERROR_ALREADY_EXISTS)
                return std::unexpected(Win32Error("Creating the self-updater staging directory", error));
        }
        return std::unexpected("Failed to reserve a unique self-updater staging directory");
    }

    std::expected<void, std::string> RestoreBackup(Stage& stage, const std::filesystem::path& original,
                                                   std::string_view action, DWORD operationError)
    {
        if (MoveFileExW(stage.backup.c_str(), original.c_str(), MOVEFILE_REPLACE_EXISTING | MOVEFILE_WRITE_THROUGH))
        {
            stage.keepBackup = false;
            return std::unexpected(Win32Error(action, operationError) + "; the original updater was restored");
        }
        const DWORD error = GetLastError();
        return std::unexpected(std::format("{}; {}. The original is preserved at '{}'",
                                          Win32Error(action, operationError), Win32Error("Restoring the original updater", error),
                                          Utf8(stage.backup.native())));
    }

    std::expected<void, std::string> SwapAndRelaunch(Stage& stage, const std::filesystem::path& original,
                                                     const std::filesystem::path& workDir,
                                                     UniqueHandle& installed, UniqueHandle& download)
    {
        // A Windows filename cannot contain a double quote. Build the writable command
        // line before the first move, and pin the executable via lpApplicationName.
        std::wstring command = L"\"" + original.native() + L"\" --install --skip-self-update";
        STARTUPINFOW startup{};
        startup.cb = sizeof(startup);
        startup.dwFlags = STARTF_USESHOWWINDOW;
        startup.wShowWindow = SW_HIDE;
        PROCESS_INFORMATION process{};

        if (!MoveFileExW(original.c_str(), stage.backup.c_str(), MOVEFILE_WRITE_THROUGH))
            return std::unexpected(Win32Error("Backing up the original updater", GetLastError()));
        stage.keepBackup = true;

        auto restore = [&](std::string_view action, DWORD error)
        {
            installed.reset();
            download.reset();
            return RestoreBackup(stage, original, action, error);
        };
        if (!MoveFileExW(stage.payload.c_str(), original.c_str(), MOVEFILE_WRITE_THROUGH))
            return restore("Moving the verified updater into place", GetLastError());

        if (!CreateProcessW(original.c_str(), command.data(), nullptr, nullptr, FALSE, CREATE_NO_WINDOW,
                            nullptr, workDir.c_str(), &startup, &process))
            return restore("Starting the verified updater", GetLastError());
        const UniqueHandle child(process.hProcess), thread(process.hThread);
        return {};
    }

    std::expected<void, std::string> Update(const Options& options)
    {
        std::optional<ChecksumAlgorithm> checksum;
        if (!options.checksum.empty())
        {
            const auto algorithm = ParseChecksum(options.checksumAlg.empty() ? "sha256" : options.checksumAlg,
                                                 options.checksum);
            if (!algorithm) return std::unexpected(algorithm.error());
            checksum = *algorithm;
        }
        else if (!options.checksumAlg.empty())
            return std::unexpected("Checksum algorithm was supplied without a checksum");

        if (const auto wait = WaitForParent(options.parent); !wait)
            return std::unexpected(wait.error());

        curlpp::Cleanup curl;
        const auto workDir = options.original.parent_path();
        Stage stage;
        if (const auto staged = CreateStage(stage, workDir); !staged)
            return std::unexpected(staged.error());

        PSECURITY_DESCRIPTOR rawOwner = nullptr;
        if (!options.adsGuard && !ConvertStringSecurityDescriptorToSecurityDescriptorW(
                L"O:BA", SDDL_REVISION_1, &rawOwner, nullptr))
            return std::unexpected(Win32Error("Preparing the elevated updater file owner", GetLastError()));
        const std::unique_ptr<void, Deleter<LocalFree>> elevatedOwner(rawOwner);
        SECURITY_ATTRIBUTES elevatedSecurity{sizeof(elevatedSecurity), elevatedOwner.get(), FALSE};

        std::string lastError = "No download candidates";
        for (size_t i = 0; i < options.urls.size(); ++i)
        {
            const auto transport = CheckUrl(options.urls[i], options.allowLoopbackHttp);
            if (!transport)
            {
                lastError = transport.error();
                spdlog::warn("Skipping self-updater candidate {}: {}", i + 1, lastError);
                continue;
            }
            bool downloaded = false;
            {
                // The elevated bootstrap accepts only an administrator-owned
                // installation. Keep that owner on the replacement as well.
                // With no explicit DACL, the file inherits the protected
                // installation directory's access rules through the stage.
                const UniqueHandle output(CreateFileW(stage.payload.c_str(), GENERIC_WRITE, 0,
                                                      elevatedOwner ? &elevatedSecurity : nullptr, CREATE_NEW,
                                                      FILE_ATTRIBUTE_NORMAL, nullptr));
                if (!output) return std::unexpected(Win32Error("Opening the staged updater for download", GetLastError()));
                for (int attempt = 1; attempt <= 3; ++attempt)
                {
                    if (auto result = Download(options.urls[i], *transport, options, output.get()))
                    {
                        downloaded = true;
                        break;
                    }
                    else lastError = result.error();
                    spdlog::warn("Self-updater candidate {}, attempt {}: {}", i + 1, attempt, lastError);
                }
            }
            if (!downloaded)
            {
                if (!DeleteFileW(stage.payload.c_str()))
                    return std::unexpected(Win32Error("Removing the failed download", GetLastError()));
                continue;
            }

            auto candidate = VerifyDownload(stage.payload, checksum, options.checksum);
            if (!candidate)
            {
                lastError = candidate.error();
                spdlog::warn("Self-updater candidate {} failed verification: {}", i + 1, lastError);
                if (!DeleteFileW(stage.payload.c_str()))
                    return std::unexpected(Win32Error("Removing the unverified download", GetLastError()));
                continue;
            }
            auto installed = OpenForVerification(options.original);
            if (!installed) return std::unexpected("Installed updater: " + installed.error());
            const auto installedIdentity = VerifyAuthenticode(options.original, installed->get());
            if (!installedIdentity) return std::unexpected("Installed updater: " + installedIdentity.error());
            if (!SamePublisher(candidate->identity, *installedIdentity))
            {
                lastError = "Downloaded updater's verified publisher does not match the installed updater";
                spdlog::warn("Self-updater candidate {} failed verification: {}", i + 1, lastError);
                candidate->handle.reset();
                if (!DeleteFileW(stage.payload.c_str()))
                    return std::unexpected(Win32Error("Removing the unverified download", GetLastError()));
                continue;
            }

            if (const auto swapped = SwapAndRelaunch(stage, options.original, workDir, *installed, candidate->handle); !swapped)
                return std::unexpected(swapped.error());
            installed->reset();
            if (!DeleteFileW(stage.backup.c_str()))
            {
                const DWORD error = GetLastError();
                // The ADS hosting this DLL may keep the backup mapped until rundll32 exits.
                if (!MoveFileExW(stage.backup.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT))
                    spdlog::warn("Could not remove updater backup '{}' (Win32 error {})",
                                 Utf8(stage.backup.native()), error);
                else
                    MoveFileExW(stage.directory.c_str(), nullptr, MOVEFILE_DELAY_UNTIL_REBOOT);
            }
            else stage.keepBackup = false;
            spdlog::info("Installed and launched the verified updater");
            return {};
        }
        return std::unexpected("Self-updater candidates exhausted: " + lastError);
    }
}

EXTERN_C DLL_API void CALLBACK PerformUpdate(HWND hwnd, HINSTANCE hinst, LPSTR lpszCmdLine, int nCmdShow)
{
    UNREFERENCED_PARAMETER(hinst);
    UNREFERENCED_PARAMETER(lpszCmdLine);
    UNREFERENCED_PARAMETER(nCmdShow);

    try
    {
        const auto options = ReadOptions();
        if (!options)
        {
            spdlog::error("{}", options.error());
            return;
        }
        auto sink = std::make_shared<spdlog::sinks::msvc_sink_mt>(false);
        auto logger = std::make_shared<spdlog::logger>("vicius-self-updater", sink);
        logger->set_level(magic_enum::enum_cast<spdlog::level::level_enum>(options->logLevel).value_or(spdlog::level::info));
        spdlog::set_default_logger(std::move(logger));

        const UniqueHandle parent(options->parent), ready(options->ready), proceed(options->proceed);
        UniqueHandle adsGuard(options->adsGuard);
        // The module is mapped now. Drop the child's ADS share lock before
        // the parent drops its own, so it won't prevent the later EXE swap.
        // An elevated worker inherits a separate staging lease until exit.
        adsGuard.reset();
        if (!SetEvent(ready.get()) || WaitForSingleObject(proceed.get(), 10000) != WAIT_OBJECT_0)
        {
            spdlog::error("Self-updater launch was not authorized by its parent");
            return;
        }

        if (const auto updated = Update(*options); !updated)
        {
            spdlog::error("Self-update failed: {}", updated.error());
            if (!options->silent)
                MessageBoxW(hwnd, L"Could not verify or install the downloaded updater. See the debug log for details.",
                            L"Self-update failed", MB_ICONERROR | MB_OK);
        }
    }
    catch (...)
    {
        OutputDebugStringW(L"Vicius: unexpected error during self-update.\n");
    }
}
