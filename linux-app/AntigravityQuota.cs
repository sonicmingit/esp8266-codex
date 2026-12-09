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
