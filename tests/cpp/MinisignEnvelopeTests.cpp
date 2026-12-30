#include "MinisignEnvelope.h"

#include <cstdio>

namespace
{
    template <std::size_t Size>
    std::string Encode(const std::array<unsigned char, Size>& bytes)
    {
        std::array<char, sodium_base64_ENCODED_LEN(Size, sodium_base64_VARIANT_ORIGINAL)> encoded{};
        sodium_bin2base64(encoded.data(), encoded.size(), bytes.data(), bytes.size(), sodium_base64_VARIANT_ORIGINAL);
        return encoded.data();
    }

    int failures = 0;
    void Expect(bool condition, const char* message)
    {
        if (!condition)
        {
            std::fprintf(stderr, "%s\n", message);
            ++failures;
        }
    }
}

int main()
{
    // Synthetic framing fixture only; it is not a valid signature over a manifest.
    minisign::MinisignSignature fixture{};
    fixture.packet[0] = 'E';
    fixture.packet[1] = 'D';
    fixture.packet[2] = 42;
    const auto packet = Encode(fixture.packet);
    const auto global = Encode(fixture.globalSignature);
    const auto sidecar = "untrusted comment: fixture\r\n" + packet +
                         "\r\ntrusted comment: release metadata\r\n" + global + "\r\n";
    const auto parsed = minisign::ParseMinisigFile(sidecar);
    Expect(parsed.has_value(), "Expected the well-formed CRLF envelope to parse");
    if (parsed)
    {
        Expect(parsed->trustedComment == "release metadata", "Trusted comment text was not preserved");
        minisign::PublicKeyPacket key{};
        key[2] = 42;
        Expect(minisign::KeyIdMatches(*parsed, key), "Expected matching key IDs");
        key[2] = 43;
        Expect(!minisign::KeyIdMatches(*parsed, key), "Different key IDs must be rejected");
    }
    Expect(!minisign::ParseMinisigFile(sidecar + "extra\n"), "Extra lines must be rejected");
    Expect(!minisign::ParseMinisigFile(sidecar + '\0'), "NUL bytes must be rejected");
    Expect(!minisign::ParseMinisigFile("untrusted comment: fixture\nAAAA\ntrusted comment: release\n" + global),
           "Wrong-length packets must be rejected");
    return failures == 0 ? 0 : 1;
}
