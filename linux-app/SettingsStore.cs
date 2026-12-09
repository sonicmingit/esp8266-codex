using System.Text.Json;
using System.Globalization;

namespace AIClockBridge.Linux;

public sealed class SettingsStore
{
    readonly object gate = new();
    BridgeSettings current;
    public string DataDirectory { get; }
    public int EffectivePort { get; }
    public bool PortFromEnvironment { get; }
    public string CodexExecutable { get; }
    public bool Docker => Environment.GetEnvironmentVariable("AICLOCK_DOCKER") == "1";
    public string? EnvironmentAntigravityQuotaFile =>
        Environment.GetEnvironmentVariable("AICLOCK_ANTIGRAVITY_QUOTA_FILE") is { } path && !string.IsNullOrWhiteSpace(path)
            ? path.Trim() : null;
    public bool AntigravityQuotaFileFromEnvironment => EnvironmentAntigravityQuotaFile is not null;
    public string? EnvironmentWebPassword =>
        Environment.GetEnvironmentVariable("AICLOCK_WEB_PASSWORD") is { } pwd && !string.IsNullOrWhiteSpace(pwd)
            ? pwd.Trim() : null;
    public bool WebPasswordFromEnvironment => EnvironmentWebPassword is not null;
    public string EffectiveWebPassword => EnvironmentWebPassword ?? (Current.WebPassword?.Trim() ?? "");
    public bool WebPasswordEnabled => EffectiveWebPassword.Length > 0;
    public BridgeSettings Current { get { lock (gate) return current; } }

    public SettingsStore()
    {
        DataDirectory = Path.GetFullPath(Environment.GetEnvironmentVariable("AICLOCK_DATA_DIR") ?? Path.Combine(AppContext.BaseDirectory, "data"));
        Directory.CreateDirectory(DataDirectory);
        var path = Path.Combine(DataDirectory, "settings.json");
        try
        {
            var json = File.ReadAllText(path);
            current = JsonSerializer.Deserialize<BridgeSettings>(json, JsonValues.Options) ?? new();
            using var document = JsonDocument.Parse(json);
            if (!document.RootElement.TryGetProperty("codexManagedHome", out _))
                current = current with
                {
                    CodexHome = current.CodexMode == "managed"
                        ? Environment.GetEnvironmentVariable("AICLOCK_CODEX_HOME") ?? "/credentials/codex" : current.CodexHome,
                    CodexManagedHome = current.CodexMode == "managed"
                        ? current.CodexHome : Environment.GetEnvironmentVariable("AICLOCK_MANAGED_CODEX_HOME") ?? Path.Combine(DataDirectory, "codex")
                };
            if (!document.RootElement.TryGetProperty("antigravityEnabled", out _) && AntigravityQuotaFileFromEnvironment)
                current = current with { AntigravityEnabled = true };
        }
        catch (FileNotFoundException) { current = new(); }
        catch (JsonException) { throw new BridgeException("settings.json 格式错误，请修复配置文件后重启。"); }
        if (current.Devices is null) current = current with { Devices = [] };
        // Keep existing single-screen installations working after upgrading.
        if (current.Devices.Count == 0 && !string.IsNullOrWhiteSpace(current.DeviceHost))
            current = current with { Devices = [new DeviceEntry("legacy", "小屏幕 1", current.DeviceHost)] };
        // Directory overrides seed the first run only; later edits in the page persist.
        if (!File.Exists(path)) current = current with
        {
            CodexHome = Environment.GetEnvironmentVariable("AICLOCK_CODEX_HOME") ?? current.CodexHome,
            CodexManagedHome = Environment.GetEnvironmentVariable("AICLOCK_MANAGED_CODEX_HOME") ?? Path.Combine(DataDirectory, "codex"),
            ClaudeHome = Environment.GetEnvironmentVariable("AICLOCK_CLAUDE_HOME") ?? current.ClaudeHome,
            CodexMode = Environment.GetEnvironmentVariable("AICLOCK_CODEX_MODE") ?? current.CodexMode,
            AdvertisedHost = Environment.GetEnvironmentVariable("AICLOCK_ADVERTISED_HOST") ?? "",
            AntigravityEnabled = AntigravityQuotaFileFromEnvironment || current.AntigravityEnabled
        };
        Validate(current, DataDirectory, requireAntigravityPath: false);
        var port = Environment.GetEnvironmentVariable("AICLOCK_PORT");
        PortFromEnvironment = !string.IsNullOrEmpty(port);
        if (PortFromEnvironment && (!int.TryParse(port, out var n) || n is < 1 or > 65535))
            throw new BridgeException("AICLOCK_PORT 必须是 1～65535 的整数。");
        EffectivePort = PortFromEnvironment ? int.Parse(port!) : current.Port;
        CodexExecutable = Environment.GetEnvironmentVariable("AICLOCK_CODEX_EXECUTABLE") ?? "codex";
    }

    public string EffectiveAntigravityQuotaFile(BridgeSettings? settings = null)
    {
        if (EnvironmentAntigravityQuotaFile is { } envPath)
            return envPath;
        var configured = (settings ?? Current).AntigravityQuotaFile;
        return string.IsNullOrWhiteSpace(configured)
            ? ""
            : ResolveAntigravityQuotaPath(DataDirectory, configured);
    }

