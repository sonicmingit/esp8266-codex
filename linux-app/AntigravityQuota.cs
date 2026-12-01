using System.Text.Json;

namespace AIClockBridge.Linux;

static class AntigravityQuota
{
    static readonly JsonSerializerOptions Json = new(JsonSerializerDefaults.Web);

    public static async Task<IResult> Read(CancellationToken ct)
    {
        var path = Environment.GetEnvironmentVariable("AICLOCK_ANTIGRAVITY_QUOTA_FILE");
        if (string.IsNullOrWhiteSpace(path))
            return Results.NotFound(new { error = "未配置 Antigravity 套餐额度文件。" });

        try
        {
            using var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            var length = file.Length;
            if (length is < 1 or > 64 * 1024)
                return Unavailable();
            var bytes = new byte[(int)length];
            await file.ReadExactlyAsync(bytes, ct);
            var snapshot = JsonSerializer.Deserialize<Snapshot>(bytes, Json);
            if (snapshot is null || snapshot.CapturedAt == default || snapshot.Quotas is not { Count: > 0 } ||
                snapshot.Quotas.Values.Any(q => q is null || q.RemainingFraction is < 0 or > 1 || q.RemainingAmount is < 0))
                return Unavailable();

            return Results.Ok(snapshot);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return Unavailable();
        }
    }

    static IResult Unavailable() =>
        Results.Problem("暂时无法读取 Antigravity 套餐额度，请检查 CLI 状态栏和快照文件。", statusCode: 503);

    sealed record Snapshot(string? PlanTier, DateTimeOffset CapturedAt, Dictionary<string, Quota> Quotas);
    sealed record Quota(double? RemainingFraction, double? RemainingAmount, DateTimeOffset? ResetAt, bool Disabled)
    {
        public double? UsedPercent => RemainingFraction is double fraction ? Math.Round((1 - fraction) * 100, 2) : null;
    }
}
