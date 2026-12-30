using System.Buffers.Binary;

using Nefarius.Vicius.Example.Server.Shared;

namespace Nefarius.Vicius.Example.Server.Tests;

public sealed class IconConverterTests
{
    [Theory]
    [InlineData(0U, 128U)]
    [InlineData(128U, 0U)]
    [InlineData(257U, 128U)]
    [InlineData(uint.MaxValue, 128U)]
    public void Dimensions_outside_the_ico_range_are_rejected(uint width, uint height)
    {
        Assert.Throws<ArgumentException>(() => IconConverter.PngToIcoBase64(CreateHeader(width, height)));
    }

    [Fact]
    public void The_first_chunk_must_be_a_complete_ihdr()
    {
        byte[] header = CreateHeader(128, 128);
        Assert.Throws<ArgumentException>(() => IconConverter.PngToIcoBase64(header[..32]));

        header[11] = 12;
        Assert.Throws<ArgumentException>(() => IconConverter.PngToIcoBase64(header));

        header[11] = 13;
        "IDAT"u8.CopyTo(header.AsSpan(12));
        Assert.Throws<ArgumentException>(() => IconConverter.PngToIcoBase64(header));
    }

    [Fact]
    public void Ico_entry_encodes_256_as_zero_and_preserves_the_png_bytes()
    {
        byte[] png = CreateHeader(256, 128);
        byte[] ico = Convert.FromBase64String(IconConverter.PngToIcoBase64(png));
        Assert.Equal(0, ico[6]);
        Assert.Equal(128, ico[7]);
        Assert.Equal(22U, BinaryPrimitives.ReadUInt32LittleEndian(ico.AsSpan(18)));
        Assert.Equal(png, ico[22..]);
    }

    private static byte[] CreateHeader(uint width, uint height)
    {
        byte[] png = new byte[33];
        byte[] signature = [0x89, 0x50, 0x4E, 0x47, 0x0D, 0x0A, 0x1A, 0x0A];
        signature.CopyTo(png, 0);
        BinaryPrimitives.WriteUInt32BigEndian(png.AsSpan(8, 4), 13);
        "IHDR"u8.CopyTo(png.AsSpan(12));
        BinaryPrimitives.WriteUInt32BigEndian(png.AsSpan(16, 4), width);
        BinaryPrimitives.WriteUInt32BigEndian(png.AsSpan(20, 4), height);
        return png;
    }
}
