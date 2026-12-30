using System.Diagnostics.CodeAnalysis;
using System.Globalization;
using System.Text.Json;
using System.Text.Json.Serialization;

namespace Nefarius.Vicius.Abstractions.Converters;

/// <summary>
///     <see cref="DateTimeOffset" /> to ISO 8601 (or custom formats) string (UTC) converter.
/// </summary>
[SuppressMessage("ReSharper", "UnusedType.Global")]
public sealed class DateTimeOffsetConverter : JsonConverter<DateTimeOffset>
{
    private readonly string _format;

    /// <inheritdoc />
    public DateTimeOffsetConverter(string format = "yyyy-MM-ddTHH:mm:ssZ")
    {
        _format = format;
    }

    /// <inheritdoc />
    public override void Write(Utf8JsonWriter writer, DateTimeOffset date, JsonSerializerOptions options)
    {
        writer.WriteStringValue(date.ToUniversalTime().ToString(_format, CultureInfo.InvariantCulture));
    }

    /// <inheritdoc />
    public override DateTimeOffset Read(ref Utf8JsonReader reader, Type typeToConvert, JsonSerializerOptions options)
    {
        string text = reader.GetString() ?? throw new JsonException("A timestamp cannot be null.");
        return DateTimeOffset.ParseExact(
            text,
            _format,
            CultureInfo.InvariantCulture,
            DateTimeStyles.AssumeUniversal);
    }
}
