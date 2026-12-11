using System.Text.Json;

namespace AIClockBridge.Linux;

public static class AntigravityQuota
{
    static readonly JsonSerializerOptions Json = new(JsonSerializerDefaults.Web);

    public static async Task<IResult> Read(SettingsStore settings, CancellationToken ct)
    {
        var config = settings.Current;
        if (!config.AntigravityEnabled)
            return Results.NotFound(new { error = "未启用 Antigravity 套餐额度。", disabled = true });

        var envPath = settings.EnvironmentAntigravityQuotaFile;
        string path;
        if (envPath is not null)
        {
            path = envPath;
        }
        else
        {
            if (string.IsNullOrWhiteSpace(config.AntigravityQuotaFile))
                return Results.NotFound(new { error = "未配置 Antigravity 套餐额度文件。", unconfigured = true });
            try
            {
                path = SettingsStore.ResolveAntigravityQuotaPath(settings.DataDirectory, config.AntigravityQuotaFile);
            }
            catch (BridgeException)
            {
                return Unavailable();
            }
            if (!IsSymlinkSafeWithinDataDir(settings.DataDirectory, path))
                return Unavailable();
        }

        return await ReadSnapshotFile(path, ct);
    }

    public static async Task<Snapshot?> TryReadSnapshot(SettingsStore settings, CancellationToken ct)
    {
        var config = settings.Current;
        if (!config.AntigravityEnabled) return null;
        var envPath = settings.EnvironmentAntigravityQuotaFile;
        string path;
        if (envPath is not null) path = envPath;
        else
        {
            if (string.IsNullOrWhiteSpace(config.AntigravityQuotaFile)) return null;
            try { path = SettingsStore.ResolveAntigravityQuotaPath(settings.DataDirectory, config.AntigravityQuotaFile); }
            catch (BridgeException) { return null; }
            if (!IsSymlinkSafeWithinDataDir(settings.DataDirectory, path)) return null;
        }
        try
        {
            using var file = new FileStream(path, FileMode.Open, FileAccess.Read, FileShare.ReadWrite | FileShare.Delete);
            if (file.Length is < 1 or > 64 * 1024) return null;
            var bytes = new byte[(int)file.Length];
            await file.ReadExactlyAsync(bytes, ct);
            var snapshot = JsonSerializer.Deserialize<Snapshot>(bytes, Json);
            if (snapshot is null || snapshot.CapturedAt == default || snapshot.Quotas is not { Count: > 0 } ||
                snapshot.Quotas.Values.Any(q => q is null
                    || (q.RemainingFraction is double f && (!double.IsFinite(f) || f is < 0 or > 1))
                    || (q.RemainingAmount is double a && (!double.IsFinite(a) || a < 0))))
                return null;
            return snapshot;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return null;
        }
    }

    public static object ToFirmwarePayload(bool enabled, Snapshot? snapshot, TimeProvider clock)
    {
        if (!enabled || snapshot is null || snapshot.Quotas is not { Count: > 0 })
        {
            return new
            {
                enabled,
                status = "offline",
                primary_pct = (double?)null,
                primary_window_min = (int?)null,
                primary_reset_min = (int?)null,
                primary_reset_at = (long?)null,
                weekly_pct = (double?)null,
                weekly_window_min = (int?)null,
                weekly_reset_min = (int?)null,
                weekly_reset_at = (long?)null,
                plan_tier = snapshot?.PlanTier,
                needs_input = false
            };
        }

        var now = clock.GetUtcNow();
        var nowSec = now.ToUnixTimeSeconds();
        var active = snapshot.Quotas
            .Where(kv => (string.Equals(kv.Key, "gemini-5h", StringComparison.OrdinalIgnoreCase)
                    || string.Equals(kv.Key, "gemini-weekly", StringComparison.OrdinalIgnoreCase))
                && kv.Value is not null && !kv.Value.Disabled && kv.Value.UsedPercent is not null)
            .Select(kv =>
            {
                var used = Math.Clamp(kv.Value.UsedPercent!.Value, 0, 100);
                var resetAt = kv.Value.ResetAt is { } dt && dt.ToUnixTimeSeconds() > 86400 ? dt.ToUnixTimeSeconds() : (long?)null;
                var resetMin = resetAt is { } at ? (int?)Math.Max(0, (at - nowSec) / 60) : null;
                var isShort = string.Equals(kv.Key, "gemini-5h", StringComparison.OrdinalIgnoreCase);
                return (Id: kv.Key, Used: used, ResetAt: resetAt, ResetMin: resetMin, IsShort: isShort);
            })
            .ToList();

