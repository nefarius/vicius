using System.Text;
using System.Text.RegularExpressions;

using Markdig;
using Markdig.Syntax;
using Markdig.Syntax.Inlines;

namespace Nefarius.Vicius.Example.Server.Services;

internal static partial class ReleaseSummaryFormatter
{
    private static readonly MarkdownPipeline Pipeline = new MarkdownPipelineBuilder()
        .UsePipeTables()
        .UseEmphasisExtras()
        .Build();

    [GeneratedRegex(@"<!--[\s\S]*?-->")]
    private static partial Regex CommentRegex();

    internal static string Format(string? body)
    {
        string source = StripComments(body ?? string.Empty).Trim('\r', '\n');
        if (!source.Contains("http", StringComparison.OrdinalIgnoreCase))
            return source;

        // Use the Markdown tree only for source ranges. Rendering it back to Markdown
        // would change unrelated syntax, including linked image badges.
        SourceSpan[] protectedSpans = Markdown.Parse(source, Pipeline).Descendants()
            .Where(node => node is CodeBlock or CodeInline or HtmlBlock or HtmlInline
                or AutolinkInline or LinkInline or LinkReferenceDefinition)
            .Select(node => node.Span)
            .OrderBy(span => span.Start)
            .ToArray();

        StringBuilder? result = null;
        int copied = 0;
        int nextSpan = 0;
        for (int i = 0; i < source.Length;)
        {
            if (nextSpan < protectedSpans.Length && protectedSpans[nextSpan].Start <= i)
            {
                i = Math.Max(i, protectedSpans[nextSpan++].End + 1);
                continue;
            }

            if ((source[i] is 'h' or 'H') && IsLeftBoundary(source, i))
            {
                ReadOnlySpan<char> remaining = source.AsSpan(i);
                int schemeLength = remaining.StartsWith("https://", StringComparison.OrdinalIgnoreCase) ? 8
                    : remaining.StartsWith("http://", StringComparison.OrdinalIgnoreCase) ? 7 : 0;
                if (schemeLength != 0)
                {
                    int limit = nextSpan < protectedSpans.Length ? protectedSpans[nextSpan].Start : source.Length;
                    int end = FindUrlEnd(source, Math.Min(i + schemeLength, limit), limit);
                    if (end > i + schemeLength && Uri.TryCreate(source[i..end], UriKind.Absolute, out Uri? uri)
                        && uri.Host.Length != 0)
                    {
                        result ??= new StringBuilder(source.Length);
                        result.Append(source.AsSpan(copied, i - copied))
                            .Append('<').Append(source.AsSpan(i, end - i)).Append('>');
                        copied = end;
                        i = end;
                        continue;
                    }
                }
            }

            i++;
        }

        return result?.Append(source.AsSpan(copied)).ToString() ?? source;
    }

    private static string StripComments(string source)
    {
        if (!source.Contains("<!--", StringComparison.Ordinal))
            return source;

        StringBuilder? result = null;
        int copied = 0;
        foreach (MarkdownObject node in Markdown.Parse(source, Pipeline).Descendants())
        {
            SourceSpan span = node.Span;
            if (node is not (HtmlBlock or HtmlInline) || span.Start < copied
                || !source.AsSpan(span.Start).StartsWith("<!--", StringComparison.Ordinal))
                continue;

            // Legacy metadata is an HTML comment, but a comment example in a code
            // block or a link title is not. Preserve the rest of the original source.
            string original = source[span.Start..(span.End + 1)];
            string stripped = CommentRegex().Replace(original, string.Empty);
            if (original.Length == stripped.Length)
                continue;

            result ??= new StringBuilder(source.Length);
            result.Append(source.AsSpan(copied, span.Start - copied)).Append(stripped);
            copied = span.End + 1;
        }

        return result?.Append(source.AsSpan(copied)).ToString() ?? source;
    }

    private static bool IsLeftBoundary(string source, int index)
    {
        while (index > 0 && source[index - 1] is '*' or '_' or '~')
            index--;

        return index == 0 || char.IsWhiteSpace(source[index - 1]) || source[index - 1] is '(' or '[' or '{';
    }

    private static int FindUrlEnd(string source, int start, int limit)
    {
        int end = start;
        int parentheses = 0, brackets = 0, braces = 0;
        for (; end < limit; end++)
        {
            char c = source[end];
            if (char.IsWhiteSpace(c) || char.IsControl(c) || c is '<' or '>' or '`' or '"' or '\\' or '|')
                break;

            switch (c)
            {
                case '(': parentheses++; break;
                case ')': if (parentheses-- == 0) return TrimUrlPunctuation(source, start, end); break;
                case '[': brackets++; break;
                case ']': if (brackets-- == 0) return TrimUrlPunctuation(source, start, end); break;
                case '{': braces++; break;
                case '}': if (braces-- == 0) return TrimUrlPunctuation(source, start, end); break;
            }
        }

        return TrimUrlPunctuation(source, start, end);
    }

    private static int TrimUrlPunctuation(string source, int start, int end)
    {
        while (end > start && source[end - 1] is '.' or ',' or ';' or ':' or '!' or '?' or '*' or '_' or '~')
            end--;

        return end;
    }
}
