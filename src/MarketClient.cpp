#include "MarketClient.h"

#include <Windows.h>
#include <winhttp.h>

#include <algorithm>
#include <array>
#include <atomic>
#include <cwchar>
#include <memory>
#include <mutex>
#include <utility>
#include <vector>

namespace cryptoprice
{
namespace
{
struct InternetCloser
{
    void operator()(void* handle) const
    {
        if (handle) WinHttpCloseHandle(handle);
    }
};
using InternetHandle = std::unique_ptr<void, InternetCloser>;

std::wstring WindowsError(const std::wstring& provider, const wchar_t* operation)
{
    const DWORD code = GetLastError();
    if (code == ERROR_WINHTTP_NAME_NOT_RESOLVED)
        return provider + L" " + operation +
               L"失败：无法解析服务器域名（Windows 错误 12007）";
    return provider + L" " + operation + L"失败，Windows 错误 " + std::to_wstring(code);
}

bool HttpGet(const wchar_t* host, const std::wstring& path, const std::wstring& provider,
             std::string& body, std::wstring& error,
             const wchar_t* resolutionHost = nullptr,
             const wchar_t* accept = L"application/json",
             const wchar_t* proxy = nullptr)
{
    // 指定代理时直接以 NAMED_PROXY 打开，避免自动代理检测与后续设置冲突；
    // 无代理时走系统自动代理（含系统代理和 WPAD）。
    InternetHandle session(proxy && *proxy
        ? WinHttpOpen(L"TrafficMonitor-CryptoPrice/2.0", WINHTTP_ACCESS_TYPE_NAMED_PROXY,
                      proxy, WINHTTP_NO_PROXY_BYPASS, 0)
        : WinHttpOpen(L"TrafficMonitor-CryptoPrice/2.0", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                      WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
    if (!session)
    {
        error = WindowsError(provider, L"初始化网络");
        return false;
    }
    WinHttpSetTimeouts(session.get(), 3000, 3000, 3000, 6000);
    DWORD decompression = WINHTTP_DECOMPRESSION_FLAG_GZIP | WINHTTP_DECOMPRESSION_FLAG_DEFLATE;
    WinHttpSetOption(session.get(), WINHTTP_OPTION_DECOMPRESSION,
                     &decompression, sizeof(decompression));

    InternetHandle connection(WinHttpConnect(session.get(), host, INTERNET_DEFAULT_HTTPS_PORT, 0));
    if (!connection)
    {
        error = WindowsError(provider, L"连接");
        return false;
    }
    InternetHandle request(WinHttpOpenRequest(connection.get(), L"GET", path.c_str(), nullptr,
        WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
    if (!request)
    {
        error = WindowsError(provider, L"创建请求");
        return false;
    }

    if (resolutionHost && *resolutionHost &&
        !WinHttpSetOption(request.get(), WINHTTP_OPTION_RESOLUTION_HOSTNAME,
                          const_cast<wchar_t*>(resolutionHost),
                          static_cast<DWORD>((std::wcslen(resolutionHost) + 1) * sizeof(wchar_t))))
    {
        error = WindowsError(provider, L"设置 DNS 回退");
        return false;
    }

    const std::wstring headers = L"Accept: " + std::wstring(accept) + L"\r\n";
    if (!WinHttpSendRequest(request.get(), headers.c_str(), static_cast<DWORD>(-1L),
                            WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
        !WinHttpReceiveResponse(request.get(), nullptr))
    {
        error = WindowsError(provider, L"请求行情");
        return false;
    }

    DWORD status = 0;
    DWORD statusSize = sizeof(status);
    if (!WinHttpQueryHeaders(request.get(), WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                             WINHTTP_HEADER_NAME_BY_INDEX, &status, &statusSize,
                             WINHTTP_NO_HEADER_INDEX) || status != 200)
    {
        error = provider + L" HTTP 状态码 " + std::to_wstring(status);
        return false;
    }

    body.clear();
    constexpr std::size_t maximumBody = 32U * 1024U * 1024U;
    for (;;)
    {
        DWORD available = 0;
        if (!WinHttpQueryDataAvailable(request.get(), &available))
        {
            error = WindowsError(provider, L"读取行情");
            return false;
        }
        if (available == 0) break;
        if (body.size() + available > maximumBody)
        {
            error = provider + L" 响应过大";
            return false;
        }
        const std::size_t offset = body.size();
        body.resize(offset + available);
        DWORD bytesRead = 0;
        if (!WinHttpReadData(request.get(), body.data() + offset, available, &bytesRead))
        {
            error = WindowsError(provider, L"读取行情");
            return false;
        }
        body.resize(offset + bytesRead);
    }
    return true;
}

bool IsSpotCategory(const std::wstring& category)
{
    return category == L"SPOT";
}

// 部分网络会将 www.okx.com 的 DNS 解析长时间挂起或返回错误地址；
// 区域公共入口 eea.okx.com 与主入口使用同一套 v5 API。
constexpr std::array<const wchar_t*, 2> kOkxHosts{L"eea.okx.com", L"www.okx.com"};
std::atomic_size_t preferredOkxHost{0};
std::mutex okxAddressMutex;
std::wstring preferredOkxAddress;

std::wstring SystemProxyServer()
{
    // WinHTTP 直接读取当前用户的系统代理配置（对应 IE/WinINet 设置），
    // 不需要额外链接 advapi32。
    WINHTTP_CURRENT_USER_IE_PROXY_CONFIG config{};
    if (!WinHttpGetIEProxyConfigForCurrentUser(&config)) return {};
    std::wstring proxy;
    if (config.lpszProxy && config.lpszProxy[0]) proxy = config.lpszProxy;
    if (config.lpszAutoConfigUrl) GlobalFree(config.lpszAutoConfigUrl);
    if (config.lpszProxy) GlobalFree(config.lpszProxy);
    if (config.lpszProxyBypass) GlobalFree(config.lpszProxyBypass);
    return proxy;
}

// 系统代理之外再尝试常见的本地代理端口（Clash / v2rayN 等）。
// 用户通常在“系统代理关闭、代理软件单独运行”时也能通过这些端口访问 OKX。
std::vector<std::wstring> LocalProxyCandidates()
{
    std::vector<std::wstring> candidates;
    const std::wstring systemProxy = SystemProxyServer();
    if (!systemProxy.empty()) candidates.push_back(systemProxy);
    static constexpr const wchar_t* kLocalPorts[] = {
        L"127.0.0.1:7897", L"127.0.0.1:7890", L"127.0.0.1:10809", L"127.0.0.1:1080",
    };
    for (const wchar_t* port : kLocalPorts)
        if (std::find(candidates.begin(), candidates.end(), port) == candidates.end())
            candidates.push_back(port);
    return candidates;
}

struct DohResolver
{
    const wchar_t* host;       // DoH 服务器域名（TLS SNI）
    const wchar_t* address;    // 直连 IP，绕过本地被污染的 DNS
    const wchar_t* queryPrefix; // cloudflare 使用 /dns-query，dns.google 使用 /resolve
};

std::vector<std::string> ResolveOkxAddresses(std::wstring& error)
{
    static constexpr std::array<DohResolver, 2> kResolvers{{
        {L"cloudflare-dns.com", L"1.1.1.1", L"/dns-query?name="},
        {L"dns.google", L"8.8.8.8", L"/resolve?name="},
    }};
    std::vector<std::string> addresses;
    std::wstring failures;
    for (const DohResolver& resolver : kResolvers)
    {
        for (const wchar_t* host : kOkxHosts)
        {
            std::string body;
            std::wstring attemptError;
            const std::wstring query =
                std::wstring(resolver.queryPrefix) + host + L"&type=A";
            if (!HttpGet(resolver.host, query, L"OKX DNS 回退", body, attemptError,
                         resolver.address, L"application/dns-json"))
            {
                if (!failures.empty()) failures += L"；";
                failures += std::move(attemptError);
                continue;
            }
            for (std::string& address : ParseDohIpv4Addresses(body))
            {
                if (std::find(addresses.begin(), addresses.end(), address) == addresses.end())
                    addresses.push_back(std::move(address));
            }
        }
    }
    if (addresses.empty())
    {
        if (failures.empty()) failures = L"OKX DNS 回退没有返回有效 IPv4 地址";
        error = std::move(failures);
    }
    return addresses;
}

bool OkxHttpGet(const std::wstring& path, std::string& body, std::wstring& error)
{
    std::wstring cachedAddress;
    {
        std::lock_guard<std::mutex> lock(okxAddressMutex);
        cachedAddress = preferredOkxAddress;
    }
    if (!cachedAddress.empty())
    {
        std::wstring attemptError;
        if (HttpGet(kOkxHosts[0], path, L"OKX (DNS 回退)", body, attemptError,
                    cachedAddress.c_str()))
        {
            error.clear();
            return true;
        }
        std::lock_guard<std::mutex> lock(okxAddressMutex);
        preferredOkxAddress.clear();
    }

    const std::size_t preferred = preferredOkxHost.load() % kOkxHosts.size();
    std::wstring failures;
    for (std::size_t offset = 0; offset < kOkxHosts.size(); ++offset)
    {
        const std::size_t index = (preferred + offset) % kOkxHosts.size();
        const wchar_t* host = kOkxHosts[index];
        std::wstring attemptError;
        if (HttpGet(host, path, L"OKX (" + std::wstring(host) + L")", body, attemptError))
        {
            preferredOkxHost.store(index);
            error.clear();
            return true;
        }
        if (!failures.empty()) failures += L"；";
        failures += std::move(attemptError);
    }

    // 本地代理（Clash / v2rayN 等）：代理端自行解析域名，可绕过被污染的 DNS。
    for (const std::wstring& proxy : LocalProxyCandidates())
    {
        std::wstring attemptError;
        if (HttpGet(kOkxHosts[0], path, L"OKX (代理 " + proxy + L")", body, attemptError,
                    nullptr, L"application/json", proxy.c_str()))
        {
            preferredOkxHost.store(0);
            error.clear();
            return true;
        }
        if (!failures.empty()) failures += L"；";
        failures += std::move(attemptError);
    }

    // DoH 解析真实 IP 后直连，绕过被污染的 DNS（代理不可用时的最后手段）。
    std::wstring resolveError;
    const std::vector<std::string> addresses = ResolveOkxAddresses(resolveError);
    for (const std::string& address : addresses)
    {
        const std::wstring wideAddress(address.begin(), address.end());
        std::wstring attemptError;
        if (HttpGet(kOkxHosts[0], path, L"OKX (DNS 回退)", body, attemptError,
                    wideAddress.c_str()))
        {
            std::lock_guard<std::mutex> lock(okxAddressMutex);
            preferredOkxAddress = wideAddress;
            error.clear();
            return true;
        }
        if (!failures.empty()) failures += L"；";
        failures += std::move(attemptError);
    }
    if (!resolveError.empty())
    {
        if (!failures.empty()) failures += L"；";
        failures += std::move(resolveError);
    }
    error = std::move(failures);
    return false;
}
}

std::wstring Utf8ToWide(const std::string& value)
{
    if (value.empty()) return {};
    const int length = MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                                            static_cast<int>(value.size()), nullptr, 0);
    if (length <= 0) return std::wstring(value.begin(), value.end());
    std::wstring output(static_cast<std::size_t>(length), L'\0');
    MultiByteToWideChar(CP_UTF8, MB_ERR_INVALID_CHARS, value.data(),
                        static_cast<int>(value.size()), output.data(), length);
    return output;
}

std::string WideToAscii(const std::wstring& value)
{
    std::string output;
    output.reserve(value.size());
    for (const wchar_t character : value)
        output.push_back(character <= 0x7f ? static_cast<char>(character) : '?');
    return output;
}

bool MarketClient::FetchCategory(DataSource source, const std::wstring& category,
                                 PriceType priceType,
                                 std::unordered_map<std::string, Ticker>& tickers,
                                 std::wstring& error) const
{
    if (category == L"US-STOCK")
    {
        std::string body;
        tickers.clear();
        if (!HttpGet(L"api.kraken.com", L"/0/public/Ticker?asset_class=tokenized_asset",
                     L"Kraken xStocks", body, error)) return false;
        std::string parseError;
        if (!ParseKrakenStockResponse(body, tickers, parseError))
        {
            error = Utf8ToWide(parseError);
            return false;
        }
        error.clear();
        return true;
    }
    if (!IsSupportedMarket(source, category))
    {
        tickers.clear();
        error = L"数据源不支持该市场；Kraken 加密行情请选择现货或 USD 本位合约。";
        return false;
    }
    switch (source)
    {
    case DataSource::Okx: return FetchOkx(category, priceType, tickers, error);
    case DataSource::Binance: return FetchBinance(category, priceType, tickers, error);
    case DataSource::Kraken: return FetchKraken(category, tickers, error);
    case DataSource::Bybit: return FetchBybit(category, tickers, error);
    default: return FetchBitget(category, tickers, error);
    }
}

double MarketClient::FetchChangeReference(DataSource source, const std::wstring& category,
                                          const std::string& exchangeSymbol, ChangePeriod period,
                                          long long targetSeconds) const
{
    const std::wstring symbol(exchangeSymbol.begin(), exchangeSymbol.end());
    const bool spot = category == L"SPOT";
    const bool coin = category == L"COIN-FUTURES";
    const bool krakenFutures = source == DataSource::Kraken && category == L"USD-FUTURES";
    const wchar_t* host = nullptr;
    std::wstring path;
    switch (source)
    {
    case DataSource::Kraken:
        if (krakenFutures)
        {
            host = L"futures.kraken.com";
            path = L"/api/charts/v1/trade/" + symbol + L"/1d?count=2";
        }
        else
        {
            host = L"api.kraken.com";
            const bool rolling = period == ChangePeriod::Rolling24h;
            path = L"/0/public/OHLC?pair=" + symbol +
                   (rolling ? L"&interval=60&since=" : L"&interval=1440&since=") +
                   std::to_wstring(rolling ? targetSeconds - 7 * 86400 : targetSeconds);
            if (category == L"US-STOCK") path += L"&asset_class=tokenized_asset";
        }
        break;
    case DataSource::Bybit:
        host = L"api.bybit.com";
        path = L"/v5/market/kline?symbol=" + symbol + L"&interval=D&limit=2&category=" +
               (spot ? L"spot" : coin ? L"inverse" : L"linear");
        break;
    case DataSource::Binance:
        host = spot ? L"api.binance.com" : coin ? L"dapi.binance.com" : L"fapi.binance.com";
        path = std::wstring(spot ? L"/api/v3/klines" : coin ? L"/dapi/v1/klines" : L"/fapi/v1/klines") +
               L"?symbol=" + symbol + L"&interval=1d&limit=2";
        break;
    case DataSource::Bitget:
        host = L"api.bitget.com";
        // Bitget's UTA 1D candles open at UTC+8; the 00:00 UTC hourly candle gives the UTC open.
        path = L"/api/v3/market/candles?category=" + category + L"&symbol=" + symbol +
               L"&interval=1H&limit=25";
        break;
    case DataSource::Okx:
        return 0; // The ticker provides sodUtc0 directly.
    }
    std::string body;
    std::wstring error;
    return HttpGet(host, path, host, body, error)
        ? ParseChangeReference(body, source, krakenFutures, period, targetSeconds) : 0;
}

bool MarketClient::FetchStreamMetadata(DataSource source, const std::wstring& category,
                                       std::vector<std::string>& pages, std::wstring& error) const
{
    pages.clear();
    std::string body;
    if (source == DataSource::Kraken && category == L"USD-FUTURES")
    {
        if (!HttpGet(L"futures.kraken.com", L"/derivatives/api/v3/instruments", L"Kraken Futures metadata", body, error)) return false;
        pages.push_back(std::move(body));
    }
    else if (source == DataSource::Kraken)
    {
        const std::wstring assetClass = category == L"US-STOCK" ? L"tokenized_asset" : L"currency";
        if (!HttpGet(L"api.kraken.com", L"/0/public/AssetPairs?aclass_base=" + assetClass, L"Kraken metadata", body, error)) return false;
        pages.push_back(std::move(body));
    }
    if (source != DataSource::Bybit) return true;
    const std::wstring apiCategory = category == L"SPOT" ? L"spot" : category == L"COIN-FUTURES" ? L"inverse" : L"linear";
    std::string cursor;
    for (int page = 0; page < 32; ++page)
    {
        std::wstring path = L"/v5/market/instruments-info?category=" + apiCategory + L"&limit=1000";
        if (!cursor.empty())
        {
            path += L"&cursor=";
            constexpr wchar_t hex[] = L"0123456789ABCDEF";
            for (const unsigned char ch : cursor)
            {
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') path += ch;
                else { path += L'%'; path += hex[ch >> 4]; path += hex[ch & 15]; }
            }
        }
        if (!HttpGet(L"api.bybit.com", path, L"Bybit metadata", body, error)) return false;
        std::string next, parseError;
        if (!BybitNextCursor(body, next, parseError)) { error = Utf8ToWide(parseError); return false; }
        pages.push_back(body);
        if (next.empty()) return true;
        if (next == cursor) break;
        cursor = std::move(next);
    }
    error = L"Bybit metadata pagination incomplete";
    pages.clear();
    return false;
}

bool MarketClient::FetchKraken(const std::wstring& category,
                                std::unordered_map<std::string, Ticker>& tickers, std::wstring& error) const
{
    tickers.clear();
    std::string body, pairs, parseError;
    bool parsed = false;
    if (category == L"SPOT")
    {
        if (!HttpGet(L"api.kraken.com", L"/0/public/AssetPairs?aclass_base=currency", L"Kraken", pairs, error) ||
            !HttpGet(L"api.kraken.com", L"/0/public/Ticker", L"Kraken", body, error)) return false;
        parsed = ParseKrakenSpotResponse(pairs, body, tickers, parseError);
    }
    else
    {
        if (!HttpGet(L"futures.kraken.com", L"/derivatives/api/v3/tickers", L"Kraken Futures", body, error)) return false;
        parsed = ParseKrakenFuturesResponse(body, tickers, parseError);
    }
    error = parsed ? L"" : Utf8ToWide(parseError);
    return parsed;
}

bool MarketClient::FetchBybit(const std::wstring& category,
                               std::unordered_map<std::string, Ticker>& tickers, std::wstring& error) const
{
    tickers.clear();
    const std::wstring apiCategory = category == L"SPOT" ? L"spot" :
        category == L"COIN-FUTURES" ? L"inverse" : L"linear";
    std::vector<std::string> pages;
    std::string cursor, parseError, body;
    // Instrument metadata distinguishes perpetuals from dated futures and maps
    // USDC symbols (e.g. BTCPERP) without mistaking them for USDT contracts.
    for (int page = 0; page < 32; ++page)
    {
        std::wstring path = L"/v5/market/instruments-info?category=" + apiCategory + L"&limit=1000";
        if (!cursor.empty())
        {
            path += L"&cursor=";
            constexpr wchar_t hex[] = L"0123456789ABCDEF";
            for (const unsigned char ch : cursor)
            {
                if ((ch >= 'A' && ch <= 'Z') || (ch >= 'a' && ch <= 'z') ||
                    (ch >= '0' && ch <= '9') || ch == '-' || ch == '_' || ch == '.' || ch == '~') path += ch;
                else { path += L'%'; path += hex[ch >> 4]; path += hex[ch & 15]; }
            }
        }
        if (!HttpGet(L"api.bybit.com", path, L"Bybit", body, error)) return false;
        std::string next;
        if (!BybitNextCursor(body, next, parseError)) { error = Utf8ToWide(parseError); return false; }
        pages.push_back(body);
        if (next.empty()) break;
        if (next == cursor || page == 31) { error = L"Bybit 标的分页未完成，请稍后重试。"; return false; }
        cursor = std::move(next);
    }
    if (!HttpGet(L"api.bybit.com", L"/v5/market/tickers?category=" + apiCategory, L"Bybit", body, error)) return false;
    const bool parsed = ParseBybitResponse(pages, body, category, tickers, parseError);
    error = parsed ? L"" : Utf8ToWide(parseError);
    return parsed;
}

bool MarketClient::FetchBitget(const std::wstring& category,
                               std::unordered_map<std::string, Ticker>& tickers,
                               std::wstring& error) const
{
    std::string body;
    if (!HttpGet(L"api.bitget.com", L"/api/v3/market/tickers?category=" + category,
                 L"Bitget", body, error))
        return false;
    std::string parseError;
    if (!ParseTickerResponse(body, tickers, parseError))
    {
        error = Utf8ToWide(parseError);
        return false;
    }
    error.clear();
    return true;
}

bool MarketClient::FetchOkx(const std::wstring& category, PriceType priceType,
                            std::unordered_map<std::string, Ticker>& tickers,
                            std::wstring& error) const
{
    const bool spot = IsSpotCategory(category);
    std::string body;
    const std::wstring tickerPath = L"/api/v5/market/tickers?instType=" +
                                    std::wstring(spot ? L"SPOT" : L"SWAP");
    if (!OkxHttpGet(tickerPath, body, error)) return false;
    std::string parseError;
    if (!ParseOkxTickerResponse(body, tickers, parseError))
    {
        error = Utf8ToWide(parseError);
        return false;
    }
    if (spot || priceType == PriceType::Last) return true;

    if (priceType == PriceType::Mark)
    {
        if (!OkxHttpGet(L"/api/v5/public/mark-price?instType=SWAP", body, error)) return false;
        if (!OverlayOkxPrices(body, "markPx", true, tickers, parseError))
        {
            error = Utf8ToWide(parseError);
            return false;
        }
    }
    else
    {
        const wchar_t* quote = category == L"USDC-FUTURES" ? L"USDC" :
                               category == L"COIN-FUTURES" ? L"USD" : L"USDT";
        if (!OkxHttpGet(L"/api/v5/market/index-tickers?quoteCcy=" + std::wstring(quote),
                        body, error)) return false;
        if (!OverlayOkxPrices(body, "idxPx", false, tickers, parseError))
        {
            error = Utf8ToWide(parseError);
            return false;
        }
    }
    error.clear();
    return true;
}

bool MarketClient::FetchBinance(const std::wstring& category, PriceType priceType,
                                std::unordered_map<std::string, Ticker>& tickers,
                                std::wstring& error) const
{
    const bool spot = IsSpotCategory(category);
    const bool coin = category == L"COIN-FUTURES";
    const wchar_t* host = spot ? L"api.binance.com" :
                          coin ? L"dapi.binance.com" : L"fapi.binance.com";
    const wchar_t* tickerPath = spot ? L"/api/v3/ticker/24hr?type=MINI" :
                                coin ? L"/dapi/v1/ticker/24hr" : L"/fapi/v1/ticker/24hr";
    std::string body;
    if (!HttpGet(host, tickerPath, L"Binance", body, error)) return false;
    std::string parseError;
    if (!ParseBinanceTickerResponse(body, coin, tickers, parseError))
    {
        error = Utf8ToWide(parseError);
        return false;
    }
    if (spot || priceType == PriceType::Last) return true;

    const wchar_t* premiumPath = coin ? L"/dapi/v1/premiumIndex" : L"/fapi/v1/premiumIndex";
    if (!HttpGet(host, premiumPath, L"Binance", body, error)) return false;
    if (!OverlayBinancePremium(body, coin, tickers, parseError))
    {
        error = Utf8ToWide(parseError);
        return false;
    }
    error.clear();
    return true;
}
} // namespace cryptoprice
