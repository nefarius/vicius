namespace Nefarius.Vicius.Example.Server.Services;

internal static class RawResponse
{
    public static ValueTask WriteBytesAsync(this HttpResponse response, byte[] bytes, string contentType,
        CancellationToken ct)
    {
        response.ContentType = contentType;
        response.ContentLength = bytes.Length;
        return response.Body.WriteAsync(bytes, ct);
    }

    public static async Task WriteFileAsync(this HttpResponse response, string path, string contentType,
        CancellationToken ct)
    {
        await using FileStream stream = OpenRead(path);
        response.ContentType = contentType;
        response.ContentLength = stream.Length;
        await stream.CopyToAsync(response.Body, ct);
    }

    internal static FileStream OpenRead(string path) => new(path, FileMode.Open, FileAccess.Read, FileShare.Read,
        bufferSize: 64 * 1024, FileOptions.Asynchronous | FileOptions.SequentialScan);
}
