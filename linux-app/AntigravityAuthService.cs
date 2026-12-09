using System.Net;
using System.Net.Http.Headers;
using System.Security.Cryptography;
using System.Text;
using System.Text.Json;
using System.Text.RegularExpressions;

namespace AIClockBridge.Linux;

public sealed class AntigravityAuthService : IDisposable
{
    const string AuthUrl = "https://accounts.google.com/o/oauth2/v2/auth";
    const string TokenUrl = "https://oauth2.googleapis.com/token";
    const string UserInfoUrl = "https://www.googleapis.com/oauth2/v2/userinfo";
    const string RedirectUri = "http://localhost:51121/oauth-callback";
    const string DefaultUserAgent = "antigravity/hub/2.32.1 (aidev_client; os_type=linux; arch=amd64; cl=1021296516)";
    const string Scopes = "openid https://www.googleapis.com/auth/cloud-platform https://www.googleapis.com/auth/userinfo.email https://www.googleapis.com/auth/userinfo.profile https://www.googleapis.com/auth/cclog https://www.googleapis.com/auth/experimentsandconfigs https://www.googleapis.com/auth/aicode";
    const string EnvPersonalClientId = "AICLOCK_ANTIGRAVITY_CLIENT_ID";
    const string EnvPersonalClientSecret = "AICLOCK_ANTIGRAVITY_CLIENT_SECRET";
    const string EnvEnterpriseClientId = "AICLOCK_ANTIGRAVITY_GCP_CLIENT_ID";
    const string EnvEnterpriseClientSecret = "AICLOCK_ANTIGRAVITY_GCP_CLIENT_SECRET";

    static readonly string[] LoadProjectEndpoints =
    [
        "https://daily-cloudcode-pa.googleapis.com/v1internal:loadCodeAssist",
        "https://daily-cloudcode-pa.sandbox.googleapis.com/v1internal:loadCodeAssist",
        "https://cloudcode-pa.googleapis.com/v1internal:loadCodeAssist"
    ];

    static readonly string[] QuotaSummaryEndpoints =
    [
        "https://daily-cloudcode-pa.googleapis.com/v1internal:retrieveUserQuotaSummary",
        "https://daily-cloudcode-pa.sandbox.googleapis.com/v1internal:retrieveUserQuotaSummary"
    ];

    static readonly Regex RefreshTokenRegex = new(@"1//[A-Za-z0-9_\-\.]{20,}", RegexOptions.Compiled);
    static readonly DateTimeOffset EpochPlaceholderCutoff = DateTimeOffset.UnixEpoch.AddDays(1);

    readonly SettingsStore settings;
    readonly HttpClient http;
    readonly TimeProvider clock;
    readonly object gate = new();
    readonly SemaphoreSlim refreshLock = new(1, 1);

    PendingOAuth? pendingOAuth;
    AntigravityQuota.Snapshot? cachedSnapshot;
    DateTimeOffset? cachedAt;
    string? lastError;

    public AntigravityAuthService(SettingsStore settings, HttpClient http, TimeProvider? clock = null)
    {
        this.settings = settings;
        this.http = http;
        this.clock = clock ?? TimeProvider.System;
    }

    string CredentialsPath => Path.Combine(settings.DataDirectory, "antigravity-auth.json");
    string ClientConfigPath => Path.Combine(settings.DataDirectory, "antigravity-oauth-clients.json");

    public object Status()
    {
        var creds = LoadCredentials();
        var personalEnv = HasEnvClient(EnvPersonalClientId, EnvPersonalClientSecret);
        var enterpriseEnv = HasEnvClient(EnvEnterpriseClientId, EnvEnterpriseClientSecret);
        var personalClient = ResolveClient("personal");
        var enterpriseClient = ResolveClient("enterprise");
        lock (gate)
        {
            var hasPending = pendingOAuth is { } p && (clock.GetUtcNow() - p.CreatedAt) < TimeSpan.FromMinutes(15);
            return new
            {
                authenticated = creds is not null && !string.IsNullOrWhiteSpace(creds.RefreshToken),
                email = creds?.Email,
                accountType = NormalizeAccountType(creds?.AccountType),
                projectId = creds?.ProjectId,
                planTier = creds?.PlanTier,
                updatedAt = creds?.UpdatedAt,
                hasPendingOAuth = hasPending,
                personalClientConfigured = personalClient is not null,
                enterpriseClientConfigured = enterpriseClient is not null,
                personalClientFromEnv = personalEnv,
                enterpriseClientFromEnv = enterpriseEnv,
                error = lastError
            };
        }
    }