    public void Save(BridgeSettings settings)
    {
        Validate(settings, DataDirectory, requireAntigravityPath: !AntigravityQuotaFileFromEnvironment);
        if (!string.IsNullOrWhiteSpace(settings.AntigravityQuotaFile))
        {
            var resolved = ResolveAntigravityQuotaPath(DataDirectory, settings.AntigravityQuotaFile);
            var relative = Path.GetRelativePath(Path.GetFullPath(DataDirectory), resolved).Replace('\\', '/');
            settings = settings with { AntigravityQuotaFile = relative };
        }
        else
        {
            settings = settings with { AntigravityQuotaFile = "" };
        }
        lock (gate)
        {
            AtomicWrite(Path.Combine(DataDirectory, "settings.json"), settings);
            current = settings;
        }
    }

    public static void AtomicWrite<T>(string path, T value)
    {
        var temp = path + ".tmp";
        File.WriteAllText(temp, JsonSerializer.Serialize(value, JsonValues.Options));
        File.Move(temp, path, true);
    }

    public static void Validate(BridgeSettings s, string? dataDirectory = null, bool requireAntigravityPath = true)
    {
        if (s.DeviceHost == null || s.AdvertisedHost == null || s.Devices == null) throw new BridgeException("设备与服务地址不能为 null，未设置时请留空。");
        if (s.AntigravityQuotaFile == null) throw new BridgeException("Antigravity 快照文件路径不能为 null，未设置时请留空。");
        if (s.Port is < 1 or > 65535) throw new BridgeException("端口必须是 1～65535。");
        if (s.RefreshSeconds is < 60 or > 86400) throw new BridgeException("刷新间隔必须在 1～1440 分钟之间。");
        if (s.MinRefreshSeconds is < 60 or > 86400 || s.MaxRefreshSeconds is < 60 or > 86400)
            throw new BridgeException("最短和最长刷新间隔必须在 1～1440 分钟之间。");
        if (s.MinRefreshSeconds > s.MaxRefreshSeconds) throw new BridgeException("最短刷新间隔不能大于最长刷新间隔。");
        if (s.RefreshUnchangedThreshold is < 1 or > 100) throw new BridgeException("连续无变化次数必须在 1～100 之间。");
        if (s.CodexMode is not ("readonly" or "managed")) throw new BridgeException("Codex 模式必须是 readonly 或 managed。");
        if (s.AntigravityMode is not ("snapshot" or "oauth")) throw new BridgeException("Antigravity 模式必须是 snapshot 或 oauth。");
        ValidateMessageSchedule(s.MessageSchedule);
        if (s.MessageSchedule.Enabled && (!s.CodexEnabled || s.CodexMode != "managed"))
            throw new BridgeException("定时消息需要启用 Codex，并选择自动续期模式的独立可写目录。");
        if (s.Devices.Count > 16) throw new BridgeException("最多可以添加 16 个小屏幕。");
        var ids = new HashSet<string>(StringComparer.Ordinal);
        var hosts = new HashSet<string>(StringComparer.OrdinalIgnoreCase);
        foreach (var device in s.Devices)
        {
            if (device is null || device.Name is null || device.Host is null) throw new BridgeException("小屏幕配置不完整，请删除后重新添加。");
            if (string.IsNullOrWhiteSpace(device.Id) || device.Id.Length > 64 || (device.Id != "legacy" && !Guid.TryParseExact(device.Id, "N", out _)))
                throw new BridgeException("小屏幕标识无效，请删除后重新添加。");
            if (!ids.Add(device.Id)) throw new BridgeException("小屏幕标识重复。");
            if (string.IsNullOrWhiteSpace(device.Name) || device.Name.Trim().Length > 50) throw new BridgeException("小屏幕名称不能为空，且最多 50 个字符。");
            if (!hosts.Add(device.Host.Trim())) throw new BridgeException("同一个设备地址不能重复添加。");
            ValidateHost(device.Host);
            if (device.DayBrightness is < 0 or > 100 || device.PageOffBrightness is < 0 or > 100 || device.NightBrightness is < 0 or > 100)
                throw new BridgeException("小屏幕亮度必须在 0～100 之间。");
            if (device.PageMode is not ("auto" or "claude" or "codex" or "dual" or "summary"))
                throw new BridgeException("定时页面模式无效。");
            foreach (var time in new[] { device.PageOnTime, device.PageOffTime, device.NightStart, device.NightEnd })
                if (!TimeOnly.TryParseExact(time, "HH:mm", CultureInfo.InvariantCulture, DateTimeStyles.None, out _))
                    throw new BridgeException("定时请使用 24 小时制时分，例如 22:30。");
            if (device.PageScheduleEnabled && device.PageOnTime == device.PageOffTime)
                throw new BridgeException("页面开启和关闭时间不能相同。");
            if (device.NightModeEnabled && device.NightStart == device.NightEnd)
                throw new BridgeException("夜间模式开始和结束时间不能相同。");
        }
        foreach (var path in new[] { s.CodexHome, s.CodexManagedHome, s.ClaudeHome })
            if (string.IsNullOrWhiteSpace(path) || !Path.IsPathFullyQualified(path))
                throw new BridgeException("凭据目录必须是绝对路径，不能填写 ~。");
        var pathComparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        if (string.Equals(Path.TrimEndingDirectorySeparator(Path.GetFullPath(s.CodexHome)),
            Path.TrimEndingDirectorySeparator(Path.GetFullPath(s.CodexManagedHome)), pathComparison))
            throw new BridgeException("只读与自动续期模式必须使用不同的 Codex 凭据目录。");
        if (!string.IsNullOrEmpty(s.AdvertisedHost)) ValidateHost(s.AdvertisedHost);
        if (s.AntigravityEnabled && s.AntigravityMode == "snapshot" && requireAntigravityPath && string.IsNullOrWhiteSpace(s.AntigravityQuotaFile))
            throw new BridgeException("启用 Antigravity 套餐额度时，请填写数据目录内的快照文件路径。");
        if (!string.IsNullOrWhiteSpace(s.AntigravityQuotaFile))
            ResolveAntigravityQuotaPath(dataDirectory ?? AppContext.BaseDirectory, s.AntigravityQuotaFile);
    }

