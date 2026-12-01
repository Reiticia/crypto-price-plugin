#include "StreamClient.h"
#include "StreamProtocol.h"
#include "StreamSnapshots.h"
#include "StreamSocket.h"
#include "MarketClient.h"
#include "Module.h"

#include <Windows.h>
#include <winhttp.h>
#include <algorithm>
#include <chrono>
#include <condition_variable>
#include <map>
#include <stdexcept>
#include <thread>

namespace cryptoprice
{
std::atomic<bool> g_processStopping{false};
namespace
{
struct Handle
{
    HINTERNET value{};
    explicit Handle(HINTERNET h = nullptr) : value(h) {}
    ~Handle() { if (value) WinHttpCloseHandle(value); }
    Handle(const Handle&) = delete;
    Handle& operator=(const Handle&) = delete;
};
std::string Utf8(const std::wstring& text)
{
    const int size = WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), nullptr, 0, nullptr, nullptr);
    std::string output(static_cast<std::size_t>(size), '\0');
    if (size) WideCharToMultiByte(CP_UTF8, 0, text.data(), static_cast<int>(text.size()), output.data(), size, nullptr, nullptr);
    return output;
}
std::runtime_error NetworkError(const char* operation)
{
    return std::runtime_error(std::string(operation) + ": Windows error " + std::to_string(GetLastError()));
}

long long UnixSeconds()
{
    return std::chrono::duration_cast<std::chrono::seconds>(
        std::chrono::system_clock::now().time_since_epoch()).count();
}

long long ReferenceTarget(ChangePeriod period, long long now)
{
    return period == ChangePeriod::Today ? now - now % 86400 : now - now % 3600 - 86400;
}

bool NeedsHistory(DataSource source, const std::wstring& category, const Settings& settings)
{
    if (!settings.showChange) return false;
    const bool krakenSpot = source == DataSource::Kraken && category != L"USD-FUTURES";
    if (settings.changePeriod == ChangePeriod::Rolling24h) return krakenSpot;
    return source != DataSource::Okx && !(krakenSpot && settings.updateMode == UpdateMode::HttpPolling);
}

std::string& ChangeField(Ticker& ticker, ChangePeriod period)
{
    return period == ChangePeriod::Today ? ticker.dailyChangePcnt : ticker.price24hPcnt;
}
}
struct StreamClient::Session : std::enable_shared_from_this<Session>
{
    std::atomic<bool> stop{false};
    std::shared_ptr<std::atomic<bool>> closing;
    unsigned long long generation{};
    Callback callback;
    // Serializes stop vs callbacks so old generations cannot call a destroyed owner.
    std::mutex callbackMutex;
    std::mutex waitMutex;
    std::condition_variable wake;
    struct History
    {
        bool enabled{};
        Ticker latest; // Raw quote lacking the selected change, never a stale quote.
        long long target{};
        double price{};
        std::chrono::steady_clock::time_point retry{};
    };
    ChangePeriod period{};
    std::vector<History> history;
    std::condition_variable historyWake;
    bool Stopped() const { return stop.load() || closing->load() || g_processStopping.load(); }
    void Cancel()
    {
        { std::lock_guard<std::mutex> lock(callbackMutex); stop.store(true); }
        wake.notify_all();
        historyWake.notify_all();
    }
    bool Wait(std::chrono::milliseconds delay)
    {
        std::unique_lock<std::mutex> lock(waitMutex);
        return wake.wait_for(lock, delay, [&] { return Stopped(); });
    }
    void Publish(std::vector<StreamQuote>& quotes)
    {
        std::lock_guard<std::mutex> lock(callbackMutex);
        if (Stopped()) return;
        bool newCandidate = false;
        const auto target = history.empty() ? 0 : ReferenceTarget(period, UnixSeconds());
        for (auto& quote : quotes)
        {
            if (history.empty() || !history[quote.index].enabled) continue;
            auto& state = history[quote.index];
            if (quote.success && !quote.ticker.lastPrice.empty() && !quote.ticker.exchangeSymbol.empty() &&
                ChangeField(quote.ticker, period).empty())
            {
                newCandidate |= state.latest.lastPrice.empty();
                state.latest = quote.ticker;
                if (state.target == target && state.price > 0)
                    ChangeField(quote.ticker, period) = ChangeFromReference(quote.ticker.lastPrice, state.price);
            }
            else state.latest.lastPrice.clear();
        }
        callback(generation, quotes);
        if (newCandidate) historyWake.notify_all();
    }