    public object SaveClientConfig(string? accountType, string? clientId, string? clientSecret)
    {
        var normalized = NormalizeAccountType(accountType);
        var id = clientId?.Trim() ?? "";
        var secret = clientSecret?.Trim() ?? "";
        if (id.Length == 0 || secret.Length == 0)
            throw new BridgeException("请完整填写 OAuth Client ID 和 Client Secret。");
        if (id.Length > 300 || secret.Length > 300 || id.Any(char.IsControl) || secret.Any(char.IsControl))
            throw new BridgeException("OAuth Client ID 或 Client Secret 格式无效。");

        var stored = LoadClientConfig() ?? new StoredClientConfig(null, null, null, null);
        stored = normalized == "enterprise"
            ? stored with { EnterpriseClientId = id, EnterpriseClientSecret = secret }
            : stored with { PersonalClientId = id, PersonalClientSecret = secret };
        SaveJsonAtomic(ClientConfigPath, stored, "antigravity-oauth-clients");
        return Status();
    }

    public object StartOAuth(string? accountType)
    {
        var normalized = NormalizeAccountType(accountType);
        var client = RequireClient(normalized);
        var state = Convert.ToHexString(RandomNumberGenerator.GetBytes(24)).ToLowerInvariant();
        var query = string.Join("&", new (string Key, string Value)[]
        {
            ("client_id", client.ClientId),
            ("redirect_uri", RedirectUri),
            ("response_type", "code"),
            ("scope", Scopes),
            ("access_type", "offline"),
            ("prompt", "consent"),
            ("include_granted_scopes", "true"),
            ("state", state)
        }.Select(p => $"{Uri.EscapeDataString(p.Key)}={Uri.EscapeDataString(p.Value)}"));

        var url = $"{AuthUrl}?{query}";
        lock (gate)
        {
            pendingOAuth = new PendingOAuth(state, normalized, RedirectUri, clock.GetUtcNow());
            lastError = null;
        }
        return new { authUrl = url, accountType = normalized, redirectUri = RedirectUri };
    }

    public async Task<object> CompleteOAuth(string? callbackInput, CancellationToken ct)
    {
        PendingOAuth? pending;
        lock (gate)
            pending = pendingOAuth;

        if (pending is null || (clock.GetUtcNow() - pending.CreatedAt) >= TimeSpan.FromMinutes(15))
            throw new BridgeException("授权会话已过期，请重新生成 Google 授权链接。");

        var (code, returnedState) = ParseOAuthCallback(callbackInput);
        if (!string.IsNullOrEmpty(returnedState) && !CryptographicOperations.FixedTimeEquals(
            Encoding.UTF8.GetBytes(returnedState), Encoding.UTF8.GetBytes(pending.State)))
            throw new BridgeException("回调链接中的 state 与本次授权会话不匹配，请重新生成链接后再试。");

        var client = RequireClient(pending.AccountType);
        var token = await ExchangeAuthorizationCode(code, pending.RedirectUri, client, ct);
        if (string.IsNullOrWhiteSpace(token.RefreshToken))
            throw new BridgeException("Google 未返回 Refresh Token，请确认在授权页允许了离线访问后重试。", 502);

        var creds = await HydrateAndSave(token.RefreshToken, token.AccessToken, token.ExpiresIn, pending.AccountType, null, null, ct);
        lock (gate)
        {
            pendingOAuth = null;
            cachedSnapshot = null;
            cachedAt = null;
            lastError = null;
        }
        return new { status = Status(), email = creds.Email, planTier = creds.PlanTier };
    }

    public async Task<object> ImportToken(string? input, string? preferredAccountType, CancellationToken ct)
    {
        var extracted = ExtractImportedToken(input);
        var accountType = !string.IsNullOrWhiteSpace(preferredAccountType) && !string.Equals(preferredAccountType.Trim(), "auto", StringComparison.OrdinalIgnoreCase)
            ? NormalizeAccountType(preferredAccountType)
            : extracted.AccountType;

        var (token, resolvedType) = await RefreshAccessTokenWithFallback(extracted.RefreshToken, accountType, ct);
        var creds = await HydrateAndSave(
            extracted.RefreshToken,
            token.AccessToken,
            token.ExpiresIn,
            resolvedType,
            extracted.Email,
            extracted.ProjectId,
            ct);

        lock (gate)
        {
            pendingOAuth = null;
            cachedSnapshot = null;
            cachedAt = null;
            lastError = null;
        }
        return new { status = Status(), email = creds.Email, planTier = creds.PlanTier };
    }

