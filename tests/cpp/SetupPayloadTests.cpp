#include "DownloadFilename.h"
#include "PostponeWindow.h"
#include "SetupPayload.h"
#include "UpdateTrustPolicy.h"
#include "WindowsCommandLine.h"
#include "WindowsVersion.h"

#include <cstdio>
#include <initializer_list>
#include <optional>
#include <string>
#include <string_view>
#include <vector>

namespace
{
    int g_failed = 0;

    void Fail(const char* name, const std::string& detail)
    {
        std::fprintf(stderr, "FAIL %s: %s\n", name, detail.c_str());
        ++g_failed;
    }

    void ExpectEq(const char* name, const std::optional<std::string>& actual, const char* expected)
    {
        if (!actual.has_value())
        {
            Fail(name, "expected '" + std::string(expected) + "' got nullopt");
            return;
        }
        if (*actual != expected)
        {
            Fail(name, "expected '" + std::string(expected) + "' got '" + *actual + "'");
        }
    }

    void ExpectNone(const char* name, const std::optional<std::string>& actual)
    {
        if (actual.has_value())
        {
            Fail(name, "expected nullopt got '" + *actual + "'");
        }
    }

    void ExpectTrue(const char* name, bool actual)
    {
        if (!actual)
        {
            Fail(name, "expected true");
        }
    }

    void ExpectFalse(const char* name, bool actual)
    {
        if (actual)
        {
            Fail(name, "expected false");
        }
    }

    std::vector<std::byte> Bytes(std::string_view text)
    {
        std::vector<std::byte> out;
        out.reserve(text.size());
        for (const unsigned char c : text)
        {
            out.push_back(std::byte{c});
        }
        return out;
    }

    std::vector<std::byte> Bytes(std::initializer_list<unsigned char> raw)
    {
        std::vector<std::byte> out;
        out.reserve(raw.size());
        for (const unsigned char c : raw)
        {
            out.push_back(std::byte{c});
        }
        return out;
    }

    std::vector<std::byte> WithPrefix(std::initializer_list<unsigned char> prefix, std::string_view rest)
    {
        auto out = Bytes(prefix);
        for (const unsigned char c : rest)
        {
            out.push_back(std::byte{c});
        }
        return out;
    }
}