    void LoadReferences(DataSource source, const std::wstring& category,
                        const std::vector<std::size_t>& indexes, const ReferenceFetcher& fetch)
    {
        using namespace std::chrono;
        std::unique_lock<std::mutex> lock(callbackMutex);
        while (!Stopped())
        {
            const auto now = UnixSeconds();
            const auto target = ReferenceTarget(period, now);
            const auto time = steady_clock::now();
            auto delay = seconds(period == ChangePeriod::Today ? 86400 - now % 86400 : 3600 - now % 3600);
            bool attempted = false;
            for (auto index : indexes)
            {
                if (Stopped()) return;
                auto& state = history[index];
                if (state.latest.lastPrice.empty()) continue;
                const auto publishChange = [&] {
                    std::vector<StreamQuote> updates{{index, true, state.latest, {}}};
                    ChangeField(updates.front().ticker, period) = ChangeFromReference(state.latest.lastPrice, state.price);
                    callback(generation, updates);
                };
                if (state.target != target)
                {
                    state.target = target;
                    if (state.price > 0)
                    {
                        state.price = 0;
                        publishChange(); // Do not show the old period if the new reference is missing.
                    }
                    state.retry = {};
                }
                if (state.price > 0) continue;
                if (state.retry > time)
                {
                    delay = (std::min)(delay, ceil<seconds>(state.retry - time));
                    continue;
                }
                const auto symbol = state.latest.exchangeSymbol;
                lock.unlock();
                double price = 0;
                try { price = fetch(source, category, symbol, period, target); }
                catch (const std::exception&) { /* History is optional; keep the price live. */ }
                lock.lock();
                if (Stopped()) return;
                attempted = true;
                if (ReferenceTarget(period, UnixSeconds()) != target) break;
                state.price = price;
                state.retry = steady_clock::now() + minutes(1);
                if (!state.latest.lastPrice.empty() && state.price > 0) publishChange();
            }
            if (!attempted) historyWake.wait_for(lock, delay);
        }
    }
    void Status(const std::vector<std::size_t>& indexes, const std::wstring& error)
    {
        std::vector<StreamQuote> quotes;
        for (auto index : indexes) quotes.push_back({index, false, {}, error});
        Publish(quotes);
    }
    void Run(DataSource source, std::wstring category, std::vector<Instrument> instruments,
             std::vector<std::size_t> indexes)
    {
        int backoff = 1;
        StreamPlan plan;
        bool havePlan = false;
        while (!Stopped())
        {
            try
            {
                if (!havePlan)
                {
                    if (!IsSupportedMarket(source, category))
                        throw std::runtime_error("Unsupported exchange/market combination");
                    std::vector<std::string> metadata;
                    std::wstring error;
                    MarketClient client;
                    if (!client.FetchStreamMetadata(source, category, metadata, error))
                        throw std::runtime_error("Metadata: " + Utf8(error));
                    if (Stopped()) break;
                    plan = BuildStreamPlan(source, category, instruments, metadata);
                    if (!plan.missing.empty())
                    {
                        std::vector<Instrument> missingInstruments, availableInstruments;
                        std::vector<std::size_t> missingIndexes, availableIndexes;
                        for (std::size_t i = 0; i < indexes.size(); ++i)
                        {
                            if (std::binary_search(plan.missing.begin(), plan.missing.end(), i))
                            {
                                missingInstruments.push_back(instruments[i]);
                                missingIndexes.push_back(indexes[i]);
                            }
                            else
                            {
                                availableInstruments.push_back(instruments[i]);
                                availableIndexes.push_back(indexes[i]);
                            }
                        }
                        Status(missingIndexes, L"未找到交易所标的元数据，正在重试");
                        if (availableIndexes.empty())
                        {
                            if (Wait(std::chrono::seconds(backoff))) break;
                            backoff = (std::min)(backoff * 2, 30);
                            continue;
                        }
                        // Recover missing symbols on a separate connection. Existing
                        // subscriptions and quotes remain live during metadata retries.
                        auto self = shared_from_this();
                        std::thread([self, source, category, missingInstruments = std::move(missingInstruments),
                                     missingIndexes = std::move(missingIndexes)]() mutable {
                            self->Run(source, std::move(category), std::move(missingInstruments), std::move(missingIndexes));
                        }).detach();
                        instruments = std::move(availableInstruments);
                        indexes = std::move(availableIndexes);
                    }
                    havePlan = true;
                }
                Connect(plan, indexes, backoff);
            }
            catch (const std::exception& error)
            {
                Status(indexes, L"WebSocket 已断开，正在重连：" + Utf8ToWide(error.what()));
            }
            catch (...) { Status(indexes, L"WebSocket 异常，正在重连"); }
            if (Wait(std::chrono::seconds(backoff))) break;
            backoff = (std::min)(backoff * 2, 30);
        }
    }
    void Poll(DataSource source, const std::wstring& category, const std::vector<Instrument>& instruments,
              const std::vector<std::size_t>& indexes, PriceType priceType, int seconds, const Fetcher& fetch)
    {
        // One sequential request per exchange/market group: never overlap slow
        // polls or accumulate missed ticks. Cancellation interrupts the wait;
        // an in-flight HTTP call finishes privately and cannot publish after Stop.
        while (!Stopped())
        {
            const auto started = std::chrono::steady_clock::now();
            std::vector<StreamQuote> updates;
            try
            {
                std::unordered_map<std::string, Ticker> tickers;
                std::wstring error;
                const bool success = fetch(source, category, priceType, tickers, error);
                for (std::size_t i = 0; i < indexes.size(); ++i)
                {
                    const auto found = tickers.find(WideToAscii(instruments[i].symbol));
                    if (!success) updates.push_back({indexes[i], false, {}, error.empty() ? L"HTTP 行情获取失败" : error});
                    else if (found == tickers.end())
                        updates.push_back({indexes[i], false, {}, L"未找到该标的，请检查市场类型和交易对"});
                    else updates.push_back({indexes[i], true, found->second, {}});
                }
            }
            catch (const std::exception& error)
            {
                for (auto index : indexes) updates.push_back({index, false, {}, Utf8ToWide(error.what())});
            }
            catch (...)
            {
                for (auto index : indexes) updates.push_back({index, false, {}, L"HTTP 行情请求异常"});
            }
            Publish(updates);
            const auto elapsed = std::chrono::steady_clock::now() - started;
            // If a request outlasts the interval, wait a full interval before
            // retrying rather than issuing catch-up requests in a tight loop.
            const auto interval = std::chrono::seconds(seconds);
            const auto delay = elapsed < interval ? interval - elapsed : interval;
            if (Wait(std::chrono::duration_cast<std::chrono::milliseconds>(delay))) break;
        }
    }
    void Connect(const StreamPlan& plan, const std::vector<std::size_t>& indexes, int& backoff)
    {
        Status(indexes, L"WebSocket 连接中，等待订阅快照");
        Handle session(WinHttpOpen(L"TrafficMonitor-CryptoPrice-WebSocket/2.2", WINHTTP_ACCESS_TYPE_AUTOMATIC_PROXY,
                                  WINHTTP_NO_PROXY_NAME, WINHTTP_NO_PROXY_BYPASS, 0));
        if (!session.value) throw NetworkError("WinHttpOpen");
        WinHttpSetTimeouts(session.value, 3000, 3000, 3000, 5000);
        Handle connection(WinHttpConnect(session.value, plan.host.c_str(), plan.port, 0));
        if (!connection.value) throw NetworkError("WinHttpConnect");
        Handle request(WinHttpOpenRequest(connection.value, L"GET", plan.path.c_str(), nullptr,
            WINHTTP_NO_REFERER, WINHTTP_DEFAULT_ACCEPT_TYPES, WINHTTP_FLAG_SECURE));
        if (!request.value || !WinHttpSetOption(request.value, WINHTTP_OPTION_UPGRADE_TO_WEB_SOCKET, nullptr, 0))
            throw NetworkError("WebSocket upgrade option");
        if (!WinHttpSendRequest(request.value, WINHTTP_NO_ADDITIONAL_HEADERS, 0, WINHTTP_NO_REQUEST_DATA, 0, 0, 0) ||
            !WinHttpReceiveResponse(request.value, nullptr)) throw NetworkError("WebSocket handshake");
        DWORD status{}, size = sizeof(status);
        if (!WinHttpQueryHeaders(request.value, WINHTTP_QUERY_STATUS_CODE | WINHTTP_QUERY_FLAG_NUMBER,
                                 nullptr, &status, &size, nullptr) || status != 101)
            throw std::runtime_error("WebSocket HTTP " + std::to_string(status));
        StreamSocket socket(WinHttpWebSocketCompleteUpgrade(request.value, 0));
        if (!socket.Get()) throw NetworkError("WebSocket complete upgrade");
        DWORD keepalive = 30000;
        WinHttpSetOption(socket.Get(), WINHTTP_OPTION_WEB_SOCKET_KEEPALIVE_INTERVAL, &keepalive, sizeof(keepalive));
        DWORD closeTimeout = 1000;
        if (!WinHttpSetOption(socket.Get(), WINHTTP_OPTION_WEB_SOCKET_CLOSE_TIMEOUT, &closeTimeout, sizeof(closeTimeout)))
            throw NetworkError("WebSocket close timeout");
        for (const auto& subscription : plan.subscriptions) socket.Send(subscription);
        std::map<std::string, Ticker> cache;
        // Transport traffic (including heartbeats) proves connection liveness;
        // absence of trades in a closed/illiquid market is not a stale socket.
        std::atomic<ULONGLONG> lastFrame{GetTickCount64()};
        std::atomic<bool> firstQuote{false};
        const auto connectedAt = GetTickCount64();
        std::atomic<bool> finished{false};
        std::mutex guardMutex;
        std::condition_variable guardWake;
        std::thread guard([&] {
            auto lastPing = GetTickCount64();
            std::unique_lock<std::mutex> lock(guardMutex);
            while (!finished.load())
            {
                guardWake.wait_for(lock, std::chrono::milliseconds(100));
                const auto now = GetTickCount64();
                if (Stopped() || now - lastFrame.load() > 75000 || (!firstQuote.load() && now - connectedAt > 30000))
                { socket.Interrupt(); break; }
                if (now - lastPing >= 15000)
                {
                    try { socket.Send(plan.heartbeat); }
                    catch (...) { socket.Interrupt(); break; }
                    lastPing = now;
                }
            }
        });
        const auto finish = [&] {
            finished.store(true); guardWake.notify_all();
            if (guard.joinable()) guard.join();
            // Receive has returned and the guard can no longer send/close.
            // Only the socket destructor may now release the handle.
        };
        StreamSnapshots snapshots;
        try
        {
            std::string message;
            char buffer[16384];
            while (!Stopped())
            {
                DWORD bytes{};
                WINHTTP_WEB_SOCKET_BUFFER_TYPE type{};
                const DWORD result = socket.Receive(buffer, sizeof(buffer), bytes, type);
                if (result != NO_ERROR) throw std::runtime_error("WebSocket receive error " + std::to_string(result));
                if (type == WINHTTP_WEB_SOCKET_CLOSE_BUFFER_TYPE) throw std::runtime_error("WebSocket peer closed");
                lastFrame.store(GetTickCount64());
                if (type != WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE && type != WINHTTP_WEB_SOCKET_UTF8_MESSAGE_BUFFER_TYPE)
                    throw std::runtime_error("Unexpected binary WebSocket payload");
                message.append(buffer, bytes);
                if (message.size() > 2 * 1024 * 1024) throw std::runtime_error("WebSocket message too large");
                if (type == WINHTTP_WEB_SOCKET_UTF8_FRAGMENT_BUFFER_TYPE) continue;
                const auto changed = ApplyStreamMessage(plan, message, cache);
                message.clear();
                if (!changed.empty())
                {
                    firstQuote.store(true);
                    backoff = 1;
                }
                std::vector<StreamQuote> updates;
                for (std::size_t i = 0; i < indexes.size(); ++i)
                {
                    const auto key = WideToAscii(instrumentsFor(indexes[i]));
                    if (std::find(changed.begin(), changed.end(), key) == changed.end()) continue;
                    const auto found = cache.find(key);
                    if (found != cache.end())
                    {
                        snapshots.Observe(indexes[i]);
                        updates.push_back({indexes[i], true, found->second, {}});
                    }
                }
                if (!updates.empty()) Publish(updates);
                // Process this frame's snapshots first, then warn once per
                // missing instrument (including on heartbeat-only frames).
                std::vector<StreamQuote> missing;
                for (auto index : snapshots.Missing(indexes, std::chrono::milliseconds(GetTickCount64() - connectedAt)))
                    missing.push_back({index, false, {}, L"已连接但尚未收到该标的快照，请检查订阅／市场状态"});
                if (!missing.empty()) Publish(missing);
            }
        }
        catch (...) { finish(); throw; }
        finish();
    }
    // Full settings snapshot; indexes refer to this immutable vector.
    std::vector<Instrument> configured;
    const std::wstring& instrumentsFor(std::size_t index) const { return configured.at(index).symbol; }
};