    public object Logout()
    {
        lock (gate)
        {
            pendingOAuth = null;
            cachedSnapshot = null;
            cachedAt = null;
            lastError = null;
        }
        try
        {
            if (File.Exists(CredentialsPath))
                File.Delete(CredentialsPath);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException)
        {
            throw new BridgeException("无法删除 Antigravity 凭据文件，请检查数据目录权限。", 500);
        }
        return Status();
    }

    public async Task<IResult> ReadQuota(bool forceRefresh, CancellationToken ct)
    {
        var result = await ReadQuotaCore(forceRefresh, ct);
        return result.HttpResult;
    }

    public async Task<AntigravityQuota.Snapshot?> TryGetSnapshot(CancellationToken ct)
    {
        try
        {
            var result = await ReadQuotaCore(false, ct);
            return result.Snapshot;
        }
        catch
        {
            lock (gate) return cachedSnapshot;
        }
    }

    async Task<(IResult HttpResult, AntigravityQuota.Snapshot? Snapshot)> ReadQuotaCore(bool forceRefresh, CancellationToken ct)
    {
        var config = settings.Current;
        if (!config.AntigravityEnabled)
            return (Results.NotFound(new { error = "未启用 Antigravity 套餐额度。", disabled = true }), null);

        var creds = LoadCredentials();
        if (creds is null || string.IsNullOrWhiteSpace(creds.RefreshToken))
            return (Results.NotFound(new { error = "尚未登录 Antigravity 账号，请先完成 Google OAuth 登录或导入 Refresh Token。", unconfigured = true }), null);

        var minInterval = TimeSpan.FromSeconds(Math.Clamp(config.RefreshSeconds, 30, 3600));
        if (!forceRefresh)
        {
            lock (gate)
            {
                if (cachedSnapshot is not null && cachedAt is { } ts && (clock.GetUtcNow() - ts) < minInterval)
                    return (Results.Ok(cachedSnapshot), cachedSnapshot);
            }
        }

        await refreshLock.WaitAsync(ct);
        try
        {
            creds = LoadCredentials();
            if (creds is null || string.IsNullOrWhiteSpace(creds.RefreshToken))
                return (Results.NotFound(new { error = "尚未登录 Antigravity 账号，请先完成 Google OAuth 登录或导入 Refresh Token。", unconfigured = true }), null);

            if (!forceRefresh)
            {
                lock (gate)
                {
                    if (cachedSnapshot is not null && cachedAt is { } ts && (clock.GetUtcNow() - ts) < minInterval)
                        return (Results.Ok(cachedSnapshot), cachedSnapshot);
                }
            }

            var freshCreds = await EnsureFreshAccessToken(creds, ct);
            if (string.IsNullOrWhiteSpace(freshCreds.ProjectId) || string.IsNullOrWhiteSpace(freshCreds.PlanTier))
            {
                var (projectId, planTier) = await FetchProjectAndTier(freshCreds.AccessToken, ct);
                if (!string.IsNullOrWhiteSpace(projectId) || !string.IsNullOrWhiteSpace(planTier))
                {
                    freshCreds = freshCreds with
                    {
                        ProjectId = projectId ?? freshCreds.ProjectId,
                        PlanTier = planTier ?? freshCreds.PlanTier,
                        UpdatedAt = clock.GetUtcNow()
                    };
                    SaveCredentials(freshCreds);
                }
            }

            var snapshot = await FetchQuotaSummary(freshCreds.AccessToken, freshCreds.ProjectId, freshCreds.PlanTier, ct);
            lock (gate)
            {
                cachedSnapshot = snapshot;
                cachedAt = clock.GetUtcNow();
                lastError = null;
            }
            return (Results.Ok(snapshot), snapshot);
        }
        catch (BridgeException e)
        {
            lock (gate) lastError = e.Message;
            return (Results.Problem(e.Message, statusCode: e.StatusCode is >= 400 and < 600 ? e.StatusCode : 503), cachedSnapshot);
        }
        catch (Exception e) when (e is HttpRequestException or TaskCanceledException or JsonException or IOException)
        {
            const string message = "暂时无法从 Google 获取 Antigravity 额度，请检查网络连接后重试。";
            lock (gate) lastError = message;
            return (Results.Problem(message, statusCode: 503), cachedSnapshot);
        }
        finally
        {
            refreshLock.Release();
        }
    }