int main()
{
    using setuppayload::ExtensionFromUrl;
    using setuppayload::IsShellScriptExtension;
    using setuppayload::LooksLikeCompoundFile;
    using setuppayload::LooksLikeScriptText;
    using setuppayload::LooksLikeText;
    using setuppayload::NormalizeArchivePath;

    ExpectEq("msi url", ExtensionFromUrl("https://buildbot.example/builds/Vestigo/latest/Vestigo.msi"), "msi");
    ExpectEq("upper exe", ExtensionFromUrl("https://example.com/setup.EXE"), "exe");
    ExpectEq("query", ExtensionFromUrl("https://example.com/setup.EXE?token=abc"), "exe");
    ExpectEq("fragment", ExtensionFromUrl("https://example.com/file.msi#section"), "msi");
    ExpectEq("query and fragment", ExtensionFromUrl("https://example.com/file.Zip?x=1#y"), "zip");
    ExpectEq("single char", ExtensionFromUrl("https://example.com/file.a"), "a");
    ExpectEq("eight chars", ExtensionFromUrl("https://example.com/file.abcdefgh"), "abcdefgh");
    ExpectEq("dotfile", ExtensionFromUrl("https://example.com/.msi"), "msi");
    ExpectEq("backslash", ExtensionFromUrl("https://example.com/dir\\payload.MSI"), "msi");

    ExpectNone("no extension", ExtensionFromUrl("https://example.com/artifact"));
    ExpectNone("host only", ExtensionFromUrl("https://example.com"));
    ExpectNone("host with query", ExtensionFromUrl("https://example.com?name=setup.msi"));
    ExpectNone("host with slash", ExtensionFromUrl("https://example.com/"));
    ExpectNone("trailing slash", ExtensionFromUrl("https://example.com/dir/"));
    ExpectNone("dotted directory", ExtensionFromUrl("https://example.com/setup.msi/"));
    ExpectNone("empty extension", ExtensionFromUrl("https://example.com/file."));
    ExpectNone("nine chars", ExtensionFromUrl("https://example.com/file.abcdefghi"));
    ExpectNone("hyphen", ExtensionFromUrl("https://example.com/file.ms-i"));
    ExpectNone("space", ExtensionFromUrl("https://example.com/file.ms i"));
    ExpectNone("plus", ExtensionFromUrl("https://example.com/file.c++"));
    ExpectNone("traversal segment", ExtensionFromUrl("https://example.com/foo.msi/../../etc/passwd"));
    ExpectNone("dotdot", ExtensionFromUrl("https://example.com/foo.msi/.."));
    ExpectNone("query only dot", ExtensionFromUrl("https://example.com/file?name=foo.msi"));
    ExpectNone("empty", ExtensionFromUrl(""));

    const auto compound = Bytes({0xD0, 0xCF, 0x11, 0xE0, 0xA1, 0xB1, 0x1A, 0xE1, 0x00, 0x00});
    const auto pe = Bytes({0x4D, 0x5A, 0x90, 0x00, 0x03, 0x00, 0x00, 0x00});
    const auto zip = Bytes({0x50, 0x4B, 0x03, 0x04, 0x14, 0x00, 0x00, 0x00});
    const auto html = Bytes("<!DOCTYPE html><html><body>error</body></html>");
    const auto htmlUpper = Bytes("<HTML><BODY>nope</BODY></HTML>");
    const auto xml = Bytes("  <?xml version=\"1.0\"?><error/>");
    const auto json = Bytes("{\"error\":\"not found\"}");
    const auto jsonArray = Bytes("[1, 2, 3]");
    const auto plain = Bytes("this is a plain text error page");
    const auto bomHtml = WithPrefix({0xEF, 0xBB, 0xBF}, "<!DOCTYPE html>");
    const auto utf16 = Bytes({0xFF, 0xFE, 0x3C, 0x00});

    ExpectTrue("compound signature", LooksLikeCompoundFile(compound));
    ExpectFalse("compound truncated", LooksLikeCompoundFile(std::span<const std::byte>(compound).first(7)));
    ExpectFalse("pe is not compound", LooksLikeCompoundFile(pe));
    ExpectFalse("zip is not compound", LooksLikeCompoundFile(zip));
    ExpectFalse("html is not compound", LooksLikeCompoundFile(html));
    ExpectFalse("empty is not compound", LooksLikeCompoundFile(std::span<const std::byte>{}));

    ExpectTrue("html", LooksLikeText(html));
    ExpectTrue("html upper", LooksLikeText(htmlUpper));
    ExpectTrue("xml", LooksLikeText(xml));
    ExpectTrue("json", LooksLikeText(json));
    ExpectTrue("json array", LooksLikeText(jsonArray));
    ExpectTrue("plain", LooksLikeText(plain));
    ExpectTrue("utf8 bom html", LooksLikeText(bomHtml));
    ExpectTrue("utf16 bom", LooksLikeText(utf16));
    ExpectFalse("pe is not text", LooksLikeText(pe));
    ExpectFalse("zip is not text", LooksLikeText(zip));
    ExpectFalse("compound is not text", LooksLikeText(compound));
    ExpectFalse("empty is not text", LooksLikeText(std::span<const std::byte>{}));

    ExpectTrue("non-ASCII UTF-8 text", LooksLikeText(Bytes("install \xC3\xA9 \xE2\x82\xAC \xF0\x9F\x8C\x8D")));
    ExpectFalse("UTF-8 invalid continuation", LooksLikeText(Bytes({0xE2, 0x82, 'A'}), true));
    ExpectFalse("UTF-8 overlong sequence", LooksLikeText(Bytes({0xC0, 0xAF})));
    ExpectFalse("UTF-8 surrogate", LooksLikeText(Bytes({0xED, 0xA0, 0x80})));
    ExpectFalse("UTF-8 invalid code point", LooksLikeText(Bytes({0xF4, 0x90, 0x80, 0x80})));
    ExpectFalse("UTF-8 incomplete file", LooksLikeText(Bytes({0xE2, 0x82})));
    ExpectTrue("UTF-8 partial probe", LooksLikeText(Bytes({0xE2, 0x82}), true));
    ExpectTrue("command script text", LooksLikeScriptText(Bytes("  @echo off\r\nexit /b 0")));
    ExpectFalse("HTML is not script text", LooksLikeScriptText(bomHtml));
    ExpectFalse("JSON is not script text", LooksLikeScriptText(json));
    ExpectFalse("UTF-16 markup is not script text", LooksLikeScriptText(utf16));

    ExpectTrue("batch extension", IsShellScriptExtension(L".BAT"));
    ExpectTrue("command extension", IsShellScriptExtension(L".cmd"));
    ExpectTrue("script extension", IsShellScriptExtension(L".VbS"));
    ExpectFalse("shell editor association is not a script runner", IsShellScriptExtension(L".ps1"));
    ExpectFalse("document extension is not executable", IsShellScriptExtension(L".txt"));
    ExpectFalse("extension required for shell fallback", IsShellScriptExtension(L""));

    ExpectEq("explicit ZIP root marker", NormalizeArchivePath("."), "");
    ExpectEq("relative ZIP path", NormalizeArchivePath("./assets/data.txt"), "assets/data.txt");
    ExpectEq("normalize ZIP separators", NormalizeArchivePath("assets\\data.txt"), "assets/data.txt");
    ExpectEq("ZIP directory marker", NormalizeArchivePath("assets\\"), "assets");
    ExpectNone("empty ZIP entry", NormalizeArchivePath(""));
    ExpectNone("ZIP path must be relative", NormalizeArchivePath("/assets/data.txt"));
    ExpectNone("ZIP path must use ordinary components", NormalizeArchivePath("assets/../data.txt"));
    ExpectNone("ZIP path must not use a device name", NormalizeArchivePath("assets/NUL.txt"));
    ExpectNone("ZIP path must not use a stream", NormalizeArchivePath("assets/data.txt:metadata"));
    ExpectNone("ZIP name must not alias trailing spaces", NormalizeArchivePath("assets/data.txt "));
    ExpectNone("DeleteIfPresent cannot name the install root", setuppayload::NormalizeDispositionPath("."));
    ExpectNone("DeleteIfPresent cannot escape the install root", setuppayload::NormalizeDispositionPath("../other"));
    ExpectEq("DeleteIfPresent names ordinary child paths",
             setuppayload::NormalizeDispositionPath("./assets\\obsolete.txt"), "assets/obsolete.txt");

    using winapi::QuoteWindowsArgument;
    ExpectTrue("empty argv element", QuoteWindowsArgument(std::string_view{}) == "\"\"");
    ExpectTrue("spaces in argv element", QuoteWindowsArgument(std::string_view("two words")) == R"("two words")");
    ExpectTrue("trailing slashes before closing quote",
               QuoteWindowsArgument(std::wstring_view(LR"(C:\Some Folder\)")) == LR"("C:\Some Folder\\")");
    ExpectTrue("slash before literal quote",
               QuoteWindowsArgument(std::string_view(R"(a\"b)")) == R"("a\\\"b")");
    const std::vector<std::string> arguments{
        "--add-header", "First=two words", "--other=unchanged", "--add-header=Second=a=b",
        "--add-header", "--silent-update", "--add-header=First=another value"
    };
    ExpectTrue("repeatable options retain every value and preserve order",
               updatercli::RepeatedOptionValues(arguments, "add-header") ==
                   std::vector<std::string>{"First=two words", "Second=a=b", "First=another value"});

    using downloadfilename::Candidate;
    ExpectTrue("quoted attachment filename with semicolon",
               Candidate(R"(attachment; FileName = "setup;preview.exe")") == "setup;preview.exe");
    ExpectFalse("ambiguous attachment filename",
                Candidate("attachment; filename=first.exe; filename=second.exe").has_value());
    ExpectFalse("unterminated quoted filename", Candidate("attachment; filename=\"setup.exe").has_value());
    ExpectFalse("attachment filename must be a basename", Candidate("attachment; filename=dir/setup.exe").has_value());
    ExpectFalse("attachment filename cannot end in a Windows aliasing dot",
                Candidate("attachment; filename=setup.exe.").has_value());

    constexpr auto now = postpone::WindowTicks * 2;
    ExpectTrue("postpone at current time", postpone::IsTimestampInPostponeWindow(now, now));
    ExpectTrue("one tick before postpone expiry",
               postpone::IsTimestampInPostponeWindow(now - postpone::WindowTicks + 1, now));
    ExpectFalse("postpone expires at exactly 24h",
                postpone::IsTimestampInPostponeWindow(now - postpone::WindowTicks, now));
    ExpectFalse("future postpone timestamp", postpone::IsTimestampInPostponeWindow(now + 1, now));
    ExpectFalse("future reading does not underflow", postpone::IsTimestampInPostponeWindow(1, 0));

    std::string version = "v2026.08.09.0042";
    windowsversion::Normalize(version);
    ExpectTrue("four-part Windows version becomes numeric build metadata", version == "2026.8.9+42");
    ExpectTrue("revisions compare numerically", windowsversion::CompareRevisions("10", "9") > 0);
    ExpectTrue("omitted and zero revisions compare equal", windowsversion::CompareRevisions("", "0") == 0);
    ExpectTrue("nonnumeric metadata does not become a revision", windowsversion::CompareRevisions("12.preview", "1") < 0);
    ExpectTrue("overflow is not a revision", windowsversion::Revision("18446744073709551616") == 0);

    struct Pins
    {
        std::optional<std::string> subjectName, issuerName, serialNumber, thumbprintSha1, thumbprintSha256;
    } pins{};
    ExpectFalse("omitted pins are not pins", updatetrust::HasAnyPin(pins));
    pins.subjectName = "";
    pins.thumbprintSha256 = "";
    ExpectFalse("empty pin values are not pins", updatetrust::HasAnyPin(pins));
    pins.issuerName = "Test publisher";
    ExpectTrue("non-empty issuer is a pin", updatetrust::HasAnyPin(pins));
    ExpectTrue("verified remote manifest may override", updatetrust::AllowsRemoteOverrides(true, false, false));
    ExpectFalse("unsigned remote manifest cannot override", updatetrust::AllowsRemoteOverrides(false, false, false));
    ExpectFalse("strict local verification cannot be overridden", updatetrust::AllowsRemoteOverrides(true, true, false));
    ExpectFalse("local authority cannot be overridden", updatetrust::AllowsRemoteOverrides(true, false, true));

    if (g_failed != 0)
    {
        std::fprintf(stderr, "%d assertion(s) failed\n", g_failed);
        return 1;
    }

    std::puts("SetupPayloadTests passed");
    return 0;
}
