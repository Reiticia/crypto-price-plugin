#pragma once

#include "Config.h"

#include <Windows.h>

#include <future>
#include <utility>
#include <vector>

namespace cryptoprice
{
class OptionsWindow
{
public:
    static bool Show(HWND parent, Settings& settings);

private:
    explicit OptionsWindow(Settings settings) : draft_(std::move(settings)) {}

    static LRESULT CALLBACK WindowProcedure(HWND window, UINT message, WPARAM wParam, LPARAM lParam);
    LRESULT HandleMessage(UINT message, WPARAM wParam, LPARAM lParam);
    bool Create(HWND parent);
    void CreateControls();
    void RefreshList(int selection = -1, bool reloadEditor = true);
    void MoveSelected(int offset);
    void UpdateMoveButtons();
    void LoadSelection();
    void UpdateSourceChoices();
    void AddNew();
    void UpdateSelected();
    void RemoveSelected();
    void Accept();
    void UpdateModeControls();
    void BeginValidation(const Instrument* instrument, int selection, bool accept);
    void FinishValidation();
    void SetValidationBusy(bool busy);
    void RequestClose();
    Instrument ReadInstrument() const;
    int ReadPrecisionInput() const;
    int SelectedIndex() const;
    void SetStatus(const wchar_t* text);

    Settings draft_;
    std::vector<PriceType> validatedPrices_ = std::vector<PriceType>(draft_.instruments.size(), draft_.priceType);
    HWND window_{};
    HWND list_{};
    HWND symbol_{};
    HWND category_{};
    HWND priceType_{};
    HWND dataSource_{};
    HWND updateMode_{};
    HWND refresh_{};
    HWND precision_{};
    HWND showChange_{};
    HWND changePeriod_{};
    HWND status_{};
    bool accepted_{};
    std::future<std::wstring> validation_;
    Settings pendingSettings_;
    int pendingSelection_{-1};
    bool pendingAccept_{};
    bool closeRequested_{};
};
} // namespace cryptoprice
