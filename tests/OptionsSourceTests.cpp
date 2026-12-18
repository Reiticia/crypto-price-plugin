#include "OptionsWindow.h"
#include "Module.h"

#include <Windows.h>
#include <iostream>
#include <string>

HINSTANCE g_moduleInstance{};
namespace
{
int failures{};
bool visited{};
bool saveMode{};
bool submitted{};
cryptoprice::UpdateMode targetMode{cryptoprice::UpdateMode::WebSocket};
void Check(bool condition, const char* message)
{
    if (!condition) { std::cerr << "FAILED: " << message << '\n'; ++failures; }
}
BOOL CALLBACK Inspect(HWND window, LPARAM)
{
    wchar_t name[128]{};
    GetClassNameW(window, name, 128);
    if (std::wstring(name) != L"TrafficMonitorCryptoPriceOptions") return TRUE;
    visited = true;
    if (saveMode)
    {
        if (submitted) return FALSE;
        submitted = true;
        Check(!IsWindowEnabled(GetDlgItem(window, 1015)), "first row cannot move up");
        SendDlgItemMessageW(window, 1016, BM_CLICK, 0, 0);
        Check(SendDlgItemMessageW(window, 1001, LB_GETCURSEL, 0, 0) == 1,
              "selection follows instrument down");
        const HWND mode = GetDlgItem(window, 1013);
        SendMessageW(mode, CB_SETCURSEL, targetMode == cryptoprice::UpdateMode::HttpPolling ? 1 : 0, 0);
        SendMessageW(window, WM_COMMAND, MAKEWPARAM(1013, CBN_SELCHANGE), reinterpret_cast<LPARAM>(mode));
        SendMessageW(GetDlgItem(window, 1014), CB_SETCURSEL,
                     targetMode == cryptoprice::UpdateMode::HttpPolling ? 1 : 0, 0);
        SendMessageW(GetDlgItem(window, 1008), BM_SETCHECK,
                     targetMode == cryptoprice::UpdateMode::HttpPolling ? BST_UNCHECKED : BST_CHECKED, 0);
        SetWindowTextW(GetDlgItem(window, 1007), targetMode == cryptoprice::UpdateMode::HttpPolling ? L"17" : L"invalid");
        SendMessageW(window, WM_COMMAND, IDOK, 0);
        Check(!IsWindow(window), "saving existing instruments closes synchronously without a quote request");
        if (IsWindow(window)) PostMessageW(window, WM_COMMAND, IDCANCEL, 0);
        return FALSE;
    }
    const HWND list = GetDlgItem(window, 1001), source = GetDlgItem(window, 1011);
    RECT sourceRect{}, symbolRect{}, priceRect{};
    GetWindowRect(source, &sourceRect);
    GetWindowRect(GetDlgItem(window, 1002), &symbolRect);
    GetWindowRect(GetDlgItem(window, 1006), &priceRect);
    Check(sourceRect.top > symbolRect.top && sourceRect.bottom < priceRect.top,
          "source control belongs to instrument section, above global price type");
    Check(SendMessageW(source, CB_GETCURSEL, 0, 0) == 2 && IsWindowEnabled(source),
          "first instrument loads Binance");
    SendMessageW(list, LB_SETCURSEL, 1, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1001, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
    Check(SendMessageW(source, CB_GETCURSEL, 0, 0) == 1 && IsWindowEnabled(source),
          "second instrument independently loads OKX");
    SendMessageW(list, LB_SETCURSEL, 2, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1001, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
    wchar_t text[128]{};
    GetWindowTextW(source, text, 128);
    Check(!IsWindowEnabled(source) && std::wstring(text) == L"Kraken xStocks",
          "stocks force Kraken and disable source selector");
    const HWND category = GetDlgItem(window, 1003);
    SendMessageW(category, CB_SETCURSEL, 0, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1003, CBN_SELCHANGE), reinterpret_cast<LPARAM>(category));
    Check(IsWindowEnabled(source) && SendMessageW(source, CB_GETCOUNT, 0, 0) == 5,
          "switching stock to crypto restores five source choices");
    SendMessageW(category, CB_SETCURSEL, 5, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1003, CBN_SELCHANGE), reinterpret_cast<LPARAM>(category));
    Check(SendMessageW(source, CB_GETCURSEL, 0, 0) == 3, "USD contracts default to Kraken");
    SendMessageW(source, CB_SETCURSEL, 4, 0);
    GetWindowTextW(source, text, 128);
    Check(std::wstring(text) == L"Bybit", "Bybit is selectable without shifting existing sources");
    SendMessageW(list, LB_SETCURSEL, 1, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1001, LBN_SELCHANGE), reinterpret_cast<LPARAM>(list));
    Check(SendMessageW(source, CB_GETCURSEL, 0, 0) == 1,
          "uncommitted source editor does not change another instrument");
    const HWND mode = GetDlgItem(window, 1013), interval = GetDlgItem(window, 1007);
    Check(SendMessageW(mode, CB_GETCURSEL, 0, 0) == 0 && !IsWindowEnabled(interval),
          "WebSocket is default and ignores polling interval");
    const HWND period = GetDlgItem(window, 1014);
    Check(SendMessageW(period, CB_GETCOUNT, 0, 0) == 2 &&
          SendMessageW(period, CB_GETCURSEL, 0, 0) == 0,
          "one of two change periods is selected, rolling by default");
    SendMessageW(period, CB_SETCURSEL, 1, 0);
    Check(SendMessageW(period, CB_GETCURSEL, 0, 0) == 1, "today period is selectable");
    SendMessageW(mode, CB_SETCURSEL, 1, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1013, CBN_SELCHANGE), reinterpret_cast<LPARAM>(mode));
    Check(IsWindowEnabled(interval), "HTTP mode enables polling interval");
    SetWindowTextW(interval, L"1");
    SendMessageW(window, WM_COMMAND, IDOK, 0);
    GetWindowTextW(GetDlgItem(window, 1009), text, 128);
    Check(IsWindow(window) && std::wstring(text).find(L"2 到 300") != std::wstring::npos,
          "HTTP mode rejects invalid interval before network validation");
    SendMessageW(mode, CB_SETCURSEL, 0, 0);
    SendMessageW(window, WM_COMMAND, MAKEWPARAM(1013, CBN_SELCHANGE), reinterpret_cast<LPARAM>(mode));
    Check(!IsWindowEnabled(interval), "switching back to WebSocket disables interval");
    SendDlgItemMessageW(window, 1015, BM_CLICK, 0, 0);
    Check(SendMessageW(list, LB_GETCURSEL, 0, 0) == 0, "selection follows instrument up");
    PostMessageW(window, WM_COMMAND, IDCANCEL, 0);
    return FALSE;
}
void CALLBACK Drive(HWND, UINT, UINT_PTR, DWORD)
{
    EnumThreadWindows(GetCurrentThreadId(), Inspect, 0);
}
}
int main()
{
    using namespace cryptoprice;
    g_moduleInstance = GetModuleHandleW(nullptr);
    Settings settings;
    settings.instruments = {{L"USDT-FUTURES", L"BTCUSDT", 2, DataSource::Binance},
                            {L"SPOT", L"ETHUSDT", 3, DataSource::Okx},
                            {L"US-STOCK", L"AAPL", 2, DataSource::Kraken}};
    const auto before = settings.instruments;
    const UINT_PTR timer = SetTimer(nullptr, 0, 50, Drive);
    if (!timer) return 2;
    const bool accepted = OptionsWindow::Show(nullptr, settings);
    KillTimer(nullptr, timer);
    Check(visited && !accepted, "dialog exercised and cancelled without network validation");
    Check(settings.instruments == before, "cancellation preserves independent sources");
    Check(settings.updateMode == UpdateMode::WebSocket && settings.refreshSeconds == 5,
          "cancellation preserves transport settings");
    Check(settings.changePeriod == ChangePeriod::Rolling24h && settings.showChange,
          "cancellation preserves change display and period");
    saveMode = true;
    settings.instruments.push_back({L"US-STOCK", L"NVDA", 2, DataSource::Kraken});
    targetMode = UpdateMode::HttpPolling;
    const UINT_PTR saveTimer = SetTimer(nullptr, 0, 50, Drive);
    if (!saveTimer) return 2;
    Check(OptionsWindow::Show(nullptr, settings), "accept HTTP transport settings");
    Check(settings.instruments[0] == before[1] && settings.instruments[1] == before[0],
          "saved order keeps instrument settings together");
    Check(settings.updateMode == UpdateMode::HttpPolling && settings.refreshSeconds == 17,
          "accepted HTTP mode preserves polling interval");
    Check(settings.changePeriod == ChangePeriod::Today && !settings.showChange,
          "today selection persists independently of hidden change");
    submitted = false;
    targetMode = UpdateMode::WebSocket;
    Check(OptionsWindow::Show(nullptr, settings), "accept WebSocket with unused invalid interval text");
    Check(settings.updateMode == UpdateMode::WebSocket && settings.refreshSeconds == 17,
          "WebSocket ignores interval editor and retains previous HTTP interval");
    Check(settings.changePeriod == ChangePeriod::Rolling24h && settings.showChange,
          "rolling period and visibility can be restored");
    KillTimer(nullptr, saveTimer);
    wchar_t tempPath[MAX_PATH]{}, directory[MAX_PATH]{};
    if (!GetTempPathW(MAX_PATH, tempPath) || !GetTempFileNameW(tempPath, L"cpt", 0, directory))
        return 2;
    DeleteFileW(directory);
    if (!CreateDirectoryW(directory, nullptr)) return 2;
    ConfigStore store;
    store.SetDirectory(directory);
    Settings legacy = store.Load();
    Check(legacy.changePeriod == ChangePeriod::Rolling24h && legacy.showChange,
          "missing configuration defaults to rolling and visible");
    WritePrivateProfileStringW(L"General", L"ShowChange", L"0", store.Path().c_str());
    legacy = store.Load();
    Check(legacy.changePeriod == ChangePeriod::Rolling24h && !legacy.showChange,
          "legacy visibility is preserved with default period");
    legacy.changePeriod = ChangePeriod::Today;
    Check(store.Save(legacy), "save today period");
    Settings loaded = store.Load();
    Check(loaded.changePeriod == ChangePeriod::Today && !loaded.showChange,
          "today and hidden visibility survive INI round trip");
    loaded.changePeriod = ChangePeriod::Rolling24h;
    loaded.showChange = true;
    Check(store.Save(loaded), "save rolling period");
    loaded = store.Load();
    Check(loaded.changePeriod == ChangePeriod::Rolling24h && loaded.showChange,
          "rolling and visible survive INI round trip");
    WritePrivateProfileStringW(L"General", L"ChangePeriod", L"invalid", store.Path().c_str());
    Check(store.Load().changePeriod == ChangePeriod::Rolling24h, "invalid period defaults to rolling");
    DeleteFileW(store.Path().c_str());
    RemoveDirectoryW(directory);
    return failures ? 1 : 0;
}
