#include "MarkdownParserFlags.h"

#include <cstdio>
#include <cstring>
#include <string>
#include <vector>

namespace
{
    struct Link
    {
        std::string href;
        bool autolink = false;
    };

    struct ParseResult
    {
        std::vector<Link> links;
    };

    int EnterBlock(MD_BLOCKTYPE, void*, void*)
    {
        return 0;
    }

    int LeaveBlock(MD_BLOCKTYPE, void*, void*)
    {
        return 0;
    }

    int LeaveSpan(MD_SPANTYPE, void*, void*)
    {
        return 0;
    }

    int Text(MD_TEXTTYPE, const MD_CHAR*, MD_SIZE, void*)
    {
        return 0;
    }

    int EnterSpan(MD_SPANTYPE type, void* detail, void* userdata)
    {
        if (type != MD_SPAN_A)
            return 0;

        auto& result = *static_cast<ParseResult*>(userdata);
        const auto* link = static_cast<const MD_SPAN_A_DETAIL*>(detail);
        result.links.push_back({
            std::string(link->href.text, link->href.size),
            link->is_autolink != 0
        });
        return 0;
    }

    ParseResult Parse(const std::string& markdown, unsigned flags = markdown::ParserFlags)
    {
        ParseResult result;
        MD_PARSER parser{};
        parser.flags = flags;
        parser.enter_block = EnterBlock;
        parser.leave_block = LeaveBlock;
        parser.enter_span = EnterSpan;
        parser.leave_span = LeaveSpan;
        parser.text = Text;
        md_parse(markdown.c_str(), static_cast<MD_SIZE>(markdown.size()), &parser, &result);
        return result;
    }

    int g_failed = 0;

    void ExpectEq(const char* name, const std::string& actual, const char* expected)
    {
        if (actual != expected)
        {
            std::fprintf(stderr, "FAIL %s: expected '%s' got '%s'\n", name, expected, actual.c_str());
            ++g_failed;
        }
    }

    void ExpectEq(const char* name, size_t actual, size_t expected)
    {
        if (actual != expected)
        {
            std::fprintf(stderr, "FAIL %s: expected %zu got %zu\n", name, expected, actual);
            ++g_failed;
        }
    }

    void ExpectTrue(const char* name, bool actual)
    {
        if (!actual)
        {
            std::fprintf(stderr, "FAIL %s\n", name);
            ++g_failed;
        }
    }

    void ExpectSingleLink(const char* name, const char* text, const char* href,
                          unsigned flags = markdown::ParserFlags)
    {
        const auto result = Parse(text, flags);
        ExpectEq(name, result.links.size(), 1);
        if (result.links.size() == 1)
            ExpectEq(name, result.links.front().href, href);
    }
}

int main()
{
    const char* githubBody =
        "Full changelog: https://github.com/nefarius/BthPS3/compare/setup-v3.0.0-r6...setup-v3.2.0\n"
        "\n"
        "* diag by @nefarius in https://github.com/nefarius/BthPS3/pull/177\n"
        "* explicit [label](https://example.com/md-link)\n"
        "* already wrapped <https://example.com/angle>\n"
        "* keep code `https://example.com/code` as text\n";

    const ParseResult parsed = Parse(githubBody);
    ExpectEq("github body link count", parsed.links.size(), 4);
    ExpectEq("compare href", parsed.links.size() > 0 ? parsed.links[0].href : "",
             "https://github.com/nefarius/BthPS3/compare/setup-v3.0.0-r6...setup-v3.2.0");
    ExpectTrue("compare is autolink", parsed.links.size() > 0 && parsed.links[0].autolink);
    ExpectEq("pull href", parsed.links.size() > 1 ? parsed.links[1].href : "",
             "https://github.com/nefarius/BthPS3/pull/177");
    ExpectTrue("pull is autolink", parsed.links.size() > 1 && parsed.links[1].autolink);
    ExpectEq("markdown href", parsed.links.size() > 2 ? parsed.links[2].href : "",
             "https://example.com/md-link");
    ExpectTrue("markdown link is not autolink", parsed.links.size() > 2 && !parsed.links[2].autolink);
    ExpectEq("angle href", parsed.links.size() > 3 ? parsed.links[3].href : "",
             "https://example.com/angle");
    ExpectTrue("angle is autolink", parsed.links.size() > 3 && parsed.links[3].autolink);

    const unsigned legacyFlags = markdown::ParserFlags & ~MD_FLAG_PERMISSIVEURLAUTOLINKS;
    ExpectSingleLink("server-wrapped compare on a legacy client",
        "**Full Changelog**: <https://github.com/nefarius/BthPS3/compare/setup-v3.2.1-r1...setup-v3.3.1>",
        "https://github.com/nefarius/BthPS3/compare/setup-v3.2.1-r1...setup-v3.3.1", legacyFlags);

    ExpectSingleLink("raw BthPS3 compare with CRLF",
        "**Full Changelog**: https://github.com/nefarius/BthPS3/compare/setup-v3.2.1-r1...setup-v3.3.1\r\n",
        "https://github.com/nefarius/BthPS3/compare/setup-v3.2.1-r1...setup-v3.3.1");
    ExpectSingleLink("raw BthPS3 bot bullet with CRLF",
        "* Update by @dependabot[bot] in https://github.com/nefarius/BthPS3/pull/187\r\n",
        "https://github.com/nefarius/BthPS3/pull/187");
    ExpectSingleLink("trailing sentence ellipsis", "See https://example.com/foo... Next sentence.",
        "https://example.com/foo");
    ExpectSingleLink("bold URL with separator run", "**https://example.com/a...b**",
        "https://example.com/a...b");
    ExpectSingleLink("underlined URL with separator run", "_https://example.com/a--b_",
        "https://example.com/a--b");
    ExpectSingleLink("suffix separator runs", "https://example.com/a__b?x=a--b#c...d",
        "https://example.com/a__b?x=a--b#c...d");
    ExpectEq("host separators stay strict", Parse("https://example..com/foo").links.size(), 0);

    const ParseResult plain = Parse("Ordinary text with no URLs.");
    ExpectEq("plain text link count", plain.links.size(), 0);

    if (g_failed)
    {
        std::fprintf(stderr, "%d assertion(s) failed\n", g_failed);
        return 1;
    }

    std::puts("MarkdownAutolinkTests: OK");
    return 0;
}