    async Task<StoredCredentials> HydrateAndSave(
        string refreshToken,
        string accessToken,
        int expiresIn,
        string accountType,
        string? fallbackEmail,
        string? fallbackProjectId,
        CancellationToken ct)
    {
        var email = await FetchUserEmail(accessToken, ct) ?? fallbackEmail;
        var (projectId, planTier) = await FetchProjectAndTier(accessToken, ct);
        var now = clock.GetUtcNow();
        var creds = new StoredCredentials(
            RefreshToken: refreshToken,
            AccessToken: accessToken,
            ExpiresAt: now.AddSeconds(Math.Max(60, expiresIn)),
            AccountType: NormalizeAccountType(accountType),
            Email: email,
            ProjectId: projectId ?? fallbackProjectId,
            PlanTier: planTier,
            UpdatedAt: now);
        SaveCredentials(creds);
        return creds;
    }

    async Task<StoredCredentials> EnsureFreshAccessToken(StoredCredentials creds, CancellationToken ct)
    {
        var now = clock.GetUtcNow();
        if (!string.IsNullOrWhiteSpace(creds.AccessToken) && creds.ExpiresAt > now.AddMinutes(10))
            return creds;

        var (token, resolvedType) = await RefreshAccessTokenWithFallback(creds.RefreshToken, creds.AccountType, ct);
        var updated = creds with
        {
            AccessToken = token.AccessToken,
            ExpiresAt = now.AddSeconds(Math.Max(60, token.ExpiresIn)),
            AccountType = resolvedType,
            UpdatedAt = now
        };
        SaveCredentials(updated);
        return updated;
    }

    async Task<TokenResult> ExchangeAuthorizationCode(string code, string redirectUri, OAuthClient client, CancellationToken ct)
    {
        using var request = new HttpRequestMessage(HttpMethod.Post, TokenUrl)
        {
            Content = new FormUrlEncodedContent(new Dictionary<string, string>
            {
                ["client_id"] = client.ClientId,
                ["client_secret"] = client.ClientSecret,
                ["code"] = code,
                ["redirect_uri"] = redirectUri,
                ["grant_type"] = "authorization_code"
            })
        };
        using var response = await http.SendAsync(request, ct);
        var body = await response.Content.ReadAsStringAsync(ct);
        if (!response.IsSuccessStatusCode)
        {
            if (body.Contains("invalid_grant", StringComparison.OrdinalIgnoreCase))
                throw new BridgeException("授权码已过期或已被使用，请重新生成 Google 授权链接。", 400);
            throw new BridgeException($"Google 授权换取令牌失败（HTTP {(int)response.StatusCode}），请重试。", 502);
        }
        return ParseTokenResponse(body);
    }

    async Task<(TokenResult Token, string AccountType)> RefreshAccessTokenWithFallback(string refreshToken, string? preferredType, CancellationToken ct)
    {
        var candidates = GetCandidateClients(preferredType);
        if (candidates.Count == 0)
            throw new BridgeException("尚未配置 Antigravity OAuth Client ID 与 Client Secret，请先在设置页填写或通过环境变量 AICLOCK_ANTIGRAVITY_CLIENT_ID / AICLOCK_ANTIGRAVITY_CLIENT_SECRET 设置。", 400);

        for (var i = 0; i < candidates.Count; i++)
        {
            var client = candidates[i];
            using var request = new HttpRequestMessage(HttpMethod.Post, TokenUrl)
            {
                Content = new FormUrlEncodedContent(new Dictionary<string, string>
                {
                    ["client_id"] = client.ClientId,
                    ["client_secret"] = client.ClientSecret,
                    ["refresh_token"] = refreshToken,
                    ["grant_type"] = "refresh_token"
                })
            };
            using var response = await http.SendAsync(request, ct);
            var body = await response.Content.ReadAsStringAsync(ct);
            if (response.IsSuccessStatusCode)
                return (ParseTokenResponse(body), client.Key);

            var isMismatch = response.StatusCode is HttpStatusCode.BadRequest or HttpStatusCode.Unauthorized or HttpStatusCode.Forbidden
                || body.Contains("unauthorized_client", StringComparison.OrdinalIgnoreCase)
                || body.Contains("invalid_client", StringComparison.OrdinalIgnoreCase);

            if (isMismatch && i + 1 < candidates.Count)
                continue;

            if (body.Contains("invalid_grant", StringComparison.OrdinalIgnoreCase))
                throw new BridgeException("Refresh Token 已失效或被撤销，请重新登录或导入新的 Refresh Token。", 503);

            throw new BridgeException($"刷新 Google 令牌失败（HTTP {(int)response.StatusCode}），请检查网络或重新授权。", 503);
        }

        throw new BridgeException("Refresh Token 验证失败，请确认令牌有效且未被撤销。", 503);
    }

