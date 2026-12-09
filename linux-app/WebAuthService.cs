using System.Collections.Concurrent;
using System.Security.Cryptography;
using System.Text;

namespace AIClockBridge.Linux;

public sealed class WebAuthService
{
    public const string CookieName = "aiclock_session";
    static readonly TimeSpan SessionLifetime = TimeSpan.FromDays(7);
    static readonly TimeSpan FailureWindow = TimeSpan.FromMinutes(1);
    const int MaxFailuresPerWindow = 5;

    readonly SettingsStore settings;
    readonly TimeProvider clock;
    readonly ConcurrentDictionary<string, DateTimeOffset> sessions = new();
    readonly ConcurrentDictionary<string, (int Count, DateTimeOffset WindowStart)> failures = new();

    public WebAuthService(SettingsStore settings, TimeProvider clock)
    {
        this.settings = settings;
        this.clock = clock;
    }

    public bool Enabled => settings.WebPasswordEnabled;

    public bool IsAuthenticated(HttpContext context)
    {
        if (!Enabled) return true;
        if (!context.Request.Cookies.TryGetValue(CookieName, out var token) || string.IsNullOrWhiteSpace(token))
            return false;
        if (!sessions.TryGetValue(token, out var expiresAt))
            return false;
        var now = clock.GetUtcNow();
        if (expiresAt <= now)
        {
            sessions.TryRemove(token, out _);
            return false;
        }
        sessions[token] = now + SessionLifetime;
        return true;
    }

    public IResult Login(HttpContext context, string? password)
    {
        if (!Enabled) return Results.Ok(new { ok = true, enabled = false, authenticated = true });
        var ip = context.Connection.RemoteIpAddress?.ToString() ?? "unknown";
        var now = clock.GetUtcNow();
        if (failures.TryGetValue(ip, out var state) && (now - state.WindowStart) < FailureWindow && state.Count >= MaxFailuresPerWindow)
            throw new BridgeException("密码错误次数过多，请 1 分钟后再试。", 429);

        var expected = settings.EffectiveWebPassword;
        if (!VerifyPassword(password ?? "", expected))
        {
            failures.AddOrUpdate(ip,
                _ => (1, now),
                (_, prev) => (now - prev.WindowStart) >= FailureWindow ? (1, now) : (prev.Count + 1, prev.WindowStart));
            throw new BridgeException("密码错误，请检查配置文件中的登录密码。", 401);
        }

        failures.TryRemove(ip, out _);
        PruneExpiredSessions(now);
        var token = Convert.ToBase64String(RandomNumberGenerator.GetBytes(32))
            .Replace('+', '-').Replace('/', '_').TrimEnd('=');
        sessions[token] = now + SessionLifetime;
        context.Response.Cookies.Append(CookieName, token, new CookieOptions
        {
            HttpOnly = true,
            SameSite = SameSiteMode.Strict,
            Secure = context.Request.IsHttps,
            Path = "/",
            MaxAge = SessionLifetime
        });
        return Results.Ok(new { ok = true, enabled = true, authenticated = true });
    }

    public IResult Logout(HttpContext context)
    {
        if (context.Request.Cookies.TryGetValue(CookieName, out var token) && !string.IsNullOrWhiteSpace(token))
            sessions.TryRemove(token, out _);
        context.Response.Cookies.Delete(CookieName, new CookieOptions
        {
            HttpOnly = true,
            SameSite = SameSiteMode.Strict,
            Secure = context.Request.IsHttps,
            Path = "/"
        });
        return Results.Ok(new { ok = true });
    }

    void PruneExpiredSessions(DateTimeOffset now)
    {
        foreach (var entry in sessions)
            if (entry.Value <= now) sessions.TryRemove(entry.Key, out _);
    }

    static bool VerifyPassword(string input, string expected)
    {
        var left = SHA256.HashData(Encoding.UTF8.GetBytes(input));
        var right = SHA256.HashData(Encoding.UTF8.GetBytes(expected));
        return CryptographicOperations.FixedTimeEquals(left, right);
    }
}
