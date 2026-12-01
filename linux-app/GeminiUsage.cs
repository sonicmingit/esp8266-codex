using System.Text.Json;

namespace AIClockBridge.Linux;

static class GeminiUsage
{
    public static async Task<IResult> Read(CancellationToken ct)
    {
        var path = Environment.GetEnvironmentVariable("AICLOCK_GEMINI_TELEMETRY_FILE");
        if (string.IsNullOrWhiteSpace(path))
            return Results.NotFound(new { error = "未配置 Gemini CLI 遥测文件。" });

        try
        {
            using var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (file.Length > 32 * 1024 * 1024)
                return Results.Problem("Gemini CLI 遥测文件超过 32 MiB，请轮换日志。", statusCode: 503);

            var bytes = new byte[(int)file.Length];
            await file.ReadExactlyAsync(bytes, ct);
            var now = DateTimeOffset.UtcNow;
            var models = Parse(bytes, now);
            return Results.Ok(new { dateUtc = now.ToString("yyyy-MM-dd"),
                responses = models.Values.Sum(m => m.Responses),
                totalTokens = models.Values.Sum(m => m.TotalTokens), models });
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return Results.Problem("无法读取 Gemini CLI 遥测文件，请检查路径、权限和格式。", statusCode: 503);
        }
    }

    internal static SortedDictionary<string, ModelUsage> Parse(byte[] bytes, DateTimeOffset now)
    {
        var models = new SortedDictionary<string, ModelUsage>(StringComparer.Ordinal);
        // The CLI appends pretty-printed JSON objects. The last record can still be in flight.
        var reader = new Utf8JsonReader(bytes, isFinalBlock: false,
            new JsonReaderState(new JsonReaderOptions { AllowMultipleValues = true }));
        while (reader.Read() && JsonDocument.TryParseValue(ref reader, out var record))
        {
            using (record)
            {
                var root = record.RootElement;
                if (root.ValueKind != JsonValueKind.Object ||
                    !root.TryGetProperty("attributes", out var attributes) || attributes.ValueKind != JsonValueKind.Object)
                    continue;
                if (GetString(attributes, "event.name") != "gemini_cli.api_response" ||
                    !DateTimeOffset.TryParse(GetString(attributes, "event.timestamp"), out var timestamp) ||
                    timestamp.UtcDateTime.Date != now.UtcDateTime.Date ||
                    GetString(attributes, "model") is not { Length: > 0 } model ||
                    !attributes.TryGetProperty("total_token_count", out var value) ||
                    value.ValueKind != JsonValueKind.Number || !value.TryGetInt64(out var tokens) || tokens < 0)
                    continue;
                models.TryGetValue(model, out var current);
                models[model] = new(current.Responses + 1, current.TotalTokens + tokens);
            }
        }
        return models;
    }

    internal readonly record struct ModelUsage(int Responses, long TotalTokens);

    static string? GetString(JsonElement element, string key) =>
        element.TryGetProperty(key, out var value) && value.ValueKind == JsonValueKind.String ? value.GetString() : null;
}
