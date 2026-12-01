#include "StreamProtocol.h"
#include "StreamSnapshots.h"
#include <cmath>
#include <iostream>

int main()
{
    using namespace cryptoprice;
    int failures{};
    const auto check = [&](bool ok, const char* text) { if (!ok) { ++failures; std::cerr << "FAILED: " << text << '\n'; } };
    const auto planFor = [](DataSource source, const std::wstring& category, const std::wstring& symbol,
                            const std::vector<std::string>& metadata = {}) {
        return BuildStreamPlan(source, category, {{category, symbol, 2, source}}, metadata);
    };
    const std::string info = R"({"retCode":0,"result":{"category":"linear","list":[
      {"symbol":"BTCPERP","baseCoin":"BTC","quoteCoin":"USDC","status":"Trading","contractType":"LinearPerpetual"},
      {"symbol":"BTCUSDT-261225","baseCoin":"BTC","quoteCoin":"USDT","status":"Trading","contractType":"LinearFutures"}]}})";
    auto bybit = planFor(DataSource::Bybit, L"USDC-FUTURES", L"BTCUSDC", {info});
    check(bybit.host == L"stream.bybit.com" && bybit.path == L"/v5/public/linear" &&
          bybit.subscriptions[0].find("tickers.BTCPERP") != std::string::npos, "Bybit wire symbol derived from metadata");
    std::map<std::string, Ticker> cache;
    ApplyStreamMessage(bybit, R"({"topic":"tickers.BTCPERP","type":"snapshot","data":{"symbol":"BTCPERP","lastPrice":"100","markPrice":"101","indexPrice":"102","price24hPcnt":"0.01"}})", cache);
    ApplyStreamMessage(bybit, R"({"topic":"tickers.BTCPERP","type":"delta","data":{"markPrice":"103"}})", cache);
    check(cache.at("BTCUSDC").lastPrice == "100" && cache.at("BTCUSDC").indexPrice == "102" &&
          cache.at("BTCUSDC").markPrice == "103" && cache.at("BTCUSDC").price24hPcnt == "0.01",
          "Bybit omitted delta fields retain snapshot state");
    ApplyStreamMessage(bybit, R"({"topic":"tickers.BTCPERP","type":"snapshot","data":{"lastPrice":"200"}})", cache);
    check(cache.at("BTCUSDC").markPrice.empty(), "Bybit new snapshot clears old fields");
    const auto before = cache;
    check(ApplyStreamMessage(bybit, R"({"op":"pong","success":true})", cache).empty() && cache.size() == before.size(), "pong never overwrites quote");
    bool rejected{};
    try { ApplyStreamMessage(bybit, R"({"op":"subscribe","success":false,"ret_msg":"invalid symbol"})", cache); }
    catch (...) { rejected = true; }
    check(rejected, "subscription failures surface as reconnect errors");
    auto unavailableFuture = planFor(DataSource::Bybit, L"USDT-FUTURES", L"BTCUSDT", {info});
    check(unavailableFuture.missing == std::vector<std::size_t>{0} && unavailableFuture.subscriptions.empty(),
          "dated future metadata cannot satisfy perpetual subscription");
    const std::vector<Instrument> bybitInstruments{
        {L"USDC-FUTURES", L"BTCUSDC", 2, DataSource::Bybit},
        {L"USDC-FUTURES", L"ETHUSDC", 2, DataSource::Bybit}};
    auto partialBybit = BuildStreamPlan(DataSource::Bybit, L"USDC-FUTURES", bybitInstruments, {info});
    check(partialBybit.missing == std::vector<std::size_t>{1} &&
          partialBybit.symbols.at("BTCPERP") == "BTCUSDC" &&
          partialBybit.subscriptions[0].find("tickers.BTCPERP") != std::string::npos,
          "Bybit subscribes available symbols and identifies each missing input");
    const std::string recoveredBybit = R"({"retCode":0,"result":{"category":"linear","list":[
      {"symbol":"BTCPERP","baseCoin":"BTC","quoteCoin":"USDC","status":"Trading","contractType":"LinearPerpetual"},
      {"symbol":"ETHPERP","baseCoin":"ETH","quoteCoin":"USDC","status":"Trading","contractType":"LinearPerpetual"}]}})";
    auto recovered = BuildStreamPlan(DataSource::Bybit, L"USDC-FUTURES", {bybitInstruments[1]}, {recoveredBybit});
    check(recovered.missing.empty() && recovered.symbols.at("ETHPERP") == "ETHUSDC" &&
          recovered.subscriptions[0].find("tickers.ETHPERP") != std::string::npos,
          "Bybit missing symbol becomes subscribable when metadata recovers");
    ApplyStreamMessage(partialBybit, R"({"topic":"tickers.BTCPERP","type":"snapshot","data":{"lastPrice":"300"}})", cache);
    std::map<std::string, Ticker> recoveryCache;
    ApplyStreamMessage(recovered, R"({"topic":"tickers.ETHPERP","type":"snapshot","data":{"lastPrice":"10"}})", recoveryCache);
    check(cache.at("BTCUSDC").lastPrice == "300" && recoveryCache.at("ETHUSDC").lastPrice == "10",
          "recovery subscription preserves healthy connection quotes");

    auto okx = planFor(DataSource::Okx, L"USDT-FUTURES", L"BTCUSDT");
    check(okx.port == 443 && okx.subscriptions[0].find("BTC-USDT-SWAP") != std::string::npos &&
          okx.subscriptions[0].find("index-tickers") != std::string::npos, "OKX port 443 plus three price channels");
    cache.clear();
    ApplyStreamMessage(okx, R"({"arg":{"channel":"tickers","instId":"BTC-USDT-SWAP"},"data":[{"last":"100","open24h":"80","sodUtc0":"125"}]})", cache);
    ApplyStreamMessage(okx, R"({"arg":{"channel":"mark-price","instId":"BTC-USDT-SWAP"},"data":[{"markPx":"101"}]})", cache);
    ApplyStreamMessage(okx, R"({"arg":{"channel":"index-tickers","instId":"BTC-USDT"},"data":[{"idxPx":"102"}]})", cache);
    check(cache.at("BTCUSDT").lastPrice == "100" && cache.at("BTCUSDT").markPrice == "101" &&
          cache.at("BTCUSDT").indexPrice == "102" && std::stod(cache.at("BTCUSDT").price24hPcnt) == 0.25 &&
          std::stod(cache.at("BTCUSDT").dailyChangePcnt) == -0.2,
          "OKX price channels preserve both distinct changes from the ticker");

    auto okxDot = planFor(DataSource::Okx, L"COIN-FUTURES", L"DOTUSD");
    check(okxDot.subscriptions[0].find("\"channel\":\"tickers\",\"instId\":\"DOT-USD-SWAP\"") != std::string::npos &&
          okxDot.subscriptions[0].find("\"channel\":\"mark-price\",\"instId\":\"DOT-USD-SWAP\"") != std::string::npos &&
          okxDot.subscriptions[0].find("\"channel\":\"index-tickers\",\"instId\":\"DOT-USD\"") != std::string::npos,
          "OKX coin futures derive DOT USD wire identifiers for all channels");
    cache.clear();
    ApplyStreamMessage(okxDot, R"({"arg":{"channel":"tickers","instId":"DOT-USD-SWAP"},"data":[{"last":"5"}]})", cache);
    ApplyStreamMessage(okxDot, R"({"arg":{"channel":"mark-price","instId":"DOT-USD-SWAP"},"data":[{"markPx":"6"}]})", cache);
    ApplyStreamMessage(okxDot, R"({"arg":{"channel":"index-tickers","instId":"DOT-USD"},"data":[{"idxPx":"7"}]})", cache);
    check(cache.at("DOTUSD").lastPrice == "5" && cache.at("DOTUSD").markPrice == "6" &&
          cache.at("DOTUSD").indexPrice == "7", "OKX DOT USD channels update the same quote");


    auto binance = planFor(DataSource::Binance, L"COIN-FUTURES", L"BTCUSD");
    check(binance.path == L"/market/ws" && binance.subscriptions[0].find("btcusd_perp@markPrice@1s") != std::string::npos,
          "Binance derivatives use market routing and coin perpetual symbol");
    cache.clear();
    ApplyStreamMessage(binance, R"({"e":"24hrTicker","s":"BTCUSD_PERP","c":"100","P":"2.5"})", cache);
    ApplyStreamMessage(binance, R"({"e":"markPriceUpdate","s":"BTCUSD_PERP","p":"101","i":"102"})", cache);
    check(cache.at("BTCUSD").lastPrice == "100" && cache.at("BTCUSD").markPrice == "101" &&
          std::abs(std::stod(cache.at("BTCUSD").price24hPcnt) - 0.025) < 1e-10, "Binance separate event types and percentage scaling");
    auto bitget = planFor(DataSource::Bitget, L"USDT-FUTURES", L"BTCUSDT");
    check(bitget.path == L"/v3/ws/public" && bitget.subscriptions[0].find("\"topic\":\"ticker\"") != std::string::npos,
          "Bitget UTA v3 ticker protocol");
    cache.clear();
    ApplyStreamMessage(bitget, R"({"arg":{"symbol":"BTCUSDT","topic":"ticker"},"action":"snapshot","data":[{"lastPrice":"100","markPrice":"101","indexPrice":"102","price24hPcnt":"0.05"}]})", cache);
    check(cache.at("BTCUSDT").price24hPcnt == "0.05" && cache.at("BTCUSDT").indexPrice == "102", "Bitget snapshot fields");

    const std::string pairs = R"({"error":[],"result":{"XXBTZUSD":{"wsname":"XBT/USD","status":"online","aclass_base":"currency"},
      "AAPLxUSD":{"wsname":"AAPLx/USD","status":"online","aclass_base":"tokenized_asset"},
      "AAPLSPVUSD":{"wsname":"AAPLx/USD","status":"online","aclass_base":"tokenized_asset"}}})";
    auto kraken = planFor(DataSource::Kraken, L"SPOT", L"BTCUSD", {pairs});
    check(kraken.path == L"/v2" && kraken.subscriptions[0].find("BTC/USD") != std::string::npos, "Kraken v2 BTC not REST XBT");
    cache.clear();
    ApplyStreamMessage(kraken, R"({"channel":"ticker","type":"snapshot","data":[{"symbol":"BTC/USD","last":100.5,"change_pct":2.5}]})", cache);
    check(cache.at("BTCUSD").lastPrice == "100.5" && std::abs(std::stod(cache.at("BTCUSD").price24hPcnt)-0.025)<1e-10, "Kraken v2 numbers and real change_pct");
    auto stock = planFor(DataSource::Kraken, L"US-STOCK", L"AAPL", {pairs});
    check(stock.symbols.size() == 1 && stock.subscriptions[0].find("AAPLx/USD") != std::string::npos, "Kraken xStocks subscribes actual USD token symbol");
    cache.clear();
    ApplyStreamMessage(stock, R"({"channel":"ticker","type":"snapshot","data":[{"symbol":"AAPLx/USD","last":352.5,"change_pct":1}]})", cache);
    check(cache.at("AAPL").lastPrice == "352.5" && std::stod(cache.at("AAPL").price24hPcnt) == 0.01 &&
          cache.at("AAPL").dailyChangePcnt.empty(),
          "xStocks use Kraken's actual rolling percentage without substituting it for daily");
    const std::string restrictedPairs = R"({"error":[],"result":{
      "AAPLxUSD":{"wsname":"AAPLx/USD","status":"online","aclass_base":"tokenized_asset"},
      "SNDKxUSD":{"wsname":"SNDKx/USD","status":"post_only","aclass_base":"tokenized_asset"},
      "WBDxUSD":{"wsname":"WBDx/USD","status":"cancel_only","aclass_base":"tokenized_asset"},
      "QQQxUSD":{"wsname":"QQQx/USD","status":"limit_only","aclass_base":"tokenized_asset"},
      "OFFxUSD":{"wsname":"OFFx/USD","status":"offline","aclass_base":"tokenized_asset"},
      "MISSxUSD":{"wsname":"MISSx/USD","aclass_base":"tokenized_asset"},
      "XXBTZUSD":{"wsname":"XBT/USD","status":"post_only","aclass_base":"currency"}}})";
    auto mixedStocks = BuildStreamPlan(DataSource::Kraken, L"US-STOCK",
        {{L"US-STOCK", L"AAPL", 2, DataSource::Kraken}, {L"US-STOCK", L"SNDK", 2, DataSource::Kraken},
         {L"US-STOCK", L"WBD", 2, DataSource::Kraken}, {L"US-STOCK", L"QQQ", 2, DataSource::Kraken}},
        {restrictedPairs});
    check(mixedStocks.symbols.size() == 4 && mixedStocks.symbols.at("SNDKx/USD") == "SNDK" &&
          mixedStocks.subscriptions[0].find("SNDKx/USD") != std::string::npos,
          "restricted stock trading must not block the whole group's public ticker subscription");
    cache.clear();
    ApplyStreamMessage(mixedStocks, R"({"channel":"ticker","type":"snapshot","data":[{"symbol":"SNDKx/USD","last":757.3}]})", cache);
    check(cache.at("SNDK").lastPrice == "757.3" && cache.at("SNDK").price24hPcnt.empty(),
          "post_only stock still accepts last-trade snapshots without fabricated change");
    const std::vector<Instrument> krakenInstruments{
        {L"US-STOCK", L"AAPL", 2, DataSource::Kraken}, {L"US-STOCK", L"OFF", 2, DataSource::Kraken},
        {L"US-STOCK", L"MISS", 2, DataSource::Kraken}};
    auto partialKraken = BuildStreamPlan(DataSource::Kraken, L"US-STOCK", krakenInstruments, {restrictedPairs});
    check(partialKraken.missing == std::vector<std::size_t>({1, 2}) &&
          partialKraken.symbols.at("AAPLx/USD") == "AAPL" &&
          partialKraken.subscriptions[0].find("AAPLx/USD") != std::string::npos,
          "Kraken subscribes available stock and reports each unavailable index");
    const std::string recoveredPairs = R"({"error":[],"result":{
      "OFFxUSD":{"wsname":"OFFx/USD","status":"online","aclass_base":"tokenized_asset"}}})";
    auto recoveredKraken = BuildStreamPlan(DataSource::Kraken, L"US-STOCK",
        {krakenInstruments[1], krakenInstruments[2]}, {recoveredPairs});
    check(recoveredKraken.missing == std::vector<std::size_t>{1} &&
          recoveredKraken.symbols.at("OFFx/USD") == "OFF" &&
          recoveredKraken.subscriptions[0].find("OFFx/USD") != std::string::npos,
          "Kraken recovered symbol subscribes while other missing symbols continue retrying");
    auto missingSpot = planFor(DataSource::Kraken, L"SPOT", L"BTCUSD", {restrictedPairs});
    check(missingSpot.missing == std::vector<std::size_t>{0} && missingSpot.subscriptions.empty(),
          "stock status allowance does not change crypto spot filtering");
    auto allMissing = BuildStreamPlan(DataSource::Kraken, L"US-STOCK",
        {krakenInstruments[1], krakenInstruments[2]}, {restrictedPairs});
    check(allMissing.missing == std::vector<std::size_t>({0, 1}) && allMissing.subscriptions.empty(),
          "all unavailable symbols remain eligible for metadata retry");
    auto futures = planFor(DataSource::Kraken, L"USD-FUTURES", L"BTCUSD",
        {R"({"result":"success","instruments":[{"symbol":"PF_XBTUSD","base":"BTC","quote":"USD","tradeable":true,"suspended":false}]})"});
    auto partialFutures = BuildStreamPlan(DataSource::Kraken, L"USD-FUTURES",
        {{L"USD-FUTURES", L"ETHUSD", 2, DataSource::Kraken},
         {L"USD-FUTURES", L"BTCUSD", 2, DataSource::Kraken}},
        {R"({"result":"success","instruments":[{"symbol":"PF_XBTUSD","base":"BTC","quote":"USD","tradeable":true,"suspended":false}]})"});
    check(partialFutures.missing == std::vector<std::size_t>{0} &&
          partialFutures.symbols.at("PF_XBTUSD") == "BTCUSD",
          "Kraken futures report missing first input without blocking later available symbols");
    check(futures.subscriptions[0].find("PF_XBTUSD") != std::string::npos, "Kraken Futures PF wire symbol");
    cache.clear();
    ApplyStreamMessage(futures, R"({"feed":"ticker","product_id":"PF_XBTUSD","last":100,"markPrice":101,"index":102,"change":-2})", cache);
    check(cache.at("BTCUSD").indexPrice == "102" && std::stod(cache.at("BTCUSD").price24hPcnt) == -0.02, "Kraken Futures ticker fields");
    cache.clear(); // Every connection starts fresh, never reusing the previous generation.
    ApplyStreamMessage(bybit, R"({"topic":"tickers.BTCPERP","type":"delta","data":{"markPrice":"103"}})", cache);
    check(cache.empty(), "delta before reconnect snapshot is ignored");
    rejected = false;
    try { ApplyStreamMessage(bybit, "{broken", cache); } catch (...) { rejected = true; }
    check(rejected, "malformed messages do not silently overwrite cache");
    StreamSnapshots snapshots;
    const std::vector<std::size_t> indexes{2, 5, 9};
    snapshots.Observe(2);
    check(snapshots.Missing(indexes, std::chrono::seconds(30)).empty(), "missing snapshot grace period");
    snapshots.Observe(5); // A snapshot in the timeout-crossing frame is processed before warning.
    check(snapshots.Missing(indexes, std::chrono::seconds(31)) == std::vector<std::size_t>{9},
          "only actually missing indexes are warned");
    check(snapshots.Missing(indexes, std::chrono::seconds(32)).empty() &&
          snapshots.Missing(indexes, std::chrono::seconds(90)).empty(),
          "repeated heartbeat and price frames do not repeat missing warnings");
    snapshots.Observe(9);
    check(snapshots.Missing(indexes, std::chrono::seconds(91)).empty(), "late snapshot resolves missing instrument");
    StreamSnapshots reconnected;
    check(reconnected.Missing(indexes, std::chrono::seconds(31)) == indexes,
          "new connection resets both seen and warned indexes");
    return failures ? 1 : 0;
}