        var shortBuckets = active.Where(b => b.IsShort).OrderByDescending(b => b.Used).ToList();
        var longBuckets = active.Where(b => !b.IsShort).OrderByDescending(b => b.Used).ToList();
        var primary = shortBuckets.Count > 0 ? shortBuckets[0] : default;
        var weekly = longBuckets.Count > 0 ? longBuckets[0] : default;
        var hasPrimary = shortBuckets.Count > 0;
        var hasWeekly = longBuckets.Count > 0;

        return new
        {
            enabled = true,
            status = active.Count > 0 ? "idle" : "offline",
            primary_pct = hasPrimary ? (double?)primary.Used : null,
            primary_window_min = hasPrimary ? (int?)300 : null,
            primary_reset_min = hasPrimary ? primary.ResetMin : null,
            primary_reset_at = hasPrimary ? primary.ResetAt : null,
            weekly_pct = hasWeekly ? (double?)weekly.Used : null,
            weekly_window_min = hasWeekly ? (int?)10080 : null,
            weekly_reset_min = hasWeekly ? weekly.ResetMin : null,
            weekly_reset_at = hasWeekly ? weekly.ResetAt : null,
            plan_tier = snapshot.PlanTier,
            needs_input = false
        };
    }

    internal static async Task<IResult> ReadSnapshotFile(string path, CancellationToken ct)
    {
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
                snapshot.Quotas.Values.Any(q => q is null
                    || (q.RemainingFraction is double f && (!double.IsFinite(f) || f is < 0 or > 1))
                    || (q.RemainingAmount is double a && (!double.IsFinite(a) || a < 0))))
                return Unavailable();

            return Results.Ok(snapshot);
        }
        catch (Exception e) when (e is FileNotFoundException or DirectoryNotFoundException)
        {
            return Results.Problem("未找到 Antigravity 快照文件，请在 CLI 运行 /usage 刷新额度，或检查导出脚本与路径配置。", statusCode: 503);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return Unavailable();
        }
    }

    static bool IsSymlinkSafeWithinDataDir(string dataDirectory, string resolvedPath)
    {
        try
        {
            var dataRoot = Path.TrimEndingDirectorySeparator(Path.GetFullPath(dataDirectory));
            var realDataRoot = ResolveRealDirectoryPath(dataRoot);
            if (!SettingsStore.IsPathInsideDirectory(dataRoot, resolvedPath))
                return false;

            var relative = Path.GetRelativePath(dataRoot, resolvedPath);
            var segments = relative.Split([Path.DirectorySeparatorChar, Path.AltDirectorySeparatorChar], StringSplitOptions.RemoveEmptyEntries);
            var current = dataRoot;
            for (var i = 0; i < segments.Length; i++)
            {
                current = Path.Combine(current, segments[i]);
                var isLast = i == segments.Length - 1;
                FileSystemInfo info = isLast ? new FileInfo(current) : new DirectoryInfo(current);
                if (!info.Exists)
                    continue;
                if (info.LinkTarget is not null)
                {
                    var target = info.ResolveLinkTarget(returnFinalTarget: true);
                    if (target is null)
                        return false;
                    var targetFull = Path.TrimEndingDirectorySeparator(Path.GetFullPath(target.FullName));
                    if (!SettingsStore.IsPathInsideDirectory(dataRoot, targetFull)
                        && !SettingsStore.IsPathInsideDirectory(realDataRoot, targetFull))
                        return false;
                }
            }
            return true;
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return false;
        }
    }

    static string ResolveRealDirectoryPath(string directory)
    {
        try
        {
            var info = new DirectoryInfo(directory);
            var target = info.ResolveLinkTarget(returnFinalTarget: true);
            return Path.TrimEndingDirectorySeparator(Path.GetFullPath(target?.FullName ?? directory));
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            return directory;
        }
    }

    static IResult Unavailable() =>
        Results.Problem("暂时无法读取 Antigravity 套餐额度，请检查 CLI 状态栏和快照文件。", statusCode: 503);

    public sealed record Snapshot(string? PlanTier, DateTimeOffset CapturedAt, Dictionary<string, Quota> Quotas);
    public sealed record Quota(double? RemainingFraction, double? RemainingAmount, DateTimeOffset? ResetAt, bool Disabled)
    {
        public double? UsedPercent => RemainingFraction is double fraction ? Math.Round((1 - fraction) * 100, 2) : null;
    }
}