    public static string ResolveAntigravityQuotaPath(string dataDirectory, string configuredPath)
    {
        if (configuredPath is null)
            throw new BridgeException("Antigravity 快照文件路径不能为 null，未设置时请留空。");
        var trimmed = configuredPath.Trim();
        if (trimmed.Length == 0)
            return "";
        if (trimmed.Length > 260 || trimmed.Any(char.IsControl) || trimmed.StartsWith('~'))
            throw new BridgeException("Antigravity 快照文件路径无效，请填写数据目录内的文件路径。");
        if (trimmed.EndsWith('/') || trimmed.EndsWith('\\'))
            throw new BridgeException("Antigravity 快照路径必须指向具体文件，不能是目录。");

        var dataRoot = Path.TrimEndingDirectorySeparator(Path.GetFullPath(dataDirectory));
        string candidate;
        if (Path.IsPathFullyQualified(trimmed))
            candidate = Path.GetFullPath(trimmed);
        else if (!Path.IsPathRooted(trimmed))
            candidate = Path.GetFullPath(Path.Combine(dataRoot, trimmed));
        else
            throw new BridgeException("Antigravity 快照文件路径必须位于数据目录内。");

        if (!IsPathInsideDirectory(dataRoot, candidate))
            throw new BridgeException("Antigravity 快照文件路径必须位于数据目录内，不能使用越级路径。");
        if (Directory.Exists(candidate))
            throw new BridgeException("Antigravity 快照路径必须指向具体文件，不能是目录。");

        return candidate;
    }

    public static bool IsPathInsideDirectory(string directory, string path)
    {
        var comparison = OperatingSystem.IsWindows() ? StringComparison.OrdinalIgnoreCase : StringComparison.Ordinal;
        var normalizedDir = Path.TrimEndingDirectorySeparator(Path.GetFullPath(directory));
        var normalizedPath = Path.TrimEndingDirectorySeparator(Path.GetFullPath(path));
        if (string.Equals(normalizedDir, normalizedPath, comparison))
            return false;
        var prefix = normalizedDir + Path.DirectorySeparatorChar;
        return normalizedPath.StartsWith(prefix, comparison);
    }

    public static Uri ValidateHost(string host)
    {
        // Plain host[:port] keeps the firmware URL and outgoing device paths unambiguous.
        if (string.IsNullOrWhiteSpace(host) || host.Any(char.IsWhiteSpace) || host.IndexOfAny(['/', '\\', '?', '#', '@']) >= 0
            || !Uri.TryCreate("http://" + host, UriKind.Absolute, out var uri) || uri.HostNameType == UriHostNameType.Unknown
            || uri.Port is < 1 or > 65535)
            throw new BridgeException("地址请填写 IP 或主机名及可选端口，例如 192.168.1.20:8765，不带 http:// 或路径。");
        return uri;
    }

    public static void ValidateMessageSchedule(MessageSchedule? schedule, bool requireModel = false)
    {
        if (schedule == null) throw new BridgeException("定时消息设置不能为 null。");
        if (!TimeOnly.TryParseExact(schedule.Time, "HH:mm", CultureInfo.InvariantCulture, DateTimeStyles.None, out _))
            throw new BridgeException("发送时间请使用 24 小时制，例如 08:00。");
        if (schedule.Model == null || schedule.Model.Length > 150 || schedule.Model.Any(c => char.IsWhiteSpace(c) || char.IsControl(c)))
            throw new BridgeException("模型名称无效。");
        if ((schedule.Enabled || requireModel) && string.IsNullOrWhiteSpace(schedule.Model))
            throw new BridgeException("请先加载并选择 Codex 模型。");
        if (string.IsNullOrWhiteSpace(schedule.Message) || schedule.Message.Length > 1000)
            throw new BridgeException("简单消息不能为空，且最多 1000 个字符。");
    }
}
