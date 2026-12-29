using Nefarius.Vicius.Example.Server.Services;

namespace Nefarius.Vicius.Example.Server.Tests;

public sealed class ReleaseSummaryFormatterTests
{
    [Fact]
    public void Wraps_GitHub_release_links_without_changing_the_badge_or_line_endings()
    {
        const string pull = "https://github.com/nefarius/BthPS3/pull/187";
        const string compare = "https://github.com/nefarius/BthPS3/compare/setup-v3.2.1-r1...setup-v3.3.1";
        const string badge = "[![DonateEUR](http://example.org/donate.gif)](https://example.org/donate)";
        string body = $"\r\n<!-- old metadata -->\r\n{badge}\r\n\r\n## What's Changed\r\n"
                      + $"* Update by @dependabot[bot] in {pull}\r\n\r\n**Full Changelog**: {compare}\r\n";
        string expected = $"{badge}\r\n\r\n## What's Changed\r\n"
                          + $"* Update by @dependabot[bot] in <{pull}>\r\n\r\n**Full Changelog**: <{compare}>";

        Assert.Equal(expected, ReleaseSummaryFormatter.Format(body));
        Assert.Equal(expected, ReleaseSummaryFormatter.Format(expected));
    }

    [Fact]
    public void Leaves_existing_markup_and_code_unchanged()
    {
        const string body = """
                            [https://example.org/label](https://example.org/target "see https://example.org/title")
                            ![https://example.org/alt](https://example.org/image)
                            <https://example.org/already> and <img src="https://example.org/html">
                            `` `https://example.org/inline` ``

                            [ref]: https://example.org/reference "reference title"

                                https://example.org/indented

                            ````example
                            ```
                            https://example.org/backtick-fence
                            <!-- https://example.org/comment-in-code -->
                            ````

                            > ~~~
                            > https://example.org/tilde-fence
                            > ~~~
                            """;

        Assert.Equal(body, ReleaseSummaryFormatter.Format(body));
    }

    [Theory]
    [InlineData("(https://example.org/a(b)).", "(<https://example.org/a(b)>).")]
    [InlineData("See HTTPS://example.org/a...b, or http://example.org/x...", "See <HTTPS://example.org/a...b>, or <http://example.org/x>...")]
    [InlineData("**https://example.org/bold**", "**<https://example.org/bold>**")]
    [InlineData("See <!-- metadata -->https://example.org/link", "See <https://example.org/link>")]
    [InlineData("prefixhttps://example.org/no https://", "prefixhttps://example.org/no https://")]
    [InlineData(null, "")]
    public void Preserves_boundaries_and_sentence_punctuation(string? body, string expected)
    {
        Assert.Equal(expected, ReleaseSummaryFormatter.Format(body));
    }
}
