#include "CryptoPricePlugin.h"
#include <chrono>
#include <future>
#include <iostream>
#include <string>
#include <thread>

namespace cryptoprice
{
struct CryptoPricePluginTestAccess
{
    static int Run()
    {
        int failures{};
        const auto check = [&](bool ok, const char* text) {
            if (!ok) { ++failures; std::cerr << "FAILED: " << text << '\n'; }
        };
        CryptoPricePlugin plugin;
        Settings settings;
        settings.showChange = false;
        settings.instruments = {{L"SPOT", L"BTCUSDT", 2, DataSource::Bitget},
                                {L"SPOT", L"ETHUSDT", 2, DataSource::Bitget}};
        const auto seed = [&](const Settings& selected) {
            plugin.ApplySettings(selected);
            const auto current = plugin.generation_.load();
            plugin.pending_ = {current, {}};
            for (const auto& instrument : selected.instruments)
                plugin.pending_.quotes.push_back({instrument, false, {}, L"Waiting"});
            // Exercise the real host callback without starting network workers.
            plugin.streamStarted_ = true;
            return current;
        };
        const auto generation = seed(settings);
        const auto price = [](std::size_t index, const char* last) {
            Ticker ticker;
            ticker.lastPrice = last;
            return StreamQuote{index, true, ticker, {}};
        };
        const auto value = [&](int index) { return std::wstring(plugin.GetItem(index + 1)->GetItemValueText()); };

        plugin.QueueStreamQuotes(generation, {price(0, "100"), {1, false, {}, L"Offline"}});
        check(value(0) == L"--" && plugin.hasPending_, "worker queues data without mutating host display strings");
        plugin.DataRequired();
        check(value(0) == L"100.00" && value(1) == L"--" && !plugin.hasPending_, "first host callback consumes pushed quotes");

        plugin.QueueStreamQuotes(generation, {price(0, "200")});
        plugin.DataRequired();
        check(value(0) == L"200.00" && !plugin.hasPending_, "consecutive price update has no display interval");
        plugin.QueueStreamQuotes(generation, {{1, false, {}, L"Offline"}, price(0, "210")});
        plugin.DataRequired();
        check(value(0) == L"210.00" && value(1) == L"--", "repeated error does not delay a healthy instrument");

        plugin.QueueStreamQuotes(generation, {{1, false, {}, L"Subscription failed"}, price(0, "220")});
        plugin.DataRequired();
        check(value(0) == L"220.00" && !plugin.hasPending_, "changed error and successful quote are consumed together");
        check(std::wstring(plugin.GetTooltipInfo()).find(L"Subscription failed") != std::wstring::npos,
              "changed error appears in tooltip");
        check(std::wstring(plugin.GetItem(0)->GetItemValueText()).find(L"220.00") != std::wstring::npos,
              "aggregate reflects latest pushed price");
        plugin.DataRequired();
        check(value(0) == L"220.00" && !plugin.hasPending_, "host refresh without a push preserves displayed quote");

        plugin.QueueStreamQuotes(generation, {{0, false, {}, L"Disconnected"}});
        plugin.DataRequired();
        check(value(0) == L"--", "disconnect clears cached price on next host callback");
        plugin.QueueStreamQuotes(generation, {price(0, "300")});
        plugin.DataRequired();
        check(value(0) == L"300.00", "recovery price is not throttled");

        plugin.QueueStreamQuotes(generation, {{0, false, {}, L"Temporary error"}, price(0, "400")});
        plugin.QueueStreamQuotes(generation, {price(0, "410"), price(1, "50")});
        plugin.DataRequired();
        check(value(0) == L"410.00" && value(1) == L"50.00", "bursts coalesce to latest quote per instrument");
        check(std::wstring(plugin.GetTooltipInfo()).find(L"Temporary error") == std::wstring::npos,
              "superseded errors do not leak into display");

        plugin.QueueStreamQuotes(generation - 1, {{0, false, {}, L"Stale generation"}});
        plugin.QueueStreamQuotes(generation, {price(kMaxInstruments, "999")});
        plugin.QueueStreamQuotes(generation, {});
        check(!plugin.hasPending_, "stale, invalid and empty updates do not publish pending data");
        plugin.DataRequired();
        check(value(0) == L"410.00", "stale generation cannot change displayed state");

        plugin.pending_.generation = generation - 1;
        plugin.pending_.quotes[0].success = false;
        plugin.hasPending_ = true;
        plugin.DataRequired();
        check(value(0) == L"410.00", "stale pending result is discarded");
        Settings changes;
        changes.instruments = {{L"US-STOCK", L"AAPL", 2, DataSource::Kraken},
                               {L"SPOT", L"BTCUSD", 2, DataSource::Kraken}};
        const auto rollingGeneration = seed(changes);
        Ticker ticker;
        ticker.lastPrice = "100";
        ticker.price24hPcnt = "0.12";
        ticker.dailyChangePcnt = "-0.03";
        plugin.QueueStreamQuotes(rollingGeneration, {{0, true, ticker, {}}, {1, true, ticker, {}}});
        plugin.DataRequired();
        check(value(0) == L"100.00 +12.00%" && value(1) == L"100.00 +12.00%",
              "rolling change applies to stocks and crypto");
        check(std::wstring(plugin.GetItem(1)->GetItemValueSampleText()).find(L'%') != std::wstring::npos &&
              std::wstring(plugin.GetItem(0)->GetItemValueSampleText()).find(L'%') != std::wstring::npos,
              "stock and aggregate reserve change width");
        check(std::wstring(plugin.GetTooltipInfo()).find(L"滚动 24 小时") != std::wstring::npos,
              "tooltip identifies rolling period");
        changes.changePeriod = ChangePeriod::Today;
        const auto todayGeneration = seed(changes);
        plugin.QueueStreamQuotes(todayGeneration, {{0, true, ticker, {}}});
        plugin.DataRequired();
        check(value(0) == L"100.00 -3.00%" &&
              std::wstring(plugin.GetTooltipInfo()).find(L"今日涨跌（UTC）") != std::wstring::npos,
              "today displays only daily change with UTC tooltip");
        ticker.dailyChangePcnt.clear();
        plugin.QueueStreamQuotes(todayGeneration, {{0, true, ticker, {}}});
        plugin.DataRequired();
        check(value(0) == L"100.00 --", "missing today does not fall back to rolling");
        changes.changePeriod = ChangePeriod::Rolling24h;
        const auto noReferenceGeneration = seed(changes);
        ticker.price24hPcnt.clear();
        ticker.dailyChangePcnt = "0.03";
        plugin.QueueStreamQuotes(noReferenceGeneration, {{0, true, ticker, {}}});
        plugin.DataRequired();
        check(value(0) == L"100.00 --", "missing rolling does not fall back to today");
        changes.showChange = false;
        const auto hiddenGeneration = seed(changes);
        plugin.QueueStreamQuotes(hiddenGeneration, {{0, true, ticker, {}}});
        plugin.DataRequired();
        check(value(0) == L"100.00" && std::wstring(plugin.GetItem(1)->GetItemValueSampleText()).find(L'%') == std::wstring::npos,
              "hide switch removes change and reserved width");

        const auto* item = plugin.GetItem(1);
        const wchar_t* heldLabel = item->GetItemLableText();
        const wchar_t* heldValue = item->GetItemValueText();
        const wchar_t* heldTooltip = plugin.GetTooltipInfo();
        const std::wstring labelBefore = heldLabel, tooltipBefore = heldTooltip;
        std::thread writer([&] {
            for (int i = 0; i < 100; ++i)
            {
                const auto current = seed(i % 2 ? changes : settings);
                plugin.QueueStreamQuotes(current, {price(0, i % 2 ? "200" : "300")});
                plugin.DataRequired();
            }
        });
        for (int i = 0; i < 100; ++i)
        {
            check(labelBefore == heldLabel && std::wstring(heldValue) == L"100.00" &&
                  tooltipBefore == heldTooltip, "host text pointers survive quote and configuration publications");
            check(!std::wstring(item->GetItemName()).empty() &&
                  !std::wstring(item->GetItemValueSampleText()).empty(), "another getter does not invalidate held text");
        }
        writer.join();
        check(value(0) == L"200.00", "getter picks up the new quote when called again");

        using namespace std::chrono_literals;
        struct PollState
        {
            std::promise<void> oldEntered, releaseOld, oldReturned;
            std::shared_future<void> released = releaseOld.get_future().share();
        };
        const auto pollState = std::make_shared<PollState>();
        CryptoPricePlugin polling([pollState](DataSource source, const std::wstring&, PriceType,
            std::unordered_map<std::string, Ticker>& quotes, std::wstring&) {
            const bool old = source == DataSource::Bitget;
            if (old)
            {
                pollState->oldEntered.set_value();
                pollState->released.wait();
            }
            quotes[old ? "BTCUSDT" : "ETHUSDT"].lastPrice = old ? "111" : "222";
            if (old) pollState->oldReturned.set_value();
            return true;
        });
        settings.updateMode = UpdateMode::HttpPolling;
        settings.instruments.resize(1);
        polling.ApplySettings(settings);
        polling.DataRequired();
        check(pollState->oldEntered.get_future().wait_for(2s) == std::future_status::ready,
              "old session has a poll in flight before switching settings");
        std::atomic<bool> stopMonitor{false};
        std::thread monitor([&] {
            while (!stopMonitor)
            {
                polling.DataRequired();
                std::this_thread::sleep_for(1ms);
            }
        });
        settings.instruments[0] = {L"SPOT", L"ETHUSDT", 2, DataSource::Okx};
        polling.ApplySettings(settings);
        const auto* switched = polling.GetItem(1);
        const auto deadline = std::chrono::steady_clock::now() + 2s;
        while (std::wstring(switched->GetItemValueText()) != L"222.00" &&
               std::chrono::steady_clock::now() < deadline)
            std::this_thread::sleep_for(1ms);
        check(std::wstring(switched->GetItemValueText()) == L"222.00" &&
              std::wstring(switched->GetItemLableText()).find(L"ETH") != std::wstring::npos,
              "monitor starts and displays the new session while the old poll is blocked");
        pollState->releaseOld.set_value();
        check(pollState->oldReturned.get_future().wait_for(2s) == std::future_status::ready,
              "old request finishes after the new quote is displayed");
        stopMonitor = true;
        monitor.join();
        polling.DataRequired();
        check(std::wstring(switched->GetItemValueText()) == L"222.00",
              "late old quote cannot overwrite the new instrument");
        return failures ? 1 : 0;
    }
};
} // namespace cryptoprice

int main() { return cryptoprice::CryptoPricePluginTestAccess::Run(); }