    static TokenResult ParseTokenResponse(string body)
    {
        using var doc = JsonDocument.Parse(body);
        var root = doc.RootElement;
        var accessToken = JsonValues.String(root, "access_token");
        if (string.IsNullOrWhiteSpace(accessToken))
            throw new BridgeException("Google 令牌响应缺少 access_token。", 502);
        var refreshToken = JsonValues.String(root, "refresh_token");
        var expiresIn = (int)(JsonValues.Number(root, "expires_in") ?? 3600);
        return new TokenResult(accessToken, refreshToken, expiresIn);
    }

    async Task<string?> FetchUserEmail(string accessToken, CancellationToken ct)
    {
        try
        {
            using var request = new HttpRequestMessage(HttpMethod.Get, UserInfoUrl);
            request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);
            using var response = await http.SendAsync(request, ct);
            if (!response.IsSuccessStatusCode) return null;
            using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync(ct));
            return JsonValues.String(doc.RootElement, "email");
        }
        catch (Exception e) when (e is HttpRequestException or TaskCanceledException or JsonException)
        {
            return null;
        }
    }

    async Task<(string? ProjectId, string? PlanTier)> FetchProjectAndTier(string accessToken, CancellationToken ct)
    {
        const string payload = """{"metadata":{"ideType":"ANTIGRAVITY"}}""";
        foreach (var endpoint in LoadProjectEndpoints)
        {
            try
            {
                using var request = new HttpRequestMessage(HttpMethod.Post, endpoint)
                {
                    Content = new StringContent(payload, Encoding.UTF8, "application/json")
                };
                request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);
                request.Headers.TryAddWithoutValidation("User-Agent", DefaultUserAgent);
                using var response = await http.SendAsync(request, ct);
                if (!response.IsSuccessStatusCode) continue;

                using var doc = JsonDocument.Parse(await response.Content.ReadAsStringAsync(ct));
                var root = doc.RootElement;
                var projectId = JsonValues.String(root, "cloudaicompanionProject");
                var planTier = ExtractPlanTier(root);
                if (!string.IsNullOrWhiteSpace(projectId) || !string.IsNullOrWhiteSpace(planTier))
                    return (projectId, planTier);
            }
            catch (Exception e) when (e is HttpRequestException or TaskCanceledException or JsonException)
            {
                continue;
            }
        }
        return (null, null);
    }

    async Task<AntigravityQuota.Snapshot> FetchQuotaSummary(string accessToken, string? projectId, string? planTier, CancellationToken ct)
    {
        var payload = string.IsNullOrWhiteSpace(projectId)
            ? "{}"
            : JsonSerializer.Serialize(new { project = projectId });

        HttpStatusCode? lastStatus = null;
        foreach (var endpoint in QuotaSummaryEndpoints)
        {
            try
            {
                using var request = new HttpRequestMessage(HttpMethod.Post, endpoint)
                {
                    Content = new StringContent(payload, Encoding.UTF8, "application/json")
                };
                request.Headers.Authorization = new AuthenticationHeaderValue("Bearer", accessToken);
                request.Headers.TryAddWithoutValidation("User-Agent", DefaultUserAgent);
                using var response = await http.SendAsync(request, ct);
                lastStatus = response.StatusCode;

                if (response.StatusCode == HttpStatusCode.Unauthorized)
                    throw new BridgeException("Antigravity 登录状态已失效，请重新登录或重新导入 Refresh Token。", 503);

                if (response.StatusCode == HttpStatusCode.Forbidden)
                {
                    var errorBody = await response.Content.ReadAsStringAsync(ct);
                    if (errorBody.Contains("VALIDATION_REQUIRED", StringComparison.OrdinalIgnoreCase)
                        || errorBody.Contains("validation_url", StringComparison.OrdinalIgnoreCase))
                        throw new BridgeException("Google 要求验证账号安全状态，请先在浏览器或 Antigravity 中完成账号验证。", 503);
                    throw new BridgeException("当前账号暂不可访问 Antigravity 额度接口（HTTP 403）。", 503);
                }

                if (!response.IsSuccessStatusCode)
                    continue;

                var body = await response.Content.ReadAsStringAsync(ct);
                var quotas = ParseQuotaSummary(body);
                if (quotas.Count > 0)
                    return new AntigravityQuota.Snapshot(planTier, clock.GetUtcNow(), quotas);
            }
            catch (BridgeException) { throw; }
            catch (Exception e) when (e is HttpRequestException or TaskCanceledException or JsonException)
            {
                continue;
            }
        }

        throw new BridgeException(
            lastStatus is { } status
                ? $"暂时无法读取 Antigravity 额度（上游返回 HTTP {(int)status}）。"
                : "暂时无法连接 Google Antigravity 额度接口，请检查网络或代理设置。",
            503);
    }

    internal static Dictionary<string, AntigravityQuota.Quota> ParseQuotaSummary(string body)
    {
        var result = new Dictionary<string, AntigravityQuota.Quota>(StringComparer.Ordinal);
        using var doc = JsonDocument.Parse(body);
        if (!doc.RootElement.TryGetProperty("groups", out var groups) || groups.ValueKind != JsonValueKind.Array)
            return result;

        foreach (var group in groups.EnumerateArray())
        {
            if (!group.TryGetProperty("buckets", out var buckets) || buckets.ValueKind != JsonValueKind.Array)
                continue;
            foreach (var bucket in buckets.EnumerateArray())
            {
                var bucketId = JsonValues.String(bucket, "bucketId");
                if (string.IsNullOrWhiteSpace(bucketId)) continue;

                var fraction = JsonValues.Number(bucket, "remainingFraction");
                var resetRaw = JsonValues.String(bucket, "resetTime");
                DateTimeOffset? resetAt = null;
                if (!string.IsNullOrWhiteSpace(resetRaw)
                    && DateTimeOffset.TryParse(resetRaw, null, System.Globalization.DateTimeStyles.RoundtripKind, out var parsedReset)
                    && parsedReset > EpochPlaceholderCutoff)
                {
                    resetAt = parsedReset.ToUniversalTime();
                }

                // Proto3 omits 0.0 float fields on exhausted buckets when resetTime is present.
                if (fraction is null && !string.IsNullOrWhiteSpace(resetRaw))
                    fraction = 0;

                if (fraction is double f && (!double.IsFinite(f) || f is < 0 or > 1))
                    fraction = Math.Clamp(double.IsFinite(f) ? f : 0, 0, 1);

                result[bucketId] = new AntigravityQuota.Quota(fraction, null, resetAt, false);
            }
        }
        return result;
    }

    static string? ExtractPlanTier(JsonElement root)
    {
        static string? FormatTier(JsonElement tier)
        {
            var name = JsonValues.String(tier, "name");
            if (!string.IsNullOrWhiteSpace(name)) return name;
            var id = JsonValues.String(tier, "id");
            return id switch
            {
                "g1-ultra-tier" => "Google AI Ultra",
                "g1-pro-tier" => "Google AI Pro",
                "g1-plus-tier" => "Google AI Plus",
                "free-tier" => "Free",
                _ => id
            };
        }

        if (JsonValues.Object(root, "paidTier") is { } paid)
            return FormatTier(paid);
        if (JsonValues.Object(root, "currentTier") is { } current)
            return FormatTier(current);
        return null;
    }

    internal static (string Code, string? State) ParseOAuthCallback(string? input)
    {
        var trimmed = input?.Trim() ?? "";
        if (trimmed.Length == 0)
            throw new BridgeException("请粘贴 Google 授权后的回调地址或授权码。");

        if (Uri.TryCreate(trimmed, UriKind.Absolute, out var uri) && !string.IsNullOrEmpty(uri.Query))
        {
            var query = ParseQueryString(uri.Query);
            if (query.TryGetValue("error", out var error) && !string.IsNullOrWhiteSpace(error))
                throw new BridgeException($"Google 授权未完成：{error}");
            if (!query.TryGetValue("code", out var code) || string.IsNullOrWhiteSpace(code))
                throw new BridgeException("回调地址中未找到 code 参数，请复制完整的浏览器地址栏链接。");
            query.TryGetValue("state", out var state);
            return (code, state);
        }

        if (trimmed.Any(char.IsWhiteSpace) || trimmed.Length < 10)
            throw new BridgeException("请输入完整的回调地址（含 ?code=...）或有效的授权码。");
        return (trimmed, null);
    }

    public static ImportedToken ExtractImportedToken(string? input)
    {
        var trimmed = input?.Trim() ?? "";
        if (trimmed.Length == 0)
            throw new BridgeException("请粘贴 Refresh Token 或 Antigravity-Manager 导出的 JSON。");

        if (trimmed.StartsWith('{') || trimmed.StartsWith('['))
        {
            try
            {
                using var doc = JsonDocument.Parse(trimmed);
                if (TryExtractFromJson(doc.RootElement) is { } fromJson)
                    return fromJson;
            }
            catch (JsonException)
            {
                // Fall through to regex extraction for arbitrary text containing a token.
            }
        }

        var match = RefreshTokenRegex.Match(trimmed);
        if (match.Success)
            return new ImportedToken(match.Value, null, null, null);

        throw new BridgeException("未识别到有效的 Refresh Token（应以 1// 开头，或包含 refresh_token 字段的 JSON）。");
    }

    static ImportedToken? TryExtractFromJson(JsonElement element)
    {
        if (element.ValueKind == JsonValueKind.Array)
        {
            foreach (var item in element.EnumerateArray())
            {
                if (TryExtractFromJson(item) is { } found)
                    return found;
            }
            return null;
        }
        if (element.ValueKind != JsonValueKind.Object)
            return null;

        var tokenObj = JsonValues.Object(element, "token") ?? element;
        var refreshToken = JsonValues.String(tokenObj, "refresh_token")
            ?? JsonValues.String(tokenObj, "refreshToken")
            ?? JsonValues.String(element, "refresh_token")
            ?? JsonValues.String(element, "refreshToken");

        if (string.IsNullOrWhiteSpace(refreshToken))
            return null;

        var email = JsonValues.String(element, "email") ?? JsonValues.String(tokenObj, "email");
        var projectId = JsonValues.String(tokenObj, "project_id")
            ?? JsonValues.String(tokenObj, "projectId")
            ?? JsonValues.String(element, "project_id");
        var clientKey = JsonValues.String(tokenObj, "oauth_client_key")
            ?? JsonValues.String(element, "oauth_client_key");
        var isGcp = (tokenObj.TryGetProperty("is_gcp_tos", out var gcpProp) && gcpProp.ValueKind == JsonValueKind.True)
            || (!string.IsNullOrWhiteSpace(clientKey) && (clientKey.Contains("gcp", StringComparison.OrdinalIgnoreCase) || clientKey.Contains("vertex", StringComparison.OrdinalIgnoreCase)));

        return new ImportedToken(refreshToken.Trim(), email, projectId, isGcp ? "enterprise" : null);
    }

    static Dictionary<string, string> ParseQueryString(string query)
    {
        var result = new Dictionary<string, string>(StringComparer.OrdinalIgnoreCase);
        foreach (var part in query.TrimStart('?').Split('&', StringSplitOptions.RemoveEmptyEntries))
        {
            var idx = part.IndexOf('=');
            if (idx <= 0) continue;
            var key = Uri.UnescapeDataString(part[..idx].Replace('+', ' '));
            var value = Uri.UnescapeDataString(part[(idx + 1)..].Replace('+', ' '));
            result[key] = value;
        }
        return result;
    }

    static string NormalizeAccountType(string? accountType) =>
        string.Equals(accountType?.Trim(), "enterprise", StringComparison.OrdinalIgnoreCase)
            || string.Equals(accountType?.Trim(), "gcp", StringComparison.OrdinalIgnoreCase)
            ? "enterprise"
            : "personal";

    static bool HasEnvClient(string idVar, string secretVar) =>
        !string.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable(idVar))
        && !string.IsNullOrWhiteSpace(Environment.GetEnvironmentVariable(secretVar));

    OAuthClient? ResolveClient(string accountType)
    {
        var normalized = NormalizeAccountType(accountType);
        var idVar = normalized == "enterprise" ? EnvEnterpriseClientId : EnvPersonalClientId;
        var secretVar = normalized == "enterprise" ? EnvEnterpriseClientSecret : EnvPersonalClientSecret;
        var envId = Environment.GetEnvironmentVariable(idVar)?.Trim();
        var envSecret = Environment.GetEnvironmentVariable(secretVar)?.Trim();
        if (!string.IsNullOrWhiteSpace(envId) && !string.IsNullOrWhiteSpace(envSecret))
            return new OAuthClient(normalized, envId, envSecret);

        var stored = LoadClientConfig();
        if (stored is null) return null;
        var savedId = normalized == "enterprise" ? stored.EnterpriseClientId : stored.PersonalClientId;
        var savedSecret = normalized == "enterprise" ? stored.EnterpriseClientSecret : stored.PersonalClientSecret;
        if (!string.IsNullOrWhiteSpace(savedId) && !string.IsNullOrWhiteSpace(savedSecret))
            return new OAuthClient(normalized, savedId.Trim(), savedSecret.Trim());
        return null;
    }

    OAuthClient RequireClient(string accountType)
    {
        var normalized = NormalizeAccountType(accountType);
        return ResolveClient(normalized) ?? throw new BridgeException(
            normalized == "enterprise"
                ? "尚未配置企业/GCP 版 OAuth Client，请先在下方“OAuth 客户端配置”中填写，或设置环境变量 AICLOCK_ANTIGRAVITY_GCP_CLIENT_ID / AICLOCK_ANTIGRAVITY_GCP_CLIENT_SECRET。"
                : "尚未配置个人版 OAuth Client，请先在下方“OAuth 客户端配置”中填写，或设置环境变量 AICLOCK_ANTIGRAVITY_CLIENT_ID / AICLOCK_ANTIGRAVITY_CLIENT_SECRET。",
            400);
    }

    List<OAuthClient> GetCandidateClients(string? preferredType)
    {
        var firstKey = NormalizeAccountType(preferredType);
        var secondKey = firstKey == "enterprise" ? "personal" : "enterprise";
        var list = new List<OAuthClient>(2);
        if (ResolveClient(firstKey) is { } first) list.Add(first);
        if (ResolveClient(secondKey) is { } second) list.Add(second);
        return list;
    }

    StoredCredentials? LoadCredentials()
    {
        try
        {
            if (!File.Exists(CredentialsPath)) return null;
            var json = File.ReadAllText(CredentialsPath);
            return JsonSerializer.Deserialize<StoredCredentials>(json, JsonValues.Options);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return null;
        }
    }

    StoredClientConfig? LoadClientConfig()
    {
        try
        {
            if (!File.Exists(ClientConfigPath)) return null;
            var json = File.ReadAllText(ClientConfigPath);
            return JsonSerializer.Deserialize<StoredClientConfig>(json, JsonValues.Options);
        }
        catch (Exception e) when (e is IOException or UnauthorizedAccessException or JsonException)
        {
            return null;
        }
    }

    void SaveCredentials(StoredCredentials creds) =>
        SaveJsonAtomic(CredentialsPath, creds, "antigravity-auth");

    void SaveJsonAtomic<T>(string targetPath, T value, string prefix)
    {
        Directory.CreateDirectory(settings.DataDirectory);
        var temp = Path.Combine(settings.DataDirectory, $"{prefix}.{Guid.NewGuid():N}.tmp");
        try
        {
            File.WriteAllText(temp, JsonSerializer.Serialize(value, JsonValues.Options));
            if (!OperatingSystem.IsWindows())
                File.SetUnixFileMode(temp, UnixFileMode.UserRead | UnixFileMode.UserWrite);
            File.Move(temp, targetPath, overwrite: true);
        }
        finally
        {
            if (File.Exists(temp))
                try { File.Delete(temp); } catch (IOException) { }
        }
    }

    public void Dispose() => refreshLock.Dispose();

    sealed record OAuthClient(string Key, string ClientId, string ClientSecret);
    sealed record PendingOAuth(string State, string AccountType, string RedirectUri, DateTimeOffset CreatedAt);
    sealed record TokenResult(string AccessToken, string? RefreshToken, int ExpiresIn);
    public sealed record ImportedToken(string RefreshToken, string? Email, string? ProjectId, string? AccountType);
    sealed record StoredClientConfig(
        string? PersonalClientId,
        string? PersonalClientSecret,
        string? EnterpriseClientId,
        string? EnterpriseClientSecret);
    sealed record StoredCredentials(
        string RefreshToken,
        string AccessToken,
        DateTimeOffset ExpiresAt,
        string AccountType,
        string? Email,
        string? ProjectId,
        string? PlanTier,
        DateTimeOffset UpdatedAt);
}