StreamClient::StreamClient(Fetcher fetcher, ReferenceFetcher referenceFetcher)
    : fetcher_(std::move(fetcher)), referenceFetcher_(std::move(referenceFetcher))
{
    if (fetcher_) return;
    fetcher_ = [](DataSource source, const std::wstring& category, PriceType type,
                  std::unordered_map<std::string, Ticker>& tickers, std::wstring& error) {
        return MarketClient{}.FetchCategory(source, category, type, tickers, error);
    };
    if (!referenceFetcher_) referenceFetcher_ = [](DataSource source, const std::wstring& category,
        const std::string& symbol, ChangePeriod period, long long target) {
        return MarketClient{}.FetchChangeReference(source, category, symbol, period, target);
    };
}
StreamClient::~StreamClient() { Stop(); }
void StreamClient::Stop()
{
    if (current_) { current_->Cancel(); current_.reset(); }
}
void StreamClient::Start(const Settings& settings, unsigned long long generation, Callback callback)
{
    Stop();
    if (closing_->load() || settings.instruments.empty()) return;
    // TrafficMonitor has no pre-unload callback. Background requests cannot safely
    // execute after FreeLibrary. Keep the DLL mapped until process exit; no
    // network joins or static-singleton destruction occur under the loader lock.
    HMODULE pinned{};
    if (!GetModuleHandleExW(GET_MODULE_HANDLE_EX_FLAG_FROM_ADDRESS | GET_MODULE_HANDLE_EX_FLAG_PIN,
                           reinterpret_cast<LPCWSTR>(&g_moduleInstance), &pinned))
        throw std::runtime_error("Cannot pin market data plugin module");
    auto session = std::make_shared<Session>();
    session->closing = closing_; session->generation = generation;
    session->callback = std::move(callback); session->configured = settings.instruments;
    current_ = session;
    std::map<std::pair<DataSource, std::wstring>, std::vector<std::size_t>> groups;
    for (std::size_t i = 0; i < settings.instruments.size(); ++i)
        groups[{InstrumentSource(settings.instruments[i]), settings.instruments[i].category}].push_back(i);
    if (referenceFetcher_)
    {
        for (const auto& [key, indexes] : groups)
            if (NeedsHistory(key.first, key.second, settings))
            {
                if (session->history.empty()) session->history.resize(settings.instruments.size());
                for (auto index : indexes) session->history[index].enabled = true;
            }
        session->period = settings.changePeriod;
    }
    try
    {
    for (const auto& [key, indexes] : groups)
    {
        std::vector<Instrument> instruments;
        for (auto index : indexes) instruments.push_back(settings.instruments[index]);
        std::thread([session, key, instruments = std::move(instruments), indexes,
                     mode = settings.updateMode, type = settings.priceType,
                     seconds = std::clamp(settings.refreshSeconds, 2, 300), fetch = fetcher_] {
            if (mode == UpdateMode::HttpPolling)
                session->Poll(key.first, key.second, instruments, indexes, type, seconds, fetch);
            else session->Run(key.first, key.second, instruments, indexes);
        }).detach();
        if (!session->history.empty() && session->history[indexes.front()].enabled)
            std::thread([session, key, indexes, fetch = referenceFetcher_] {
                session->LoadReferences(key.first, key.second, indexes, fetch);
            }).detach();
    }
    }
    catch (...) { session->Cancel(); current_.reset(); throw; }
}
} // namespace cryptoprice
