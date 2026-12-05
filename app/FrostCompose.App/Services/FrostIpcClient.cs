using System.Buffers.Binary;
using System.IO;
using System.IO.Pipes;
using System.Text;
using System.Text.Json;

namespace FrostCompose.App.Services;

public sealed record IpcCallResult(bool Ok, JsonElement? Result, string RawJson, string ErrorMessage);

/// <summary>
/// Length-prefixed (4-byte LE uint32 + UTF-8 JSON-RPC 2.0) Named Pipe client for fc_runtime.dll.
/// Uses per-call short-lived connections serialized by a SemaphoreSlim so CLI tools (fc_launcher.exe)
/// can share \\.\pipe\FrostCompose cleanly without pipe starvation.
/// </summary>
public sealed class FrostIpcClient : IDisposable
{
    public const string DefaultPipeName = "FrostCompose";
    public const int MaxMessageBytes = 4 * 1024 * 1024;

    private readonly string _pipeName;
    private readonly SemaphoreSlim _gate = new(1, 1);
    private int _nextId;

    private static readonly JsonSerializerOptions JsonOptions = new()
    {
        PropertyNameCaseInsensitive = true
    };

    public FrostIpcClient(string pipeName = DefaultPipeName)
    {
        _pipeName = pipeName;
    }

    public static string BuildRequestJson(int id, string method, object? parameters = null)
    {
        using var ms = new MemoryStream();
        using (var w = new Utf8JsonWriter(ms))
        {
            w.WriteStartObject();
            w.WriteString("jsonrpc", "2.0");
            w.WriteNumber("id", id);
            w.WriteString("method", method);
            if (parameters is string rawJson)
            {
                string trimmed = rawJson.Trim();
                if (!string.IsNullOrEmpty(trimmed) && trimmed != "{}")
                {
                    using var doc = JsonDocument.Parse(trimmed);
                    w.WritePropertyName("params");
                    doc.RootElement.WriteTo(w);
                }
            }
            else if (parameters is not null)
            {
                w.WritePropertyName("params");
                JsonSerializer.Serialize(w, parameters, parameters.GetType(), JsonOptions);
            }
            w.WriteEndObject();
        }
        return Encoding.UTF8.GetString(ms.ToArray());
    }

    public static byte[] EncodeFrame(string payloadUtf8)
    {
        byte[] body = Encoding.UTF8.GetBytes(payloadUtf8);
        byte[] frame = new byte[4 + body.Length];
        BinaryPrimitives.WriteUInt32LittleEndian(frame.AsSpan(0, 4), (uint)body.Length);
        Buffer.BlockCopy(body, 0, frame, 4, body.Length);
        return frame;
    }

    public static IpcCallResult ParseResponse(string rawJson)
    {
        if (string.IsNullOrWhiteSpace(rawJson))
        {
            return new IpcCallResult(false, null, "", "Empty IPC response");
        }
        try
        {
            using var doc = JsonDocument.Parse(rawJson);
            var root = doc.RootElement;
            if (root.TryGetProperty("error", out var errElem))
            {
                string msg = errElem.TryGetProperty("message", out var m)
                    ? (m.GetString() ?? "Unknown IPC error")
                    : errElem.GetRawText();
                return new IpcCallResult(false, null, rawJson, msg);
            }
            if (root.TryGetProperty("result", out var resElem))
            {
                return new IpcCallResult(true, resElem.Clone(), rawJson, "");
            }
            return new IpcCallResult(false, null, rawJson, "Malformed JSON-RPC response (missing result/error)");
        }
        catch (Exception ex)
        {
            return new IpcCallResult(false, null, rawJson, $"JSON parse error: {ex.Message}");
        }
    }

    public static async Task<bool> ReadExactAsync(Stream stream, byte[] buffer, int count, CancellationToken ct)
    {
        int offset = 0;
        while (offset < count)
        {
            int n = await stream.ReadAsync(buffer.AsMemory(offset, count - offset), ct).ConfigureAwait(false);
            if (n == 0) return false;
            offset += n;
        }
        return true;
    }

    public async Task<IpcCallResult> CallRawAsync(
        string method,
        object? parameters = null,
        int connectTimeoutMs = 800,
        int ioTimeoutMs = 10000,
        CancellationToken ct = default)
    {
        await _gate.WaitAsync(ct).ConfigureAwait(false);
        try
        {
            int id = Interlocked.Increment(ref _nextId);
            string reqJson = BuildRequestJson(id, method, parameters);
            byte[] reqFrame = EncodeFrame(reqJson);

            using var cts = CancellationTokenSource.CreateLinkedTokenSource(ct);
            cts.CancelAfter(connectTimeoutMs + ioTimeoutMs);

            using var pipe = new NamedPipeClientStream(".", _pipeName, PipeDirection.InOut, PipeOptions.Asynchronous);
            try
            {
                await pipe.ConnectAsync(connectTimeoutMs, cts.Token).ConfigureAwait(false);
            }
            catch (TimeoutException)
            {
                return new IpcCallResult(false, null, "", "Runtime IPC 未连接（Named Pipe 超时）");
            }
            catch (IOException ex)
            {
                return new IpcCallResult(false, null, "", $"IPC 连接失败: {ex.Message}");
            }

            await pipe.WriteAsync(reqFrame, cts.Token).ConfigureAwait(false);
            await pipe.FlushAsync(cts.Token).ConfigureAwait(false);

            byte[] lenBuf = new byte[4];
            if (!await ReadExactAsync(pipe, lenBuf, 4, cts.Token).ConfigureAwait(false))
            {
                return new IpcCallResult(false, null, "", "IPC 管道在读取响应长度前关闭");
            }

            uint respLen = BinaryPrimitives.ReadUInt32LittleEndian(lenBuf);
            if (respLen == 0 || respLen > MaxMessageBytes)
            {
                return new IpcCallResult(false, null, "", $"IPC 响应长度异常: {respLen}");
            }

            byte[] bodyBuf = new byte[respLen];
            if (!await ReadExactAsync(pipe, bodyBuf, (int)respLen, cts.Token).ConfigureAwait(false))
            {
                return new IpcCallResult(false, null, "", "IPC 响应体读取不完整");
            }

            string rawResp = Encoding.UTF8.GetString(bodyBuf);
            return ParseResponse(rawResp);
        }
        catch (OperationCanceledException)
        {
            return new IpcCallResult(false, null, "", "IPC 请求超时或已取消");
        }
        catch (Exception ex)
        {
            return new IpcCallResult(false, null, "", ex.Message);
        }
        finally
        {
            _gate.Release();
        }
    }

    public async Task<(bool Ok, T? Value, string Error)> CallAsync<T>(
        string method,
        object? parameters = null,
        int connectTimeoutMs = 800,
        int ioTimeoutMs = 10000,
        CancellationToken ct = default)
    {
        var raw = await CallRawAsync(method, parameters, connectTimeoutMs, ioTimeoutMs, ct).ConfigureAwait(false);
        if (!raw.Ok || raw.Result is null)
        {
            return (false, default, raw.ErrorMessage);
        }
        try
        {
            var val = raw.Result.Value.Deserialize<T>(JsonOptions);
            return (val is not null, val, val is null ? "Deserialized null" : "");
        }
        catch (Exception ex)
        {
            return (false, default, $"Deserialize {typeof(T).Name} failed: {ex.Message}");
        }
    }

    public void Dispose()
    {
        _gate.Dispose();
    }
}
